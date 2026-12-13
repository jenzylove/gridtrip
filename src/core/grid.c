/* GridTrip feeder model. Method and assumptions are documented in grid.h. */
#include "grid.h"

#include <math.h>
#include <string.h>

#define NS_MAX 12                              /* states: up to four three phase branches */
#define NS 6                                   /* single breaker model: i1_abc, i2_abc */
#define GT_PI  3.14159265358979323846264338328
#define TWO_PI (2.0 * GT_PI)
#define PERIOD_NS ((int64_t)(1e9 / GT_F0_HZ + 0.5))
#define I_ZERO_A 0.05                          /* a pole below this is at a current zero */

typedef enum { MECH_CLOSED, MECH_OPENING, MECH_OPEN, MECH_CLOSING } mech_t;
typedef enum { POLE_CLOSED, POLE_ARCING, POLE_OPEN } pole_t;

typedef struct {
    mech_t  mech;
    int64_t t_done;          /* end of the current mechanical operation */
    int     pending_open;    /* open command received while closing */
    pole_t  pole[3];
    int     arc_sign[3];     /* sign of the pole current when the contacts parted */
} brk_t;

struct gt_grid {
    gt_grid_cfg_t c;
    double w, vpk;
    double load_mva;

    gt_fault_t f;            /* pending or active fault */
    int     fault_pending, fault_active;
    int64_t fault_t_ns;      /* scheduled inception */
    int64_t last_inception_ns;
    double  loc;             /* where the line is split between i1 and i2 */

    brk_t own, up;
    int   jammed;

    /* Sectionalised feeder (cfg.sect_location > 0): mid line breaker Q2 and a tap load. */
    int     sect;            /* 1: four branch model, see grid.h */
    int     n;               /* number of states in use: NS or NS_MAX */
    brk_t   mid;
    int     jammed2;
    double  tap_mva;
    int     caseB;           /* 1: fault point beyond Q2 (or no fault yet); 0: fault before Q2 */
    int     bq2, btap;       /* branch index of the Q2 branch and of the tap load branch */
    float   i_q2[3];         /* Q2 CT currents of the last step, with noise */

    /* Solution for the present topology. */
    double A[NS_MAX * NS_MAX];   /* x' = A x + L^-1 [e; 0] */
    double Phi[NS_MAX * NS_MAX]; /* expm(A Ts) */
    double Xr[NS_MAX], Xi[NS_MAX]; /* steady state phasors, peak amperes */
    double h[NS_MAX];            /* homogeneous part: x = Re{X e^{jwt}} + h */

    /* Inrush injection. */
    int     inr_on;
    int64_t inr_t0;
    double  inr_peak, inr_tau, inr_beta;

    int     started;
    int64_t t_ns;

    uint32_t rng;
    int      has_spare;
    double   spare;
};

size_t gt_grid_size(void) { return sizeof(gt_grid_t); }

void gt_grid_cfg_default(gt_grid_cfg_t *c)
{
    memset(c, 0, sizeof(*c));
    c->v_ll_kv = 11.0;
    /* 250 MVA, X/R = 10: |Zs| = 11^2 / 250 = 0.484 ohm */
    double zs = 11.0 * 11.0 / 250.0;
    c->src_r_ohm = zs / sqrt(101.0);
    c->src_x_ohm = 10.0 * c->src_r_ohm;
    c->src_r0_ohm = c->src_r_ohm;
    c->src_x0_ohm = c->src_x_ohm;
    /* 10 km overhead line, Z1 = 0.27 + j0.35, Z0 = 0.42 + j1.25 ohm/km */
    c->line_r_ohm = 2.70;  c->line_x_ohm = 3.50;
    c->line_r0_ohm = 4.20; c->line_x0_ohm = 12.5;
    c->load_mva = 5.0;
    c->load_pf = 0.9;
    c->brk_open_ns = 40e6;
    c->brk_close_ns = 60e6;
    c->noise_a = 0.5;
}

void gt_grid_cfg_sectionalised(gt_grid_cfg_t *c)
{
    gt_grid_cfg_default(c);
    c->sect_location = 0.5;
    c->tap_load_mva = 2.5;
    c->tap_load_pf = 0.9;
    c->load_mva = 2.5;
    c->tap_homes = 1000;           /* illustrative: 2.5 MVA at 2.5 kVA per home */
    c->far_homes = 1000;
}

/* ---------- small dense linear algebra (n <= 6), no allocation ---------- */

/* Solves M Y = B in place (M n x n destroyed, B n x m overwritten by Y). 0 ok. */
static int solve_real(int n, double *M, double *B, int m)
{
    for (int k = 0; k < n; k++) {
        int p = k;
        for (int r = k + 1; r < n; r++)
            if (fabs(M[r * n + k]) > fabs(M[p * n + k])) p = r;
        if (M[p * n + k] == 0.0) return -1;
        if (p != k) {
            for (int j = 0; j < n; j++) { double t = M[k * n + j]; M[k * n + j] = M[p * n + j]; M[p * n + j] = t; }
            for (int j = 0; j < m; j++) { double t = B[k * m + j]; B[k * m + j] = B[p * m + j]; B[p * m + j] = t; }
        }
        for (int r = k + 1; r < n; r++) {
            double f = M[r * n + k] / M[k * n + k];
            if (f == 0.0) continue;
            for (int j = k; j < n; j++) M[r * n + j] -= f * M[k * n + j];
            for (int j = 0; j < m; j++) B[r * m + j] -= f * B[k * m + j];
        }
    }
    for (int k = n - 1; k >= 0; k--)
        for (int j = 0; j < m; j++) {
            double s = B[k * m + j];
            for (int c = k + 1; c < n; c++) s -= M[k * n + c] * B[c * m + j];
            B[k * m + j] = s / M[k * n + k];
        }
    return 0;
}

