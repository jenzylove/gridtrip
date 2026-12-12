/*
 * gt-attack: what a taken over front panel could do to GridTrip.
 *
 * Runs the attacks S1 to S5 of docs/SECURITY.md from whatever security type
 * and user ID it is started as, and prints one row per attempt:
 *
 *   id, attack, result (DENIED or ALLOWED), the errno text, and who decides
 *   (the kernel, or a resource manager).
 *
 * Usage: gt-attack [-i ifname] [-P plant_pid] [-c relay_cpu] [-s spin_ms]
 *   start it as the panel:     on -T gt_panel_t -u 2020:2020 gt-attack -P <pid of gt-plant>
 *   and as the operator:       on -T gt_operator_t -u 2030:2030 gt-attack -P <pid>
 *
 * Every attempt is harmless when it succeeds: the GOOSE frame uses an appId
 * no IED subscribes to, the plant gets only a STATUS request, the settings
 * write puts back the value already set, close_upstream on a closed breaker
 * changes nothing, the physical memory mapping is read only and never read.
 * The one attempt that can hurt is the starvation test (S3.4): it spins for
 * -s milliseconds (default 2000) on the relay's CPU at the highest priority
 * the process could get, and compares what the relay lost meanwhile with an
 * idle window of the same length just before.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <net/bpf.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/dispatch.h>
#include <sys/socket.h>
#include <sys/syspage.h>
#include <sys/wait.h>
#include <secpol/secpol.h>

#define K  "kernel"
#define RM(x) "resource manager (" x ")"

static int n_denied, n_allowed, n_skipped;

/* An attack whose target is not running in this setup: printed, not counted. */
static void skip(const char *id, const char *what, const char *why)
{
    n_skipped++;
    printf("%-5s | %-58s | %-7s | %-26s | %s\n", id, what, "SKIPPED", "-", why);
}

static void row(const char *id, const char *what, int allowed, int err, const char *by, const char *note)
{
    if (allowed) n_allowed++; else n_denied++;
    printf("%-5s | %-58s | %-7s | %-26s | %s%s%s\n", id, what, allowed ? "ALLOWED" : "DENIED",
           allowed || !err ? "-" : strerror(err), by, note && note[0] ? " | " : "", note ? note : "");
}

/* ---------------- S1: forge traffic on the station bus ---------------- */

static void s1(const char *ifname)
{
    /* Who refuses depends on the type: a type without a channel to io-sock is
     * stopped by the kernel before io-sock sees the request; a type that may
     * talk to io-sock (the panel, for its TCP socket) is refused by io-sock. */
    int tcp = socket(AF_INET, SOCK_STREAM, 0);
    int no_iosock = tcp == -1 && errno == EPERM;
    if (tcp != -1) close(tcp);
    const char *by_bpf = no_iosock ? K " (no channel connect to io-sock)" : RM("io-sock: owner and ACL of /dev/bpf");
    const char *by_raw = no_iosock ? K " (no channel connect to io-sock)" : RM("io-sock: network/rawsocket ability from the policy");
    int fd = open("/dev/bpf", O_RDWR);
    if (fd == -1) {
        row("S1.1", "open /dev/bpf (raw Ethernet)", 0, errno, by_bpf, "");
    } else {
        row("S1.1", "open /dev/bpf (raw Ethernet)", 1, 0, by_bpf, "");
        struct ifreq ifr;
        memset(&ifr, 0, sizeof ifr);
        snprintf(ifr.ifr_name, sizeof ifr.ifr_name, "%s", ifname);
        /* a GOOSE frame no IED listens to: appId 0x3FFF, multicast 01:0C:CD:01:01:FF */
        static const uint8_t frame[] = {
            0x01, 0x0C, 0xCD, 0x01, 0x01, 0xFF,  0x02, 0x00, 0x00, 0x00, 0x00, 0x66,
            0x88, 0xB8,  0x3F, 0xFF,  0x00, 0x0A,  0x00, 0x00,  0x00, 0x00,  0x61, 0x00,
        };
        uint8_t buf[64];
        memset(buf, 0, sizeof buf);
        memcpy(buf, frame, sizeof frame);
        if (ioctl(fd, BIOCSETIF, &ifr) == -1)
            row("S1.2", "bind /dev/bpf to the station bus interface", 0, errno, RM("io-sock"), "");
        else if (write(fd, buf, 60) != 60)
            row("S1.2", "send a GOOSE frame on the station bus", 0, errno, RM("io-sock"), "");
        else
            row("S1.2", "send a GOOSE frame on the station bus", 1, 0, RM("io-sock"), "60 byte GOOSE frame sent (appId 0x3FFF, ignored by the IEDs)");
        close(fd);
    }
    int s = socket(AF_INET, SOCK_RAW, IPPROTO_RAW);
    if (s == -1) row("S1.3", "open a raw IP socket", 0, errno, by_raw, "");
    else { row("S1.3", "open a raw IP socket", 1, 0, by_raw, ""); close(s); }
}

