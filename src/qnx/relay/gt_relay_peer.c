/* GridTrip: hot standby relays, see gt_relay_peer.h. */
#include "gt_relay_peer.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/dispatch.h>
#include <sys/iomsg.h>
#include <sys/neutrino.h>

#include "gt_rt.h"

#define PC_HB     (_PULSE_CODE_MINAVAIL + 0)   /* heartbeat from the active peer */
#define PC_FENCE  (_PULSE_CODE_MINAVAIL + 1)   /* tell a silent peer to step down */
#define PC_WAKE   (_PULSE_CODE_MINAVAIL + 2)   /* role changed */
#define PC_QUIT   (_PULSE_CODE_MINAVAIL + 3)

enum { R_NONE, R_NO_PEER, R_BOTH_STANDBY, R_PEER_DIED, R_PEER_STOPPED, R_PEER_SILENT };
static const char *reason_name(int r)
{
    switch (r) {
    case R_NO_PEER: return "no_active_peer";
    case R_BOTH_STANDBY: return "both_standby";
    case R_PEER_DIED: return "peer_died";
    case R_PEER_STOPPED: return "peer_stopped";
    case R_PEER_SILENT: return "peer_silent";
    default: return "none";
    }
}

static gt_peer_cfg_t cfg;
static char my_name[32], peer_name[32];
static atomic_int role = GT_PEER_ROLE_OFF;
static name_attach_t *att;
static int chid_ctl = -1, coid_ctl = -1;       /* watcher wake ups */
static int chid_hb = -1, coid_hb = -1;         /* heartbeat and fence pulses */

/* server side: the standby's registrations with us (server thread writes) */
static atomic_int hb_set;
static rcvid_t hb_rcvid;
static struct sigevent hb_ev;
static int hb_scoid;
static int hb_cnt;                             /* SV thread */
static pthread_mutex_t wlock;
static int watch_held, watch_scoid;
static rcvid_t watch_rcvid;

/* standby side */
static atomic_int hb_cnt_rx = -1, armed, watching;   /* hb_cnt_rx: the active's sample count in its last heartbeat */
static atomic_int peer_pid = -1;
static uint64_t lag_since;                     /* SV thread: ClockCycles when the lag first exceeded hb_miss, 0 if not */
static unsigned long long hb_seen;             /* SV thread: n_hb_rx when it last looked */
static int hb_quiet;                           /* SV thread: our samples since a heartbeat last arrived */
static atomic_int lag_max;                     /* largest lag seen behind a live peer (samples) */

static atomic_ullong n_hb_tx, n_hb_rx, n_takeovers, n_stepdowns;
typedef struct { gt_seq_t seq; int has, reason, trip; int64_t detect_mono, goose_mono; } last_t;
static last_t last;

int gt_peer_role(void) { return atomic_load(&role); }

static void wake(int code) { MsgSendPulse(coid_ctl, -1, code, 0); }

/* Release a WATCH we hold for the standby (we stop or step down). */
static void release_watch(int end)
{
    pthread_mutex_lock(&wlock);
    if (watch_held) {
        gt_peer_reply_t r = { atomic_load(&role), getpid(), end, 0 };
        MsgReply(watch_rcvid, EOK, &r, sizeof r);
        watch_held = 0;
    }
    pthread_mutex_unlock(&wlock);
}

static void takeover(int reason, int64_t detect)
{
    int exp = GT_PEER_ROLE_STANDBY;
    if (!atomic_compare_exchange_strong(&role, &exp, GT_PEER_ROLE_ACTIVE)) return;
    atomic_store(&armed, 0);
    int trip = 0;
    uint64_t sent = cfg.go_active(&trip);
    int64_t g = gt_mono_ns();
    gt_seq_write_begin(&last.seq);
    last.has = 1; last.reason = reason; last.trip = trip; last.detect_mono = detect; last.goose_mono = sent ? g : -1;
    gt_seq_write_end(&last.seq);
    atomic_fetch_add(&n_takeovers, 1);
    if (reason == R_PEER_SILENT) MsgSendPulse(coid_hb, -1, PC_FENCE, 0);
    wake(PC_WAKE);
    GT_LOGW("relay %c is now the active relay (%s): first GOOSE %.1f us after detection, Trip=%d", cfg.self,
            reason_name(reason), sent ? (g - detect) / 1000.0 : -1.0, trip);
}

