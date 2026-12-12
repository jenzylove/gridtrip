/* GridTrip: raw Ethernet receive and GOOSE publisher with retransmission, see gt_goose.h. */
#include "gt_goose.h"
#include "gt_iec.h"
#include "gt_rt.h"

#include <errno.h>
#include <string.h>
#include <sys/neutrino.h>

/* ---------------- receive ---------------- */

int gt_l2_open(gt_l2_t *l, const char *ifname, uint16_t ethertype)
{
    memset(l, 0, sizeof *l);
    l->sock = Ethernet_createSocket(ifname, NULL);
    if (!l->sock) { GT_LOGE("cannot open a BPF socket on %s", ifname); return -1; }
    Ethernet_setProtocolFilter(l->sock, ethertype);
    l->hs = EthernetHandleSet_new();
    EthernetHandleSet_addSocket(l->hs, l->sock);
    return 0;
}

int gt_l2_wait(gt_l2_t *l, int timeout_ms) { return EthernetHandleSet_waitReady(l->hs, (unsigned)timeout_ms); }

int gt_l2_recv(gt_l2_t *l)
{
    int n = Ethernet_receivePacket(l->sock, l->buf, GT_L2_BUF);
    return n > 0 ? n : 0;
}

int gt_l2_stats(gt_l2_t *l, unsigned *received, unsigned *dropped)
{
    return Ethernet_getStatistics(l->sock, received, dropped);
}

void gt_l2_close(gt_l2_t *l)
{
    if (l->hs) EthernetHandleSet_destroy(l->hs);
    if (l->sock) Ethernet_destroySocket(l->sock);
    memset(l, 0, sizeof *l);
}

/* ---------------- GOOSE publisher ---------------- */

#define PC_CHANGED (_PULSE_CODE_MINAVAIL + 0)
#define PC_QUIT    (_PULSE_CODE_MINAVAIL + 1)

static void set_val(gt_gpub_t *p, int k, int32_t v)
{
    if (p->cfg.type[k] == GT_GV_BOOL) MmsValue_setBoolean(p->val[k], v != 0);
    else MmsValue_setInt32(p->val[k], v);
}

/* lock held */
static void send_locked(gt_gpub_t *p)
{
    GoosePublisher_publish(p->pub, p->ds);   /* sends, then sqNum + 1 */
    atomic_fetch_add(&p->tx, 1);
}

static void *retx_thread(void *arg)
{
    gt_gpub_t *p = arg;
    int64_t interval = (int64_t)GT_GOOSE_HB_MS * 1000000LL;
    int64_t next = gt_mono_ns() + interval;
    for (;;) {
        int64_t now = gt_mono_ns();
        uint64_t wait = next > now ? (uint64_t)(next - now) : 1000;
        struct _pulse pl;
        TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, NULL, &wait, NULL);
        int r = MsgReceivePulse(p->chid, &pl, sizeof pl, NULL);
        if (r == -1 && errno == ETIMEDOUT) {
            pthread_mutex_lock(&p->lock);
            if (!atomic_load(&p->silent)) send_locked(p);
            pthread_mutex_unlock(&p->lock);
            interval *= 2;
            if (interval > (int64_t)GT_GOOSE_HB_MS * 1000000LL) interval = (int64_t)GT_GOOSE_HB_MS * 1000000LL;
            next += interval;
            if (next < gt_mono_ns()) next = gt_mono_ns() + interval;   /* fell behind: do not burst */
            continue;
        }
        if (r == -1) continue;
        if (pl.code == PC_QUIT) break;
        if (pl.code == PC_CHANGED) {
            /* the change itself was sent by gt_gpub_update(); value is its send time */
            interval = (int64_t)GT_GOOSE_T0_MS * 1000000LL;
            next = gt_mono_ns() + interval;
        }
    }
    return NULL;
}

