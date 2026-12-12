/*
 * gt-keep: a minimal process supervisor. Starts a program, and when it
 * exits or is killed, starts it again after a short delay. SIGTERM stops
 * the program (SIGTERM, so it shuts down cleanly) and then gt-keep.
 *
 *   gt-keep [-d restart_delay_ms] -- program [args...]
 *
 * Used to restart a killed gt-relay of a hot standby pair: the restarted
 * relay finds its peer active and rejoins as the standby (gt_relay_peer.h).
 */
#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>

extern char **environ;
static volatile sig_atomic_t stop;
static pid_t child = -1;

static void on_term(int s) { (void)s; stop = 1; if (child > 0) kill(child, SIGTERM); }

static double mono_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
    int delay_ms = 200, c;
    while ((c = getopt(argc, argv, "d:")) != -1) {
        if (c == 'd') delay_ms = atoi(optarg);
        else { fprintf(stderr, "usage: gt-keep [-d restart_delay_ms] -- program [args...]\n"); return 2; }
    }
    if (optind >= argc) { fprintf(stderr, "usage: gt-keep [-d restart_delay_ms] -- program [args...]\n"); return 2; }
    char **cmd = argv + optind;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    setvbuf(stdout, NULL, _IOLBF, 0);
    unsigned starts = 0;
    while (!stop) {
        pid_t pid;
        int r = posix_spawn(&pid, cmd[0], NULL, NULL, cmd, environ);
        if (r) { printf("gt-keep: %s could not start: %s\n", cmd[0], strerror(r)); sleep(1); continue; }
        child = pid;
        starts++;
        double t0 = mono_s();
        printf("gt-keep: started %s, pid %d (start %u)\n", cmd[0], (int)pid, starts);
        int st;
        while (waitpid(pid, &st, 0) == -1 && errno == EINTR) {}
        child = -1;
        double up = mono_s() - t0;
        if (WIFSIGNALED(st)) printf("gt-keep: pid %d killed by signal %d after %.1f s\n", (int)pid, WTERMSIG(st), up);
        else printf("gt-keep: pid %d exited with %d after %.1f s\n", (int)pid, WEXITSTATUS(st), up);
        if (stop) break;
        usleep((useconds_t)delay_ms * 1000);
    }
    printf("gt-keep: stopped\n");
    return 0;
}
