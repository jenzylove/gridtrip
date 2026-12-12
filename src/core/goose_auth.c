/* GridTrip: GOOSE authentication trailer, see goose_auth.h. */
#include "goose_auth.h"

#include <stdio.h>
#include <string.h>

const char *gt_ga_result_name(gt_ga_result_t r)
{
    static const char *n[GT_GA_N] = { "ok", "not_goose", "no_mac", "bad_key", "bad_mac", "replay", "stale" };
    return (unsigned)r < GT_GA_N ? n[r] : "unknown";
}

int gt_ga_key_init(gt_ga_key_t *k, uint8_t key_id, const uint8_t *key, size_t len)
{
    memset(k, 0, sizeof *k);
    if (len < GT_GA_KEY_MIN || len > GT_GA_KEY_MAX) return -1;
    gt_hmac_init(&k->hmac, key, len);
    k->key_id = key_id;
    k->loaded = 1;
    return 0;
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int gt_ga_key_parse(gt_ga_key_t *k, const char *text, char *why, int why_len)
{
    const char *p = text;
    memset(k, 0, sizeof *k);
    for (;;) {                                   /* skip blank and comment lines */
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p != '#') break;
        while (*p && *p != '\n') p++;
    }
    if (*p < '0' || *p > '9') { snprintf(why, why_len, "The key file must start with a key id (0 to 255)."); return -1; }
    unsigned id = 0;
    while (*p >= '0' && *p <= '9') { id = id * 10 + (unsigned)(*p - '0'); if (id > 255) break; p++; }
    if (id > 255) { snprintf(why, why_len, "The key id must be 0 to 255."); return -1; }
    while (*p == ' ' || *p == '\t') p++;
    uint8_t key[GT_GA_KEY_MAX];
    size_t n = 0;
    while (hexval(p[0]) >= 0) {
        if (hexval(p[1]) < 0) { snprintf(why, why_len, "The key must be an even number of hex digits."); n = 0; goto fail; }
        if (n == sizeof key) { snprintf(why, why_len, "The key is longer than 64 bytes."); n = 0; goto fail; }
        key[n++] = (uint8_t)(hexval(p[0]) << 4 | hexval(p[1]));
        p += 2;
    }
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p) { snprintf(why, why_len, "The key file has something after the key."); goto fail; }
    if (n < GT_GA_KEY_MIN) { snprintf(why, why_len, "The key must be at least 16 bytes (32 hex digits)."); goto fail; }
    gt_ga_key_init(k, (uint8_t)id, key, n);
    { volatile uint8_t *v = key; for (size_t i = 0; i < sizeof key; i++) v[i] = 0; }
    return 0;
fail:
    { volatile uint8_t *v = key; for (size_t i = 0; i < sizeof key; i++) v[i] = 0; }
    return -1;
}

void gt_ga_key_wipe(gt_ga_key_t *k)
{
    gt_hmac_wipe(&k->hmac);
    k->loaded = 0;
}

int gt_ga_find_pdu(const uint8_t *f, int len, int *pdu_len)
{
    int h = 12;
    if (len < 14) return -1;
    if (f[12] == 0x81 && f[13] == 0x00) h += 4;           /* 802.1Q tag */
    if (len < h + 2 + 8) return -1;
    if (f[h] != 0x88 || f[h + 1] != 0xB8) return -1;        /* GOOSE EtherType */
    h += 2;
    int l = f[h + 2] << 8 | f[h + 3];                       /* Length: APPID .. end of APDU */
    if (l < 8 || h + l > len) return -1;
    *pdu_len = l;
    return h;
}

static void put64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (56 - 8 * i)); }
static uint64_t get64(const uint8_t *p) { uint64_t v = 0; for (int i = 0; i < 8; i++) v = v << 8 | p[i]; return v; }

int gt_ga_sign(const gt_ga_key_t *k, uint8_t *f, int len, int cap, uint64_t counter)
{
    int pl;
    int h = gt_ga_find_pdu(f, len, &pl);
    if (h < 0 || !k->loaded) return -1;
    int end = h + pl;
    if (end + GT_GA_TRAILER > cap) return -1;
    uint8_t *t = f + end;
    t[0] = GT_GA_TAG0; t[1] = GT_GA_TAG1; t[2] = GT_GA_VERSION; t[3] = k->key_id;
    put64(t + 4, counter);
    uint8_t mac[GT_SHA256_LEN];
    gt_hmac2(&k->hmac, f + h, (size_t)pl, t, GT_GA_HDR, mac);
    memcpy(t + GT_GA_HDR, mac, GT_GA_MAC);
    return end + GT_GA_TRAILER;
}

gt_ga_result_t gt_ga_verify(const gt_ga_key_t *k, gt_ga_rx_t *rx, const uint8_t *f, int len,
                            uint64_t now_us, uint64_t window_us, uint16_t *appid, uint64_t *counter)
{
    int pl;
    int h = gt_ga_find_pdu(f, len, &pl);
    if (h < 0) return GT_GA_NOT_GOOSE;
    uint16_t id = (uint16_t)(f[h] << 8 | f[h + 1]);
    if (appid) *appid = id;
    const uint8_t *t = f + h + pl;
    if (h + pl + GT_GA_TRAILER > len || t[0] != GT_GA_TAG0 || t[1] != GT_GA_TAG1) return GT_GA_NO_TRAILER;
    uint64_t c = get64(t + 4);
    if (counter) *counter = c;
    if (t[2] != GT_GA_VERSION || !k->loaded || t[3] != k->key_id) return GT_GA_BAD_KEY;
    uint8_t mac[GT_SHA256_LEN];
    gt_hmac2(&k->hmac, f + h, (size_t)pl, t, GT_GA_HDR, mac);
    uint8_t diff = 0;                                       /* constant time compare */
    for (int i = 0; i < GT_GA_MAC; i++) diff |= (uint8_t)(mac[i] ^ t[GT_GA_HDR + i]);
    if (diff) return GT_GA_BAD_MAC;
    int s = -1;
    for (int i = 0; i < rx->n; i++) if (rx->appid[i] == id) { s = i; break; }
    if (s >= 0 && c <= rx->last[s]) return GT_GA_REPLAY;
    if (window_us && (c > now_us + window_us || c + window_us < now_us)) return GT_GA_STALE;
    if (s < 0) {
        if (rx->n < GT_GA_SOURCES) s = rx->n++;
        else s = 0;                                         /* more senders than slots: reuse the first */
        rx->appid[s] = id;
    }
    rx->last[s] = c;
    return GT_GA_OK;
}
