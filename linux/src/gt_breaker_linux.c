/*
 * gt-breaker, Linux build (docs/notes/linux-compare.md). This file is
 * src/qnx/breaker/gt_breaker.c with only these changes:
 *   - the plant link is two Unix SOCK_SEQPACKET connections to
 *     /run/gridtrip/plant.mech instead of one name_open() connection: one
 *     for commands (send, then wait for the reply: MsgSend), shared by the
 *     threads under a priority inheriting mutex, and one on which the plant
 *     sends its state change notices (the registered pulse on QNX)
 *   - no GPIO lamps (they need the QNX Raspberry Pi build)
 * The GOOSE path, the trip decision and the time stamps are the QNX code.
 *
 * gt-breaker: the breaker IED (XCBR) between the relay and the plant.
 *
 *   goose-rx    SCHED_FIFO 62. Relay GOOSE in: a rising Trip sends OPEN_OWN
 *               to the plant (QNX MsgSend to "gridtrip/plant"), a rising
 *               Close sends CLOSE_OWN, a rising BFTrip sends OPEN_UPSTREAM.
 *               The upstream breaker is closed again only by an operator.
 *   plant-mon   SCHED_FIFO 61. Registers a pulse with the plant
 *               (MsgRegisterEvent + GT_PLANT_MSG_NOTIFY); the plant delivers
 *               it on every breaker state change, this thread then asks the
 *               plant for the state and publishes the breaker GOOSE at once.
 *               A 500 ms receive timeout doubles as a link check; a lost plant
 *               is reconnected with name_open.
 *   goose-retx  SCHED_FIFO 60. Breaker GOOSE retransmission and heartbeat.
 *   main        /dev/gridtrip/breaker (JSON read; open_own, close_own,
 *               close_upstream write) and SIGTERM.
 *
 * Lamps on a Raspberry Pi: -g <own_pin>,<up_pin> drives two BCM2711 GPIO
 * outputs (lamp on = breaker closed; -G for active low relay modules). The
 * x86_64 build has no GPIO: on QEMU the flag is refused, nothing is faked.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/socket.h>
#include <sys/un.h>

#include "gt_gauth.h"
#include "gt_goose.h"
#include "gt_iec.h"
#include "gt_inst.h"
#include "gt_json.h"
#include "gt_msg.h"
#include "gt_rm.h"
#include "gt_secpol.h"
#include "gt_rt.h"

#define PC_PLANT (_PULSE_CODE_MINAVAIL + 0)
#define PC_QUIT  (_PULSE_CODE_MINAVAIL + 1)

static const char *ifname;
static const gt_inst_t *inst;   /* -n: 1 the IED of Q1 (default), 2 the IED of Q2 whose upstream breaker is Q1 (gt_inst.h) */
static const char *opt_key;     /* -K: GOOSE key file */
static int gpio_own = -1, gpio_up = -1, gpio_active_low = 0;

/* ---------------- state ---------------- */
static pthread_mutex_t block;
static int st_own = 1, st_up = 1, st_jam = 0, st_known = 0;
static int64_t st_plant_t;
static atomic_int plant_coid = -1;       /* Linux: the command connection */
static atomic_int plant_link;
static int plant_ntf = -1;               /* Linux: the notice connection (plant-mon thread) */
static pthread_mutex_t mech_lock;        /* one request at a time on the command connection, as one MsgSend */

static int mech_connect(void)
{
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof sa.sun_path, "/run/gridtrip/plant.mech");
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) == -1) { close(fd); return -1; }
    return fd;
}

/* send a request and wait for the reply on one connection: MsgSend */
static int mech_send(int fd, const void *m, size_t ml, void *r, size_t rl)
{
    if (send(fd, m, ml, MSG_NOSIGNAL) != (ssize_t)ml) return -1;
    for (;;) {
        ssize_t g = recv(fd, r, rl, 0);
        if (g < 0 && errno == EINTR) continue;
        return g == (ssize_t)rl ? 0 : -1;
    }
}
static gt_gpub_t gpub;
static atomic_int gpub_ready;   /* the breaker GOOSE starts once the plant has told us the real state */

