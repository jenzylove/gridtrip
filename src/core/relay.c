/* GridTrip: protection relay elements. Behaviour is documented in relay.h. */
#include "relay.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define GT_CYCLE_NS (GT_TS_NS * GT_SPC)

struct gt_relay {
    gt_settings_t s;
    gt_dft_t dft[3];
    float i1[3], i2[3];
    int   trans_left[3];     /* samples until the DFT window is clean after a disturbance */
    float trans_dmax[3];     /* largest sample change seen in the present transition */

    int     have_t;
    int64_t last_t;

    /* per phase elements */
    unsigned picked50, picked51;
    unsigned blocked;            /* inrush block declared on a clean window */
    unsigned restrain;           /* provisional restraint while the window is in transition */
    unsigned block_reported;     /* GT_EV_INRUSH_BLOCK already reported for the present block */
    int64_t  t50_start[3];
    double   acc51[3];
    int64_t  t51_drop[3];        /* dropout time while the 51 reset time runs, -1 if none */

    /* measurement hold */
    int      hold_left;          /* samples still needed to refill the DFT window */
    int      hold_reported;      /* SV_INVALID was reported for the present hold */
    int64_t  hold_ev_t;          /* time of the last reported SV_INVALID, -1 if none */
    unsigned long holds;
    int64_t  held_ns;

    /* breaker and trip */
    int     brk_known, brk_closed;
    int     trip_latched;
    int     seq_active;          /* a trip was issued and the fault is not yet cleared */
    int     cleared;             /* the fault of the last trip has been cleared */

    /* 50BF */
    int     bf_running;
    int64_t bf_start;
    int     bf_tripped;

    /* 79 */
    gt_79_state_t ar;
    int     shot;
    int     dead_running;
    int64_t dead_start;
    int     await_close;
    int64_t close_cmd_t;
    int     reclaim_running;
    int64_t reclaim_start;

    /* operator reset requested between steps */
    int     reset_pending;
    int64_t reset_t;

    unsigned long ev_dropped;
};

/* ---------------------------------------------------------------- events */

typedef struct {
    gt_event_t *ev;
    int cap, n;
    gt_relay_t *r;
} ev_sink_t;

static void emit(ev_sink_t *k, int64_t t, gt_event_type_t type, gt_element_t el, int phase, float value)
{
    if (k->ev && k->n < k->cap) {
        gt_event_t *e = &k->ev[k->n++];
        e->t_ns = t;
        e->type = type;
        e->element = el;
        e->phase = phase;
        e->value_a = value;
    } else {
        k->r->ev_dropped++;
    }
}

/* -------------------------------------------------------------- settings */

void gt_settings_default(gt_settings_t *s)
{
    memset(s, 0, sizeof *s);
    s->en50 = 1;      s->pickup50_a = 3000.0f; s->delay50_ns = 0;
    s->en51 = 1;      s->pickup51_a = 400.0f;  s->curve = GT_CURVE_SI; s->tms = 0.10f;
    s->en_inrush = 1; s->h2_ratio = 0.15f; s->inrush_blocks_50 = 0;
    s->en50bf = 1;    s->bf_current_a = 120.0f; s->bf_time_ns = 150000000LL;
    s->reset51_ns = 40000000LL;
    s->en79 = 1;      s->shots = 2;
    s->dead_ns[0] = 500000000LL;
    s->dead_ns[1] = 5000000000LL;
    s->dead_ns[2] = 15000000000LL;
    s->dead_ns[3] = 30000000000LL;
    s->reclaim_ns = 10000000000LL;
}

static int fail(char *why, int why_len, const char *msg)
{
    if (why && why_len > 0)
        snprintf(why, (size_t)why_len, "%s", msg);
    return -1;
}

static int pos_finite(float v) { return isfinite(v) && v > 0.0f; }

