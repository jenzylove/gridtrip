/*
 * gt-ied: the relay's IEC 61850 MMS server (IEC 61850-8-1), read only.
 *
 * A substation relay is also an IED that SCADA and engineering tools browse
 * over MMS. gt-ied serves the relay R1 that way: any IEC 61850 client can
 * connect (TCP 102 by default), browse the model, read the protection state,
 * the settings, the phase currents and the breaker position, and enable a
 * report that arrives when the relay trips.
 *
 * Design: a separate process, not a thread in gt-relay. It reads the relay
 * and the breaker the way the front panel does, through their resource
 * managers (/dev/gridtrip/relay, /dev/gridtrip/breaker, /dev/gridtrip/events),
 * so the relay's sample thread, its priorities and its CPU are untouched: no
 * TCP stack, no MMS decoding, no allocation in the relay process, and a
 * crashed or hostile MMS connection cannot reach the protection loop. It
 * runs under its own security type (gt_ied_t in security/gridtrip.policy)
 * that may listen on TCP and read the GridTrip nodes, and holds no write
 * permission: settings stay with the operator role, the breaker with the
 * gt_breaker operate permission.
 *
 *   events thread   blocks on /dev/gridtrip/events; a PICKUP, TRIP, BF_TRIP
 *                   or RECLOSE line updates Str and Op at once, so a report
 *                   goes out on the trip itself, not on the next poll.
 *   main            polls /dev/gridtrip/relay and /dev/gridtrip/breaker every
 *                   -t ms (default 50) and updates every value.
 *   libiec61850     its own MMS server thread (IedServer_start).
 *
 * Model (dynamic model API), IED GTRELAY01, logical device LD0, so the
 * object names sit beside the relay's GOOSE control block
 * GTRELAY01LD0/LLN0$GO$Trip:
 *
 *   LLN0    Mod Beh Health NamPlt, data set Events, unbuffered report
 *           control block EventsRCB01 (data change and GI)
 *   LPHD1   PhyNam PhyHealth Proxy
 *   PIOC1   instantaneous overcurrent (50): Str Op, StrVal, OpDlTmms
 *   PTOC1   time overcurrent (51): Str Op, StrVal, TmMult, TmACrv
 *   RBRF1   breaker failure (50BF): OpEx, DetValA, FailTmms
 *   RREC1   auto reclose (79): Op (the close pulse), AutoRecSt, ShotCnt
 *   MMXU1   A (phase currents, fundamental RMS)
 *   XCBR1   Pos (status only, no control), OpCnt: the feeder breaker
 *   XCBR2   Pos: the upstream breaker (opened by 50BF)
 *
 * Usage: gt-ied [-p port] [-t poll_ms] [-v]
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "iec61850_server.h"
#include "iec61850_dynamic_model.h"
#include "iec61850_cdc.h"
#include "hal_time.h"

#include "gt_rt.h"

#define DEV_RELAY   "/dev/gridtrip/relay"
#define DEV_BREAKER "/dev/gridtrip/breaker"
#define DEV_EVENTS  "/dev/gridtrip/events"

static int opt_port = 102, opt_poll_ms = 50;
static IedServer srv;

/* ---------------- tiny JSON field lookup (the nodes are flat, keys known) ---------------- */

static const char *jfind(const char *b, const char *key)
{
    if (!b) return NULL;
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\":", key);
    const char *p = strstr(b, pat);
    return p ? p + strlen(pat) : NULL;
}
static double jnum(const char *b, const char *key, double dflt)
{
    const char *p = jfind(b, key);
    if (!p || *p == 'n') return dflt;
    char *e;
    double v = strtod(p, &e);
    return e == p ? dflt : v;
}
static int jarr3(const char *b, const char *key, double out[3])
{
    const char *p = jfind(b, key);
    if (!p || *p != '[') return -1;
    p++;
    for (int k = 0; k < 3; k++) {
        char *e;
        out[k] = strtod(p, &e);
        if (e == p) return -1;
        p = e;
        if (*p == ',') p++;
    }
    return 0;
}
static int jstr(const char *b, const char *key, char *out, int len)
{
    const char *p = jfind(b, key);
    if (!p || *p != '"') return -1;
    p++;
    int n = 0;
    while (*p && *p != '"' && n < len - 1) out[n++] = *p++;
    out[n] = 0;
    return 0;
}

