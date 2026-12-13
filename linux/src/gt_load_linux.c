/* Linux build of tools/gt_load.c: the runmask is sched_setaffinity(), nothing else changed.
 *
 * gt-load: a CPU load with a known shape, for the standby false takeover runs
 * (docs/notes/hardware.md, run 10). One thread at SCHED_FIFO priority -p,
 * pinned to CPU -c, busy for each length in -b (ms, cycled) once every -P ms,
 * asleep for the rest of the period. Ends by itself after -t seconds.
 *
 *   gt-load -p 63 -c 3 -b 2,5,10,20,30 -P 100 -t 300
 *
 * Build: qcc -Vgcc_ntoaarch64le -O2 -o gt-load tools/gt_load.c
 * Prints one line at the end: bursts done and the longest burst actually spun. */
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static uint64_t ns_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

int main(int argc, char **argv)
{
    int prio = 10, cpu = -1, period_ms = 100, secs = 60, nb = 0;
    int bursts[32];
    char list[256] = "10";
    int o;
    while ((o = getopt(argc, argv, "p:c:b:P:t:")) != -1) {
        switch (o) {
        case 'p': prio = atoi(optarg); break;
        case 'c': cpu = atoi(optarg); break;
        case 'b': snprintf(list, sizeof list, "%s", optarg); break;
        case 'P': period_ms = atoi(optarg); break;
        case 't': secs = atoi(optarg); break;
        default:
            fprintf(stderr, "usage: gt-load -p prio -c cpu -b ms,ms,.. -P period_ms -t seconds\n");
            return 2;
        }
    }
    char shown[256];
    snprintf(shown, sizeof shown, "%s", list);
    for (char *s = strtok(list, ","); s && nb < 32; s = strtok(NULL, ",")) bursts[nb++] = atoi(s);
    if (cpu >= 0) {
        cpu_set_t cs;
        CPU_ZERO(&cs);
        CPU_SET(cpu, &cs);
        if (sched_setaffinity(0, sizeof cs, &cs) == -1) { perror("affinity"); return 1; }
    }
    struct sched_param sp = { .sched_priority = prio };
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != 0) { fprintf(stderr, "priority %d refused\n", prio); return 1; }

    uint64_t start = ns_now(), end = start + (uint64_t)secs * 1000000000ull, next = start;
    unsigned long n = 0;
    uint64_t longest = 0;
    while (ns_now() < end) {
        uint64_t b = (uint64_t)bursts[n % (unsigned long)nb] * 1000000ull, t0 = ns_now();
        while (ns_now() - t0 < b) { }              /* spin */
        uint64_t spun = ns_now() - t0;
        if (spun > longest) longest = spun;
        n++;
        next += (uint64_t)period_ms * 1000000ull;
        uint64_t now = ns_now();
        if (next > now) {
            struct timespec ts = { (time_t)((next - now) / 1000000000ull), (long)((next - now) % 1000000000ull) };
            while (nanosleep(&ts, &ts) == -1 && errno == EINTR) { }
        } else next = now;
    }
    printf("gt-load: priority %d, cpu %d, %lu bursts of %s ms every %d ms, longest %.1f ms\n",
           prio, cpu, n, shown, period_ms, longest / 1e6);
    return 0;
}
