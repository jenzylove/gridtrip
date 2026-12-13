/*
 * GridTrip hot standby relays, Linux build (docs/notes/linux-compare.md).
 * Same API (src/qnx/relay/gt_relay_peer.h), same roles, same heartbeat
 * check and takeover logic as src/qnx/relay/gt_relay_peer.c. The QNX message
 * passing is replaced:
 *
 *   name_attach("gridtrip/relay-a")   a Unix SOCK_SEQPACKET socket
 *                                      /run/gridtrip/peer.relay-a; name_open
 *                                      is connect(), name_close is close()
 *   heartbeat pulse (MsgDeliverEvent)  the active relay's SV thread sends a 4
 *                                      byte datagram (its sample count) on the
 *                                      standby's heartbeat connection, without
 *                                      blocking (MSG_DONTWAIT)
 *   WATCH (held MsgSend, failed by the a WATCH request held unanswered on a
 *   kernel when the peer dies)         second connection, plus a pidfd for the
 *                                      active relay's pid (pidfd_open). The
 *                                      watcher sleeps in poll() on both; the
 *                                      kernel wakes it when the process exits
 *                                      (pidfd readable) or its socket is closed
 *                                      by the exit (hang up), whichever the
 *                                      kernel signals first. Which one woke it
 *                                      is reported as redundancy.last_takeover.death_source.
 *   TAKEOVER (fence)                   the same message on a connection with
 *                                      20 ms send and receive timeouts
 * Pulses inside the process use linux/compat/sys/neutrino.h.
 *
 * GT_DEATH=futex (environment, Linux only, an extra variant): each relay also
 * holds a robust mutex in shared memory (/dev/shm/gridtrip-alive.<name>) for
 * its whole life, and the standby blocks on the active relay's one. The
 * kernel releases a dead thread's robust mutexes as the thread exits, before
 * the process's memory is torn down and its files closed, so the standby
 * wakes with EOWNERDEAD (death_source "futex"). The pidfd and the WATCH stay.
 */
#include "gt_relay_peer.h"

#include <errno.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>

#include "gt_rt.h"

#define PC_HB     (_PULSE_CODE_MINAVAIL + 0)   /* (Linux) a new heartbeat connection to read */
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
enum { DS_NONE, DS_PIDFD, DS_SOCKET, DS_BOTH, DS_FUTEX };
static const char *ds_name(int d)
{
    switch (d) { case DS_PIDFD: return "pidfd"; case DS_SOCKET: return "socket"; case DS_BOTH: return "pidfd+socket"; case DS_FUTEX: return "futex"; default: return "none"; }
}

static gt_peer_cfg_t cfg;
static char my_path[108], peer_path[108];
static atomic_int role = GT_PEER_ROLE_OFF;
static int lfd = -1;                           /* our listening socket (name_attach) */
static int chid_ctl = -1, coid_ctl = -1;       /* watcher wake ups */
static int chid_hb = -1, coid_hb = -1;         /* heartbeat connection hand over, fence */

/* server side: the standby's registrations with us */
static atomic_int hb_set;
static atomic_int hb_fd = -1;                  /* connection the SV thread sends heartbeats on */
static int hb_retired = -1;                    /* closed at the next registration, so the SV thread never sends on a reused fd */
static int hb_cnt;                             /* SV thread */
static pthread_mutex_t wlock;
static int watch_held, watch_fd = -1;

/* standby side */
static atomic_int hb_cnt_rx = -1, armed, watching;
static atomic_int peer_pid = -1;
static atomic_int hb_new_fd = -1;              /* watcher -> hb thread */
static uint64_t lag_since;
static unsigned long long hb_seen;
static int hb_quiet;
static atomic_int lag_max;

static atomic_ullong n_hb_tx, n_hb_rx, n_takeovers, n_stepdowns;

/* GT_DEATH=futex */
static int use_futex;
static char my_shm[64], peer_shm[64];
static pthread_mutex_t *my_alive;
static sem_t futex_go;
static atomic_int futex_peer_pid = -1;
typedef struct { gt_seq_t seq; int has, reason, trip, src; int64_t detect_mono, goose_mono; } last_t;
static last_t last;

