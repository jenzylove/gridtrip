/*
 * GridTrip: QNX real time helpers shared by the three IED processes.
 *
 *   - threads at an explicit SCHED_FIFO priority, optionally pinned to one
 *     CPU with a runmask (ThreadCtl _NTO_TCTL_RUNMASK)
 *   - ClockCycles() to nanoseconds (cycles_per_sec from the system page)
 *   - priority inheriting mutexes
 *   - slog2 logging (one buffer set per process, named after it)
 *   - a latency histogram with 1 us bins and percentiles, no allocation
 *   - SIGTERM / SIGINT handling: signals are blocked in every worker thread
 *     and delivered to the main thread, which runs the resource manager loop
 */
#ifndef GT_RT_H
#define GT_RT_H

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <sys/neutrino.h>
#include <sys/slog2.h>

/* ---- time ---- */
void     gt_rt_init(void);                     /* reads cycles_per_sec; call first */
uint64_t gt_cps(void);                         /* ClockCycles per second */
int64_t  gt_cyc_to_ns(int64_t cycles);
int64_t  gt_ns_to_cyc(int64_t ns);
int64_t  gt_mono_ns(void);                     /* CLOCK_MONOTONIC */
int64_t  gt_real_ns(void);                     /* CLOCK_REALTIME, Unix ns */
int      gt_num_cpus(void);
/* System tick in ns. QNX 8.0 sets it at boot (procnto -C <Hz>, default 1 kHz);
 * ClockPeriod() can only read it. High resolution timers do not use it. */
uint32_t gt_clock_period_ns(void);

/* ---- threads ---- */
/* cpu < 0: no runmask. prio 0: inherit the creator's scheduling. */
int  gt_thread_start(pthread_t *t, const char *name, int prio, int cpu, void *(*fn)(void *), void *arg);
int  gt_thread_pin_self(int cpu);              /* runmask with one bit */
/* Keeps the calling thread, and every later thread started with cpu < 0, off
 * the CPUs given to the sample threads: on 4 or more CPUs the last two (relay
 * SV thread, plant sample thread) are left to them. Returns the mask used. */
unsigned gt_housekeeping_cpus(void);
void gt_mutex_init_pi(pthread_mutex_t *m);     /* PTHREAD_PRIO_INHERIT */

/* ---- logging (slog2) ---- */
extern slog2_buffer_t gt_log_buf;
extern int gt_log_stderr;                      /* also print to stderr (foreground, -v) */
int  gt_log_init(const char *process_name);
void gt_log(int severity, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#define GT_LOGI(...) gt_log(SLOG2_INFO, __VA_ARGS__)
#define GT_LOGW(...) gt_log(SLOG2_WARNING, __VA_ARGS__)
#define GT_LOGE(...) gt_log(SLOG2_ERROR, __VA_ARGS__)

/* ---- shutdown ---- */
extern volatile sig_atomic_t gt_stop;
/* Blocks SIGTERM/SIGINT/SIGPIPE in the calling thread (call in main before
 * creating threads, so they inherit the mask), then gt_signals_main() in
 * main unblocks SIGTERM/SIGINT for main only. */
void gt_signals_block(void);
void gt_signals_main(void);

/* ---- latency histogram, 1 us bins ---- */
#define GT_HIST_BINS 5000
typedef struct {
    uint32_t bin[GT_HIST_BINS];                /* last bin collects everything above */
    uint64_t n;
    int64_t  max_ns, min_ns, sum_ns;
} gt_hist_t;
void    gt_hist_reset(gt_hist_t *h);
void    gt_hist_add(gt_hist_t *h, int64_t ns);
double  gt_hist_pct_us(const gt_hist_t *h, double pct);   /* upper edge of the bin holding pct */

/* ---- single writer snapshot (seqlock): the real time thread never waits ---- */
typedef struct { atomic_uint seq; } gt_seq_t;
static inline void gt_seq_write_begin(gt_seq_t *s)
{
    atomic_fetch_add_explicit(&s->seq, 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
}
static inline void gt_seq_write_end(gt_seq_t *s)
{
    atomic_thread_fence(memory_order_release);
    atomic_fetch_add_explicit(&s->seq, 1, memory_order_relaxed);
}
/* reader: do { s0 = gt_seq_read_begin(); copy; } while (gt_seq_read_retry(s0)); */
static inline unsigned gt_seq_read_begin(gt_seq_t *s)
{
    unsigned v;
    while ((v = atomic_load_explicit(&s->seq, memory_order_acquire)) & 1u) ;
    return v;
}
static inline int gt_seq_read_retry(gt_seq_t *s, unsigned v)
{
    atomic_thread_fence(memory_order_acquire);
    return atomic_load_explicit(&s->seq, memory_order_relaxed) != v;
}

#endif
