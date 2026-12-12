/*
 * GridTrip: SHA-256 (FIPS 180-4) and HMAC-SHA256 (RFC 2104), self contained,
 * no allocation. Used to authenticate GOOSE (gt_auth.h). Plain C11, no OS
 * calls, so the host tests check it against the published test vectors.
 */
#ifndef GT_SHA256_H
#define GT_SHA256_H

#include <stddef.h>
#include <stdint.h>

#define GT_SHA256_LEN   32
#define GT_SHA256_BLOCK 64

typedef struct {
    uint32_t h[8];
    uint64_t total;            /* bytes hashed so far */
    uint8_t  buf[GT_SHA256_BLOCK];
    size_t   nbuf;
} gt_sha256_t;

void gt_sha256_init(gt_sha256_t *c);
void gt_sha256_update(gt_sha256_t *c, const void *data, size_t len);
void gt_sha256_final(gt_sha256_t *c, uint8_t out[GT_SHA256_LEN]);
void gt_sha256(const void *data, size_t len, uint8_t out[GT_SHA256_LEN]);

/* HMAC-SHA256 with the key's inner and outer pad already hashed, so each
 * message costs only its own blocks plus one outer block. */
typedef struct {
    gt_sha256_t inner, outer;  /* states after hashing key^ipad, key^opad */
} gt_hmac_key_t;

void gt_hmac_init(gt_hmac_key_t *k, const uint8_t *key, size_t key_len);
/* MAC over the concatenation of two buffers (either may be empty). */
void gt_hmac2(const gt_hmac_key_t *k, const void *a, size_t alen, const void *b, size_t blen,
              uint8_t out[GT_SHA256_LEN]);
void gt_hmac_wipe(gt_hmac_key_t *k);

#endif
