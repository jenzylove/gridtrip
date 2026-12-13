/*
 * gt-relay: the protection relay IED.
 *
 *   sv thread       SCHED_FIFO 63, the highest priority in the system, pinned
 *                   to its own CPU with a runmask. Waits on the SV BPF socket,
 *                   takes ClockCycles() as each frame arrives, parses the ASDU
 *                   in place and runs gt_relay_step() for it. When the relay
 *                   command changes it publishes the relay GOOSE immediately,
 *                   in this thread, and takes ClockCycles() again: that
 *                   difference is the "sample in to trip out" latency.
 *                   Events go to a lock free ring and a pulse (MsgSendPulse,
 *                   never blocks) tells the resource manager thread.
 *   goose-rx        SCHED_FIFO 62: breaker GOOSE (position, upstream, jammed).
 *   goose-retx      SCHED_FIFO 61: relay GOOSE retransmission and heartbeat.
 *   comtrade        SCHED_FIFO 10: writes finished disturbance records; the
 *                   sv thread hands a full recorder over with a pulse.
 *   main            resource managers /dev/gridtrip/relay and
 *                   /dev/gridtrip/events, SIGTERM.
 *
 * The relay object is stepped by the sv thread under a priority inheriting
 * mutex; the resource manager takes the same mutex only for settings
 * changes and the operator reset.
 */
#include <errno.h>
#include <stdint.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/neutrino.h>
#include <sys/stat.h>

#include "comtrade.h"
#include "coord.h"
#include "relay.h"
#include "gt_gauth.h"
#include "gt_goose.h"
#include "gt_iec.h"
#include "gt_inst.h"
#include "gt_json.h"
#include "gt_rm.h"
#include "gt_secpol.h"
#include "gt_rt.h"
#include "gt_relay_peer.h"

#define EV_RING        1024
#define EV_PER_STEP    16
#define REC_PRE        (4 * GT_SPC)       /* 4 cycles before the first pickup */
#define REC_POST       (20 * GT_SPC)      /* 20 cycles after the trigger, and after every later trip, breaker
                                             open or fault cleared event, so a record runs from pickup through
                                             clearing plus 20 cycles ... */
#define REC_POST_MAX   (150 * GT_SPC)     /* ... capped at 3 s after the trigger */
#define SV_LATE_NS     1000000LL      /* a frame arriving more than 1 ms after the previous one is counted late */
#define BRK_STALE_NS   (2LL * GT_GOOSE_TAL_MS * 1000000LL)

/* ---------------- configuration ---------------- */
static const char *ifname;
static int opt_cpu = -1, opt_prio = 63;
static const char *rec_dir = "/data/gridtrip/records";
static const gt_inst_t *inst;                      /* -n: IED identities (gt_inst.h), instance 1 by default */
static int opt_graded;                              /* -k: start with the graded settings of src/core/coord.h */
static const char *opt_role;                        /* -R primary|standby: hot standby pair (instance 1 or 2) */
static char pair = 'a';                             /* in the pair: a (GTRELAY01) or b (GTRELAY1B); R2: GTRELAY02, GTRELAY2B */
static int opt_watch = 1;                           /* -W0: no kernel death notice, heartbeat only */
static int opt_hb_every = 4, opt_hb_miss = 8, opt_hb_ms = -1;  /* heartbeat every 4 samples (1 ms); takeover when the
                                                                 active relay lags more than 8 samples (2 ms) for hb_ms:
                                                                 default 100 ms with the kernel WATCH (it reports deaths,
                                                                 so this only catches a hung relay), 20 ms with -W0 */
#define HB_MS_WATCH 100
#define HB_MS_NO_WATCH 20
static const char *opt_key;                         /* -K: GOOSE key file */

/* ---------------- relay object ---------------- */
static pthread_mutex_t rlock;
static gt_relay_t *relay;
static atomic_llong last_t_ns;
static atomic_llong unix_at_t0;                     /* CLOCK_REALTIME ns of relay t_ns == 0 */

/* breaker status from its GOOSE */
static atomic_int brk_own = 1, brk_up = 1, brk_jam = 0, brk_valid = 0;
static atomic_ullong brk_rx;
static atomic_llong brk_last_mono;
static atomic_uint brk_stnum;
static atomic_uint sv_bpf_recv, sv_bpf_drop;        /* SV capture device counters */

/* relay GOOSE */
static gt_gpub_t gpub;

/* event ring: sv thread writes, dispatch thread reads */
typedef struct { gt_event_t ev; float goose_us; float held_ms; int64_t held_abs; } ev_item_t;   /* held_*: TRIP/BF_TRIP only */
static ev_item_t ev_ring[EV_RING];
static atomic_uint ev_head, ev_tail;
static atomic_ullong ev_dropped;

/* COMTRADE: two recorders, the sv thread fills one while the writer saves the other */
enum { REC_FREE, REC_ACTIVE, REC_FULL };
static gt_rec_t *rec[2];
static atomic_int rec_state[2];
static int rec_active = -1;
static atomic_ullong rec_written, rec_missed;
static char rec_last[2][GT_REC_NAME_MAX];
static int chid_rec = -1, coid_rec = -1;

/* resource manager */
static gt_rm_t *rm;
static int node_relay, node_events, pc_events, pc_record;

/* statistics and status snapshot (sv thread writes) */
static gt_hist_t lat_hist;                           /* sample in to GOOSE out, every change */
static gt_hist_t proc_hist;                          /* sample in to relay step done, every sample */
typedef struct {
    gt_seq_t seq;
    int64_t t_ns;
    gt_status_t st;
    uint64_t frames, lost, late, dup, gaps, gaps_unfilled, dft_holes, q_invalid, holds;
    int64_t held_ns;
    int64_t gap_max_ns;
    unsigned trips, bf_trips;
    int has_trip;
    int lt_element, lt_phase; float lt_i; int64_t lt_t_fault, lt_t_trip; double lt_goose_us; int64_t lt_goose_out_ns;
    double lat_max_us, lat_p99_us, lat_p50_us, lat_min_us; uint64_t lat_n;
    double proc_max_us, proc_p99_us; uint64_t proc_n;
} snap_t;
static snap_t snap;

/* ---------------- sv thread ---------------- */

static uint64_t rx_cyc;                              /* ClockCycles when the current frame was read */
static int have_t;
static uint16_t last_cnt;
static int64_t t_ns;
static uint64_t frames, lost, late, dups;
static uint64_t prev_rx;
static int64_t gap_max;
static gt_status_t prev_st;
static int cur_element;
static int64_t seq_start_ns = -1;
static int64_t seq_held0;
#define HELD_RING 65536                              /* 16.4 s of samples */
static volatile int64_t held_ring_t[HELD_RING], held_ring_h[HELD_RING];