/* Solves (Mr + j Mi) x = (br + j bi), n x n, in place; result in br, bi. 0 ok. */
static int solve_complex(int n, double *Mr, double *Mi, double *br, double *bi)
{
    for (int k = 0; k < n; k++) {
        int p = k;
        double best = hypot(Mr[k * n + k], Mi[k * n + k]);
        for (int r = k + 1; r < n; r++) {
            double a = hypot(Mr[r * n + k], Mi[r * n + k]);
            if (a > best) { best = a; p = r; }
        }
        if (best == 0.0) return -1;
        if (p != k) {
            for (int j = 0; j < n; j++) {
                double t = Mr[k * n + j]; Mr[k * n + j] = Mr[p * n + j]; Mr[p * n + j] = t;
                t = Mi[k * n + j]; Mi[k * n + j] = Mi[p * n + j]; Mi[p * n + j] = t;
            }
            double t = br[k]; br[k] = br[p]; br[p] = t;
            t = bi[k]; bi[k] = bi[p]; bi[p] = t;
        }
        double pr = Mr[k * n + k], pi = Mi[k * n + k], pd = pr * pr + pi * pi;
        for (int r = k + 1; r < n; r++) {
            double ar = Mr[r * n + k], ai = Mi[r * n + k];
            if (ar == 0.0 && ai == 0.0) continue;
            double fr = (ar * pr + ai * pi) / pd, fi = (ai * pr - ar * pi) / pd; /* f = a / pivot */
            for (int j = k; j < n; j++) {
                double cr = Mr[k * n + j], ci = Mi[k * n + j];
                Mr[r * n + j] -= fr * cr - fi * ci;
                Mi[r * n + j] -= fr * ci + fi * cr;
            }
            double cr = br[k], ci = bi[k];
            br[r] -= fr * cr - fi * ci;
            bi[r] -= fr * ci + fi * cr;
        }
    }
    for (int k = n - 1; k >= 0; k--) {
        double sr = br[k], si = bi[k];
        for (int c = k + 1; c < n; c++) {
            double mr = Mr[k * n + c], mi = Mi[k * n + c];
            sr -= mr * br[c] - mi * bi[c];
            si -= mr * bi[c] + mi * br[c];
        }
        double pr = Mr[k * n + k], pi = Mi[k * n + k], pd = pr * pr + pi * pi;
        br[k] = (sr * pr + si * pi) / pd;
        bi[k] = (si * pr - sr * pi) / pd;
    }
    return 0;
}

static void matmul(int n, const double *a, const double *b, double *out)
{
    double t[NS_MAX * NS_MAX];
    for (int i = 0; i < n; i++)
        for (int j = 0; j < n; j++) {
            double s = 0.0;
            for (int k = 0; k < n; k++) s += a[i * n + k] * b[k * n + j];
            t[i * n + j] = s;
        }
    memcpy(out, t, sizeof(double) * n * n);
}

/* out = expm(A dt), n x n: scaling and squaring with a Taylor series on ||A dt / 2^s||_1 <= 0.5. */
static void expm_dt(int n, const double *A, double dt, double *out)
{
    double M[NS_MAX * NS_MAX], term[NS_MAX * NS_MAX];
    double norm = 0.0;
    for (int j = 0; j < n; j++) {
        double col = 0.0;
        for (int i = 0; i < n; i++) col += fabs(A[i * n + j] * dt);
        if (col > norm) norm = col;
    }
    int s = 0;
    if (norm > 0.5) s = (int)ceil(log2(norm / 0.5));
    double scale = dt / ldexp(1.0, s);
    for (int i = 0; i < n * n; i++) M[i] = A[i] * scale;

    memset(out, 0, sizeof(double) * n * n);
    memset(term, 0, sizeof(double) * n * n);
    for (int i = 0; i < n; i++) { out[i * n + i] = 1.0; term[i * n + i] = 1.0; }
    for (int k = 1; k <= 24; k++) {
        matmul(n, term, M, term);
        double tn = 0.0;
        for (int i = 0; i < n * n; i++) { term[i] /= k; out[i] += term[i]; tn += fabs(term[i]); }
        if (tn < 1e-18) break;
    }
    for (int i = 0; i < s; i++) matmul(n, out, out, out);
}

/* ---------- network ---------- */

static double phase_rad(int64_t t_ns)
{
    int64_t r = t_ns % PERIOD_NS;
    if (r < 0) r += PERIOD_NS;
    return TWO_PI * (double)r / (double)PERIOD_NS;
}

/* Transposed three phase branch from sequence impedances, scaled by k. */
static void seq_branch(double r1, double x1, double r0, double x0, double k, double w,
                       double R[3][3], double L[3][3])
{
    double rs = (r0 + 2.0 * r1) / 3.0, rm = (r0 - r1) / 3.0;
    double xs = (x0 + 2.0 * x1) / 3.0, xm = (x0 - x1) / 3.0;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) {
            R[i][j] = k * (i == j ? rs : rm);
            L[i][j] = k * (i == j ? xs : xm) / w;
        }
}

