#!/usr/bin/env python3
"""Stakes under load: R2's active relay killed (SIGKILL) or frozen (SIGSTOP) at a
fault's inception while a CPU load runs, for several standby configurations.

Plan, written before the runs: docs/notes/hardware.md, runs 13 and 14.

Coordination feeder (deploy/start-coord.sh, plant defaults), R2 as the hot
standby pair. Per configuration, per fault, --runs runs. Each run:
  1. the load is stopped and the feeder brought back to normal (live_stakes.healthy)
  2. the load starts: gt-load -p 63 -b 2,5,10,20,30 -P 100 on the active R2's SV CPU
     (relay a: CPU 1, relay b: CPU 0) and gt-load -p 61 -c 0 -b 50 -P 100
  3. 10 s with no fault: any takeover in that time is a false one
  4. gt-failover -F <fault> [-s] on whichever R2 relay is active then
  5. wait for the clearing, 1.5 s more; in hang mode the frozen relay is then killed
     so gt-keep restarts it (its node cannot be read while it is stopped)
  6. read every node, stop the load

Configurations: K1000 (-H 8,1000), K100 (-H 8,100), H20 (-W0 -H 8,20), H50 (-W0 -H 8,50).
Faults: T timed, fault AG 0.75 0 0 perm (cases A and C); I instant, fault 3PH 0.6 0 0 perm (D and E).

Usage: live_stakes_load.py <ip> --mode kill|hang [--configs K1000,K100,H20,H50] [--faults TI]
       [--runs 10] [--quiet-s 10] [--out evidence/hw/.../13-stakes-load-kill.json]
"""
import argparse
import datetime
import json
import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from live_coord import Target, wait_for  # noqa: E402
from live_stakes import healthy, trip_of, holds, role, stats, FAULT_51, FAULT_50  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CONFIGS = {
    "K1000": ("kernel death notice, hang check 1 s", "-H 8,1000"),
    "K100": ("kernel death notice, hang check 100 ms", "-H 8,100"),
    "H20": ("heartbeat only, 20 ms window", "-W0 -H 8,20"),
    "H50": ("heartbeat only, 50 ms window", "-W0 -H 8,50"),
}
FAULTS = {"T": ("timed fault beyond Q2", FAULT_51), "I": ("instant fault beyond Q2", FAULT_50)}
SV_CPU = {"relay2": 1, "relay2-b": 0}
NODES = ["plant", "relay", "relay2", "breaker", "breaker2", "relay2-b"]
LOAD_LOG = "/data/gridtrip/log/gt-load-stakes"


def read(t, nodes):
    rc, out, err = t.sh("; ".join(f"cat /dev/gridtrip/{n} 2>/dev/null || echo '{{}}'; echo '@@'" for n in nodes), timeout=20)
    d = {}
    for n, x in zip(nodes, [x.strip() for x in out.split("@@")[:len(nodes)]]):
        try:
            d[n] = json.loads(x) if x else {}
        except ValueError:
            d[n] = {}
    return d


def red(r):
    x = r.get("redundancy") or {}
    return {"pid": r.get("pid"), "role": x.get("role"), "takeovers": x.get("takeovers"), "stepdowns": x.get("stepdowns"),
            "lag_max": x.get("lag_max"), "hb_ms": x.get("hb_ms"), "death_notice": x.get("death_notice")}


def load_start(t, cpu):
    cmds = [f"/data/gridtrip/bin/gt-load -p 63 -c {cpu} -b 2,5,10,20,30 -P 100 -t 120",
            "/data/gridtrip/bin/gt-load -p 61 -c 0 -b 50 -P 100 -t 120"]
    t.sh("slay -f gt-load >/dev/null 2>&1; " + "; ".join(f"({c} > {LOAD_LOG}{i}.out 2>&1 &)" for i, c in enumerate(cmds)))
    return cmds


def load_stop(t):
    t.sh("slay -f gt-load >/dev/null 2>&1; true")