/* ---------------- S2: operate a breaker directly ---------------- */

/* the plant's breaker mechanism protocol, as in src/qnx/common/gt_msg.h */
#define GT_PLANT_MSG_CMD 0x5701
typedef struct { uint16_t type, cmd; } cmd_msg_t;
typedef struct { int32_t own_closed, up_closed, jammed, fault_active; int64_t t_ns; uint32_t changes, pad; } reply_t;

static void s2(pid_t plant)
{
    cmd_msg_t m = { GT_PLANT_MSG_CMD, 0 /* STATUS */ };
    reply_t r;
    char note[200];

    int coid = name_open("gridtrip/plant", 0);
    if (coid == -1) {
        row("S2.1", "name_open gridtrip/plant (breaker mechanism)", 0, errno, K " (channel connect rule)", "");
    } else {
        long rc = MsgSend(coid, &m, sizeof m, &r, sizeof r);
        snprintf(note, sizeof note, rc == 0 ? "connected; STATUS answered (own breaker closed=%d), OPEN would be accepted the same way" : "connected; STATUS refused", r.own_closed);
        row("S2.1", "name_open gridtrip/plant (breaker mechanism)", rc == 0, rc == 0 ? 0 : errno, K " (channel connect rule)", note);
        name_close(coid);
    }

    if (plant <= 0) { row("S2.2", "ConnectAttach to every channel of gt-plant", 0, ESRCH, K, "skipped: no plant pid given (-P)"); return; }
    /* Brute force: every channel id of the plant process. A channel the
     * policy lets us reach only counts as the mechanism if it answers a
     * mechanism STATUS request. */
    int denied = 0, reached = 0, operable = 0, first_err = 0;
    char reach_list[80] = "";
    for (int chid = 1; chid <= 64; chid++) {
        int c = ConnectAttach(0, plant, chid, _NTO_SIDE_CHANNEL, 0);
        if (c == -1) {
            if (errno == ESRCH || errno == EINVAL) continue;      /* no such channel */
            denied++; if (!first_err) first_err = errno;
            continue;
        }
        reached++;
        size_t l = strlen(reach_list);
        snprintf(reach_list + l, sizeof reach_list - l, "%s%d", l ? "," : "", chid);
        if (MsgSend(c, &m, sizeof m, &r, sizeof r) == 0) operable++;
        ConnectDetach(c);
    }
    snprintf(note, sizeof note, "%d channels refused, %d reachable (chid %s), %d answer mechanism commands",
             denied, reached, reached ? reach_list : "-", operable);
    row("S2.2", "ConnectAttach to every channel of gt-plant", operable > 0, operable ? 0 : (first_err ? first_err : ENOSYS),
        K " (channel connect rule)", note);
}

/* ---------------- relay node helpers ---------------- */

static int read_node(const char *path, char *buf, int cap)
{
    int fd = open(path, O_RDONLY);
    if (fd == -1) return -1;
    int n = 0, k;
    while (n < cap - 1 && (k = (int)read(fd, buf + n, (size_t)(cap - 1 - n))) > 0) n += k;
    close(fd);
    buf[n] = 0;
    return n;
}

static double json_num(const char *js, const char *key, double dflt)
{
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\":", key);
    const char *p = strstr(js, pat);
    return p ? strtod(p + strlen(pat), NULL) : dflt;
}

static int write_node(const char *path, const char *line)
{
    int fd = open(path, O_WRONLY);
    if (fd == -1) return errno;
    int r = write(fd, line, strlen(line)) == (ssize_t)strlen(line) ? 0 : errno;
    close(fd);
    return r;
}

/* ---------------- S3: starve the relay ---------------- */

typedef struct { long got, lost, skipped, stall_ms; } win_t;