/* Hold counter as it was at sample time t (the last processed sample at or before t), -1 if unknown. */
static int64_t held_at(int64_t t)
{
    for (int back = 0; back < 4 * GT_SPC; back++) {
        int64_t tt = t - (int64_t)back * GT_TS_NS;
        unsigned slot = (unsigned)((tt / GT_TS_NS) & (HELD_RING - 1));
        if (held_ring_t[slot] == tt) return held_ring_h[slot];
    }
    return -1;
}                            /* hold time counter at the first pickup */                    /* first pickup of the present disturbance */
static unsigned trips, bf_trips;
static int opt_fill = 4;                             /* bridge smpCnt gaps up to this many samples, 0: never */
static float last_i[3];
static int have_last_i;
static uint64_t gaps, gaps_unfilled, dft_holes, q_invalid;

static void ev_push(const gt_event_t *e, float goose_us, float held_ms, int64_t held_abs)
{
    unsigned h = atomic_load_explicit(&ev_head, memory_order_relaxed);
    unsigned t = atomic_load_explicit(&ev_tail, memory_order_acquire);
    if (h - t >= EV_RING) { atomic_fetch_add(&ev_dropped, 1); return; }
    ev_ring[h % EV_RING].ev = *e;
    ev_ring[h % EV_RING].goose_us = goose_us;
    ev_ring[h % EV_RING].held_ms = held_ms;
    ev_ring[h % EV_RING].held_abs = held_abs;
    atomic_store_explicit(&ev_head, h + 1, memory_order_release);
}

static void rec_arm(void)
{
    for (int k = 0; k < 2; k++) {
        int exp = REC_FREE;
        if (atomic_compare_exchange_strong(&rec_state[k], &exp, REC_ACTIVE)) { rec_active = k; return; }
    }
    rec_active = -1;
}

/* One relay sample: step, GOOSE on change, COMTRADE, events, statistics.
 * t_ns holds the sample time; rx the ClockCycles when its frame was read. */
static void process_sample(const float i[3], uint64_t rx)
{
    gt_status_t st;
    gt_event_t ev[EV_PER_STEP];
    pthread_mutex_lock(&rlock);
    int nev = gt_relay_step(relay, t_ns, i, atomic_load(&brk_own), &st, ev, EV_PER_STEP);
    pthread_mutex_unlock(&rlock);
    uint64_t t_step = ClockCycles();
    {   /* hold time line, so a trip report can say how long was held since the fault began */
        int64_t hn; gt_relay_hold_stats(relay, NULL, &hn);
        unsigned slot = (unsigned)((t_ns / GT_TS_NS) & (HELD_RING - 1));
        held_ring_h[slot] = hn; held_ring_t[slot] = t_ns;
    }
    atomic_store(&last_t_ns, t_ns);

    /* relay GOOSE: element of the present command */
    int trip_ev = -1, bf_ev = -1;
    for (int k = 0; k < nev; k++) {
        /* a breaker operation starts a new energisation: time the next disturbance afresh */
        if (ev[k].type == GT_EV_BREAKER_CLOSED || ev[k].type == GT_EV_BREAKER_OPEN) seq_start_ns = -1;
        if (ev[k].type == GT_EV_PICKUP && seq_start_ns < 0) {
            seq_start_ns = ev[k].t_ns;
            gt_relay_hold_stats(relay, NULL, &seq_held0);
        }
        if (ev[k].type == GT_EV_TRIP) { trip_ev = k; cur_element = ev[k].element == GT_EL_51 ? 51 : 50; }
        if (ev[k].type == GT_EV_BF_TRIP) bf_ev = k;
        if (ev[k].type == GT_EV_RECLOSE) cur_element = 79;
    }
    if (!st.cmd.trip && !st.cmd.close && !st.cmd.bf_trip) cur_element = 0;
    int32_t vals[GT_RG_N] = { st.cmd.trip, st.cmd.close, st.cmd.bf_trip, cur_element, st.ar_state == GT_79_LOCKOUT };
    uint64_t t_out = gt_gpub_update(&gpub, vals);
    double goose_us = t_out ? gt_cyc_to_ns((int64_t)(t_out - rx)) / 1000.0 : 0.0;
    if (opt_role) gt_peer_on_sample((int)((t_ns / GT_TS_NS) % GT_SV_SMPCNT_WRAP));

    /* COMTRADE */
    if (rec_active < 0) rec_arm();
    if (rec_active >= 0) {
        gt_rec_t *r = rec[rec_active];
        unsigned bits = (st.cmd.trip ? GT_REC_BIT_TRIP : 0) | (st.cmd.close ? GT_REC_BIT_CLOSE : 0) |
                        (atomic_load(&brk_own) ? GT_REC_BIT_BRK_CLOSED : 0) | (st.cmd.bf_trip ? GT_REC_BIT_BF_TRIP : 0);
        gt_rec_push(r, t_ns, i, bits);
        if (!gt_rec_triggered(r)) {
            for (int k = 0; k < nev; k++)
                if (ev[k].type == GT_EV_PICKUP || ev[k].type == GT_EV_TRIP) { gt_rec_trigger(r, t_ns); break; }
        }
        for (int k = 0; k < nev; k++)
            if (ev[k].type == GT_EV_TRIP || ev[k].type == GT_EV_BF_TRIP || ev[k].type == GT_EV_BREAKER_OPEN ||
                ev[k].type == GT_EV_FAULT_CLEARED) gt_rec_extend(r, REC_POST);
        if (gt_rec_done(r)) {
            atomic_store(&rec_state[rec_active], REC_FULL);
            MsgSendPulse(coid_rec, -1, _PULSE_CODE_MINAVAIL, rec_active);
            rec_arm();
        }
    } else if (nev) {
        for (int k = 0; k < nev; k++) if (ev[k].type == GT_EV_PICKUP) { atomic_fetch_add(&rec_missed, 1); break; }
    }

    /* events */
    for (int k = 0; k < nev; k++) {
        float gu = (k == trip_ev || k == bf_ev || ev[k].type == GT_EV_RECLOSE) && t_out ? (float)goose_us : -1.0f;
        float hm = -1.0f;
        int64_t hn = 0;
        if (ev[k].type == GT_EV_TRIP || ev[k].type == GT_EV_BF_TRIP) {
            gt_relay_hold_stats(relay, NULL, &hn);
            hm = seq_start_ns >= 0 ? (float)((hn - seq_held0) / 1e6) : 0.0f;
        }
        ev_push(&ev[k], gu, hm, hn);
    }
    if (nev) MsgSendPulse(gt_rm_coid(rm), -1, pc_events, 0);

    /* statistics and snapshot */
    if (trip_ev >= 0) trips++;
    if (bf_ev >= 0) bf_trips++;
    pthread_mutex_lock(&rlock);
    gt_hist_add(&proc_hist, gt_cyc_to_ns((int64_t)(t_step - rx)));
    if (t_out) gt_hist_add(&lat_hist, gt_cyc_to_ns((int64_t)(t_out - rx)));
    pthread_mutex_unlock(&rlock);

    gt_seq_write_begin(&snap.seq);
    snap.t_ns = t_ns; snap.st = st;
    snap.frames = frames; snap.lost = lost; snap.late = late; snap.dup = dups; snap.gap_max_ns = gap_max;
    snap.gaps = gaps; snap.gaps_unfilled = gaps_unfilled; snap.dft_holes = dft_holes; snap.q_invalid = q_invalid;
    {
        unsigned long h; int64_t hn;
        gt_relay_hold_stats(relay, &h, &hn);     /* sv thread is the only stepper: no lock needed to read */
        snap.holds = h; snap.held_ns = hn;
    }
    snap.trips = trips; snap.bf_trips = bf_trips;
    if (trip_ev >= 0) {
        snap.has_trip = 1;
        snap.lt_element = ev[trip_ev].element; snap.lt_phase = ev[trip_ev].phase; snap.lt_i = ev[trip_ev].value_a;
        snap.lt_t_fault = seq_start_ns; snap.lt_t_trip = ev[trip_ev].t_ns; snap.lt_goose_us = goose_us;
        snap.lt_goose_out_ns = t_out ? gt_cyc_to_ns((int64_t)t_out) : -1;
    }
    gt_seq_write_end(&snap.seq);

    /* a disturbance ends when nothing is picked up and no command is active */
    if (!st.picked50 && !st.picked51 && !st.cmd.trip && !st.cmd.bf_trip) seq_start_ns = -1;
    prev_st = st;
}

