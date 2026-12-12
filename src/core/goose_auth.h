/*
 * GridTrip: GOOSE message authentication in the spirit of IEC 62351-6.
 *
 * Every GOOSE frame the relay and the breaker send carries a security
 * trailer right after the GOOSE APDU, outside the APDU length in the GOOSE
 * header. That is where IEC 62351-6 puts its security extension, and it
 * keeps the frame parseable by any GOOSE receiver that does not know about
 * it (libiec61850 reads the header length and ignores what follows).
 *
 *   trailer (28 bytes)
 *     0   2  tag 0x62 0x06
 *     2   1  version 1
 *     3   1  key id
 *     4   8  counter, big endian: the sender's clock (CLOCK_REALTIME) in
 *            microseconds, kept strictly increasing per sender
 *    12  16  MAC: HMAC-SHA256 truncated to 128 bits (HMAC-SHA256-128) over
 *            the GOOSE PDU (APPID, Length, Reserved 1 and 2, APDU) followed
 *            by bytes 0..11 of the trailer
 *
 * The byte layout is GridTrip's own; it follows the 62351-6 approach
 * (MAC over the PDU, key id, freshness) but is not claimed to be byte
 * compatible with the standard's extension.
 *
 * A receiver accepts a frame only if the trailer is there, the key id and
 * MAC match, the counter is larger than the last one it accepted from the
 * same APPID (a replay of any earlier frame is refused) and, when a window
 * is set, the counter is within that window of the receiver's own clock (a
 * replay to a freshly restarted receiver is refused too).
 *
 * Plain C11, no OS calls: the host tests run it.
 */
#ifndef GT_GOOSE_AUTH_H
#define GT_GOOSE_AUTH_H

#include <stddef.h>
#include <stdint.h>

#include "sha256.h"

#define GT_GA_TAG0       0x62
#define GT_GA_TAG1       0x06
#define GT_GA_VERSION    1
#define GT_GA_HDR        12          /* tag, version, key id, counter */
#define GT_GA_MAC        16          /* HMAC-SHA256-128 */
#define GT_GA_TRAILER    (GT_GA_HDR + GT_GA_MAC)
#define GT_GA_KEY_MIN    16
#define GT_GA_KEY_MAX    64
#define GT_GA_SOURCES    8           /* APPIDs a receiver tracks counters for */

typedef struct {
    gt_hmac_key_t hmac;
    uint8_t key_id;
    int loaded;
} gt_ga_key_t;

typedef enum {
    GT_GA_OK = 0,
    GT_GA_NOT_GOOSE,     /* not a GOOSE frame or too short to be one: not judged */
    GT_GA_NO_TRAILER,    /* GOOSE without a security trailer */
    GT_GA_BAD_KEY,       /* trailer names another key id or version */
    GT_GA_BAD_MAC,       /* MAC does not match: forged or altered */
    GT_GA_REPLAY,        /* counter not above the last accepted one from this APPID */
    GT_GA_STALE,         /* counter outside the time window */
    GT_GA_N
} gt_ga_result_t;

typedef struct {
    uint16_t appid[GT_GA_SOURCES];
    uint64_t last[GT_GA_SOURCES];
    int n;
} gt_ga_rx_t;

const char *gt_ga_result_name(gt_ga_result_t r);

/* Key from bytes. Returns 0, or -1 for a key shorter than 16 or longer than 64 bytes. */
int  gt_ga_key_init(gt_ga_key_t *k, uint8_t key_id, const uint8_t *key, size_t len);
/* Key file text: "<key id 0..255> <key as 32 to 128 hex digits>", blank lines and
 * lines starting with # ignored. Returns 0, or -1 with a plain sentence in why. */
int  gt_ga_key_parse(gt_ga_key_t *k, const char *text, char *why, int why_len);
void gt_ga_key_wipe(gt_ga_key_t *k);

/* Locates the GOOSE PDU in an Ethernet frame (optional 802.1Q tag). Returns
 * the offset of APPID and sets *pdu_len (8 + APDU length from the header),
 * or -1 if this is not a well formed GOOSE frame. */
int  gt_ga_find_pdu(const uint8_t *frame, int len, int *pdu_len);

/* Appends the trailer after the PDU (anything after the PDU is replaced).
 * Returns the new frame length, or -1 if not GOOSE or cap is too small. */
int  gt_ga_sign(const gt_ga_key_t *k, uint8_t *frame, int len, int cap, uint64_t counter);

/* Checks a received frame. now_us is the receiver's clock in the counter's
 * units; window_us 0 turns the time window off. On GT_GA_OK the counter is
 * recorded for the frame's APPID. appid and counter are reported when known. */
gt_ga_result_t gt_ga_verify(const gt_ga_key_t *k, gt_ga_rx_t *rx, const uint8_t *frame, int len,
                            uint64_t now_us, uint64_t window_us, uint16_t *appid, uint64_t *counter);

#endif
