/* gt-cyclic: a cyclictest counterpart for QNX 8.0, plus a stall detector.
 *
 * Wake up latency of one periodic thread, measured like cyclictest measures it
 * on Linux (cyclictest -m -p 63 -a 3 -t 1 -i 250 -D 300 -q): the thread asks to
 * wake at an absolute instant every interval and records (time it ran) minus
 * (instant it asked for). Times come from ClockCycles(), the ARM generic counter
 * the plant and the Linux runs also use.
 *
 * Modes (-M):
 *   ns     clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME), the cyclictest default.
 *          With TIMER_PRECISE, and the thread's timer tolerance set to 1 ns with
 *          TimerTimeout(TIMER_TOLERANCE) before each sleep (it applies to the next
 *          blocking timeout only), so the sleep is a high resolution timer and is not
 *          rounded up to the 1 ms system tick.
 *   pulse  the plant's method: a periodic CLOCK_MONOTONIC timer with TIMER_TOLERANCE
 *          1 ns delivering a pulse at the thread's priority, MsgReceivePulse.
 *   spin   no timer: the thread busy waits reading ClockCycles and records every gap
 *          between two reads longer than -g us. A gap is time the thread did not run:
 *          interrupts, the kernel, or the hypervisor taking the vCPU.
 *          -I adds InterruptDisable() around 1 ms windows: a gap inside such a
 *          window cannot be a guest interrupt or a guest kernel preemption, only
 *          the hypervisor (or firmware) stopping the vCPU.
 *
 * Output: one JSON object on stdout (summary, histogram in 1 us bins up to 2 ms,
 * and up to 2000 events above -e us with their time since start in ms).
 *
 * Build: qcc -Vgcc_ntoaarch64le -O2 -o gt-cyclic tools/gt_cyclic.c
 * Usage: gt-cyclic [-M ns|pulse|spin] [-p prio] [-c cpu] [-i interval_us] [-D seconds]
 *                  [-m] [-e event_us] [-g gap_us] [-I]
 */
#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/procmgr.h>
#include <sys/syspage.h>

#define HBINS 2000
#define MAXEV 2000

static uint64_t cps;
static int64_t c2ns(int64_t c) { int64_t s = c / (int64_t)cps, r = c % (int64_t)cps; return s * 1000000000LL + r * 1000000000LL / (int64_t)cps; }
static int64_t ns2c(int64_t ns) { int64_t s = ns / 1000000000LL, r = ns % 1000000000LL; return s * (int64_t)cps + r * (int64_t)cps / 1000000000LL; }
static int64_t mono_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000000LL + t.tv_nsec; }

static uint64_t hist[HBINS + 1];
static struct { double t_ms, us; } ev[MAXEV];
static int nev; static uint64_t nev_all;
static uint64_t n, over_interval, over_100;
static int64_t minl = INT64_MAX, maxl = 0; static double suml;
static double max_t_ms;

static void add(int64_t lat_ns, int64_t t_ns, int64_t ev_ns, int64_t interval_ns)
{
    if (lat_ns < 0) lat_ns = 0;
    n++; suml += lat_ns;
    if (lat_ns < minl) minl = lat_ns;
    if (lat_ns > maxl) { maxl = lat_ns; max_t_ms = t_ns / 1e6; }
    int64_t b = lat_ns / 1000; if (b > HBINS) b = HBINS; hist[b]++;
    if (lat_ns > interval_ns) over_interval++;
    if (lat_ns > 100000) over_100++;
    if (lat_ns > ev_ns) { nev_all++; if (nev < MAXEV) { ev[nev].t_ms = t_ns / 1e6; ev[nev].us = lat_ns / 1e3; nev++; } }
}

static double pct(double p)
{
    uint64_t want = (uint64_t)(p / 100.0 * n + 0.5), acc = 0;
    if (want == 0) want = 1;
    for (int b = 0; b <= HBINS; b++) { acc += hist[b]; if (acc >= want) return b; }
    return HBINS;
}