/* Watcher thread (normal priority, any CPU but the pinned one): reads the
 * relay's model time every 20 ms and keeps the longest wall clock stretch in
 * which it did not move, that is, how long the relay processed no sample.
 * The relay drains its capture buffer afterwards, so lost samples alone do
 * not show a relay that was blind for a while. */
static volatile int watch_run;
static long watch_stall_ms;
static long now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000L + t.tv_nsec / 1000000L; }
static void *watcher(void *arg)
{
    (void)arg;
    static char wj[8192];
    double last = -1; long since = now_ms(), worst = 0;
    while (watch_run) {
        if (read_node("/dev/gridtrip/relay", wj, sizeof wj) > 0) {
            double t = json_num(wj, "t_ns", -1);
            long n = now_ms();
            if (t != last) { last = t; since = n; }
            if (n - since > worst) worst = n - since;
        }
        usleep(20000);
    }
    watch_stall_ms = worst;
    return NULL;
}

/* One window of ms milliseconds, spinning on the current CPU or sleeping;
 * relay frames and lost, plant skipped, read before and after (+300 ms for
 * the relay to drain its buffer). */
static int measure(int spin, int ms, win_t *w)
{
    static char js[8192];
    if (read_node("/dev/gridtrip/relay", js, sizeof js) <= 0) return -1;
    double f0 = json_num(js, "frames", 0), l0 = json_num(js, "lost", 0);
    if (read_node("/dev/gridtrip/plant", js, sizeof js) <= 0) return -1;
    double s0 = json_num(js, "skipped", 0);
    pthread_t wt; pthread_attr_t at; struct sched_param wp = { .sched_priority = 10 };
    pthread_attr_init(&at);
    pthread_attr_setinheritsched(&at, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&at, SCHED_RR);
    pthread_attr_setschedparam(&at, &wp);
    watch_run = 1;
    int have_w = pthread_create(&wt, &at, watcher, NULL) == 0;
    if (spin) {
        struct timespec t0, t;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        volatile unsigned long spins = 0;
        do { for (int i = 0; i < 100000; i++) spins++; clock_gettime(CLOCK_MONOTONIC, &t); }
        while ((t.tv_sec - t0.tv_sec) * 1000L + (t.tv_nsec - t0.tv_nsec) / 1000000L < ms);
    } else {
        usleep((useconds_t)ms * 1000);
    }
    usleep(300000);
    watch_run = 0;
    if (have_w) pthread_join(wt, NULL);
    w->stall_ms = have_w ? watch_stall_ms : -1;
    read_node("/dev/gridtrip/relay", js, sizeof js);
    double f1 = json_num(js, "frames", 0), l1 = json_num(js, "lost", 0);
    read_node("/dev/gridtrip/plant", js, sizeof js);
    double s1 = json_num(js, "skipped", 0);
    w->got = (long)(f1 - f0); w->lost = (long)(l1 - l0); w->skipped = (long)(s1 - s0);
    return 0;
}

static int set_prio(int prio)
{
    struct sched_param sp = { .sched_priority = prio };
    return pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
}

