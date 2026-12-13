/*
 * gt_mms_client: a plain IEC 61850 client (libiec61850's client API, built
 * for Linux) that talks to GridTrip's MMS server gt-ied the way SCADA or an
 * engineering tool talks to a relay. Used by deploy/live_mms.sh.
 *
 *   1. connect over TCP (MMS, IEC 61850-8-1) and read the server identity
 *   2. browse: logical devices, logical nodes, data objects, data sets,
 *      report control blocks
 *   3. read the breaker position, the protection settings, the currents
 *   4. enable the unbuffered report control block EventsRCB01 with a
 *      general interrogation, print READY, then print every report that
 *      arrives for -w seconds
 *   5. read the position again and print one SUMMARY line of JSON
 *
 * Build (Linux, against a libiec61850 v1.6.2.1 build):
 *   cc -O2 -o gt_mms_client tools/gt_mms_client.c -I<src>/src/iec61850/inc \
 *      -I<src>/src/mms/inc -I<src>/src/common/inc -I<src>/hal/inc -I<build>/config \
 *      -I<src>/src/logging <build>/src/libiec61850.a <build>/hal/libhal.a -lpthread -lm
 *
 * Usage: gt_mms_client -h <host> [-p port] [-w seconds]
 * Exit status 0 when a report carried a protection operate (PIOC1 or PTOC1
 * Op true) and a report carried the breaker open.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "iec61850_client.h"
#include "hal_thread.h"
#include "hal_time.h"

#define LD   "GTRELAY01LD0"
#define RCB  LD "/LLN0.RP.EventsRCB01"
#define DSET LD "/LLN0.Events"

static char members[16][64];
static int nmembers;
static int reports, saw_op, saw_open, saw_close_after, saw_recloser;
static uint64_t t_enable_ms, t_first_op_ms, t_first_open_ms;
static char first_op_ln[16];

static void print_value(const char *label, MmsValue *v)
{
    char buf[512];
    if (!v) { printf("  %-44s (no value)\n", label); return; }
    MmsValue_printToBuffer(v, buf, sizeof buf);
    printf("  %-44s %s\n", label, buf);
}

static void read_fc(IedConnection con, const char *ref, FunctionalConstraint fc)
{
    IedClientError err;
    MmsValue *v = IedConnection_readObject(con, &err, ref, fc);
    char label[160];
    snprintf(label, sizeof label, "%s [%s]", ref, FunctionalConstraint_toString(fc));
    if (err != IED_ERROR_OK) printf("  %-44s read failed (%s)\n", label, IedClientError_toString(err));
    else print_value(label, v);
    if (v) MmsValue_delete(v);
}

static const char *dbpos_name(Dbpos p)
{
    return p == DBPOS_ON ? "closed (on)" : p == DBPOS_OFF ? "open (off)" : p == DBPOS_INTERMEDIATE_STATE ? "intermediate" : "bad";
}

static void on_report(void *p, ClientReport r)
{
    (void)p;
    uint64_t now = Hal_getTimeInMs();
    reports++;
    MmsValue *vals = ClientReport_getDataSetValues(r);
    time_t ns = (time_t)(now / 1000);
    struct tm nt; gmtime_r(&ns, &nt);
    printf("REPORT %d  rptId %s  seqNum %d  received %02d:%02d:%02d.%03d UTC", reports, ClientReport_getRptId(r),
           ClientReport_hasSeqNum(r) ? (int)ClientReport_getSeqNum(r) : -1, nt.tm_hour, nt.tm_min, nt.tm_sec, (int)(now % 1000));
    if (ClientReport_hasTimestamp(r)) {
        time_t s = (time_t)(ClientReport_getTimestamp(r) / 1000);
        struct tm tm; gmtime_r(&s, &tm);
        printf("  server time %02d:%02d:%02d.%03d UTC", tm.tm_hour, tm.tm_min, tm.tm_sec, (int)(ClientReport_getTimestamp(r) % 1000));
    }
    printf("\n");
    for (int i = 0; i < nmembers; i++) {
        ReasonForInclusion why = ClientReport_getReasonForInclusion(r, i);
        if (why == IEC61850_REASON_NOT_INCLUDED) continue;
        MmsValue *v = vals ? MmsValue_getElement(vals, i) : NULL;
        char buf[400] = "";
        if (v) MmsValue_printToBuffer(v, buf, sizeof buf);
        const char *m = members[i];
        char extra[64] = "";
        MmsValue *first = v && MmsValue_getType(v) == MMS_STRUCTURE ? MmsValue_getElement(v, 0) : NULL;
        if (first && strstr(m, ".Pos[")) {
            Dbpos pos = Dbpos_fromMmsValue(first);
            snprintf(extra, sizeof extra, "  breaker %s", dbpos_name(pos));
            if (strstr(m, "XCBR1") && pos == DBPOS_OFF && why != IEC61850_REASON_GI) {
                if (!saw_open) t_first_open_ms = now;
                saw_open = 1;
            }
            if (strstr(m, "XCBR1") && pos == DBPOS_ON && saw_open && why != IEC61850_REASON_GI) saw_close_after = 1;
        }
        if (first && (strstr(m, "PIOC1.Op[") || strstr(m, "PTOC1.Op[")) && MmsValue_getBoolean(first)
            && why != IEC61850_REASON_GI) {
            if (!saw_op) { t_first_op_ms = now; snprintf(first_op_ln, sizeof first_op_ln, "%.5s", m); }
            saw_op = 1;
            snprintf(extra, sizeof extra, "  OPERATE");
        }
        if (first && strstr(m, "RREC1.Op[") && MmsValue_getBoolean(first) && why != IEC61850_REASON_GI) {
            saw_recloser = 1;
            snprintf(extra, sizeof extra, "  RECLOSE");
        }
        const char *reason = why == IEC61850_REASON_GI ? "gi" : (why & IEC61850_REASON_DATA_CHANGE) ? "data-change"
                           : (why & IEC61850_REASON_INTEGRITY) ? "integrity" : "other";
        printf("    %-22s %-11s %s%s\n", m, reason, buf, extra);
    }
    fflush(stdout);
}

static void usage(void)
{
    fprintf(stderr, "usage: gt_mms_client -h <host> [-p port] [-w seconds]\n");
    exit(2);
}

int main(int argc, char **argv)
{
    const char *host = NULL;
    int port = 102, wait_s = 10, c;
    while ((c = getopt(argc, argv, "h:p:w:")) != -1) {
        switch (c) {
        case 'h': host = optarg; break;
        case 'p': port = atoi(optarg); break;
        case 'w': wait_s = atoi(optarg); break;
        default: usage();
        }
    }
    if (!host) usage();
    setvbuf(stdout, NULL, _IOLBF, 0);

    IedClientError err;
    IedConnection con = IedConnection_create();
    IedConnection_connect(con, &err, host, port);
    if (err != IED_ERROR_OK) {
        printf("CONNECT %s:%d failed (%s)\n", host, port, IedClientError_toString(err));
        IedConnection_destroy(con);
        return 1;
    }
    printf("CONNECT %s:%d ok (MMS, IEC 61850-8-1)\n", host, port);

    MmsConnection mms = IedConnection_getMmsConnection(con);
    MmsError merr;
    MmsServerIdentity *id = MmsConnection_identify(mms, &merr);
    if (id) {
        printf("IDENTIFY vendor \"%s\" model \"%s\" revision \"%s\"\n", id->vendorName, id->modelName, id->revision);
        MmsServerIdentity_destroy(id);
    }

    /* ---- browse ---- */
    printf("BROWSE\n");
    LinkedList lds = IedConnection_getLogicalDeviceList(con, &err);
    int n_ln = 0, n_do = 0;
    for (LinkedList d = LinkedList_getNext(lds); d; d = LinkedList_getNext(d)) {
        const char *ld = (const char *)d->data;
        printf("  logical device %s\n", ld);
        LinkedList lns = IedConnection_getLogicalDeviceDirectory(con, &err, ld);
        for (LinkedList l = LinkedList_getNext(lns); l; l = LinkedList_getNext(l)) {
            char lnref[129];
            snprintf(lnref, sizeof lnref, "%s/%s", ld, (char *)l->data);
            n_ln++;
            printf("    %-8s", (char *)l->data);
            LinkedList dos = IedConnection_getLogicalNodeDirectory(con, &err, lnref, ACSI_CLASS_DATA_OBJECT);
            for (LinkedList o = LinkedList_getNext(dos); o; o = LinkedList_getNext(o)) { printf(" %s", (char *)o->data); n_do++; }
            LinkedList_destroy(dos);
            LinkedList dss = IedConnection_getLogicalNodeDirectory(con, &err, lnref, ACSI_CLASS_DATA_SET);
            for (LinkedList o = LinkedList_getNext(dss); o; o = LinkedList_getNext(o)) printf("  [data set %s]", (char *)o->data);
            LinkedList_destroy(dss);
            LinkedList urs = IedConnection_getLogicalNodeDirectory(con, &err, lnref, ACSI_CLASS_URCB);
            for (LinkedList o = LinkedList_getNext(urs); o; o = LinkedList_getNext(o)) printf("  [report %s]", (char *)o->data);
            LinkedList_destroy(urs);
            printf("\n");
        }
        LinkedList_destroy(lns);
    }
    LinkedList_destroy(lds);
    printf("  %d logical nodes, %d data objects\n", n_ln, n_do);

    bool deletable;
    LinkedList dsdir = IedConnection_getDataSetDirectory(con, &err, DSET, &deletable);
    printf("DATA SET %s\n", DSET);
    for (LinkedList e = LinkedList_getNext(dsdir); e && nmembers < 16; e = LinkedList_getNext(e)) {
        const char *ref = (const char *)e->data;
        const char *slash = strchr(ref, '/');
        snprintf(members[nmembers], sizeof members[0], "%s", slash ? slash + 1 : ref);
        printf("  %s\n", ref);
        nmembers++;
    }
    LinkedList_destroy(dsdir);

    /* ---- read ---- */
    printf("READ\n");
    read_fc(con, LD "/LLN0.NamPlt.d", IEC61850_FC_DC);
    read_fc(con, LD "/XCBR1.Pos.stVal", IEC61850_FC_ST);
    read_fc(con, LD "/XCBR1.Pos.ctlModel", IEC61850_FC_CF);
    read_fc(con, LD "/XCBR1.OpCnt.stVal", IEC61850_FC_ST);
    read_fc(con, LD "/XCBR2.Pos.stVal", IEC61850_FC_ST);
    read_fc(con, LD "/PIOC1.StrVal.setMag.f", IEC61850_FC_SP);
    read_fc(con, LD "/PIOC1.OpDlTmms.setVal", IEC61850_FC_SP);
    read_fc(con, LD "/PTOC1.StrVal.setMag.f", IEC61850_FC_SP);
    read_fc(con, LD "/PTOC1.TmMult.setMag.f", IEC61850_FC_SP);
    read_fc(con, LD "/PTOC1.TmACrv.setCharact", IEC61850_FC_SP);
    read_fc(con, LD "/RBRF1.FailTmms.setVal", IEC61850_FC_SP);
    read_fc(con, LD "/RREC1.AutoRecSt.stVal", IEC61850_FC_ST);
    read_fc(con, LD "/PTOC1.Op", IEC61850_FC_ST);
    read_fc(con, LD "/MMXU1.A.phsA.cVal.mag.f", IEC61850_FC_MX);
    read_fc(con, LD "/MMXU1.A.phsB.cVal.mag.f", IEC61850_FC_MX);
    read_fc(con, LD "/MMXU1.A.phsC.cVal.mag.f", IEC61850_FC_MX);

    MmsValue *pos0v = IedConnection_readObject(con, &err, LD "/XCBR1.Pos.stVal", IEC61850_FC_ST);
    Dbpos pos0 = pos0v ? Dbpos_fromMmsValue(pos0v) : DBPOS_BAD_STATE;
    if (pos0v) MmsValue_delete(pos0v);

    /* ---- try a write: the server is read only ---- */
    MmsValue *nv = MmsValue_newFloat(1.0f);
    IedConnection_writeObject(con, &err, LD "/PTOC1.StrVal.setMag.f", IEC61850_FC_SP, nv);
    MmsValue_delete(nv);
    int write_refused = err != IED_ERROR_OK;
    printf("WRITE PTOC1.StrVal.setMag.f = 1.0 A: %s\n", write_refused ? "refused by the server (read only)" : "ACCEPTED");
    if (write_refused) printf("  (%s)\n", IedClientError_toString(err));

    /* ---- reports ---- */
    ClientReportControlBlock rcb = IedConnection_getRCBValues(con, &err, RCB, NULL);
    if (err != IED_ERROR_OK || !rcb) {
        printf("RCB %s not readable (%s)\n", RCB, IedClientError_toString(err));
        IedConnection_close(con); IedConnection_destroy(con);
        return 1;
    }
    IedConnection_installReportHandler(con, RCB, ClientReportControlBlock_getRptId(rcb), on_report, NULL);
    ClientReportControlBlock_setTrgOps(rcb, TRG_OPT_DATA_CHANGED | TRG_OPT_GI);
    ClientReportControlBlock_setRptEna(rcb, true);
    ClientReportControlBlock_setGI(rcb, true);
    t_enable_ms = Hal_getTimeInMs();
    IedConnection_setRCBValues(con, &err, rcb, RCB_ELEMENT_RPT_ENA | RCB_ELEMENT_TRG_OPS | RCB_ELEMENT_GI, true);
    if (err != IED_ERROR_OK) {
        printf("RCB enable failed (%s)\n", IedClientError_toString(err));
        IedConnection_close(con); IedConnection_destroy(con);
        return 1;
    }
    printf("ENABLED %s rptId %s, data change and GI\n", RCB, ClientReportControlBlock_getRptId(rcb));
    Thread_sleep(500);
    printf("READY waiting %d s for reports\n", wait_s);
    fflush(stdout);
    for (int k = 0; k < wait_s * 10; k++) Thread_sleep(100);

    ClientReportControlBlock_setRptEna(rcb, false);
    IedConnection_setRCBValues(con, &err, rcb, RCB_ELEMENT_RPT_ENA, true);
    ClientReportControlBlock_destroy(rcb);

    MmsValue *pos1v = IedConnection_readObject(con, &err, LD "/XCBR1.Pos.stVal", IEC61850_FC_ST);
    Dbpos pos1 = pos1v ? Dbpos_fromMmsValue(pos1v) : DBPOS_BAD_STATE;
    if (pos1v) MmsValue_delete(pos1v);
    MmsValue *cnt = IedConnection_readObject(con, &err, LD "/XCBR1.OpCnt.stVal", IEC61850_FC_ST);
    int opcnt = cnt ? MmsValue_toInt32(cnt) : -1;
    if (cnt) MmsValue_delete(cnt);
    printf("READ AFTER  XCBR1.Pos.stVal %s, XCBR1.OpCnt %d\n", dbpos_name(pos1), opcnt);

    printf("SUMMARY {\"host\":\"%s\",\"port\":%d,\"logical_nodes\":%d,\"data_objects\":%d,\"dataset_members\":%d,"
           "\"pos_before\":\"%s\",\"pos_after\":\"%s\",\"reports\":%d,\"op_reported\":%d,\"op_ln\":\"%s\","
           "\"breaker_open_reported\":%d,\"reclose_reported\":%d,\"breaker_closed_again_reported\":%d,"
           "\"op_report_epoch_ms\":%lld,\"open_report_epoch_ms\":%lld,\"write_refused\":%d,\"opcnt_after\":%d}\n",
           host, port, n_ln, n_do, nmembers, dbpos_name(pos0), dbpos_name(pos1), reports, saw_op, first_op_ln, saw_open,
           saw_recloser, saw_close_after,
           saw_op ? (long long)t_first_op_ms : -1LL, saw_open ? (long long)t_first_open_ms : -1LL,
           write_refused, opcnt);

    IedConnection_close(con);
    IedConnection_destroy(con);
    return saw_op && saw_open ? 0 : 1;
}
