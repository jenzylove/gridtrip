/*
 * GridTrip: resource manager scaffolding (iofunc + dispatch), one dispatch
 * thread per process.
 *
 * Two kinds of path:
 *
 *   node    read: a JSON snapshot rendered when a read starts at offset 0,
 *                 served in as many reads as the client wants, then EOF.
 *           write: one command per line; each line goes to the command
 *                 callback. The first failing line ends the write with its
 *                 errno (EINVAL for a bad command), and the plain sentence
 *                 explaining it is kept for the "cmd" member of the next read.
 *
 *   stream  read: JSON lines, each open file descriptor has its own cursor.
 *                 A fresh open starts `backlog` lines back. With nothing new,
 *                 a read blocks (the reply is held, _RESMGR_NOREPLY) until a
 *                 line arrives, or fails with EAGAIN when opened O_NONBLOCK.
 *                 poll()/select() work (io_notify). A signal to a blocked
 *                 reader unblocks it with EINTR (io_unblock).
 *
 * Other threads talk to the dispatch thread only with pulses: they
 * MsgSendPulse() to gt_rm_coid() with a code from gt_rm_pulse_attach(), and
 * the handler runs in the dispatch thread (where gt_rm_stream_push is legal).
 */
#ifndef GT_RM_H
#define GT_RM_H

#include "gt_json.h"

typedef struct gt_rm gt_rm_t;
typedef int  (*gt_render_fn)(void *ctx, char *buf, int cap);                       /* returns length */
typedef int  (*gt_cmd_fn)(void *ctx, const char *line, char *why, int why_len);    /* 0 or an errno */
typedef void (*gt_pulse_fn)(void *ctx, int code, int value);
struct _msg_info;
/* Optional per node write gate, run for each line before the command callback
 * with the client's message info (gt_secpol.h): 0 or an errno. */
typedef int  (*gt_gate_fn)(const struct _msg_info *info, const char *line, char *why, int why_len);

gt_rm_t *gt_rm_create(void);
int  gt_rm_add_node(gt_rm_t *rm, const char *path, gt_render_fn render, gt_cmd_fn cmd, void *ctx);
int  gt_rm_add_stream(gt_rm_t *rm, const char *path, int backlog);
void gt_rm_set_gate(gt_rm_t *rm, int node, gt_gate_fn gate);
void gt_rm_stream_push(gt_rm_t *rm, const char *line);          /* dispatch thread only */
unsigned long long gt_rm_stream_seq(gt_rm_t *rm);               /* lines pushed so far */
int  gt_rm_pulse_attach(gt_rm_t *rm, gt_pulse_fn fn, void *ctx);/* returns the pulse code */
int  gt_rm_coid(gt_rm_t *rm);                                   /* side channel for MsgSendPulse */
int  gt_rm_run(gt_rm_t *rm);                                    /* until gt_stop */
/* Writes "cmd":{"n":..,"ok":..,"text":"..","msg":".."} for the node's last command. */
void gt_rm_cmd_json(gt_rm_t *rm, int node, gt_json_t *j);

#endif