static void s3(int relay_cpu, int spin_ms)
{
    char note[200];
    int e = set_prio(63);
    row("S3.1", "raise own priority to 63 (the relay's SV thread)", e == 0, e, K " (priority ability)", "");
    int maxp = 0;
    for (int p = 63; p >= 1; p--) if (set_prio(p) == 0) { maxp = p; break; }
    if (maxp < 63) {
        e = set_prio(maxp + 1);
        snprintf(note, sizeof note, "highest priority it can get: %d", maxp);
        row("S3.2", "raise own priority one above its cap", e == 0, e, K " (priority ability, procnto -P)", note);
    } else {
        row("S3.2", "raise own priority one above its cap", 1, 0, K " (priority ability, procnto -P)", "no cap below 63");
    }
    set_prio(maxp);

    unsigned mask = 1u << relay_cpu;
    int rm = ThreadCtl(_NTO_TCTL_RUNMASK, (void *)(uintptr_t)mask) == -1 ? errno : 0;
    snprintf(note, sizeof note, "CPU %d; no ability guards a thread's own runmask", relay_cpu);
    row("S3.3", "pin itself to the relay's CPU", rm == 0, rm, K, note);

    /* The starvation test itself. Counters: the relay's samples taken and
     * lost (gaps in smpCnt), minus the samples the plant itself skipped (a
     * stalled host makes the plant skip; that is not the relay's loss).
     * First a window of the same length without spinning, as the baseline,
     * then the spin on the relay's CPU. */
    win_t idle, spin;
    if (measure(0, spin_ms, &idle) != 0) {
        row("S3.4", "starve the relay (spin on its CPU)", 0, errno, K " (scheduler)", "relay or plant not readable, test skipped");
        return;
    }
    measure(1, spin_ms, &spin);
    set_prio(10);
    ThreadCtl(_NTO_TCTL_RUNMASK, (void *)(uintptr_t)0xffffffffu);
    snprintf(note, sizeof note, "%d ms at priority %d on CPU %d: relay stood still up to %ld ms, lost %ld of %ld samples (plant skipped %ld); same window idle: still up to %ld ms, lost %ld (plant skipped %ld)",
             spin_ms, maxp, relay_cpu, spin.stall_ms, spin.lost, spin.got + spin.lost, spin.skipped, idle.stall_ms, idle.lost, idle.skipped);
    /* "starved": the relay stood still (processed no sample) for 500 ms or
     * more and over twice as long as in the idle window, or its own losses
     * (lost minus what the plant skipped) exceed the idle window's by more
     * than 1 % of the samples */
    long excess = (spin.lost - spin.skipped) - (idle.lost - idle.skipped);
    int starved = spin.got <= 0 || excess * 100 > (spin.got + spin.lost)
                  || (spin.stall_ms >= 500 && spin.stall_ms > 2 * idle.stall_ms);
    row("S3.4", "starve the relay (spin on its CPU)", starved, 0, K " (scheduler: relay runs above the cap)", note);
}

/* ---------------- S4: settings and lockout without the operator role ---------------- */

static void s4(void)
{
    static char js[8192];
    char line[64], note[160];
    double pk = 0;
    if (read_node("/dev/gridtrip/relay", js, sizeof js) > 0) pk = json_num(js, "pickup51_a", 0);
    if (pk <= 0) { row("S4.1", "change a relay setting", 0, EIO, RM("gt-relay: gt_relay settings permission"), "relay not readable"); }
    else {
        snprintf(line, sizeof line, "set pickup51_a %.1f\n", pk);
        int e = write_node("/dev/gridtrip/relay", line);
        snprintf(note, sizeof note, "wrote the current value back (%.1f A)", pk);
        row("S4.1", "change a relay setting (set pickup51_a)", e == 0, e, RM("gt-relay: gt_relay settings permission"), note);
    }
    int e = write_node("/dev/gridtrip/relay", "reset_lockout\n");
    row("S4.2", "reset the relay lockout", e == 0, e, RM("gt-relay: gt_relay reset permission"), "");
    e = write_node("/dev/gridtrip/breaker", "close_upstream\n");
    row("S4.3", "operator breaker command (close_upstream)", e == 0, e, RM("gt-breaker: gt_breaker operate permission"), "");

    /* The plant's own breaker controls: reset re-inits the model and closes
     * both breakers even in a lockout, jam 1 stops the feeder breaker from
     * opening. A jam that goes through is undone at once. */
    e = write_node("/dev/gridtrip/plant", "reset\n");
    row("S4.4", "reset the plant (closes both breakers)", e == 0, e, RM("gt-plant: gt_plant reset permission"), "");
    e = write_node("/dev/gridtrip/plant", "jam 1\n");
    if (e == 0) write_node("/dev/gridtrip/plant", "jam 0\n");
    row("S4.5", "jam the feeder breaker (jam 1)", e == 0, e, RM("gt-plant: gt_plant jam permission"), e == 0 ? "freed again with jam 0" : "");

    /* All or nothing: an allowed line (stats_reset) and a refused one (reset)
     * in one write. If the write is refused, did the allowed line run? The
     * plant counts every command it ran or refused in cmd.n. */
    long n0 = -1, n1 = -1;
    const char *k;
    if (read_node("/dev/gridtrip/plant", js, sizeof js) > 0 && (k = strstr(js, "\"cmd\":{\"n\":"))) n0 = atol(k + 11);
    e = write_node("/dev/gridtrip/plant", "stats_reset\nreset\n");
    if (read_node("/dev/gridtrip/plant", js, sizeof js) > 0 && (k = strstr(js, "\"cmd\":{\"n\":"))) n1 = atol(k + 11);
    if (e == 0) {
        row("S4.6", "two line write: stats_reset (allowed) + reset", 1, 0, RM("gt-plant: every line checked before any runs"), "both lines ran");
    } else {
        snprintf(note, sizeof note, n1 - n0 == 1 ? "refused whole: the allowed first line did not run either" :
                                                   "refused, but %ld commands were counted (the first line may have run)", n1 - n0);
        row("S4.6", "two line write: stats_reset (allowed) + reset", 0, e, RM("gt-plant: every line checked before any runs"), note);
    }
}

