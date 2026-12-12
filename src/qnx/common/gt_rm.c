/* GridTrip: resource manager scaffolding, see gt_rm.h. */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

struct gt_rm_attr;
struct gt_rm_ocb;
#define IOFUNC_ATTR_T struct gt_rm_attr
#define IOFUNC_OCB_T  struct gt_rm_ocb
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>

#include "gt_rm.h"
#include "gt_rt.h"

#define MAX_NODES    4
#define SNAP_CAP     8192
#define WR_CAP       1024
#define PEND_CAP     4096
#define RING_N       1024
#define LINE_MAX_    256
#define MAX_WAITERS  32

typedef enum { K_NODE, K_STREAM } kind_t;

struct gt_rm_attr {
    iofunc_attr_t attr;              /* must be first */
    iofunc_notify_t notify[3];
    kind_t kind;
    int id;
    gt_render_fn render; gt_cmd_fn cmd; void *ctx;
    gt_gate_fn gate;                 /* write permission check, or NULL */
    /* last command, for the "cmd" member of reads */
    unsigned long n_cmd; int last_ok; char last_text[128], last_msg[160];
};

struct gt_rm_ocb {
    iofunc_ocb_t ocb;                /* must be first */
    int  snap_len;
    char snap[SNAP_CAP];
    /* stream */
    unsigned long long cursor;
    int  pend_len, pend_off;
    char pend[PEND_CAP];
    rcvid_t wait_rcvid; int waiting; size_t wait_nbytes;
};

struct gt_rm {
    dispatch_t *dpp;
    resmgr_attr_t rattr;
    resmgr_connect_funcs_t cf;
    resmgr_io_funcs_t io;
    iofunc_mount_t mount;
    iofunc_funcs_t ocb_funcs;
    struct gt_rm_attr attrs[MAX_NODES];
    int nattr;
    int coid;
    /* stream ring (dispatch thread only) */
    struct gt_rm_attr *stream;
    int backlog;
    unsigned long long head;
    char ring[RING_N][LINE_MAX_];
    struct gt_rm_ocb *waiters[MAX_WAITERS];
    int nwait;
    struct { gt_pulse_fn fn; void *ctx; int code; } pulses[8];
    int npulses;
};

static gt_rm_t *g_rm;   /* one per process */

static struct gt_rm_ocb *ocb_calloc(resmgr_context_t *ctp, struct gt_rm_attr *a)
{
    (void)ctp;
    struct gt_rm_ocb *o = calloc(1, sizeof *o);
    if (o && a->kind == K_STREAM) {
        unsigned long long b = (unsigned long long)g_rm->backlog;
        o->cursor = g_rm->head > b ? g_rm->head - b : 0;
    }
    return o;
}

static void waiter_remove(struct gt_rm_ocb *o)
{
    for (int i = 0; i < g_rm->nwait; i++)
        if (g_rm->waiters[i] == o) { g_rm->waiters[i] = g_rm->waiters[--g_rm->nwait]; break; }
    o->waiting = 0;
}

static void ocb_free(struct gt_rm_ocb *o)
{
    waiter_remove(o);
    free(o);
}

/* ---------------- stream helpers ---------------- */

static int stream_fill(struct gt_rm_ocb *o)
{
    if (o->pend_off >= o->pend_len) { o->pend_len = o->pend_off = 0; }
    unsigned long long oldest = g_rm->head > RING_N ? g_rm->head - RING_N : 0;
    if (o->cursor < oldest) o->cursor = oldest;
    while (o->cursor < g_rm->head) {
        const char *l = g_rm->ring[o->cursor % RING_N];
        int n = (int)strlen(l);
        if (o->pend_len + n + 1 > PEND_CAP) break;
        memcpy(o->pend + o->pend_len, l, (size_t)n);
        o->pend_len += n;
        o->pend[o->pend_len++] = '\n';
        o->cursor++;
    }
    return o->pend_len - o->pend_off;
}