static int read_node(const char *path, char *buf, int cap)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    int n = 0;
    for (;;) {
        ssize_t r = read(fd, buf + n, (size_t)(cap - 1 - n));
        if (r <= 0) break;
        n += (int)r;
        if (n >= cap - 1) break;
    }
    close(fd);
    buf[n] = 0;
    return n > 0 ? n : -1;
}

/* ---------------- model ---------------- */

typedef struct {
    DataAttribute *general, *ph[3], *t;
} act_t;

static struct {
    DataAttribute *lln0_health, *phy_health;
    act_t pioc_str, pioc_op, ptoc_str, ptoc_op, rbrf_op, rrec_op;
    DataAttribute *pioc_strval, *pioc_dl, *ptoc_strval, *ptoc_tm, *ptoc_crv, *rbrf_strval, *rbrf_tm;
    DataAttribute *rrec_st, *rrec_st_t, *rrec_shot, *rrec_shot_t;
    DataAttribute *mmxu_mag[3], *mmxu_t, *mmxu_q[3];
    DataAttribute *xcbr_pos, *xcbr_pos_t, *xcbr_cnt, *xcbr_cnt_t;
    DataAttribute *xcbr2_pos, *xcbr2_pos_t;
} m;

static DataAttribute *da(ModelNode *n, const char *path)
{
    DataAttribute *a = (DataAttribute *)ModelNode_getChild(n, path);
    if (!a) { GT_LOGE("model: %s missing", path); fprintf(stderr, "gt-ied: model attribute %s missing\n", path); exit(1); }
    return a;
}

static void act_bind(act_t *a, DataObject *d, int phases)
{
    a->general = da((ModelNode *)d, "general");
    a->t = da((ModelNode *)d, "t");
    for (int k = 0; k < 3; k++) a->ph[k] = phases ? da((ModelNode *)d, k == 0 ? "phsA" : k == 1 ? "phsB" : "phsC") : NULL;
}

static void std_ln(LogicalNode *ln)
{
    CDC_ENS_create("Mod", (ModelNode *)ln, 0);
    CDC_ENS_create("Beh", (ModelNode *)ln, 0);
    CDC_ENS_create("Health", (ModelNode *)ln, 0);
}

static DataAttribute *ln_value(LogicalNode *ln, const char *doname, const char *attr)
{
    return da((ModelNode *)ModelNode_getChild((ModelNode *)ln, doname), attr);
}

