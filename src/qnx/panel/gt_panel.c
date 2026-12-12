/*
 * gt-panel: the GridTrip front panel server.
 *
 * One process, one poll() loop, HTTP/1.1 with keep alive, no third party
 * libraries. It serves the static front panel and a small JSON API over the
 * resource managers of the other GridTrip processes:
 *
 *   GET  /api/state          {"relay":..,"plant":..,"breaker":..,"relay2":..|null,"breaker2":..|null,"relay_b":..|null,"parts":{..}}
 *   GET  /api/events         Server Sent Events, one data: line per relay event; R2 (events2) and the
 *                            standby relay (events-b) are merged in when present, tagged "src":"2" / "b"
 *   GET  /api/records        list of COMTRADE records, newest first
 *   GET  /api/records/<name> one record parsed to JSON arrays
 *   POST /api/plant          {"cmd":"..."} written to <dev>/plant
 *   POST /api/relay          {"cmd":"..."} written to <dev>/relay
 *   POST /api/breaker        {"cmd":"..."} written to <dev>/breaker
 *
 * Every error answer carries a plain sentence in "message" for the panel to
 * show as it is; no error codes reach the user.
 *
 * The relay event stream is read by one helper thread (blocking reads are
 * fine there, whatever the resource manager does) into a ring of recent
 * lines; the poll loop is woken through a pipe and fans the lines out to
 * every connected event stream. A new stream first gets the recent lines so
 * a panel opened after a fault still shows it.
 *
 * Paths are flags, so the same binary runs on the Linux host against a
 * directory of files and a FIFO during development:
 *
 *   gt-panel [-p port] [-a bind_addr] [-w www_dir] [-d dev_dir] [-r records_dir]
 *
 * It is not in any deadline path and runs at normal priority.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#ifdef __QNX__
#include <sys/slog2.h>
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

/* ------------------------------------------------------------------ limits */

#define MAX_CONN        64
#define IN_MAX          16384      /* request head plus body */
#define BODY_MAX        4096
#define OUT_MAX         (16u << 20) /* largest single response */
#define DEV_READ_MAX    65536      /* one /dev/gridtrip read */
#define STATIC_MAX      (8u << 20)
#define CFG_MAX         16384
#define DAT_MAX         (8u << 20)
#define REC_ROWS_MAX    40000
#define REC_LIST_MAX    200
#define EV_RING         256        /* recent event lines kept */
#define EV_LINE_MAX     1024
#define SSE_BACKLOG_MAX (1u << 20) /* a client further behind is dropped */
#define IDLE_MS         30000
#define SSE_PING_MS     15000
#define CMD_MAX         160

/* ----------------------------------------------------------------- config */

static struct {
    int port;
    const char *bind;
    const char *www;
    const char *dev;
    const char *records;
} cfg = { 8080, "0.0.0.0", "/data/gridtrip/www", "/dev/gridtrip", "/data/gridtrip/records" };

static volatile sig_atomic_t g_stop;

/* ---------------------------------------------------------------- logging */

#ifdef __QNX__
static slog2_buffer_t g_slog;
static int g_slog_ok;
#endif

static void logf_(const char *fmt, ...)
{
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
#ifdef __QNX__
    if (g_slog_ok)
        slog2c(g_slog, 0, SLOG2_INFO, line);
#endif
    fprintf(stderr, "gt-panel: %s\n", line);
}

static void log_init(void)
{
#ifdef __QNX__
    slog2_buffer_set_config_t c;
    memset(&c, 0, sizeof c);
    c.buffer_set_name = "gt-panel";
    c.num_buffers = 1;
    c.verbosity_level = SLOG2_INFO;
    c.buffer_config[0].buffer_name = "main";
    c.buffer_config[0].num_pages = 4;
    g_slog_ok = slog2_register(&c, &g_slog, 0) == 0;
#endif
}

/* ---------------------------------------------------------------- buffers */

typedef struct {
    char *p;
    size_t n, cap;
    int oom;
} buf_t;

static int buf_reserve(buf_t *b, size_t extra)
{
    if (b->oom)
        return -1;
    if (b->n + extra + 1 <= b->cap)
        return 0;
    size_t want = b->cap ? b->cap : 4096;
    while (want < b->n + extra + 1)
        want *= 2;
    if (want > OUT_MAX + 4096) {
        b->oom = 1;
        return -1;
    }
    char *q = realloc(b->p, want);
    if (!q) {
        b->oom = 1;
        return -1;
    }
    b->p = q;
    b->cap = want;
    return 0;
}

static void buf_put(buf_t *b, const void *s, size_t n)
{
    if (buf_reserve(b, n) != 0)
        return;
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = '\0';
}

static void buf_str(buf_t *b, const char *s) { buf_put(b, s, strlen(s)); }

static void buf_printf(buf_t *b, const char *fmt, ...)
{
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (k < 0)
        return;
    if ((size_t)k < sizeof tmp) {
        buf_put(b, tmp, (size_t)k);
        return;
    }
    if (buf_reserve(b, (size_t)k) != 0)
        return;
    va_start(ap, fmt);
    vsnprintf(b->p + b->n, (size_t)k + 1, fmt, ap);
    va_end(ap);
    b->n += (size_t)k;
}

static void buf_json_str(buf_t *b, const char *s)
{
    buf_put(b, "\"", 1);
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            char e[2] = { '\\', (char)c };
            buf_put(b, e, 2);
        } else if (c < 0x20) {
            buf_printf(b, "\\u%04x", c);
        } else {
            buf_put(b, s, 1);
        }
    }
    buf_put(b, "\"", 1);
}

static void buf_free(buf_t *b)
{
    free(b->p);
    memset(b, 0, sizeof *b);
}

/* Reads a whole file (or device) into b, at most max bytes. 0 ok, -1 with errno. */
static int read_file(const char *path, buf_t *b, size_t max)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    for (;;) {
        if (buf_reserve(b, 4096) != 0) {
            close(fd);
            errno = EFBIG;
            return -1;
        }
        ssize_t k = read(fd, b->p + b->n, b->cap - b->n - 1);
        if (k < 0) {
            if (errno == EINTR)
                continue;
            int e = errno;
            close(fd);
            errno = e;
            return -1;
        }
        if (k == 0)
            break;
        b->n += (size_t)k;
        b->p[b->n] = '\0';
        if (b->n > max) {
            close(fd);
            errno = EFBIG;
            return -1;
        }
    }
    close(fd);
    if (!b->p)
        buf_reserve(b, 1);
    if (b->p)
        b->p[b->n] = '\0';
    return 0;
}

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* --------------------------------------------------------- event reader */

