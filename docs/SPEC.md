# GridTrip core spec (shared by every module)

Language: C11, POSIX only in `src/core/`. No QNX headers, no allocation after init, no global state. The same core compiles for the host (unit tests) and for QNX 8.0 (qcc).

## Constants

```c
#define GT_F0_HZ        50.0        /* nominal frequency */
#define GT_SPC          80          /* samples per cycle (IEC 61850-9-2LE protection) */
#define GT_FS_HZ        4000.0      /* GT_F0_HZ * GT_SPC */
#define GT_TS_NS        250000LL    /* sample period in ns */
```

Time is `int64_t` nanoseconds on one monotonic clock (`t_ns`). Currents are primary amperes (float). Phases: A=0, B=1, C=2.

## src/core/phasor.h

Sliding one cycle DFT, exact recursive update, harmonics 1 and 2 per phase.

```c
typedef struct { float re, im; } gt_phasor_t;
typedef struct { /* private */ float buf[GT_SPC]; int idx; int filled; float h1_re, h1_im, h2_re, h2_im; int since_resync; } gt_dft_t;
void        gt_dft_init(gt_dft_t *d);
void        gt_dft_push(gt_dft_t *d, float x);      /* one sample */
int         gt_dft_ready(const gt_dft_t *d);         /* 1 after one full cycle */
gt_phasor_t gt_dft_h1(const gt_dft_t *d);            /* fundamental, RMS scaled */
gt_phasor_t gt_dft_h2(const gt_dft_t *d);            /* 2nd harmonic, RMS scaled */
float       gt_mag(gt_phasor_t p);
```
Resync from the buffer every cycle to stop float drift.

## src/core/relay.h

```c
typedef enum { GT_CURVE_SI, GT_CURVE_VI, GT_CURVE_EI, GT_CURVE_LTI } gt_curve_t; /* IEC 60255-151 */

typedef struct {
    /* 50 instantaneous overcurrent */
    int   en50;  float pickup50_a;  int64_t delay50_ns;        /* definite time, 0 = instantaneous */
    /* 51 inverse time overcurrent */
    int   en51;  float pickup51_a;  gt_curve_t curve; float tms;
    /* second harmonic inrush blocking (blocks 50 and 51 per phase) */
    int   en_inrush; float h2_ratio;                           /* block when |I2|/|I1| >= ratio, e.g. 0.15 */
    /* 50BF breaker failure */
    int   en50bf; float bf_current_a; int64_t bf_time_ns;      /* current still above after a trip for bf_time -> upstream trip */
    /* 79 auto reclose */
    int   en79; int shots; int64_t dead_ns[4]; int64_t reclaim_ns;
    int64_t reset51_ns;     /* 51 definite reset time, default 40 ms, 0 = instantaneous */
} gt_settings_t;

void gt_settings_default(gt_settings_t *s);   /* sane 11 kV feeder defaults; documented in the header */
int  gt_settings_validate(const gt_settings_t *s, char *why, int why_len); /* 0 ok */

typedef enum {
    GT_EV_PICKUP, GT_EV_DROPOUT, GT_EV_TRIP, GT_EV_INRUSH_BLOCK, GT_EV_BREAKER_OPEN, GT_EV_BREAKER_CLOSED,
    GT_EV_FAULT_CLEARED, GT_EV_BF_TRIP, GT_EV_RECLOSE, GT_EV_RECLAIM_OK, GT_EV_LOCKOUT, GT_EV_RESET,
    GT_EV_SV_INVALID, GT_EV_SV_VALID
} gt_event_type_t;

typedef enum { GT_EL_NONE, GT_EL_50, GT_EL_51, GT_EL_BF, GT_EL_79 } gt_element_t;

typedef struct {
    int64_t t_ns; gt_event_type_t type; gt_element_t element; int phase; /* -1 if none */
    float value_a;      /* current that caused it, if any */
} gt_event_t;

typedef struct {
    unsigned trip:1;        /* command own breaker open (latched until breaker reports open) */
    unsigned close:1;       /* command own breaker close (one sample pulse) */
    unsigned bf_trip:1;     /* command upstream breaker open */
} gt_cmd_t;

typedef enum { GT_79_READY, GT_79_DEAD, GT_79_RECLAIM, GT_79_LOCKOUT } gt_79_state_t;

typedef struct {
    gt_cmd_t cmd;
    unsigned picked50:3, picked51:3, blocked:3;     /* per phase bitmasks */
    gt_79_state_t ar_state; int shot;
    float ia_rms, ib_rms, ic_rms;   /* held at the last valid value during a measurement hold */
    int valid;                      /* 0 during a measurement hold */
} gt_status_t;

typedef struct gt_relay gt_relay_t;  /* opaque, caller provides storage via gt_relay_size() or a static struct in relay.c */
size_t      gt_relay_size(void);
void        gt_relay_init(gt_relay_t *r, const gt_settings_t *s);
int         gt_relay_apply_settings(gt_relay_t *r, const gt_settings_t *s); /* live change; 0 ok */
/* One sample. breaker_closed is the latest status from the breaker. Events are appended to ev (cap ev_cap), count returned. */
int         gt_relay_step(gt_relay_t *r, int64_t t_ns, const float i_abc[3], int breaker_closed,
                          gt_status_t *out, gt_event_t *ev, int ev_cap);
void        gt_relay_reset_lockout(gt_relay_t *r, int64_t t_ns);  /* operator reset */
void        gt_relay_invalidate(gt_relay_t *r, int64_t t_ns);     /* sample stream broken: hold, see below */
void        gt_relay_hold_stats(const gt_relay_t *r, unsigned long *holds, int64_t *held_ns);
double      gt_iec_time_s(gt_curve_t c, double tms, double i_over_ip); /* IEC 60255-151 formula; INFINITY if <= 1 */
```

