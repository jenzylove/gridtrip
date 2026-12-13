#!/usr/bin/env python3
"""Print the QNX against Linux table of docs/notes/linux-compare.md from the evidence files.

Reads evidence/hw/2026-12-14-graviton/ (QNX) and evidence/linux/2026-12-13-graviton-ubuntu/<stock|rt>/
(Linux). Nothing is typed in: a missing file prints as "not run". Python 3 standard library only.
Usage: python3 tools/linux_compare.py
"""
import json
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
Q = ROOT / "evidence/hw/2026-12-14-graviton"
L = ROOT / "evidence/linux/2026-12-13-graviton-ubuntu"
KERNELS = ("stock", "rt")


def load(p):
    try:
        return json.loads(p.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None


def lat(d, key):
    if not d:
        return "not run"
    s = d["summary"]
    v = s[key]
    return "%s / %s / %s" % (v["p50"], v["p99"], v["max"])


def lat_extra(d):
    if not d:
        return ""
    s = d["summary"]
    return "%d of %d timed, %d over 3 ms" % (s["trips_timed"], s["trips_asked"], s["total_over_budget"])


def plant(p):
    if not p:
        return "not run"
    return "%s late of %s, p50 %s, p99 %s, max %s µs, skipped %s" % (
        p["late_samples"], p["samples"], p["p50_late_us"], p["p99_late_us"], p["max_late_us"], p["skipped"])


def sv(s):
    if not s:
        return "not run"
    return "lost %s, holds %s, kernel drops %s" % (s["lost"], s["holds"], s["bpf_dropped"])


def stby(d):
    if not d:
        return "not run"
    s = d["summary"]
    k, t = s["kill_to_standby_goose_us_emulated"], s["kill_to_detect_us_emulated"]
    why = [(r.get("failover") or {}).get("reason") for r in d["runs"] if r.get("kill")]
    return "GOOSE %s median, %s worst; detect %s median, %s worst; %d of %d right; takeover reason: %d death notice, %d heartbeat silence" % (
        k["median"], k["max"], t["median"], t["max"], s["kill_pass"] + s["baseline_pass"], s["kill_runs"] + s["baseline_runs"],
        why.count("peer_died"), why.count("peer_silent"))


def load_rows(d):
    if not d:
        return "not run"
    return "; ".join("%s %s false, lag %s" % (r["config"], r.get("false_takeovers"), r.get("worst_lag_samples")) for r in d["runs"])


def main():
    q = {"lu": load(Q / "03-latency-unsigned.json"), "ls": load(Q / "03-latency-signed.json"), "sc": load(Q / "02-scenarios.json"),
         "sb": load(Q / "04-standby.json"), "ld": load(Q / "10-load.json")}
    lx = {k: {n: load(L / k / (n + ".json")) for n in ("1-latency-unsigned", "2-latency-signed", "3-latency-load-relay",
                                                          "4-latency-load-low", "5-scenarios", "6-standby", "7-standby-256k",
                                                          "8-standby-futex", "9-load", "10-load-low")} for k in KERNELS}
    rows = []
    for key, what in (("sample_to_goose_us", "relay sample in to GOOSE out"), ("goose_hop_us", "GOOSE hop"),
                      ("goose_to_plant_us", "breaker GOOSE to mechanism reply"), ("total_us", "end to end")):
        rows.append(("unsigned, " + what + " p50/p99/max µs", lat(q["lu"], key),
                     *[lat(lx[k]["1-latency-unsigned"], key) for k in KERNELS]))
    for key, what in (("sample_to_goose_us", "relay sample in to GOOSE out"), ("total_us", "end to end")):
        rows.append(("signed, " + what + " p50/p99/max µs", lat(q["ls"], key), *[lat(lx[k]["2-latency-signed"], key) for k in KERNELS]))
    for n, what in (("3-latency-load-relay", "run 10 load"), ("4-latency-load-low", "lower priority load")):
        for key in ("sample_to_goose_us", "total_us"):
            rows.append(("unsigned under %s, %s p50/p99/max µs" % (what, key), "not run",
                         *[lat(lx[k][n], key) for k in KERNELS]))
        rows.append(("unsigned under %s, trips" % what, "not run", *[lat_extra(lx[k][n]) for k in KERNELS]))
        rows.append(("unsigned under %s, relay SV: frames read late, longest wait between frames µs" % what, "not run",
                     *[("%s late, %s" % (lx[k][n]["summary"]["relay_sv_end"]["late"], lx[k][n]["summary"]["relay_sv_end"]["gap_max_us"]))
                       if lx[k][n] else "not run" for k in KERNELS]))
    rows.append(("trips, unsigned and signed", lat_extra(q["lu"]) + "; " + lat_extra(q["ls"]),
                 *[lat_extra(lx[k]["1-latency-unsigned"]) + "; " + lat_extra(lx[k]["2-latency-signed"]) for k in KERNELS]))

    def es(d):
        return (d or {}).get("end_state") or {}
    rows.append(("scenarios passed", "%s of %s" % (q["sc"]["summary"]["pass"], q["sc"]["summary"]["total"]),
                 *[("%s of %s" % (lx[k]["5-scenarios"]["summary"]["pass"], lx[k]["5-scenarios"]["summary"]["total"]))
                   if lx[k]["5-scenarios"] else "not run" for k in KERNELS]))
    rows.append(("long run, plant lateness", plant(es(q["sc"]).get("plant_timing_emulated")),
                 *[plant(es(lx[k]["5-scenarios"]).get("plant_timing_emulated")) for k in KERNELS]))
    rows.append(("long run, relay samples", sv(es(q["sc"]).get("relay_sv")), *[sv(es(lx[k]["5-scenarios"]).get("relay_sv")) for k in KERNELS]))
    rows.append(("latency run, plant lateness", plant(q["lu"]["summary"]["plant_end"]),
                 *[plant(lx[k]["1-latency-unsigned"]["summary"]["plant_end"]) if lx[k]["1-latency-unsigned"] else "not run" for k in KERNELS]))
    for n, what in (("6-standby", "pidfd and socket, 8 MB stacks"), ("7-standby-256k", "pidfd and socket, 256 KB stacks"),
                    ("8-standby-futex", "robust mutex")):
        rows.append(("standby kill, Linux notice: " + what + " (µs)", stby(q["sb"]), *[stby(lx[k][n]) for k in KERNELS]))
    rows.append(("false takeovers, run 10 load", load_rows(q["ld"]), *[load_rows(lx[k]["9-load"]) for k in KERNELS]))
    rows.append(("false takeovers, lower priority load", "not run here", *[load_rows(lx[k]["10-load-low"]) for k in KERNELS]))
    print("| Metric | QNX 8.0.5 | Linux stock | Linux PREEMPT_RT |")
    print("|---|---|---|---|")
    for r in rows:
        print("| " + " | ".join(r) + " |")


if __name__ == "__main__":
    main()