static double pole_r(const brk_t *b, int k) { return b->pole[k] == POLE_OPEN ? GT_GRID_R_OPEN_OHM : 0.0; }

/* Fault network: 3x3 effective resistance seen at F (inverse of fault plus leakage conductance). */
static void fault_resistance(const gt_grid_t *g, double Rf[3][3])
{
    double G[9] = {0}, I[9] = {0};
    double gl = 1.0 / GT_GRID_R_LEAK_OHM;
    for (int i = 0; i < 3; i++) { G[i * 3 + i] = gl; I[i * 3 + i] = 1.0; }
    if (g->fault_active) {
        double rf = g->f.r_fault_ohm < GT_GRID_RF_MIN_OHM ? GT_GRID_RF_MIN_OHM : g->f.r_fault_ohm;
        double gf = 1.0 / rf;
        int a = -1, b = -1;
        switch (g->f.type) {
        case GT_FT_3PH: G[0] += gf; G[4] += gf; G[8] += gf; break;
        case GT_FT_AG: G[0] += gf; break;
        case GT_FT_BG: G[4] += gf; break;
        case GT_FT_CG: G[8] += gf; break;
        case GT_FT_AB: a = 0; b = 1; break;
        case GT_FT_BC: a = 1; b = 2; break;
        case GT_FT_CA: a = 2; b = 0; break;
        default: break;
        }
        if (a >= 0) {
            G[a * 3 + a] += gf; G[b * 3 + b] += gf;
            G[a * 3 + b] -= gf; G[b * 3 + a] -= gf;
        }
    }
    solve_real(3, G, I, 3);
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) Rf[i][j] = I[i * 3 + j];
}

static void build_single(gt_grid_t *g)
{
    const gt_grid_cfg_t *c = &g->c;
    double w = g->w;
    double R[NS * NS] = {0}, L[NS * NS] = {0};
    double Rs[3][3], Ls[3][3], Rl[3][3], Ll[3][3], Rl2[3][3], Ll2[3][3], Rf[3][3];
    double x = g->loc;

    seq_branch(c->src_r_ohm, c->src_x_ohm, c->src_r0_ohm, c->src_x0_ohm, 1.0, w, Rs, Ls);
    seq_branch(c->line_r_ohm, c->line_x_ohm, c->line_r0_ohm, c->line_x0_ohm, x, w, Rl, Ll);
    seq_branch(c->line_r_ohm, c->line_x_ohm, c->line_r0_ohm, c->line_x0_ohm, 1.0 - x, w, Rl2, Ll2);
    fault_resistance(g, Rf);

    /* Load: constant impedance at angle acos(pf), sized so that the feeder draws
     * I = S / (sqrt(3) V) at the relay from the nominal source (see grid.h). With
     * a = Zs + Zline the series impedance, |a + z e^{j phi}| = Vph / I gives
     * z = -p + sqrt(p^2 - |a|^2 + Zt^2), p = Re(a) cos(phi) + Im(a) sin(phi). */
    double rload = GT_GRID_R_OPEN_OHM, lload = 0.0;
    if (g->load_mva > 0.0) {
        double pf = c->load_pf > 1.0 ? 1.0 : (c->load_pf < 0.0 ? 0.0 : c->load_pf);
        double sphi = sqrt(1.0 - pf * pf);
        double ar = c->src_r_ohm + c->line_r_ohm, ai = c->src_x_ohm + c->line_x_ohm;
        double zt = c->v_ll_kv * c->v_ll_kv / g->load_mva;   /* Vph / I */
        double p = ar * pf + ai * sphi;
        double disc = p * p - (ar * ar + ai * ai) + zt * zt;
        double z = disc > 0.0 ? -p + sqrt(disc) : 0.0;
        if (z < 1e-3) z = 1e-3;   /* more load than the feeder can carry: saturate */
        rload = z * pf;
        lload = z * sphi / w;
    }

    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) {
            /* branch 1: source + line to F */
            R[i * NS + j] = Rs[i][j] + Rl[i][j] + Rf[i][j];
            L[i * NS + j] = Ls[i][j] + Ll[i][j];
            /* branch 2: line beyond F + load, unearthed star point via leakage */
            R[(i + 3) * NS + j + 3] = Rl2[i][j] + Rf[i][j] + GT_GRID_R_LEAK_OHM;
            L[(i + 3) * NS + j + 3] = Ll2[i][j];
            /* coupling through the fault point voltage */
            R[i * NS + j + 3] = -Rf[i][j];
            R[(i + 3) * NS + j] = -Rf[i][j];
        }
    for (int k = 0; k < 3; k++) {
        R[k * NS + k] += pole_r(&g->own, k) + pole_r(&g->up, k);
        R[(k + 3) * NS + k + 3] += rload;
        L[k * NS + k] += GT_GRID_L_MIN_H;
        L[(k + 3) * NS + k + 3] += lload + GT_GRID_L_MIN_H;
    }

    /* A = -L^-1 R */
    double Lc[NS * NS], Y[NS * NS];
    memcpy(Lc, L, sizeof(L));
    memcpy(Y, R, sizeof(R));
    solve_real(NS, Lc, Y, NS);
    for (int i = 0; i < NS * NS; i++) g->A[i] = -Y[i];
    expm_dt(NS, g->A, (double)GT_TS_NS * 1e-9, g->Phi);

    /* (R + jwL) X = [E; 0] */
    double Mr[NS * NS], Mi[NS * NS];
    for (int i = 0; i < NS * NS; i++) { Mr[i] = R[i]; Mi[i] = w * L[i]; }
    for (int k = 0; k < NS; k++) { g->Xr[k] = 0.0; g->Xi[k] = 0.0; }
    for (int k = 0; k < 3; k++) {
        double ang = -TWO_PI * k / 3.0 - TWO_PI / 4.0;
        g->Xr[k] = g->vpk * cos(ang);
        g->Xi[k] = g->vpk * sin(ang);
    }
    solve_complex(NS, Mr, Mi, g->Xr, g->Xi);
}