Behaviour:
- 50 and 51 act per phase on the fundamental magnitude, only after the DFT is ready.
- 51 uses integration: accumulate `dt / t_iec(I)` while above pickup; trip when the sum reaches 1. Reset is definite time (IEC 60255-151): after a dropout the sum is kept for `reset51_ns` and cleared only if 51 has not picked up again by then (default 40 ms, two cycles: rides through a one or two cycle dip of the measured current, far below the 500 ms shortest dead time; 0 gives the instantaneous reset).
- Measurement hold (`gt_relay_invalidate`, the IEC 61850-9-2 practice of not judging on invalid or missing samples): called when the sample stream breaks (a gap in smpCnt that is not bridged, or a sample whose quality is not good). Until the next one cycle of contiguous samples has refilled the DFT window no element changes state: no pickups or dropouts, 51 integrators, the 50 delay, the 51 reset timer and the 50BF timer frozen, inrush state frozen, no FAULT_CLEARED, a latched trip stays latched, published RMS values held at the last valid ones; 79 timers keep running on the sample clock. `GT_EV_SV_INVALID` / `GT_EV_SV_VALID` mark the start and end of a hold, at most one pair per second; `gt_relay_hold_stats` counts every hold and the time held.
- Inrush block: per phase, if `|I2|/|I1| >= h2_ratio` the phase is blocked for 50 and 51 (event once on entry).
- Trip: `cmd.trip` stays 1 until `breaker_closed == 0`. Then `GT_EV_BREAKER_OPEN`; when all phase currents fall below `bf_current_a` -> `GT_EV_FAULT_CLEARED`.
- 50BF: started at trip; if any phase current is still above `bf_current_a` after `bf_time_ns`, set `cmd.bf_trip` (latched) and `GT_EV_BF_TRIP`. 79 goes to lockout.
- 79: on a protection trip with the breaker then open and the fault cleared: if shots remain, wait `dead_ns[shot]` then pulse `cmd.close` (`GT_EV_RECLOSE`). After the breaker closes, `reclaim_ns` without a new trip -> `GT_EV_RECLAIM_OK`, shot counter resets. A trip during reclaim uses the next shot; no shots left -> `GT_EV_LOCKOUT`. In lockout no reclose until `gt_relay_reset_lockout`.
- Never allocate, never block, bounded work per sample.

## src/core/grid.h  (feeder model, the ground truth)

Three phase source behind an impedance feeding a line to a load, with an own breaker (relay controlled) and an upstream breaker. Per phase series RL solved with exact discretisation each sample; DC offset arises naturally from the fault inception angle.