static struct {
    pthread_mutex_t mu;
    char line[EV_RING][EV_LINE_MAX];
    uint64_t seq;      /* number of lines ever pushed; line k lives at k % EV_RING */
    int ok;            /* events device open */
    int wake_w;        /* pipe write end */
} ev = { .mu = PTHREAD_MUTEX_INITIALIZER };

/* Pushes one event line; src (R2 "2", standby relay "b") is added as the line's first member,
 * {"src":"2",...}, so the panel can tell the streams apart. NULL keeps the line as it is. */
static void ev_push(const char *s, size_t n, const char *src)
{
    while (n && (s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t'))
        n--;
    while (n && (*s == ' ' || *s == '\t')) {
        s++;
        n--;
    }
    if (!n || *s != '{')   /* only JSON objects go on the wire */
        return;
    char tag[24] = "";
    if (src)
        snprintf(tag, sizeof tag, "\"src\":\"%s\"%s", src, (n > 2 && s[1] != '}') ? "," : "");
    size_t tl = strlen(tag);
    if (n + tl >= EV_LINE_MAX)
        return;
    pthread_mutex_lock(&ev.mu);
    char *d = ev.line[ev.seq % EV_RING];
    d[0] = '{';
    memcpy(d + 1, tag, tl);
    memcpy(d + 1 + tl, s + 1, n - 1);
    d[n + tl] = '\0';
    ev.seq++;
    pthread_mutex_unlock(&ev.mu);
}

static void ev_wake(void)
{
    char c = 1;
    ssize_t k = write(ev.wake_w, &c, 1);
    (void)k;
}

static void sleep_ms(int ms)
{
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

/* One reader per event stream: the relay's own (events), and when present R2's
 * (events2, sectionalised feeder) and the standby relay's (events-b). A missing
 * optional stream is retried every second in its own thread; the poll loop never
 * waits for any of them. */
typedef struct {
    const char *node;  /* under cfg.dev */
    const char *src;   /* tag added to each line, NULL for the relay's own */
    int optional;      /* absent on a single relay system: no log line, no status */
} ev_src_t;
static const ev_src_t ev_srcs[3] = { { "events", NULL, 0 }, { "events2", "2", 1 }, { "events-b", "b", 1 } };

static void *ev_thread(void *arg)
{
    const ev_src_t *es = arg;
    char path[512];
    snprintf(path, sizeof path, "%s/%s", cfg.dev, es->node);
    char acc[EV_LINE_MAX * 4];
    size_t an = 0;
    int was_ok = -1;
    while (!g_stop) {
        int fd = open(path, O_RDONLY);
        if (fd < 0) {
            if (was_ok != 0 && (!es->optional || was_ok == 1))
                logf_("relay events not available at %s", path);
            was_ok = 0;
            if (!es->optional) { ev.ok = 0; ev_wake(); }
            sleep_ms(1000);
            continue;
        }
        if (was_ok != 1)
            logf_("relay events open at %s", path);
        was_ok = 1;
        if (!es->optional) { ev.ok = 1; ev_wake(); }
        an = 0;
        while (!g_stop) {
            ssize_t k = read(fd, acc + an, sizeof acc - an);
            if (k < 0) {
                if (errno == EINTR)
                    continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    sleep_ms(20);
                    continue;
                }
                break;   /* the relay went away: reopen */
            }
            if (k == 0) {          /* nothing new (cursor at end, or no FIFO writer) */
                sleep_ms(20);
                struct stat st;
                if (stat(path, &st) != 0)
                    break;
                continue;
            }
            an += (size_t)k;
            size_t start = 0;
            int pushed = 0;
            for (size_t i = 0; i < an; i++) {
                if (acc[i] == '\n') {
                    ev_push(acc + start, i - start, es->src);
                    start = i + 1;
                    pushed = 1;
                }
            }
            if (start)
                memmove(acc, acc + start, an - start);
            an -= start;
            if (an == sizeof acc)  /* a line longer than we keep: drop it */
                an = 0;
            if (pushed)
                ev_wake();
        }
        close(fd);
        if (!es->optional) { ev.ok = 0; ev_wake(); }
    }
    return NULL;
}

/* ------------------------------------------------------------ connections */

typedef struct {
    int fd;
    char in[IN_MAX + 1];
    size_t in_n;
    buf_t out;
    size_t out_off;
    int close_after;
    int sse;
    uint64_t sse_seq;
    int64_t last_ms;
    int64_t ping_ms;
    char peer[64];
} conn_t;

static conn_t conns[MAX_CONN];

static void conn_close(conn_t *c)
{
    if (c->fd >= 0)
        close(c->fd);
    buf_free(&c->out);
    memset(c, 0, sizeof *c);
    c->fd = -1;
}

static const char *status_text(int code)
{
    switch (code) {
    case 200: return "OK";
    case 204: return "No Content";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 413: return "Payload Too Large";
    case 422: return "Unprocessable Entity";
    case 500: return "Internal Server Error";
    case 503: return "Service Unavailable";
    }
    return "Error";
}

static void respond(conn_t *c, int code, const char *ctype, const char *extra_hdr,
                    const void *body, size_t n, int head_only)
{
    buf_printf(&c->out,
               "HTTP/1.1 %d %s\r\n"
               "Content-Type: %s\r\n"
               "Content-Length: %zu\r\n"
               "X-Content-Type-Options: nosniff\r\n"
               "%s"
               "Connection: %s\r\n\r\n",
               code, status_text(code), ctype, n, extra_hdr ? extra_hdr : "",
               c->close_after ? "close" : "keep-alive");
    if (!head_only && n)
        buf_put(&c->out, body, n);
}

static void respond_json(conn_t *c, int code, const buf_t *b)
{
    respond(c, code, "application/json; charset=utf-8", "Cache-Control: no-store\r\n",
            b->p ? b->p : "", b->n, 0);
}

static void respond_msg(conn_t *c, int code, const char *sentence)
{
    buf_t b = {0};
    buf_printf(&b, "{\"ok\":%s,\"message\":", code < 300 ? "true" : "false");
    buf_json_str(&b, sentence);
    buf_str(&b, "}");
    respond_json(c, code, &b);
    buf_free(&b);
}

/* ------------------------------------------------------------- /api/state */

typedef struct {
    const char *key;
    const char *name;  /* for sentences */
} part_t;

static const part_t parts[3] = {
    { "relay", "relay" },
    { "plant", "plant" },
    { "breaker", "breaker" },
};

/* A device read is embedded only if it looks like one JSON object. */
static int looks_like_object(const char *s, size_t n, size_t *b0, size_t *b1)
{
    size_t i = 0, j = n;
    while (i < j && (s[i] == ' ' || s[i] == '\n' || s[i] == '\r' || s[i] == '\t'))
        i++;
    while (j > i && (s[j - 1] == ' ' || s[j - 1] == '\n' || s[j - 1] == '\r' || s[j - 1] == '\t' || s[j - 1] == '\0'))
        j--;
    if (j - i < 2 || s[i] != '{' || s[j - 1] != '}')
        return 0;
    /* braces balance outside strings, and nothing follows the object */
    int depth = 0, in_str = 0, esc = 0;
    for (size_t k = i; k < j; k++) {
        char ch = s[k];
        if (in_str) {
            if (esc) esc = 0;
            else if (ch == '\\') esc = 1;
            else if (ch == '"') in_str = 0;
            continue;
        }
        if (ch == '"') in_str = 1;
        else if (ch == '{' || ch == '[') depth++;
        else if (ch == '}' || ch == ']') {
            if (--depth < 0) return 0;
            if (depth == 0 && k != j - 1) return 0;
        }
    }
    if (depth != 0 || in_str)
        return 0;
    *b0 = i;
    *b1 = j;
    return 1;
}

static void api_state(conn_t *c)
{
    buf_t out = {0};
    buf_str(&out, "{");
    char notes[3][200];
    int up[3];
    for (int i = 0; i < 3; i++) {
        char path[512];
        snprintf(path, sizeof path, "%s/%s", cfg.dev, parts[i].key);
        buf_t b = {0};
        size_t b0 = 0, b1 = 0;
        up[i] = 0;
        notes[i][0] = '\0';
        if (read_file(path, &b, DEV_READ_MAX) != 0) {
            if (errno == ENOENT || errno == ENXIO || errno == ESRCH || errno == ECONNREFUSED)
                snprintf(notes[i], sizeof notes[i], "The %s process is not running.", parts[i].name);
            else if (errno == EACCES || errno == EPERM)
                snprintf(notes[i], sizeof notes[i], "The panel is not allowed to read the %s.", parts[i].name);
            else
                snprintf(notes[i], sizeof notes[i], "The %s is not answering.", parts[i].name);
        } else if (!looks_like_object(b.p, b.n, &b0, &b1)) {
            snprintf(notes[i], sizeof notes[i], "The %s sent a status the panel cannot read.", parts[i].name);
        } else {
            up[i] = 1;
        }
        buf_printf(&out, "%s\"%s\":", i ? "," : "", parts[i].key);
        if (up[i])
            buf_put(&out, b.p + b0, b1 - b0);
        else
            buf_str(&out, "null");
        buf_free(&b);
    }
    /* Sectionalised feeder (docs/SPEC_RUNTIME.md): R2 and Q2's breaker IED, embedded
     * when their nodes exist, else null (a single breaker feeder has neither) */
    /* and the standby relay of a hot standby pair (relay-b), as "relay_b" */
    static const char *const extra[3][2] = { { "relay2", "relay2" }, { "breaker2", "breaker2" }, { "relay_b", "relay-b" } };
    for (int i = 0; i < 3; i++) {
        char path[512];
        snprintf(path, sizeof path, "%s/%s", cfg.dev, extra[i][1]);
        buf_t b = {0};
        size_t b0 = 0, b1 = 0;
        buf_printf(&out, ",\"%s\":", extra[i][0]);
        if (read_file(path, &b, DEV_READ_MAX) == 0 && looks_like_object(b.p, b.n, &b0, &b1)) buf_put(&out, b.p + b0, b1 - b0);
        else buf_str(&out, "null");
        buf_free(&b);
    }
    buf_str(&out, ",\"parts\":{");
    for (int i = 0; i < 3; i++) {
        buf_printf(&out, "%s\"%s\":{\"up\":%s,\"message\":", i ? "," : "", parts[i].key, up[i] ? "true" : "false");
        buf_json_str(&out, notes[i]);
        buf_str(&out, "}");
    }
    buf_printf(&out, ",\"events\":{\"up\":%s,\"message\":", ev.ok ? "true" : "false");
    buf_json_str(&out, ev.ok ? "" : "The relay event stream is not running.");
    buf_str(&out, "}}");
    struct timespec rt;
    clock_gettime(CLOCK_REALTIME, &rt);
    buf_printf(&out, ",\"server_unix_ms\":%lld}", (long long)rt.tv_sec * 1000 + rt.tv_nsec / 1000000);
    if (out.oom)
        respond_msg(c, 500, "The panel ran out of memory building the status.");
    else
        respond_json(c, 200, &out);
    buf_free(&out);
}

/* ------------------------------------------------------------ /api/events */

static int sse_fill(conn_t *c);

static void sse_start(conn_t *c)
{
    c->close_after = 0;
    buf_str(&c->out,
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/event-stream\r\n"
            "Cache-Control: no-store\r\n"
            "X-Accel-Buffering: no\r\n"
            "Connection: keep-alive\r\n\r\n"
            "retry: 1500\n\n");
    c->sse = 1;
    pthread_mutex_lock(&ev.mu);
    c->sse_seq = ev.seq > EV_RING ? ev.seq - EV_RING : 0;
    pthread_mutex_unlock(&ev.mu);
    c->ping_ms = now_ms();
    sse_fill(c);
}

static int sse_fill(conn_t *c)
{
    int added = 0;
    pthread_mutex_lock(&ev.mu);
    if (ev.seq > EV_RING && c->sse_seq < ev.seq - EV_RING)
        c->sse_seq = ev.seq - EV_RING;   /* fell behind the ring; skip */
    while (c->sse_seq < ev.seq) {
        buf_str(&c->out, "data: ");
        buf_str(&c->out, ev.line[c->sse_seq % EV_RING]);
        buf_str(&c->out, "\n\n");
        c->sse_seq++;
        added = 1;
    }
    pthread_mutex_unlock(&ev.mu);
    return added;
}

/* ----------------------------------------------------------- /api/records */

static int name_ok(const char *s)
{
    size_t n = strlen(s);
    if (n == 0 || n > 96 || s[0] == '.')
        return 0;
    for (size_t i = 0; i < n; i++) {
        char ch = s[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
              ch == '-' || ch == '_' || ch == '.'))
            return 0;
    }
    return strstr(s, "..") == NULL;
}

typedef struct {
    char name[100];
    time_t mtime;
    off_t bytes;
} rec_ent_t;

static int rec_cmp(const void *a, const void *b)
{
    const rec_ent_t *x = a, *y = b;
    if (x->mtime != y->mtime)
        return x->mtime < y->mtime ? 1 : -1;
    size_t lx = strlen(x->name), ly = strlen(y->name);   /* "-10" after "-9" */
    if (lx != ly)
        return lx < ly ? 1 : -1;
    return -strcmp(x->name, y->name);
}

static void api_records(conn_t *c)
{
    DIR *d = opendir(cfg.records);
    if (!d) {
        if (errno == ENOENT) {
            buf_t b = {0};
            buf_str(&b, "{\"records\":[]}");
            respond_json(c, 200, &b);
            buf_free(&b);
        } else {
            respond_msg(c, 503, "The panel cannot read the record folder.");
        }
        return;
    }
    rec_ent_t *ents = calloc(1024, sizeof *ents);
    int n = 0;
    struct dirent *de;
    while (ents && (de = readdir(d)) != NULL && n < 1024) {
        size_t l = strlen(de->d_name);
        if (l < 5 || l >= sizeof ents[0].name || strcmp(de->d_name + l - 4, ".cfg") != 0)
            continue;
        char base[100];
        memcpy(base, de->d_name, l - 4);
        base[l - 4] = '\0';
        if (!name_ok(base))
            continue;
        char p[700];
        struct stat st;
        snprintf(p, sizeof p, "%s/%s.dat", cfg.records, base);
        if (stat(p, &st) != 0)
            continue;   /* still being written, or broken */
        snprintf(ents[n].name, sizeof ents[n].name, "%s", base);
        ents[n].mtime = st.st_mtime;
        ents[n].bytes = st.st_size;
        n++;
    }
    closedir(d);
    if (!ents) {
        respond_msg(c, 500, "The panel ran out of memory listing records.");
        return;
    }
    qsort(ents, (size_t)n, sizeof *ents, rec_cmp);
    buf_t b = {0};
    buf_str(&b, "{\"records\":[");
    for (int i = 0; i < n && i < REC_LIST_MAX; i++) {
        buf_str(&b, i ? ",{\"name\":" : "{\"name\":");
        buf_json_str(&b, ents[i].name);
        buf_printf(&b, ",\"mtime\":%lld,\"bytes\":%lld}", (long long)ents[i].mtime, (long long)ents[i].bytes);
    }
    buf_str(&b, "]}");
    respond_json(c, 200, &b);
    buf_free(&b);
    free(ents);
}

/* splits s in place at sep, up to max fields; returns count */
static int split(char *s, char sep, char **f, int max)
{
    int n = 0;
    f[n++] = s;
    for (char *p = s; *p && n < max; p++) {
        if (*p == sep) {
            *p = '\0';
            f[n++] = p + 1;
        }
    }
    return n;
}

static char *next_line(char **cur)
{
    char *s = *cur;
    if (!s || !*s)
        return NULL;
    char *e = s;
    while (*e && *e != '\n')
        e++;
    if (*e) {
        *e = '\0';
        *cur = e + 1;
    } else {
        *cur = e;
    }
    size_t l = strlen(s);
    while (l && (s[l - 1] == '\r' || s[l - 1] == ' '))
        s[--l] = '\0';
    return s;
}

static int64_t days_from_civil(int y, unsigned m, unsigned d)
{
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (int64_t)era * 146097 + (int64_t)doe - 719468;
}

/* "dd/mm/yyyy,hh:mm:ss.ssssss" to Unix microseconds; -1 if unreadable */
static int64_t comtrade_time_us(const char *s)
{
    int dd, mo, yy, hh, mi;
    double ss;
    if (sscanf(s, "%d/%d/%d,%d:%d:%lf", &dd, &mo, &yy, &hh, &mi, &ss) != 6)
        return -1;
    if (mo < 1 || mo > 12 || dd < 1 || dd > 31 || hh < 0 || hh > 23 || mi < 0 || mi > 59 || ss < 0 || ss >= 61)
        return -1;
    int64_t days = days_from_civil(yy, (unsigned)mo, (unsigned)dd);
    return ((days * 86400 + hh * 3600 + mi * 60) * 1000000LL) + (int64_t)(ss * 1e6 + 0.5);
}

#define REC_AN 3
#define REC_DG 4

static void api_record(conn_t *c, const char *name)
{
    if (!name_ok(name)) {
        respond_msg(c, 404, "There is no record with that name.");
        return;
    }
    char p[700];
    buf_t cfgb = {0}, datb = {0};
    snprintf(p, sizeof p, "%s/%s.cfg", cfg.records, name);
    if (read_file(p, &cfgb, CFG_MAX) != 0) {
        buf_free(&cfgb);
        respond_msg(c, 404, errno == EFBIG ? "That record's description file is too large to read."
                                           : "There is no record with that name.");
        return;
    }
    snprintf(p, sizeof p, "%s/%s.dat", cfg.records, name);
    if (read_file(p, &datb, DAT_MAX) != 0) {
        buf_free(&cfgb);
        buf_free(&datb);
        respond_msg(c, 404, errno == EFBIG ? "That record is too large to show." : "That record has no data file yet.");
        return;
    }

    /* --- .cfg (C37.111-1999 ASCII) */
    const char *bad = NULL;
    char station[80] = "", device[80] = "";
    char an_name[REC_AN][32], dg_name[REC_DG][32];
    double an_a[REC_AN], an_b[REC_AN];
    double fs = 0, f0 = 0;
    int64_t t_first = -1, t_trig = -1;
    long nrows_cfg = 0;
    int n_an = 0, n_dg = 0;
    {
        char *cur = cfgb.p;
        char *ln = next_line(&cur);
        char *f[16];
        if (!ln) { bad = "That record's description file is empty."; goto parsed; }
        int k = split(ln, ',', f, 16);
        snprintf(station, sizeof station, "%s", f[0]);
        if (k > 1) snprintf(device, sizeof device, "%s", f[1]);
        ln = next_line(&cur);
        if (!ln) { bad = "That record's description file is cut short."; goto parsed; }
        k = split(ln, ',', f, 16);
        if (k < 3) { bad = "That record's channel count line is not readable."; goto parsed; }
        int tot = atoi(f[0]);
        n_an = atoi(f[1]);
        n_dg = atoi(f[2]);
        if (tot != n_an + n_dg || n_an < 1 || n_an > REC_AN || n_dg < 0 || n_dg > REC_DG) {
            bad = "That record has a channel layout the panel does not show.";
            goto parsed;
        }
        for (int i = 0; i < n_an; i++) {
            ln = next_line(&cur);
            if (!ln) { bad = "That record's description file is cut short."; goto parsed; }
            k = split(ln, ',', f, 16);
            if (k < 7) { bad = "An analog channel line in that record is not readable."; goto parsed; }
            snprintf(an_name[i], sizeof an_name[i], "%s", f[1]);
            an_a[i] = atof(f[5]);
            an_b[i] = atof(f[6]);
        }
        for (int i = 0; i < n_dg; i++) {
            ln = next_line(&cur);
            if (!ln) { bad = "That record's description file is cut short."; goto parsed; }
            k = split(ln, ',', f, 16);
            snprintf(dg_name[i], sizeof dg_name[i], "%s", k > 1 ? f[1] : "");
        }
        ln = next_line(&cur);
        f0 = ln ? atof(ln) : 0;
        ln = next_line(&cur);               /* nrates */
        int nrates = ln ? atoi(ln) : 0;
        if (nrates < 1) { bad = "That record has no sample rate."; goto parsed; }
        ln = next_line(&cur);
        if (!ln) { bad = "That record's description file is cut short."; goto parsed; }
        k = split(ln, ',', f, 4);
        fs = atof(f[0]);
        nrows_cfg = k > 1 ? atol(f[1]) : 0;
        for (int i = 1; i < nrates; i++)
            next_line(&cur);
        ln = next_line(&cur);
        t_first = ln ? comtrade_time_us(ln) : -1;
        ln = next_line(&cur);
        t_trig = ln ? comtrade_time_us(ln) : -1;
        ln = next_line(&cur);
        if (!ln || strncmp(ln, "ASCII", 5) != 0) { bad = "The panel only reads ASCII records."; goto parsed; }
    }
parsed:
    if (bad) {
        buf_free(&cfgb);
        buf_free(&datb);
        respond_msg(c, 422, bad);
        return;
    }

    /* --- .dat rows */
    int cap = nrows_cfg > 0 && nrows_cfg <= REC_ROWS_MAX ? (int)nrows_cfg : REC_ROWS_MAX;
    long long *tus = malloc(sizeof *tus * (size_t)cap);
    float *an = malloc(sizeof *an * (size_t)cap * REC_AN);
    unsigned char *dg = malloc((size_t)cap * REC_DG);
    int rows = 0;
    if (!tus || !an || !dg) {
        free(tus); free(an); free(dg);
        buf_free(&cfgb);
        buf_free(&datb);
        respond_msg(c, 500, "The panel ran out of memory reading the record.");
        return;
    }
    {
        char *cur = datb.p, *ln, *f[16];
        while ((ln = next_line(&cur)) != NULL && rows < cap) {
            if (!*ln)
                continue;
            int k = split(ln, ',', f, 16);
            if (k < 2 + n_an + n_dg)
                continue;
            tus[rows] = atoll(f[1]);
            for (int i = 0; i < n_an; i++) {
                long raw = atol(f[2 + i]);
                an[rows * REC_AN + i] = raw == 99999 ? 0.0f : (float)(an_a[i] * (double)raw + an_b[i]);
            }
            for (int i = 0; i < n_dg; i++)
                dg[rows * REC_DG + i] = (unsigned char)(atoi(f[2 + n_an + i]) ? 1 : 0);
            rows++;
        }
    }
    buf_free(&datb);

    buf_t b = {0};
    buf_str(&b, "{\"name\":");
    buf_json_str(&b, name);
    buf_str(&b, ",\"station\":");
    buf_json_str(&b, station);
    buf_str(&b, ",\"device\":");
    buf_json_str(&b, device);
    buf_printf(&b, ",\"f0\":%g,\"fs\":%g,\"rows\":%d", f0, fs, rows);
    if (t_first >= 0)
        buf_printf(&b, ",\"start_unix_us\":%lld", (long long)t_first);
    if (t_first >= 0 && t_trig >= 0)
        buf_printf(&b, ",\"trigger_us\":%lld", (long long)(t_trig - t_first));
    buf_str(&b, ",\"analog\":[");
    for (int i = 0; i < n_an; i++) {
        if (i) buf_str(&b, ",");
        buf_json_str(&b, an_name[i]);
    }
    buf_str(&b, "],\"digital\":[");
    for (int i = 0; i < n_dg; i++) {
        if (i) buf_str(&b, ",");
        buf_json_str(&b, dg_name[i]);
    }
    buf_str(&b, "],\"t_us\":[");
    for (int r = 0; r < rows; r++)
        buf_printf(&b, r ? ",%lld" : "%lld", tus[r]);
    buf_str(&b, "]");
    /* analog channels by lower case name (ia, ib, ic), digital likewise */
    static const char *const dg_key_default[REC_DG] = { "trip", "close", "brk", "bf" };
    for (int i = 0; i < n_an; i++) {
        char key[sizeof an_name[0]];
        size_t kn = 0;
        for (; an_name[i][kn] && kn + 1 < sizeof key; kn++) {
            char ch = an_name[i][kn];
            key[kn] = (ch >= 'A' && ch <= 'Z') ? (char)(ch - 'A' + 'a') : ch;
        }
        key[kn] = '\0';
        if (!name_ok(key)) snprintf(key, sizeof key, "a%d", i + 1);
        buf_printf(&b, ",\"%s\":[", key);
        for (int r = 0; r < rows; r++)
            buf_printf(&b, r ? ",%.1f" : "%.1f", (double)an[r * REC_AN + i]);
        buf_str(&b, "]");
    }
    for (int i = 0; i < n_dg; i++) {
        const char *key = dg_key_default[i];
        if (strcmp(dg_name[i], "TRIP") == 0) key = "trip";
        else if (strcmp(dg_name[i], "CLOSE") == 0) key = "close";
        else if (strcmp(dg_name[i], "BRK_CLOSED") == 0) key = "brk";
        else if (strcmp(dg_name[i], "BF_TRIP") == 0) key = "bf";
        buf_printf(&b, ",\"%s\":[", key);
        for (int r = 0; r < rows; r++)
            buf_put(&b, r ? (dg[r * REC_DG + i] ? ",1" : ",0") : (dg[r * REC_DG + i] ? "1" : "0"), r ? 2 : 1);
        buf_str(&b, "]");
    }
    buf_str(&b, "}");
    free(tus); free(an); free(dg);
    buf_free(&cfgb);
    if (b.oom)
        respond_msg(c, 500, "That record is too large to show.");
    else
        respond_json(c, 200, &b);
    buf_free(&b);
}

/* -------------------------------------------------------------- commands */

/* Pulls the "cmd" string out of a small JSON body. 0 ok. */
static int body_cmd(const char *body, size_t n, char *cmd, size_t cap)
{
    const char *p = body, *end = body + n;
    const char *k = NULL;
    for (const char *q = p; q + 5 <= end; q++)
        if (memcmp(q, "\"cmd\"", 5) == 0) { k = q + 5; break; }
    if (!k)
        return -1;
    while (k < end && (*k == ' ' || *k == '\t' || *k == '\n' || *k == '\r')) k++;
    if (k >= end || *k != ':') return -1;
    k++;
    while (k < end && (*k == ' ' || *k == '\t' || *k == '\n' || *k == '\r')) k++;
    if (k >= end || *k != '"') return -1;
    k++;
    size_t o = 0;
    while (k < end && *k != '"') {
        char ch = *k++;
        if (ch == '\\') {
            if (k >= end) return -1;
            ch = *k++;
            if (ch != '"' && ch != '\\' && ch != '/') return -1;   /* no control escapes in a command */
        }
        if (o + 1 >= cap) return -1;
        cmd[o++] = ch;
    }
    if (k >= end) return -1;
    cmd[o] = '\0';
    return 0;
}

static int cmd_ok(const char *s)
{
    size_t n = strlen(s);
    if (n == 0 || n > CMD_MAX)
        return 0;
    for (size_t i = 0; i < n; i++) {
        char ch = s[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
              ch == ' ' || ch == '.' || ch == '_' || ch == '-' || ch == '+' || ch == '[' || ch == ']'))
            return 0;
    }
    return 1;
}