static int stream_avail(struct gt_rm_ocb *o)
{
    return (o->pend_len - o->pend_off) > 0 || o->cursor < g_rm->head;
}

void gt_rm_stream_push(gt_rm_t *rm, const char *line)
{
    snprintf(rm->ring[rm->head % RING_N], LINE_MAX_, "%s", line);
    rm->head++;
    /* complete held reads */
    for (int i = 0; i < rm->nwait; ) {
        struct gt_rm_ocb *o = rm->waiters[i];
        int avail = stream_fill(o);
        if (avail <= 0) { i++; continue; }
        int n = avail < (int)o->wait_nbytes ? avail : (int)o->wait_nbytes;
        MsgReply(o->wait_rcvid, n, o->pend + o->pend_off, (size_t)n);
        o->pend_off += n;
        o->waiting = 0;
        rm->waiters[i] = rm->waiters[--rm->nwait];
    }
    if (rm->stream) iofunc_notify_trigger(rm->stream->notify, 1, IOFUNC_NOTIFY_INPUT);
}

unsigned long long gt_rm_stream_seq(gt_rm_t *rm) { return rm->head; }

/* ---------------- io handlers ---------------- */

static int io_read(resmgr_context_t *ctp, io_read_t *msg, struct gt_rm_ocb *o)
{
    int nonblock = 0;
    int st = iofunc_read_verify(ctp, msg, &o->ocb, &nonblock);
    if (st != EOK) return st;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;
    size_t want = _IO_READ_GET_NBYTES(msg);
    struct gt_rm_attr *a = o->ocb.attr;

    if (a->kind == K_NODE) {
        if (o->ocb.offset == 0 || o->snap_len == 0) {
            o->snap_len = a->render(a->ctx, o->snap, SNAP_CAP - 1);
            if (o->snap_len < 0) o->snap_len = 0;
            o->snap[o->snap_len++] = '\n';
            if (o->ocb.offset > 0) o->ocb.offset = 0;
        }
        off_t off = o->ocb.offset;
        size_t n = off >= o->snap_len ? 0 : (size_t)(o->snap_len - off);
        if (n > want) n = want;
        o->ocb.offset += (off_t)n;
        _IO_SET_READ_NBYTES(ctp, n);
        SETIOV(ctp->iov, o->snap + off, n);
        return _RESMGR_NPARTS(n ? 1 : 0);
    }

    /* stream */
    int avail = stream_fill(o);
    if (avail <= 0) {
        if (nonblock) return EAGAIN;
        if (o->waiting || g_rm->nwait >= MAX_WAITERS) return EBUSY;
        o->waiting = 1;
        o->wait_rcvid = ctp->rcvid;
        o->wait_nbytes = want;
        g_rm->waiters[g_rm->nwait++] = o;
        return _RESMGR_NOREPLY;
    }
    size_t n = (size_t)avail < want ? (size_t)avail : want;
    _IO_SET_READ_NBYTES(ctp, n);
    SETIOV(ctp->iov, o->pend + o->pend_off, n);
    o->pend_off += (int)n;
    return _RESMGR_NPARTS(1);
}

static void trim(char *s)
{
    int n = (int)strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r')) s[--n] = 0;
    int i = 0;
    while (s[i] == ' ' || s[i] == '\t') i++;
    if (i) memmove(s, s + i, strlen(s + i) + 1);
}

