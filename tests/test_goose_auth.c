/* Unit tests: SHA-256, HMAC-SHA256 and the GOOSE authentication trailer
 * (src/core/sha256.c, src/core/goose_auth.c). Vectors from FIPS 180-4
 * examples and RFC 4231. */
#include "goose_auth.h"
#include "sha256.h"

#include <stdio.h>
#include <string.h>

static int g_run, g_fail;

#define CHECK(cond, ...) do {                                        \
        g_run++;                                                     \
        if (!(cond)) {                                               \
            g_fail++;                                                \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);              \
            printf(__VA_ARGS__);                                     \
            printf("\n");                                            \
        }                                                            \
    } while (0)

static void hex(const uint8_t *b, size_t n, char *out)
{
    for (size_t i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", b[i]);
}

static int unhex(const char *s, uint8_t *out)
{
    int n = 0;
    while (s[0] && s[1]) { unsigned v; sscanf(s, "%2x", &v); out[n++] = (uint8_t)v; s += 2; }
    return n;
}

static void test_sha256(void)
{
    struct { const char *msg; const char *want; } v[] = {
        { "", "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855" },
        { "abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad" },
        { "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
          "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1" },
    };
    char h[65];
    for (size_t k = 0; k < sizeof v / sizeof v[0]; k++) {
        uint8_t d[32];
        gt_sha256(v[k].msg, strlen(v[k].msg), d);
        hex(d, 32, h);
        CHECK(!strcmp(h, v[k].want), "sha256(\"%s\") = %s", v[k].msg, h);
    }
    /* one million 'a', fed in uneven pieces */
    gt_sha256_t c;
    gt_sha256_init(&c);
    char a[997];
    memset(a, 'a', sizeof a);
    size_t left = 1000000;
    while (left) { size_t n = left < sizeof a ? left : sizeof a; gt_sha256_update(&c, a, n); left -= n; }
    uint8_t d[32];
    gt_sha256_final(&c, d);
    hex(d, 32, h);
    CHECK(!strcmp(h, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"), "sha256(1e6 a) = %s", h);
}

static void test_hmac(void)
{
    /* RFC 4231 test cases 1, 2, 4 and 6 (131 byte key, hashed first) */
    struct { const char *key_hex; const char *data; int data_is_hex; const char *want; } v[] = {
        { "0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b", "Hi There", 0,
          "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7" },
        { "4a656665", "what do ya want for nothing?", 0,
          "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843" },
        { "0102030405060708090a0b0c0d0e0f10111213141516171819",
          "cdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcd", 1,
          "82558a389a443c0ea4cc819899f2083a85f0faa3e578f8077a2e3ff46729665b" },
        { "AA131",
          "Test Using Larger Than Block-Size Key - Hash Key First", 0,
          "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54" },
    };
    for (size_t k = 0; k < sizeof v / sizeof v[0]; k++) {
        uint8_t key[200], data[200], mac[32];
        int kl = strcmp(v[k].key_hex, "AA131") ? unhex(v[k].key_hex, key) : 131;
        if (kl == 131) memset(key, 0xaa, 131);
        int dl = v[k].data_is_hex ? unhex(v[k].data, data) : (int)strlen(v[k].data);
        if (!v[k].data_is_hex) memcpy(data, v[k].data, (size_t)dl);
        gt_hmac_key_t hk;
        gt_hmac_init(&hk, key, (size_t)kl);
        /* split the message across the two buffers to test gt_hmac2 */
        gt_hmac2(&hk, data, (size_t)dl / 3, data + dl / 3, (size_t)(dl - dl / 3), mac);
        char h[65];
        hex(mac, 32, h);
        CHECK(!strcmp(h, v[k].want), "RFC 4231 case %zu: %s", k, h);
    }
}

/* A GOOSE frame as libiec61850 builds it: dst, src, 802.1Q tag, EtherType,
 * APPID, Length, Reserved, then a (shortened) APDU. */
static int goose_frame(uint8_t *f, int vlan, uint16_t appid, uint8_t trip)
{
    static const uint8_t mac[12] = { 0x01, 0x0C, 0xCD, 0x01, 0x00, 0x01, 0x52, 0x54, 0x00, 0x51, 0xec, 0x02 };
    int n = 0;
    memcpy(f, mac, 12); n = 12;
    if (vlan) { f[n++] = 0x81; f[n++] = 0x00; f[n++] = 0x80; f[n++] = 0x00; }
    f[n++] = 0x88; f[n++] = 0xB8;
    int h = n;
    f[n++] = (uint8_t)(appid >> 8); f[n++] = (uint8_t)appid;
    n += 2;                                    /* length, below */
    f[n++] = 0; f[n++] = 0; f[n++] = 0; f[n++] = 0;
    const uint8_t apdu[] = { 0x61, 0x10, 0x80, 0x05, 'G', 'T', 'R', 'L', 'Y', 0xAB, 0x07, 0x83, 0x01, 0x00,
                             0x83, 0x01, 0x00, 0x83 };
    memcpy(f + n, apdu, sizeof apdu); n += sizeof apdu;
    f[n - 4] = trip;                           /* the first BOOLEAN */
    int l = n - h;
    f[h + 2] = (uint8_t)(l >> 8); f[h + 3] = (uint8_t)l;
    return n;
}

static void test_trailer(void)
{
    char why[128];
    gt_ga_key_t k, other;
    CHECK(gt_ga_key_parse(&k, "# GridTrip GOOSE key\n7 000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f\n", why, sizeof why) == 0,
          "key parse: %s", why);
    CHECK(k.key_id == 7, "key id %d", k.key_id);
    CHECK(gt_ga_key_parse(&other, "7 ff0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f", why, sizeof why) == 0, "other key");
    gt_ga_key_t bad;
    CHECK(gt_ga_key_parse(&bad, "1 abcd", why, sizeof why) == -1, "short key refused");
    CHECK(gt_ga_key_parse(&bad, "x 000102030405060708090a0b0c0d0e0f", why, sizeof why) == -1, "missing id refused");
    CHECK(gt_ga_key_parse(&bad, "1 000102030405060708090a0b0c0d0e0f0", why, sizeof why) == -1, "odd hex refused");
    CHECK(gt_ga_key_parse(&bad, "300 000102030405060708090a0b0c0d0e0f", why, sizeof why) == -1, "id above 255 refused");

    for (int vlan = 0; vlan <= 1; vlan++) {
        uint8_t f[256], g[256];
        int n = goose_frame(f, vlan, 0x0001, 1);
        int pl, h = gt_ga_find_pdu(f, n, &pl);
        CHECK(h == (vlan ? 18 : 14) && h + pl == n, "pdu at %d len %d", h, pl);
        int s = gt_ga_sign(&k, f, n, sizeof f, 1000);
        CHECK(s == n + GT_GA_TRAILER, "signed length %d", s);
        gt_ga_rx_t rx = { 0 };
        uint16_t app; uint64_t ctr;
        CHECK(gt_ga_verify(&k, &rx, f, s, 1000, 2000000, &app, &ctr) == GT_GA_OK && app == 1 && ctr == 1000, "valid frame accepted");
        CHECK(gt_ga_verify(&k, &rx, f, s, 1000, 2000000, NULL, NULL) == GT_GA_REPLAY, "same frame again is a replay");
        /* padding after the trailer (short frames padded to 60 bytes) does not matter */
        memcpy(g, f, (size_t)s); memset(g + s, 0, 20);
        gt_ga_rx_t rx2 = { 0 };
        CHECK(gt_ga_verify(&k, &rx2, g, s + 20, 1000, 0, NULL, NULL) == GT_GA_OK, "padded frame accepted");
        /* unsigned frame */
        int n2 = goose_frame(g, vlan, 0x0001, 1);
        gt_ga_rx_t rx3 = { 0 };
        CHECK(gt_ga_verify(&k, &rx3, g, n2, 1000, 0, NULL, NULL) == GT_GA_NO_TRAILER, "no trailer refused");
        /* trailer kept, trip bit flipped: forged */
        memcpy(g, f, (size_t)s);
        g[h + pl - 4] ^= 1;
        CHECK(gt_ga_verify(&k, &rx3, g, s, 1000, 0, NULL, NULL) == GT_GA_BAD_MAC, "altered APDU refused");
        /* APPID changed: forged */
        memcpy(g, f, (size_t)s);
        g[h + 1] = 0x02;
        CHECK(gt_ga_verify(&k, &rx3, g, s, 1000, 0, NULL, NULL) == GT_GA_BAD_MAC, "altered APPID refused");
        /* counter changed: forged */
        memcpy(g, f, (size_t)s);
        g[h + pl + 11] ^= 0x40;
        CHECK(gt_ga_verify(&k, &rx3, g, s, 1000, 0, NULL, NULL) == GT_GA_BAD_MAC, "altered counter refused");
        /* signed with another key of the same id */
        memcpy(g, f, (size_t)n);
        int s2 = gt_ga_sign(&other, g, n, sizeof g, 2000);
        CHECK(gt_ga_verify(&k, &rx3, g, s2, 2000, 0, NULL, NULL) == GT_GA_BAD_MAC, "wrong key refused");
        /* key id differs */
        gt_ga_key_t k9 = k; k9.key_id = 9;
        memcpy(g, f, (size_t)n);
        s2 = gt_ga_sign(&k9, g, n, sizeof g, 3000);
        CHECK(gt_ga_verify(&k, &rx3, g, s2, 3000, 0, NULL, NULL) == GT_GA_BAD_KEY, "other key id refused");
        /* later frame from the same sender accepted, an older one refused */
        memcpy(g, f, (size_t)n);
        s2 = gt_ga_sign(&k, g, n, sizeof g, 5000);
        CHECK(gt_ga_verify(&k, &rx, g, s2, 5000, 2000000, NULL, NULL) == GT_GA_OK, "newer frame accepted");
        CHECK(gt_ga_verify(&k, &rx, f, s, 5000, 2000000, NULL, NULL) == GT_GA_REPLAY, "older frame refused");
        /* fresh receiver (restarted): the time window catches an old capture */
        gt_ga_rx_t rx4 = { 0 };
        CHECK(gt_ga_verify(&k, &rx4, f, s, 1000 + 3000000, 2000000, NULL, NULL) == GT_GA_STALE, "old capture refused by the window");
        CHECK(gt_ga_verify(&k, &rx4, f, s, 1000 + 1999999, 2000000, NULL, NULL) == GT_GA_OK, "inside the window accepted");
        /* counters are per APPID */
        memcpy(g, f, (size_t)n);
        g[h + 1] = 0x11;
        s2 = gt_ga_sign(&k, g, n, sizeof g, 1000);
        CHECK(gt_ga_verify(&k, &rx, g, s2, 1000, 0, NULL, NULL) == GT_GA_OK, "second sender has its own counter");
        /* sign room check */
        memcpy(g, f, (size_t)n);
        CHECK(gt_ga_sign(&k, g, n, n + GT_GA_TRAILER - 1, 1) == -1, "no room for the trailer");
    }
    uint8_t sv[64] = { 0x01, 0x0C, 0xCD, 0x04, 0, 1, 0, 0, 0, 0, 0, 0, 0x88, 0xBA };
    gt_ga_rx_t rx = { 0 };
    CHECK(gt_ga_verify(&k, &rx, sv, sizeof sv, 0, 0, NULL, NULL) == GT_GA_NOT_GOOSE, "SV is not judged");
    gt_ga_key_wipe(&k);
    CHECK(!k.loaded, "wiped");
}

int main(void)
{
    printf("test_goose_auth\n");
    test_sha256();
    test_hmac();
    test_trailer();
    printf("test_goose_auth: %d checks, %d failed\n", g_run, g_fail);
    return g_fail ? 1 : 0;
}