int gt_gpub_init(gt_gpub_t *p, const char *ifname, const gt_gpub_cfg_t *cfg, const int32_t *initial)
{
    memset(p, 0, sizeof *p);
    p->cfg = *cfg;
    CommParameters cp;
    memset(&cp, 0, sizeof cp);
    cp.appId = cfg->appid;
    cp.vlanPriority = GT_GOOSE_VLAN_PRIO;
    cp.vlanId = GT_GOOSE_VLAN_ID;
    memcpy(cp.dstAddress, cfg->dst, 6);
    p->pub = GoosePublisher_create(&cp, ifname);
    if (!p->pub) { GT_LOGE("GOOSE publisher on %s failed", ifname); return -1; }
    GoosePublisher_setGoCbRef(p->pub, (char *)cfg->gocbref);
    GoosePublisher_setDataSetRef(p->pub, (char *)cfg->datset);
    GoosePublisher_setGoID(p->pub, (char *)cfg->goid);
    GoosePublisher_setConfRev(p->pub, GT_GOOSE_CONFREV);
    GoosePublisher_setTimeAllowedToLive(p->pub, GT_GOOSE_TAL_MS);
    p->ds = LinkedList_create();
    for (int k = 0; k < cfg->n; k++) {
        p->cur[k] = initial ? initial[k] : 0;
        p->val[k] = cfg->type[k] == GT_GV_BOOL ? MmsValue_newBoolean(p->cur[k] != 0)
                                               : MmsValue_newIntegerFromInt32(p->cur[k]);
        LinkedList_add(p->ds, p->val[k]);
    }
    gt_mutex_init_pi(&p->lock);
    p->chid = ChannelCreate(_NTO_CHF_PRIVATE);
    p->coid = ConnectAttach(0, 0, p->chid, _NTO_SIDE_CHANNEL, 0);
    if (p->chid == -1 || p->coid == -1) { GT_LOGE("GOOSE channel: %s", strerror(errno)); return -1; }

    /* first frame: stNum 1, then the heartbeat runs (a silent standby sends nothing yet) */
    atomic_store(&p->silent, cfg->start_silent ? 1 : 0);
    if (!cfg->start_silent) {
        pthread_mutex_lock(&p->lock);
        GoosePublisher_increaseStNum(p->pub);
        send_locked(p);
        pthread_mutex_unlock(&p->lock);
        atomic_store(&p->st_num, 1);
    }
    return gt_thread_start(&p->thr, "goose-retx", cfg->retx_prio, cfg->retx_cpu, retx_thread, p);
}

uint64_t gt_gpub_update(gt_gpub_t *p, const int32_t *vals)
{
    int changed = 0;
    for (int k = 0; k < p->cfg.n; k++) if (vals[k] != p->cur[k]) { changed = 1; break; }
    if (!changed) return 0;
    pthread_mutex_lock(&p->lock);
    for (int k = 0; k < p->cfg.n; k++) { p->cur[k] = vals[k]; set_val(p, k, vals[k]); }
    if (atomic_load(&p->silent)) { pthread_mutex_unlock(&p->lock); return 0; }
    GoosePublisher_increaseStNum(p->pub);
    send_locked(p);
    uint64_t t = ClockCycles();
    pthread_mutex_unlock(&p->lock);
    atomic_fetch_add(&p->st_num, 1);
    atomic_fetch_add(&p->changes, 1);
    MsgSendPulse(p->coid, -1, PC_CHANGED, 0);
    return t;
}

uint64_t gt_gpub_enable(gt_gpub_t *p)
{
    pthread_mutex_lock(&p->lock);
    if (!atomic_load(&p->silent)) { pthread_mutex_unlock(&p->lock); return 0; }
    atomic_store(&p->silent, 0);
    GoosePublisher_increaseStNum(p->pub);
    send_locked(p);
    uint64_t t = ClockCycles();
    pthread_mutex_unlock(&p->lock);
    atomic_fetch_add(&p->st_num, 1);
    atomic_fetch_add(&p->changes, 1);
    MsgSendPulse(p->coid, -1, PC_CHANGED, 0);
    return t;
}

void gt_gpub_silence(gt_gpub_t *p)
{
    pthread_mutex_lock(&p->lock);
    atomic_store(&p->silent, 1);
    pthread_mutex_unlock(&p->lock);
}

void gt_gpub_stop(gt_gpub_t *p)
{
    if (p->coid > 0) {
        MsgSendPulse(p->coid, -1, PC_QUIT, 0);
        pthread_join(p->thr, NULL);
    }
    if (p->pub) GoosePublisher_destroy(p->pub);
}

/* ---------------- GOOSE subscriber ---------------- */

GooseSubscriber gt_gsub_create(const char *gocbref, uint16_t appid, const uint8_t dst[6],
                               int n, const gt_gv_type_t *types, GooseListener fn, void *arg)
{
    MmsValue *tmpl = MmsValue_createEmptyArray(n);
    for (int k = 0; k < n; k++)
        MmsValue_setElement(tmpl, k, types[k] == GT_GV_BOOL ? MmsValue_newBoolean(false) : MmsValue_newIntegerFromInt32(0));
    GooseSubscriber s = GooseSubscriber_create((char *)gocbref, tmpl);
    uint8_t d[6];
    memcpy(d, dst, 6);
    GooseSubscriber_setDstMac(s, d);
    GooseSubscriber_setAppId(s, appid);
    GooseSubscriber_setListener(s, fn, arg);
    return s;
}

int gt_gsub_val(GooseSubscriber s, int k, int32_t *v)
{
    MmsValue *ds = GooseSubscriber_getDataSetValues(s);
    if (!ds) return 0;
    MmsValue *e = MmsValue_getElement(ds, k);
    if (!e) return 0;
    if (MmsValue_getType(e) == MMS_BOOLEAN) { *v = MmsValue_getBoolean(e) ? 1 : 0; return 1; }
    if (MmsValue_getType(e) == MMS_INTEGER) { *v = MmsValue_toInt32(e); return 1; }
    return 0;
}
