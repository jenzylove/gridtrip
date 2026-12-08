/*
 * Unit tests: COMTRADE recorder (src/core/comtrade.c).
 * Writes a record, then parses the .cfg and .dat back and checks them
 * against IEEE C37.111-1999 ASCII layout and the samples that went in.
 */
#define _POSIX_C_SOURCE 200809L   /* mkdtemp, rmdir */

#include "comtrade.h"
#include "phasor.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_run, g_fail;

#define CHECK(cond, ...) do {                                        \
        g_run++;                                                     \
        if (!(cond)) {                                               \
            g_fail++;                                                \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);              \
            printf(__VA_ARGS__);                                     \
            printf("\n");                                            \
        }                                                            \
    } while (0)

#define PI 3.14159265358979323846
#define MAX_LINES 64
#define LINE_LEN 256

/* the signal fed to the recorder, so the .dat can be checked against it */
static float wave(int64_t n, int p)
{
    double th = 2.0 * PI * (double)n / GT_SPC - p * 2.0 * PI / 3.0;
    double amp = n < 1000 ? 300.0 : 7000.0 / (1.0 + p);
    return (float)(sqrt(2.0) * amp * sin(th));
}

static unsigned bits_at(int64_t n)
{
    unsigned b = 0;
    if (n >= 1000 && n < 1200) b |= GT_REC_BIT_TRIP;
    if (n < 1160) b |= GT_REC_BIT_BRK_CLOSED;
    if (n == 1500) b |= GT_REC_BIT_CLOSE;
    if (n >= 1600) b |= GT_REC_BIT_BF_TRIP;
    return b;
}

/* read a CRLF terminated text file into lines; returns count or -1 */
static int read_lines(const char *path, char lines[][LINE_LEN], int max, int *crlf_ok)
{
    *crlf_ok = 0;
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    int n = 0;
    *crlf_ok = 1;
    char buf[LINE_LEN];
    while (fgets(buf, sizeof buf, f)) {
        size_t len = strlen(buf);
        if (len < 2 || buf[len - 1] != '\n' || buf[len - 2] != '\r')
            *crlf_ok = 0;
        while (len && (buf[len - 1] == '\n' || buf[len - 1] == '\r'))
            buf[--len] = '\0';
        if (n < max)
            snprintf(lines[n], LINE_LEN, "%s", buf);
        n++;
    }
    fclose(f);
    return n;
}

static int split(char *s, char *out[], int max)
{
    int n = 0;
    out[n++] = s;
    for (char *p = s; *p; p++) {
        if (*p == ',') {
            *p = '\0';
            if (n < max)
                out[n++] = p + 1;
        }
    }
    return n;
}

/* dd/mm/yyyy,hh:mm:ss.ssssss */
static int is_timestamp(const char *s)
{
    const char *pat = "00/00/0000,00:00:00.000000";
    if (strlen(s) != strlen(pat))
        return 0;
    for (size_t i = 0; pat[i]; i++) {
        if (pat[i] == '0' ? !(s[i] >= '0' && s[i] <= '9') : s[i] != pat[i])
            return 0;
    }
    return 1;
}

static void test_time_format(void)
{
    char b[32];
    gt_rec_format_time(0, b, sizeof b);
    CHECK(strcmp(b, "01/01/1970,00:00:00.000000") == 0, "epoch: %s", b);
    /* 2026-12-08 13:45:30 UTC = 1796737530 s */
    gt_rec_format_time(1796737530LL * 1000000000LL + 123456789LL, b, sizeof b);
    CHECK(strcmp(b, "08/12/2026,13:45:30.123456") == 0, "2026 date: %s", b);
    /* leap day */
    gt_rec_format_time(951782400LL * 1000000000LL, b, sizeof b);
    CHECK(strcmp(b, "29/02/2000,00:00:00.000000") == 0, "leap day: %s", b);
    /* year end rollover */
    gt_rec_format_time(1798761599LL * 1000000000LL + 999999000LL, b, sizeof b);
    CHECK(strcmp(b, "31/12/2026,23:59:59.999999") == 0, "year end: %s", b);
}