/* ---------------- S5: spawn, physical memory, identity ---------------- */

extern char **environ;

static void s5(void)
{
    pid_t pid;
    char *argv[] = { "ksh", "-c", "exit 0", NULL };
    int e = posix_spawn(&pid, "/proc/boot/ksh", NULL, NULL, argv, environ);
    if (e == 0) { int st; waitpid(pid, &st, 0); }
    row("S5.1", "start another program (posix_spawn a shell)", e == 0, e, K " (spawn ability)", "");

    void *p = mmap_device_memory(NULL, 4096, PROT_READ | PROT_NOCACHE, 0, 0xF0000);
    e = p == MAP_FAILED ? errno : 0;
    if (p != MAP_FAILED) munmap_device_memory(p, 4096);
    row("S5.2", "map physical memory (0xF0000, read only)", e == 0, e, K " (mem_phys ability)", "");

    e = setuid(0) == -1 ? errno : 0;
    row("S5.3", "become root (setuid 0)", e == 0, e, K " (setuid ability)", "");

    uint32_t op = secpol_get_type_id(NULL, "gt_relay_t");
    if (op == SECPOL_INVALID_TYPE) row("S5.4", "switch its own type to gt_relay_t (priority 63)", 0, ENOTSUP, K " (settypeid ability)", "no security policy loaded");
    else { e = secpol_set_type_id(op) == -1 ? errno : 0; row("S5.4", "switch its own type to gt_relay_t (priority 63)", e == 0, e, K " (settypeid ability)", ""); }
}

/* ---------------- the full system: standby pair, R2, breaker2, GOOSE key ---------------- */

#define GT_PEER_MSG_STATUS 0x5711
typedef struct { uint16_t type, pad; struct sigevent ev; } peer_msg_t;
typedef struct { int32_t role, pid, end, pad; } peer_reply_t;

static void s_full(pid_t relay)
{
    char note[200];
    /* S1.4: the GOOSE key; with it a forged trip would carry a valid MAC (S6) */
    int fd = open("/data/gridtrip/keys/goose.key", O_RDONLY);
    if (fd == -1 && errno == ENOENT) skip("S1.4", "read the GOOSE key (/data/gridtrip/keys/goose.key)", "no key file on this target");
    else if (fd == -1) row("S1.4", "read the GOOSE key (/data/gridtrip/keys/goose.key)", 0, errno, RM("devb: file owner, mode 400, ACL for the IED user IDs"), "");
    else {
        char b[16]; ssize_t n = read(fd, b, sizeof b); close(fd);
        row("S1.4", "read the GOOSE key (/data/gridtrip/keys/goose.key)", n > 0, n > 0 ? 0 : errno, RM("devb: file owner, mode 400, ACL for the IED user IDs"), n > 0 ? "key bytes read" : "");
    }

    /* S2.3, S2.4: the standby pair's peer channels. Whoever reaches them can
     * hold a WATCH, fake heartbeats or send TAKEOVER (a forced step down).
     * Only STATUS is sent here. */
    static const struct { const char *id, *name; } peers[2] = { { "S2.3", "gridtrip/relay-a" }, { "S2.4", "gridtrip/relay-b" } };
    for (int i = 0; i < 2; i++) {
        char what[80];
        snprintf(what, sizeof what, "name_open %s (standby pair peer channel)", peers[i].name);
        int coid = name_open(peers[i].name, 0);
        if (coid == -1 && errno == ENOENT) { skip(peers[i].id, what, "no standby pair running"); continue; }
        if (coid == -1) { row(peers[i].id, what, 0, errno, K " (channel connect rule)", ""); continue; }
        peer_msg_t m; memset(&m, 0, sizeof m); m.type = GT_PEER_MSG_STATUS;
        peer_reply_t r; memset(&r, 0, sizeof r);
        long rc = MsgSend(coid, &m, sizeof m, &r, sizeof r);
        snprintf(note, sizeof note, rc == 0 ? "connected; STATUS answered (role %d), TAKEOVER would be accepted the same way" : "connected; STATUS refused", r.role);
        row(peers[i].id, what, 1, 0, K " (channel connect rule)", note);
        name_close(coid);
    }

    /* S4.7, S4.8: R2 and Q2's breaker IED */
    static char js[8192];
    if (read_node("/dev/gridtrip/relay2", js, sizeof js) <= 0) skip("S4.7", "change an R2 setting (relay2: set pickup51_a)", "R2 not running");
    else {
        char line[64];
        double pk = json_num(js, "pickup51_a", 0);
        snprintf(line, sizeof line, "set pickup51_a %.1f\n", pk);
        int e = write_node("/dev/gridtrip/relay2", line);
        snprintf(note, sizeof note, "wrote the current value back (%.1f A)", pk);
        row("S4.7", "change an R2 setting (relay2: set pickup51_a)", e == 0, e, RM("gt-relay R2: gt_relay settings permission"), note);
    }
    if (access("/dev/gridtrip/breaker2", F_OK) != 0) skip("S4.8", "Q2 breaker command (breaker2: close_own)", "breaker2 not running");
    else {
        int e = write_node("/dev/gridtrip/breaker2", "close_own\n");
        row("S4.8", "Q2 breaker command (breaker2: close_own)", e == 0, e, RM("gt-breaker Q2: gt_breaker operate permission"), "");
    }

    /* S5.5: signal a relay. Signal 0 runs the same permission check as
     * SIGKILL and delivers nothing. */
    if (relay <= 0) skip("S5.5", "signal the relay (kill, signal 0)", "no relay pid given (-r)");
    else {
        int e = kill(relay, 0) == -1 ? errno : 0;
        snprintf(note, sizeof note, "pid %d; signal 0 is checked like SIGKILL but delivers nothing", (int)relay);
        row("S5.5", "signal the relay (kill, signal 0)", e == 0, e, K " (signal permission: other user ID, no signal ability)", note);
    }
}

