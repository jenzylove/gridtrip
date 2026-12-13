/*
 * GridTrip Linux build: src/qnx/common/gt_rm.h on Linux.
 *
 * A QNX resource manager path /dev/gridtrip/<name> becomes a Unix stream
 * socket /run/gridtrip/<name> (mode 0600, so only root can use it: the same
 * as the QNX image without a security policy, where writes need root).
 * One dispatch thread (the caller of gt_rm_run, as on QNX) serves every
 * socket with poll(), and also takes the pulses other threads send to
 * gt_rm_coid() (linux/compat/sys/neutrino.h).
 *
 * Wire format, used by gtctl and gt-failover (linux/src/gt_rm_client.c): the
 * client sends its request and shuts down its sending side.
 *   "R"                 node: the JSON snapshot, then the server closes.
 *                       stream: `backlog` lines back, then every new line as
 *                       it is pushed, until the client goes away.
 *   "W" + lines         node: one command per line, the same rules as the QNX
 *                       io_write (every line through the gate first, then
 *                       each line runs until one fails); the reply is
 *                       "<errno>\n" (0 for success), then the server closes.
 */
#include "gt_rm.h"
#include "gt_rt.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/neutrino.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#define MAX_NODES    4
#define SNAP_CAP     8192
#define WR_CAP       1024
#define RING_N       1024
#define LINE_MAX_    256
#define MAX_CLIENTS  64

typedef enum { K_NODE, K_STREAM } kind_t;

struct gt_rm_attr {
    kind_t kind;
    int lfd;
    char sock[108];
    gt_render_fn render;
    gt_cmd_fn cmd;
    gt_gate_fn gate;
    void *ctx;
    unsigned long n_cmd;
    int last_ok;
    char last_text[160], last_msg[160];
};

struct client {
    int fd;
    int node;
    int streaming;
    unsigned long long cursor;      /* stream: next line to send */
    char pend[LINE_MAX_ + 1];       /* stream: part of a line not yet sent */
    int pend_len, pend_off;
    char in[WR_CAP + 2];
    int in_len;
};

struct gt_rm {
    struct gt_rm_attr attrs[MAX_NODES];
    int nattr;
    int chid;
    int backlog;
    int stream_node;
    unsigned long long head;
    char ring[RING_N][LINE_MAX_];
    struct client cl[MAX_CLIENTS];
    int ncl;
    struct { gt_pulse_fn fn; void *ctx; int code; } pulses[8];
    int npulses;
};

static void sock_path(const char *dev, char *out, size_t cap)
{
    const char *base = strrchr(dev, '/');
    snprintf(out, cap, "/run/gridtrip/%s", base ? base + 1 : dev);
}

gt_rm_t *gt_rm_create(void)
{
    gt_rm_t *rm = calloc(1, sizeof *rm);
    if (!rm) return NULL;
    mkdir("/run/gridtrip", 0700);
    rm->chid = ChannelCreate(0);
    rm->stream_node = -1;
    if (rm->chid == -1) { GT_LOGE("rm channel: %s", strerror(errno)); free(rm); return NULL; }
    return rm;
}

static int attach(gt_rm_t *rm, const char *path, kind_t kind, gt_render_fn render, gt_cmd_fn cmd, void *ctx)
{
    if (rm->nattr >= MAX_NODES) return -1;
    int id = rm->nattr++;
    struct gt_rm_attr *a = &rm->attrs[id];
    memset(a, 0, sizeof *a);
    a->kind = kind; a->render = render; a->cmd = cmd; a->ctx = ctx; a->last_ok = 1;
    sock_path(path, a->sock, sizeof a->sock);
    a->lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", a->sock);
    unlink(a->sock);
    if (a->lfd == -1 || bind(a->lfd, (struct sockaddr *)&sa, sizeof sa) == -1 || listen(a->lfd, 16) == -1) {
        GT_LOGE("%s: %s", a->sock, strerror(errno));
        return -1;
    }
    chmod(a->sock, 0600);
    GT_LOGI("resource %s served at %s", path, a->sock);
    return id;
}

int gt_rm_add_node(gt_rm_t *rm, const char *path, gt_render_fn render, gt_cmd_fn cmd, void *ctx)
{
    return attach(rm, path, K_NODE, render, cmd, ctx);
}

int gt_rm_add_stream(gt_rm_t *rm, const char *path, int backlog)
{
    int id = attach(rm, path, K_STREAM, NULL, NULL, NULL);
    if (id >= 0) { rm->backlog = backlog; rm->stream_node = id; }
    return id;
}

void gt_rm_set_gate(gt_rm_t *rm, int node, gt_gate_fn gate) { if (node >= 0 && node < rm->nattr) rm->attrs[node].gate = gate; }