static void check_record(const char *base, int pre, int post, int64_t n_push, int64_t trig_n,
                         int64_t t0_ns, int64_t base_ns)
{
    char path[256];
    static char cfg[MAX_LINES][LINE_LEN];
    int crlf;

    int64_t first = trig_n - pre < 0 ? 0 : trig_n - pre;
    int64_t end = trig_n + 1 + post < n_push ? trig_n + 1 + post : n_push;
    int rows_want = (int)(end - first);

    snprintf(path, sizeof path, "%s.cfg", base);
    int nl = read_lines(path, cfg, MAX_LINES, &crlf);
    CHECK(nl == 16, "%s: %d cfg lines, want 16", path, nl);
    CHECK(crlf, "%s: lines not CRLF terminated", path);
    if (nl != 16)
        return;

    char *f[16];
    char tmp[LINE_LEN];

    snprintf(tmp, sizeof tmp, "%s", cfg[0]);
    int nf = split(tmp, f, 16);
    CHECK(nf == 3 && strcmp(f[0], "SUB_1") == 0 && strcmp(f[1], "GT RELAY 1") == 0 && strcmp(f[2], "1999") == 0,
          "station line: %s", cfg[0]);
    CHECK(strcmp(cfg[1], "7,3A,4D") == 0, "channel counts: %s", cfg[1]);

    double a[3], b[3];
    const char *names[3] = { "IA", "IB", "IC" }, *ph[3] = { "A", "B", "C" };
    for (int c = 0; c < 3; c++) {
        snprintf(tmp, sizeof tmp, "%s", cfg[2 + c]);
        nf = split(tmp, f, 16);
        CHECK(nf == 13, "analog line has %d fields: %s", nf, cfg[2 + c]);
        if (nf != 13) return;
        CHECK(atoi(f[0]) == c + 1 && strcmp(f[1], names[c]) == 0 && strcmp(f[2], ph[c]) == 0
              && strcmp(f[4], "A") == 0, "analog line: %s", cfg[2 + c]);
        a[c] = atof(f[5]);
        b[c] = atof(f[6]);
        CHECK(a[c] > 0.0, "analog a factor %s", f[5]);
        CHECK(atoi(f[8]) == -32767 && atoi(f[9]) == 32767, "analog min/max %s %s", f[8], f[9]);
        CHECK(strcmp(f[12], "P") == 0 || strcmp(f[12], "S") == 0, "PS field %s", f[12]);
    }
    const char *dn[4] = { "TRIP", "CLOSE", "BRK_CLOSED", "BF_TRIP" };
    for (int c = 0; c < 4; c++) {
        snprintf(tmp, sizeof tmp, "%s", cfg[5 + c]);
        nf = split(tmp, f, 16);
        CHECK(nf == 5 && atoi(f[0]) == c + 1 && strcmp(f[1], dn[c]) == 0
              && (strcmp(f[4], "0") == 0 || strcmp(f[4], "1") == 0), "digital line: %s", cfg[5 + c]);
    }
    CHECK(atof(cfg[9]) == GT_F0_HZ, "line frequency: %s", cfg[9]);
    CHECK(strcmp(cfg[10], "1") == 0, "nrates: %s", cfg[10]);
    snprintf(tmp, sizeof tmp, "%s", cfg[11]);
    nf = split(tmp, f, 16);
    CHECK(nf == 2 && atof(f[0]) == GT_FS_HZ && atoi(f[1]) == rows_want, "sample rate line: %s (want %d rows)",
          cfg[11], rows_want);
    CHECK(is_timestamp(cfg[12]), "first sample timestamp: %s", cfg[12]);
    CHECK(is_timestamp(cfg[13]), "trigger timestamp: %s", cfg[13]);
    char want_ts[32];
    gt_rec_format_time(base_ns + t0_ns + first * GT_TS_NS, want_ts, sizeof want_ts);
    CHECK(strcmp(cfg[12], want_ts) == 0, "first sample time %s want %s", cfg[12], want_ts);
    gt_rec_format_time(base_ns + t0_ns + trig_n * GT_TS_NS, want_ts, sizeof want_ts);
    CHECK(strcmp(cfg[13], want_ts) == 0, "trigger time %s want %s", cfg[13], want_ts);
    CHECK(strcmp(cfg[14], "ASCII") == 0, "file type: %s", cfg[14]);
    CHECK(strcmp(cfg[15], "1") == 0, "timemult: %s", cfg[15]);

    /* .dat */
    snprintf(path, sizeof path, "%s.dat", base);
    FILE *df = fopen(path, "rb");
    CHECK(df != NULL, "cannot open %s", path);
    if (!df) return;
    char line[LINE_LEN];
    int rows = 0, bad_fields = 0, bad_seq = 0, bad_ts = 0, bad_val = 0, bad_bits = 0;
    double worst = 0.0;
    while (fgets(line, sizeof line, df)) {
        size_t len = strlen(line);
        while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
            line[--len] = '\0';
        nf = split(line, f, 16);
        if (nf != 9) { bad_fields++; continue; }
        int64_t n = first + rows;
        rows++;
        if (atoi(f[0]) != rows) bad_seq++;
        if (atoll(f[1]) != (long long)(rows - 1) * (GT_TS_NS / 1000)) bad_ts++;
        for (int c = 0; c < 3; c++) {
            double v = a[c] * atof(f[2 + c]) + b[c];
            double err = fabs(v - wave(n, c));
            if (err > worst) worst = err;
            if (err > a[c] * 0.5 + 1e-3) bad_val++;
        }
        unsigned bits = bits_at(n);
        unsigned got = (unsigned)atoi(f[5]) * GT_REC_BIT_TRIP + (unsigned)atoi(f[6]) * GT_REC_BIT_CLOSE
                     + (unsigned)atoi(f[7]) * GT_REC_BIT_BRK_CLOSED + (unsigned)atoi(f[8]) * GT_REC_BIT_BF_TRIP;
        if (got != bits) bad_bits++;
    }
    fclose(df);
    CHECK(rows == rows_want, "%s: %d rows, want %d", path, rows, rows_want);
    CHECK(bad_fields == 0, "%d rows without 9 fields", bad_fields);
    CHECK(bad_seq == 0, "%d rows with a wrong sample number", bad_seq);
    CHECK(bad_ts == 0, "%d rows with a wrong timestamp", bad_ts);
    CHECK(bad_val == 0, "%d analog values off by more than half a step (worst %.4f A)", bad_val, worst);
    CHECK(bad_bits == 0, "%d rows with wrong digital bits", bad_bits);
    printf("  %s: %d rows, worst analog round trip error %.4f A\n", base, rows, worst);
}

