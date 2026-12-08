/*
 * GridTrip: tiny JSON writer into a caller supplied buffer. No allocation.
 * Commas are inserted automatically; nesting up to GT_JSON_DEPTH. If the
 * buffer is too small the output is truncated and gt_json_ok() returns 0.
 *
 *   gt_json_t j; gt_json_init(&j, buf, sizeof buf);
 *   gt_json_obj(&j);  gt_json_key(&j, "a"); gt_json_int(&j, 1);  gt_json_end(&j);
 */
#ifndef GT_JSON_H
#define GT_JSON_H

#include <stdint.h>

#define GT_JSON_DEPTH 8

typedef struct {
    char *buf; int cap, len, ok;
    int depth;
    char first[GT_JSON_DEPTH];   /* 1 while no member has been written at that level */
    char close[GT_JSON_DEPTH];   /* '}' or ']' */
    int after_key;
} gt_json_t;

void gt_json_init(gt_json_t *j, char *buf, int cap);
void gt_json_obj(gt_json_t *j);
void gt_json_arr(gt_json_t *j);
void gt_json_end(gt_json_t *j);                    /* closes the innermost object or array */
void gt_json_key(gt_json_t *j, const char *k);
void gt_json_int(gt_json_t *j, int64_t v);
void gt_json_uint(gt_json_t *j, uint64_t v);
void gt_json_num(gt_json_t *j, double v, int decimals);   /* non finite values are written as null */
void gt_json_bool(gt_json_t *j, int v);
void gt_json_str(gt_json_t *j, const char *s);     /* escaped */
void gt_json_null(gt_json_t *j);
void gt_json_raw(gt_json_t *j, const char *s);     /* a complete JSON value */
int  gt_json_ok(const gt_json_t *j);
int  gt_json_len(const gt_json_t *j);

/* key + value shorthands */
#define GJ_INT(j, k, v)    do { gt_json_key(j, k); gt_json_int(j, v); } while (0)
#define GJ_UINT(j, k, v)   do { gt_json_key(j, k); gt_json_uint(j, v); } while (0)
#define GJ_NUM(j, k, v, d) do { gt_json_key(j, k); gt_json_num(j, v, d); } while (0)
#define GJ_BOOL(j, k, v)   do { gt_json_key(j, k); gt_json_bool(j, v); } while (0)
#define GJ_STR(j, k, v)    do { gt_json_key(j, k); gt_json_str(j, v); } while (0)

#endif
