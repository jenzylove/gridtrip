/* GridTrip: QNX real time helpers, see gt_rt.h. */
#include "gt_rt.h"

#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/syspage.h>

static uint64_t cps = 1;

void gt_rt_init(void)
{
    cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    if (cps == 0) cps = 1;
}

uint64_t gt_cps(void) { return cps; }

int64_t gt_cyc_to_ns(int64_t c)
{
    /* split to keep the product in range for long intervals */
    int64_t s = c / (int64_t)cps, r = c % (int64_t)cps;
    return s * 1000000000LL + r * 1000000000LL / (int64_t)cps;
}

int64_t gt_ns_to_cyc(int64_t ns)
{
    int64_t s = ns / 1000000000LL, r = ns % 1000000000LL;
    return s * (int64_t)cps + r * (int64_t)cps / 1000000000LL;
}

static int64_t clk(clockid_t id)
{
    struct timespec ts;
    clock_gettime(id, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}
int64_t gt_mono_ns(void) { return clk(CLOCK_MONOTONIC); }
int64_t gt_real_ns(void) { return clk(CLOCK_REALTIME); }

int gt_num_cpus(void) { return _syspage_ptr->num_cpu; }

uint32_t gt_clock_period_ns(void)
{
    struct _clockperiod cur = { 0, 0 };
    ClockPeriod(CLOCK_REALTIME, NULL, &cur, 0);
    return cur.nsec;
}

/* ---------------- threads ---------------- */

typedef struct { void *(*fn)(void *); void *arg; int cpu; char name[16]; } tramp_t;
static tramp_t tramps[16];
static atomic_int ntramp;

static unsigned house_mask;

unsigned gt_housekeeping_cpus(void)
{
    int n = gt_num_cpus();
    if (n > 32) n = 32;
    unsigned all = n >= 32 ? 0xffffffffu : (1u << n) - 1u;
    house_mask = n >= 4 ? all & ~((1u << (n - 1)) | (1u << (n - 2))) : all;
    ThreadCtl(_NTO_TCTL_RUNMASK, (void *)(uintptr_t)house_mask);
    return house_mask;
}

static void *trampoline(void *p)
{
    tramp_t *t = p;
    if (t->cpu >= 0) gt_thread_pin_self(t->cpu);
    else if (house_mask) ThreadCtl(_NTO_TCTL_RUNMASK, (void *)(uintptr_t)house_mask);
    pthread_setname_np(pthread_self(), t->name);
    return t->fn(t->arg);
}

int gt_thread_pin_self(int cpu)
{
    if (cpu < 0 || cpu >= gt_num_cpus() || cpu >= 32) return -1;
    unsigned mask = 1u << cpu;
    if (ThreadCtl(_NTO_TCTL_RUNMASK, (void *)(uintptr_t)mask) == -1) {
        GT_LOGW("runmask cpu %d: %s", cpu, strerror(errno));
        return -1;
    }
    return 0;
}

int gt_thread_start(pthread_t *t, const char *name, int prio, int cpu, void *(*fn)(void *), void *arg)
{
    int i = atomic_fetch_add(&ntramp, 1);
    if (i >= 16) return EAGAIN;
    tramp_t *tr = &tramps[i];
    tr->fn = fn; tr->arg = arg; tr->cpu = cpu;
    snprintf(tr->name, sizeof tr->name, "%s", name);

    pthread_attr_t a;
    pthread_attr_init(&a);
    if (prio > 0) {
        struct sched_param sp = { .sched_priority = prio };
        pthread_attr_setinheritsched(&a, PTHREAD_EXPLICIT_SCHED);
        pthread_attr_setschedpolicy(&a, SCHED_FIFO);
        pthread_attr_setschedparam(&a, &sp);
    }
    int r = pthread_create(t, &a, trampoline, tr);
    pthread_attr_destroy(&a);
    if (r) GT_LOGE("thread %s (prio %d): %s", name, prio, strerror(r));
    else GT_LOGI("thread %s started, SCHED_FIFO %d, cpu %d", name, prio, cpu);
    return r;
}

void gt_mutex_init_pi(pthread_mutex_t *m)
{
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_setprotocol(&a, PTHREAD_PRIO_INHERIT);
    pthread_mutex_init(m, &a);
    pthread_mutexattr_destroy(&a);
}

/* ---------------- logging ---------------- */

slog2_buffer_t gt_log_buf;
int gt_log_stderr;
static int log_ok;

int gt_log_init(const char *name)
{
    static slog2_buffer_set_config_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.num_buffers = 1;
    cfg.buffer_set_name = name;
    cfg.verbosity_level = SLOG2_INFO;
    cfg.buffer_config[0].buffer_name = "main";
    cfg.buffer_config[0].num_pages = 8;
    if (slog2_register(&cfg, &gt_log_buf, 0) == -1) {
        fprintf(stderr, "%s: slog2_register failed: %s\n", name, strerror(errno));
        return -1;
    }
    slog2_set_default_buffer(gt_log_buf);
    log_ok = 1;
    return 0;
}

void gt_log(int sev, const char *fmt, ...)
{
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (log_ok) slog2c(gt_log_buf, 0, (uint8_t)sev, line);
    if (gt_log_stderr || !log_ok) fprintf(stderr, "%s\n", line);
}

/* ---------------- signals ---------------- */

volatile sig_atomic_t gt_stop;
static void on_sig(int s) { (void)s; gt_stop = 1; }

void gt_signals_block(void)
{
    sigset_t s;
    sigemptyset(&s);
    sigaddset(&s, SIGTERM); sigaddset(&s, SIGINT); sigaddset(&s, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &s, NULL);
}

void gt_signals_main(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sig;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigset_t s;
    sigemptyset(&s);
    sigaddset(&s, SIGTERM); sigaddset(&s, SIGINT);
    pthread_sigmask(SIG_UNBLOCK, &s, NULL);
}

/* ---------------- histogram ---------------- */

void gt_hist_reset(gt_hist_t *h) { memset(h, 0, sizeof *h); h->min_ns = INT64_MAX; }

void gt_hist_add(gt_hist_t *h, int64_t ns)
{
    if (ns < 0) ns = 0;
    int64_t b = ns / 1000;
    if (b >= GT_HIST_BINS) b = GT_HIST_BINS - 1;
    h->bin[b]++;
    h->n++;
    h->sum_ns += ns;
    if (ns > h->max_ns) h->max_ns = ns;
    if (ns < h->min_ns) h->min_ns = ns;
}

double gt_hist_pct_us(const gt_hist_t *h, double pct)
{
    if (h->n == 0) return 0.0;
    uint64_t want = (uint64_t)((double)h->n * pct / 100.0 + 0.999999);
    if (want < 1) want = 1;
    uint64_t acc = 0;
    for (int b = 0; b < GT_HIST_BINS; b++) {
        acc += h->bin[b];
        if (acc >= want) {
            double edge = (double)(b + 1);
            double mx = (double)h->max_ns / 1000.0;
            return edge < mx ? edge : mx;   /* never above the true maximum */
        }
    }
    return (double)h->max_ns / 1000.0;
}
