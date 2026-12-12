/* GridTrip: GOOSE authentication on QNX, see gt_gauth.h. */
#include "gt_gauth.h"

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>
#include <sys/neutrino.h>
#include <sys/stat.h>

#include "goose_auth.h"
#include "gt_goose.h"
#include "gt_rt.h"

static gt_ga_key_t key;
static atomic_int enabled;
static atomic_ullong last_ctr;

static pthread_mutex_t slock = PTHREAD_MUTEX_INITIALIZER;
static gt_hist_t sign_hist, verify_hist;
static uint64_t n_signed, n_checked, n_accepted, n_refused[GT_GA_N];
static int last_why = -1;
static uint16_t last_appid;
static int64_t last_mono, last_log_mono;
static uint64_t logged_total;

static uint16_t rx_ids[8];
static int rx_n;
static gt_ga_rx_t rx;                  /* receive thread only */

int gt_gauth_load(const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd == -1) { GT_LOGE("GOOSE key %s cannot be read: %s", path, strerror(errno)); return -1; }
    struct stat st;
    if (fstat(fd, &st) == 0 && (st.st_mode & 0007))
        GT_LOGW("GOOSE key %s can be read by any user (mode %o)", path, (unsigned)(st.st_mode & 0777));
    char buf[512];
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) { GT_LOGE("GOOSE key %s is empty", path); return -1; }
    buf[n] = 0;
    char why[128];
    int r = gt_ga_key_parse(&key, buf, why, sizeof why);
    volatile char *v = buf;
    for (size_t i = 0; i < sizeof buf; i++) v[i] = 0;
    if (r) { GT_LOGE("GOOSE key %s: %s", path, why); return -1; }
    gt_mutex_init_pi(&slock);
    gt_hist_reset(&sign_hist);
    gt_hist_reset(&verify_hist);
    atomic_store(&enabled, 1);
    GT_LOGI("GOOSE authentication on: HMAC-SHA256-128 trailer, key id %u, window %llu ms", key.key_id,
            (unsigned long long)(GT_GAUTH_WINDOW_US / 1000));
    return 0;
}

int gt_gauth_enabled(void) { return atomic_load(&enabled); }

void gt_gauth_rx_appids(const uint16_t *ids, int n)
{
    if (n > 8) n = 8;
    for (int k = 0; k < n; k++) rx_ids[k] = ids[k];
    rx_n = n;
}

static uint64_t now_us(void) { return (uint64_t)(gt_real_ns() / 1000); }

static uint64_t next_counter(void)
{
    uint64_t now = now_us(), old = atomic_load(&last_ctr), c;
    do { c = now > old ? now : old + 1; } while (!atomic_compare_exchange_weak(&last_ctr, &old, c));
    return c;
}

/* Every frame libiec61850 sends goes through here (link option --wrap). */
void __real_Ethernet_sendPacket(EthernetSocket s, uint8_t *buf, int n);
void __wrap_Ethernet_sendPacket(EthernetSocket s, uint8_t *buf, int n)
{
    if (!atomic_load(&enabled) || n <= 0 || n > GT_L2_BUF) { __real_Ethernet_sendPacket(s, buf, n); return; }
    uint8_t f[GT_L2_BUF + GT_GA_TRAILER];
    memcpy(f, buf, (size_t)n);
    uint64_t c0 = ClockCycles();
    int m = gt_ga_sign(&key, f, n, (int)sizeof f, next_counter());
    if (m < 0) { __real_Ethernet_sendPacket(s, buf, n); return; }     /* not GOOSE */
    uint64_t c1 = ClockCycles();
    __real_Ethernet_sendPacket(s, f, m);
    pthread_mutex_lock(&slock);
    n_signed++;
    gt_hist_add(&sign_hist, gt_cyc_to_ns((int64_t)(c1 - c0)));
    pthread_mutex_unlock(&slock);
}