def start_config(a, name):
    env = dict(os.environ, GT_STANDBY="1", GT_KEEP_DELAY_MS="2000", GT_PLANT_ARGS="", GT_RELAY2_ARGS=CONFIGS[name][1])
    for k in ("GT_STANDBY_ARGS", "GT_RELAY_ARGS"):
        env.pop(k, None)
    r = subprocess.run(["bash", os.path.join(ROOT, "deploy", "start-coord.sh"), a.ip, a.ifname], env=env, capture_output=True, text=True)
    if "started" not in r.stdout:
        raise RuntimeError(f"start-coord.sh did not start {name}: {r.stdout[-800:]} {r.stderr[-400:]}")
    time.sleep(10)
    return {"GT_RELAY2_ARGS": env["GT_RELAY2_ARGS"], "GT_PLANT_ARGS": "", "GT_KEEP_DELAY_MS": "2000"}


def one_run(t, a, cfg, fk, k):
    fault = FAULTS[fk][1]
    load_stop(t)
    s0 = healthy(t, True)
    if not s0:
        return {"config": cfg, "fault": fk, "run": k, "started": False, "why": "the feeder could not be brought back to normal"}
    act0 = [n for n in ("relay2", "relay2-b") if role(s0[n]) == "active"][0]
    loads = load_start(t, SV_CPU[act0])
    q0 = read(t, NODES)
    time.sleep(a.quiet_s)
    q1 = read(t, NODES)
    false_q = 0
    for n in ("relay2", "relay2-b"):
        if q0[n].get("pid") == q1[n].get("pid"):
            false_q += ((q1[n].get("redundancy") or {}).get("takeovers") or 0) - ((q0[n].get("redundancy") or {}).get("takeovers") or 0)
        else:
            false_q += 1
    act = [n for n in ("relay2", "relay2-b") if role(q1[n]) == "active"]
    for _ in range(20):
        if len(act) == 1:
            break
        time.sleep(0.1)
        q1 = read(t, NODES)
        act = [n for n in ("relay2", "relay2-b") if role(q1[n]) == "active"]
    if len(act) != 1:
        load_stop(t)
        return {"config": cfg, "fault": fk, "run": k, "started": False, "false_takeovers_quiet": false_q,
                "why": f"not exactly one active R2 relay after the quiet window: {[role(q1[n]) for n in ('relay2', 'relay2-b')]}"}
    act = act[0]
    sb = "relay2-b" if act == "relay2" else "relay2"
    pid = q1[act]["pid"]
    fault0 = q1["plant"]["last_fault_t_ns"]
    stop = a.mode == "hang"
    cmd = f"/data/gridtrip/bin/gt-failover -F '{fault}' {'-s ' if stop else ''}-w /dev/gridtrip/{sb} {pid}"
    rc, out, err = t.sh(cmd, timeout=30)
    try:
        fo = json.loads(out.strip().splitlines()[-1])
    except (ValueError, IndexError):
        fo = {"error": (out + err).strip()}
    live = [n for n in NODES if n != act]

    def cleared():
        p = read(t, ["plant"])["plant"]
        return p.get("last_fault_t_ns", -1) != fault0 and (not p.get("own_closed", True) or not p.get("q2", {}).get("closed", True))
    got = wait_for(cleared, 10, 0.2)
    time.sleep(1.5)
    mid = read(t, live)                     # before the frozen relay is killed: what the standby and R1 did
    if stop:
        t.sh(f"kill -9 {pid}; true")
        time.sleep(0.3)
    s1 = read(t, NODES)
    _, lo, _ = t.sh(f"cat {LOAD_LOG}0.out {LOAD_LOG}1.out 2>/dev/null; true")
    load_stop(t)
    p = mid["plant"]
    homes = p["q2"]["homes"]
    ft = p["last_fault_t_ns"]

    def rel(ns):
        return round((ns - ft) / 1e6, 2) if ns is not None and ns >= 0 and ft >= 0 else None
    q1_open, q2_open = not p["own_closed"], not p["q2"]["closed"]
    trips = {"R1": trip_of(q1["relay"], mid["relay"]), "R2 standby": trip_of(q1[sb], mid.get(sb))}
    trips = {x: v for x, v in trips.items() if v}
    lt = (mid[sb].get("redundancy") or {}).get("last_takeover") or {}
    tk_new = (lt.get("detect_mono_ns") or -1) >= (fo.get("kill_mono_ns") or 1 << 62)
    sb_tk = ((mid[sb].get("redundancy") or {}).get("takeovers") or 0) - ((q1[sb].get("redundancy") or {}).get("takeovers") or 0) \
        if mid[sb].get("pid") == q1[sb].get("pid") else None
    row = {"config": cfg, "fault": fk, "fault_cmd": fault, "run": k, "started": True, "mode": a.mode,
           "loads": loads, "load_cpu_63": SV_CPU[act0], "active_at_load_start": act0, "acted_on": act, "acted_on_pid": pid,
           "load_on_acted_relays_cpu": act == act0, "standby": sb, "false_takeovers_quiet": false_q,
           "quiet_window_s": a.quiet_s, "failover": fo, "clearing_seen": bool(got),
           "takeover": {"reason": lt.get("reason"), "after_the_act": tk_new, "trip_in_first_goose": lt.get("trip"),
                        "role_after": role(mid[sb]), "standby_takeovers_delta": sb_tk},
           "act_to_takeover_ms": round(fo["kill_to_detect_us"] / 1000.0, 2) if "kill_to_detect_us" in fo else None,
           "act_to_first_goose_ms": round(fo["kill_to_goose_us"] / 1000.0, 2) if "kill_to_goose_us" in fo else None,
           "trips": trips, "tripped_by": sorted(trips),
           "breakers": {"q1_open": q1_open, "q2_open": q2_open, "source_open": not p["up_closed"]},
           "homes": {"dark": homes["dark"], "before_q2_dark_from_fault_ms": rel(homes["before_q2_dark_since_ns"]),
                     "beyond_q2_dark_from_fault_ms": rel(homes["beyond_q2_dark_since_ns"])},
           "holds": {"R1": holds(q1["relay"], mid["relay"]), "R2 standby": holds(q1[sb], mid.get(sb))},
           "load_output": lo.strip().splitlines(),
           "after_cleanup": {n: red(s1[n]) for n in ("relay2", "relay2-b")}}
    row["clearing_breaker"] = "Q1" if q1_open else ("Q2" if q2_open else None)
    row["fault_to_clearing_open_ms"] = (row["homes"]["before_q2_dark_from_fault_ms"] if q1_open
                                        else row["homes"]["beyond_q2_dark_from_fault_ms"] if q2_open else None)
    return row


