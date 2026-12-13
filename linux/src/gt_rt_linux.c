/*
 * GridTrip Linux build: src/qnx/common/gt_rt.h on Linux. Same API and the
 * same thread design as src/qnx/common/gt_rt.c; the QNX calls are replaced:
 *
 *   cycles_per_sec (system page)   CNTFRQ_EL0, the generic timer frequency
 *                                  ClockCycles() counts at (as on QNX aarch64)
 *   ThreadCtl(_NTO_TCTL_RUNMASK)   sched_setaffinity() of the calling thread
 *   slog2                          an in memory ring (no system call in the
 *                                  caller), written to stderr by a SCHED_OTHER thread
 *   memory                         mallopt (no trim, no mmap chunks, one arena),
 *                                  then mlockall(MCL_CURRENT | MCL_FUTURE) at start
 *   default priority               QNX starts a process at priority 10, round
 *                                  robin; the main thread (resource manager
 *                                  loop) is set to SCHED_RR 10 here, so threads
 *                                  started with prio 0 inherit what they do on QNX
 * Histogram, seqlock and signal handling are the QNX code unchanged.
 */
#include "gt_rt.h"

#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <malloc.h>
#include <sys/mman.h>

static uint64_t cps = 1;

void gt_rt_init(void)
{
#if defined(__aarch64__)
    uint64_t f;
    __asm__ __volatile__("mrs %0, cntfrq_el0" : "=r"(f));
    cps = f;
#else
    cps = 1000000000ull;
#endif
    if (cps == 0) cps = 1;
    /* The memory recipe of the Linux real time documentation: no trimming, no
     * mmap'd chunks, one malloc arena (glibc otherwise maps and, under
     * MCL_FUTURE, populates a new 2 MiB arena on the first malloc in each
     * thread), then lock everything. */
    mallopt(M_TRIM_THRESHOLD, -1);
    mallopt(M_MMAP_MAX, 0);
    mallopt(M_ARENA_MAX, 1);
    if (mlockall(MCL_CURRENT | MCL_FUTURE) == -1) fprintf(stderr, "mlockall: %s\n", strerror(errno));
    struct sched_param sp = { .sched_priority = 10 };
    if (pthread_setschedparam(pthread_self(), SCHED_RR, &sp) != 0) fprintf(stderr, "main thread SCHED_RR 10 refused\n");
}

uint64_t gt_cps(void) { return cps; }

int64_t gt_cyc_to_ns(int64_t c)
{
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

int gt_num_cpus(void) { long n = sysconf(_SC_NPROCESSORS_ONLN); return n > 0 ? (int)n : 1; }

uint32_t gt_clock_period_ns(void)
{
    struct timespec r = { 0, 0 };
    clock_getres(CLOCK_MONOTONIC, &r);
    return (uint32_t)r.tv_nsec;
}

/* ---------------- threads ---------------- */

typedef struct { void *(*fn)(void *); void *arg; int cpu; char name[16]; } tramp_t;
static tramp_t tramps[16];
static atomic_int ntramp;

static unsigned house_mask;

static int set_mask(unsigned mask)
{
    cpu_set_t s;
    CPU_ZERO(&s);
    for (int c = 0; c < 32; c++) if (mask & (1u << c)) CPU_SET(c, &s);
    return sched_setaffinity(0, sizeof s, &s);
}

unsigned gt_housekeeping_cpus(void)
{
    int n = gt_num_cpus();
    if (n > 32) n = 32;
    unsigned all = n >= 32 ? 0xffffffffu : (1u << n) - 1u;
    house_mask = n >= 4 ? all & ~((1u << (n - 1)) | (1u << (n - 2))) : all;
    set_mask(house_mask);
    return house_mask;
}

static void *trampoline(void *p)
{
    tramp_t *t = p;
    if (t->cpu >= 0) gt_thread_pin_self(t->cpu);
    else if (house_mask) set_mask(house_mask);
    pthread_setname_np(pthread_self(), t->name);
    return t->fn(t->arg);
}

int gt_thread_pin_self(int cpu)
{
    if (cpu < 0 || cpu >= gt_num_cpus() || cpu >= 32) return -1;
    if (set_mask(1u << cpu) == -1) {
        GT_LOGW("affinity cpu %d: %s", cpu, strerror(errno));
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
static char log_name[32] = "gridtrip";

/* Like slog2: a message is copied into an in memory ring (never a system call
 * in the caller's thread); a low priority thread writes the ring to stderr. */
#define LOG_RING 256
static char log_ring[LOG_RING][320];
static unsigned log_head, log_tail;
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned long log_lost;

static void *log_thread(void *arg)
{
    (void)arg;
    static char out[LOG_RING * 320];
    for (;;) {
        struct timespec ts = { 0, 20000000 };
        nanosleep(&ts, NULL);
        size_t n = 0;
        pthread_mutex_lock(&log_lock);
        while (log_tail != log_head) {
            size_t l = strlen(log_ring[log_tail % LOG_RING]);
            memcpy(out + n, log_ring[log_tail % LOG_RING], l);
            n += l;
            log_tail++;
        }
        unsigned long lost = log_lost; log_lost = 0;
        pthread_mutex_unlock(&log_lock);
        if (lost) fprintf(stderr, "(%lu log lines lost: ring full)\n", lost);
        if (n) fwrite(out, 1, n, stderr);
    }
    return NULL;
}

int gt_log_init(const char *name)
{
    snprintf(log_name, sizeof log_name, "%s", name);
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_setprotocol(&a, PTHREAD_PRIO_INHERIT);
    pthread_mutex_init(&log_lock, &a);
    pthread_mutexattr_destroy(&a);
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setinheritsched(&at, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&at, SCHED_OTHER);
    struct sched_param sp = { .sched_priority = 0 };
    pthread_attr_setschedparam(&at, &sp);
    pthread_create(&t, &at, log_thread, NULL);
    pthread_attr_destroy(&at);
    pthread_setname_np(t, "slog");
    return 0;
}

void gt_log(int sev, const char *fmt, ...)
{
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    gmtime_r(&ts.tv_sec, &tm);
    pthread_mutex_lock(&log_lock);
    if (log_head - log_tail < LOG_RING) {
        snprintf(log_ring[log_head % LOG_RING], 320, "%02d:%02d:%02d.%03ld %s %s %s\n", tm.tm_hour, tm.tm_min, tm.tm_sec,
                 ts.tv_nsec / 1000000, log_name, sev <= SLOG2_ERROR ? "E" : sev == SLOG2_WARNING ? "W" : "I", line);
        log_head++;
    } else log_lost++;
    pthread_mutex_unlock(&log_lock);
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

/* ---------------- histogram (the QNX code) ---------------- */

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
            return edge < mx ? edge : mx;
        }
    }
    return (double)h->max_ns / 1000.0;
}