/* ---------- sectionalised feeder: four three phase branches ---------- */

/* Load as a star of constant impedance, sized V_LL^2 / S at the nominal voltage. */
static void load_rl(const gt_grid_cfg_t *c, double mva, double pf, double w, double *r, double *l)
{
    if (!(mva > 0.0)) { *r = GT_GRID_R_OPEN_OHM; *l = 0.0; return; }
    pf = pf > 1.0 ? 1.0 : (pf < 0.0 ? 0.0 : pf);
    double z = c->v_ll_kv * c->v_ll_kv / mva;
    *r = z * pf;
    *l = z * sqrt(1.0 - pf * pf) / w;
}

/* Adds a 3x3 block M (times k) at branch block (bi, bj) of an n x n matrix. */
static void add_blk(double *X, int n, int bi, int bj, double M[3][3], double k)
{
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) X[(3 * bi + i) * n + 3 * bj + j] += k * M[i][j];
}

/* Branches (see grid.h):
 *   fault before Q2 (caseB 0): b0 E..Q1..line[0,x] -> F, b1 F -> line[x,s] -> M,
 *                              b2 M -> tap load -> star T, b3 M -> Q2..line[s,1]..far load -> star N
 *   fault beyond Q2 (caseB 1): b0 E..Q1..line[0,s] -> M, b1 M -> tap load -> star T,
 *                              b2 M -> Q2..line[s,x] -> F, b3 F -> line[x,1]..far load -> star N
 * Node voltages: v = Rsh (C i), C the injection incidence (+1 into the node,
 * -1 out of it), so the branch equations are L i' = e - (R + C^T Rsh C) i. */
static void build_sect(gt_grid_t *g)
{
    const gt_grid_cfg_t *c = &g->c;
    const int n = NS_MAX;
    double w = g->w, s = c->sect_location, x = g->loc;
    double R[NS_MAX * NS_MAX] = {0}, L[NS_MAX * NS_MAX] = {0};
    double Rs[3][3], Ls[3][3], Ra[3][3], La[3][3], Rb[3][3], Lb[3][3], Rf[3][3], Rm[3][3] = {{0}}, Ones[3][3];
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) { Ones[i][j] = GT_GRID_R_LEAK_OHM; Rm[i][j] = i == j ? GT_GRID_R_LEAK_OHM : 0.0; }
    seq_branch(c->src_r_ohm, c->src_x_ohm, c->src_r0_ohm, c->src_x0_ohm, 1.0, w, Rs, Ls);
    fault_resistance(g, Rf);
    double rt, lt, rf_, lf_;
    load_rl(c, g->tap_mva, c->tap_load_pf > 0.0 ? c->tap_load_pf : c->load_pf, w, &rt, &lt);
    load_rl(c, g->load_mva, c->load_pf, w, &rf_, &lf_);

    int b0 = 0, bF1, bF2, bM_in, bM_out1, bM_out2, bT, bN;
    if (!g->caseB) {
        /* line segments: [0,x] in b0, [x,s] in b1, [s,1] in b3 */
        seq_branch(c->line_r_ohm, c->line_x_ohm, c->line_r0_ohm, c->line_x0_ohm, x, w, Ra, La);
        add_blk(R, n, 0, 0, Ra, 1.0); add_blk(L, n, 0, 0, La, 1.0);
        seq_branch(c->line_r_ohm, c->line_x_ohm, c->line_r0_ohm, c->line_x0_ohm, s - x, w, Rb, Lb);
        add_blk(R, n, 1, 1, Rb, 1.0); add_blk(L, n, 1, 1, Lb, 1.0);
        seq_branch(c->line_r_ohm, c->line_x_ohm, c->line_r0_ohm, c->line_x0_ohm, 1.0 - s, w, Rb, Lb);
        add_blk(R, n, 3, 3, Rb, 1.0); add_blk(L, n, 3, 3, Lb, 1.0);
        bF1 = 0; bF2 = 1; bM_in = 1; bM_out1 = 2; bM_out2 = 3; bT = 2; bN = 3;
        g->bq2 = 3; g->btap = 2;
    } else {
        /* line segments: [0,s] in b0, [s,x] in b2, [x,1] in b3 */
        seq_branch(c->line_r_ohm, c->line_x_ohm, c->line_r0_ohm, c->line_x0_ohm, s, w, Ra, La);
        add_blk(R, n, 0, 0, Ra, 1.0); add_blk(L, n, 0, 0, La, 1.0);
        seq_branch(c->line_r_ohm, c->line_x_ohm, c->line_r0_ohm, c->line_x0_ohm, x - s, w, Rb, Lb);
        add_blk(R, n, 2, 2, Rb, 1.0); add_blk(L, n, 2, 2, Lb, 1.0);
        seq_branch(c->line_r_ohm, c->line_x_ohm, c->line_r0_ohm, c->line_x0_ohm, 1.0 - x, w, Rb, Lb);
        add_blk(R, n, 3, 3, Rb, 1.0); add_blk(L, n, 3, 3, Lb, 1.0);
        bM_in = 0; bM_out1 = 1; bM_out2 = 2; bF1 = 2; bF2 = 3; bT = 1; bN = 3;
        g->bq2 = 2; g->btap = 1;
    }
    /* source impedance in b0 */
    add_blk(R, n, b0, b0, Rs, 1.0); add_blk(L, n, b0, b0, Ls, 1.0);
    /* fault node F: in bF1 (+1), out bF2 (-1) */
    add_blk(R, n, bF1, bF1, Rf, 1.0); add_blk(R, n, bF2, bF2, Rf, 1.0);
    add_blk(R, n, bF1, bF2, Rf, -1.0); add_blk(R, n, bF2, bF1, Rf, -1.0);
    /* mid node M (leakage only): in bM_in (+1), out bM_out1 and bM_out2 (-1) */
    {
        int bs[3] = { bM_in, bM_out1, bM_out2 };
        double sg[3] = { 1.0, -1.0, -1.0 };
        for (int a = 0; a < 3; a++)
            for (int b = 0; b < 3; b++) add_blk(R, n, bs[a], bs[b], Rm, sg[a] * sg[b]);
    }
    /* unearthed load star points T and N, each to earth through the leakage */
    add_blk(R, n, bT, bT, Ones, 1.0);
    add_blk(R, n, bN, bN, Ones, 1.0);
    for (int k = 0; k < 3; k++) {
        R[k * n + k] += pole_r(&g->own, k) + pole_r(&g->up, k);
        int q = 3 * g->bq2 + k, t = 3 * bT + k, f = 3 * bN + k;
        R[q * n + q] += pole_r(&g->mid, k);
        R[t * n + t] += rt;  L[t * n + t] += lt;
        R[f * n + f] += rf_; L[f * n + f] += lf_;
        for (int b = 0; b < 4; b++) L[(3 * b + k) * n + 3 * b + k] += GT_GRID_L_MIN_H;
    }

    double Lc[NS_MAX * NS_MAX], Y[NS_MAX * NS_MAX];
    memcpy(Lc, L, sizeof(L));
    memcpy(Y, R, sizeof(R));
    solve_real(n, Lc, Y, n);
    for (int i = 0; i < n * n; i++) g->A[i] = -Y[i];
    expm_dt(n, g->A, (double)GT_TS_NS * 1e-9, g->Phi);

    double Mr[NS_MAX * NS_MAX], Mi[NS_MAX * NS_MAX];
    for (int i = 0; i < n * n; i++) { Mr[i] = R[i]; Mi[i] = w * L[i]; }
    for (int k = 0; k < n; k++) { g->Xr[k] = 0.0; g->Xi[k] = 0.0; }
    for (int k = 0; k < 3; k++) {
        double ang = -TWO_PI * k / 3.0 - TWO_PI / 4.0;
        g->Xr[k] = g->vpk * cos(ang);
        g->Xi[k] = g->vpk * sin(ang);
    }
    solve_complex(n, Mr, Mi, g->Xr, g->Xi);
}