static void step_down(const char *why)
{
    int exp = GT_PEER_ROLE_ACTIVE;
    if (!atomic_compare_exchange_strong(&role, &exp, GT_PEER_ROLE_STANDBY)) return;
    cfg.go_standby();
    atomic_store(&hb_set, 0);
    atomic_fetch_add(&n_stepdowns, 1);
    release_watch(GT_PEER_END_STEPPED_DOWN);
    wake(PC_WAKE);
    GT_LOGW("relay %c stepped down to standby: %s", cfg.self, why);
}

/* ---- server: the peer talks to us ---- */
static void *srv_thread(void *arg)
{
    (void)arg;
    union { struct _pulse pulse; uint16_t type; gt_peer_msg_t m; char raw[128]; } m;
    for (;;) {
        struct _msg_info info;
        rcvid_t rcvid = MsgReceive(att->chid, &m, sizeof m, &info);
        if (rcvid == -1) { if (errno == EINTR) continue; GT_LOGE("peer MsgReceive: %s", strerror(errno)); break; }
        if (rcvid == 0) {
            if (m.pulse.code == _PULSE_CODE_DISCONNECT) {
                if (atomic_load(&hb_set) && m.pulse.scoid == hb_scoid) atomic_store(&hb_set, 0);
                pthread_mutex_lock(&wlock);
                if (watch_held && m.pulse.scoid == watch_scoid) watch_held = 0;
                pthread_mutex_unlock(&wlock);
                ConnectDetach(m.pulse.scoid);
            } else if (m.pulse.code == _PULSE_CODE_UNBLOCK) {
                pthread_mutex_lock(&wlock);
                if (watch_held && watch_rcvid == m.pulse.value.sival_long) { MsgError(watch_rcvid, EINTR); watch_held = 0; }
                pthread_mutex_unlock(&wlock);
            } else if (m.pulse.code == PC_QUIT) break;
            continue;
        }
        if (m.type == _IO_CONNECT) { MsgReply(rcvid, EOK, NULL, 0); continue; }
        if (m.type > _IO_BASE && m.type <= _IO_MAX) { MsgError(rcvid, ENOSYS); continue; }
        gt_peer_reply_t r = { atomic_load(&role), getpid(), 0, 0 };
        switch (m.type) {
        case GT_PEER_MSG_STATUS:
            MsgReply(rcvid, EOK, &r, sizeof r);
            break;
        case GT_PEER_MSG_HB:
            atomic_store(&hb_set, 0);
            hb_rcvid = rcvid; hb_ev = m.m.ev; hb_scoid = info.scoid;
            atomic_store(&hb_set, 1);
            MsgReply(rcvid, EOK, &r, sizeof r);
            break;
        case GT_PEER_MSG_WATCH:
            if (atomic_load(&role) != GT_PEER_ROLE_ACTIVE) {
                r.end = GT_PEER_END_STEPPED_DOWN;
                MsgReply(rcvid, EOK, &r, sizeof r);
                break;
            }
            pthread_mutex_lock(&wlock);
            if (watch_held) MsgError(watch_rcvid, EBUSY);
            watch_rcvid = rcvid; watch_scoid = info.scoid; watch_held = 1;   /* held: no reply while we are active */
            pthread_mutex_unlock(&wlock);
            break;
        case GT_PEER_MSG_TAKEOVER:
            MsgReply(rcvid, EOK, &r, sizeof r);
            step_down("the standby took over after missing our heartbeat");
            break;
        default:
            MsgError(rcvid, ENOSYS);
        }
    }
    return NULL;
}

/* ---- standby side: heartbeat pulses and fencing ---- */
static void fence(void)
{
    int coid = name_open(peer_name, 0);
    if (coid == -1) { GT_LOGI("relay %c: the silent peer is gone, nothing to fence", cfg.self); return; }
    gt_peer_msg_t q = { GT_PEER_MSG_TAKEOVER, 0, { 0 } };
    gt_peer_reply_t r;
    uint64_t to = 20000000ULL;                 /* a hung peer may not answer: 20 ms */
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &to, NULL);
    if (MsgSend(coid, &q, sizeof q, &r, sizeof r) == -1)
        GT_LOGW("relay %c: the silent peer did not answer the takeover notice (%s)", cfg.self, strerror(errno));
    else GT_LOGI("relay %c: the silent peer acknowledged the takeover", cfg.self);
    name_close(coid);
}