int gt_peer_role(void) { return atomic_load(&role); }

static void wake(int code) { MsgSendPulse(coid_ctl, -1, code, 0); }

static void name_path(const char *name, char *out, size_t cap)
{
    const char *b = strrchr(name, '/');
    snprintf(out, cap, "/run/gridtrip/peer.%s", b ? b + 1 : name);
}

static int peer_connect(void)
{
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", peer_path);
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) == -1) { close(fd); return -1; }
    return fd;
}

static int req(int fd, uint16_t type, gt_peer_reply_t *r)
{
    gt_peer_msg_t q;
    memset(&q, 0, sizeof q);
    q.type = type;
    if (send(fd, &q, sizeof q, MSG_NOSIGNAL) != (ssize_t)sizeof q) return -1;
    for (;;) {
        ssize_t g = recv(fd, r, sizeof *r, 0);
        if (g < 0 && errno == EINTR) continue;
        return g == (ssize_t)sizeof *r ? 0 : -1;
    }
}

static void release_watch(int end)
{
    pthread_mutex_lock(&wlock);
    if (watch_held) {
        gt_peer_reply_t r = { atomic_load(&role), getpid(), end, 0 };
        send(watch_fd, &r, sizeof r, MSG_DONTWAIT | MSG_NOSIGNAL);
        watch_held = 0;
    }
    pthread_mutex_unlock(&wlock);
}

static void takeover_src(int reason, int64_t detect, int src)
{
    int exp = GT_PEER_ROLE_STANDBY;
    if (!atomic_compare_exchange_strong(&role, &exp, GT_PEER_ROLE_ACTIVE)) return;
    atomic_store(&armed, 0);
    int trip = 0;
    uint64_t sent = cfg.go_active(&trip);
    int64_t g = gt_mono_ns();
    gt_seq_write_begin(&last.seq);
    last.has = 1; last.reason = reason; last.trip = trip; last.src = src; last.detect_mono = detect; last.goose_mono = sent ? g : -1;
    gt_seq_write_end(&last.seq);
    atomic_fetch_add(&n_takeovers, 1);
    if (reason == R_PEER_SILENT) MsgSendPulse(coid_hb, -1, PC_FENCE, 0);
    wake(PC_WAKE);
    GT_LOGW("relay %c is now the active relay (%s%s%s): first GOOSE %.1f us after detection, Trip=%d", cfg.self,
            reason_name(reason), src ? ", " : "", src ? ds_name(src) : "", sent ? (g - detect) / 1000.0 : -1.0, trip);
}
static void takeover(int reason, int64_t detect) { takeover_src(reason, detect, DS_NONE); }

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
    enum { MAXC = 16 };
    int cfd[MAXC], ncl = 0;
    struct pollfd pf[1 + MAXC];
    while (!gt_stop) {
        pf[0] = (struct pollfd){ lfd, POLLIN, 0 };
        for (int i = 0; i < ncl; i++) pf[1 + i] = (struct pollfd){ cfd[i], POLLIN, 0 };
        int pr = poll(pf, (nfds_t)(1 + ncl), 200);
        if (pr < 0) { if (errno == EINTR) continue; GT_LOGE("peer poll: %s", strerror(errno)); break; }
        for (int i = ncl - 1; i >= 0; i--) {
            if (!pf[1 + i].revents) continue;
            int fd = cfd[i];
            gt_peer_msg_t m;
            ssize_t g = recv(fd, &m, sizeof m, MSG_DONTWAIT);
            if (g < 0 && (errno == EAGAIN || errno == EINTR)) continue;
            if (g <= 0) {                           /* disconnect */
                int keep_open = 0;
                if (atomic_load(&hb_fd) == fd) { atomic_store(&hb_set, 0); keep_open = 1; }
                pthread_mutex_lock(&wlock);
                if (watch_held && watch_fd == fd) watch_held = 0;
                if (watch_fd == fd) watch_fd = -1;
                pthread_mutex_unlock(&wlock);
                if (keep_open) { if (hb_retired != -1) close(hb_retired); hb_retired = fd; }
                else close(fd);
                cfd[i] = cfd[--ncl];
                continue;
            }
            gt_peer_reply_t r = { atomic_load(&role), getpid(), 0, 0 };
            switch (m.type) {
            case GT_PEER_MSG_STATUS:
                send(fd, &r, sizeof r, MSG_NOSIGNAL);
                break;
            case GT_PEER_MSG_HB:
                atomic_store(&hb_set, 0);
                if (hb_retired != -1) { close(hb_retired); hb_retired = -1; }
                atomic_store(&hb_fd, fd);
                atomic_store(&hb_set, 1);
                send(fd, &r, sizeof r, MSG_NOSIGNAL);
                break;
            case GT_PEER_MSG_WATCH:
                if (atomic_load(&role) != GT_PEER_ROLE_ACTIVE) {
                    r.end = GT_PEER_END_STEPPED_DOWN;
                    send(fd, &r, sizeof r, MSG_NOSIGNAL);
                    break;
                }
                pthread_mutex_lock(&wlock);
                if (watch_held && watch_fd != fd) { gt_peer_reply_t e = { -1, getpid(), 0, 0 }; send(watch_fd, &e, sizeof e, MSG_DONTWAIT | MSG_NOSIGNAL); }
                watch_fd = fd; watch_held = 1;      /* held: no reply while we are active */
                pthread_mutex_unlock(&wlock);
                break;
            case GT_PEER_MSG_TAKEOVER:
                send(fd, &r, sizeof r, MSG_NOSIGNAL);
                step_down("the standby took over after missing our heartbeat");
                break;
            default:
                break;
            }
        }
        if (pf[0].revents & POLLIN) {
            int fd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
            if (fd >= 0) { if (ncl < MAXC) cfd[ncl++] = fd; else close(fd); }
        }
    }
    return NULL;
}

