/*
 * GridTrip: GOOSE authentication on QNX (src/core/goose_auth.h for the
 * trailer). Used by gt-relay and gt-breaker with -K <key file>.
 *
 * Sending: libiec61850 builds a GOOSE frame inside GoosePublisher_publish()
 * and hands it to its HAL, Ethernet_sendPacket(). gt-relay and gt-breaker
 * are linked with -Wl,--wrap=Ethernet_sendPacket, so every GOOSE frame
 * passes through __wrap_Ethernet_sendPacket() here, which appends the
 * signed trailer and sends the frame. The library stays unpatched; frames
 * of other EtherTypes pass unchanged.
 *
 * Receiving: the receive thread calls gt_gauth_check() on each raw frame
 * before libiec61850 parses it. Frames of the APPIDs the process subscribes
 * to are passed on only if they verify; a refused frame is counted by
 * reason and logged to slog2 (at most once a second, with the counts).
 */
#ifndef GT_GAUTH_H
#define GT_GAUTH_H

#include <stdint.h>

#include "gt_json.h"

#define GT_GAUTH_WINDOW_US 2000000ULL     /* freshness window: the GOOSE timeAllowedToLive */

/* Loads the key file (goose_auth.h format) and turns signing on. 0 or -1 (logged). */
int  gt_gauth_load(const char *path);
int  gt_gauth_enabled(void);
/* The APPIDs this process subscribes to; only these are judged. */
void gt_gauth_rx_appids(const uint16_t *ids, int n);
/* 1: pass the frame to the GOOSE receiver; 0: refused (counted, logged). */
int  gt_gauth_check(const uint8_t *frame, int len);
/* "auth":{...} for the process's resource manager read. */
void gt_gauth_json(gt_json_t *j);

#endif