int gt_gauth_check(const uint8_t *f, int len)
{
    if (!atomic_load(&enabled)) return 1;
    int pl, h = gt_ga_find_pdu(f, len, &pl);
    if (h < 0) return 1;
    uint16_t app = (uint16_t)(f[h] << 8 | f[h + 1]);
    int mine = 0;
    for (int k = 0; k < rx_n; k++) if (rx_ids[k] == app) { mine = 1; break; }
    if (!mine) return 1;                         /* not subscribed: libiec61850 ignores it anyway */
    uint64_t c0 = ClockCycles();
    gt_ga_result_t r = gt_ga_verify(&key, &rx, f, len, now_us(), GT_GAUTH_WINDOW_US, NULL, NULL);
    uint64_t c1 = ClockCycles();
    int64_t now = gt_mono_ns();
    int log_it = 0;
    uint64_t tot = 0;
    pthread_mutex_lock(&slock);
    n_checked++;
    gt_hist_add(&verify_hist, gt_cyc_to_ns((int64_t)(c1 - c0)));
    if (r == GT_GA_OK) n_accepted++;
    else {
        n_refused[r]++;
        last_why = r; last_appid = app; last_mono = now;
        for (int k = 1; k < GT_GA_N; k++) tot += n_refused[k];
        if (now - last_log_mono >= 1000000000LL) { last_log_mono = now; log_it = 1; logged_total = tot; }
    }
    pthread_mutex_unlock(&slock);
    if (log_it)
        GT_LOGW("GOOSE refused: APPID 0x%04x, %s (%llu refused so far: no MAC %llu, bad MAC %llu, replay %llu, stale %llu, other key %llu)",
                app, gt_ga_result_name(r), (unsigned long long)tot, (unsigned long long)n_refused[GT_GA_NO_TRAILER],
                (unsigned long long)n_refused[GT_GA_BAD_MAC], (unsigned long long)n_refused[GT_GA_REPLAY],
                (unsigned long long)n_refused[GT_GA_STALE], (unsigned long long)n_refused[GT_GA_BAD_KEY]);
    return r == GT_GA_OK;
}

static void hist_json(gt_json_t *j, const char *name, const gt_hist_t *h)
{
    gt_json_key(j, name); gt_json_obj(j);
    GJ_NUM(j, "p50", gt_hist_pct_us(h, 50.0), 0);
    GJ_NUM(j, "p99", gt_hist_pct_us(h, 99.0), 0);
    GJ_NUM(j, "max", h->max_ns / 1000.0, 1);
    GJ_NUM(j, "mean", h->n ? h->sum_ns / 1000.0 / (double)h->n : 0.0, 2);
    GJ_UINT(j, "n", h->n);
    gt_json_end(j);
}

void gt_gauth_json(gt_json_t *j)
{
    gt_json_key(j, "auth"); gt_json_obj(j);
    GJ_INT(j, "enabled", atomic_load(&enabled));
    if (atomic_load(&enabled)) {
        pthread_mutex_lock(&slock);
        GJ_INT(j, "key_id", key.key_id);
        GJ_STR(j, "mac", "HMAC-SHA256-128");
        GJ_INT(j, "window_ms", (int64_t)(GT_GAUTH_WINDOW_US / 1000));
        GJ_UINT(j, "signed", n_signed);
        hist_json(j, "sign_us", &sign_hist);
        GJ_UINT(j, "checked", n_checked);
        GJ_UINT(j, "accepted", n_accepted);
        gt_json_key(j, "refused"); gt_json_obj(j);
        GJ_UINT(j, "no_mac", n_refused[GT_GA_NO_TRAILER]); GJ_UINT(j, "bad_mac", n_refused[GT_GA_BAD_MAC]);
        GJ_UINT(j, "replay", n_refused[GT_GA_REPLAY]); GJ_UINT(j, "stale", n_refused[GT_GA_STALE]);
        GJ_UINT(j, "bad_key", n_refused[GT_GA_BAD_KEY]);
        gt_json_end(j);
        hist_json(j, "verify_us", &verify_hist);
        gt_json_key(j, "last_refused");
        if (last_why >= 0) {
            gt_json_obj(j);
            GJ_STR(j, "why", gt_ga_result_name((gt_ga_result_t)last_why));
            GJ_INT(j, "appid", last_appid);
            GJ_NUM(j, "age_ms", (gt_mono_ns() - last_mono) / 1e6, 1);
            gt_json_end(j);
        } else gt_json_null(j);
        pthread_mutex_unlock(&slock);
    }
    gt_json_end(j);
}