/* relay GOOSE as last received, per relay: [0] GTRELAY01 (relay a), [1] GTRELAY1B (hot standby relay b).
 * Only the active relay of a pair publishes; each source has its own edges. */
static atomic_int rg_valid[2], rg_trip[2], rg_close[2], rg_bf[2], rg_el[2], rg_lock[2];
static atomic_ullong rg_rx[2];
static atomic_uint rg_stnum[2];
static atomic_llong rg_last_mono[2];

/* operations */
static atomic_ulong n_open_own, n_close_own, n_open_up, n_close_up, n_fail;
typedef struct { gt_seq_t seq; int cmd; int from_goose; int relay; int ok; int64_t plant_t_ns; double goose_to_plant_us; int64_t rx_ns; } lastop_t;
static lastop_t lastop;
static gt_hist_t op_hist;   /* GOOSE in to plant reply, per mechanism command */

static gt_rm_t *rm;
static int node_brk;

/* ---------------- GPIO (Raspberry Pi 4, BCM2711) ---------------- */
#if 0   /* Linux build: no GPIO lamps */
#define BCM2711_GPIO_BASE 0xFE200000UL
static volatile uint32_t *gpio;
static int gpio_init(void)
{
    gpio = mmap_device_memory(NULL, 0x100, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, BCM2711_GPIO_BASE);
    if (gpio == MAP_FAILED) { gpio = NULL; GT_LOGE("GPIO map failed: %s", strerror(errno)); return -1; }
    int pins[2] = { gpio_own, gpio_up };
    for (int k = 0; k < 2; k++) {
        int p = pins[k];
        volatile uint32_t *fsel = gpio + p / 10;
        uint32_t v = *fsel;
        v &= ~(7u << ((p % 10) * 3));
        v |= 1u << ((p % 10) * 3);            /* 001 = output */
        *fsel = v;
    }
    GT_LOGI("GPIO lamps on BCM%d (own) and BCM%d (upstream)%s", gpio_own, gpio_up, gpio_active_low ? ", active low" : "");
    return 0;
}
static void gpio_set(int pin, int on)
{
    if (!gpio || pin < 0) return;
    int level = gpio_active_low ? !on : on;
    gpio[(level ? 0x1C : 0x28) / 4 + pin / 32] = 1u << (pin % 32);   /* GPSET0 / GPCLR0 */
}
#else
static int gpio_init(void)
{
    GT_LOGE("GPIO lamps need the Raspberry Pi (aarch64le) build; this target has no GPIO");
    return -1;
}
static void gpio_set(int pin, int on) { (void)pin; (void)on; }
#endif

/* ---------------- plant link ---------------- */

static void apply_state(const gt_plant_reply_t *r)
{
    pthread_mutex_lock(&block);
    if (inst->n == 2) { st_own = r->q2_closed; st_up = r->own_closed; st_jam = r->q2_jammed; }   /* own Q2, upstream Q1 */
    else { st_own = r->own_closed; st_up = r->up_closed; st_jam = r->jammed; }
    st_plant_t = r->t_ns; st_known = 1;
    int32_t vals[GT_BG_N] = { st_own, st_up, st_jam };
    if (!atomic_load(&gpub_ready)) {
        gt_gpub_cfg_t gc = { inst->brk_gocbref, inst->brk_datset, inst->brk_goid, inst->brk_appid, { 0 }, GT_BG_N,
                             { GT_GV_BOOL, GT_GV_BOOL, GT_GV_BOOL }, 60, -1, 0 };
        memcpy(gc.dst, inst->brk_dst, 6);
        if (gt_gpub_init(&gpub, ifname, &gc, vals) != 0) { GT_LOGE("breaker GOOSE could not start"); exit(1); }
        atomic_store(&gpub_ready, 1);
        GT_LOGI("breaker GOOSE %s started from the plant state", inst->brk_gocbref);
    }
    pthread_mutex_unlock(&block);
    gt_gpub_update(&gpub, vals);
    gpio_set(gpio_own, vals[GT_BG_OWN]);
    gpio_set(gpio_up, vals[GT_BG_UP]);
}