static void *hb_thread(void *arg)
{
    (void)arg;
    for (;;) {
        struct _pulse p;
        if (MsgReceivePulse(chid_hb, &p, sizeof p, NULL) == -1) continue;
        if (p.code == PC_HB) {
            atomic_fetch_add(&n_hb_rx, 1);
            atomic_store(&hb_cnt_rx, p.value.sival_int);
            if (atomic_load(&watching) && atomic_load(&role) == GT_PEER_ROLE_STANDBY) atomic_store(&armed, 1);
        } else if (p.code == PC_FENCE) fence();
        else if (p.code == PC_QUIT) break;
    }
    return NULL;
}

/* ---- watcher: find the active peer and wait on it ---- */
static void *watch_thread(void *arg)
{
    (void)arg;
    int64_t t0 = gt_mono_ns();
    while (!gt_stop) {
        if (atomic_load(&role) == GT_PEER_ROLE_ACTIVE) {
            struct _pulse p;
            uint64_t to = 200000000ULL;
            TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, NULL, &to, NULL);
            if (MsgReceivePulse(chid_ctl, &p, sizeof p, NULL) == 0 && p.code == PC_QUIT) break;
            continue;
        }
        int coid = name_open(peer_name, 0);
        if (coid == -1) {
            atomic_store(&peer_pid, -1);
            if (cfg.prefer_active || gt_mono_ns() - t0 > 1000000000LL) takeover(R_NO_PEER, gt_mono_ns());
            else usleep(20000);
            continue;
        }
        gt_peer_msg_t q;
        memset(&q, 0, sizeof q);
        gt_peer_reply_t r;
        q.type = GT_PEER_MSG_STATUS;
        if (MsgSend(coid, &q, sizeof q, &r, sizeof r) == -1) { name_close(coid); usleep(20000); continue; }
        atomic_store(&peer_pid, r.pid);
        if (r.role != GT_PEER_ROLE_ACTIVE) {
            name_close(coid);
            if (cfg.prefer_active) takeover(R_BOTH_STANDBY, gt_mono_ns());
            else usleep(20000);
            continue;
        }
        /* the peer is active: heartbeat, then hold a WATCH on it */
        q.type = GT_PEER_MSG_HB;
        SIGEV_PULSE_INIT(&q.ev, coid_hb, cfg.prio, PC_HB, 0);
        SIGEV_MAKE_UPDATEABLE(&q.ev);          /* the active relay puts its sample count in each heartbeat */
        if (MsgRegisterEvent(&q.ev, coid) == -1) GT_LOGW("MsgRegisterEvent: %s", strerror(errno));
        atomic_store(&hb_cnt_rx, -1);
        atomic_store(&armed, 0);
        atomic_store(&watching, 1);
        if (MsgSend(coid, &q, sizeof q, &r, sizeof r) == -1) { atomic_store(&watching, 0); name_close(coid); continue; }
        GT_LOGI("relay %c is standby, watching relay %c (pid %d)%s", cfg.self, cfg.self == 'a' ? 'b' : 'a', r.pid,
                cfg.no_watch ? " by its heartbeat only" : "");
        if (cfg.no_watch) {
            /* heartbeat only: no WATCH, so no death notice. Wait until the heartbeat check in
             * gt_peer_on_sample() takes over (it wakes us), or the peer has gone and come back. */
            while (!gt_stop && atomic_load(&role) == GT_PEER_ROLE_STANDBY) {
                struct _pulse p;
                uint64_t to = 200000000ULL;
                TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, NULL, &to, NULL);
                if (MsgReceivePulse(chid_ctl, &p, sizeof p, NULL) == 0 && p.code == PC_QUIT) break;
                if (!atomic_load(&armed)) {
                    /* no heartbeat yet: check that the peer we registered with is still the active one */
                    gt_peer_reply_t s;
                    q.type = GT_PEER_MSG_STATUS;
                    if (MsgSend(coid, &q, sizeof q, &s, sizeof s) == -1 || s.role != GT_PEER_ROLE_ACTIVE) break;
                }
            }
            atomic_store(&watching, 0);
            atomic_store(&armed, 0);
            name_close(coid);
            continue;
        }
        q.type = GT_PEER_MSG_WATCH;
        memset(&r, 0, sizeof r);
        int rc = MsgSend(coid, &q, sizeof q, &r, sizeof r);
        int err = errno;
        int64_t det = gt_mono_ns();
        atomic_store(&watching, 0);
        atomic_store(&armed, 0);
        if (atomic_load(&role) == GT_PEER_ROLE_STANDBY) {
            if (rc == -1 && err != EINTR) {
                GT_LOGW("relay %c: the active relay died (%s)", cfg.self, strerror(err));
                takeover(R_PEER_DIED, det);
            } else if (rc != -1 && r.end == GT_PEER_END_STOPPING) {
                GT_LOGW("relay %c: the active relay is stopping", cfg.self);
                takeover(R_PEER_STOPPED, det);
            }
        }
        name_close(coid);
    }
    return NULL;
}

