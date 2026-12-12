/*
 * gt-failover: kills a relay with SIGKILL and times the standby's takeover.
 *
 *   gt-failover [-d delay_ms] [-w node] <pid>
 *
 * Waits delay_ms, reads CLOCK_MONOTONIC, sends SIGKILL to <pid>, then (with
 * -w) reads the standby's node (for example /dev/gridtrip/relay-b) every
 * millisecond until its redundancy.last_takeover was detected after the kill,
 * and prints one JSON line:
 *
 *   {"pid":..,"kill_mono_ns":..,"kill_rc":0,"detect_mono_ns":..,"goose_mono_ns":..,
 *    "kill_to_detect_us":..,"kill_to_goose_us":..,"reason":"peer_died"}
 *
 * CLOCK_MONOTONIC is one clock for every process on the target, so the
 * standby's own time stamps and this kill time compare directly.
 */
#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static int read_node(const char *path, char *buf, size_t cap)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    size_t n = fread(buf, 1, cap - 1, f);
    fclose(f);
    buf[n] = 0;
    return (int)n;
}

static int64_t jint(const char *from, const char *key)
{
    char k[64];
    snprintf(k, sizeof k, "\"%s\":", key);
    const char *p = strstr(from, k);
    return p ? strtoll(p + strlen(k), NULL, 10) : INT64_MIN;
}

int main(int argc, char **argv)
{
    int delay_ms = 0, c;
    const char *node = NULL;
    while ((c = getopt(argc, argv, "d:w:")) != -1) {
        if (c == 'd') delay_ms = atoi(optarg);
        else if (c == 'w') node = optarg;
        else { fprintf(stderr, "usage: gt-failover [-d delay_ms] [-w node] <pid>\n"); return 2; }
    }
    if (optind >= argc) { fprintf(stderr, "usage: gt-failover [-d delay_ms] [-w node] <pid>\n"); return 2; }
    pid_t pid = (pid_t)atoi(argv[optind]);
    if (delay_ms > 0) usleep((useconds_t)delay_ms * 1000);
    int64_t t_kill = mono_ns();
    int rc = kill(pid, SIGKILL);
    int err = errno;
    printf("{\"pid\":%d,\"kill_mono_ns\":%" PRId64 ",\"kill_rc\":%d", (int)pid, t_kill, rc == 0 ? 0 : err);
    if (rc == 0 && node) {
        static char buf[16384];
        int64_t det = -1, goose = -1;
        char reason[32] = "";
        while (mono_ns() - t_kill < 3000000000LL) {
            if (read_node(node, buf, sizeof buf) > 0) {
                const char *lt = strstr(buf, "\"last_takeover\":{");
                if (lt) {
                    int64_t d = jint(lt, "detect_mono_ns");
                    if (d != INT64_MIN && d >= t_kill) {
                        det = d; goose = jint(lt, "goose_mono_ns");
                        const char *r = strstr(lt, "\"reason\":\"");
                        if (r) sscanf(r + 10, "%31[^\"]", reason);
                        break;
                    }
                }
            }
            usleep(1000);
        }
        printf(",\"detect_mono_ns\":%" PRId64 ",\"goose_mono_ns\":%" PRId64, det, goose);
        if (det >= 0) printf(",\"kill_to_detect_us\":%.1f", (det - t_kill) / 1000.0);
        if (goose >= 0) printf(",\"kill_to_goose_us\":%.1f", (goose - t_kill) / 1000.0);
        printf(",\"reason\":\"%s\"", reason);
    }
    printf("}\n");
    return rc == 0 ? 0 : 1;
}