/* Sends one mechanism command (or a status request) to the plant. */
static int plant_cmd(gt_brk_cmd_t cmd, gt_plant_reply_t *r)
{
    int coid = atomic_load(&plant_coid);
    if (coid == -1) return -1;
    /* own and upstream mean this IED's breakers: instance 2 drives Q2 and, as upstream, Q1 */
    uint16_t pc = cmd == GT_BRK_OPEN_OWN ? inst->open_own : cmd == GT_BRK_CLOSE_OWN ? inst->close_own :
                  cmd == GT_BRK_OPEN_UPSTREAM ? inst->open_up : cmd == GT_BRK_CLOSE_UPSTREAM ? inst->close_up : (uint16_t)cmd;
    gt_plant_cmd_msg_t m = { GT_PLANT_MSG_CMD, pc };
    pthread_mutex_lock(&mech_lock);
    int rc = mech_send(coid, &m, sizeof m, r, sizeof *r);
    pthread_mutex_unlock(&mech_lock);
    if (rc == -1) {
        atomic_store(&plant_link, 0);
        return -1;
    }
    return 0;
}

static const char *cmd_name(int c)
{
    switch (c) {
    case GT_BRK_OPEN_OWN: return "open_own";
    case GT_BRK_CLOSE_OWN: return "close_own";
    case GT_BRK_OPEN_UPSTREAM: return "open_upstream";
    case GT_BRK_CLOSE_UPSTREAM: return "close_upstream";
    default: return "status";
    }
}

static int operate(gt_brk_cmd_t cmd, int from_goose, uint64_t rx_cyc, int relay)
{
    gt_plant_reply_t r;
    int ok = plant_cmd(cmd, &r) == 0;
    double us = from_goose ? gt_cyc_to_ns((int64_t)(ClockCycles() - rx_cyc)) / 1000.0 : 0.0;
    switch (cmd) {
    case GT_BRK_OPEN_OWN: atomic_fetch_add(&n_open_own, 1); break;
    case GT_BRK_CLOSE_OWN: atomic_fetch_add(&n_close_own, 1); break;
    case GT_BRK_OPEN_UPSTREAM: atomic_fetch_add(&n_open_up, 1); break;
    case GT_BRK_CLOSE_UPSTREAM: atomic_fetch_add(&n_close_up, 1); break;
    default: break;
    }
    if (!ok) atomic_fetch_add(&n_fail, 1);
    gt_seq_write_begin(&lastop.seq);
    lastop.cmd = cmd; lastop.from_goose = from_goose; lastop.relay = relay; lastop.ok = ok;
    lastop.plant_t_ns = ok ? r.t_ns : -1; lastop.goose_to_plant_us = us;
    lastop.rx_ns = from_goose ? gt_cyc_to_ns((int64_t)rx_cyc) : -1;
    gt_seq_write_end(&lastop.seq);
    if (from_goose && ok) {
        pthread_mutex_lock(&block);
        gt_hist_add(&op_hist, (int64_t)(us * 1000.0));
        pthread_mutex_unlock(&block);
    }
    if (ok) apply_state(&r);
    if (ok) GT_LOGI("%s sent to the plant (%s), %.1f us after the GOOSE", cmd_name(cmd),
                    from_goose ? (relay ? "relay b GOOSE" : "relay a GOOSE") : "operator", us);
    else GT_LOGE("%s could not reach the plant", cmd_name(cmd));
    return ok ? 0 : -1;
}