def summarise(rows):
    out = {}
    for cfg in dict.fromkeys(r["config"] for r in rows):
        for fk in dict.fromkeys(r["fault"] for r in rows if r["config"] == cfg):
            rs = [r for r in rows if r["config"] == cfg and r["fault"] == fk]
            st = [r for r in rs if r["started"]]
            cnt = lambda f: {str(k): sum(1 for r in st if f(r) == k) for k in dict.fromkeys(f(r) for r in st)}
            out[f"{cfg} {fk}"] = {
                "config": cfg, "what": CONFIGS[cfg][0], "fault": FAULTS[fk][0], "runs": len(rs), "started": len(st),
                "false_takeovers_quiet": sum(r.get("false_takeovers_quiet", 0) for r in rs),
                "quiet_seconds": sum(r.get("quiet_window_s", 0) for r in rs if "false_takeovers_quiet" in r),
                "clearing_breaker": cnt(lambda r: r["clearing_breaker"]), "homes_dark": cnt(lambda r: r["homes"]["dark"]),
                "tripped_by": cnt(lambda r: " and ".join(r["tripped_by"]) or "nobody"),
                "takeover_reason": cnt(lambda r: r["takeover"]["reason"] if r["takeover"]["after_the_act"] else "none after the act"),
                "fault_to_clearing_open_ms": stats([r["fault_to_clearing_open_ms"] for r in st]),
                "act_to_takeover_ms": stats([r["act_to_takeover_ms"] for r in st]),
                "load_on_acted_relays_cpu": sum(1 for r in st if r["load_on_acted_relays_cpu"]),
                "runs_with_a_hold": sum(1 for r in st if any((h or {}).get("holds", 0) > 0 for h in r["holds"].values()))}
    return out