/* Copies the JSON string at s (just after its opening quote) into out. */
static void json_str_at(const char *s, const char *end, char *out, size_t cap)
{
    size_t o = 0;
    while (s < end && *s != '"' && o + 1 < cap) {
        char ch = *s++;
        if (ch == '\\' && s < end) {
            ch = *s++;
            if (ch == 'n' || ch == 't' || ch == 'r') ch = ' ';
            else if (ch == 'u') { ch = '?'; s += 4; if (s > end) break; }
        }
        out[o++] = ch;
    }
    out[o] = '\0';
}

/* The resource managers report the last command's result in the node read as
 * "cmd":{"n":..,"ok":..,"text":"..","msg":".."}. Fills text and msg; 0 if found. */
static int last_cmd_result(int part, char *text, size_t tcap, char *msg, size_t mcap)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s", cfg.dev, parts[part].key);
    buf_t b = {0};
    int rc = -1;
    text[0] = msg[0] = '\0';
    if (read_file(path, &b, DEV_READ_MAX) == 0 && b.p) {
        const char *k = strstr(b.p, "\"cmd\":{");
        if (k) {
            const char *end = strchr(k + 7, '}');
            if (!end) end = b.p + b.n;
            const char *t = strstr(k, "\"text\":\"");
            const char *m = strstr(k, "\"msg\":\"");
            if (t && t < end) json_str_at(t + 8, end, text, tcap);
            if (m && m < end) { json_str_at(m + 7, end, msg, mcap); rc = 0; }
        }
    }
    buf_free(&b);
    return rc;
}

