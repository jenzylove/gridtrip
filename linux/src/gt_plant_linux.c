/*
 * gt-plant, Linux build (docs/notes/linux-compare.md). This file is
 * src/qnx/plant/gt_plant.c with only these changes:
 *   - the 250 us sample timer is a timerfd (CLOCK_MONOTONIC, hrtimer based,
 *     no tick rounding) read by the sample thread, instead of a QNX high
 *     resolution timer delivering a pulse; -T has no tick timer to fall to
 *   - the breaker mechanism server is a Unix SOCK_SEQPACKET socket
 *     /run/gridtrip/plant.mech instead of name_attach("gridtrip/plant");
 *     a state change notice is a 2 byte message sent without blocking
 *     (MSG_DONTWAIT) instead of MsgDeliverEvent(). The server thread runs
 *     at SCHED_FIFO 62, the breaker's GOOSE thread priority, since a Linux
 *     socket has no QNX style priority inheritance from the client.
 * Everything else, the model, the sample loop, lateness counting and the SV
 * publisher, is the QNX code.
 *
 * gt-plant: the primary plant (feeder model) and its merging unit.
 *
 *   sample thread   SCHED_FIFO 60, pinned. A CLOCK_MONOTONIC high resolution
 *                   timer (timer tolerance 1 ns, so the timer hardware is
 *                   programmed for each expiry instead of waiting for the 1 ms
 *                   system tick) delivers a pulse every 250 us (SIGEV_PULSE);
 *                   each pulse steps the
 *                   feeder model one sample and publishes one IEC 61850-9-2LE
 *                   SV frame (IA IB IC IN VA VB VC VN). Lateness of each
 *                   sample is measured with ClockCycles against its nominal
 *                   release instant.
 *   breaker server  name_attach("gridtrip/plant"): typed messages from
 *                   gt-breaker open and close the breaker mechanisms; the
 *                   plant MsgDeliverEvent()s a registered pulse to the
 *                   breaker whenever a breaker changes state.
 *   main            resource manager /dev/gridtrip/plant (JSON read, text
 *                   commands write) and SIGTERM handling.
 *
 * The model is owned by the sample thread; the other threads touch it only
 * under a priority inheriting mutex, for a few microseconds per command.
 */
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <poll.h>
#include <sys/neutrino.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <sys/un.h>

#include "grid.h"
#include "gt_goose.h"
#include "gt_iec.h"
#include "gt_json.h"
#include "gt_msg.h"
#include "gt_rm.h"
#include "gt_secpol.h"
#include "gt_rt.h"
#include <sys/stat.h>

#define PC_TICK  (_PULSE_CODE_MINAVAIL + 0)
#define PC_QUIT  (_PULSE_CODE_MINAVAIL + 1)
/* When the sample thread falls behind (the host stalled it), it catches up
 * by sending every due sample back to back, as long as the oldest is at most
 * opt_catchup samples old (default one cycle, 20 ms). Older samples are still
 * stepped (the model stays on the 250 us grid) but not sent, and are counted
 * as skipped. A late sample keeps the waveform whole for the relay; a skipped
 * one leaves a gap it sees as lost. */

/* ---------------- configuration ---------------- */
static const char *ifname;
static int  opt_cpu = -1, opt_prio = 60, opt_tick_timer = 0, opt_catchup = GT_SPC, opt_spin = 0;
static atomic_int spin_quit;
static uint32_t opt_seed = 1;
static double opt_sect = 0.0;        /* -Q: sectionalising breaker Q2 at this fraction of the line, 0 = single breaker */

/* ---------------- model, under glock ---------------- */
static pthread_mutex_t glock;
static gt_grid_t *grid;
static gt_grid_cfg_t gcfg;
static int64_t t_model;              /* time of the next sample */
static int jammed;
static double load_mva;
static gt_fault_t fault_now;         /* parameters of the last fault command (type NONE after clear/reset) */
/* breaker IEDs registered for state change pulses: slot 0 Q1's, slot 1 Q2's */
static int notify_fd[2];               /* Linux: the breaker IED's notice connection */
static int notify_set[2];
static void notify_send(int fd)
{
    uint16_t m = GT_PLANT_MSG_NOTIFY;
    send(fd, &m, sizeof m, MSG_DONTWAIT | MSG_NOSIGNAL);   /* never blocks, as MsgDeliverEvent */
}
static uint32_t brk_changes;
static int own_now = 1, up_now = 1, q2_now = 1;
static int jammed2;

/* ---------------- SV ---------------- */
static SVPublisher svp;
#define MAX_ASDU 8                   /* IEC 61850-9-2 allows up to 8 ASDUs per APDU */
static int opt_asdu = 1;             /* ASDUs per frame: 1 is 9-2LE; more cut the per frame cost on slow hosts */
static SVPublisher_ASDU asdu[MAX_ASDU];
static int sv_idx[MAX_ASDU][GT_SV_NVAL], sv_q[MAX_ASDU][GT_SV_NVAL];
/* second merging unit at CT2 (GTMU02), sectionalised feeder only */
static SVPublisher svp2;
static SVPublisher_ASDU asdu2[MAX_ASDU];
static int sv2_idx[MAX_ASDU][GT_SV_NVAL], sv2_q[MAX_ASDU][GT_SV_NVAL];

