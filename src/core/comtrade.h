/*
 * GridTrip: disturbance recorder writing ASCII COMTRADE (IEEE C37.111-1999).
 *
 * Channels: analog IA, IB, IC (primary amperes); digital TRIP, CLOSE,
 * BRK_CLOSED, BF_TRIP (bits 0..3 of digital_bits, see GT_REC_BIT_*).
 *
 * The recorder keeps a ring buffer. Before a trigger it holds the latest
 * pre_samples samples. gt_rec_trigger() marks the latest pushed sample as
 * the trigger sample; post_samples more samples are then stored and the
 * record freezes (gt_rec_done() returns 1, further pushes are ignored).
 * A record therefore has at most pre_samples + 1 + post_samples rows.
 * gt_rec_init() re-arms the recorder.
 *
 * Timestamps: t_ns is the relay's monotonic clock. The .cfg needs calendar
 * dates, so the recorder converts t_ns + time base (Unix ns of t_ns == 0,
 * set with gt_rec_set_time_base, default 0 = 01/01/1970) to UTC dates
 * without any OS call. The .dat timestamps are microseconds from the first
 * row (timemult 1).
 *
 * Analog values are stored in the .dat as integers in -32767..32767 with a
 * per channel factor a = max|x| / 32767 and offset b = 0, so the value is
 * a * raw + b amperes.
 *
 * gt_rec_push/trigger/done never allocate and do constant work.
 * gt_rec_write uses stdio only.
 */
#ifndef GT_COMTRADE_H
#define GT_COMTRADE_H

#include <stddef.h>
#include <stdint.h>

#define GT_REC_BIT_TRIP        (1u << 0)
#define GT_REC_BIT_CLOSE       (1u << 1)
#define GT_REC_BIT_BRK_CLOSED  (1u << 2)
#define GT_REC_BIT_BF_TRIP     (1u << 3)

#define GT_REC_NAME_MAX 64

typedef struct gt_rec gt_rec_t;  /* opaque: storage of gt_rec_size() bytes, aligned for int64_t */
size_t gt_rec_size(int pre_samples, int post_samples);
void   gt_rec_init(gt_rec_t *r, int pre_samples, int post_samples, const char *station, const char *device);
void   gt_rec_set_time_base(gt_rec_t *r, int64_t unix_ns_at_t0);
void   gt_rec_push(gt_rec_t *r, int64_t t_ns, const float i_abc[3], unsigned digital_bits);
void   gt_rec_trigger(gt_rec_t *r, int64_t t_ns);   /* starts post window if not already recording */
/* Post window control (runtime extension). The post_samples given to
 * gt_rec_size/gt_rec_init are the capacity after the trigger and, by default,
 * the window. gt_rec_set_window() shortens the window (call after init);
 * gt_rec_extend() grows it while recording so that at least more_samples
 * follow the latest pushed sample, never beyond the capacity. Returns the
 * window now in force, 0 if not recording. Constant work, no allocation. */
void   gt_rec_set_window(gt_rec_t *r, int post_samples);
int    gt_rec_extend(gt_rec_t *r, int more_samples);
int    gt_rec_triggered(const gt_rec_t *r);
int    gt_rec_done(const gt_rec_t *r);
int    gt_rec_rows(const gt_rec_t *r);             /* rows the .dat would have now */
int    gt_rec_write(const gt_rec_t *r, const char *path_no_ext); /* writes .cfg and .dat, 0 ok */

/* Format Unix ns as dd/mm/yyyy,hh:mm:ss.ssssss (UTC). buf needs 27 bytes. */
void   gt_rec_format_time(int64_t unix_ns, char *buf, size_t len);

#endif