static IedModel *build_model(LogicalNode **lns, int *nln)
{
    IedModel *model = IedModel_create("GTRELAY01");
    LogicalDevice *ld = LogicalDevice_create("LD0", model);

    LogicalNode *lln0 = LogicalNode_create("LLN0", ld);
    std_ln(lln0);
    CDC_LPL_create("NamPlt", (ModelNode *)lln0, CDC_OPTION_AC_LN0_M | CDC_OPTION_DESC);

    LogicalNode *lphd = LogicalNode_create("LPHD1", ld);
    CDC_DPL_create("PhyNam", (ModelNode *)lphd, CDC_OPTION_DPL_MODEL | CDC_OPTION_DPL_SWREV);
    CDC_ENS_create("PhyHealth", (ModelNode *)lphd, 0);
    CDC_SPS_create("Proxy", (ModelNode *)lphd, 0);

    LogicalNode *pioc = LogicalNode_create("PIOC1", ld);
    std_ln(pioc);
    DataObject *pioc_str = CDC_ACD_create("Str", (ModelNode *)pioc, CDC_OPTION_PHASES_ABC);
    DataObject *pioc_op = CDC_ACT_create("Op", (ModelNode *)pioc, CDC_OPTION_PHASES_ABC);
    CDC_ASG_create("StrVal", (ModelNode *)pioc, 0, false);
    CDC_ING_create("OpDlTmms", (ModelNode *)pioc, 0);

    LogicalNode *ptoc = LogicalNode_create("PTOC1", ld);
    std_ln(ptoc);
    DataObject *ptoc_str = CDC_ACD_create("Str", (ModelNode *)ptoc, CDC_OPTION_PHASES_ABC);
    DataObject *ptoc_op = CDC_ACT_create("Op", (ModelNode *)ptoc, CDC_OPTION_PHASES_ABC);
    CDC_ASG_create("StrVal", (ModelNode *)ptoc, 0, false);
    CDC_ASG_create("TmMult", (ModelNode *)ptoc, 0, false);
    /* TmACrv, CDC CURVE (IEC 61850-7-3): setCharact as the standard's enumeration */
    DataObject *crv = DataObject_create("TmACrv", (ModelNode *)ptoc, 0);
    DataAttribute_create("setCharact", (ModelNode *)crv, IEC61850_ENUMERATED, IEC61850_FC_SP, TRG_OPT_DATA_CHANGED, 0, 0);

    LogicalNode *rbrf = LogicalNode_create("RBRF1", ld);
    std_ln(rbrf);
    DataObject *rbrf_op = CDC_ACT_create("OpEx", (ModelNode *)rbrf, 0);
    CDC_ASG_create("DetValA", (ModelNode *)rbrf, 0, false);
    CDC_ING_create("FailTmms", (ModelNode *)rbrf, 0);

    LogicalNode *rrec = LogicalNode_create("RREC1", ld);
    std_ln(rrec);
    DataObject *rrec_op = CDC_ACT_create("Op", (ModelNode *)rrec, 0);
    CDC_ENS_create("AutoRecSt", (ModelNode *)rrec, 0);
    CDC_INS_create("ShotCnt", (ModelNode *)rrec, 0);

    LogicalNode *mmxu = LogicalNode_create("MMXU1", ld);
    std_ln(mmxu);
    CDC_WYE_create("A", (ModelNode *)mmxu, 0);

    LogicalNode *xcbr = LogicalNode_create("XCBR1", ld);
    std_ln(xcbr);
    CDC_DPC_create("Pos", (ModelNode *)xcbr, 0, CDC_CTL_MODEL_NONE);   /* status only: no MMS control */
    CDC_INS_create("OpCnt", (ModelNode *)xcbr, 0);

    LogicalNode *xcbr2 = LogicalNode_create("XCBR2", ld);
    std_ln(xcbr2);
    CDC_DPC_create("Pos", (ModelNode *)xcbr2, 0, CDC_CTL_MODEL_NONE);

    /* Data set and unbuffered report control blocks: everything a trip changes. bufTm 10 ms,
     * so the general and phase attributes of one change leave in one report. */
    DataSet *ds = DataSet_create("Events", lln0);
    static const char *members[] = {
        "PIOC1$ST$Str", "PIOC1$ST$Op", "PTOC1$ST$Str", "PTOC1$ST$Op", "RBRF1$ST$OpEx",
        "RREC1$ST$Op", "RREC1$ST$AutoRecSt", "XCBR1$ST$Pos", "XCBR1$ST$OpCnt", "XCBR2$ST$Pos",
    };
    for (unsigned k = 0; k < sizeof members / sizeof members[0]; k++) DataSetEntry_create(ds, members[k], -1, NULL);
    ReportControlBlock_create("EventsRCB01", lln0, "GTRELAY01/Events", false, "Events", 1,
                              TRG_OPT_DATA_CHANGED | TRG_OPT_GI | TRG_OPT_INTEGRITY,
                              RPT_OPT_SEQ_NUM | RPT_OPT_TIME_STAMP | RPT_OPT_REASON_FOR_INCLUSION | RPT_OPT_DATA_SET,
                              10, 0);
    ReportControlBlock_create("EventsRCB02", lln0, "GTRELAY01/Events", false, "Events", 1,
                              TRG_OPT_DATA_CHANGED | TRG_OPT_GI | TRG_OPT_INTEGRITY,
                              RPT_OPT_SEQ_NUM | RPT_OPT_TIME_STAMP | RPT_OPT_REASON_FOR_INCLUSION | RPT_OPT_DATA_SET,
                              10, 0);

    act_bind(&m.pioc_str, pioc_str, 1); act_bind(&m.pioc_op, pioc_op, 1);
    act_bind(&m.ptoc_str, ptoc_str, 1); act_bind(&m.ptoc_op, ptoc_op, 1);
    act_bind(&m.rbrf_op, rbrf_op, 0);   act_bind(&m.rrec_op, rrec_op, 0);
    m.lln0_health = ln_value(lln0, "Health", "stVal");
    m.phy_health = ln_value(lphd, "PhyHealth", "stVal");
    m.pioc_strval = ln_value(pioc, "StrVal", "setMag.f");
    m.pioc_dl = ln_value(pioc, "OpDlTmms", "setVal");
    m.ptoc_strval = ln_value(ptoc, "StrVal", "setMag.f");
    m.ptoc_tm = ln_value(ptoc, "TmMult", "setMag.f");
    m.ptoc_crv = ln_value(ptoc, "TmACrv", "setCharact");
    m.rbrf_strval = ln_value(rbrf, "DetValA", "setMag.f");
    m.rbrf_tm = ln_value(rbrf, "FailTmms", "setVal");
    m.rrec_st = ln_value(rrec, "AutoRecSt", "stVal");
    m.rrec_st_t = ln_value(rrec, "AutoRecSt", "t");
    m.rrec_shot = ln_value(rrec, "ShotCnt", "stVal");
    m.rrec_shot_t = ln_value(rrec, "ShotCnt", "t");
    static const char *ph[3] = { "phsA", "phsB", "phsC" };
    DataObject *a = (DataObject *)ModelNode_getChild((ModelNode *)mmxu, "A");
    for (int k = 0; k < 3; k++) {
        char p[32];
        snprintf(p, sizeof p, "%s.cVal.mag.f", ph[k]); m.mmxu_mag[k] = da((ModelNode *)a, p);
        snprintf(p, sizeof p, "%s.q", ph[k]);          m.mmxu_q[k] = da((ModelNode *)a, p);
    }
    m.mmxu_t = da((ModelNode *)a, "phsA.t");
    m.xcbr_pos = ln_value(xcbr, "Pos", "stVal");
    m.xcbr_pos_t = ln_value(xcbr, "Pos", "t");
    m.xcbr_cnt = ln_value(xcbr, "OpCnt", "stVal");
    m.xcbr_cnt_t = ln_value(xcbr, "OpCnt", "t");
    m.xcbr2_pos = ln_value(xcbr2, "Pos", "stVal");
    m.xcbr2_pos_t = ln_value(xcbr2, "Pos", "t");

    LogicalNode *all[] = { lln0, lphd, pioc, ptoc, rbrf, rrec, mmxu, xcbr, xcbr2 };
    *nln = 0;
    for (unsigned k = 0; k < sizeof all / sizeof all[0]; k++) lns[(*nln)++] = all[k];
    return model;
}