/* ---------------- statistics, written by the sample thread only ---------------- */
static gt_hist_t late_hist;          /* release to SV frame sent */
static gt_hist_t wake_hist;          /* release to the sample thread running (timer + scheduling) */
static gt_hist_t step_hist;          /* model step */
static gt_hist_t pub_hist;           /* SV encode and send (write to BPF) */
static atomic_int stats_reset_req;
typedef struct {
    gt_seq_t seq;
    int64_t t_ns, fault_t_ns, last_fault_t_ns, max_late_ns;
    gt_fault_t fault;
    int own, up, jam, fault_active, breaker_link;
    double i_rms[3], v_rms[3], load_mva;
    int q2, jam2, breaker2_link;                  /* sectionalised feeder */
    int64_t dark_tap_ns, dark_far_ns;             /* model time each section lost supply, -1 while supplied */
    double i2_rms[3], v2_rms[3], tap_rms[3], tap_mva;
    uint64_t sv2_frames;
    uint64_t samples, late, skipped, sv_frames;
    uint32_t changes;
} snap_t;
static snap_t snap;

static int64_t c0;                   /* ClockCycles of the release of sample 0 */
static int chid_tick = -1, coid_tick = -1;
static int tick_fd = -1;             /* Linux: timerfd */

static int64_t release_cyc(int64_t n)
{
    int64_t cps = (int64_t)gt_cps();
    return c0 + (n / GT_SV_SMPCNT_WRAP) * cps + (n % GT_SV_SMPCNT_WRAP) * cps / GT_SV_SMPCNT_WRAP;
}

static SVPublisher sv_make(const char *svid, uint16_t appid, const uint8_t dst[6], SVPublisher_ASDU *as,
                           int idx[][GT_SV_NVAL], int q[][GT_SV_NVAL])
{
    CommParameters cp;
    memset(&cp, 0, sizeof cp);
    cp.appId = appid;
    cp.vlanPriority = GT_SV_VLAN_PRIO;
    cp.vlanId = GT_SV_VLAN_ID;
    memcpy(cp.dstAddress, dst, 6);
    SVPublisher p = SVPublisher_create(&cp, ifname);
    if (!p) { GT_LOGE("SV publisher %s on %s failed", svid, ifname); exit(1); }
    for (int a = 0; a < opt_asdu; a++) {
        as[a] = SVPublisher_addASDU(p, svid, NULL, GT_SV_CONFREV);
        for (int k = 0; k < GT_SV_NVAL; k++) {
            idx[a][k] = SVPublisher_ASDU_addINT32(as[a]);
            q[a][k] = SVPublisher_ASDU_addQuality(as[a]);
        }
    }
    SVPublisher_setupComplete(p);                /* allocates the frame; setters below write into it */
    for (int a = 0; a < opt_asdu; a++) {
        SVPublisher_ASDU_setSmpSynch(as[a], IEC61850_SV_SMPSYNC_NOT_SYNCHRONIZED);
        for (int k = 0; k < GT_SV_NVAL; k++) SVPublisher_ASDU_setQuality(as[a], q[a][k], 0);
    }
    return p;
}

static void sv_setup(void)
{
    uint8_t dst[6] = GT_SV_DST;
    svp = sv_make(GT_SV_ID, GT_SV_APPID, dst, asdu, sv_idx, sv_q);
    if (opt_sect > 0.0) {
        uint8_t dst2[6] = GT_SV2_DST;
        svp2 = sv_make(GT_SV2_ID, GT_SV2_APPID, dst2, asdu2, sv2_idx, sv2_q);
    }
}

/* one ASDU, 9-2LE order IA IB IC IN VA VB VC VN */
static void sv_fill(SVPublisher_ASDU a_, const int *ix, const float i[3], const float v[3], uint16_t cnt);

static int32_t sat32(double x)
{
    if (x > 2147483647.0) return 2147483647;
    if (x < -2147483648.0) return (-2147483647 - 1);
    return (int32_t)lrint(x);
}

/* ---------------- sample thread ---------------- */