int gt_settings_validate(const gt_settings_t *s, char *why, int why_len)
{
    if (!s)
        return fail(why, why_len, "No settings were given.");
    if (s->en50 && !pos_finite(s->pickup50_a))
        return fail(why, why_len, "The 50 pickup must be a positive current.");
    if (s->en50 && (s->delay50_ns < 0 || s->delay50_ns > 60000000000LL))
        return fail(why, why_len, "The 50 delay must be between 0 and 60 seconds.");
    if (s->en51 && !pos_finite(s->pickup51_a))
        return fail(why, why_len, "The 51 pickup must be a positive current.");
    if (s->en51 && (s->curve < GT_CURVE_SI || s->curve > GT_CURVE_LTI))
        return fail(why, why_len, "The 51 curve must be SI, VI, EI or LTI.");
    if (s->en51 && !(isfinite(s->tms) && s->tms >= 0.01f && s->tms <= 10.0f))
        return fail(why, why_len, "The 51 time multiplier must be between 0.01 and 10.");
    if (s->en51 && (s->reset51_ns < 0 || s->reset51_ns > 60000000000LL))
        return fail(why, why_len, "The 51 reset time must be between 0 and 60 seconds.");
    if (s->en_inrush && !(isfinite(s->h2_ratio) && s->h2_ratio > 0.0f && s->h2_ratio < 1.0f))
        return fail(why, why_len, "The inrush ratio must be between 0 and 1.");
    /* bf_current_a also defines "fault cleared", so it is checked even with 50BF off */
    if (!pos_finite(s->bf_current_a))
        return fail(why, why_len, "The breaker failure current must be a positive current.");
    if (s->en50bf && (s->bf_time_ns <= 0 || s->bf_time_ns > 10000000000LL))
        return fail(why, why_len, "The breaker failure time must be above 0 and at most 10 seconds.");
    if (s->en79) {
        if (s->shots < 0 || s->shots > GT_79_MAX_SHOTS)
            return fail(why, why_len, "The reclose shots must be between 0 and 4.");
        for (int i = 0; i < s->shots; i++)
            if (s->dead_ns[i] < GT_CYCLE_NS || s->dead_ns[i] > 600000000000LL)
                return fail(why, why_len, "Each dead time must be between one cycle and 600 seconds.");
        if (s->reclaim_ns <= 0 || s->reclaim_ns > 600000000000LL)
            return fail(why, why_len, "The reclaim time must be above 0 and at most 600 seconds.");
    }
    if (!s->en50 && !s->en51)
        return fail(why, why_len, "At least one of 50 and 51 must be enabled.");
    if (why && why_len > 0)
        why[0] = '\0';
    return 0;
}

/* ------------------------------------------------------------ IEC curves */

double gt_iec_time_s(gt_curve_t c, double tms, double i_over_ip)
{
    double k, a;
    switch (c) {
    case GT_CURVE_SI:  k = 0.14;  a = 0.02; break;
    case GT_CURVE_VI:  k = 13.5;  a = 1.0;  break;
    case GT_CURVE_EI:  k = 80.0;  a = 2.0;  break;
    case GT_CURVE_LTI: k = 120.0; a = 1.0;  break;
    default: return INFINITY;
    }
    if (!(i_over_ip > 1.0))
        return INFINITY;
    double den = pow(i_over_ip, a) - 1.0;
    if (!(den > 0.0))
        return INFINITY;
    return tms * k / den;
}

/* ------------------------------------------------------------- lifecycle */

size_t gt_relay_size(void) { return sizeof(gt_relay_t); }

const gt_settings_t *gt_relay_settings(const gt_relay_t *r) { return &r->s; }

unsigned long gt_relay_events_dropped(const gt_relay_t *r) { return r->ev_dropped; }

void gt_relay_init(gt_relay_t *r, const gt_settings_t *s)
{
    memset(r, 0, sizeof *r);
    if (s && gt_settings_validate(s, NULL, 0) == 0)
        r->s = *s;
    else
        gt_settings_default(&r->s);
    for (int p = 0; p < 3; p++) {
        gt_dft_init(&r->dft[p]);
        r->t51_drop[p] = -1;
    }
    r->ar = GT_79_READY;
    r->hold_ev_t = -1;
}

void gt_relay_invalidate(gt_relay_t *r, int64_t t_ns)
{
    (void)t_ns;
    if (r->hold_left == 0)
        r->holds++;
    r->hold_left = GT_SPC;
}

void gt_relay_hold_stats(const gt_relay_t *r, unsigned long *holds, int64_t *held_ns)
{
    if (holds) *holds = r->holds;
    if (held_ns) *held_ns = r->held_ns;
}