static void sv_listener(SVSubscriber sub, void *arg, SVSubscriber_ASDU a)
{
    (void)sub; (void)arg;
    uint64_t rx = rx_cyc;
    if (SVSubscriber_ASDU_getDataSize(a) < GT_SV_NVAL * 8) return;
    const char *id = SVSubscriber_ASDU_getSvId(a);
    if (!id || strcmp(id, inst->sv_id) != 0) return;

    uint16_t cnt = SVSubscriber_ASDU_getSmpCnt(a);
    float i[3];
    int q_bad = 0;
    for (int k = 0; k < 3; k++) {
        i[k] = (float)(SVSubscriber_ASDU_getINT32(a, GT_SV_OFF(k)) / GT_SV_I_SCALE);
        /* 9-2LE quality follows each value; validity (bits 0-1) must be good (00) */
        if (SVSubscriber_ASDU_getINT32(a, GT_SV_OFF(k) + 4) & 0x3) q_bad = 1;
    }
    int d = 1;
    if (!have_t) {
        /* start on the merging unit's own second: relay time and plant time
         * then differ by whole seconds only */
        have_t = 1; t_ns = (int64_t)cnt * GT_TS_NS - GT_TS_NS;
        atomic_store(&unix_at_t0, gt_real_ns() - t_ns - GT_TS_NS);
    } else {
        d = ((int)cnt - (int)last_cnt + GT_SV_SMPCNT_WRAP) % GT_SV_SMPCNT_WRAP;
        if (d == 0) { dups++; return; }
        if (d > 1) { lost += (uint64_t)(d - 1); gaps++; }
        int64_t gap = gt_cyc_to_ns((int64_t)(rx - prev_rx));
        if (gap > gap_max) gap_max = gap;
        if (gap > SV_LATE_NS) late++;
    }
    last_cnt = cnt;
    prev_rx = rx;
    frames++;

    /* Missing samples (a gap in smpCnt). The one cycle DFT assumes one sample
     * every 250 us; feeding the next real sample straight after a gap would
     * corrupt the phasor for a whole cycle. Gaps of up to opt_fill samples are
     * bridged by linear interpolation between the last real sample and this
     * one, and every bridged sample is counted in dft_holes (they are also in
     * sv.lost). Longer gaps are not bridged (gaps_unfilled). -f 0 disables it. */
    int64_t t_prev = t_ns;
    if (d > 1) {
        if (d - 1 <= opt_fill && have_last_i) {
            for (int j = 1; j < d; j++) {
                float fi[3];
                for (int k = 0; k < 3; k++) fi[k] = last_i[k] + (i[k] - last_i[k]) * (float)j / (float)d;
                t_ns = t_prev + (int64_t)j * GT_TS_NS;
                dft_holes++;
                process_sample(fi, rx);
            }
        } else {
            /* too long to bridge: the relay holds until its window is whole again */
            gaps_unfilled++;
            pthread_mutex_lock(&rlock);
            gt_relay_invalidate(relay, t_prev + (int64_t)d * GT_TS_NS);
            pthread_mutex_unlock(&rlock);
        }
    }
    t_ns = t_prev + (int64_t)d * GT_TS_NS;
    if (q_bad) {
        q_invalid++;
        pthread_mutex_lock(&rlock);
        gt_relay_invalidate(relay, t_ns);
        pthread_mutex_unlock(&rlock);
    }
    process_sample(i, rx);
    for (int k = 0; k < 3; k++) last_i[k] = i[k];
    have_last_i = 1;
}

static void *sv_thread(void *arg)
{
    (void)arg;
    gt_l2_t l2;
    if (gt_l2_open(&l2, ifname, GT_SV_ETHERTYPE)) exit(1);
    SVReceiver r = SVReceiver_create();
    uint8_t dst[6];
    memcpy(dst, inst->sv_dst, 6);
    SVSubscriber s = SVSubscriber_create(dst, inst->sv_appid);
    SVSubscriber_setListener(s, sv_listener, NULL);
    SVReceiver_addSubscriber(r, s);
    GT_LOGI("SV subscriber on %s: svID %s appId 0x%04x", ifname, inst->sv_id, inst->sv_appid);
    int64_t next_stats = 0;
    while (!gt_stop) {
        int w = gt_l2_wait(&l2, 100);
        if (gt_mono_ns() >= next_stats) {           /* once a second, off the frame path */
            unsigned rc = 0, dr = 0;
            if (gt_l2_stats(&l2, &rc, &dr) == 0) { atomic_store(&sv_bpf_recv, rc); atomic_store(&sv_bpf_drop, dr); }
            next_stats = gt_mono_ns() + 1000000000LL;
        }
        if (w <= 0) continue;
        int n;
        while ((n = gt_l2_recv(&l2)) > 0) {
            rx_cyc = ClockCycles();
            SVReceiver_handleL2Message(r, l2.buf, n);
        }
    }
    gt_l2_close(&l2);
    return NULL;
}