static void build(gt_grid_t *g)
{
    if (g->sect) build_sect(g); else build_single(g);
}

static void steady(const gt_grid_t *g, double ph, double *xp)
{
    double cp = cos(ph), sp = sin(ph);
    for (int k = 0; k < g->n; k++) xp[k] = g->Xr[k] * cp - g->Xi[k] * sp;
}

static void state(const gt_grid_t *g, int64_t t_ns, double *x)
{
    steady(g, phase_rad(t_ns), x);
    for (int k = 0; k < g->n; k++) x[k] += g->h[k];
}

/* Sectionalised feeder: physical currents (q1, segment F..M, tap, q2, far)
 * from the state vector of either branch ordering, and back. */
static void sect_to_phys(int caseB, const double *x, double p[5][3])
{
    for (int k = 0; k < 3; k++) {
        if (!caseB) { p[0][k] = x[k]; p[1][k] = x[3 + k]; p[2][k] = x[6 + k]; p[3][k] = x[9 + k]; p[4][k] = x[9 + k]; }
        else        { p[0][k] = x[k]; p[1][k] = x[k];     p[2][k] = x[3 + k]; p[3][k] = x[6 + k]; p[4][k] = x[9 + k]; }
    }
}

static void phys_to_sect(int caseB, double p[5][3], double *x)
{
    for (int k = 0; k < 3; k++) {
        if (!caseB) { x[k] = p[0][k]; x[3 + k] = p[1][k]; x[6 + k] = p[2][k]; x[9 + k] = p[3][k]; }
        else        { x[k] = p[0][k]; x[3 + k] = p[2][k]; x[6 + k] = p[3][k]; x[9 + k] = p[4][k]; }
    }
}

/* Topology changed at g->t_ns: keep branch currents continuous. When the
 * fault point moves to the other side of Q2 the branch ordering changes; the
 * currents are carried over through the physical branch currents. */
static void rebase_to(gt_grid_t *g, int new_caseB)
{
    double x[NS_MAX], xp[NS_MAX];
    state(g, g->t_ns, x);
    if (g->sect && new_caseB != g->caseB) {
        double p[5][3];
        sect_to_phys(g->caseB, x, p);
        phys_to_sect(new_caseB, p, x);
        g->caseB = new_caseB;
    }
    build(g);
    steady(g, phase_rad(g->t_ns), xp);
    for (int k = 0; k < g->n; k++) g->h[k] = x[k] - xp[k];
}