/* ---- standby side: heartbeats and fencing ---- */
static void fence(void)
{
    int fd = peer_connect();
    if (fd == -1) { GT_LOGI("relay %c: the silent peer is gone, nothing to fence", cfg.self); return; }
    struct timeval tv = { 0, 20000 };          /* a hung peer may not answer: 20 ms */
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    gt_peer_reply_t r;
    if (req(fd, GT_PEER_MSG_TAKEOVER, &r) == -1)
        GT_LOGW("relay %c: the silent peer did not answer the takeover notice (%s)", cfg.self, strerror(errno));
    else GT_LOGI("relay %c: the silent peer acknowledged the takeover", cfg.self);
    close(fd);
}

static void *hb_thread(void *arg)
{
    (void)arg;
    int fd = -1;
    while (!gt_stop) {
        struct pollfd pf[2] = { { gt_chan_fd(chid_hb), POLLIN, 0 }, { fd, POLLIN, 0 } };
        int n = fd >= 0 ? 2 : 1;
        if (poll(pf, (nfds_t)n, -1) < 0) continue;
        if (n == 2 && pf[1].revents) {
            int32_t cnt;
            ssize_t g;
            int got = 0;
            while ((g = recv(fd, &cnt, sizeof cnt, MSG_DONTWAIT)) == (ssize_t)sizeof cnt) {
                atomic_fetch_add(&n_hb_rx, 1);
                atomic_store(&hb_cnt_rx, cnt);
                got = 1;
            }
            if (got && atomic_load(&watching) && atomic_load(&role) == GT_PEER_ROLE_STANDBY) atomic_store(&armed, 1);
            if (g == 0 || (g < 0 && errno != EAGAIN && errno != EINTR)) { close(fd); fd = -1; }
        }
        if (pf[0].revents & POLLIN) {
            struct _pulse p;
            if (MsgReceivePulse(chid_hb, &p, sizeof p, NULL) == -1) continue;
            if (p.code == PC_HB) {
                int nfd = atomic_exchange(&hb_new_fd, -1);
                if (fd >= 0) close(fd);
                fd = nfd;
            } else if (p.code == PC_FENCE) fence();
            else if (p.code == PC_QUIT) break;
        }
    }
    return NULL;
}

