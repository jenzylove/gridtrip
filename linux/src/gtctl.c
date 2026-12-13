/*
 * gtctl: the Linux build's stand in for `cat /dev/gridtrip/<node>` and
 * `echo '<command>' > /dev/gridtrip/<node>` on QNX.
 *
 *   gtctl <node>              print the node's JSON (a stream node: follow it, like cat on QNX)
 *   gtctl <node> '<command>'  write one command line; exit status 1 and the
 *                             errno text on stderr if it is refused, as echo > would
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>

#include "gt_rm_client.h"

int main(int argc, char **argv)
{
    if (argc < 2 || argc > 3) { fprintf(stderr, "usage: gtctl <node> ['command']\n"); return 2; }
    if (argc == 3) {
        char line[1100];
        snprintf(line, sizeof line, "%s\n", argv[2]);
        int r = gt_rmc_write(argv[1], line);
        if (r < 0) { fprintf(stderr, "gtctl: /run/gridtrip/%s could not be reached\n", argv[1]); return 1; }
        if (r) { fprintf(stderr, "gtctl: write error: %s\n", strerror(r)); return 1; }
        return 0;
    }
    int fd = gt_rmc_open_read(argv[1]);
    if (fd < 0) { fprintf(stderr, "gtctl: /run/gridtrip/%s could not be reached\n", argv[1]); return 1; }
    char buf[8192];
    for (;;) {
        ssize_t g = recv(fd, buf, sizeof buf, 0);
        if (g < 0 && errno == EINTR) continue;
        if (g <= 0) break;
        if (fwrite(buf, 1, (size_t)g, stdout) != (size_t)g) break;
        fflush(stdout);
    }
    close(fd);
    return 0;
}
