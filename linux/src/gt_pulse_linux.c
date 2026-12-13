/* GridTrip Linux build: QNX pulses as non blocking pipes, see linux/compat/sys/neutrino.h. */
#include <sys/neutrino.h>

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>

#define MAX_CH 64
static int ch_rd[MAX_CH], ch_wr[MAX_CH];
static atomic_int n_ch;
static __thread int64_t to_ns = -1;          /* TimerTimeout for the next receive, -1 none */

int ChannelCreate(unsigned flags)
{
    (void)flags;
    int i = atomic_fetch_add(&n_ch, 1);
    if (i >= MAX_CH) { errno = EAGAIN; return -1; }
    int p[2];
    if (pipe2(p, O_CLOEXEC) == -1) return -1;
    fcntl(p[1], F_SETFL, O_NONBLOCK);        /* a pulse never blocks the sender */
    ch_rd[i] = p[0]; ch_wr[i] = p[1];
    return i + 1;                            /* 0 is never a channel */
}

int ConnectAttach(uint32_t nd, pid_t pid, int chid, unsigned index, int flags)
{
    (void)nd; (void)pid; (void)index; (void)flags;
    return chid;
}

int gt_chan_fd(int chid) { return chid >= 1 && chid <= MAX_CH ? ch_rd[chid - 1] : -1; }

int MsgSendPulse(int coid, int priority, int code, int value)
{
    (void)priority;
    if (coid < 1 || coid > MAX_CH) { errno = EBADF; return -1; }
    struct _pulse p;
    memset(&p, 0, sizeof p);
    p.code = (int8_t)code;
    p.value.sival_int = value;
    return write(ch_wr[coid - 1], &p, sizeof p) == (ssize_t)sizeof p ? 0 : -1;
}

int TimerTimeout(clockid_t id, int flags, const void *notify, const uint64_t *ntime, uint64_t *otime)
{
    (void)id; (void)notify; (void)otime;
    if ((flags & _NTO_TIMEOUT_RECEIVE) && ntime) to_ns = (int64_t)*ntime;
    return 0;
}

int MsgReceivePulse(int chid, void *pulse, size_t bytes, struct _msg_info *info)
{
    (void)info;
    int64_t t = to_ns;
    to_ns = -1;
    if (chid < 1 || chid > MAX_CH) { errno = EBADF; return -1; }
    struct pollfd pf = { ch_rd[chid - 1], POLLIN, 0 };
    int r;
    struct timespec ts = { (time_t)(t / 1000000000LL), (long)(t % 1000000000LL) };
    while ((r = ppoll(&pf, 1, t < 0 ? NULL : &ts, NULL)) == -1 && errno == EINTR) {}
    if (r == 0) { errno = ETIMEDOUT; return -1; }
    if (r < 0) return -1;
    struct _pulse p;
    if (read(ch_rd[chid - 1], &p, sizeof p) != (ssize_t)sizeof p) { errno = EIO; return -1; }
    memcpy(pulse, &p, bytes < sizeof p ? bytes : sizeof p);
    return 0;
}