int gt_relay_apply_settings(gt_relay_t *r, const gt_settings_t *s)
{
    if (gt_settings_validate(s, NULL, 0) != 0)
        return -1;
    r->s = *s;
    /* Element states carry over: the 51 integrator is a fraction of the
     * operate time and stays meaningful across a curve change. */
    if (!s->en50) r->picked50 = 0;
    if (!s->en51) { r->picked51 = 0; r->acc51[0] = r->acc51[1] = r->acc51[2] = 0.0; }
    if (!s->en_inrush) r->blocked = r->restrain = r->block_reported = 0;
    if (!s->en50bf) r->bf_running = 0;
    if (!s->en79) {
        if (r->ar != GT_79_LOCKOUT) r->ar = GT_79_READY;
        r->shot = 0;
        r->dead_running = r->await_close = r->reclaim_running = 0;
    } else if (r->shot > s->shots && r->ar != GT_79_LOCKOUT) {
        r->shot = s->shots;
    }
    return 0;
}

void gt_relay_reset_lockout(gt_relay_t *r, int64_t t_ns)
{
    r->reset_pending = 1;
    r->reset_t = t_ns;
}

/* ------------------------------------------------------------------- 79 */

static void ar_lockout(gt_relay_t *r, ev_sink_t *k, int64_t t)
{
    if (r->ar == GT_79_LOCKOUT)
        return;
    r->ar = GT_79_LOCKOUT;
    r->dead_running = r->await_close = r->reclaim_running = 0;
    emit(k, t, GT_EV_LOCKOUT, GT_EL_79, -1, 0.0f);
}

/* A protection trip (50 or 51) was just issued. */
static void ar_on_trip(gt_relay_t *r, ev_sink_t *k, int64_t t)
{
    if (!r->s.en79 || r->ar == GT_79_LOCKOUT || r->ar == GT_79_DEAD)
        return;
    if (r->shot < r->s.shots) {
        r->ar = GT_79_DEAD;
        r->dead_running = 0;
        r->await_close = 0;
        r->reclaim_running = 0;
    } else {
        ar_lockout(r, k, t);
    }
}

static void ar_step(gt_relay_t *r, ev_sink_t *k, int64_t t, int bc, gt_cmd_t *cmd)
{
    if (!r->s.en79)
        return;
    switch (r->ar) {
    case GT_79_READY:
    case GT_79_LOCKOUT:
        break;
    case GT_79_DEAD:
        if (!r->dead_running && r->cleared && !bc && !r->trip_latched) {
            r->dead_running = 1;
            r->dead_start = t;
        }
        if (r->dead_running && t - r->dead_start >= r->s.dead_ns[r->shot]) {
            cmd->close = 1;
            emit(k, t, GT_EV_RECLOSE, GT_EL_79, -1, 0.0f);
            r->shot++;
            r->dead_running = 0;
            r->ar = GT_79_RECLAIM;
            r->await_close = 1;
            r->close_cmd_t = t;
            r->reclaim_running = 0;
        }
        break;
    case GT_79_RECLAIM:
        if (r->await_close && t - r->close_cmd_t >= GT_79_CLOSE_FAIL_NS) {
            ar_lockout(r, k, t);
        } else if (r->reclaim_running && t - r->reclaim_start >= r->s.reclaim_ns) {
            emit(k, t, GT_EV_RECLAIM_OK, GT_EL_79, -1, 0.0f);
            r->ar = GT_79_READY;
            r->shot = 0;
            r->reclaim_running = 0;
        }
        break;
    }
}

/* ----------------------------------------------------------------- step */

