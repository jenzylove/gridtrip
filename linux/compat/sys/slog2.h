/* GridTrip Linux build: slog2 severities only. gt_log() writes lines to stderr
 * (each process's stderr is its log file under /data/gridtrip/log). */
#ifndef GT_LINUX_COMPAT_SLOG2_H
#define GT_LINUX_COMPAT_SLOG2_H
typedef void *slog2_buffer_t;
#define SLOG2_SHUTDOWN 0
#define SLOG2_CRITICAL 1
#define SLOG2_ERROR    2
#define SLOG2_WARNING  3
#define SLOG2_NOTICE   4
#define SLOG2_INFO     5
#define SLOG2_DEBUG1   6
#endif