static void *sample_thread(void *arg)
{
    (void)arg;
    double acc_i[3] = {0}, acc_v[3] = {0}, rms_i[3] = {0}, rms_v[3] = {0};
    double acc_i2[3] = {0}, acc_v2[3] = {0}, rms_i2[3] = {0}, rms_v2[3] = {0};
    int acc_n = 0;
    uint64_t frames2 = 0;
    int q2_prev = 1, jam2_prev = 0;
    int64_t dark_tap = -1, dark_far = -1;
    int64_t n = 0;
    uint64_t samples = 0, late = 0, skipped = 0, frames = 0;
    int fill = 0;
    int64_t max_late = 0;
    int own_prev = 1, up_prev = 1, jam_prev = 0;

    if (opt_spin) {
        /* spin pacing: this thread owns its CPU (runmask) and busy waits on
         * ClockCycles for each sample's absolute release instant; no timer,
         * no interrupt, no wakeup in the sample path */
        c0 = (int64_t)ClockCycles() + gt_ns_to_cyc(GT_TS_NS);
        GT_LOGI("spin pacing on cpu %d: 250 us period from ClockCycles, priority %d", opt_cpu, opt_prio);
    } else {
        /* Linux: a timerfd is an hrtimer, programmed for each expiry (no tick rounding) */
        tick_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
        if (tick_fd == -1) { GT_LOGE("timerfd_create: %s", strerror(errno)); exit(1); }
        if (opt_tick_timer) GT_LOGW("-T: Linux has no tick timer to fall back to; the high resolution timer is used");
        struct itimerspec it = { .it_value = { 0, GT_TS_NS }, .it_interval = { 0, GT_TS_NS } };
        c0 = (int64_t)ClockCycles() + gt_ns_to_cyc(GT_TS_NS);
        if (timerfd_settime(tick_fd, 0, &it, NULL) == -1) {
            GT_LOGE("timerfd_settime: %s", strerror(errno)); exit(1);
        }
        GT_LOGI("sample timer armed: 250 us period, timerfd (high resolution), thread priority %d", opt_prio);
    }

    for (;;) {
        if (opt_spin) {
            if (atomic_load_explicit(&spin_quit, memory_order_relaxed)) break;
            int64_t due = release_cyc(n);
            while ((int64_t)ClockCycles() < due) ;    /* pace: no system call */
        } else {
            uint64_t expirations;
            if (read(tick_fd, &expirations, sizeof expirations) != (ssize_t)sizeof expirations) continue;
            if (atomic_load_explicit(&spin_quit, memory_order_relaxed)) break;
        }

        if (atomic_exchange(&stats_reset_req, 0)) {
            gt_hist_reset(&late_hist); gt_hist_reset(&wake_hist); gt_hist_reset(&step_hist); gt_hist_reset(&pub_hist);
            late = 0; max_late = 0; skipped = 0;
        }
        int64_t now = (int64_t)ClockCycles();
        if (now < release_cyc(n)) continue;          /* not due yet */
        gt_hist_add(&wake_hist, gt_cyc_to_ns(now - release_cyc(n)));
        int64_t last_due = n;
        while (release_cyc(last_due + 1) <= now) last_due++;
        if (last_due - n > GT_SV_SMPCNT_WRAP) {       /* stalled for over a second: jump, one long model step */
            skipped += (uint64_t)(last_due - opt_catchup - n);
            n = last_due - opt_catchup;
        }
        for (; n <= last_due; n++) {
            int send = last_due - n < opt_catchup;
            float i[3], v[3], i2[3] = { 0, 0, 0 }, v2[3] = { 0, 0, 0 };
            int own, up, q2 = 0;
            double tap[3] = { 0, 0, 0 };
            int64_t t = n * GT_TS_NS;

            uint64_t c_a = ClockCycles();
            pthread_mutex_lock(&glock);
            gt_grid_step(grid, t, i, &own, &up);
            gt_grid_bus_voltage(grid, v);
            if (svp2) {
                gt_grid_q2_sample(grid, i2, &q2);
                gt_grid_q2_voltage(grid, v2);
                gt_grid_steady_rms_tap(grid, tap);
            }
            int fa = gt_grid_fault_active(grid);
            int64_t ft = gt_grid_fault_inception_ns(grid);
            int jam = jammed, jam2 = jammed2;
            double lm = load_mva, tm = svp2 ? gt_grid_tap_load_mva(grid) : 0.0;
            t_model = t + GT_TS_NS;
            own_now = own; up_now = up; q2_now = q2;
            if (own != own_prev || up != up_prev || jam != jam_prev || q2 != q2_prev || jam2 != jam2_prev) {
                brk_changes++;
                for (int b = 0; b < 2; b++) if (notify_set[b]) notify_send(notify_fd[b]);
            }
            uint32_t chg = brk_changes;
            int link = notify_set[0], link2 = notify_set[1];
            pthread_mutex_unlock(&glock);
            own_prev = own; up_prev = up; jam_prev = jam; q2_prev = q2; jam2_prev = jam2;
            /* homes (gcfg.tap_homes, far_homes): a section is dark from the sample its supply breaker's
             * auxiliary contact reports open (the source breaker or Q1; Q2 too beyond Q2) */
            if (svp2) {
                int tap_fed = own && up, far_fed = tap_fed && q2;
                if (tap_fed) dark_tap = -1; else if (dark_tap < 0) dark_tap = t;
                if (far_fed) dark_far = -1; else if (dark_far < 0) dark_far = t;
            }
            uint64_t c_b = ClockCycles();

            /* RMS over every model sample, sent or not */
            for (int k = 0; k < 3; k++) {
                acc_i[k] += (double)i[k] * i[k]; acc_v[k] += (double)v[k] * v[k];
                acc_i2[k] += (double)i2[k] * i2[k]; acc_v2[k] += (double)v2[k] * v2[k];
            }
            acc_n++;
            if (acc_n == GT_SPC) {
                for (int k = 0; k < 3; k++) {
                    rms_i[k] = sqrt(acc_i[k] / GT_SPC); rms_v[k] = sqrt(acc_v[k] / GT_SPC); acc_i[k] = acc_v[k] = 0;
                    rms_i2[k] = sqrt(acc_i2[k] / GT_SPC); rms_v2[k] = sqrt(acc_v2[k] / GT_SPC); acc_i2[k] = acc_v2[k] = 0;
                }
                acc_n = 0;
            }
            int slot = (int)(n % opt_asdu);
            if (!send) { skipped++; skipped += (uint64_t)fill; fill = 0; continue; }
            if (slot != fill) { skipped++; continue; }   /* frames stay aligned on smpCnt; wait for slot 0 */
            /* SV ASDU: 9-2LE order IA IB IC IN VA VB VC VN; CT2 the same in GTMU02 */
            sv_fill(asdu[slot], sv_idx[slot], i, v, (uint16_t)(n % GT_SV_SMPCNT_WRAP));
            if (svp2) sv_fill(asdu2[slot], sv2_idx[slot], i2, v2, (uint16_t)(n % GT_SV_SMPCNT_WRAP));
            fill++;
            gt_hist_add(&step_hist, gt_cyc_to_ns((int64_t)(c_b - c_a)));
            if (fill < opt_asdu) continue;               /* frame not full yet */
            fill = 0;
            SVPublisher_publish(svp);
            if (svp2) { SVPublisher_publish(svp2); frames2++; }   /* lateness below counts both frames sent */
            uint64_t c_c = ClockCycles();
            gt_hist_add(&pub_hist, gt_cyc_to_ns((int64_t)(c_c - c_b)));
            frames++;
            for (int64_t m = n - opt_asdu + 1; m <= n; m++) {   /* every sample in the frame left now */
                int64_t lat = gt_cyc_to_ns((int64_t)c_c - release_cyc(m));
                gt_hist_add(&late_hist, lat);
                if (lat > max_late) max_late = lat;
                if (lat > GT_TS_NS) late++;
                samples++;
            }


            gt_seq_write_begin(&snap.seq);
            snap.t_ns = t; snap.own = own; snap.up = up; snap.jam = jam; snap.fault_active = fa;
            snap.fault_t_ns = fa ? ft : -1; snap.last_fault_t_ns = ft; snap.load_mva = lm;
            snap.fault = fault_now; snap.samples = samples; snap.sv_frames = frames;
            snap.late = late; snap.skipped = skipped; snap.max_late_ns = max_late; snap.changes = chg;
            snap.breaker_link = link;
            for (int k = 0; k < 3; k++) { snap.i_rms[k] = rms_i[k]; snap.v_rms[k] = rms_v[k]; }
            snap.q2 = q2; snap.jam2 = jam2; snap.breaker2_link = link2; snap.tap_mva = tm; snap.sv2_frames = frames2;
            snap.dark_tap_ns = dark_tap; snap.dark_far_ns = dark_far;
            for (int k = 0; k < 3; k++) { snap.i2_rms[k] = rms_i2[k]; snap.v2_rms[k] = rms_v2[k]; snap.tap_rms[k] = tap[k]; }
            gt_seq_write_end(&snap.seq);
        }
    }
    if (!opt_spin) close(tick_fd);
    return NULL;
}