static void *plant_thread(void *arg)
{
    (void)arg;
    while (!gt_stop) {
        if (atomic_load(&plant_coid) == -1 || !atomic_load(&plant_link)) {
            int old = atomic_exchange(&plant_coid, -1);
            if (old != -1) { pthread_mutex_lock(&mech_lock); close(old); pthread_mutex_unlock(&mech_lock); }
            if (plant_ntf != -1) { close(plant_ntf); plant_ntf = -1; }
            int coid = mech_connect();
            if (coid == -1) { usleep(200000); continue; }
            int ntf = mech_connect();
            if (ntf == -1) { close(coid); usleep(200000); continue; }
            gt_plant_notify_msg_t nm;
            memset(&nm, 0, sizeof nm);
            nm.type = GT_PLANT_MSG_NOTIFY;
            nm.pad = (uint16_t)inst->n;     /* the plant keeps one notice connection per breaker IED */
            gt_plant_reply_t r;
            if (mech_send(ntf, &nm, sizeof nm, &r, sizeof r) == -1) { close(coid); close(ntf); usleep(200000); continue; }
            apply_state(&r);
            plant_ntf = ntf;
            atomic_store(&plant_coid, coid);
            atomic_store(&plant_link, 1);
            GT_LOGI("connected to the plant (/run/gridtrip/plant.mech), state change notices registered");
        }
        struct pollfd pf = { plant_ntf, POLLIN, 0 };
        int pr = poll(&pf, 1, 500);                  /* the 500 ms receive timeout of the QNX thread */
        if (pr > 0) {
            uint16_t nmsg[8];
            ssize_t g = recv(plant_ntf, nmsg, sizeof nmsg, MSG_DONTWAIT);
            while (g > 0) g = recv(plant_ntf, nmsg, sizeof nmsg, MSG_DONTWAIT);   /* coalesce, as pulses would */
            if (g == 0 || (pf.revents & (POLLHUP | POLLERR))) { atomic_store(&plant_link, 0); GT_LOGW("plant link lost, reconnecting"); continue; }
        }
        if (gt_stop) break;
        gt_plant_reply_t r;
        if (plant_cmd(GT_BRK_STATUS, &r) == 0) apply_state(&r);
        else GT_LOGW("plant link lost, reconnecting");
    }
    return NULL;
}

/* ---------------- relay GOOSE ---------------- */

static int prev_trip[2], prev_close[2], prev_bf[2];
static uint64_t goose_rx_cyc;

static void relay_listener(GooseSubscriber s, void *arg)
{
    int k = arg ? 1 : 0;
    if (!GooseSubscriber_isValid(s)) return;
    int32_t trip, close, bf, el, lk;
    if (!gt_gsub_val(s, GT_RG_TRIP, &trip) || !gt_gsub_val(s, GT_RG_CLOSE, &close) || !gt_gsub_val(s, GT_RG_BFTRIP, &bf) ||
        !gt_gsub_val(s, GT_RG_ELEMENT, &el) || !gt_gsub_val(s, GT_RG_LOCKOUT, &lk)) return;
    atomic_store(&rg_trip[k], trip); atomic_store(&rg_close[k], close); atomic_store(&rg_bf[k], bf);
    atomic_store(&rg_el[k], el); atomic_store(&rg_lock[k], lk); atomic_store(&rg_valid[k], 1);
    atomic_fetch_add(&rg_rx[k], 1);
    atomic_store(&rg_stnum[k], GooseSubscriber_getStNum(s));
    atomic_store(&rg_last_mono[k], gt_mono_ns());
    /* Trip and BFTrip act like energised trip coils: on the rising edge, and
     * again on any later frame (retransmission, heartbeat) while the command
     * is still true and that breaker still reports closed and free, e.g. after
     * a jammed mechanism was freed. Close is a pulse: rising edge only. */
    pthread_mutex_lock(&block);
    int own = st_own, up = st_up, jam = st_jam;
    pthread_mutex_unlock(&block);
    static int64_t last_open[2], last_bf[2];
    int64_t now = gt_mono_ns();
    const int64_t again = 200000000LL;    /* a mechanism needs 40 ms to open; repeat at most every 200 ms */
    if (trip && (!prev_trip[k] || (own && !jam && now - last_open[k] > again))) { last_open[k] = now; operate(GT_BRK_OPEN_OWN, 1, goose_rx_cyc, k); }
    if (close && !prev_close[k]) operate(GT_BRK_CLOSE_OWN, 1, goose_rx_cyc, k);
    if (bf && (!prev_bf[k] || (up && now - last_bf[k] > again))) { last_bf[k] = now; operate(GT_BRK_OPEN_UPSTREAM, 1, goose_rx_cyc, k); }
    prev_trip[k] = trip; prev_close[k] = close; prev_bf[k] = bf;
}