/* ---------------- value updates (caller holds the data model lock) ---------------- */

static uint64_t now_ms(void) { return Hal_getTimeInMs(); }

static void set_int(DataAttribute *a, DataAttribute *t, int32_t v)
{
    if (MmsValue_toInt32(a->mmsValue) == v) return;
    if (t) IedServer_updateUTCTimeAttributeValue(srv, t, now_ms());
    IedServer_updateInt32AttributeValue(srv, a, v);
}
static void set_float(DataAttribute *a, float v)
{
    if (MmsValue_toFloat(a->mmsValue) == v) return;
    IedServer_updateFloatAttributeValue(srv, a, v);
}
static void set_pos(DataAttribute *a, DataAttribute *t, int closed)
{
    Dbpos v = closed ? DBPOS_ON : DBPOS_OFF;
    if (Dbpos_fromMmsValue(a->mmsValue) == v) return;
    IedServer_updateUTCTimeAttributeValue(srv, t, now_ms());
    IedServer_updateDbposValue(srv, a, v);
}
/* ACT / ACD: general plus the phases in mask (bit 0 = A) */
static void set_act(act_t *a, int on, unsigned mask)
{
    int changed = MmsValue_getBoolean(a->general->mmsValue) != (on != 0);
    for (int k = 0; k < 3; k++)
        if (a->ph[k] && MmsValue_getBoolean(a->ph[k]->mmsValue) != (on && ((mask >> k) & 1u))) changed = 1;
    if (!changed) return;
    IedServer_updateUTCTimeAttributeValue(srv, a->t, now_ms());
    for (int k = 0; k < 3; k++)
        if (a->ph[k]) IedServer_updateBooleanAttributeValue(srv, a->ph[k], on && ((mask >> k) & 1u));
    IedServer_updateBooleanAttributeValue(srv, a->general, on != 0);
}