static void give_hb_fd(int fd)
{
    int old = atomic_exchange(&hb_new_fd, fd);
    if (old >= 0 && old != fd) close(old);
    MsgSendPulse(coid_hb, -1, PC_HB, 0);
}

/* ---- GT_DEATH=futex ---- */
static void *alive_thread(void *arg)
{
    (void)arg;
    int r = pthread_mutex_lock(my_alive);       /* held for the life of the process */
    if (r) GT_LOGE("alive lock: %s", strerror(r));
    for (;;) pause();
    return NULL;
}

static void *futex_thread(void *arg)
{
    (void)arg;
    for (;;) {
        while (sem_wait(&futex_go) == -1 && errno == EINTR) {}
        int pid = atomic_load(&futex_peer_pid);
        int fd = shm_open(peer_shm, O_RDWR, 0600);
        if (fd < 0) continue;
        pthread_mutex_t *m = mmap(NULL, sizeof *m, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        close(fd);
        if (m == MAP_FAILED) continue;
        int r = pthread_mutex_lock(m);
        int64_t det = gt_mono_ns();
        if (r == EOWNERDEAD) {
            if (atomic_load(&role) == GT_PEER_ROLE_STANDBY && atomic_load(&peer_pid) == pid) {
                GT_LOGW("relay %c: the active relay died (robust mutex owner died)", cfg.self);
                takeover_src(R_PEER_DIED, det, DS_FUTEX);
            }
            pthread_mutex_consistent(m);
        }
        if (r == 0 || r == EOWNERDEAD) pthread_mutex_unlock(m);
        munmap(m, sizeof *m);
    }
    return NULL;
}

static int futex_setup(void)
{
    int fd = shm_open(my_shm, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || ftruncate(fd, sizeof(pthread_mutex_t)) == -1) { GT_LOGE("shm %s: %s", my_shm, strerror(errno)); return -1; }
    my_alive = mmap(NULL, sizeof *my_alive, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (my_alive == MAP_FAILED) return -1;
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_setpshared(&a, PTHREAD_PROCESS_SHARED);
    pthread_mutexattr_setrobust(&a, PTHREAD_MUTEX_ROBUST);
    pthread_mutex_init(my_alive, &a);
    pthread_mutexattr_destroy(&a);
    sem_init(&futex_go, 0, 0);
    pthread_t t;
    if (gt_thread_start(&t, "peer-alive", cfg.prio, -1, alive_thread, NULL)) return -1;
    if (gt_thread_start(&t, "peer-futex", cfg.prio, -1, futex_thread, NULL)) return -1;
    struct timespec ts = { 0, 20000000 };
    nanosleep(&ts, NULL);                        /* the alive lock is held before anyone can connect */
    return 0;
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
        int coid = peer_connect();
        if (coid == -1) {
            atomic_store(&peer_pid, -1);
            if (cfg.prefer_active || gt_mono_ns() - t0 > 1000000000LL) takeover(R_NO_PEER, gt_mono_ns());
            else usleep(20000);
            continue;
        }
        gt_peer_reply_t r;
        if (req(coid, GT_PEER_MSG_STATUS, &r) == -1) { close(coid); usleep(20000); continue; }
        atomic_store(&peer_pid, r.pid);
        if (r.role != GT_PEER_ROLE_ACTIVE) {
            close(coid);
            if (cfg.prefer_active) takeover(R_BOTH_STANDBY, gt_mono_ns());
            else usleep(20000);
            continue;
        }
        /* the peer is active: heartbeat on this connection, then hold a WATCH on a second one */
        int pidfd = cfg.no_watch ? -1 : (int)syscall(SYS_pidfd_open, (pid_t)r.pid, 0);
        if (!cfg.no_watch && pidfd < 0) GT_LOGW("pidfd_open %d: %s", r.pid, strerror(errno));
        atomic_store(&hb_cnt_rx, -1);
        atomic_store(&armed, 0);
        atomic_store(&watching, 1);
        if (req(coid, GT_PEER_MSG_HB, &r) == -1) { atomic_store(&watching, 0); close(coid); if (pidfd >= 0) close(pidfd); continue; }
        give_hb_fd(coid);                       /* the hb thread now reads (and later closes) it */
        if (use_futex && !cfg.no_watch) { atomic_store(&futex_peer_pid, r.pid); sem_post(&futex_go); }
        int ctl = peer_connect();
        if (ctl == -1) { atomic_store(&watching, 0); give_hb_fd(-1); if (pidfd >= 0) close(pidfd); continue; }
        GT_LOGI("relay %c is standby, watching relay %c (pid %d)%s", cfg.self, cfg.self == 'a' ? 'b' : 'a', r.pid,
                cfg.no_watch ? " by its heartbeat only" : " (pidfd and a held WATCH)");
        if (cfg.no_watch) {
            while (!gt_stop && atomic_load(&role) == GT_PEER_ROLE_STANDBY) {
                struct _pulse p;
                uint64_t to = 200000000ULL;
                TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, NULL, &to, NULL);
                if (MsgReceivePulse(chid_ctl, &p, sizeof p, NULL) == 0 && p.code == PC_QUIT) break;
                if (!atomic_load(&armed)) {
                    gt_peer_reply_t s;
                    if (req(ctl, GT_PEER_MSG_STATUS, &s) == -1 || s.role != GT_PEER_ROLE_ACTIVE) break;
                }
            }
            atomic_store(&watching, 0);
            atomic_store(&armed, 0);
            close(ctl);
            give_hb_fd(-1);
            continue;
        }
        gt_peer_msg_t q;
        memset(&q, 0, sizeof q);
        q.type = GT_PEER_MSG_WATCH;
        int rc = -1, err = 0, src = DS_NONE;
        memset(&r, 0, sizeof r);
        if (send(ctl, &q, sizeof q, MSG_NOSIGNAL) != (ssize_t)sizeof q) { rc = -1; err = errno; src = DS_SOCKET; }
        else {
            struct pollfd pf[2] = { { ctl, POLLIN, 0 }, { pidfd, POLLIN, 0 } };
            int np = pidfd >= 0 ? 2 : 1;
            while (poll(pf, (nfds_t)np, -1) < 0 && errno == EINTR) {}
            int by_pid = np == 2 && (pf[1].revents & POLLIN);
            int by_sock = 0;
            if (pf[0].revents) {
                ssize_t g = recv(ctl, &r, sizeof r, MSG_DONTWAIT);
                if (g == (ssize_t)sizeof r && r.role >= 0) rc = 0;
                else { by_sock = 1; err = g == 0 ? ECONNRESET : errno; }
            }
            if (by_pid && rc != 0) { err = ESRCH; }
            src = by_pid && by_sock ? DS_BOTH : by_pid ? DS_PIDFD : by_sock ? DS_SOCKET : DS_NONE;
            if (rc == 0 && !by_pid) src = DS_NONE;
            if (rc == 0 && by_pid) rc = -1;     /* it answered and died at once: a death */
        }
        int64_t det = gt_mono_ns();
        atomic_store(&watching, 0);
        atomic_store(&armed, 0);
        if (atomic_load(&role) == GT_PEER_ROLE_STANDBY) {
            if (rc == -1 && err != EINTR) {
                GT_LOGW("relay %c: the active relay died (%s, %s)", cfg.self, strerror(err), ds_name(src));
                takeover_src(R_PEER_DIED, det, src);
            } else if (rc != -1 && r.end == GT_PEER_END_STOPPING) {
                GT_LOGW("relay %c: the active relay is stopping", cfg.self);
                takeover(R_PEER_STOPPED, det);
            }
        }
        close(ctl);
        if (pidfd >= 0) close(pidfd);
        give_hb_fd(-1);
    }
    return NULL;
}