static void sv_fill(SVPublisher_ASDU a_, const int *ix, const float i[3], const float v[3], uint16_t cnt)
{
    double in = (double)i[0] + i[1] + i[2], vn = (double)v[0] + v[1] + v[2];
    SVPublisher_ASDU_setINT32(a_, ix[0], sat32(i[0] * GT_SV_I_SCALE));
    SVPublisher_ASDU_setINT32(a_, ix[1], sat32(i[1] * GT_SV_I_SCALE));
    SVPublisher_ASDU_setINT32(a_, ix[2], sat32(i[2] * GT_SV_I_SCALE));
    SVPublisher_ASDU_setINT32(a_, ix[3], sat32(in * GT_SV_I_SCALE));
    SVPublisher_ASDU_setINT32(a_, ix[4], sat32(v[0] * GT_SV_V_SCALE));
    SVPublisher_ASDU_setINT32(a_, ix[5], sat32(v[1] * GT_SV_V_SCALE));
    SVPublisher_ASDU_setINT32(a_, ix[6], sat32(v[2] * GT_SV_V_SCALE));
    SVPublisher_ASDU_setINT32(a_, ix[7], sat32(vn * GT_SV_V_SCALE));
    SVPublisher_ASDU_setSmpCnt(a_, cnt);
}

/* ---------------- breaker message server ---------------- */

static void fill_reply(gt_plant_reply_t *r)
{
    r->own_closed = own_now; r->up_closed = up_now; r->jammed = jammed;
    r->fault_active = gt_grid_fault_active(grid);
    r->t_ns = t_model; r->changes = brk_changes; r->pad = 0;
    r->has_q2 = gt_grid_has_q2(grid); r->q2_closed = r->has_q2 ? q2_now : 0; r->q2_jammed = jammed2; r->pad2 = 0;
}

static void handle(int fd, const char *m, ssize_t len)
{
    uint16_t type;
    if (len < (ssize_t)sizeof type) return;
    memcpy(&type, m, sizeof type);
    gt_plant_reply_t r;
    if (type == GT_PLANT_MSG_CMD && len >= (ssize_t)sizeof(gt_plant_cmd_msg_t)) {
        gt_plant_cmd_msg_t cmd;
        memcpy(&cmd, m, sizeof cmd);
        pthread_mutex_lock(&glock);
        int64_t t = t_model;
        switch (cmd.cmd) {
        case GT_BRK_OPEN_OWN:       gt_grid_cmd(grid, t, 1, 0, 0); break;
        case GT_BRK_CLOSE_OWN:      gt_grid_cmd(grid, t, 0, 1, 0); break;
        case GT_BRK_OPEN_UPSTREAM:  gt_grid_cmd(grid, t, 0, 0, 1); break;
        case GT_BRK_CLOSE_UPSTREAM: gt_grid_close_upstream(grid, t); break;
        case GT_BRK_OPEN_Q2:        gt_grid_cmd_q2(grid, t, 1, 0); break;
        case GT_BRK_CLOSE_Q2:       gt_grid_cmd_q2(grid, t, 0, 1); break;
        default: break;
        }
        fill_reply(&r);
        pthread_mutex_unlock(&glock);
        if (cmd.cmd != GT_BRK_STATUS) GT_LOGI("breaker mechanism command %u at t=%lld ns", cmd.cmd, (long long)t);
        send(fd, &r, sizeof r, MSG_NOSIGNAL);      /* MsgReply */
    } else if (type == GT_PLANT_MSG_NOTIFY && len >= 4) {
        uint16_t inst_n;
        memcpy(&inst_n, m + 2, sizeof inst_n);
        pthread_mutex_lock(&glock);
        int b = inst_n == 2 ? 1 : 0;
        notify_fd[b] = fd; notify_set[b] = 1;
        fill_reply(&r);
        pthread_mutex_unlock(&glock);
        GT_LOGI("breaker IED %d registered for state change notices", b + 1);
        send(fd, &r, sizeof r, MSG_NOSIGNAL);
    }
}

