/* GridTrip: ASCII COMTRADE (IEEE C37.111-1999) recorder. See comtrade.h. */
#include "comtrade.h"
#include "phasor.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    int64_t  t_ns;
    float    i[3];
    unsigned bits;
} rec_sample_t;

struct gt_rec {
    int      pre, post, cap;   /* post: the capacity after the trigger */
    int      post_now;         /* present post window, <= post (gt_rec_set_window, gt_rec_extend) */
    int64_t  n;            /* samples pushed since init */
    int      triggered;
    int64_t  trig_idx;     /* absolute index of the trigger sample, -1 if none was pushed yet */
    int64_t  trig_t;
    int64_t  base_ns;
    char     station[GT_REC_NAME_MAX];
    char     device[GT_REC_NAME_MAX];
    rec_sample_t s[];
};

static int clamp_len(int v) { return v < 0 ? 0 : v; }

size_t gt_rec_size(int pre_samples, int post_samples)
{
    size_t cap = (size_t)clamp_len(pre_samples) + 1u + (size_t)clamp_len(post_samples);
    return sizeof(gt_rec_t) + cap * sizeof(rec_sample_t);
}

/* COMTRADE fields are comma separated: keep names printable and comma free. */
static void copy_name(char *dst, const char *src, const char *fallback)
{
    if (!src || !*src)
        src = fallback;
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 1 < GT_REC_NAME_MAX; i++) {
        unsigned char c = (unsigned char)src[i];
        dst[j++] = (c == ',' || c < 0x20 || c > 0x7e) ? '_' : (char)c;
    }
    dst[j] = '\0';
}

void gt_rec_init(gt_rec_t *r, int pre_samples, int post_samples, const char *station, const char *device)
{
    r->pre = clamp_len(pre_samples);
    r->post = clamp_len(post_samples);
    r->cap = r->pre + 1 + r->post;
    r->post_now = r->post;
    r->n = 0;
    r->triggered = 0;
    r->trig_idx = -1;
    r->trig_t = 0;
    r->base_ns = 0;
    copy_name(r->station, station, "GRIDTRIP");
    copy_name(r->device, device, "RELAY");
}

void gt_rec_set_window(gt_rec_t *r, int post_samples)
{
    int p = clamp_len(post_samples);
    r->post_now = p < r->post ? p : r->post;
}

int gt_rec_extend(gt_rec_t *r, int more_samples)
{
    if (!r->triggered || gt_rec_done(r))
        return 0;
    int64_t want = (r->n - 1 - r->trig_idx) + clamp_len(more_samples);   /* rows after the trigger */
    if (want > r->post) want = r->post;
    if (want > r->post_now) r->post_now = (int)want;
    return r->post_now;
}

void gt_rec_set_time_base(gt_rec_t *r, int64_t unix_ns_at_t0)
{
    r->base_ns = unix_ns_at_t0;
}

static int64_t rec_end(const gt_rec_t *r)
{
    if (!r->triggered)
        return r->n;
    int64_t end = r->trig_idx + 1 + r->post_now;
    return r->n < end ? r->n : end;
}

static int64_t rec_start(const gt_rec_t *r)
{
    int64_t start = r->triggered ? r->trig_idx - r->pre : r->n - r->pre;
    return start < 0 ? 0 : start;
}

int gt_rec_done(const gt_rec_t *r)
{
    return r->triggered && r->n >= r->trig_idx + 1 + r->post_now;
}

int gt_rec_triggered(const gt_rec_t *r)
{
    return r->triggered;
}

int gt_rec_rows(const gt_rec_t *r)
{
    if (!r->triggered)
        return 0;
    return (int)(rec_end(r) - rec_start(r));
}

void gt_rec_push(gt_rec_t *r, int64_t t_ns, const float i_abc[3], unsigned digital_bits)
{
    if (gt_rec_done(r))
        return;
    rec_sample_t *s = &r->s[r->n % r->cap];
    s->t_ns = t_ns;
    s->i[0] = i_abc[0];
    s->i[1] = i_abc[1];
    s->i[2] = i_abc[2];
    s->bits = digital_bits;
    r->n++;
}

void gt_rec_trigger(gt_rec_t *r, int64_t t_ns)
{
    if (r->triggered)
        return;
    r->triggered = 1;
    r->trig_idx = r->n - 1;
    r->trig_t = t_ns;
}

/* Days since 1970-01-01 to civil date (proleptic Gregorian, H. Hinnant). */
static void civil_from_days(int64_t z, int *y, int *m, int *d)
{
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    int64_t doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t yy = yoe + era * 400;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153;
    int64_t dd = doy - (153 * mp + 2) / 5 + 1;
    int64_t mm = mp < 10 ? mp + 3 : mp - 9;
    *y = (int)(yy + (mm <= 2));
    *m = (int)mm;
    *d = (int)dd;
}