static void api_cmd(conn_t *c, int part, const char *body, size_t n)
{
    char cmd[CMD_MAX + 8];
    if (body_cmd(body, n, cmd, sizeof cmd) != 0 || !cmd_ok(cmd)) {
        respond_msg(c, 400, "The panel sent a command it could not read. Reload the page and try again.");
        return;
    }
    char path[512];
    snprintf(path, sizeof path, "%s/%s", cfg.dev, parts[part].key);
    char msg[240];
    int fd = open(path, O_WRONLY | O_APPEND);
    int err = 0;
    if (fd < 0) {
        err = errno;
    } else {
        char line[CMD_MAX + 4];
        int l = snprintf(line, sizeof line, "%s\n", cmd);
        ssize_t w;
        do { w = write(fd, line, (size_t)l); } while (w < 0 && errno == EINTR);
        if (w < 0) err = errno;
        else if (w != l) err = EIO;
        if (close(fd) != 0 && !err && errno != EINTR) err = errno;
    }
    char rtext[200], rmsg[240];
    int have = (!err || err == EINVAL) && last_cmd_result(part, rtext, sizeof rtext, rmsg, sizeof rmsg) == 0 &&
               strcmp(rtext, cmd) == 0 && rmsg[0];
    if (!err) {
        logf_("%s <- %s (from %s)", parts[part].key, cmd, c->peer);
        respond_msg(c, 200, have ? rmsg : "Done.");
        return;
    }
    logf_("%s <- %s refused: %s", parts[part].key, cmd, strerror(err));
    int code = 503;
    switch (err) {
    case ENOENT: case ENXIO: case ESRCH: case ECONNREFUSED: case EBADF:
        snprintf(msg, sizeof msg, "The %s process is not running, so nothing was changed.", parts[part].name);
        break;
    case EACCES: case EPERM:
        code = 403;
        snprintf(msg, sizeof msg, "The security policy does not let the panel change the %s.", parts[part].name);
        break;
    case EINVAL:
        code = 422;
        if (have)
            snprintf(msg, sizeof msg, "%s", rmsg);
        else if (part == 0)
            snprintf(msg, sizeof msg, "The relay refused that value. It must keep its settings consistent and in range.");
        else
            snprintf(msg, sizeof msg, "The %s did not accept that command.", parts[part].name);
        break;
    case EBUSY: case EAGAIN:
        snprintf(msg, sizeof msg, "The %s is busy. Try again in a moment.", parts[part].name);
        break;
    default:
        snprintf(msg, sizeof msg, "The command could not be delivered to the %s.", parts[part].name);
    }
    respond_msg(c, code, msg);
}