static void *server_thread(void *arg)
{
    (void)arg;
    const char *path = "/run/gridtrip/plant.mech";
    mkdir("/run/gridtrip", 0700);
    int lfd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", path);
    unlink(path);
    if (lfd == -1 || bind(lfd, (struct sockaddr *)&sa, sizeof sa) == -1 || listen(lfd, 8) == -1) {
        GT_LOGE("breaker mechanism server %s: %s", path, strerror(errno));
        return NULL;
    }
    chmod(path, 0600);
    GT_LOGI("breaker mechanism server registered as %s", path);
    enum { MAXC = 16 };
    int cfd[MAXC], ncl = 0;
    struct pollfd pf[1 + MAXC];
    for (;;) {
        pf[0] = (struct pollfd){ lfd, POLLIN, 0 };
        for (int i = 0; i < ncl; i++) pf[1 + i] = (struct pollfd){ cfd[i], POLLIN, 0 };
        if (poll(pf, (nfds_t)(1 + ncl), -1) < 0) { if (errno == EINTR) continue; GT_LOGE("poll: %s", strerror(errno)); break; }
        for (int i = ncl - 1; i >= 0; i--) {
            if (!pf[1 + i].revents) continue;
            char m[128];
            ssize_t g = recv(cfd[i], m, sizeof m, MSG_DONTWAIT);
            if (g < 0 && (errno == EAGAIN || errno == EINTR)) continue;
            if (g <= 0) {                           /* the client went away: as _PULSE_CODE_DISCONNECT */
                pthread_mutex_lock(&glock);
                for (int b = 0; b < 2; b++)
                    if (notify_set[b] && notify_fd[b] == cfd[i]) { notify_set[b] = 0; GT_LOGI("breaker IED %d disconnected", b + 1); }
                pthread_mutex_unlock(&glock);
                close(cfd[i]);
                cfd[i] = cfd[--ncl];
                continue;
            }
            handle(cfd[i], m, g);
        }
        if (pf[0].revents & POLLIN) {
            int fd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
            if (fd >= 0) { if (ncl < MAXC) cfd[ncl++] = fd; else close(fd); }
        }
    }
    close(lfd);
    return NULL;
}

/* ---------------- /dev/gridtrip/plant ---------------- */

static gt_rm_t *rm;
static int node_plant;

static int render(void *ctx, char *buf, int cap)
{
    (void)ctx;
    snap_t s;
    unsigned v;
    do { v = gt_seq_read_begin(&snap.seq); memcpy(&s, &snap, sizeof s); } while (gt_seq_read_retry(&snap.seq, v));
    gt_json_t j;
    gt_json_init(&j, buf, cap);
    gt_json_obj(&j);
    GJ_INT(&j, "t_ns", s.t_ns);
    GJ_INT(&j, "own_closed", s.own);
    GJ_INT(&j, "up_closed", s.up);
    GJ_INT(&j, "jammed", s.jam);
    GJ_INT(&j, "fault_active", s.fault_active);
    GJ_INT(&j, "fault_t_ns", s.fault_t_ns);
    GJ_INT(&j, "last_fault_t_ns", s.last_fault_t_ns);
    gt_json_key(&j, "fault");
    if (s.fault_active && s.fault.type != GT_FT_NONE) {
        static const char *tn[] = { "NONE", "3PH", "AG", "BG", "CG", "AB", "BC", "CA" };
        gt_json_obj(&j);
        GJ_STR(&j, "type", tn[s.fault.type]);
        GJ_NUM(&j, "location", s.fault.location, 3);
        GJ_NUM(&j, "rf_ohm", s.fault.r_fault_ohm, 3);
        GJ_INT(&j, "permanent", s.fault.permanent);
        gt_json_end(&j);
    } else gt_json_null(&j);
    gt_json_key(&j, "i_rms"); gt_json_arr(&j); for (int k = 0; k < 3; k++) gt_json_num(&j, s.i_rms[k], 1); gt_json_end(&j);
    gt_json_key(&j, "v_rms"); gt_json_arr(&j); for (int k = 0; k < 3; k++) gt_json_num(&j, s.v_rms[k], 1); gt_json_end(&j);
    GJ_NUM(&j, "load_mva", s.load_mva, 2);
    GJ_UINT(&j, "samples", s.samples);
    GJ_UINT(&j, "late_samples", s.late);
    GJ_NUM(&j, "max_late_us", s.max_late_ns / 1000.0, 1);
    /* percentiles are read from the histograms while the sample thread keeps
     * writing them: a bin may be one sample ahead of the count, nothing more */
    GJ_NUM(&j, "p50_late_us", gt_hist_pct_us(&late_hist, 50.0), 0);
    GJ_NUM(&j, "p99_late_us", gt_hist_pct_us(&late_hist, 99.0), 0);
    GJ_NUM(&j, "p999_late_us", gt_hist_pct_us(&late_hist, 99.9), 0);
    GJ_UINT(&j, "skipped", s.skipped);
    gt_json_key(&j, "timing_us"); gt_json_obj(&j);
    gt_json_key(&j, "wake"); gt_json_obj(&j); GJ_NUM(&j, "p50", gt_hist_pct_us(&wake_hist, 50.0), 0);
    GJ_NUM(&j, "p99", gt_hist_pct_us(&wake_hist, 99.0), 0); GJ_NUM(&j, "max", wake_hist.max_ns / 1000.0, 1); gt_json_end(&j);
    gt_json_key(&j, "step"); gt_json_obj(&j); GJ_NUM(&j, "p50", gt_hist_pct_us(&step_hist, 50.0), 0);
    GJ_NUM(&j, "p99", gt_hist_pct_us(&step_hist, 99.0), 0); GJ_NUM(&j, "max", step_hist.max_ns / 1000.0, 1); gt_json_end(&j);
    gt_json_key(&j, "sv_send"); gt_json_obj(&j); GJ_NUM(&j, "p50", gt_hist_pct_us(&pub_hist, 50.0), 0);
    GJ_NUM(&j, "p99", gt_hist_pct_us(&pub_hist, 99.0), 0); GJ_NUM(&j, "max", pub_hist.max_ns / 1000.0, 1); gt_json_end(&j);
    gt_json_end(&j);
    GJ_UINT(&j, "sv_frames", s.sv_frames);
    GJ_INT(&j, "breaker_link", s.breaker_link);
    GJ_UINT(&j, "breaker_changes", s.changes);
    /* sectionalised feeder: Q2, CT2 (the R2 merging unit GTMU02) and the tap load before Q2 */
    gt_json_key(&j, "q2");
    if (opt_sect > 0.0) {
        gt_json_obj(&j);
        GJ_NUM(&j, "location", opt_sect, 3);
        GJ_INT(&j, "closed", s.q2);
        GJ_INT(&j, "jammed", s.jam2);
        gt_json_key(&j, "i_rms"); gt_json_arr(&j); for (int k = 0; k < 3; k++) gt_json_num(&j, s.i2_rms[k], 1); gt_json_end(&j);
        gt_json_key(&j, "v_rms"); gt_json_arr(&j); for (int k = 0; k < 3; k++) gt_json_num(&j, s.v2_rms[k], 1); gt_json_end(&j);
        gt_json_key(&j, "tap_i_rms"); gt_json_arr(&j); for (int k = 0; k < 3; k++) gt_json_num(&j, s.tap_rms[k], 1); gt_json_end(&j);
        GJ_NUM(&j, "tap_load_mva", s.tap_mva, 2);
        gt_json_key(&j, "fault_side");
        if (s.fault_active && s.fault.type != GT_FT_NONE) gt_json_str(&j, s.fault.location >= opt_sect ? "beyond_q2" : "before_q2");
        else gt_json_null(&j);
        GJ_UINT(&j, "sv_frames", s.sv2_frames);
        GJ_INT(&j, "breaker_link", s.breaker2_link);
        /* homes per section (illustrative counts from the grid configuration), which are dark and since when */
        gt_json_key(&j, "homes"); gt_json_obj(&j);
        int dt = s.dark_tap_ns >= 0, df = s.dark_far_ns >= 0;
        GJ_INT(&j, "before_q2", gcfg.tap_homes);
        GJ_INT(&j, "beyond_q2", gcfg.far_homes);
        GJ_INT(&j, "dark", (dt ? gcfg.tap_homes : 0) + (df ? gcfg.far_homes : 0));
        GJ_INT(&j, "before_q2_dark_since_ns", s.dark_tap_ns);
        GJ_INT(&j, "beyond_q2_dark_since_ns", s.dark_far_ns);
        gt_json_key(&j, "before_q2_dark_ms"); if (dt) gt_json_num(&j, (s.t_ns - s.dark_tap_ns) / 1e6, 1); else gt_json_null(&j);
        gt_json_key(&j, "beyond_q2_dark_ms"); if (df) gt_json_num(&j, (s.t_ns - s.dark_far_ns) / 1e6, 1); else gt_json_null(&j);
        gt_json_end(&j);
        gt_json_end(&j);
    } else gt_json_null(&j);
    gt_rm_cmd_json(rm, node_plant, &j);
    gt_json_end(&j);
    return gt_json_len(&j);
}