static void *goose_rx_thread(void *arg)
{
    (void)arg;
    gt_l2_t l2;
    if (gt_l2_open(&l2, ifname, GT_GOOSE_ETHERTYPE)) exit(1);
    GooseReceiver gr = GooseReceiver_create();
    static const gt_gv_type_t types[GT_RG_N] = { GT_GV_BOOL, GT_GV_BOOL, GT_GV_BOOL, GT_GV_INT32, GT_GV_BOOL };
    uint8_t dst[6], dstb[6];
    memcpy(dst, inst->relay_dst, 6);
    memcpy(dstb, inst->relayb_dst, 6);
    GooseSubscriber s = gt_gsub_create(inst->relay_gocbref, inst->relay_appid, dst, GT_RG_N, types, relay_listener, NULL);
    GooseReceiver_addSubscriber(gr, s);
    {   /* the hot standby relay (gt-relay -R standby) publishes on its own control block */
        GooseSubscriber sb = gt_gsub_create(inst->relayb_gocbref, inst->relayb_appid, dstb, GT_RG_N, types, relay_listener, (void *)1);
        GooseReceiver_addSubscriber(gr, sb);
    }
    GT_LOGI("relay GOOSE subscriber on %s: %s and its standby %s", ifname, inst->relay_gocbref, inst->relayb_gocbref);
    while (!gt_stop) {
        if (gt_l2_wait(&l2, 100) <= 0) continue;
        int n;
        while ((n = gt_l2_recv(&l2)) > 0) {
            goose_rx_cyc = ClockCycles();
            if (gt_gauth_check(l2.buf, n)) GooseReceiver_handleMessage(gr, l2.buf, n);
        }
    }
    gt_l2_close(&l2);
    return NULL;
}

/* ---------------- /dev/gridtrip/breaker ---------------- */