static unsigned mask3(const char *b, const char *key)
{
    double v[3];
    if (jarr3(b, key, v)) return 0;
    return (v[0] != 0) | ((v[1] != 0) << 1) | ((v[2] != 0) << 2);
}

/* IEC 61850-7-4 AutoRecSt: 1 Ready, 2 In progress, 7 Wait to complete, 10 Unsuccessful */
static int autorec(const char *s)
{
    if (!strcmp(s, "READY")) return 1;
    if (!strcmp(s, "DEAD")) return 2;
    if (!strcmp(s, "RECLAIM")) return 7;
    if (!strcmp(s, "LOCKOUT")) return 10;
    return 12;
}
/* IEC 61850-7-3 curve characteristic: 9 IEC normal (standard) inverse, 10 very, 12 extremely, 14 long time */
static int curve_enum(const char *s)
{
    if (!strcmp(s, "SI")) return 9;
    if (!strcmp(s, "VI")) return 10;
    if (!strcmp(s, "EI")) return 12;
    if (!strcmp(s, "LTI")) return 14;
    return 0;
}

/* Which element tripped and on which phases, as last seen by either path */
static int op_element;          /* 50 or 51 while the trip is on */
static unsigned op_mask;
static atomic_llong ev_mono_ns; /* when the events thread last changed Str or Op */

static unsigned phase_bit(const char *line)
{
    char p[4] = "";
    if (jstr(line, "phase", p, sizeof p)) return 7;
    return p[0] == 'A' ? 1u : p[0] == 'B' ? 2u : p[0] == 'C' ? 4u : 7u;
}

static void on_event_line(const char *line)
{
    char type[24] = "", el[8] = "";
    if (jstr(line, "type", type, sizeof type)) return;
    jstr(line, "element", el, sizeof el);
    IedServer_lockDataModel(srv);
    if (!strcmp(type, "TRIP")) {
        op_element = atoi(el);
        op_mask = phase_bit(line);
        if (op_element == 50) set_act(&m.pioc_op, 1, op_mask);
        else if (op_element == 51) set_act(&m.ptoc_op, 1, op_mask);
    } else if (!strcmp(type, "PICKUP")) {
        act_t *s = !strcmp(el, "50") ? &m.pioc_str : !strcmp(el, "51") ? &m.ptoc_str : NULL;
        if (s) {
            unsigned cur = 0;
            for (int k = 0; k < 3; k++) if (MmsValue_getBoolean(s->ph[k]->mmsValue)) cur |= 1u << k;
            set_act(s, 1, cur | phase_bit(line));
        }
    } else if (!strcmp(type, "BF_TRIP")) {
        set_act(&m.rbrf_op, 1, 0);
    } else if (!strcmp(type, "RECLOSE")) {
        set_act(&m.rrec_op, 1, 0);
    }
    IedServer_unlockDataModel(srv);
    atomic_store(&ev_mono_ns, gt_mono_ns());
}