/* ---------------------------------------------------------------- static */

static const char *ctype_for(const char *path)
{
    const char *e = strrchr(path, '.');
    if (!e) return "application/octet-stream";
    if (!strcmp(e, ".html")) return "text/html; charset=utf-8";
    if (!strcmp(e, ".css")) return "text/css; charset=utf-8";
    if (!strcmp(e, ".js")) return "text/javascript; charset=utf-8";
    if (!strcmp(e, ".json")) return "application/json; charset=utf-8";
    if (!strcmp(e, ".svg")) return "image/svg+xml";
    if (!strcmp(e, ".png")) return "image/png";
    if (!strcmp(e, ".ico")) return "image/x-icon";
    if (!strcmp(e, ".woff2")) return "font/woff2";
    if (!strcmp(e, ".txt")) return "text/plain; charset=utf-8";
    return "application/octet-stream";
}

static void serve_static(conn_t *c, const char *upath, int head_only)
{
    if (upath[0] != '/' || strstr(upath, "..") || strchr(upath, '\\') || strlen(upath) > 200) {
        respond_msg(c, 404, "That page does not exist.");
        return;
    }
    for (const char *q = upath; *q; q++) {
        unsigned char ch = (unsigned char)*q;
        if (ch < 0x21 || ch > 0x7e || ch == '%') {
            respond_msg(c, 404, "That page does not exist.");
            return;
        }
    }
    char path[512];
    snprintf(path, sizeof path, "%s%s", cfg.www, strcmp(upath, "/") == 0 ? "/index.html" : upath);
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        respond_msg(c, 404, "That page does not exist.");
        return;
    }
    buf_t b = {0};
    if (read_file(path, &b, STATIC_MAX) != 0) {
        buf_free(&b);
        respond_msg(c, 500, "The panel could not read that file.");
        return;
    }
    const char *ct = ctype_for(path);
    const char *cache = strstr(ct, "font/") ? "Cache-Control: max-age=31536000, immutable\r\n" : "Cache-Control: no-cache\r\n";
    respond(c, 200, ct, cache, b.p, b.n, head_only);
    buf_free(&b);
}