int gt_relay_step(gt_relay_t *r, int64_t t_ns, const float i_abc[3], int breaker_closed,
                  gt_status_t *out, gt_event_t *ev, int ev_cap)
{
    ev_sink_t k = { ev, ev_cap > 0 ? ev_cap : 0, 0, r };
    gt_cmd_t cmd = { 0, 0, 0 };
    const gt_settings_t *s = &r->s;
    int bc = breaker_closed ? 1 : 0;

    /* time step for the 51 integrator, clamped to [0, one cycle] */
    int64_t dt = r->have_t ? t_ns - r->last_t : GT_TS_NS;
    if (dt < 0) dt = 0;
    int64_t dt_raw = r->have_t ? t_ns - r->last_t : GT_TS_NS;
    if (dt_raw < 0) dt_raw = 0;
    if (dt > GT_CYCLE_NS) dt = GT_CYCLE_NS;
    r->have_t = 1;
    r->last_t = t_ns;

    /* measurement hold: this sample refills the window; nothing is judged on it */
    int hold = r->hold_left > 0;
    if (hold) {
        r->held_ns += dt_raw;
        if (!r->hold_reported && (r->hold_ev_t < 0 || t_ns - r->hold_ev_t >= 1000000000LL)) {
            r->hold_reported = 1;
            r->hold_ev_t = t_ns;
            emit(&k, t_ns, GT_EV_SV_INVALID, GT_EL_NONE, -1, 0.0f);
        }
        /* frozen timers: move their start by the time that passes */
        for (int p = 0; p < 3; p++) {
            r->t50_start[p] += dt_raw;
            if (r->t51_drop[p] >= 0) r->t51_drop[p] += dt_raw;
        }
        r->bf_start += dt_raw;
    }

    /* phasors, and the disturbance detector: a sample that differs from the
     * one a cycle earlier by more than GT_DIST_RATIO of the present peak
     * starts a transition; the window is clean again once it holds only
     * samples taken after the change (one cycle plus a small margin). */
    for (int p = 0; p < 3; p++) {
        const gt_dft_t *d = &r->dft[p];
        float x_old = d->buf[d->idx];        /* sample one cycle ago, overwritten by this push */
        int had_cycle = gt_dft_ready(d);
        gt_dft_push(&r->dft[p], i_abc[p]);
        if (hold) {
            r->trans_left[p] = 0;     /* the window is being refilled; no change to compare */
            continue;
        }
        if (had_cycle) {
            float peak = 1.41421356f * r->i1[p];
            float delta = fabsf(i_abc[p] - x_old);
            if (delta > GT_DIST_RATIO * peak + GT_DIST_MIN_A) {
                /* a new transition, or one clearly larger than the change
                 * that started the present one (a breaker closing or
                 * interrupting after a small disturbance): restart */
                if (r->trans_left[p] == 0 || delta > GT_DIST_RESTART * r->trans_dmax[p]) {
                    r->trans_left[p] = GT_SPC + GT_DIST_MARGIN;
                    r->trans_dmax[p] = delta;
                }
            }
            if (r->trans_left[p] > 0 && delta > r->trans_dmax[p])
                r->trans_dmax[p] = delta;
        }
        if (r->trans_left[p] > 0)
            r->trans_left[p]--;
    }
    if (hold) {
        r->hold_left--;
        if (r->hold_left == 0) {
            if (r->hold_reported)
                emit(&k, t_ns, GT_EV_SV_VALID, GT_EL_NONE, -1, 0.0f);
            r->hold_reported = 0;
        }
    }
    int ready = gt_dft_ready(&r->dft[0]) && !hold;
    if (!hold) {
        for (int p = 0; p < 3; p++) {
            r->i1[p] = ready ? gt_mag(gt_dft_h1(&r->dft[p])) : 0.0f;
            r->i2[p] = ready ? gt_mag(gt_dft_h2(&r->dft[p])) : 0.0f;
        }
    }

    /* operator reset */
    if (r->reset_pending) {
        r->reset_pending = 0;
        if (r->ar == GT_79_LOCKOUT || r->bf_tripped) {
            r->ar = GT_79_READY;
            r->shot = 0;
            r->dead_running = r->await_close = r->reclaim_running = 0;
            r->bf_tripped = 0;
            r->bf_running = 0;
            emit(&k, r->reset_t > t_ns ? t_ns : r->reset_t, GT_EV_RESET, GT_EL_79, -1, 0.0f);
        }
    }

    /* breaker status */
    if (!r->brk_known) {
        r->brk_known = 1;
        r->brk_closed = bc;
    } else if (r->brk_closed && !bc) {
        r->brk_closed = 0;
        emit(&k, t_ns, GT_EV_BREAKER_OPEN, GT_EL_NONE, -1, 0.0f);
        if (!r->trip_latched && r->ar == GT_79_RECLAIM) {
            /* opened by someone else during reclaim: end the sequence */
            r->ar = GT_79_READY;
            r->shot = 0;
            r->await_close = r->reclaim_running = 0;
        }
    } else if (!r->brk_closed && bc) {
        r->brk_closed = 1;
        emit(&k, t_ns, GT_EV_BREAKER_CLOSED, GT_EL_NONE, -1, 0.0f);
        if (r->ar == GT_79_RECLAIM && r->await_close) {
            r->await_close = 0;
            r->reclaim_running = 1;
            r->reclaim_start = t_ns;
        }
    }
    if (r->trip_latched && !bc)
        r->trip_latched = 0;

    /* protection elements */
    gt_element_t op_el = GT_EL_NONE;
    int op_phase = -1;
    float op_val = 0.0f;

    /* the inrush block only matters near an overcurrent pickup; below this
     * level a small load current with a decaying DC transient would read as
     * "second harmonic" and raise blocks that protect nothing */
    /* min_pickup: lowest pickup among the elements the block acts on */
    int blk51 = s->en51, blk50 = s->en50 && s->inrush_blocks_50;
    float min_pickup = blk51 ? s->pickup51_a : s->pickup50_a;
    if (blk50 && s->pickup50_a < min_pickup) min_pickup = s->pickup50_a;
    float inrush_min = min_pickup * GT_INRUSH_MIN_FRAC;
    /* with the own breaker open nothing can be tripped, so nothing needs
     * blocking: the decaying window after an interruption is not inrush */
    int inrush_on = s->en_inrush && (blk51 || blk50) && bc;

    if (ready) {
        for (int p = 0; p < 3; p++) {
            unsigned bit = 1u << p;
            float i1 = r->i1[p];

            /* inrush: second harmonic restraint.
             * While the DFT window spans a change of current (trans_left > 0) the
             * ratio is not trustworthy: a step leaks into the second harmonic
             * bin and can also cancel a real one. A ratio at or above the
             * setting during such a transition restrains the phase until the
             * window is clean again; only a clean window declares (event) or
             * releases the block. */
            if (inrush_on && i1 >= inrush_min) {
                int high = r->i2[p] >= s->h2_ratio * i1;
                if (r->trans_left[p] > 0) {
                    if (high)
                        r->restrain |= bit;
                } else {
                    r->restrain &= ~bit;
                    if (!(r->blocked & bit) && high) {
                        r->blocked |= bit;
                    } else if ((r->blocked & bit) && r->i2[p] < s->h2_ratio * GT_INRUSH_RESET * i1) {
                        r->blocked &= ~bit;
                        r->block_reported &= ~bit;
                    }
                }
                /* report a block once, and only when it is holding back a
                 * current at or above the lowest enabled pickup */
                if ((r->blocked & bit) && !(r->block_reported & bit) && i1 >= min_pickup) {
                    r->block_reported |= bit;
                    emit(&k, t_ns, GT_EV_INRUSH_BLOCK, GT_EL_NONE, p, i1);
                }
            } else {
                r->blocked &= ~bit;
                r->restrain &= ~bit;
                r->block_reported &= ~bit;
            }
            int blk = ((r->blocked | r->restrain) & bit) != 0;
            int blk_50 = blk50 ? blk : 0;  /* high set 50 is exempt by default */

            /* 50 */
            if (s->en50) {
                int was = (r->picked50 & bit) != 0;
                int now = blk_50 ? 0 : (was ? i1 >= s->pickup50_a * GT_DROPOUT_RATIO : i1 >= s->pickup50_a);
                if (now && !was) {
                    r->picked50 |= bit;
                    r->t50_start[p] = t_ns;
                    emit(&k, t_ns, GT_EV_PICKUP, GT_EL_50, p, i1);
                } else if (!now && was) {
                    r->picked50 &= ~bit;
                    emit(&k, t_ns, GT_EV_DROPOUT, GT_EL_50, p, i1);
                }
                if (now && t_ns - r->t50_start[p] >= s->delay50_ns && op_el != GT_EL_50) {
                    op_el = GT_EL_50; op_phase = p; op_val = i1;
                }
            }

            /* 51 */
            if (s->en51) {
                int was = (r->picked51 & bit) != 0;
                int now = blk ? 0 : (was ? i1 >= s->pickup51_a * GT_DROPOUT_RATIO : i1 >= s->pickup51_a);
                if (now && !was) {
                    r->picked51 |= bit;
                    if (r->t51_drop[p] < 0) r->acc51[p] = 0.0;   /* else: picked up within the reset time */
                    r->t51_drop[p] = -1;
                    emit(&k, t_ns, GT_EV_PICKUP, GT_EL_51, p, i1);
                } else if (!now && was) {
                    r->picked51 &= ~bit;
                    if (s->reset51_ns > 0) r->t51_drop[p] = t_ns;
                    else r->acc51[p] = 0.0;
                    emit(&k, t_ns, GT_EV_DROPOUT, GT_EL_51, p, i1);
                }
                if (!now && r->t51_drop[p] >= 0 && t_ns - r->t51_drop[p] >= s->reset51_ns) {
                    r->acc51[p] = 0.0;
                    r->t51_drop[p] = -1;
                }
                if (now) {
                    double top = gt_iec_time_s(s->curve, s->tms, (double)i1 / (double)s->pickup51_a);
                    if (isfinite(top) && top > 0.0)
                        r->acc51[p] += ((double)dt * 1e-9) / top;
                    if (r->acc51[p] >= 1.0 && op_el == GT_EL_NONE) {
                        op_el = GT_EL_51; op_phase = p; op_val = i1;
                    }
                }
            }
        }
    }

    /* trip: only while the breaker reports closed (an open breaker can not be
     * tripped again; current that still flows is the job of 50BF) */
    if (op_el != GT_EL_NONE && !r->trip_latched && bc) {
        r->trip_latched = 1;
        r->seq_active = 1;
        r->cleared = 0;
        emit(&k, t_ns, GT_EV_TRIP, op_el, op_phase, op_val);
        if (s->en50bf && !r->bf_tripped && !r->bf_running) {
            r->bf_running = 1;
            r->bf_start = t_ns;
        }
        ar_on_trip(r, &k, t_ns);
    }

    float imax = r->i1[0];
    if (r->i1[1] > imax) imax = r->i1[1];
    if (r->i1[2] > imax) imax = r->i1[2];

    /* 50BF */
    if (r->bf_running && !hold) {
        if (imax < s->bf_current_a) {
            r->bf_running = 0;
        } else if (t_ns - r->bf_start >= s->bf_time_ns) {
            r->bf_running = 0;
            r->bf_tripped = 1;
            emit(&k, t_ns, GT_EV_BF_TRIP, GT_EL_BF, -1, imax);
            if (s->en79)
                ar_lockout(r, &k, t_ns);
        }
    }

    /* fault cleared */
    if (r->seq_active && ready && imax < s->bf_current_a) {
        r->seq_active = 0;
        r->cleared = 1;
        emit(&k, t_ns, GT_EV_FAULT_CLEARED, GT_EL_NONE, -1, imax);
    }

    /* 79 */
    ar_step(r, &k, t_ns, bc, &cmd);

    cmd.trip = r->trip_latched ? 1u : 0u;
    cmd.bf_trip = r->bf_tripped ? 1u : 0u;

    if (out) {
        out->cmd = cmd;
        out->picked50 = r->picked50 & 7u;
        out->picked51 = r->picked51 & 7u;
        out->blocked = r->blocked & 7u;
        out->ar_state = r->ar;
        out->shot = r->shot;
        out->ia_rms = r->i1[0];
        out->ib_rms = r->i1[1];
        out->ic_rms = r->i1[2];
        out->valid = !hold;
    }
    return k.n;
}