/* cnt: this sample's index in the second (smpCnt, 0..3999). Both relays
 * number samples the same way, so the active relay's count in its last
 * heartbeat against our own count is how far behind it is. Samples come in
 * bursts on a loaded host, so the lag must stay above hb_miss for hb_ms of
 * wall time before the standby takes over. */
void gt_peer_on_sample(int cnt)
{
    int r = atomic_load(&role);
    if (r == GT_PEER_ROLE_ACTIVE) {
        if (atomic_load(&hb_set) && ++hb_cnt >= cfg.hb_every) {
            hb_cnt = 0;
            hb_ev.sigev_value.sival_int = cnt;
            if (MsgDeliverEvent(hb_rcvid, &hb_ev) == -1) atomic_store(&hb_set, 0);
            else atomic_fetch_add(&n_hb_tx, 1);
        }
    } else if (r == GT_PEER_ROLE_STANDBY && atomic_load(&armed)) {
        int pc = atomic_load(&hb_cnt_rx);
        if (pc < 0) return;
        /* No heartbeat at all while we took in hb_ms worth of samples (4 a ms): the peer is dead or
         * hung. Checked on its own because the lag below wraps with the sample count, so a peer silent
         * for half a second or more would look ahead of us. Counted in our samples, not wall time,
         * so a stall of the whole guest (both relays frozen) does not count as silence. */
        unsigned long long rx = atomic_load(&n_hb_rx);
        if (rx != hb_seen) { hb_seen = rx; hb_quiet = 0; }
        else if (++hb_quiet > cfg.hb_ms * 4) {
            hb_quiet = 0; lag_since = 0;
            takeover(R_PEER_SILENT, gt_mono_ns());
            return;
        }
        int lag = (cnt - pc + GT_PEER_CNT_WRAP) % GT_PEER_CNT_WRAP;
        if (lag > GT_PEER_CNT_WRAP / 2) lag = 0;               /* the peer is ahead of us */
        if (lag > atomic_load(&lag_max)) atomic_store(&lag_max, lag);
        if (lag <= cfg.hb_miss) { lag_since = 0; return; }
        uint64_t now = ClockCycles();
        if (!lag_since) { lag_since = now; return; }
        if (gt_cyc_to_ns((int64_t)(now - lag_since)) >= (int64_t)cfg.hb_ms * 1000000LL) {
            lag_since = 0;
            takeover(R_PEER_SILENT, gt_mono_ns());
        }
    }
}

