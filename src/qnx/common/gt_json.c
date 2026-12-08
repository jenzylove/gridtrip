/* GridTrip: tiny JSON writer, see gt_json.h. */
#include "gt_json.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static void put(gt_json_t *j, const char *s, int n)
{
    if (j->len + n >= j->cap) { j->ok = 0; n = j->cap - 1 - j->len; if (n < 0) n = 0; }
    memcpy(j->buf + j->len, s, (size_t)n);
    j->len += n;
    j->buf[j->len] = 0;
}

static void putc_(gt_json_t *j, char c) { put(j, &c, 1); }

/* Before any value or key: comma if needed. */
static void sep(gt_json_t *j)
{
    if (j->after_key) { j->after_key = 0; return; }
    if (j->depth > 0) {
        if (!j->first[j->depth - 1]) putc_(j, ',');
        j->first[j->depth - 1] = 0;
    }
}

void gt_json_init(gt_json_t *j, char *buf, int cap)
{
    memset(j, 0, sizeof(*j));
    j->buf = buf; j->cap = cap; j->ok = cap > 0;
    if (cap > 0) buf[0] = 0;
}

static void open_(gt_json_t *j, char o, char c)
{
    sep(j);
    putc_(j, o);
    if (j->depth < GT_JSON_DEPTH) { j->first[j->depth] = 1; j->close[j->depth] = c; j->depth++; }
    else j->ok = 0;
}

void gt_json_obj(gt_json_t *j) { open_(j, '{', '}'); }
void gt_json_arr(gt_json_t *j) { open_(j, '[', ']'); }

void gt_json_end(gt_json_t *j)
{
    if (j->depth == 0) { j->ok = 0; return; }
    j->depth--;
    putc_(j, j->close[j->depth]);
}

static void str_(gt_json_t *j, const char *s)
{
    putc_(j, '"');
    for (; s && *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { putc_(j, '\\'); putc_(j, (char)c); }
        else if (c == '\n') put(j, "\\n", 2);
        else if (c < 0x20) { char t[8]; int n = snprintf(t, sizeof t, "\\u%04x", c); put(j, t, n); }
        else putc_(j, (char)c);
    }
    putc_(j, '"');
}

void gt_json_key(gt_json_t *j, const char *k)
{
    sep(j);
    str_(j, k);
    putc_(j, ':');
    j->after_key = 1;
}

void gt_json_int(gt_json_t *j, int64_t v)
{
    char t[32]; int n = snprintf(t, sizeof t, "%" PRId64, v);
    sep(j); put(j, t, n);
}

void gt_json_uint(gt_json_t *j, uint64_t v)
{
    char t[32]; int n = snprintf(t, sizeof t, "%" PRIu64, v);
    sep(j); put(j, t, n);
}

void gt_json_num(gt_json_t *j, double v, int decimals)
{
    if (!isfinite(v)) { gt_json_null(j); return; }
    char t[48]; int n = snprintf(t, sizeof t, "%.*f", decimals, v);
    sep(j); put(j, t, n);
}

void gt_json_bool(gt_json_t *j, int v) { sep(j); if (v) put(j, "true", 4); else put(j, "false", 5); }
void gt_json_null(gt_json_t *j) { sep(j); put(j, "null", 4); }
void gt_json_str(gt_json_t *j, const char *s) { sep(j); str_(j, s); }
void gt_json_raw(gt_json_t *j, const char *s) { sep(j); put(j, s, (int)strlen(s)); }
int  gt_json_ok(const gt_json_t *j) { return j->ok && j->depth == 0; }
int  gt_json_len(const gt_json_t *j) { return j->len; }
