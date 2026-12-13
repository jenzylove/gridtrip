/*
 * GridTrip Linux build: the few QNX Neutrino calls that the unchanged QNX
 * sources (src/qnx/relay/gt_relay.c, src/qnx/common/gt_goose.c,
 * src/qnx/common/gt_gauth.c) use, mapped to their closest Linux equivalent.
 * See docs/notes/linux-compare.md, "What the Linux build substitutes".
 *
 *   ClockCycles()      reads the same Arm generic timer QNX reads on aarch64
 *                      (CNTVCT_EL0, frequency in CNTFRQ_EL0); on other
 *                      architectures CLOCK_MONOTONIC_RAW in ns.
 *   pulses             a QNX private channel is a non blocking pipe here:
 *                      MsgSendPulse() writes one 16 byte record (never
 *                      blocks, like a pulse), MsgReceivePulse() reads one.
 *                      TimerTimeout(_NTO_TIMEOUT_RECEIVE) arms a per thread
 *                      timeout for the next MsgReceivePulse(), as on QNX.
 *                      The pulse priority argument is ignored: a Linux pipe
 *                      does not carry one.
 *
 * Nothing here is used by the QNX build.
 */
#ifndef GT_LINUX_COMPAT_NEUTRINO_H
#define GT_LINUX_COMPAT_NEUTRINO_H

#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <time.h>
#include <sys/types.h>

/* ---- free running counter ---- */
static inline uint64_t ClockCycles(void)
{
#if defined(__aarch64__)
    uint64_t v;
    __asm__ __volatile__("isb; mrs %0, cntvct_el0" : "=r"(v) :: "memory");
    return v;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

/* ---- pulses ---- */
#define _PULSE_CODE_MINAVAIL   0
#define _PULSE_CODE_MAXAVAIL   127
#define _NTO_CHF_PRIVATE       0
#define _NTO_SIDE_CHANNEL      0
#define _NTO_TIMEOUT_RECEIVE   (1u << 0)
#define _NTO_TIMEOUT_SEND      (1u << 1)
#define _NTO_TIMEOUT_REPLY     (1u << 2)

union gt_sigval_compat { int sival_int; void *sival_ptr; long sival_long; };
struct _pulse {
    uint16_t type;
    uint16_t subtype;
    int8_t   code;
    uint8_t  zero[3];
    union gt_sigval_compat value;
    int32_t  scoid;
};

/* The client's identity for a resource manager write gate (gt_secpol.h). */
struct _msg_info { pid_t pid; uid_t uid; gid_t gid; int scoid; };

int ChannelCreate(unsigned flags);                       /* returns a channel id, -1 on error */
int ConnectAttach(uint32_t nd, pid_t pid, int chid, unsigned index, int flags);   /* coid == chid */
int MsgSendPulse(int coid, int priority, int code, int value);
int MsgReceivePulse(int chid, void *pulse, size_t bytes, struct _msg_info *info);
int TimerTimeout(clockid_t id, int flags, const void *notify, const uint64_t *ntime, uint64_t *otime);
/* Linux only: the readable end of a channel, to poll() it beside sockets. */
int gt_chan_fd(int chid);

#endif