int gt_peer_start(const gt_peer_cfg_t *c)
{
    cfg = *c;
    if (cfg.hb_every < 1) cfg.hb_every = 1;
    if (cfg.hb_miss <= cfg.hb_every) cfg.hb_miss = cfg.hb_every + 1;
    if (cfg.hb_ms < 1) cfg.hb_ms = 1;
    if (!cfg.name_a) cfg.name_a = GT_RELAY_PEER_A;
    if (!cfg.name_b) cfg.name_b = GT_RELAY_PEER_B;
    snprintf(my_name, sizeof my_name, "%s", cfg.self == 'a' ? cfg.name_a : cfg.name_b);
    snprintf(peer_name, sizeof peer_name, "%s", cfg.self == 'a' ? cfg.name_b : cfg.name_a);
    gt_mutex_init_pi(&wlock);
    atomic_store(&role, GT_PEER_ROLE_STANDBY);     /* silent until the watcher decides */
    att = name_attach(NULL, my_name, 0);
    if (!att) { GT_LOGE("name_attach %s: %s", my_name, strerror(errno)); return -1; }
    chid_ctl = ChannelCreate(_NTO_CHF_PRIVATE);
    coid_ctl = ConnectAttach(0, 0, chid_ctl, _NTO_SIDE_CHANNEL, 0);
    chid_hb = ChannelCreate(_NTO_CHF_PRIVATE);
    coid_hb = ConnectAttach(0, 0, chid_hb, _NTO_SIDE_CHANNEL, 0);
    if (chid_ctl == -1 || coid_ctl == -1 || chid_hb == -1 || coid_hb == -1) { GT_LOGE("peer channels: %s", strerror(errno)); return -1; }
    pthread_t t;
    if (gt_thread_start(&t, "peer-srv", cfg.prio, -1, srv_thread, NULL)) return -1;
    if (gt_thread_start(&t, "peer-hb", cfg.prio, -1, hb_thread, NULL)) return -1;
    if (gt_thread_start(&t, "peer-watch", cfg.prio, -1, watch_thread, NULL)) return -1;
    GT_LOGI("relay %c registered as %s (%s), heartbeat every %d samples, takeover when the active relay is more than %d"
            " samples behind for %d ms%s", cfg.self, my_name, cfg.prefer_active ? "primary" : "standby", cfg.hb_every,
            cfg.hb_miss, cfg.hb_ms, cfg.no_watch ? "; no death notice (heartbeat only)" : "");
    return 0;
}

void gt_peer_stop(void)
{
    if (atomic_load(&role) == GT_PEER_ROLE_OFF) return;
    int was = atomic_exchange(&role, GT_PEER_ROLE_STANDBY);
    if (was == GT_PEER_ROLE_ACTIVE) cfg.go_standby();
    atomic_store(&hb_set, 0);
    release_watch(GT_PEER_END_STOPPING);
    wake(PC_QUIT);
    if (att) name_detach(att, 0);
}

void gt_peer_json(gt_json_t *j)
{
    gt_json_key(j, "redundancy");
    int r = atomic_load(&role);
    if (r == GT_PEER_ROLE_OFF) { gt_json_null(j); return; }
    last_t l;
    unsigned v;
    do { v = gt_seq_read_begin(&last.seq); memcpy(&l, &last, sizeof l); } while (gt_seq_read_retry(&last.seq, v));
    gt_json_obj(j);
    char s[2] = { cfg.self, 0 }, p[2] = { cfg.self == 'a' ? 'b' : 'a', 0 };
    GJ_STR(j, "instance", s);
    GJ_STR(j, "role", r == GT_PEER_ROLE_ACTIVE ? "active" : "standby");
    GJ_INT(j, "prefer_active", cfg.prefer_active);
    GJ_STR(j, "peer", p);
    GJ_INT(j, "peer_pid", atomic_load(&peer_pid));
    GJ_INT(j, "watching", atomic_load(&watching));
    GJ_INT(j, "death_notice", !cfg.no_watch);
    GJ_INT(j, "hb_every", cfg.hb_every);
    GJ_INT(j, "hb_miss", cfg.hb_miss);
    GJ_INT(j, "hb_ms", cfg.hb_ms);
    GJ_INT(j, "lag_max", atomic_load(&lag_max));
    GJ_UINT(j, "hb_tx", atomic_load(&n_hb_tx));
    GJ_UINT(j, "hb_rx", atomic_load(&n_hb_rx));
    GJ_UINT(j, "takeovers", atomic_load(&n_takeovers));
    GJ_UINT(j, "stepdowns", atomic_load(&n_stepdowns));
    gt_json_key(j, "last_takeover");
    if (l.has) {
        gt_json_obj(j);
        GJ_STR(j, "reason", reason_name(l.reason));
        GJ_INT(j, "detect_mono_ns", l.detect_mono);
        GJ_INT(j, "goose_mono_ns", l.goose_mono);
        GJ_NUM(j, "detect_to_goose_us", l.goose_mono >= 0 ? (l.goose_mono - l.detect_mono) / 1000.0 : -1.0, 1);
        GJ_INT(j, "trip", l.trip);
        GJ_NUM(j, "age_ms", (gt_mono_ns() - l.detect_mono) / 1e6, 1);
        gt_json_end(j);
    } else gt_json_null(j);
    gt_json_end(j);
}