def write(doc, out):
    doc["summary"] = summarise(doc["runs"])
    with open(out, "w") as f:
        json.dump(doc, f, indent=1)
        f.write("\n")
    L = [f"GridTrip stakes under load, mode {doc['mode']}, {doc['generated']}", doc["what"], doc["timing_note"], ""]
    for key, s in doc["summary"].items():
        f_ = s["fault_to_clearing_open_ms"] or {}
        tk = s["act_to_takeover_ms"] or {}
        L.append(f"{key}: {s['what']}, {s['fault']}: {s['started']} of {s['runs']} started")
        L.append(f"   cleared by {s['clearing_breaker']}, homes dark {s['homes_dark']}, tripped by {s['tripped_by']}")
        L.append(f"   fault to clearing breaker open (model time): median {f_.get('median')} ms, {f_.get('min')} to {f_.get('max')}")
        L.append(f"   {doc['mode']} to takeover (wall clock, hardware): median {tk.get('median')} ms, {tk.get('min')} to {tk.get('max')}; reason {s['takeover_reason']}")
        L.append(f"   false takeovers in {s['quiet_seconds']} s of loaded quiet time before the faults: {s['false_takeovers_quiet']}")
        L.append(f"   runs where the burst load was on the acted on relay's CPU: {s['load_on_acted_relays_cpu']}; runs with a hold: {s['runs_with_a_hold']}")
        L.append("")
    L.append("Every run:")
    for r in doc["runs"]:
        if not r["started"]:
            L.append(f"  {r['config']:5} {r['fault']}{r['run']:>3}  not started: {r['why']}")
            continue
        L.append(f"  {r['config']:5} {r['fault']}{r['run']:>3}  {doc['mode']} {r['acted_on']}, takeover {r['takeover']['reason'] if r['takeover']['after_the_act'] else 'none'} "
                 f"after {r['act_to_takeover_ms']} ms, tripped by {', '.join(r['tripped_by']) or 'nobody'}, {r['clearing_breaker']} open at "
                 f"{r['fault_to_clearing_open_ms']} ms, {r['homes']['dark']} homes dark, false takeovers before the fault {r['false_takeovers_quiet']}")
    with open(os.path.splitext(out)[0] + ".txt", "w") as f:
        f.write("\n".join(L) + "\n")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ip")
    ap.add_argument("--mode", choices=["kill", "hang"], required=True)
    ap.add_argument("--configs", default="K1000,K100,H20,H50")
    ap.add_argument("--faults", default="TI")
    ap.add_argument("--runs", type=int, default=10)
    ap.add_argument("--quiet-s", type=int, default=10)
    ap.add_argument("--ifname", default="ena0")
    ap.add_argument("--out", required=True)
    a = ap.parse_args()
    t = Target(a.ip)
    _, uname, _ = t.sh("uname -a")
    doc = {"generated": datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"), "mode": a.mode,
           "target": {"uname": uname.strip()},
           "what": ("R2's active relay " + ("killed with SIGKILL" if a.mode == "kill" else "frozen with SIGSTOP (alive but hung)")
                    + " at a fault's inception, under a CPU load, per standby configuration. Plan: docs/notes/hardware.md, run "
                    + ("13." if a.mode == "kill" else "14.")),
           "timing_note": "Measured on hardware (QNX OS 8.0.5, AWS Graviton3). Fault and breaker times are model time (the plant's "
                          "sample clock); act to takeover is wall clock, CLOCK_MONOTONIC of the target.",
           "configs": {}, "runs": []}
    os.makedirs(os.path.dirname(os.path.abspath(a.out)), exist_ok=True)
    for cfg in a.configs.split(","):
        doc["configs"][cfg] = {"what": CONFIGS[cfg][0], **start_config(a, cfg)}
        print(f"{cfg}: {doc['configs'][cfg]}", flush=True)
        for fk in a.faults:
            for k in range(1, a.runs + 1):
                try:
                    row = one_run(t, a, cfg, fk, k)
                except Exception as e:  # noqa: BLE001  a failed run is logged, not hidden
                    load_stop(t)
                    row = {"config": cfg, "fault": fk, "run": k, "started": False, "why": f"runner error: {e!r}"[:400]}
                doc["runs"].append(row)
                if not row["started"]:
                    print(f"  {cfg} {fk}{k:>3}  not started: {row['why']}", flush=True)
                else:
                    print(f"  {cfg} {fk}{k:>3}  takeover {row['takeover']['reason'] if row['takeover']['after_the_act'] else 'none'} "
                          f"{row['act_to_takeover_ms']} ms, {row['tripped_by']}, {row['clearing_breaker']} at {row['fault_to_clearing_open_ms']} ms, "
                          f"{row['homes']['dark']} dark, false before {row['false_takeovers_quiet']}", flush=True)
                write(doc, a.out)
    load_stop(t)
    write(doc, a.out)
    print(open(os.path.splitext(a.out)[0] + ".txt").read())
    return 0


if __name__ == "__main__":
    sys.exit(main())