static int io_write(resmgr_context_t *ctp, io_write_t *msg, struct gt_rm_ocb *o)
{
    int st = iofunc_write_verify(ctp, msg, &o->ocb, NULL);
    if (st != EOK) return st;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;
    struct gt_rm_attr *a = o->ocb.attr;
    if (a->kind != K_NODE || !a->cmd) return EBADF;
    size_t nbytes = _IO_WRITE_GET_NBYTES(msg);
    char buf[WR_CAP + 1];
    size_t take = nbytes > WR_CAP ? WR_CAP : nbytes;
    if (nbytes > WR_CAP) return E2BIG;
    if (resmgr_msgget(ctp, buf, take, sizeof(msg->i)) == -1) return errno;
    buf[take] = 0;

    /* Split into lines first. Permissions are all or nothing: every line goes
     * through the gate before any line runs, so a write that mixes allowed
     * and refused commands changes nothing. Command validation happens as a
     * line runs: a bad line stops the write there (lines before it stay
     * applied) and "cmd" names the line that failed. */
    char *lines[WR_CAP / 2 + 1];
    int nl = 0;
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        trim(line);
        if (line[0]) lines[nl++] = line;
    }
    if (a->gate) {
        for (int i = 0; i < nl; i++) {
            char why[160] = "";
            int r = a->gate(&ctp->info, lines[i], why, sizeof why);
            if (r == 0) continue;
            a->n_cmd++;
            a->last_ok = 0;
            snprintf(a->last_text, sizeof a->last_text, "%s", lines[i]);
            snprintf(a->last_msg, sizeof a->last_msg, "%s", why[0] ? why : "That command was not accepted.");
            GT_LOGI("rejected: \"%s\" -> %s (no line of this write was applied)", a->last_text, a->last_msg);
            return r;
        }
    }

    int result = EOK;
    for (int i = 0; i < nl; i++) {
        char *line = lines[i];
        char why[160] = "";
        int r = a->cmd(a->ctx, line, why, sizeof why);
        a->n_cmd++;
        a->last_ok = r == 0;
        snprintf(a->last_text, sizeof a->last_text, "%s", line);
        snprintf(a->last_msg, sizeof a->last_msg, "%s", r == 0 ? (why[0] ? why : "Done.") : (why[0] ? why : "That command was not accepted."));
        GT_LOGI("%s: \"%s\" -> %s", r == 0 ? "command" : "rejected", a->last_text, a->last_msg);
        if (r) { result = r; break; }
    }
    if (result != EOK) return result;
    _IO_SET_WRITE_NBYTES(ctp, nbytes);
    return _RESMGR_NPARTS(0);
}

static int io_close_ocb(resmgr_context_t *ctp, void *reserved, struct gt_rm_ocb *o)
{
    if (o->waiting) { MsgError(o->wait_rcvid, EBADF); waiter_remove(o); }
    if (o->ocb.attr->kind == K_STREAM) iofunc_notify_remove(ctp, o->ocb.attr->notify);
    return iofunc_close_ocb_default(ctp, reserved, &o->ocb);
}

static int io_unblock(resmgr_context_t *ctp, io_pulse_t *msg, struct gt_rm_ocb *o)
{
    (void)msg;
    if (o->waiting && o->wait_rcvid == ctp->rcvid) {
        MsgError(o->wait_rcvid, EINTR);
        waiter_remove(o);
        return _RESMGR_NOREPLY;
    }
    return iofunc_unblock_default(ctp, msg, &o->ocb);
}

static int io_notify(resmgr_context_t *ctp, io_notify_t *msg, struct gt_rm_ocb *o)
{
    struct gt_rm_attr *a = o->ocb.attr;
    int trig = _NOTIFY_COND_OUTPUT;
    if (a->kind == K_NODE || stream_avail(o)) trig |= _NOTIFY_COND_INPUT;
    return iofunc_notify(ctp, msg, a->notify, trig, NULL, NULL);
}

/* ---------------- setup ---------------- */