static void *events_thread(void *arg)
{
    (void)arg;
    static char buf[8192];
    int len = 0;
    while (!gt_stop) {
        int fd = open(DEV_EVENTS, O_RDONLY | O_NONBLOCK);
        if (fd < 0) { sleep(1); continue; }
        /* skip the backlog a fresh open replays: only what happens from now on */
        char junk[4096];
        while (read(fd, junk, sizeof junk) > 0) ;
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
        len = 0;
        while (!gt_stop) {
            ssize_t r = read(fd, buf + len, sizeof buf - 1 - (size_t)len);
            if (r <= 0) { if (r < 0 && errno == EINTR) continue; break; }
            len += (int)r;
            buf[len] = 0;
            char *s = buf, *nl;
            while ((nl = strchr(s, '\n'))) { *nl = 0; on_event_line(s); s = nl + 1; }
            len = (int)strlen(s);
            memmove(buf, s, (size_t)len + 1);
            if (len >= (int)sizeof buf - 1) len = 0;
        }
        close(fd);
        sleep(1);
    }
    return NULL;
}

static unsigned long last_trips = 0;
static int have_relay = -1;

static void poll_once(void)
{
    static char rb[16384], bb[8192];
    int64_t t_read = gt_mono_ns();
    int rok = read_node(DEV_RELAY, rb, sizeof rb) > 0;
    int bok = read_node(DEV_BREAKER, bb, sizeof bb) > 0;

    IedServer_lockDataModel(srv);
    int healthy = rok && bok;
    set_int(m.lln0_health, NULL, healthy ? 1 : 3);    /* 1 Ok, 3 Alarm: a node is missing */
    set_int(m.phy_health, NULL, healthy ? 1 : 3);
    if (rok != have_relay) {
        Quality q = rok ? QUALITY_VALIDITY_GOOD : QUALITY_VALIDITY_INVALID;
        for (int k = 0; k < 3; k++) IedServer_updateQuality(srv, m.mmxu_q[k], q);
        have_relay = rok;
        GT_LOGI(rok ? "relay node readable" : "relay node not readable");
    }
    if (rok) {
        const char *set = jfind(rb, "settings");
        set_float(m.pioc_strval, (float)jnum(set, "pickup50_a", 0));
        set_int(m.pioc_dl, NULL, (int32_t)(jnum(set, "delay50_ns", 0) / 1e6));
        set_float(m.ptoc_strval, (float)jnum(set, "pickup51_a", 0));
        set_float(m.ptoc_tm, (float)jnum(set, "tms", 0));
        char crv[8] = "";
        jstr(set, "curve", crv, sizeof crv);
        set_int(m.ptoc_crv, NULL, curve_enum(crv));
        set_float(m.rbrf_strval, (float)jnum(set, "bf_current_a", 0));
        set_int(m.rbrf_tm, NULL, (int32_t)(jnum(set, "bf_time_ns", 0) / 1e6));

        double i[3];
        if (!jarr3(rb, "i_rms", i)) {
            for (int k = 0; k < 3; k++) set_float(m.mmxu_mag[k], (float)i[k]);
            IedServer_updateUTCTimeAttributeValue(srv, m.mmxu_t, now_ms());
        }
        char ar[16] = "";
        jstr(rb, "ar_state", ar, sizeof ar);
        set_int(m.rrec_st, m.rrec_st_t, autorec(ar));
        set_int(m.rrec_shot, m.rrec_shot_t, (int32_t)jnum(rb, "shot", 0));

        /* Str and Op: only from a snapshot newer than the last event applied */
        if (t_read > atomic_load(&ev_mono_ns)) {
            set_act(&m.pioc_str, mask3(rb, "picked50") != 0, mask3(rb, "picked50"));
            set_act(&m.ptoc_str, mask3(rb, "picked51") != 0, mask3(rb, "picked51"));
            int trip = (int)jnum(rb, "trip", 0);
            if (trip && !op_element) {
                char el[8] = "";
                jstr(jfind(rb, "last_trip"), "element", el, sizeof el);
                op_element = atoi(el);
                op_mask = 7;
            }
            if (!trip) op_element = 0;
            set_act(&m.pioc_op, trip && op_element == 50, op_mask);
            set_act(&m.ptoc_op, trip && op_element == 51, op_mask);
            set_act(&m.rbrf_op, (int)jnum(rb, "bf_trip", 0), 0);
            set_act(&m.rrec_op, (int)jnum(rb, "close", 0), 0);
        }
        unsigned long trips = (unsigned long)jnum(rb, "trips", 0);
        if (trips != last_trips) { GT_LOGI("relay trips %lu", trips); last_trips = trips; }
    }
    if (bok) {
        set_pos(m.xcbr_pos, m.xcbr_pos_t, (int)jnum(bb, "own_closed", 1));
        set_pos(m.xcbr2_pos, m.xcbr2_pos_t, (int)jnum(bb, "up_closed", 1));
        const char *ops = jfind(bb, "ops");
        int32_t cnt = (int32_t)(jnum(ops, "open_own", 0) + jnum(ops, "close_own", 0));
        set_int(m.xcbr_cnt, m.xcbr_cnt_t, cnt);
    }
    IedServer_unlockDataModel(srv);
}

