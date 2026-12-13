/* GridTrip Linux build: client side of the resource manager sockets, see gt_rm_client.h. */
#include "gt_rm_client.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>

void gt_rmc_path(const char *node, char *out, size_t cap)
{
    const char *base = strrchr(node, '/');
    snprintf(out, cap, "/run/gridtrip/%s", base ? base + 1 : node);
}

static int conn(const char *node)
{
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    gt_rmc_path(node, sa.sun_path, sizeof sa.sun_path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) == -1) { close(fd); return -1; }
    return fd;
}

static int send_all(int fd, const char *b, size_t n)
{
    while (n) {
        ssize_t w = send(fd, b, n, MSG_NOSIGNAL);
        if (w <= 0) { if (w < 0 && errno == EINTR) continue; return -1; }
        b += w; n -= (size_t)w;
    }
    return 0;
}

int gt_rmc_open_read(const char *node)
{
    int fd = conn(node);
    if (fd < 0) return -1;
    if (send_all(fd, "R", 1) || shutdown(fd, SHUT_WR)) { close(fd); return -1; }
    return fd;
}

int gt_rmc_read(const char *node, char *buf, size_t cap)
{
    int fd = gt_rmc_open_read(node);
    if (fd < 0) return -1;
    size_t n = 0;
    for (;;) {
        if (n + 1 >= cap) break;
        ssize_t g = recv(fd, buf + n, cap - 1 - n, 0);
        if (g < 0 && errno == EINTR) continue;
        if (g <= 0) break;
        n += (size_t)g;
    }
    close(fd);
    buf[n] = 0;
    return (int)n;
}

int gt_rmc_write(const char *node, const char *lines)
{
    int fd = conn(node);
    if (fd < 0) return -1;
    if (send_all(fd, "W", 1) || send_all(fd, lines, strlen(lines)) || shutdown(fd, SHUT_WR)) { close(fd); return -1; }
    char rep[32];
    size_t n = 0;
    for (;;) {
        ssize_t g = recv(fd, rep + n, sizeof rep - 1 - n, 0);
        if (g < 0 && errno == EINTR) continue;
        if (g <= 0) break;
        n += (size_t)g;
        if (n >= sizeof rep - 1) break;
    }
    close(fd);
    rep[n] = 0;
    if (n == 0) return -1;
    return atoi(rep);
}