/* --------------------------------------------------------------- routing */

static int hdr_value(const char *head, const char *name, char *out, size_t cap)
{
    size_t nl = strlen(name);
    const char *p = strstr(head, "\r\n");
    while (p && p[2]) {
        p += 2;
        if (strncasecmp(p, name, nl) == 0 && p[nl] == ':') {
            const char *v = p + nl + 1;
            while (*v == ' ' || *v == '\t') v++;
            const char *e = strstr(v, "\r\n");
            size_t l = e ? (size_t)(e - v) : strlen(v);
            if (l >= cap) l = cap - 1;
            memcpy(out, v, l);
            out[l] = '\0';
            return 1;
        }
        p = strstr(p, "\r\n");
    }
    return 0;
}

/* Commands only from the panel's own page. A browser always sends Origin on a
 * cross site POST, so a page elsewhere cannot drive the relay through a
 * visitor's browser: the Origin, when present, must name this panel (the
 * Host the request came to) or a loopback address (the panel is meant to be
 * reached through an ssh tunnel, for example localhost:8091 to the target's
 * 127.0.0.1:8080). JSON only, which a plain HTML form cannot send. */
static int is_loopback_host(const char *h, size_t n)
{
    return (n == 9 && !strncasecmp(h, "localhost", 9)) || (n == 9 && !strncmp(h, "127.0.0.1", 9)) ||
           (n == 5 && !strncmp(h, "[::1]", 5));
}