static void on_connection(IedServer s, ClientConnection c, bool connected, void *p)
{
    (void)s; (void)p;
    GT_LOGI("MMS client %s %s", ClientConnection_getPeerAddress(c), connected ? "connected" : "disconnected");
    if (gt_log_stderr) fprintf(stderr, "gt-ied: client %s %s\n", ClientConnection_getPeerAddress(c), connected ? "connected" : "disconnected");
}

static void usage(void)
{
    fprintf(stderr,
        "usage: gt-ied [-p port] [-t poll_ms] [-v]\n"
        "  IEC 61850 MMS server for the relay, read only. Reads /dev/gridtrip/relay,\n"
        "  /dev/gridtrip/breaker and /dev/gridtrip/events; serves IED GTRELAY01, LD0.\n"
        "  -p  TCP port (default 102, the MMS port)\n"
        "  -t  poll period of the relay and breaker nodes in ms (default 50); trips and\n"
        "      pickups arrive at once from the events stream\n"
        "  -v  also log to stderr\n");
    exit(2);
}

int main(int argc, char **argv)
{
    int c;
    while ((c = getopt(argc, argv, "p:t:v")) != -1) {
        switch (c) {
        case 'p': opt_port = atoi(optarg); break;
        case 't': opt_poll_ms = atoi(optarg); if (opt_poll_ms < 5) opt_poll_ms = 5; break;
        case 'v': gt_log_stderr = 1; break;
        default: usage();
        }
    }
    if (opt_port <= 0 || opt_port > 65535) usage();
    gt_rt_init();
    gt_log_init("gt-ied");
    gt_signals_block();             /* the MMS threads inherit the mask: SIGPIPE, SIGTERM go to main */

    LogicalNode *lns[16];
    int nln = 0;
    IedModel *model = build_model(lns, &nln);
    srv = IedServer_create(model);
    if (!srv) { GT_LOGE("IedServer_create failed"); fprintf(stderr, "gt-ied: could not create the MMS server\n"); return 1; }
    IedServer_setServerIdentity(srv, "GridTrip", "gt-ied", "1.0");
    /* Read only: no data attribute is writable over MMS (report control blocks stay usable) */
    FunctionalConstraint wfc[] = { IEC61850_FC_SP, IEC61850_FC_SV, IEC61850_FC_CF, IEC61850_FC_DC, IEC61850_FC_SE, IEC61850_FC_SG };
    for (unsigned k = 0; k < sizeof wfc / sizeof wfc[0]; k++) IedServer_setWriteAccessPolicy(srv, wfc[k], ACCESS_POLICY_DENY);
    IedServer_setConnectionIndicationHandler(srv, on_connection, NULL);

    /* static values */
    IedServer_lockDataModel(srv);
    for (int k = 0; k < nln; k++) {
        ModelNode *mod = ModelNode_getChild((ModelNode *)lns[k], "Mod.stVal");
        ModelNode *beh = ModelNode_getChild((ModelNode *)lns[k], "Beh.stVal");
        ModelNode *hl = ModelNode_getChild((ModelNode *)lns[k], "Health.stVal");
        if (mod) IedServer_updateInt32AttributeValue(srv, (DataAttribute *)mod, 1);   /* on */
        if (beh) IedServer_updateInt32AttributeValue(srv, (DataAttribute *)beh, 1);
        if (hl) IedServer_updateInt32AttributeValue(srv, (DataAttribute *)hl, 1);
    }
    DataAttribute *v;
    if ((v = (DataAttribute *)IedModel_getModelNodeByObjectReference(model, "GTRELAY01LD0/LLN0.NamPlt.vendor")))
        IedServer_updateVisibleStringAttributeValue(srv, v, "GridTrip");
    if ((v = (DataAttribute *)IedModel_getModelNodeByObjectReference(model, "GTRELAY01LD0/LLN0.NamPlt.swRev")))
        IedServer_updateVisibleStringAttributeValue(srv, v, "1.0");
    if ((v = (DataAttribute *)IedModel_getModelNodeByObjectReference(model, "GTRELAY01LD0/LLN0.NamPlt.d")))
        IedServer_updateVisibleStringAttributeValue(srv, v, "GridTrip feeder protection relay R1 on QNX 8.0");
    if ((v = (DataAttribute *)IedModel_getModelNodeByObjectReference(model, "GTRELAY01LD0/LPHD1.PhyNam.vendor")))
        IedServer_updateVisibleStringAttributeValue(srv, v, "GridTrip");
    if ((v = (DataAttribute *)IedModel_getModelNodeByObjectReference(model, "GTRELAY01LD0/LPHD1.PhyNam.model")))
        IedServer_updateVisibleStringAttributeValue(srv, v, "gt-relay");
    if ((v = (DataAttribute *)IedModel_getModelNodeByObjectReference(model, "GTRELAY01LD0/XCBR1.Pos.ctlModel")))
        IedServer_updateInt32AttributeValue(srv, v, 0);    /* status only */
    IedServer_unlockDataModel(srv);
    poll_once();

    IedServer_start(srv, opt_port);
    if (!IedServer_isRunning(srv)) {
        GT_LOGE("MMS server did not start on TCP port %d", opt_port);
        fprintf(stderr, "gt-ied: the MMS server could not listen on TCP port %d\n", opt_port);
        return 1;
    }
    GT_LOGI("gt-ied serving IED GTRELAY01 (LD0) over MMS on TCP port %d, read only", opt_port);
    if (gt_log_stderr) fprintf(stderr, "gt-ied: serving GTRELAY01LD0 on TCP %d\n", opt_port);

    pthread_t tev;
    pthread_create(&tev, NULL, events_thread, NULL);
    gt_signals_main();

    struct timespec ts = { opt_poll_ms / 1000, (long)(opt_poll_ms % 1000) * 1000000L };
    while (!gt_stop) {
        nanosleep(&ts, NULL);
        poll_once();
    }
    GT_LOGI("gt-ied stopping");
    IedServer_stop(srv);
    IedServer_destroy(srv);
    IedModel_destroy(model);
    return 0;
}