/* ---------------------------------------------------------------- names */

const char *gt_event_name(gt_event_type_t t)
{
    switch (t) {
    case GT_EV_PICKUP:         return "PICKUP";
    case GT_EV_DROPOUT:        return "DROPOUT";
    case GT_EV_TRIP:           return "TRIP";
    case GT_EV_INRUSH_BLOCK:   return "INRUSH_BLOCK";
    case GT_EV_BREAKER_OPEN:   return "BREAKER_OPEN";
    case GT_EV_BREAKER_CLOSED: return "BREAKER_CLOSED";
    case GT_EV_FAULT_CLEARED:  return "FAULT_CLEARED";
    case GT_EV_BF_TRIP:        return "BF_TRIP";
    case GT_EV_RECLOSE:        return "RECLOSE";
    case GT_EV_RECLAIM_OK:     return "RECLAIM_OK";
    case GT_EV_LOCKOUT:        return "LOCKOUT";
    case GT_EV_RESET:          return "RESET";
    case GT_EV_SV_INVALID:     return "SV_INVALID";
    case GT_EV_SV_VALID:       return "SV_VALID";
    }
    return "UNKNOWN";
}

const char *gt_element_name(gt_element_t e)
{
    switch (e) {
    case GT_EL_NONE: return "";
    case GT_EL_50:   return "50";
    case GT_EL_51:   return "51";
    case GT_EL_BF:   return "50BF";
    case GT_EL_79:   return "79";
    }
    return "";
}

const char *gt_curve_name(gt_curve_t c)
{
    switch (c) {
    case GT_CURVE_SI:  return "SI";
    case GT_CURVE_VI:  return "VI";
    case GT_CURVE_EI:  return "EI";
    case GT_CURVE_LTI: return "LTI";
    }
    return "?";
}

const char *gt_79_state_name(gt_79_state_t s)
{
    switch (s) {
    case GT_79_READY:   return "READY";
    case GT_79_DEAD:    return "DEAD";
    case GT_79_RECLAIM: return "RECLAIM";
    case GT_79_LOCKOUT: return "LOCKOUT";
    }
    return "?";
}
