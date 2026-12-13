/* GridTrip Linux build: client side of linux/src/gt_rm_linux.c (gtctl, gt-failover). */
#ifndef GT_RM_CLIENT_H
#define GT_RM_CLIENT_H
#include <stddef.h>

/* node: "relay", "/dev/gridtrip/relay" or "/run/gridtrip/relay". */
void gt_rmc_path(const char *node, char *out, size_t cap);
/* Connects and sends "R"; returns the socket to read from (node: snapshot then EOF; stream: lines), -1 on error. */
int  gt_rmc_open_read(const char *node);
/* Reads a node snapshot into buf (NUL terminated); length or -1. */
int  gt_rmc_read(const char *node, char *buf, size_t cap);
/* Writes command lines; returns the errno the server answered (0 ok), or -1 if it could not be reached. */
int  gt_rmc_write(const char *node, const char *lines);
#endif
