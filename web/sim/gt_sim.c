/*
 * GridTrip in the browser: the same grid model (src/core/grid.c) and relay core
 * (src/core/relay.c, phasor.c) that run on QNX, compiled to WebAssembly and
 * stepped sample by sample, 4000 samples a second, in a closed loop:
 *
 *   gt_grid_step -> gt_relay_step -> gt_grid_cmd
 *
 * the loop the scenario runner (tools/gt_scenarios.c) uses. Only the QNX
 * processes around the core (resource managers, message passing, GOOSE on the
 * wire, the standby pair, the security policy) are not here: in the browser the
 * relay's trip goes straight to the breaker model.
 *
 * Build: web/sim/build.sh (clang --target=wasm32-wasi, no main, no allocation).
 */
#include <stdint.h>
#include <string.h>
#include <math.h>

#include "gt_const.h"
#include "grid.h"
#include "relay.h"

#define EXPORT(n) __attribute__((export_name(#n)))

#define GRID_BYTES  (1u << 20)
#define RELAY_BYTES (1u << 16)
#define RING        16000           /* 4 s of samples */
#define EVQ         512

static _Alignas(16) unsigned char gmem[GRID_BYTES];
static _Alignas(16) unsigned char rmem[RELAY_BYTES];
static gt_grid_t *g;
static gt_relay_t *r;
static gt_grid_cfg_t cfg;
static gt_settings_t set;
static gt_status_t st;
static int64_t t_ns;
static int own_closed = 1, up_closed = 1, jammed;
static double load_mva;
static gt_fault_t fault_now;

/* events for the page: time, type, element, phase, value, fault start */
typedef struct { double t_ns, t_fault_ns; int32_t type, element, phase; float value; } sim_ev_t;
static sim_ev_t evq[EVQ];
static int evn;
static gt_event_t evb[32];

/* waveform ring: CT currents and digital channels per sample */
static float ring_i[RING][3];
static uint8_t ring_d[RING];            /* bit0 trip, bit1 close, bit2 own breaker closed, bit3 bf trip */
static uint32_t nsamp;

/* plant RMS over the last cycle, from the ring */
static float plant_rms[3];

EXPORT(sim_init) int sim_init(uint32_t seed) {
    if (gt_grid_size() > GRID_BYTES || gt_relay_size() > RELAY_BYTES) return -1;
    g = (gt_grid_t *)gmem;
    r = (gt_relay_t *)rmem;
    gt_grid_cfg_default(&cfg);
    gt_grid_init(g, &cfg, seed);
    gt_settings_default(&set);
    gt_relay_init(r, &set);
    load_mva = cfg.load_mva;
    memset(&fault_now, 0, sizeof fault_now);
    t_ns = 0; nsamp = 0; evn = 0; jammed = 0; own_closed = up_closed = 1;
    memset(&st, 0, sizeof st);
    return 0;
}

static void push_ev(const gt_event_t *e) {
    if (evn >= EVQ) return;
    sim_ev_t *o = &evq[evn++];
    o->t_ns = (double)e->t_ns;
    int64_t tf = gt_grid_fault_inception_ns(g);
    o->t_fault_ns = (double)tf;
    o->type = e->type; o->element = e->element; o->phase = e->phase; o->value = e->value_a;
}

/* advance n samples */
EXPORT(sim_run) void sim_run(int n) {
    for (int k = 0; k < n; k++) {
        t_ns += GT_TS_NS;
        float i[3];
        gt_grid_step(g, t_ns, i, &own_closed, &up_closed);
        int ne = gt_relay_step(r, t_ns, i, own_closed, &st, evb, 32);
        gt_grid_cmd(g, t_ns, st.cmd.trip, st.cmd.close, st.cmd.bf_trip);
        for (int e = 0; e < ne; e++) push_ev(&evb[e]);
        uint32_t s = nsamp % RING;
        memcpy(ring_i[s], i, sizeof i);
        ring_d[s] = (uint8_t)((st.cmd.trip ? 1 : 0) | (st.cmd.close ? 2 : 0) | (own_closed ? 4 : 0) | (st.cmd.bf_trip ? 8 : 0));
        nsamp++;
    }
    for (int p = 0; p < 3; p++) {
        double acc = 0; uint32_t m = nsamp < GT_SPC ? nsamp : GT_SPC;
        for (uint32_t k = 0; k < m; k++) { float v = ring_i[(nsamp - 1 - k) % RING][p]; acc += (double)v * v; }
        plant_rms[p] = m ? (float)sqrt(acc / m) : 0.0f;
    }
}