```c
typedef enum { GT_FT_NONE, GT_FT_3PH, GT_FT_AG, GT_FT_BG, GT_FT_CG, GT_FT_AB, GT_FT_BC, GT_FT_CA } gt_fault_type_t;

typedef struct {
    double v_ll_kv;            /* 11.0 */
    double src_r_ohm, src_x_ohm;
    double line_r_ohm, line_x_ohm;   /* full line */
    double load_mva, load_pf;
    double brk_open_ns, brk_close_ns;   /* mechanical times, e.g. 40 ms / 60 ms */
} gt_grid_cfg_t;

typedef struct {
    gt_fault_type_t type; double location;   /* 0..1 along the line */
    double r_fault_ohm; double inception_deg;
    int permanent;             /* 0: the arc clears once the line is de-energised */
} gt_fault_t;

typedef struct gt_grid gt_grid_t;
size_t gt_grid_size(void);
void   gt_grid_init(gt_grid_t *g, const gt_grid_cfg_t *c, uint32_t seed);
void   gt_grid_cfg_default(gt_grid_cfg_t *c);
void   gt_grid_apply_fault(gt_grid_t *g, int64_t t_ns, const gt_fault_t *f);
void   gt_grid_energise_transformer(gt_grid_t *g, int64_t t_ns, double peak_a, double tau_s, double h2_share); /* inrush */
void   gt_grid_set_load(gt_grid_t *g, double load_mva);
void   gt_grid_cmd(gt_grid_t *g, int64_t t_ns, int open_own, int close_own, int open_upstream);
void   gt_grid_jam_breaker(gt_grid_t *g, int jammed);   /* own breaker ignores open commands */
/* Advance one sample; writes phase currents seen by the relay CT (own feeder) and breaker states. */
void   gt_grid_step(gt_grid_t *g, int64_t t_ns, float i_abc[3], int *own_closed, int *upstream_closed);
```

### Sectionalised feeder (opt in)

`cfg.sect_location` in (0, 1) adds a second breaker Q2 with its own CT part way along the line and a tap load on the source side of Q2 (`tap_load_mva`, `tap_load_pf`); `load_mva` is then the far load beyond Q2. 0 (the default) keeps the single breaker model and its numbers bit for bit. Same exact solution with four three phase branches (12 states); method and assumptions in `grid.h`. `gt_grid_cfg_sectionalised()` gives Q2 at 5 km, 2.5 MVA before and 2.5 MVA beyond it.

```c
void gt_grid_cfg_sectionalised(gt_grid_cfg_t *c);
int  gt_grid_has_q2(const gt_grid_t *g);
void gt_grid_cmd_q2(gt_grid_t *g, int64_t t_ns, int open, int close);
void gt_grid_jam_q2(gt_grid_t *g, int jammed);
void gt_grid_set_tap_load(gt_grid_t *g, double mva);
void gt_grid_q2_sample(const gt_grid_t *g, float i_abc[3], int *q2_closed); /* CT2 after gt_grid_step */
void gt_grid_steady_rms_q2(const gt_grid_t *g, double rms_a[3]);
void gt_grid_steady_rms_tap(const gt_grid_t *g, double rms_a[3]);
void gt_grid_q2_voltage(const gt_grid_t *g, float v_abc[3]);              /* node M, the R2 VT */
```

## src/core/comtrade.h

ASCII COMTRADE (IEEE C37.111-1999): `.cfg` + `.dat`. Analog channels IA, IB, IC; digital channels TRIP, CLOSE, BRK_CLOSED, BF_TRIP. Ring buffer recorder with pre trigger.

```c
typedef struct gt_rec gt_rec_t;
size_t gt_rec_size(int pre_samples, int post_samples);
void   gt_rec_init(gt_rec_t *r, int pre_samples, int post_samples, const char *station, const char *device);
void   gt_rec_push(gt_rec_t *r, int64_t t_ns, const float i_abc[3], unsigned digital_bits);
void   gt_rec_trigger(gt_rec_t *r, int64_t t_ns);   /* starts post window if not already recording */
int    gt_rec_done(const gt_rec_t *r);
int    gt_rec_write(const gt_rec_t *r, const char *path_no_ext); /* writes .cfg and .dat, 0 ok */
```

## Scenario suite (tests/scenarios)

A scenario = grid config + settings + timed actions (fault, inrush, load step, jam) + a label stating the expected outcome from physics and design intent, not from the relay's formula:
`expect`: one of `NO_TRIP`, `TRIP_50`, `TRIP_51`, `RECLOSE_OK` (temporary fault, power restored), `LOCKOUT` (permanent fault), `BF_UPSTREAM` (jammed breaker), `INRUSH_BLOCKED`.
The runner drives grid -> relay -> grid each sample, collects events, and writes one JSON line per scenario with measured times (fault start to trip command, to breaker open, to clear, to reclose) and pass/fail.