static void rebase(gt_grid_t *g) { rebase_to(g, g->caseB); }

static void advance(gt_grid_t *g, int64_t dt_ns)
{
    if (dt_ns <= 0) return;
    const int n = g->n;
    double P[NS_MAX * NS_MAX], hn[NS_MAX];
    const double *Pp = g->Phi;
    if (dt_ns != GT_TS_NS) { expm_dt(n, g->A, (double)dt_ns * 1e-9, P); Pp = P; }
    for (int i = 0; i < n; i++) {
        double s = 0.0;
        for (int j = 0; j < n; j++) s += Pp[i * n + j] * g->h[j];
        hn[i] = s;
    }
    memcpy(g->h, hn, sizeof(double) * n);
}

/* ---------- inrush ---------- */

/* |I2|/|I1| of a train of clipped cosine pulses of half width beta (radians). */
static double clip_h2_ratio(double b)
{
    double cb = cos(b), sb = sin(b);
    double a1 = (b - sb * cb) / GT_PI;
    double a2 = (2.0 / GT_PI) * (sb / 2.0 + sin(3.0 * b) / 6.0 - cb * sin(2.0 * b) / 2.0);
    return fabs(a2) / a1;
}

static double beta_for_h2(double h2)
{
    if (h2 < 0.02) h2 = 0.02;
    if (h2 > 0.98) h2 = 0.98;
    double lo = 1e-3, hi = GT_PI - 1e-6;   /* ratio falls from ~1 to 0 as beta grows */
    for (int i = 0; i < 60; i++) {
        double mid = 0.5 * (lo + hi);
        if (clip_h2_ratio(mid) > h2) lo = mid; else hi = mid;
    }
    return 0.5 * (lo + hi);
}

static void inrush(const gt_grid_t *g, int64_t t_ns, double out[3])
{
    static const double amp[3] = { 1.0, -0.6, 0.35 };
    out[0] = out[1] = out[2] = 0.0;
    if (!g->inr_on || t_ns < g->inr_t0) return;
    double env = g->inr_peak * exp(-(double)(t_ns - g->inr_t0) * 1e-9 / g->inr_tau);
    double ph = phase_rad(t_ns), cb = cos(g->inr_beta);
    for (int k = 0; k < 3; k++) {
        /* centre of the pulse: phase k voltage angle = pi (its flux peak) */
        double p = ph - TWO_PI * k / 3.0 - GT_PI;
        p = fmod(p, TWO_PI);
        if (p > GT_PI) p -= TWO_PI;
        if (p < -GT_PI) p += TWO_PI;
        if (fabs(p) < g->inr_beta) out[k] = env * amp[k] * (cos(p) - cb) / (1.0 - cb);
    }
}

/* ---------- noise ---------- */

static double urand(gt_grid_t *g)
{
    uint32_t x = g->rng;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    g->rng = x;
    return ((double)x + 1.0) / 4294967297.0;   /* (0, 1) */
}

static double grand(gt_grid_t *g)
{
    if (g->has_spare) { g->has_spare = 0; return g->spare; }
    double u1 = urand(g), u2 = urand(g);
    double r = sqrt(-2.0 * log(u1));
    g->spare = r * sin(TWO_PI * u2);
    g->has_spare = 1;
    return r * cos(TWO_PI * u2);
}

/* ---------- public API ---------- */

static void brk_init(brk_t *b)
{
    memset(b, 0, sizeof(*b));
    b->mech = MECH_CLOSED;
    for (int k = 0; k < 3; k++) b->pole[k] = POLE_CLOSED;
}

void gt_grid_init(gt_grid_t *g, const gt_grid_cfg_t *c, uint32_t seed)
{
    memset(g, 0, sizeof(*g));
    g->c = *c;
    g->w = TWO_PI * GT_F0_HZ;
    g->vpk = c->v_ll_kv * 1e3 / sqrt(3.0) * sqrt(2.0);
    g->load_mva = c->load_mva;
    g->loc = 1.0;
    g->last_inception_ns = -1;
    brk_init(&g->own);
    brk_init(&g->up);
    brk_init(&g->mid);
    g->sect = c->sect_location > 0.0 && c->sect_location < 1.0;
    g->n = g->sect ? NS_MAX : NS;
    g->tap_mva = g->sect ? c->tap_load_mva : 0.0;
    g->caseB = 1;
    g->rng = seed ? seed : 0x9e3779b9u;
    build(g);   /* h = 0: start in sinusoidal steady state */
}

void gt_grid_apply_fault(gt_grid_t *g, int64_t t_ns, const gt_fault_t *f)
{
    if (f->type == GT_FT_NONE) {
        g->fault_pending = 0;
        if (g->fault_active) { g->fault_active = 0; rebase(g); }
        return;
    }
    g->f = *f;
    if (g->f.location < 0.0) g->f.location = 0.0;
    if (g->f.location > 1.0) g->f.location = 1.0;
    double target = fmod(f->inception_deg * GT_PI / 180.0, TWO_PI);
    if (target < 0.0) target += TWO_PI;
    double d = fmod(target - phase_rad(t_ns), TWO_PI);
    if (d < 0.0) d += TWO_PI;
    g->fault_t_ns = t_ns + (int64_t)llround(d / g->w * 1e9);
    g->fault_pending = 1;
}