static int post_allowed(conn_t *c)
{
    char v[256];
    if (!hdr_value(c->in, "Content-Type", v, sizeof v) || strncasecmp(v, "application/json", 16) != 0 ||
        (v[16] && v[16] != ';' && v[16] != ' ')) {
        respond_msg(c, 415, "The panel only takes commands sent by its own page.");
        return 0;
    }
    if (!hdr_value(c->in, "Origin", v, sizeof v)) return 1;      /* not a browser, or same origin GET style client */
    const char *h = strstr(v, "://");
    if (!h) { respond_msg(c, 403, "The panel only takes commands from its own page."); return 0; }
    h += 3;
    size_t hl = strcspn(h, ":/");                               /* host part of the Origin */
    if (is_loopback_host(h, hl)) return 1;
    char host[256];
    if (hdr_value(c->in, "Host", host, sizeof host) && strcasecmp(h, host) == 0) return 1;
    logf_("refused a command from another site (Origin %s, from %s)", v, c->peer);
    respond_msg(c, 403, "The panel only takes commands from its own page.");
    return 0;
}

/* Handles one complete request if present. Returns 1 if handled, 0 if more bytes are needed. */
static int handle_request(conn_t *c)
{
    c->in[c->in_n] = '\0';
    char *he = strstr(c->in, "\r\n\r\n");
    if (!he) {
        if (c->in_n >= IN_MAX) {
            c->close_after = 1;
            respond_msg(c, 413, "The request was too large.");
            c->in_n = 0;
            return 1;
        }
        return 0;
    }
    size_t head_len = (size_t)(he - c->in) + 4;
    he[2] = '\0';   /* keep one CRLF so header scanning works */

    char method[8], target[256], version[16];
    if (sscanf(c->in, "%7s %255s %15s", method, target, version) != 3) {
        c->close_after = 1;
        respond_msg(c, 400, "The request could not be read.");
        c->in_n = 0;
        return 1;
    }
    char v[64];
    size_t clen = 0;
    if (hdr_value(c->in, "Content-Length", v, sizeof v)) {
        long l = atol(v);
        if (l < 0 || l > BODY_MAX) {
            c->close_after = 1;
            respond_msg(c, 413, "The request was too large.");
            c->in_n = 0;
            return 1;
        }
        clen = (size_t)l;
    }
    if (head_len + clen > c->in_n)
        return 0;   /* body still arriving */
    if (strcmp(version, "HTTP/1.0") == 0)
        c->close_after = 1;
    if (hdr_value(c->in, "Connection", v, sizeof v)) {
        if (strcasecmp(v, "close") == 0) c->close_after = 1;
        else if (strcasecmp(v, "keep-alive") == 0) c->close_after = 0;
    }
    char *q = strchr(target, '?');
    if (q) *q = '\0';
    const char *body = c->in + head_len;

    int is_get = !strcmp(method, "GET"), is_head = !strcmp(method, "HEAD"), is_post = !strcmp(method, "POST");
    if (!strncmp(target, "/api/", 5)) {
        if (is_get && !strcmp(target, "/api/state")) api_state(c);
        else if (is_get && !strcmp(target, "/api/events")) sse_start(c);
        else if (is_get && !strcmp(target, "/api/records")) api_records(c);
        else if (is_get && !strncmp(target, "/api/records/", 13)) api_record(c, target + 13);
        else if (is_post && (!strcmp(target, "/api/relay") || !strcmp(target, "/api/plant") || !strcmp(target, "/api/breaker"))) {
            if (post_allowed(c))
                api_cmd(c, !strcmp(target, "/api/relay") ? 0 : !strcmp(target, "/api/plant") ? 1 : 2, body, clen);
        }
        else respond_msg(c, 404, "The panel has no such function.");
    } else if (is_get || is_head) {
        serve_static(c, target, is_head);
    } else {
        respond_msg(c, 405, "The panel does not take that kind of request here.");
    }

    size_t used = head_len + clen;
    memmove(c->in, c->in + used, c->in_n - used);
    c->in_n -= used;
    return 1;
}

/* ------------------------------------------------------------------ main */

static void on_signal(int s)
{
    (void)s;
    g_stop = 1;
}

static void usage(void)
{
    fprintf(stderr,
            "usage: gt-panel [-p port] [-a bind_addr] [-w www_dir] [-d dev_dir] [-r records_dir]\n"
            "  defaults: -p 8080 -a 0.0.0.0 -w /data/gridtrip/www -d /dev/gridtrip -r /data/gridtrip/records\n");
}