static int parse_double(const char *s, double *v)
{
    if (!s) return 0;
    char *e;
    *v = strtod(s, &e);
    return e != s && *e == 0 && isfinite(*v);
}

static int command(void *ctx, const char *line, char *why, int wl)
{
    (void)ctx;
    char buf[160], *tok[8], *save = NULL;
    int nt = 0;
    snprintf(buf, sizeof buf, "%s", line);
    for (char *p = strtok_r(buf, " \t", &save); p && nt < 8; p = strtok_r(NULL, " \t", &save)) tok[nt++] = p;
    if (nt == 0) { snprintf(why, wl, "Empty command."); return EINVAL; }

    if (!strcmp(tok[0], "fault")) {
        static const char *names[] = { "3PH", "AG", "BG", "CG", "AB", "BC", "CA" };
        static const gt_fault_type_t types[] = { GT_FT_3PH, GT_FT_AG, GT_FT_BG, GT_FT_CG, GT_FT_AB, GT_FT_BC, GT_FT_CA };
        if (nt != 6) { snprintf(why, wl, "A fault needs a type, location, fault resistance, inception angle and temp or perm."); return EINVAL; }
        int ti = -1;
        for (int k = 0; k < 7; k++) if (!strcmp(tok[1], names[k])) ti = k;
        double loc, rf, deg;
        if (ti < 0) { snprintf(why, wl, "The fault type must be one of 3PH, AG, BG, CG, AB, BC or CA."); return EINVAL; }
        if (!parse_double(tok[2], &loc) || loc < 0 || loc > 1) { snprintf(why, wl, "The fault location must be a number from 0 to 1 along the line."); return EINVAL; }
        if (!parse_double(tok[3], &rf) || rf < 0 || rf > 1000) { snprintf(why, wl, "The fault resistance must be from 0 to 1000 ohm."); return EINVAL; }
        if (!parse_double(tok[4], &deg)) { snprintf(why, wl, "The inception angle must be a number in degrees."); return EINVAL; }
        int perm;
        if (!strcmp(tok[5], "temp")) perm = 0; else if (!strcmp(tok[5], "perm")) perm = 1;
        else { snprintf(why, wl, "Say temp for a temporary fault or perm for a permanent one."); return EINVAL; }
        gt_fault_t f = { types[ti], loc, rf, deg, perm };
        pthread_mutex_lock(&glock);
        gt_grid_apply_fault(grid, t_model, &f);
        fault_now = f;
        pthread_mutex_unlock(&glock);
        snprintf(why, wl, "%s fault at %.0f%% of the line, %.2f ohm, %s, applied at the next %.0f degree point.",
                 names[ti], loc * 100.0, rf, perm ? "permanent" : "temporary", deg);
        return 0;
    }
    if (!strcmp(tok[0], "inrush")) {
        double pk, tau, h2;
        if (nt != 4 || !parse_double(tok[1], &pk) || !parse_double(tok[2], &tau) || !parse_double(tok[3], &h2)) {
            snprintf(why, wl, "Inrush needs a peak current in amperes, a decay time in seconds and a second harmonic share."); return EINVAL;
        }
        if (pk <= 0 || pk > 20000) { snprintf(why, wl, "The inrush peak must be above 0 and at most 20000 A."); return EINVAL; }
        if (tau < 0.001 || tau > 10) { snprintf(why, wl, "The inrush decay time must be from 0.001 to 10 seconds."); return EINVAL; }
        if (h2 < 0.05 || h2 > 0.9) { snprintf(why, wl, "The second harmonic share must be from 0.05 to 0.9."); return EINVAL; }
        pthread_mutex_lock(&glock);
        gt_grid_energise_transformer(grid, t_model, pk, tau, h2);
        pthread_mutex_unlock(&glock);
        snprintf(why, wl, "Transformer energised: inrush peak %.0f A, decay %.3f s, second harmonic %.0f%%.", pk, tau, h2 * 100);
        return 0;
    }
    if (!strcmp(tok[0], "load")) {
        double mva;
        if (nt != 2 || !parse_double(tok[1], &mva) || mva < 0 || mva > 30) { snprintf(why, wl, "The load must be from 0 to 30 MVA."); return EINVAL; }
        pthread_mutex_lock(&glock);
        gt_grid_set_load(grid, mva);
        load_mva = mva;
        pthread_mutex_unlock(&glock);
        snprintf(why, wl, "Load set to %.2f MVA.", mva);
        return 0;
    }
    if (!strcmp(tok[0], "jam") && nt == 3 && !strcmp(tok[2], "q2")) {
        if (strcmp(tok[1], "0") && strcmp(tok[1], "1")) { snprintf(why, wl, "Use jam 1 q2 to jam Q2 or jam 0 q2 to free it."); return EINVAL; }
        if (opt_sect <= 0.0) { snprintf(why, wl, "This feeder has no sectionalising breaker Q2 (start gt-plant with -Q)."); return EINVAL; }
        int j = tok[1][0] == '1';
        pthread_mutex_lock(&glock);
        gt_grid_jam_q2(grid, j);
        jammed2 = j;
        pthread_mutex_unlock(&glock);
        snprintf(why, wl, j ? "Q2 is jammed: it will ignore open commands." : "The Q2 mechanism is free again.");
        return 0;
    }
    if (!strcmp(tok[0], "tap_load")) {
        double mva;
        if (opt_sect <= 0.0) { snprintf(why, wl, "This feeder has no tap load before Q2 (start gt-plant with -Q)."); return EINVAL; }
        if (nt != 2 || !parse_double(tok[1], &mva) || mva < 0 || mva > 30) { snprintf(why, wl, "The tap load must be from 0 to 30 MVA."); return EINVAL; }
        pthread_mutex_lock(&glock);
        gt_grid_set_tap_load(grid, mva);
        pthread_mutex_unlock(&glock);
        snprintf(why, wl, "Tap load before Q2 set to %.2f MVA.", mva);
        return 0;
    }
    if (!strcmp(tok[0], "jam")) {
        if (nt != 2 || (strcmp(tok[1], "0") && strcmp(tok[1], "1"))) { snprintf(why, wl, "Use jam 1 to jam the breaker or jam 0 to free it."); return EINVAL; }
        int j = tok[1][0] == '1';
        pthread_mutex_lock(&glock);
        gt_grid_jam_breaker(grid, j);
        jammed = j;
        pthread_mutex_unlock(&glock);
        snprintf(why, wl, j ? "The feeder breaker is jammed: it will ignore open commands." : "The feeder breaker mechanism is free again.");
        return 0;
    }
    if (!strcmp(tok[0], "clear") && nt == 1) {
        gt_fault_t f = { GT_FT_NONE, 0, 0, 0, 0 };
        pthread_mutex_lock(&glock);
        gt_grid_apply_fault(grid, t_model, &f);
        fault_now.type = GT_FT_NONE;
        pthread_mutex_unlock(&glock);
        snprintf(why, wl, "Fault removed from the line.");
        return 0;
    }
    if (!strcmp(tok[0], "reset") && nt == 1) {
        pthread_mutex_lock(&glock);
        gt_grid_init(grid, &gcfg, opt_seed);
        fault_now.type = GT_FT_NONE;
        jammed = 0;
        jammed2 = 0;
        load_mva = gcfg.load_mva;
        pthread_mutex_unlock(&glock);
        if (opt_sect > 0.0) snprintf(why, wl, "Plant model reset: every breaker closed, no fault, %.1f MVA before Q2 and %.1f MVA beyond it.", gcfg.tap_load_mva, gcfg.load_mva);
        else snprintf(why, wl, "Plant model reset: both breakers closed, no fault, %.1f MVA load.", gcfg.load_mva);
        return 0;
    }
    if (!strcmp(tok[0], "stats_reset") && nt == 1) {
        atomic_store(&stats_reset_req, 1);
        snprintf(why, wl, "Sample timing statistics cleared.");
        return 0;
    }
    snprintf(why, wl, opt_sect > 0.0 ? "Unknown command. Use fault, inrush, load, tap_load, jam, clear, reset or stats_reset." :
                                       "Unknown command. Use fault, inrush, load, jam, clear, reset or stats_reset.");
    return EINVAL;
}

