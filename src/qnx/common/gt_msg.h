/*
 * GridTrip: QNX message protocol between gt-breaker (client) and gt-plant
 * (server, name_attach("gridtrip/plant")). Only the breaker IED drives the
 * breaker mechanisms in the plant.
 *
 *   GT_PLANT_MSG_CMD     MsgSend a command; the reply carries the breaker
 *                        state right after the command was applied.
 *   GT_PLANT_MSG_NOTIFY  MsgSend a sigevent registered with MsgRegisterEvent;
 *                        the plant MsgDeliverEvent()s it on every change of
 *                        breaker state, so the breaker never polls.
 *
 * Message types sit above _IO_MAX so they never collide with resource
 * manager messages (name_open also sends an _IO_CONNECT, which the plant
 * answers with EOK).
 */
#ifndef GT_MSG_H
#define GT_MSG_H

#include <stdint.h>
#include <sys/siginfo.h>

#define GT_PLANT_NAME        "gridtrip/plant"
#define GT_PLANT_MSG_CMD     0x5701
#define GT_PLANT_MSG_NOTIFY  0x5702

typedef enum { GT_BRK_STATUS = 0, GT_BRK_OPEN_OWN, GT_BRK_CLOSE_OWN, GT_BRK_OPEN_UPSTREAM, GT_BRK_CLOSE_UPSTREAM,
               GT_BRK_OPEN_Q2, GT_BRK_CLOSE_Q2 /* sectionalising breaker (gt-plant -Q) */ } gt_brk_cmd_t;

typedef struct {
    uint16_t type;          /* GT_PLANT_MSG_CMD */
    uint16_t cmd;           /* gt_brk_cmd_t */
} gt_plant_cmd_msg_t;

typedef struct {
    uint16_t type;          /* GT_PLANT_MSG_NOTIFY */
    uint16_t pad;           /* breaker IED instance: 0 or 1 = Q1's (gt-breaker), 2 = Q2's (gt-breaker -n 2) */
    struct sigevent ev;     /* registered with MsgRegisterEvent on the plant connection */
} gt_plant_notify_msg_t;

typedef struct {
    int32_t  own_closed, up_closed, jammed, fault_active;
    int64_t  t_ns;          /* plant model time of this state */
    uint32_t changes;       /* breaker state changes since the plant started */
    uint32_t pad;
    int32_t  has_q2, q2_closed, q2_jammed, pad2;   /* sectionalised feeder (gt-plant -Q); 0 otherwise */
} gt_plant_reply_t;

#endif