static int set_nonblock(int fd)
{
    int fl = fcntl(fd, F_GETFL, 0);
    return fl < 0 ? -1 : fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

int main(int argc, char **argv)
{
    int o;
    while ((o = getopt(argc, argv, "p:a:w:d:r:h")) != -1) {
        switch (o) {
        case 'p': cfg.port = atoi(optarg); break;
        case 'a': cfg.bind = optarg; break;
        case 'w': cfg.www = optarg; break;
        case 'd': cfg.dev = optarg; break;
        case 'r': cfg.records = optarg; break;
        default: usage(); return o == 'h' ? 0 : 2;
        }
    }
    if (cfg.port <= 0 || cfg.port > 65535) {
        usage();
        return 2;
    }
    log_init();

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    int ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls < 0) {
        logf_("socket: %s", strerror(errno));
        return 1;
    }
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof sin);
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)cfg.port);
    if (inet_pton(AF_INET, cfg.bind, &sin.sin_addr) != 1) {
        logf_("bad bind address %s", cfg.bind);
        return 2;
    }
    if (bind(ls, (struct sockaddr *)&sin, sizeof sin) != 0 || listen(ls, 32) != 0) {
        logf_("cannot listen on %s:%d: %s", cfg.bind, cfg.port, strerror(errno));
        return 1;
    }
    set_nonblock(ls);

    int wake[2];
    if (pipe(wake) != 0) {
        logf_("pipe: %s", strerror(errno));
        return 1;
    }
    set_nonblock(wake[0]);
    set_nonblock(wake[1]);
    ev.wake_w = wake[1];
    for (int i = 0; i < 3; i++) {
        pthread_t th;
        if (pthread_create(&th, NULL, ev_thread, (void *)&ev_srcs[i]) != 0) {
            logf_("cannot start the event reader for %s", ev_srcs[i].node);
            if (i == 0) return 1;
            continue;
        }
        pthread_detach(th);
    }

    for (int i = 0; i < MAX_CONN; i++)
        conns[i].fd = -1;
    logf_("serving %s on %s:%d, devices %s, records %s", cfg.www, cfg.bind, cfg.port, cfg.dev, cfg.records);

    struct pollfd pf[MAX_CONN + 2];
    int map[MAX_CONN + 2];
    while (!g_stop) {
        int n = 0;
        pf[n].fd = ls; pf[n].events = POLLIN; pf[n].revents = 0; map[n++] = -1;
        pf[n].fd = wake[0]; pf[n].events = POLLIN; pf[n].revents = 0; map[n++] = -2;
        for (int i = 0; i < MAX_CONN; i++) {
            conn_t *c = &conns[i];
            if (c->fd < 0) continue;
            pf[n].fd = c->fd;
            pf[n].events = (short)(POLLIN | (c->out.n > c->out_off ? POLLOUT : 0));
            pf[n].revents = 0;
            map[n++] = i;
        }
        int r = poll(pf, (nfds_t)n, 1000);
        if (r < 0) {
            if (errno == EINTR) continue;
            logf_("poll: %s", strerror(errno));
            break;
        }
        int64_t t = now_ms();
        for (int k = 0; k < n; k++) {
            if (!pf[k].revents) continue;
            if (map[k] == -1) {
                for (;;) {
                    struct sockaddr_in pa;
                    socklen_t pl = sizeof pa;
                    int fd = accept(ls, (struct sockaddr *)&pa, &pl);
                    if (fd < 0) break;
                    int slot = -1;
                    for (int i = 0; i < MAX_CONN; i++) if (conns[i].fd < 0) { slot = i; break; }
                    if (slot < 0) { close(fd); continue; }
                    set_nonblock(fd);
                    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
                    conn_t *c = &conns[slot];
                    memset(c, 0, sizeof *c);
                    c->fd = fd;
                    c->last_ms = t;
                    inet_ntop(AF_INET, &pa.sin_addr, c->peer, sizeof c->peer);
                }
            } else if (map[k] == -2) {
                char tmp[256];
                while (read(wake[0], tmp, sizeof tmp) > 0) {}
                for (int i = 0; i < MAX_CONN; i++)
                    if (conns[i].fd >= 0 && conns[i].sse)
                        sse_fill(&conns[i]);
            } else {
                conn_t *c = &conns[map[k]];
                if (pf[k].revents & (POLLERR | POLLNVAL)) { conn_close(c); continue; }
                if (pf[k].revents & (POLLIN | POLLHUP)) {
                    ssize_t got = 0;
                    if (c->in_n < IN_MAX)
                        got = read(c->fd, c->in + c->in_n, IN_MAX - c->in_n);
                    else {
                        char sink[512];
                        got = read(c->fd, sink, sizeof sink);   /* SSE clients send nothing more */
                        if (got > 0 && c->sse) got = 1;
                    }
                    if (got == 0 || (got < 0 && errno != EAGAIN && errno != EINTR)) { conn_close(c); continue; }
                    if (got > 0 && !(c->sse || c->in_n >= IN_MAX)) c->in_n += (size_t)got;
                    c->last_ms = t;
                    if (!c->sse)
                        while (!c->sse && c->in_n && handle_request(c) && !c->close_after) {}
                    if (c->sse) c->in_n = 0;
                }
                if (c->fd >= 0 && c->out.oom) { conn_close(c); continue; }
                if (c->fd >= 0 && c->out.n > c->out_off) {
                    ssize_t w = send(c->fd, c->out.p + c->out_off, c->out.n - c->out_off, MSG_NOSIGNAL);
                    if (w < 0 && errno != EAGAIN && errno != EINTR) { conn_close(c); continue; }
                    if (w > 0) { c->out_off += (size_t)w; c->last_ms = t; }
                    if (c->out_off == c->out.n) {
                        c->out.n = c->out_off = 0;
                        if (c->close_after && !c->sse) { conn_close(c); continue; }
                    }
                }
            }
        }
        /* timers: idle close, SSE pings, slow SSE consumers */
        for (int i = 0; i < MAX_CONN; i++) {
            conn_t *c = &conns[i];
            if (c->fd < 0) continue;
            if (c->sse) {
                if (c->out.n - c->out_off > SSE_BACKLOG_MAX) { conn_close(c); continue; }
                if (t - c->ping_ms >= SSE_PING_MS) {
                    buf_str(&c->out, ": ping\n\n");
                    c->ping_ms = t;
                }
            } else if (t - c->last_ms > IDLE_MS && c->out.n == c->out_off) {
                conn_close(c);
            }
        }
    }
    logf_("stopping");
    for (int i = 0; i < MAX_CONN; i++)
        if (conns[i].fd >= 0) conn_close(&conns[i]);
    close(ls);
    return 0;
}