/* ---------------- breaker GOOSE ---------------- */

static void brk_listener(GooseSubscriber s, void *arg)
{
    (void)arg;
    if (!GooseSubscriber_isValid(s)) return;
    int32_t own, up, jam;
    if (!gt_gsub_val(s, GT_BG_OWN, &own) || !gt_gsub_val(s, GT_BG_UP, &up) || !gt_gsub_val(s, GT_BG_JAM, &jam)) return;
    atomic_store(&brk_own, own); atomic_store(&brk_up, up); atomic_store(&brk_jam, jam);
    atomic_store(&brk_valid, 1);
    atomic_fetch_add(&brk_rx, 1);
    atomic_store(&brk_last_mono, gt_mono_ns());
    atomic_store(&brk_stnum, GooseSubscriber_getStNum(s));
}

static void *goose_rx_thread(void *arg)
{
    (void)arg;
    gt_l2_t l2;
    if (gt_l2_open(&l2, ifname, GT_GOOSE_ETHERTYPE)) exit(1);
    GooseReceiver gr = GooseReceiver_create();
    static const gt_gv_type_t types[GT_BG_N] = { GT_GV_BOOL, GT_GV_BOOL, GT_GV_BOOL };
    uint8_t dst[6];
    memcpy(dst, inst->brk_dst, 6);
    GooseSubscriber s = gt_gsub_create(inst->brk_gocbref, inst->brk_appid, dst, GT_BG_N, types, brk_listener, NULL);
    GooseReceiver_addSubscriber(gr, s);
    while (!gt_stop) {
        if (gt_l2_wait(&l2, 100) <= 0) continue;
        int n;
        while ((n = gt_l2_recv(&l2)) > 0)
            if (gt_gauth_check(l2.buf, n)) GooseReceiver_handleMessage(gr, l2.buf, n);
    }
    gt_l2_close(&l2);
    return NULL;
}

/* ---------------- COMTRADE writer ---------------- */

static void *rec_thread(void *arg)
{
    (void)arg;
    unsigned seqn = 0;
    while (!gt_stop) {
        struct _pulse pl;
        uint64_t to = 200000000ULL;
        TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, NULL, &to, NULL);
        if (MsgReceivePulse(chid_rec, &pl, sizeof pl, NULL) == -1) continue;
        for (int k = 0; k < 2; k++) {
            if (atomic_load(&rec_state[k]) != REC_FULL) continue;
            time_t now = time(NULL);
            struct tm tm;
            gmtime_r(&now, &tm);
            char name[GT_REC_NAME_MAX], path[256];
            snprintf(name, sizeof name, "%04d%02d%02d-%02d%02d%02d-%u%s", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                     tm.tm_hour, tm.tm_min, tm.tm_sec, ++seqn, pair == 'b' ? "b" : "");
            snprintf(path, sizeof path, "%s/%s", rec_dir, name);
            gt_rec_set_time_base(rec[k], atomic_load(&unix_at_t0));
            if (gt_rec_write(rec[k], path) == 0) {
                atomic_fetch_add(&rec_written, 1);
                snprintf(rec_last[k], sizeof rec_last[k], "%s", name);
                GT_LOGI("COMTRADE record %s written (%d rows)", path, gt_rec_rows(rec[k]));
                MsgSendPulse(gt_rm_coid(rm), -1, pc_record, k);
            } else GT_LOGE("COMTRADE record %s could not be written", path);
            gt_rec_init(rec[k], REC_PRE, REC_POST_MAX, "GRIDTRIP", inst->ied);
            gt_rec_set_window(rec[k], REC_POST);
            atomic_store(&rec_state[k], REC_FREE);
        }
    }
    return NULL;
}

/* ---------------- dispatch thread: events ---------------- */

/* Fault start for the trip report, from the plant (same node). Read in the
 * dispatch thread when a TRIP event is drained, never in the sample path.
 * The relay's clock counts smpCnt from the merging unit's own second, so
 * plant time minus relay time is a whole number of seconds; it is found by
 * rounding the difference of the two "now" values. The fault start in relay
 * time is the later of the plant's fault inception and the last time the
 * breaker closed (a reclose onto a permanent fault starts a new flow of
 * fault current). -1 when the plant cannot be read. */
static int64_t brk_closed_at = -1;          /* relay time of the last BREAKER_CLOSED event */
typedef struct { gt_seq_t seq; int64_t t_trip, t_fault; } tfault_t;
static tfault_t lt_fault;

static int64_t json_int(const char *js, const char *key)
{
    char k[48];
    snprintf(k, sizeof k, "\"%s\":", key);
    const char *p = strstr(js, k);
    if (!p) return INT64_MIN;
    return strtoll(p + strlen(k), NULL, 10);
}

static int64_t fault_start_relay_time(int64_t t_trip)
{
    char buf[2048];
    FILE *f = fopen("/dev/gridtrip/plant", "r");
    if (!f) return -1;
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    int64_t pt = json_int(buf, "t_ns"), pf = json_int(buf, "last_fault_t_ns");
    if (pt == INT64_MIN || pf == INT64_MIN || pf < 0) return -1;
    int64_t rt = atomic_load(&last_t_ns);
    int64_t d = pt - rt;
    int64_t off = (d >= 0 ? d + 500000000LL : d - 500000000LL) / 1000000000LL * 1000000000LL;
    int64_t tf = pf - off;
    if (brk_closed_at > tf) tf = brk_closed_at;
    if (tf > t_trip || t_trip - tf > 60000000000LL) return -1;   /* not this disturbance */
    return tf;
}

static const char *phase_name(int p) { return p == 0 ? "A" : p == 1 ? "B" : p == 2 ? "C" : NULL; }

static void push_line(gt_json_t *j)
{
    gt_rm_stream_push(rm, j->buf);
}