void gt_grid_energise_transformer(gt_grid_t *g, int64_t t_ns, double peak_a, double tau_s, double h2_share)
{
    g->inr_on = 1;
    g->inr_t0 = t_ns;
    g->inr_peak = peak_a;
    g->inr_tau = tau_s > 1e-4 ? tau_s : 1e-4;
    g->inr_beta = beta_for_h2(h2_share);
}

void gt_grid_set_load(gt_grid_t *g, double load_mva)
{
    g->load_mva = load_mva < 0.0 ? 0.0 : load_mva;
    rebase(g);
}

void gt_grid_jam_breaker(gt_grid_t *g, int jammed) { g->jammed = jammed ? 1 : 0; }

/* ---------- sectionalised feeder API ---------- */

int  gt_grid_has_q2(const gt_grid_t *g) { return g->sect; }
void gt_grid_jam_q2(gt_grid_t *g, int jammed) { g->jammed2 = jammed ? 1 : 0; }
int  gt_grid_q2_jammed(const gt_grid_t *g) { return g->jammed2; }

void gt_grid_cmd_q2(gt_grid_t *g, int64_t t_ns, int open, int close)
{
    if (!g->sect) return;
    brk_t *b = &g->mid;
    if (open && !g->jammed2) {
        if (b->mech == MECH_CLOSED) { b->mech = MECH_OPENING; b->t_done = t_ns + (int64_t)g->c.brk_open_ns; }
        else if (b->mech == MECH_CLOSING) b->pending_open = 1;
    }
    if (close && b->mech == MECH_OPEN) {
        b->mech = MECH_CLOSING;
        b->t_done = t_ns + (int64_t)g->c.brk_close_ns;
    }
}

void gt_grid_set_tap_load(gt_grid_t *g, double mva)
{
    if (!g->sect) return;
    g->tap_mva = mva < 0.0 ? 0.0 : mva;
    rebase(g);
}

double gt_grid_tap_load_mva(const gt_grid_t *g) { return g->tap_mva; }

void gt_grid_q2_sample(const gt_grid_t *g, float i_abc[3], int *q2_closed)
{
    for (int k = 0; k < 3; k++) i_abc[k] = g->sect ? g->i_q2[k] : 0.0f;
    if (q2_closed) *q2_closed = g->sect && (g->mid.mech == MECH_CLOSED || g->mid.mech == MECH_OPENING);
}

static void steady_rms_branch(const gt_grid_t *g, int b, double rms_a[3])
{
    for (int k = 0; k < 3; k++) rms_a[k] = hypot(g->Xr[3 * b + k], g->Xi[3 * b + k]) / sqrt(2.0);
}

void gt_grid_steady_rms_q2(const gt_grid_t *g, double rms_a[3])
{
    if (!g->sect) { rms_a[0] = rms_a[1] = rms_a[2] = 0.0; return; }
    steady_rms_branch(g, g->bq2, rms_a);
}

void gt_grid_steady_rms_tap(const gt_grid_t *g, double rms_a[3])
{
    if (!g->sect) { rms_a[0] = rms_a[1] = rms_a[2] = 0.0; return; }
    steady_rms_branch(g, g->btap, rms_a);
}

void gt_grid_q2_voltage(const gt_grid_t *g, float v_abc[3])
{
    if (!g->sect) { v_abc[0] = v_abc[1] = v_abc[2] = 0.0f; return; }
    double x[NS_MAX];
    state(g, g->t_ns, x);
    /* node M: v = R_leak (current in - currents out) */
    int bin = g->caseB ? 0 : 1, o1 = g->btap, o2 = g->bq2;
    for (int k = 0; k < 3; k++)
        v_abc[k] = (float)(GT_GRID_R_LEAK_OHM * (x[3 * bin + k] - x[3 * o1 + k] - x[3 * o2 + k]));
}

void gt_grid_cmd(gt_grid_t *g, int64_t t_ns, int open_own, int close_own, int open_upstream)
{
    brk_t *o = &g->own;
    if (open_own && !g->jammed) {
        if (o->mech == MECH_CLOSED) { o->mech = MECH_OPENING; o->t_done = t_ns + (int64_t)g->c.brk_open_ns; }
        else if (o->mech == MECH_CLOSING) o->pending_open = 1;
    }
    if (close_own && o->mech == MECH_OPEN) {
        o->mech = MECH_CLOSING;
        o->t_done = t_ns + (int64_t)g->c.brk_close_ns;
    }
    if (open_upstream) {
        if (g->up.mech == MECH_CLOSED) {
            g->up.mech = MECH_OPENING;
            g->up.t_done = t_ns + (int64_t)g->c.brk_open_ns;
        } else if (g->up.mech == MECH_CLOSING) g->up.pending_open = 1;
    }
}

void gt_grid_close_upstream(gt_grid_t *g, int64_t t_ns)
{
    if (g->up.mech == MECH_OPEN) {
        g->up.mech = MECH_CLOSING;
        g->up.t_done = t_ns + (int64_t)g->c.brk_close_ns;
    }
}

static int all_open(const brk_t *b)
{
    return b->pole[0] == POLE_OPEN && b->pole[1] == POLE_OPEN && b->pole[2] == POLE_OPEN;
}