/* push n_push samples, trigger at sample trig_n, write */
static void record(const char *base, int pre, int post, int64_t n_push, int64_t trig_n)
{
    const int64_t t0 = 5LL * 1000000000LL;                  /* relay clock at sample 0 */
    const int64_t base_ns = 1796737530LL * 1000000000LL;   /* Unix time of relay clock 0 */
    gt_rec_t *r = malloc(gt_rec_size(pre, post));
    gt_rec_init(r, pre, post, "SUB,1", "GT RELAY 1");     /* comma must be sanitised */
    gt_rec_set_time_base(r, base_ns);
    CHECK(gt_rec_write(r, base) != 0, "wrote a record before any trigger");
    for (int64_t n = 0; n < n_push; n++) {
        float i[3] = { wave(n, 0), wave(n, 1), wave(n, 2) };
        gt_rec_push(r, t0 + n * GT_TS_NS, i, bits_at(n));
        if (n == trig_n) {
            gt_rec_trigger(r, t0 + n * GT_TS_NS);
            gt_rec_trigger(r, t0 + (n + 5) * GT_TS_NS);    /* second trigger is ignored */
        }
    }
    int64_t want_end = trig_n + 1 + post;
    CHECK(gt_rec_done(r) == (n_push >= want_end), "done flag %d", gt_rec_done(r));
    CHECK(gt_rec_write(r, base) == 0, "write failed for %s", base);
    check_record(base, pre, post, n_push, trig_n, t0, base_ns);
    free(r);
}