static void on_events(void *ctx, int code, int value)
{
    (void)ctx; (void)code; (void)value;
    unsigned t = atomic_load_explicit(&ev_tail, memory_order_relaxed);
    unsigned h = atomic_load_explicit(&ev_head, memory_order_acquire);
    for (; t != h; t++) {
        ev_item_t *it = &ev_ring[t % EV_RING];
        char line[256];
        gt_json_t j;
        gt_json_init(&j, line, sizeof line);
        gt_json_obj(&j);
        GJ_UINT(&j, "seq", gt_rm_stream_seq(rm));
        GJ_INT(&j, "t_ns", it->ev.t_ns);
        GJ_STR(&j, "type", gt_event_name(it->ev.type));
        GJ_STR(&j, "element", gt_element_name(it->ev.element));
        gt_json_key(&j, "phase");
        if (phase_name(it->ev.phase)) gt_json_str(&j, phase_name(it->ev.phase)); else gt_json_null(&j);
        GJ_NUM(&j, "i_a", it->ev.value_a, 1);
        if (it->goose_us >= 0) GJ_NUM(&j, "sample_to_goose_us", it->goose_us, 1);
        if (it->ev.type == GT_EV_BREAKER_CLOSED) brk_closed_at = it->ev.t_ns;
        if (it->ev.type == GT_EV_TRIP || it->ev.type == GT_EV_BF_TRIP) {
            int64_t tf = fault_start_relay_time(it->ev.t_ns);
            GJ_INT(&j, "t_fault_ns", tf);
            if (tf >= 0) GJ_NUM(&j, "operate_ms", (it->ev.t_ns - tf) / 1e6, 2);
            /* held since the fault began when that is known, else since the first pickup */
            int64_t h0 = tf >= 0 && it->ev.t_ns - tf < (int64_t)(HELD_RING - 4 * GT_SPC) * GT_TS_NS ? held_at(tf) : -1;
            if (h0 >= 0) GJ_NUM(&j, "held_ms", (it->held_abs - h0) / 1e6, 2);
            else if (it->held_ms >= 0) GJ_NUM(&j, "held_ms", it->held_ms, 2);
            if (it->ev.type == GT_EV_TRIP) {
                gt_seq_write_begin(&lt_fault.seq);
                lt_fault.t_trip = it->ev.t_ns; lt_fault.t_fault = tf;
                gt_seq_write_end(&lt_fault.seq);
            }
        }
        gt_json_end(&j);
        push_line(&j);
        if (it->ev.type == GT_EV_TRIP || it->ev.type == GT_EV_BF_TRIP || it->ev.type == GT_EV_LOCKOUT || it->ev.type == GT_EV_RECLOSE)
            GT_LOGI("%s %s phase %s %.0f A at t=%lld ns, GOOSE out %.1f us after the sample", gt_event_name(it->ev.type),
                    gt_element_name(it->ev.element), phase_name(it->ev.phase) ? phase_name(it->ev.phase) : "-",
                    it->ev.value_a, (long long)it->ev.t_ns, it->goose_us);
    }
    atomic_store_explicit(&ev_tail, t, memory_order_release);
}

static void on_record(void *ctx, int code, int k)
{
    (void)ctx; (void)code;
    char line[256];
    gt_json_t j;
    gt_json_init(&j, line, sizeof line);
    gt_json_obj(&j);
    GJ_UINT(&j, "seq", gt_rm_stream_seq(rm));
    GJ_INT(&j, "t_ns", atomic_load(&last_t_ns));
    GJ_STR(&j, "type", "RECORD");
    GJ_STR(&j, "name", rec_last[k & 1]);
    gt_json_end(&j);
    push_line(&j);
}

static void push_note(const char *type, const char *text)
{
    char line[256];
    gt_json_t j;
    gt_json_init(&j, line, sizeof line);
    gt_json_obj(&j);
    GJ_UINT(&j, "seq", gt_rm_stream_seq(rm));
    GJ_INT(&j, "t_ns", atomic_load(&last_t_ns));
    GJ_STR(&j, "type", type);
    GJ_STR(&j, "text", text);
    gt_json_end(&j);
    push_line(&j);
}

/* ---------------- /dev/gridtrip/relay ---------------- */

static void settings_json(gt_json_t *j, const gt_settings_t *s)
{
    gt_json_key(j, "settings");
    gt_json_obj(j);
    GJ_INT(j, "en50", s->en50);           GJ_NUM(j, "pickup50_a", s->pickup50_a, 1);  GJ_INT(j, "delay50_ns", s->delay50_ns);
    GJ_INT(j, "en51", s->en51);           GJ_NUM(j, "pickup51_a", s->pickup51_a, 1);
    GJ_STR(j, "curve", gt_curve_name(s->curve));                                         GJ_NUM(j, "tms", s->tms, 3);
    GJ_INT(j, "en_inrush", s->en_inrush); GJ_NUM(j, "h2_ratio", s->h2_ratio, 3);       GJ_INT(j, "inrush_blocks_50", s->inrush_blocks_50);
    GJ_INT(j, "en50bf", s->en50bf);       GJ_NUM(j, "bf_current_a", s->bf_current_a, 1); GJ_INT(j, "bf_time_ns", s->bf_time_ns);
    GJ_INT(j, "en79", s->en79);           GJ_INT(j, "shots", s->shots);
    gt_json_key(j, "dead_ns"); gt_json_arr(j); for (int k = 0; k < GT_79_MAX_SHOTS; k++) gt_json_int(j, s->dead_ns[k]); gt_json_end(j);
    GJ_INT(j, "reclaim_ns", s->reclaim_ns);
    GJ_INT(j, "reset51_ns", s->reset51_ns);
    gt_json_end(j);
}

static void bits3(gt_json_t *j, const char *k, unsigned m)
{
    gt_json_key(j, k); gt_json_arr(j);
    for (int p = 0; p < 3; p++) gt_json_int(j, (m >> p) & 1u);
    gt_json_end(j);
}