static int render(void *ctx, char *buf, int cap)
{
    (void)ctx;
    pthread_mutex_lock(&block);
    int own = st_own, up = st_up, jam = st_jam, known = st_known;
    int64_t pt = st_plant_t;
    uint64_t opn = op_hist.n;
    double opmax = op_hist.max_ns / 1000.0, op99 = gt_hist_pct_us(&op_hist, 99.0);
    pthread_mutex_unlock(&block);
    lastop_t lo;
    unsigned v;
    do { v = gt_seq_read_begin(&lastop.seq); memcpy(&lo, &lastop, sizeof lo); } while (gt_seq_read_retry(&lastop.seq, v));

    gt_json_t j;
    gt_json_init(&j, buf, cap);
    gt_json_obj(&j);
    GJ_INT(&j, "own_closed", own);
    GJ_INT(&j, "up_closed", up);
    GJ_INT(&j, "jammed", jam);
    GJ_INT(&j, "state_known", known);
    GJ_INT(&j, "plant_link", atomic_load(&plant_link));
    GJ_INT(&j, "plant_t_ns", pt);
    for (int k = 0; k < 2; k++) {
        int64_t age = atomic_load(&rg_valid[k]) ? gt_mono_ns() - atomic_load(&rg_last_mono[k]) : -1;
        gt_json_key(&j, k ? "relay_goose_b" : "relay_goose"); gt_json_obj(&j);
        GJ_INT(&j, "valid", atomic_load(&rg_valid[k]) && age >= 0 && age < 2LL * GT_GOOSE_TAL_MS * 1000000LL);
        GJ_UINT(&j, "rx", atomic_load(&rg_rx[k]));
        GJ_UINT(&j, "st_num", atomic_load(&rg_stnum[k]));
        GJ_NUM(&j, "age_ms", age >= 0 ? age / 1e6 : -1.0, 1);
        GJ_INT(&j, "trip", atomic_load(&rg_trip[k])); GJ_INT(&j, "close", atomic_load(&rg_close[k]));
        GJ_INT(&j, "bf_trip", atomic_load(&rg_bf[k])); GJ_INT(&j, "element", atomic_load(&rg_el[k]));
        GJ_INT(&j, "lockout", atomic_load(&rg_lock[k]));
        gt_json_end(&j);
    }
    gt_json_key(&j, "ops"); gt_json_obj(&j);
    GJ_UINT(&j, "open_own", atomic_load(&n_open_own)); GJ_UINT(&j, "close_own", atomic_load(&n_close_own));
    GJ_UINT(&j, "open_upstream", atomic_load(&n_open_up)); GJ_UINT(&j, "close_upstream", atomic_load(&n_close_up));
    GJ_UINT(&j, "failed", atomic_load(&n_fail));
    gt_json_end(&j);
    gt_json_key(&j, "last_op");
    if (lo.cmd) {
        gt_json_obj(&j);
        GJ_STR(&j, "cmd", cmd_name(lo.cmd));
        GJ_STR(&j, "source", lo.from_goose ? "relay_goose" : "operator");
        if (lo.from_goose) GJ_STR(&j, "relay", lo.relay ? "b" : "a");
        GJ_INT(&j, "ok", lo.ok);
        GJ_INT(&j, "plant_t_ns", lo.plant_t_ns);
        if (lo.from_goose) GJ_NUM(&j, "goose_to_plant_us", lo.goose_to_plant_us, 1);
        if (lo.from_goose) GJ_INT(&j, "goose_rx_mono_ns", lo.rx_ns);   /* ClockCycles as ns at the frame read */
        gt_json_end(&j);
    } else gt_json_null(&j);
    gt_json_key(&j, "goose_to_plant_us"); gt_json_obj(&j);
    GJ_NUM(&j, "max", opmax, 1); GJ_NUM(&j, "p99", op99, 0); GJ_UINT(&j, "n", opn);
    gt_json_end(&j);
    gt_json_key(&j, "goose"); gt_json_obj(&j);
    GJ_INT(&j, "started", atomic_load(&gpub_ready));
    GJ_UINT(&j, "tx", atomic_load(&gpub.tx)); GJ_UINT(&j, "changes", atomic_load(&gpub.changes));
    gt_json_end(&j);
    gt_json_key(&j, "gpio"); gt_json_obj(&j);
    GJ_INT(&j, "enabled", gpio_own >= 0);
    GJ_INT(&j, "own_pin", gpio_own); GJ_INT(&j, "up_pin", gpio_up);
    gt_json_end(&j);
    gt_gauth_json(&j);
    gt_rm_cmd_json(rm, node_brk, &j);
    gt_json_end(&j);
    return gt_json_len(&j);
}

static int command(void *ctx, const char *line, char *why, int wl)
{
    (void)ctx;
    gt_brk_cmd_t c;
    if (!strcmp(line, "close_upstream")) c = GT_BRK_CLOSE_UPSTREAM;
    else if (!strcmp(line, "open_own")) c = GT_BRK_OPEN_OWN;
    else if (!strcmp(line, "close_own")) c = GT_BRK_CLOSE_OWN;
    else { snprintf(why, wl, "Use open_own, close_own or close_upstream."); return EINVAL; }
    if (!atomic_load(&plant_link)) { snprintf(why, wl, "The breaker has no link to the plant, so it cannot operate."); return EIO; }
    if (operate(c, 0, 0, 0) != 0) { snprintf(why, wl, "The plant did not answer the breaker command."); return EIO; }
    if (inst->n == 2) snprintf(why, wl, "%s %s sent by the operator.", c == GT_BRK_CLOSE_UPSTREAM ? "Feeder breaker Q1" : "Sectionalising breaker Q2",
                               c == GT_BRK_OPEN_OWN ? "open" : "close");
    else snprintf(why, wl, c == GT_BRK_CLOSE_UPSTREAM ? "Upstream breaker close sent by the operator." :
                           c == GT_BRK_OPEN_OWN ? "Feeder breaker open sent by the operator." : "Feeder breaker close sent by the operator.");
    return 0;
}