int gt_rm_pulse_attach(gt_rm_t *rm, gt_pulse_fn fn, void *ctx)
{
    if (rm->npulses >= 8) return -1;
    int code = _PULSE_CODE_MINAVAIL + 10 + rm->npulses;
    rm->pulses[rm->npulses].fn = fn; rm->pulses[rm->npulses].ctx = ctx; rm->pulses[rm->npulses].code = code;
    rm->npulses++;
    return code;
}

int gt_rm_coid(gt_rm_t *rm) { return rm->chid; }
unsigned long long gt_rm_stream_seq(gt_rm_t *rm) { return rm->head; }

static void drop(gt_rm_t *rm, int i)
{
    close(rm->cl[i].fd);
    rm->cl[i] = rm->cl[--rm->ncl];
}

/* stream client: send what it has not had yet; 0 keep, -1 drop */
static int stream_flush(gt_rm_t *rm, struct client *c)
{
    for (;;) {
        if (c->pend_off >= c->pend_len) {
            if (c->cursor >= rm->head) return 0;
            if (rm->head - c->cursor > RING_N) c->cursor = rm->head - RING_N;   /* fell behind: skip, as the ring did on QNX */
            c->pend_len = snprintf(c->pend, sizeof c->pend, "%s\n", rm->ring[c->cursor % RING_N]);
            if (c->pend_len > LINE_MAX_) c->pend_len = LINE_MAX_;
            c->pend_off = 0;
            c->cursor++;
        }
        ssize_t w = send(c->fd, c->pend + c->pend_off, (size_t)(c->pend_len - c->pend_off), MSG_DONTWAIT | MSG_NOSIGNAL);
        if (w < 0) return errno == EAGAIN || errno == EWOULDBLOCK ? 0 : -1;
        c->pend_off += (int)w;
    }
}

void gt_rm_stream_push(gt_rm_t *rm, const char *line)
{
    snprintf(rm->ring[rm->head % RING_N], LINE_MAX_, "%s", line);
    rm->head++;
    for (int i = 0; i < rm->ncl; ) {
        if (rm->cl[i].streaming && stream_flush(rm, &rm->cl[i]) < 0) { drop(rm, i); continue; }
        i++;
    }
}

static void trim(char *s)
{
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r')) s[--n] = 0;
}

static void send_all(int fd, const char *b, size_t n)
{
    while (n) {
        ssize_t w = send(fd, b, n, MSG_NOSIGNAL);
        if (w <= 0) { if (w < 0 && errno == EINTR) continue; return; }
        b += w; n -= (size_t)w;
    }
}