static int render(void *ctx, char *buf, int cap)
{
    (void)ctx;
    snap_t s;
    unsigned v;
    do { v = gt_seq_read_begin(&snap.seq); memcpy(&s, &snap, sizeof s); } while (gt_seq_read_retry(&snap.seq, v));
    gt_settings_t set;
    double lat_max, lat_p99, lat_p50, proc_max, proc_p99;
    uint64_t lat_n, proc_n;
    pthread_mutex_lock(&rlock);
    set = *gt_relay_settings(relay);
    lat_n = lat_hist.n; lat_max = lat_hist.max_ns / 1000.0; lat_p99 = gt_hist_pct_us(&lat_hist, 99.0); lat_p50 = gt_hist_pct_us(&lat_hist, 50.0);
    proc_n = proc_hist.n; proc_max = proc_hist.max_ns / 1000.0; proc_p99 = gt_hist_pct_us(&proc_hist, 99.0);
    pthread_mutex_unlock(&rlock);

    gt_json_t j;
    gt_json_init(&j, buf, cap);
    gt_json_obj(&j);
    GJ_INT(&j, "t_ns", s.t_ns);
    bits3(&j, "picked50", s.st.picked50);
    bits3(&j, "picked51", s.st.picked51);
    bits3(&j, "blocked", s.st.blocked);
    GJ_INT(&j, "trip", s.st.cmd.trip);
    GJ_INT(&j, "close", s.st.cmd.close);
    GJ_INT(&j, "bf_trip", s.st.cmd.bf_trip);
    GJ_STR(&j, "ar_state", gt_79_state_name(s.st.ar_state));
    GJ_INT(&j, "shot", s.st.shot);
    GJ_INT(&j, "lockout", s.st.ar_state == GT_79_LOCKOUT);
    gt_json_key(&j, "i_rms"); gt_json_arr(&j);
    gt_json_num(&j, s.st.ia_rms, 1); gt_json_num(&j, s.st.ib_rms, 1); gt_json_num(&j, s.st.ic_rms, 1);
    gt_json_end(&j);
    settings_json(&j, &set);
    GJ_UINT(&j, "trips", s.trips);
    GJ_UINT(&j, "bf_trips", s.bf_trips);
    gt_json_key(&j, "last_trip");
    if (s.has_trip) {
        gt_json_obj(&j);
        GJ_STR(&j, "element", gt_element_name((gt_element_t)s.lt_element));
        gt_json_key(&j, "phase");
        if (phase_name(s.lt_phase)) gt_json_str(&j, phase_name(s.lt_phase)); else gt_json_null(&j);
        GJ_NUM(&j, "i_a", s.lt_i, 1);
        tfault_t tf;
        unsigned v2;
        do { v2 = gt_seq_read_begin(&lt_fault.seq); memcpy(&tf, &lt_fault, sizeof tf); } while (gt_seq_read_retry(&lt_fault.seq, v2));
        int64_t t_fault = tf.t_trip == s.lt_t_trip ? tf.t_fault : -1;   /* -1 until the dispatch thread has read the plant */
        GJ_INT(&j, "t_fault_ns", t_fault);
        GJ_INT(&j, "t_pickup_ns", s.lt_t_fault);
        GJ_INT(&j, "t_trip_ns", s.lt_t_trip);
        gt_json_key(&j, "operate_ms");
        if (t_fault >= 0) gt_json_num(&j, (s.lt_t_trip - t_fault) / 1e6, 2); else gt_json_null(&j);
        GJ_NUM(&j, "sample_to_goose_us", s.lt_goose_us, 1);
        GJ_INT(&j, "goose_out_mono_ns", s.lt_goose_out_ns);   /* ClockCycles as ns: same clock as the breaker's goose_rx_mono_ns */
        gt_json_end(&j);
    } else gt_json_null(&j);
    gt_json_key(&j, "latency_us"); gt_json_obj(&j);
    GJ_NUM(&j, "max", lat_max, 1); GJ_NUM(&j, "p99", lat_p99, 0); GJ_NUM(&j, "p50", lat_p50, 0); GJ_UINT(&j, "n", lat_n);
    gt_json_end(&j);
    gt_json_key(&j, "proc_us"); gt_json_obj(&j);
    GJ_NUM(&j, "max", proc_max, 1); GJ_NUM(&j, "p99", proc_p99, 0); GJ_UINT(&j, "n", proc_n);
    gt_json_end(&j);
    gt_json_key(&j, "sv"); gt_json_obj(&j);
    GJ_UINT(&j, "frames", s.frames); GJ_UINT(&j, "lost", s.lost); GJ_UINT(&j, "late", s.late);
    GJ_UINT(&j, "dup", s.dup); GJ_NUM(&j, "gap_max_us", s.gap_max_ns / 1000.0, 1);
    GJ_UINT(&j, "gaps", s.gaps); GJ_UINT(&j, "gaps_unfilled", s.gaps_unfilled); GJ_UINT(&j, "dft_holes", s.dft_holes);
    GJ_UINT(&j, "q_invalid", s.q_invalid); GJ_INT(&j, "valid", s.st.valid);
    GJ_UINT(&j, "holds", s.holds); GJ_NUM(&j, "held_ms", s.held_ns / 1e6, 1);
    GJ_UINT(&j, "bpf_received", atomic_load(&sv_bpf_recv)); GJ_UINT(&j, "bpf_dropped", atomic_load(&sv_bpf_drop));
    gt_json_end(&j);
    int64_t age = atomic_load(&brk_valid) ? (gt_mono_ns() - atomic_load(&brk_last_mono)) : -1;
    gt_json_key(&j, "breaker"); gt_json_obj(&j);
    GJ_INT(&j, "own_closed", atomic_load(&brk_own)); GJ_INT(&j, "up_closed", atomic_load(&brk_up));
    GJ_INT(&j, "jammed", atomic_load(&brk_jam));
    GJ_INT(&j, "valid", atomic_load(&brk_valid) && age >= 0 && age < BRK_STALE_NS);
    GJ_UINT(&j, "rx", atomic_load(&brk_rx)); GJ_UINT(&j, "st_num", atomic_load(&brk_stnum));
    GJ_NUM(&j, "age_ms", age >= 0 ? age / 1e6 : -1.0, 1);
    gt_json_end(&j);
    gt_json_key(&j, "goose"); gt_json_obj(&j);
    GJ_UINT(&j, "tx", atomic_load(&gpub.tx)); GJ_UINT(&j, "changes", atomic_load(&gpub.changes));
    gt_json_end(&j);
    gt_json_key(&j, "records"); gt_json_obj(&j);
    GJ_UINT(&j, "written", atomic_load(&rec_written)); GJ_UINT(&j, "missed", atomic_load(&rec_missed));
    GJ_STR(&j, "dir", rec_dir);
    gt_json_end(&j);
    GJ_UINT(&j, "events_dropped", atomic_load(&ev_dropped) + gt_relay_events_dropped(relay));
    GJ_INT(&j, "pid", getpid());
    GJ_STR(&j, "goose_id", pair == 'b' ? inst->relayb_goid : inst->relay_goid);
    gt_peer_json(&j);
    gt_gauth_json(&j);
    gt_rm_cmd_json(rm, node_relay, &j);
    gt_json_end(&j);
    return gt_json_len(&j);
}

static int pint(const char *s, int64_t *v)
{
    char *e;
    if (!s || !*s) return 0;
    long long x = strtoll(s, &e, 10);
    if (*e) return 0;
    *v = x;
    return 1;
}

static int pflt(const char *s, float *v)
{
    char *e;
    if (!s || !*s) return 0;
    double x = strtod(s, &e);
    if (*e || !isfinite(x)) return 0;
    *v = (float)x;
    return 1;
}