/* ---------------- main ---------------- */

static void usage(void)
{
    fprintf(stderr,
        "usage: gt-plant -i <ifname> [-c cpu] [-p prio] [-s | -T] [-a asdu] [-b samples] [-R seed] [-Q fraction] [-v]\n"
        "  -i  network interface for Sampled Values (vtnet0 on QEMU)\n"
        "  -c  CPU for the sample thread runmask (default: second to last CPU)\n"
        "  -p  sample thread priority, SCHED_FIFO (default 60)\n"
        "  -s  spin pacing: busy wait on ClockCycles to each sample deadline on the pinned CPU\n"
        "  -T  pace with the ordinary system tick timer instead of the high resolution timer\n"
        "  -a  ASDUs per Sampled Values frame, 1 to 8 (default 1, as in 9-2LE)\n"
        "  -b  how many samples late the plant may catch up before skipping (default one cycle)\n"
        "  -R  seed for the measurement noise\n"
        "  -Q  sectionalised feeder: breaker Q2 at this fraction of the line (e.g. 0.5) with a tap load\n"
        "      before it, and a second merging unit GTMU02 for its CT (relay R2)\n"
        "  -v  also log to stderr\n");
    exit(2);
}

int main(int argc, char **argv)
{
    int c;
    while ((c = getopt(argc, argv, "i:c:p:sTa:b:R:Q:v")) != -1) {
        switch (c) {
        case 'i': ifname = optarg; break;
        case 'c': opt_cpu = atoi(optarg); break;
        case 'p': opt_prio = atoi(optarg); break;
        case 'T': opt_tick_timer = 1; break;
        case 'a': opt_asdu = atoi(optarg); if (opt_asdu < 1 || opt_asdu > MAX_ASDU) usage(); break;
        case 'b': opt_catchup = atoi(optarg); if (opt_catchup < 1) opt_catchup = 1; break;
        case 's': opt_spin = 1; break;
        case 'R': opt_seed = (uint32_t)strtoul(optarg, NULL, 0); break;
        case 'Q': opt_sect = atof(optarg); if (!(opt_sect > 0.0 && opt_sect < 1.0)) usage(); break;
        case 'v': gt_log_stderr = 1; break;
        default: usage();
        }
    }
    if (!ifname) usage();
    gt_rt_init();
    gt_log_init("gt-plant");
    gt_signals_block();
    GT_LOGI("housekeeping threads on cpu mask 0x%x", gt_housekeeping_cpus());
    if (opt_cpu < 0) opt_cpu = gt_num_cpus() >= 2 ? gt_num_cpus() - 2 : 0;

    GT_LOGI("system tick %u ns (set at boot by procnto -C; QNX 8.0 cannot change it at run time)", gt_clock_period_ns());

    if (opt_sect > 0.0) { gt_grid_cfg_sectionalised(&gcfg); gcfg.sect_location = opt_sect; }
    else gt_grid_cfg_default(&gcfg);
    grid = malloc(gt_grid_size());
    if (!grid) { GT_LOGE("out of memory"); return 1; }
    gt_grid_init(grid, &gcfg, opt_seed);
    load_mva = gcfg.load_mva;
    gt_mutex_init_pi(&glock);
    gt_hist_reset(&late_hist); gt_hist_reset(&wake_hist); gt_hist_reset(&step_hist); gt_hist_reset(&pub_hist);
    snap.fault_t_ns = -1;
    snap.last_fault_t_ns = -1;
    snap.load_mva = load_mva;
    snap.own = snap.up = 1;
    snap.q2 = opt_sect > 0.0;
    snap.dark_tap_ns = snap.dark_far_ns = -1;

    sv_setup();

    rm = gt_rm_create();
    if (!rm) return 1;
    node_plant = gt_rm_add_node(rm, "/dev/gridtrip/plant", render, command, NULL);
    if (node_plant < 0) return 1;
    gt_rm_set_gate(rm, node_plant, gt_secpol_gate_plant);   /* S4: reset and jam need a policy permission */

    chid_tick = ChannelCreate(_NTO_CHF_PRIVATE);
    coid_tick = ConnectAttach(0, 0, chid_tick, _NTO_SIDE_CHANNEL, 0);
    pthread_t ts, tsrv;
    /* Linux: no priority inheritance through a socket, so the server runs at the breaker GOOSE thread's 62 */
    if (gt_thread_start(&tsrv, "brk-server", 62, -1, server_thread, NULL)) return 1;
    if (gt_thread_start(&ts, "sample", opt_prio, opt_cpu, sample_thread, NULL)) return 1;
    GT_LOGI("gt-plant running on %s: SV %s appId 0x%04x, 4000 samples/s, %d ASDU per frame", ifname, GT_SV_ID, GT_SV_APPID, opt_asdu);
    if (svp2) GT_LOGI("sectionalised feeder: Q2 at %.3f of the line, second merging unit SV %s appId 0x%04x", opt_sect, GT_SV2_ID, GT_SV2_APPID);

    gt_signals_main();
    gt_rm_run(rm);

    GT_LOGI("gt-plant stopping");
    atomic_store(&spin_quit, 1);
    MsgSendPulse(coid_tick, -1, PC_QUIT, 0);
    pthread_join(ts, NULL);
    SVPublisher_destroy(svp);
    if (svp2) SVPublisher_destroy(svp2);
    return 0;
}