int main(int argc, char **argv)
{
    const char *mode = "ns";
    int prio = 63, cpu = 3, lockmem = 0, irqoff = 0, c;
    long interval_us = 250, dur_s = 300; double ev_us = 100, gap_us = 20;
    while ((c = getopt(argc, argv, "M:p:c:i:D:me:g:I")) != -1) switch (c) {
        case 'M': mode = optarg; break;
        case 'p': prio = atoi(optarg); break;
        case 'c': cpu = atoi(optarg); break;
        case 'i': interval_us = atol(optarg); break;
        case 'D': dur_s = atol(optarg); break;
        case 'm': lockmem = 1; break;
        case 'e': ev_us = atof(optarg); break;
        case 'g': gap_us = atof(optarg); break;
        case 'I': irqoff = 1; break;
        default: fprintf(stderr, "usage: gt-cyclic [-M ns|pulse|spin] [-p prio] [-c cpu] [-i us] [-D s] [-m] [-e us] [-g us] [-I]\n"); return 2;
    }
    cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    if (lockmem && mlockall(MCL_CURRENT | MCL_FUTURE) == -1) { fprintf(stderr, "mlockall: %s\n", strerror(errno)); return 1; }
    if (cpu >= 0 && ThreadCtl(_NTO_TCTL_RUNMASK, (void *)(uintptr_t)(1u << cpu)) == -1) { fprintf(stderr, "runmask: %s\n", strerror(errno)); return 1; }
    struct sched_param sp = { .sched_priority = prio };
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp)) { fprintf(stderr, "SCHED_FIFO %d refused\n", prio); return 1; }
    struct _clockperiod cp = { 0, 0 }; ClockPeriod(CLOCK_REALTIME, NULL, &cp, 0);
    const int64_t iv_ns = interval_us * 1000LL, ev_ns = (int64_t)(ev_us * 1000), dur_ns = dur_s * 1000000000LL;
    const char *how = "";
    int64_t t_start_c = (int64_t)ClockCycles();

    if (!strcmp(mode, "ns")) {
        uint64_t tol = 1, old = 0;
        if (procmgr_timer_tolerance(0, &tol, &old) == -1) { fprintf(stderr, "procmgr_timer_tolerance: %s\n", strerror(errno)); return 1; }

        how = "clock_nanosleep CLOCK_MONOTONIC TIMER_ABSTIME|TIMER_PRECISE, TimerTimeout TIMER_TOLERANCE 1 ns before each sleep";
        int64_t t0 = mono_ns(), next = t0 + iv_ns, c0 = (int64_t)ClockCycles() - ns2c(t0);
        while (next - t0 < dur_ns) {
            struct timespec ts = { next / 1000000000LL, next % 1000000000LL };
            /* the thread tolerance applies to its next blocking timeout only, so set it before each sleep;
             * without it the sleep ends on the next 1 ms tick (measured: avg 854 us at 250 us) */
            if (TimerTimeout(CLOCK_MONOTONIC, TIMER_TOLERANCE, NULL, &tol, NULL) == -1) { fprintf(stderr, "TimerTimeout TIMER_TOLERANCE: %s\n", strerror(errno)); return 1; }
            int r = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME | TIMER_PRECISE, &ts, NULL);
            if (r && r != EINTR) { fprintf(stderr, "clock_nanosleep: %s\n", strerror(r)); return 1; }
            int64_t now = c2ns((int64_t)ClockCycles() - c0);   /* the counter, in the monotonic clock's frame */
            add(now - next, next - t0, ev_ns, iv_ns);
            next += iv_ns;
            while (next < now) next += iv_ns;                     /* overrun: next period after now, as cyclictest */
        }
    } else if (!strcmp(mode, "pulse")) {
        how = "timer_create CLOCK_MONOTONIC, TIMER_TOLERANCE 1 ns, periodic, SIGEV_PULSE at the thread priority, MsgReceivePulse (the plant's method)";
        int chid = ChannelCreate(_NTO_CHF_PRIVATE), coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
        struct sigevent sev; SIGEV_PULSE_INIT(&sev, coid, prio, _PULSE_CODE_MINAVAIL, 0);
        timer_t tid; if (timer_create(CLOCK_MONOTONIC, &sev, &tid) == -1) { perror("timer_create"); return 1; }
        struct itimerspec tol; memset(&tol, 0, sizeof tol); tol.it_value.tv_nsec = 1;
        if (timer_settime(tid, TIMER_TOLERANCE, &tol, NULL) == -1) { perror("TIMER_TOLERANCE"); return 1; }
        struct itimerspec it = { .it_value = { 0, iv_ns }, .it_interval = { 0, iv_ns } };
        int64_t c0 = (int64_t)ClockCycles();
        if (timer_settime(tid, 0, &it, NULL) == -1) { perror("timer_settime"); return 1; }
        int64_t k = 1;
        for (;;) {
            struct _pulse pl;
            if (MsgReceivePulse(chid, &pl, sizeof pl, NULL) == -1) continue;
            int64_t now = c2ns((int64_t)ClockCycles() - c0);
            if (now < k * iv_ns) continue;                         /* a queued pulse for a period already counted */
            add(now - k * iv_ns, k * iv_ns, ev_ns, iv_ns);
            while ((k + 1) * iv_ns <= now) k++;                    /* overrun: count the latest due period only */
            k++;
            if (k * iv_ns >= dur_ns) break;
        }
        timer_delete(tid);
    } else if (!strcmp(mode, "spin")) {
        how = irqoff ? "spin on ClockCycles, interrupts disabled in 1 ms windows (InterruptDisable)" : "spin on ClockCycles, interrupts enabled";
        if (irqoff && ThreadCtl(_NTO_TCTL_IO, 0) == -1) { perror("ThreadCtl IO"); return 1; }
        int64_t gap_c = ns2c((int64_t)(gap_us * 1000)), win_c = ns2c(1000000), end_c = t_start_c + ns2c(dur_ns);
        int64_t prev = (int64_t)ClockCycles();
        uint64_t windows = 0;
        while (prev < end_c) {
            int64_t wend = prev + win_c;
            if (irqoff) InterruptDisable();
            for (;;) {
                int64_t now = (int64_t)ClockCycles();
                int64_t d = now - prev;
                if (d > gap_c) add(c2ns(d), c2ns(prev - t_start_c), ev_ns, iv_ns);
                prev = now;
                if (now >= wend) break;
            }
            if (irqoff) InterruptEnable();
            windows++;
            prev = (int64_t)ClockCycles();   /* time with interrupts enabled between windows is not counted */
        }
        fprintf(stderr, "windows %" PRIu64 "\n", windows);
    } else { fprintf(stderr, "unknown mode %s\n", mode); return 2; }

    double run_s = c2ns((int64_t)ClockCycles() - t_start_c) / 1e9;
    printf("{\"tool\":\"gt-cyclic\",\"mode\":\"%s\",\"method\":\"%s\",\"prio\":%d,\"cpu\":%d,\"interval_us\":%ld,\"duration_s\":%ld,\"run_s\":%.1f,\"mlockall\":%d,",
           mode, how, prio, cpu, interval_us, dur_s, run_s, lockmem);
    printf("\"clock_period_ns\":%lu,\"cycles_per_sec\":%" PRIu64 ",", (unsigned long)cp.nsec, cps);
    if (!strcmp(mode, "spin")) printf("\"gap_threshold_us\":%.1f,\"irq_off_windows\":%d,", gap_us, irqoff);
    printf("\"n\":%" PRIu64 ",\"min_us\":%.1f,\"avg_us\":%.1f,\"p50_us\":%.0f,\"p99_us\":%.0f,\"p999_us\":%.0f,\"max_us\":%.1f,\"max_at_ms\":%.1f,",
           n, n ? minl / 1e3 : 0, n ? suml / n / 1e3 : 0, n ? pct(50) : 0, n ? pct(99) : 0, n ? pct(99.9) : 0, maxl / 1e3, max_t_ms);
    printf("\"over_interval\":%" PRIu64 ",\"over_100us\":%" PRIu64 ",\"events_over_us\":%.1f,\"events_n\":%" PRIu64 ",\"events\":[", over_interval, over_100, ev_us, nev_all);
    for (int i = 0; i < nev; i++) printf("%s[%.3f,%.1f]", i ? "," : "", ev[i].t_ms, ev[i].us);
    printf("],\"hist_us\":{");
    int first = 1;
    for (int b = 0; b <= HBINS; b++) if (hist[b]) { printf("%s\"%d%s\":%" PRIu64, first ? "" : ",", b, b == HBINS ? "+" : "", hist[b]); first = 0; }
    printf("}}\n");
    return 0;
}