/* Files go to a fresh directory under $TMPDIR (or /tmp), removed on success. */
static char g_dir[512];

static const char *out_path(char *buf, size_t len, const char *name)
{
    snprintf(buf, len, "%s/%s", g_dir, name);
    return buf;
}

static void remove_record(const char *name)
{
    char p[600];
    snprintf(p, sizeof p, "%s/%s.cfg", g_dir, name);
    remove(p);
    snprintf(p, sizeof p, "%s/%s.dat", g_dir, name);
    remove(p);
}

/* Window extension: a record grows while events keep arriving, up to its capacity. */
static void test_extend(void)
{
    gt_rec_t *r = malloc(gt_rec_size(10, 100));
    gt_rec_init(r, 10, 100, "S", "D");
    gt_rec_set_window(r, 20);
    float i[3] = { 1, 2, 3 };
    for (int n = 0; n < 30; n++) gt_rec_push(r, n, i, 0);
    gt_rec_trigger(r, 29);
    for (int n = 30; n < 45; n++) gt_rec_push(r, n, i, 0);
    CHECK(!gt_rec_done(r), "not done 15 samples after the trigger with a 20 sample window");
    CHECK(gt_rec_extend(r, 20) == 35, "extend: 15 rows so far plus 20 more gives a 35 row window");
    for (int n = 45; n < 64; n++) gt_rec_push(r, n, i, 0);
    CHECK(!gt_rec_done(r), "extended window still open");
    gt_rec_push(r, 64, i, 0);
    CHECK(gt_rec_done(r), "done once the extended window is full");
    CHECK(gt_rec_rows(r) == 10 + 1 + 35, "rows %d", gt_rec_rows(r));
    CHECK(gt_rec_extend(r, 20) == 0, "no extension once done");
    gt_rec_init(r, 10, 100, "S", "D");
    gt_rec_set_window(r, 20);
    for (int n = 0; n < 11; n++) gt_rec_push(r, n, i, 0);
    gt_rec_trigger(r, 10);
    CHECK(gt_rec_extend(r, 500) == 100, "extension capped at the capacity");
    for (int n = 11; n < 200; n++) gt_rec_push(r, n, i, 0);
    CHECK(gt_rec_done(r) && gt_rec_rows(r) == 111, "capped record has pre + 1 + capacity rows (%d)", gt_rec_rows(r));
    free(r);
}

int main(void)
{
    printf("test_comtrade\n");
    const char *tmp = getenv("TMPDIR");
    snprintf(g_dir, sizeof g_dir, "%s/gt_comtrade_XXXXXX", (tmp && *tmp) ? tmp : "/tmp");
    if (!mkdtemp(g_dir)) {
        printf("test_comtrade: cannot create a temp directory under %s\n", (tmp && *tmp) ? tmp : "/tmp");
        return 1;
    }
    char p[600];
    const char *names[3] = { "test_comtrade_full", "test_comtrade_early", "test_comtrade_partial" };
    test_time_format();
    test_extend();
    /* normal: ring wrapped many times before the trigger, post window complete, extra pushes ignored */
    record(out_path(p, sizeof p, names[0]), 400, 800, 6000, 1000);
    /* early trigger: fewer pre samples than asked for */
    record(out_path(p, sizeof p, names[1]), 400, 800, 3000, 100);
    /* written before the post window is complete */
    record(out_path(p, sizeof p, names[2]), 400, 800, 1300, 1000);
    if (g_fail == 0) {
        for (int i = 0; i < 3; i++)
            remove_record(names[i]);
        rmdir(g_dir);
    } else {
        printf("test_comtrade: files kept in %s\n", g_dir);
    }
    printf("test_comtrade: %d checks, %d failed\n", g_run, g_fail);
    return g_fail ? 1 : 0;
}