/* plant commands, the same as gt-plant's */
EXPORT(sim_fault) void sim_fault(int type, double loc, double rf, double deg, int perm) {
    gt_fault_t f = { (gt_fault_type_t)type, loc, rf, deg, perm };
    gt_grid_apply_fault(g, t_ns, &f);
    fault_now = f;
}
EXPORT(sim_clear) void sim_clear(void) {
    gt_fault_t f = { GT_FT_NONE, 0, 0, 0, 0 };
    gt_grid_apply_fault(g, t_ns, &f);
    fault_now.type = GT_FT_NONE;
}
EXPORT(sim_inrush) void sim_inrush(double pk, double tau, double h2) { gt_grid_energise_transformer(g, t_ns, pk, tau, h2); }
EXPORT(sim_load) void sim_load(double mva) { gt_grid_set_load(g, mva); load_mva = mva; }
EXPORT(sim_jam) void sim_jam(int j) { gt_grid_jam_breaker(g, j); jammed = j; }
EXPORT(sim_close_own) void sim_close_own(void) { gt_grid_cmd(g, t_ns, 0, 1, 0); }
EXPORT(sim_close_up) void sim_close_up(void) { gt_grid_close_upstream(g, t_ns); }
EXPORT(sim_reset_lockout) void sim_reset_lockout(void) { gt_relay_reset_lockout(r, t_ns); }
/* state */
EXPORT(sim_t) double sim_t(void) { return (double)t_ns; }
EXPORT(sim_nsamp) uint32_t sim_nsamp(void) { return nsamp; }
EXPORT(sim_own) int sim_own(void) { return own_closed; }
EXPORT(sim_up) int sim_up(void) { return up_closed; }
EXPORT(sim_jammed) int sim_jammed(void) { return jammed; }
EXPORT(sim_load_mva) double sim_load_mva(void) { return load_mva; }
EXPORT(sim_fault_active) int sim_fault_active(void) { return gt_grid_fault_active(g); }
EXPORT(sim_fault_t) double sim_fault_t(void) { return (double)gt_grid_fault_inception_ns(g); }
EXPORT(sim_fault_type) int sim_fault_type(void) { return fault_now.type; }
EXPORT(sim_fault_loc) double sim_fault_loc(void) { return fault_now.location; }
EXPORT(sim_fault_perm) int sim_fault_perm(void) { return fault_now.permanent; }
EXPORT(sim_plant_rms) float *sim_plant_rms(void) { return plant_rms; }
EXPORT(sim_relay_rms) float sim_relay_rms(int p) { return p == 0 ? st.ia_rms : p == 1 ? st.ib_rms : st.ic_rms; }
EXPORT(sim_status) int sim_status(void) {
    /* bits: 0-2 picked50, 3-5 picked51, 6-8 blocked, 9 trip, 10 close, 11 bf_trip, 12-13 ar_state, 14-17 shot, 18 valid */
    return (int)(st.picked50 | (st.picked51 << 3) | (st.blocked << 6) | (st.cmd.trip << 9) | (st.cmd.close << 10) |
                 (st.cmd.bf_trip << 11) | ((unsigned)st.ar_state << 12) | ((unsigned)st.shot << 14) | ((unsigned)st.valid << 18));
}
EXPORT(sim_ev_count) int sim_ev_count(void) { return evn; }
EXPORT(sim_ev_ptr) sim_ev_t *sim_ev_ptr(void) { return evq; }
EXPORT(sim_ev_clear) void sim_ev_clear(void) { evn = 0; }
EXPORT(sim_ring_i) float *sim_ring_i(void) { return &ring_i[0][0]; }
EXPORT(sim_ring_d) uint8_t *sim_ring_d(void) { return ring_d; }
EXPORT(sim_ring_len) int sim_ring_len(void) { return RING; }

/* settings the console shows */
EXPORT(sim_set) double sim_set(int k) {
    switch (k) {
    case 0: return set.pickup50_a;   case 1: return set.pickup51_a;   case 2: return set.tms;
    case 3: return set.curve;        case 4: return set.h2_ratio;     case 5: return set.bf_current_a;
    case 6: return (double)set.bf_time_ns; case 7: return set.shots; case 8: return (double)set.dead_ns[0];
    case 9: return (double)set.dead_ns[1]; case 10: return (double)set.reclaim_ns; case 11: return (double)set.delay50_ns;
    case 12: return (double)set.reset51_ns;
    default: return 0;
    }
}
EXPORT(sim_iec_time) double sim_iec_time(int c, double tms, double m) { return gt_iec_time_s((gt_curve_t)c, tms, m); }