/* The QNX code unchanged apart from the heartbeat send. */
void gt_peer_on_sample(int cnt)
{
    int r = atomic_load(&role);
    if (r == GT_PEER_ROLE_ACTIVE) {
        if (atomic_load(&hb_set) && ++hb_cnt >= cfg.hb_every) {
            hb_cnt = 0;
            int32_t v = cnt;
            if (send(atomic_load(&hb_fd), &v, sizeof v, MSG_DONTWAIT | MSG_NOSIGNAL) == -1) {
                if (errno != EAGAIN && errno != EWOULDBLOCK) atomic_store(&hb_set, 0);
            } else atomic_fetch_add(&n_hb_tx, 1);
        }
    } else if (r == GT_PEER_ROLE_STANDBY && atomic_load(&armed)) {
        int pc = atomic_load(&hb_cnt_rx);
        if (pc < 0) return;
        unsigned long long rx = atomic_load(&n_hb_rx);
        if (rx != hb_seen) { hb_seen = rx; hb_quiet = 0; }
        else if (++hb_quiet > cfg.hb_ms * 4) {
            hb_quiet = 0; lag_since = 0;
            takeover(R_PEER_SILENT, gt_mono_ns());
            return;
        }
        int lag = (cnt - pc + GT_PEER_CNT_WRAP) % GT_PEER_CNT_WRAP;
        if (lag > GT_PEER_CNT_WRAP / 2) lag = 0;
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
    name_path(cfg.self == 'a' ? cfg.name_a : cfg.name_b, my_path, sizeof my_path);
    name_path(cfg.self == 'a' ? cfg.name_b : cfg.name_a, peer_path, sizeof peer_path);
    gt_mutex_init_pi(&wlock);
    atomic_store(&role, GT_PEER_ROLE_STANDBY);
    {
        const char *d = getenv("GT_DEATH");
        use_futex = d && !strcmp(d, "futex");
        const char *ma = cfg.self == 'a' ? cfg.name_a : cfg.name_b, *pa = cfg.self == 'a' ? cfg.name_b : cfg.name_a;
        const char *mb = strrchr(ma, '/'), *pb = strrchr(pa, '/');
        snprintf(my_shm, sizeof my_shm, "/gridtrip-alive.%s", mb ? mb + 1 : ma);
        snprintf(peer_shm, sizeof peer_shm, "/gridtrip-alive.%s", pb ? pb + 1 : pa);
        if (use_futex && futex_setup() != 0) return -1;
    }
    mkdir("/run/gridtrip", 0700);
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", my_path);
    unlink(my_path);
    lfd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (lfd == -1 || bind(lfd, (struct sockaddr *)&sa, sizeof sa) == -1 || listen(lfd, 8) == -1) {
        GT_LOGE("peer socket %s: %s", my_path, strerror(errno)); return -1;
    }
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
            " samples behind for %d ms%s", cfg.self, my_path, cfg.prefer_active ? "primary" : "standby", cfg.hb_every,
            cfg.hb_miss, cfg.hb_ms, cfg.no_watch ? "; no death notice (heartbeat only)" : use_futex ? "; death notice: pidfd, socket and robust mutex" : "");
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
    if (lfd >= 0) { close(lfd); unlink(my_path); lfd = -1; }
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
        GJ_STR(j, "death_source", ds_name(l.src));
        GJ_INT(j, "detect_mono_ns", l.detect_mono);
        GJ_INT(j, "goose_mono_ns", l.goose_mono);
        GJ_NUM(j, "detect_to_goose_us", l.goose_mono >= 0 ? (l.goose_mono - l.detect_mono) / 1000.0 : -1.0, 1);
        GJ_INT(j, "trip", l.trip);
        GJ_NUM(j, "age_ms", (gt_mono_ns() - l.detect_mono) / 1e6, 1);
        gt_json_end(j);
    } else gt_json_null(j);
    gt_json_end(j);
}