/* a full request has arrived (the client shut down its side): 1 keep (stream), 0 done */
static int serve(gt_rm_t *rm, struct client *c)
{
    struct gt_rm_attr *a = &rm->attrs[c->node];
    c->in[c->in_len] = 0;
    if (c->in[0] == 'R') {
        if (a->kind == K_STREAM) {
            unsigned long long b = (unsigned long long)rm->backlog;
            c->cursor = rm->head > b ? rm->head - b : 0;
            c->streaming = 1;
            int fl = fcntl(c->fd, F_GETFL);
            fcntl(c->fd, F_SETFL, fl | O_NONBLOCK);
            return stream_flush(rm, c) < 0 ? 0 : 1;
        }
        static char snapbuf[SNAP_CAP];
        int n = a->render(a->ctx, snapbuf, SNAP_CAP - 1);
        if (n < 0) n = 0;
        if (n > SNAP_CAP - 2) n = SNAP_CAP - 2;
        snapbuf[n++] = '\n';
        send_all(c->fd, snapbuf, (size_t)n);
        return 0;
    }
    if (c->in[0] != 'W' || a->kind != K_NODE || !a->cmd) { send_all(c->fd, "9\n", 2); return 0; }

    struct ucred cr;
    socklen_t crl = sizeof cr;
    struct _msg_info info = { 0, 0, 0, 0 };
    if (getsockopt(c->fd, SOL_SOCKET, SO_PEERCRED, &cr, &crl) == 0) { info.pid = cr.pid; info.uid = cr.uid; info.gid = cr.gid; }

    char *lines[WR_CAP / 2 + 1];
    int nl = 0;
    char *save = NULL;
    for (char *line = strtok_r(c->in + 1, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        trim(line);
        while (*line == ' ' || *line == '\t') line++;
        if (line[0]) lines[nl++] = line;
    }
    char rep[16];
    if (a->gate) {
        for (int i = 0; i < nl; i++) {
            char why[160] = "";
            int r = a->gate(&info, lines[i], why, sizeof why);
            if (r == 0) continue;
            a->n_cmd++;
            a->last_ok = 0;
            snprintf(a->last_text, sizeof a->last_text, "%s", lines[i]);
            snprintf(a->last_msg, sizeof a->last_msg, "%s", why[0] ? why : "That command was not accepted.");
            GT_LOGI("rejected: \"%s\" -> %s (no line of this write was applied)", a->last_text, a->last_msg);
            int m = snprintf(rep, sizeof rep, "%d\n", r);
            send_all(c->fd, rep, (size_t)m);
            return 0;
        }
    }
    int result = 0;
    for (int i = 0; i < nl; i++) {
        char why[160] = "";
        int r = a->cmd(a->ctx, lines[i], why, sizeof why);
        a->n_cmd++;
        a->last_ok = r == 0;
        snprintf(a->last_text, sizeof a->last_text, "%s", lines[i]);
        snprintf(a->last_msg, sizeof a->last_msg, "%s", r == 0 ? (why[0] ? why : "Done.") : (why[0] ? why : "That command was not accepted."));
        GT_LOGI("%s: \"%s\" -> %s", r == 0 ? "command" : "rejected", a->last_text, a->last_msg);
        if (r) { result = r; break; }
    }
    int m = snprintf(rep, sizeof rep, "%d\n", result);
    send_all(c->fd, rep, (size_t)m);
    return 0;
}

int gt_rm_run(gt_rm_t *rm)
{
    struct pollfd pf[1 + MAX_NODES + MAX_CLIENTS];
    while (!gt_stop) {
        int n = 0;
        pf[n++] = (struct pollfd){ gt_chan_fd(rm->chid), POLLIN, 0 };
        for (int k = 0; k < rm->nattr; k++) pf[n++] = (struct pollfd){ rm->attrs[k].lfd, POLLIN, 0 };
        int base = n;
        for (int i = 0; i < rm->ncl; i++) {
            struct client *c = &rm->cl[i];
            /* a streaming client has shut down its sending side already: watch it for hang up only */
            short ev = c->streaming ? 0 : POLLIN;
            if (c->streaming && c->pend_off < c->pend_len) ev |= POLLOUT;
            pf[n++] = (struct pollfd){ c->fd, ev, 0 };
        }
        int r = poll(pf, (nfds_t)n, 200);
        if (r < 0) { if (errno == EINTR) continue; GT_LOGE("rm poll: %s", strerror(errno)); return -1; }
        if (r == 0) continue;
        if (pf[0].revents & POLLIN) {
            struct _pulse p;
            while (read(pf[0].fd, &p, sizeof p) == (ssize_t)sizeof p) {
                for (int k = 0; k < rm->npulses; k++)
                    if (rm->pulses[k].code == p.code) rm->pulses[k].fn(rm->pulses[k].ctx, p.code, p.value.sival_int);
                struct pollfd q = { pf[0].fd, POLLIN, 0 };
                if (poll(&q, 1, 0) <= 0) break;
            }
        }
        /* clients first (indices shift when one is dropped, so walk from the end) */
        int ncl0 = rm->ncl;
        for (int i = ncl0 - 1; i >= 0; i--) {
            /* a pulse above may have pushed a stream line and dropped a dead stream client, which moves the
               last client into its slot: only trust revents that still belong to the same descriptor */
            if (i >= rm->ncl || rm->cl[i].fd != pf[base + i].fd) continue;
            short rev = pf[base + i].revents;
            if (!rev) continue;
            struct client *c = &rm->cl[i];
            if (c->streaming) {
                if (rev & (POLLHUP | POLLERR)) { drop(rm, i); continue; }
                if ((rev & POLLOUT) && stream_flush(rm, c) < 0) { drop(rm, i); continue; }
                continue;
            }
            ssize_t g = recv(c->fd, c->in + c->in_len, (size_t)(WR_CAP + 1 - c->in_len), MSG_DONTWAIT);
            if (g > 0) { c->in_len += (int)g; if (c->in_len > WR_CAP) { send_all(c->fd, "7\n", 2); drop(rm, i); } continue; }
            if (g < 0 && (errno == EAGAIN || errno == EINTR)) continue;
            if (g < 0 || c->in_len == 0) { drop(rm, i); continue; }
            if (!serve(rm, c)) drop(rm, i);
        }
        for (int k = 0; k < rm->nattr; k++) {
            if (!(pf[1 + k].revents & POLLIN)) continue;
            int fd;
            while ((fd = accept4(rm->attrs[k].lfd, NULL, NULL, SOCK_CLOEXEC)) >= 0) {
                if (rm->ncl >= MAX_CLIENTS) { close(fd); continue; }
                struct client *c = &rm->cl[rm->ncl++];
                memset(c, 0, sizeof *c);
                c->fd = fd; c->node = k;
            }
        }
    }
    for (int k = 0; k < rm->nattr; k++) { close(rm->attrs[k].lfd); unlink(rm->attrs[k].sock); }
    return 0;
}

void gt_rm_cmd_json(gt_rm_t *rm, int node, gt_json_t *j)
{
    struct gt_rm_attr *a = &rm->attrs[node];
    gt_json_key(j, "cmd");
    gt_json_obj(j);
    GJ_UINT(j, "n", a->n_cmd);
    GJ_INT(j, "ok", a->n_cmd ? a->last_ok : 1);
    GJ_STR(j, "text", a->last_text);
    GJ_STR(j, "msg", a->last_msg);
    gt_json_end(j);
}