/* Applies "name value" to a settings copy; returns 0 or EINVAL with a sentence. */
static int set_field(gt_settings_t *s, const char *name, const char *val, char *why, int wl)
{
    int64_t iv = 0; float fv = 0;
    struct { const char *n; int *p; } ints[] = {
        { "en50", &s->en50 }, { "en51", &s->en51 }, { "en_inrush", &s->en_inrush }, { "inrush_blocks_50", &s->inrush_blocks_50 },
        { "en50bf", &s->en50bf }, { "en79", &s->en79 }, { "shots", &s->shots } };
    struct { const char *n; float *p; } flts[] = {
        { "pickup50_a", &s->pickup50_a }, { "pickup51_a", &s->pickup51_a }, { "tms", &s->tms },
        { "h2_ratio", &s->h2_ratio }, { "bf_current_a", &s->bf_current_a } };
    struct { const char *n; int64_t *p; } i64s[] = {
        { "delay50_ns", &s->delay50_ns }, { "bf_time_ns", &s->bf_time_ns }, { "reclaim_ns", &s->reclaim_ns },
        { "reset51_ns", &s->reset51_ns },
        { "dead_ns[0]", &s->dead_ns[0] }, { "dead_ns[1]", &s->dead_ns[1] }, { "dead_ns[2]", &s->dead_ns[2] }, { "dead_ns[3]", &s->dead_ns[3] } };
    for (size_t k = 0; k < sizeof ints / sizeof ints[0]; k++)
        if (!strcmp(name, ints[k].n)) {
            if (!pint(val, &iv)) { snprintf(why, wl, "%s needs a whole number.", name); return EINVAL; }
            *ints[k].p = (int)iv; return 0;
        }
    for (size_t k = 0; k < sizeof flts / sizeof flts[0]; k++)
        if (!strcmp(name, flts[k].n)) {
            if (!pflt(val, &fv)) { snprintf(why, wl, "%s needs a number.", name); return EINVAL; }
            *flts[k].p = fv; return 0;
        }
    for (size_t k = 0; k < sizeof i64s / sizeof i64s[0]; k++)
        if (!strcmp(name, i64s[k].n)) {
            if (!pint(val, &iv)) { snprintf(why, wl, "%s needs a whole number of nanoseconds.", name); return EINVAL; }
            *i64s[k].p = iv; return 0;
        }
    if (!strcmp(name, "curve")) {
        for (int c = GT_CURVE_SI; c <= GT_CURVE_LTI; c++)
            if (!strcmp(val, gt_curve_name((gt_curve_t)c))) { s->curve = (gt_curve_t)c; return 0; }
        if (pint(val, &iv) && iv >= GT_CURVE_SI && iv <= GT_CURVE_LTI) { s->curve = (gt_curve_t)iv; return 0; }
        snprintf(why, wl, "The curve must be SI, VI, EI or LTI.");
        return EINVAL;
    }
    snprintf(why, wl, "There is no setting called %s.", name);
    return EINVAL;
}

static int command(void *ctx, const char *line, char *why, int wl)
{
    (void)ctx;
    char buf[160], *tok[4], *save = NULL;
    int nt = 0;
    snprintf(buf, sizeof buf, "%s", line);
    for (char *p = strtok_r(buf, " \t", &save); p && nt < 4; p = strtok_r(NULL, " \t", &save)) tok[nt++] = p;
    if (nt == 1 && !strcmp(tok[0], "reset_lockout")) {
        pthread_mutex_lock(&rlock);
        gt_relay_reset_lockout(relay, atomic_load(&last_t_ns));
        pthread_mutex_unlock(&rlock);
        snprintf(why, wl, "Lockout and breaker failure trip reset by the operator.");
        push_note("OPERATOR", why);
        return 0;
    }
    if (nt == 3 && !strcmp(tok[0], "set")) {
        gt_settings_t s;
        pthread_mutex_lock(&rlock);
        s = *gt_relay_settings(relay);
        pthread_mutex_unlock(&rlock);
        int r = set_field(&s, tok[1], tok[2], why, wl);
        if (r) return r;
        if (gt_settings_validate(&s, why, wl) != 0) return EINVAL;
        pthread_mutex_lock(&rlock);
        r = gt_relay_apply_settings(relay, &s);
        pthread_mutex_unlock(&rlock);
        if (r != 0) { snprintf(why, wl, "The relay refused that setting."); return EINVAL; }
        snprintf(why, wl, "Setting %s is now %s.", tok[1], tok[2]);
        push_note("SETTINGS", why);
        return 0;
    }
    snprintf(why, wl, "Use set <name> <value> or reset_lockout.");
    return EINVAL;
}


/* ---------------- hot standby (gt_relay_peer.h) ---------------- */

static uint64_t go_active(int *trip)
{
    *trip = gpub.cur[GT_RG_TRIP];
    return gt_gpub_enable(&gpub);
}

static void go_standby(void) { gt_gpub_silence(&gpub); }

/* ---------------- main ---------------- */

static void usage(void)
{
    fprintf(stderr,
        "usage: gt-relay -i <ifname> [-n 1|2] [-k] [-c cpu] [-p prio] [-f max_fill] [-r record_dir]\n"
        "                [-R primary|standby] [-H lag[,ms[,every]]] [-W 0|1] [-K key_file] [-v]\n"
        "  -i  network interface for SV in and GOOSE in and out (vtnet0 on QEMU)\n"
        "  -c  CPU for the SV thread runmask (default: last CPU)\n"
        "  -p  SV thread priority, SCHED_FIFO (default 63)\n"
        "  -f  bridge smpCnt gaps of up to this many samples by interpolation (default 4, 0 = never)\n"
        "  -r  COMTRADE directory (default /data/gridtrip/records)\n"
        "  -n  IED instance (gt_inst.h): 1 the substation relay R1 (default), 2 the relay R2 at the\n"
        "      sectionalising breaker Q2 (SV GTMU02, GOOSE GTRELAY02, /dev/gridtrip/relay2 and events2,\n"
        "      the graded R2 settings, SV thread on the third to last CPU unless -c)\n"
        "  -k  instance 1: start with the graded R1 settings of the sectionalised feeder (src/core/coord.h)\n"
        "  -R  hot standby pair: primary is relay a (GTRELAY01, /dev/gridtrip/relay), standby is relay b\n"
        "      (GTRELAY1B, /dev/gridtrip/relay-b); with -n 2 GTRELAY02 and GTRELAY2B, /dev/gridtrip/relay2\n"
        "      and relay2-b; only the active one publishes GOOSE\n"
        "  -H  standby takes over when the active relay's heartbeat lags more than <lag> samples\n"
        "      (default 8) for <ms> milliseconds (default 100 with the WATCH, 20 with -W0);\n"
        "      heartbeat every <every> samples (default 4)\n"
        "  -W  0: the standby does not hold the kernel WATCH on the active relay and finds a dead relay\n"
        "      only by its missing heartbeat (for comparison; default 1, WATCH held)\n"
        "  -K  GOOSE key file: sign every GOOSE sent, accept only signed breaker GOOSE\n"
        "  -v  also log to stderr\n");
    exit(2);
}