/* Mechanism and arc for one breaker at time t; returns 1 if a pole changed conduction. */
static int brk_update(gt_grid_t *g, brk_t *b, int64_t t, const double *x)
{
    int changed = 0;
    if (b->mech == MECH_CLOSING && t >= b->t_done) {
        b->mech = MECH_CLOSED;
        for (int k = 0; k < 3; k++) {
            if (b->pole[k] != POLE_CLOSED) changed = 1;
            b->pole[k] = POLE_CLOSED;
        }
        if (b->pending_open && !(b == &g->own && g->jammed) && !(b == &g->mid && g->jammed2)) {
            b->mech = MECH_OPENING;
            b->t_done = t + (int64_t)g->c.brk_open_ns;
        }
        b->pending_open = 0;
    }
    if (b->mech == MECH_OPENING && t >= b->t_done) {
        b->mech = MECH_OPEN;   /* contacts parted: arcs until the next current zero */
        for (int k = 0; k < 3; k++)
            if (b->pole[k] == POLE_CLOSED) {
                b->pole[k] = POLE_ARCING;
                b->arc_sign[k] = x[k] >= 0.0 ? 1 : -1;
            }
    }
    for (int k = 0; k < 3; k++) {
        if (b->pole[k] != POLE_ARCING) continue;
        int sgn = x[k] >= 0.0 ? 1 : -1;
        if (fabs(x[k]) < I_ZERO_A || sgn != b->arc_sign[k]) {
            b->pole[k] = POLE_OPEN;
            changed = 1;
        }
    }
    return changed;
}

void gt_grid_step(gt_grid_t *g, int64_t t_ns, float i_abc[3], int *own_closed, int *upstream_closed)
{
    if (!g->started) {
        g->started = 1;
        g->t_ns = t_ns;
    }
    if (g->fault_pending && g->fault_t_ns <= t_ns) {
        int64_t tf = g->fault_t_ns > g->t_ns ? g->fault_t_ns : g->t_ns;
        advance(g, tf - g->t_ns);
        g->t_ns = tf;
        g->fault_pending = 0;
        g->fault_active = 1;
        g->loc = g->f.location;
        g->last_inception_ns = tf;
        rebase_to(g, g->sect ? g->loc >= g->c.sect_location : 0);
    }
    advance(g, t_ns - g->t_ns);
    if (t_ns > g->t_ns) g->t_ns = t_ns;

    double x[NS_MAX];
    state(g, g->t_ns, x);
    int ch = brk_update(g, &g->own, g->t_ns, x);
    ch |= brk_update(g, &g->up, g->t_ns, x);
    if (g->sect) ch |= brk_update(g, &g->mid, g->t_ns, x + 3 * g->bq2);
    if (ch) rebase(g);

    int dead = all_open(&g->own) || all_open(&g->up);
    /* a fault beyond Q2 is also de-energised by Q2 */
    int fault_dead = dead || (g->sect && g->caseB && all_open(&g->mid));
    if (fault_dead && g->fault_active && !g->f.permanent) {
        g->fault_active = 0;   /* the arc has nothing to sustain it */
        rebase(g);
    }
    if (dead) g->inr_on = 0;

    double inr[3];
    state(g, g->t_ns, x);
    inrush(g, g->t_ns, inr);
    for (int k = 0; k < 3; k++) {
        double v = x[k] + inr[k];
        if (g->c.noise_a > 0.0) v += g->c.noise_a * grand(g);
        i_abc[k] = (float)v;
    }
    if (g->sect)
        for (int k = 0; k < 3; k++) {
            double v = x[3 * g->bq2 + k];
            if (g->c.noise_a > 0.0) v += g->c.noise_a * grand(g);
            g->i_q2[k] = (float)v;
        }
    if (own_closed) *own_closed = (g->own.mech == MECH_CLOSED || g->own.mech == MECH_OPENING);
    if (upstream_closed) *upstream_closed = (g->up.mech == MECH_CLOSED || g->up.mech == MECH_OPENING);
}

int64_t gt_grid_fault_inception_ns(const gt_grid_t *g) { return g->last_inception_ns; }
int     gt_grid_fault_active(const gt_grid_t *g) { return g->fault_active; }

int gt_grid_line_energised(const gt_grid_t *g)
{
    for (int k = 0; k < 3; k++)
        if (g->own.pole[k] == POLE_OPEN || g->up.pole[k] == POLE_OPEN) return 0;
    return 1;
}

void gt_grid_steady_rms(const gt_grid_t *g, double rms_a[3])
{
    for (int k = 0; k < 3; k++) rms_a[k] = hypot(g->Xr[k], g->Xi[k]) / sqrt(2.0);
}

void gt_grid_bus_voltage(const gt_grid_t *g, float v_abc[3])
{
    double ph = phase_rad(g->t_ns), cp = cos(ph), sp = sin(ph);
    double Rs[3][3], Ls[3][3];
    seq_branch(g->c.src_r_ohm, g->c.src_x_ohm, g->c.src_r0_ohm, g->c.src_x0_ohm, 1.0, g->w, Rs, Ls);
    double x[3], dx[3];
    for (int k = 0; k < 3; k++) {
        x[k] = g->Xr[k] * cp - g->Xi[k] * sp + g->h[k];
        dx[k] = -g->w * (g->Xr[k] * sp + g->Xi[k] * cp);
        for (int j = 0; j < g->n; j++) dx[k] += g->A[k * g->n + j] * g->h[j];
    }
    for (int k = 0; k < 3; k++) {
        double v = g->vpk * sin(ph - TWO_PI * k / 3.0) - pole_r(&g->up, k) * x[k];
        for (int j = 0; j < 3; j++) v -= Rs[k][j] * x[j] + Ls[k][j] * dx[j];
        v_abc[k] = (float)v;
    }
}
