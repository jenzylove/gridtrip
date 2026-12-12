/*
 * GridTrip: raw Ethernet receive helper and a GOOSE publisher with
 * IEC 61850-8-1 style retransmission, on top of the ported libiec61850.
 *
 * Receive (gt_l2_*): one BPF socket per EtherType, waited on with poll()
 * (EthernetHandleSet) by a thread we own, so the thread's priority and
 * runmask are ours, not the library's. Every frame in a BPF read buffer is
 * drained before waiting again. The caller hands each frame to
 * SVReceiver_handleL2Message() or GooseReceiver_handleMessage(), which parse
 * it in place and call the subscriber listener in this thread.
 *
 * Publish (gt_gpub_*): gt_gpub_update() publishes a changed dataset at once
 * in the caller's thread (stNum + 1, sqNum 0) and returns the ClockCycles()
 * value right after the frame was handed to BPF. A retransmission thread
 * then repeats the frame after 2, 4, 8 ... ms up to the 1000 ms heartbeat.
 * The caller pokes that thread with MsgSendPulse (never blocks); the thread
 * sleeps in MsgReceivePulse with a TimerTimeout for the next deadline. The
 * publisher is shared by both threads under a priority inheriting mutex.
 */
#ifndef GT_GOOSE_H
#define GT_GOOSE_H

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>

#include "goose_publisher.h"
#include "goose_receiver.h"
#include "goose_subscriber.h"
#include "hal_ethernet.h"
#include "mms_value.h"
#include "linked_list.h"
#include "sv_publisher.h"
#include "sv_subscriber.h"

#define GT_L2_BUF 1518

typedef struct {
    EthernetSocket sock;
    EthernetHandleSet hs;
    uint8_t buf[GT_L2_BUF];
} gt_l2_t;

int  gt_l2_open(gt_l2_t *l, const char *ifname, uint16_t ethertype);
int  gt_l2_wait(gt_l2_t *l, int timeout_ms);   /* >0 readable, 0 timeout, <0 error */
int  gt_l2_recv(gt_l2_t *l);                   /* frame length in l->buf, 0 if none left */
void gt_l2_close(gt_l2_t *l);
/* Capture device counters (frames passed by the filter, frames dropped for a full buffer). */
int  gt_l2_stats(gt_l2_t *l, unsigned *received, unsigned *dropped);

/* ---- GOOSE publisher ---- */
#define GT_GPUB_MAXV 8
typedef enum { GT_GV_BOOL, GT_GV_INT32 } gt_gv_type_t;

typedef struct {
    const char *gocbref, *datset, *goid;
    uint16_t appid;
    uint8_t dst[6];
    int n;
    gt_gv_type_t type[GT_GPUB_MAXV];
    int retx_prio, retx_cpu;                   /* retransmission thread */
    int start_silent;                          /* hot standby: track the values, send nothing until gt_gpub_enable() */
} gt_gpub_cfg_t;

typedef struct {
    gt_gpub_cfg_t cfg;
    GoosePublisher pub;
    LinkedList ds;
    MmsValue *val[GT_GPUB_MAXV];
    int32_t cur[GT_GPUB_MAXV];
    pthread_mutex_t lock;
    int chid, coid;
    pthread_t thr;
    atomic_uint st_num;
    atomic_ullong tx, changes;
    atomic_int silent;                         /* 1: values tracked, nothing sent (standby) */
} gt_gpub_t;

int     gt_gpub_init(gt_gpub_t *p, const char *ifname, const gt_gpub_cfg_t *cfg, const int32_t *initial);
/* Publishes now if any value differs. Returns ClockCycles() after the send, 0 if unchanged. */
uint64_t gt_gpub_update(gt_gpub_t *p, const int32_t *vals);
void    gt_gpub_stop(gt_gpub_t *p);
/* Hot standby. enable: send the current values at once as a new state
 * (stNum + 1) and resume retransmission; returns ClockCycles() after the
 * send, 0 if it was already sending. silence: stop sending (values are still
 * tracked by gt_gpub_update). */
uint64_t gt_gpub_enable(gt_gpub_t *p);
void    gt_gpub_silence(gt_gpub_t *p);

/* ---- GOOSE subscription with a typed dataset template (no allocation per frame) ---- */
GooseSubscriber gt_gsub_create(const char *gocbref, uint16_t appid, const uint8_t dst[6],
                               int n, const gt_gv_type_t *types, GooseListener fn, void *arg);
/* Reads dataset value k as int (BOOLEAN 0/1 or INT32). Returns 0 and leaves *v if the type does not match. */
int     gt_gsub_val(GooseSubscriber s, int k, int32_t *v);

#endif