/* ---------------- main ---------------- */

static void usage(void)
{
    fprintf(stderr,
        "usage: gt-breaker -i <ifname> [-n 1|2] [-g own_pin,up_pin] [-G] [-K key_file] [-v]\n"
        "  -i  network interface for GOOSE (vtnet0 on QEMU)\n"
        "  -g  Raspberry Pi only: BCM GPIO numbers of the own and upstream breaker lamps\n"
        "  -G  GPIO outputs are active low (typical relay modules)\n"
        "  -n  IED instance: 1 Q1's (default), 2 Q2's on the sectionalised feeder (relay GOOSE GTRELAY02 in,\n"
        "      GTBRK02 out, /dev/gridtrip/breaker2; own breaker Q2, upstream breaker Q1)\n"
        "  -K  GOOSE key file: sign the breaker GOOSE, act only on signed relay GOOSE\n"
        "  -v  also log to stderr\n");
    exit(2);
}

int main(int argc, char **argv)
{
    int c, opt_inst = 1;
    while ((c = getopt(argc, argv, "i:g:Gn:K:v")) != -1) {
        switch (c) {
        case 'n': opt_inst = atoi(optarg); break;
        case 'i': ifname = optarg; break;
        case 'g': if (sscanf(optarg, "%d,%d", &gpio_own, &gpio_up) != 2 || gpio_own < 0 || gpio_up < 0 || gpio_own > 57 || gpio_up > 57) usage(); break;
        case 'G': gpio_active_low = 1; break;
        case 'K': opt_key = optarg; break;
        case 'v': gt_log_stderr = 1; break;
        default: usage();
        }
    }
    inst = gt_inst_get(opt_inst);
    if (!ifname || !inst) usage();
    gt_rt_init();
    gt_log_init(inst->n == 2 ? "gt-breaker2" : "gt-breaker");
    if (opt_key && gt_gauth_load(opt_key) != 0) return 1;
    {
        uint16_t ids[2] = { inst->relay_appid, inst->relayb_appid };
        gt_gauth_rx_appids(ids, 2);
    }
    gt_signals_block();
    GT_LOGI("housekeeping threads on cpu mask 0x%x", gt_housekeeping_cpus());
    gt_mutex_init_pi(&block);
    gt_mutex_init_pi(&mech_lock);
    gt_hist_reset(&op_hist);
    if (gpio_own >= 0 && gpio_init() != 0) return 1;

    rm = gt_rm_create();
    if (!rm) return 1;
    node_brk = gt_rm_add_node(rm, inst->dev_breaker, render, command, NULL);
    if (node_brk < 0) return 1;
    gt_rm_set_gate(rm, node_brk, gt_secpol_gate_breaker);   /* S4: writes need a policy permission */

    pthread_t tp, tg;
    if (gt_thread_start(&tp, "plant-mon", 61, -1, plant_thread, NULL)) return 1;
    if (gt_thread_start(&tg, "goose-rx", 62, -1, goose_rx_thread, NULL)) return 1;
    GT_LOGI("gt-breaker instance %d running on %s: relay GOOSE %s in, %s out", inst->n, ifname, inst->relay_gocbref, inst->brk_gocbref);

    gt_signals_main();
    gt_rm_run(rm);
    GT_LOGI("gt-breaker stopping");
    gt_stop = 1;
    pthread_join(tg, NULL);
    pthread_join(tp, NULL);
    if (atomic_load(&gpub_ready)) gt_gpub_stop(&gpub);
    return 0;
}