void gt_rec_format_time(int64_t unix_ns, char *buf, size_t len)
{
    int64_t us = unix_ns >= 0 ? unix_ns / 1000 : -((-unix_ns + 999) / 1000);
    int64_t secs = us >= 0 ? us / 1000000 : -((-us + 999999) / 1000000);
    int64_t frac = us - secs * 1000000;
    int64_t days = secs >= 0 ? secs / 86400 : -((-secs + 86399) / 86400);
    int64_t sod = secs - days * 86400;
    int y, m, d;
    civil_from_days(days, &y, &m, &d);
    snprintf(buf, len, "%02d/%02d/%04d,%02d:%02d:%02d.%06d", d, m, y,
             (int)(sod / 3600), (int)(sod / 60 % 60), (int)(sod % 60), (int)frac);
}

#define GT_REC_RAW_MAX 32767

int gt_rec_write(const gt_rec_t *r, const char *path_no_ext)
{
    if (!r->triggered || !path_no_ext)
        return -1;
    int64_t start = rec_start(r), end = rec_end(r);
    if (end <= start)
        return -1;

    /* per channel scaling */
    float amax[3] = { 0.0f, 0.0f, 0.0f };
    for (int64_t k = start; k < end; k++) {
        const rec_sample_t *s = &r->s[k % r->cap];
        for (int c = 0; c < 3; c++) {
            float v = fabsf(s->i[c]);
            if (isfinite(v) && v > amax[c])
                amax[c] = v;
        }
    }
    double a[3];
    for (int c = 0; c < 3; c++)
        a[c] = amax[c] > 0.0f ? (double)amax[c] / GT_REC_RAW_MAX : 1.0;

    char path[1024];
    const rec_sample_t *first = &r->s[start % r->cap];
    char t_first[32], t_trig[32];
    gt_rec_format_time(r->base_ns + first->t_ns, t_first, sizeof t_first);
    gt_rec_format_time(r->base_ns + r->trig_t, t_trig, sizeof t_trig);

    /* .cfg */
    if (snprintf(path, sizeof path, "%s.cfg", path_no_ext) >= (int)sizeof path)
        return -1;
    FILE *f = fopen(path, "wb");
    if (!f)
        return -1;
    static const char *const an[3] = { "IA", "IB", "IC" };
    static const char *const ph[3] = { "A", "B", "C" };
    static const char *const dn[4] = { "TRIP", "CLOSE", "BRK_CLOSED", "BF_TRIP" };
    static const int dnorm[4] = { 0, 0, 1, 0 };
    fprintf(f, "%s,%s,1999\r\n", r->station, r->device);
    fprintf(f, "7,3A,4D\r\n");
    for (int c = 0; c < 3; c++)
        fprintf(f, "%d,%s,%s,,A,%.9g,0,0,%d,%d,1,1,P\r\n",
                c + 1, an[c], ph[c], a[c], -GT_REC_RAW_MAX, GT_REC_RAW_MAX);
    for (int c = 0; c < 4; c++)
        fprintf(f, "%d,%s,,,%d\r\n", c + 1, dn[c], dnorm[c]);
    fprintf(f, "%g\r\n", GT_F0_HZ);
    fprintf(f, "1\r\n");
    fprintf(f, "%g,%lld\r\n", GT_FS_HZ, (long long)(end - start));
    fprintf(f, "%s\r\n", t_first);
    fprintf(f, "%s\r\n", t_trig);
    fprintf(f, "ASCII\r\n");
    fprintf(f, "1\r\n");
    int err = ferror(f);
    if (fclose(f) != 0 || err)
        return -1;

    /* .dat */
    if (snprintf(path, sizeof path, "%s.dat", path_no_ext) >= (int)sizeof path)
        return -1;
    f = fopen(path, "wb");
    if (!f)
        return -1;
    for (int64_t k = start; k < end; k++) {
        const rec_sample_t *s = &r->s[k % r->cap];
        long raw[3];
        for (int c = 0; c < 3; c++) {
            double v = isfinite(s->i[c]) ? (double)s->i[c] / a[c] : 0.0;
            long q = lround(v);
            if (q > GT_REC_RAW_MAX) q = GT_REC_RAW_MAX;
            if (q < -GT_REC_RAW_MAX) q = -GT_REC_RAW_MAX;
            raw[c] = q;
        }
        long long us = (long long)((s->t_ns - first->t_ns + 500) / 1000);
        fprintf(f, "%lld,%lld,%ld,%ld,%ld,%u,%u,%u,%u\r\n",
                (long long)(k - start + 1), us, raw[0], raw[1], raw[2],
                (s->bits & GT_REC_BIT_TRIP) ? 1u : 0u,
                (s->bits & GT_REC_BIT_CLOSE) ? 1u : 0u,
                (s->bits & GT_REC_BIT_BRK_CLOSED) ? 1u : 0u,
                (s->bits & GT_REC_BIT_BF_TRIP) ? 1u : 0u);
    }
    err = ferror(f);
    if (fclose(f) != 0 || err)
        return -1;
    return 0;
}