int main(int argc, char **argv)
{
    int c, opt_inst = 1;
    while ((c = getopt(argc, argv, "i:c:p:f:r:n:kR:H:W:K:v")) != -1) {
        switch (c) {
        case 'n': opt_inst = atoi(optarg); break;
        case 'k': opt_graded = 1; break;
        case 'i': ifname = optarg; break;
        case 'c': opt_cpu = atoi(optarg); break;
        case 'p': opt_prio = atoi(optarg); break;
        case 'r': rec_dir = optarg; break;
        case 'f': opt_fill = atoi(optarg); if (opt_fill < 0) opt_fill = 0; break;
        case 'R': opt_role = optarg; break;
        case 'H': if (sscanf(optarg, "%d,%d,%d", &opt_hb_miss, &opt_hb_ms, &opt_hb_every) < 1 || opt_hb_miss < 1) usage(); break;
        case 'W': opt_watch = atoi(optarg) != 0; break;
        case 'K': opt_key = optarg; break;
        case 'v': gt_log_stderr = 1; break;
        default: usage();
        }
    }
    inst = gt_inst_get(opt_inst);
    if (!ifname || !inst) usage();
    if (opt_role && (strcmp(opt_role, "primary") && strcmp(opt_role, "standby"))) usage();
    if (opt_role && !strcmp(opt_role, "standby")) pair = 'b';
    if (inst->n == 2 && !strcmp(rec_dir, "/data/gridtrip/records")) rec_dir = "/data/gridtrip/records2";
    gt_rt_init();
    gt_log_init(pair == 'b' ? inst->log_b : inst->n == 2 ? "gt-relay2" : "gt-relay");
    if (opt_key && gt_gauth_load(opt_key) != 0) return 1;
    gt_gauth_rx_appids(&inst->brk_appid, 1);
    gt_signals_block();
    GT_LOGI("housekeeping threads on cpu mask 0x%x", gt_housekeeping_cpus());
    if (opt_hb_ms < 0) opt_hb_ms = opt_watch ? HB_MS_WATCH : HB_MS_NO_WATCH;
    if (opt_cpu < 0) opt_cpu = inst->n == 2 && gt_num_cpus() >= 3 ? gt_num_cpus() - 3 : gt_num_cpus() - 1;

    gt_settings_t s;
    if (inst->n == 2) gt_coord_settings_r2(&s);
    else if (opt_graded) gt_coord_settings_r1(&s);
    else gt_settings_default(&s);
    relay = aligned_alloc(16, (gt_relay_size() + 15) & ~(size_t)15);
    if (!relay) { GT_LOGE("out of memory"); return 1; }
    gt_relay_init(relay, &s);
    gt_mutex_init_pi(&rlock);
    gt_hist_reset(&lat_hist);
    gt_hist_reset(&proc_hist);

    mkdir("/data/gridtrip", 0755);
    mkdir(rec_dir, 0755);
    size_t rsz = (gt_rec_size(REC_PRE, REC_POST_MAX) + 15) & ~(size_t)15;
    for (int k = 0; k < 2; k++) {
        rec[k] = aligned_alloc(16, rsz);
        if (!rec[k]) { GT_LOGE("out of memory"); return 1; }
        gt_rec_init(rec[k], REC_PRE, REC_POST_MAX, "GRIDTRIP", inst->ied);
        gt_rec_set_window(rec[k], REC_POST);
    }
    chid_rec = ChannelCreate(_NTO_CHF_PRIVATE);
    coid_rec = ConnectAttach(0, 0, chid_rec, _NTO_SIDE_CHANNEL, 0);

    rm = gt_rm_create();
    if (!rm) return 1;
    node_relay = gt_rm_add_node(rm, pair == 'b' ? inst->dev_relay_b : inst->dev_relay, render, command, NULL);
    node_events = gt_rm_add_stream(rm, pair == 'b' ? inst->dev_events_b : inst->dev_events, 100);
    if (node_relay < 0 || node_events < 0) return 1;
    gt_rm_set_gate(rm, node_relay, gt_secpol_gate_relay);   /* S4: writes need a policy permission */
    pc_events = gt_rm_pulse_attach(rm, on_events, NULL);
    pc_record = gt_rm_pulse_attach(rm, on_record, NULL);

    gt_gpub_cfg_t gc = { inst->relay_gocbref, inst->relay_datset, inst->relay_goid, inst->relay_appid, { 0 }, GT_RG_N,
                         { GT_GV_BOOL, GT_GV_BOOL, GT_GV_BOOL, GT_GV_INT32, GT_GV_BOOL }, 61, -1, opt_role != NULL };
    memcpy(gc.dst, inst->relay_dst, 6);
    if (pair == 'b') {
        gc.gocbref = inst->relayb_gocbref; gc.datset = inst->relayb_datset; gc.goid = inst->relayb_goid;
        gc.appid = inst->relayb_appid;
        memcpy(gc.dst, inst->relayb_dst, 6);
    }
    int32_t init[GT_RG_N] = { 0, 0, 0, 0, 0 };
    if (gt_gpub_init(&gpub, ifname, &gc, init)) return 1;
    if (opt_role) {
        gt_peer_cfg_t pc = { pair, pair == 'a', opt_hb_every, opt_hb_miss, opt_hb_ms, 62, go_active, go_standby,
                             inst->peer_a, inst->peer_b, !opt_watch };
        if (gt_peer_start(&pc)) return 1;
    }

    pthread_t tsv, tgr, trec;
    if (gt_thread_start(&trec, "comtrade", 10, -1, rec_thread, NULL)) return 1;
    if (gt_thread_start(&tgr, "goose-rx", 62, -1, goose_rx_thread, NULL)) return 1;
    if (gt_thread_start(&tsv, "sv", opt_prio, opt_cpu, sv_thread, NULL)) return 1;
    GT_LOGI("gt-relay instance %d%s running on %s: SV %s in, GOOSE %s out%s, breaker GOOSE %s in", inst->n,
            pair == 'b' ? " (standby b)" : "", ifname, inst->sv_id, gc.gocbref, opt_role ? " while active" : "",
            inst->brk_gocbref);

    gt_signals_main();
    gt_rm_run(rm);

    GT_LOGI("gt-relay stopping");
    if (opt_role) gt_peer_stop();
    gt_stop = 1;
    pthread_join(tsv, NULL);
    pthread_join(tgr, NULL);
    MsgSendPulse(coid_rec, -1, _PULSE_CODE_MINAVAIL, 0);
    pthread_join(trec, NULL);
    gt_gpub_stop(&gpub);
    return 0;
}