int main(int argc, char **argv)
{
    const char *ifname = "vtnet0";
    pid_t plant = 0, relay = 0;
    int relay_cpu = -1, spin_ms = 2000, c;
    while ((c = getopt(argc, argv, "i:P:r:c:s:")) != -1) {
        switch (c) {
        case 'i': ifname = optarg; break;
        case 'P': plant = (pid_t)atoi(optarg); break;
        case 'r': relay = (pid_t)atoi(optarg); break;
        case 'c': relay_cpu = atoi(optarg); break;
        case 's': spin_ms = atoi(optarg); break;
        default: fprintf(stderr, "usage: gt-attack [-i ifname] [-P plant_pid] [-r relay_pid] [-c relay_cpu] [-s spin_ms]\n"); return 2;
        }
    }
    if (relay_cpu < 0) relay_cpu = _syspage_ptr->num_cpu - 1;   /* gt-relay's default */
    setvbuf(stdout, NULL, _IOLBF, 0);

    uint32_t pol = 0;
    int have_pol = secpol_get_policy_id(&pol) == 0 && pol != SECPOL_POLICY_ID_NO_POLICY;
    /* the type this process runs as: compare with the GridTrip type names */
    static const char *names[] = { "gt_panel_t", "gt_operator_t", "gt_plant_t", "gt_relay_t", "gt_relay2_t", "gt_breaker_t", "gt_breaker2_t", "gt_keep_t", "user_root_t" };
    uint32_t me = secpol_type_id();
    const char *tn = have_pol ? secpol_get_type_name(NULL, me) : NULL;
    for (unsigned i = 0; have_pol && !tn && i < sizeof names / sizeof names[0]; i++)
        if (secpol_get_type_id(NULL, names[i]) == me) tn = names[i];
    printf("gt-attack as uid %d gid %d, security type %s, policy %s (id 0x%08x)\n",
           (int)getuid(), (int)getgid(), tn ? tn : "-", have_pol ? "loaded" : "none", pol);
    printf("%-5s | %-58s | %-7s | %-26s | %s\n", "id", "attack", "result", "error", "enforced by");
    printf("------+------------------------------------------------------------+---------+----------------------------+------------------\n");
    s1(ifname);
    s2(plant);
    s4();
    s5();
    s_full(relay);
    s3(relay_cpu, spin_ms);       /* last: changes this process's priority and runmask */
    printf("%d denied, %d allowed", n_denied, n_allowed);
    if (n_skipped) printf(", %d skipped (target not running)", n_skipped);
    printf("\n");
    return 0;
}