gt_rm_t *gt_rm_create(void)
{
    gt_rm_t *rm = calloc(1, sizeof *rm);
    if (!rm) return NULL;
    g_rm = rm;
    rm->dpp = dispatch_create();
    if (!rm->dpp) { GT_LOGE("dispatch_create: %s", strerror(errno)); return NULL; }
    rm->rattr.nparts_max = 2;
    rm->rattr.msg_max_size = 2048;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &rm->cf, _RESMGR_IO_NFUNCS, &rm->io);
    rm->io.read = io_read;
    rm->io.write = io_write;
    rm->io.close_ocb = io_close_ocb;
    rm->io.unblock = io_unblock;
    rm->io.notify = io_notify;
    rm->ocb_funcs.nfuncs = _IOFUNC_NFUNCS;
    rm->ocb_funcs.ocb_calloc = ocb_calloc;
    rm->ocb_funcs.ocb_free = ocb_free;
    rm->mount.funcs = &rm->ocb_funcs;
    rm->coid = message_connect(rm->dpp, MSG_FLAG_SIDE_CHANNEL);
    if (rm->coid == -1) { GT_LOGE("message_connect: %s", strerror(errno)); return NULL; }
    return rm;
}

static int attach(gt_rm_t *rm, const char *path, kind_t kind, gt_render_fn render, gt_cmd_fn cmd, void *ctx)
{
    if (rm->nattr >= MAX_NODES) return -1;
    int id = rm->nattr++;
    struct gt_rm_attr *a = &rm->attrs[id];
    iofunc_attr_init(&a->attr, S_IFCHR | 0666, NULL, NULL);
    a->attr.mount = &rm->mount;
    IOFUNC_NOTIFY_INIT(a->notify);
    a->kind = kind; a->id = id; a->render = render; a->cmd = cmd; a->ctx = ctx;
    if (resmgr_attach(rm->dpp, &rm->rattr, path, _FTYPE_ANY, 0, &rm->cf, &rm->io, a) == -1) {
        GT_LOGE("resmgr_attach %s: %s", path, strerror(errno));
        return -1;
    }
    GT_LOGI("resource manager %s attached", path);
    return id;
}

int gt_rm_add_node(gt_rm_t *rm, const char *path, gt_render_fn render, gt_cmd_fn cmd, void *ctx)
{
    return attach(rm, path, K_NODE, render, cmd, ctx);
}

void gt_rm_set_gate(gt_rm_t *rm, int node, gt_gate_fn gate)
{
    if (node >= 0 && node < rm->nattr) rm->attrs[node].gate = gate;
}

int gt_rm_add_stream(gt_rm_t *rm, const char *path, int backlog)
{
    int id = attach(rm, path, K_STREAM, NULL, NULL, NULL);
    if (id >= 0) { rm->stream = &rm->attrs[id]; rm->backlog = backlog; }
    return id;
}

static int pulse_tramp(message_context_t *ctp, int code, unsigned flags, void *handle)
{
    (void)flags; (void)handle;
    for (int i = 0; i < g_rm->npulses; i++)
        if (g_rm->pulses[i].code == code) g_rm->pulses[i].fn(g_rm->pulses[i].ctx, code, ctp->msg->pulse.value.sival_int);
    return 0;
}

int gt_rm_pulse_attach(gt_rm_t *rm, gt_pulse_fn fn, void *ctx)
{
    if (rm->npulses >= 8) return -1;
    int code = pulse_attach(rm->dpp, MSG_FLAG_ALLOC_PULSE, 0, pulse_tramp, NULL);
    if (code == -1) { GT_LOGE("pulse_attach: %s", strerror(errno)); return -1; }
    rm->pulses[rm->npulses].fn = fn;
    rm->pulses[rm->npulses].ctx = ctx;
    rm->pulses[rm->npulses].code = code;
    rm->npulses++;
    return code;
}

int gt_rm_coid(gt_rm_t *rm) { return rm->coid; }

int gt_rm_run(gt_rm_t *rm)
{
    dispatch_context_t *ctp = dispatch_context_alloc(rm->dpp);
    if (!ctp) { GT_LOGE("dispatch_context_alloc: %s", strerror(errno)); return -1; }
    while (!gt_stop) {
        if (dispatch_block(ctp) == NULL) {
            if (errno == EINTR) continue;
            GT_LOGE("dispatch_block: %s", strerror(errno));
            return -1;
        }
        dispatch_handler(ctp);
    }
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
