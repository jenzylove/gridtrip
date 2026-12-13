#!/usr/bin/env python3
"""What the standby saves: homes left dark when the downstream relay R2 dies.

Runs on the coordination setup (deploy/start-coord.sh) and restarts it in three
ways, one after the other (the binaries must be installed: deploy/install.sh):

  pair_kernel  R2 as a hot standby pair (GT_STANDBY=1), the standby holding the
               kernel WATCH on the active relay: cases A and D
  pair_hb      the same pair with -W0: no WATCH, the standby finds a dead relay
               only by its missing heartbeat: cases C and E
  single       R2 alone, no standby: case B

Cases (docs/notes/stakes.md, written before the runs):

  A  pair, kernel death notice   fault AG 0.75 perm (beyond Q2, R2 51)
  B  no standby                  fault AG 0.75 perm
  C  pair, heartbeat only        fault AG 0.75 perm
  D  pair, kernel death notice   fault 3PH 0.6 perm (R2 50, instant)
  E  pair, heartbeat only        fault 3PH 0.6 perm

Each run: gt-failover -F writes the fault to /dev/gridtrip/plant and at once
kills the active R2 with SIGKILL (it then reads the standby's node for its
takeover). Everything is judged from what the QNX processes report: the plant
(fault inception, breakers, q2.homes), the relay nodes (trips, last_trip,
redundancy), the breaker IEDs and gt-failover's JSON line. Breaker and fault
times are model time (the plant's sample clock); kill to takeover is wall
clock (CLOCK_MONOTONIC of the target): emulated on QEMU.

Usage: live_stakes.py <ip> [--runs 10] [--cases ABCDE] [--out evidence/live/<date>-stakes.json]
       [--keep-delay-ms 2000] [--hb 8,500] [--emulated yes]
"""
import argparse
import datetime
import json
import os
import statistics
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from live_coord import Target, wait_for  # noqa: E402

FAULT_51 = "fault AG 0.75 0 0 perm"
FAULT_50 = "fault 3PH 0.6 0 0 perm"
CASES = {
    "A": {"config": "pair_kernel", "fault": FAULT_51, "title": "R2 standby pair, kernel death notice, timed (51) fault"},
    "B": {"config": "single", "fault": FAULT_51, "title": "R2 with no standby, timed (51) fault"},
    "C": {"config": "pair_hb", "fault": FAULT_51, "title": "R2 standby pair, heartbeat only, timed (51) fault"},
    "D": {"config": "pair_kernel", "fault": FAULT_50, "title": "R2 standby pair, kernel death notice, instant (50) fault"},
    "E": {"config": "pair_hb", "fault": FAULT_50, "title": "R2 standby pair, heartbeat only, instant (50) fault"},
}
R1_BACKUP_MS = 857.25          # R1's operate time for FAULT_51 with R2 out (evidence/live/2026-12-12-coordination.json)
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def state(t, pair):
    nodes = ["plant", "relay", "relay2", "breaker", "breaker2"] + (["relay2-b"] if pair else [])
    rc, out, err = t.sh("; ".join(f"cat /dev/gridtrip/{n} 2>/dev/null || echo '{{}}'; echo '@@'" for n in nodes))
    parts = [x.strip() for x in out.split("@@")[:len(nodes)]]
    d = {}
    for n, x in zip(nodes, parts):
        try:
            d[n] = json.loads(x) if x else {}
        except ValueError:
            d[n] = {}
    return d


def r2_nodes(pair):
    return ["relay2", "relay2-b"] if pair else ["relay2"]


def role(r):
    return (r.get("redundancy") or {}).get("role")


def healthy(t, pair, timeout=90):
    """Back to normal as an operator would: plant reset (fault gone, breakers closed), relays reset;
    for a pair, wait until one relay is active, the other is a watching standby, and neither has
    taken over in the last 3 s."""
    t.write("plant", "reset")
    for n in ["relay"] + r2_nodes(pair):
        t.write(n, "reset_lockout")
    t0 = time.time()
    last_close = last_reset = 0.0
    while time.time() - t0 < timeout:
        s = state(t, pair)
        p, r1 = s["plant"], s["relay"]
        if not p or not r1 or not s["breaker"] or not s["breaker2"]:
            time.sleep(0.5)
            continue
        q2 = p["q2"]
        if p["fault_active"]:
            t.write("plant", "clear")
        r2s = {n: s[n] for n in r2_nodes(pair) if s.get(n)}
        if time.time() - last_reset > 1.0:
            for n, r in [("relay", r1)] + list(r2s.items()):
                if r.get("trip") or r.get("lockout") or r.get("bf_trip"):
                    t.write(n, "reset_lockout"); last_reset = time.time()
        r2_trip = any(r.get("trip") for r in r2s.values())
        if time.time() - last_close > 1.0:
            if not p["up_closed"]:
                t.write("breaker", "close_upstream"); last_close = time.time()
            elif not p["own_closed"] and not r1["trip"]:
                t.write("breaker", "close_own"); last_close = time.time()
            elif not q2["closed"] and not r2_trip:
                t.write("breaker2", "close_own"); last_close = time.time()
        if pair:
            act = [n for n, r in r2s.items() if role(r) == "active"]
            sb = [n for n, r in r2s.items() if role(r) == "standby"]
            ages = [((r.get("redundancy") or {}).get("last_takeover") or {}).get("age_ms", 1e9) for r in r2s.values()]
            pair_ok = (len(r2s) == 2 and len(act) == 1 and len(sb) == 1
                       and r2s[sb[0]]["redundancy"]["watching"] == 1 and min(ages) > 3000)
            r2 = r2s[act[0]] if len(act) == 1 else None
        else:
            r2 = r2s.get("relay2")
            pair_ok = r2 is not None
        good = (pair_ok and r2 is not None
                and not r1["trip"] and not r1["bf_trip"] and not any(r1["picked50"]) and not any(r1["picked51"])
                and not r2["trip"] and not any(r2["picked50"]) and not any(r2["picked51"])
                and p["own_closed"] and p["up_closed"] and q2["closed"] and not p["fault_active"]
                and not p["jammed"] and not q2["jammed"]
                and s["breaker"]["own_closed"] and s["breaker2"]["own_closed"]
                and r1["breaker"]["valid"] and r2["breaker"]["valid"]
                and 180 < max(r1["i_rms"]) < 300 and 80 < max(r2["i_rms"]) < 160
                and q2["homes"]["dark"] == 0)
        if good:
            time.sleep(0.5)
            return state(t, pair)
        time.sleep(0.5)
    return None


def trip_of(r0, r1):
    """The relay's new trip between two reads of its node, if the same process tripped."""
    if not r0 or not r1 or r0.get("pid") != r1.get("pid") or r1.get("trips", 0) <= r0.get("trips", 0):
        return None
    lt = r1.get("last_trip") or {}
    return {"element": lt.get("element"), "phase": lt.get("phase"), "i_a": lt.get("i_a"),
            "operate_ms": lt.get("operate_ms"), "t_trip_ns": lt.get("t_trip_ns"), "t_fault_ns": lt.get("t_fault_ns")}


def holds(r0, r1):
    if not r0 or not r1 or r0.get("pid") != r1.get("pid"):
        return None
    return {"holds": r1["sv"]["holds"] - r0["sv"]["holds"], "held_ms": round(r1["sv"]["held_ms"] - r0["sv"]["held_ms"], 2),
            "lost": r1["sv"]["lost"] - r0["sv"]["lost"]}


def one_run(t, case, k, args_r2):
    spec = CASES[case]
    pair = spec["config"] != "single"
    s0 = healthy(t, pair)
    if not s0:
        return {"case": case, "run": k, "started": False, "as_expected": False,
                "why": "the feeder could not be brought back to normal before the fault"}
    if pair:
        act = [n for n in r2_nodes(True) if role(s0[n]) == "active"][0]
        sb = [n for n in r2_nodes(True) if n != act][0]
    else:
        act, sb = "relay2", None
    pid = s0[act]["pid"]
    fault0 = s0["plant"]["last_fault_t_ns"]
    cmd = f"/data/gridtrip/bin/gt-failover -F '{spec['fault']}' " + (f"-w /dev/gridtrip/{sb} " if sb else "") + str(pid)
    rc, out, err = t.sh(cmd, timeout=30)
    try:
        fo = json.loads(out.strip().splitlines()[-1])
    except (ValueError, IndexError):
        fo = {"error": (out + err).strip()}

    def cleared():
        p = state(t, pair)["plant"]
        return p.get("last_fault_t_ns", -1) != fault0 and (not p["own_closed"] or not p["q2"]["closed"])
    got = wait_for(cleared, 10, 0.2)
    time.sleep(1.5)                          # R1 would trip after the clearing if it was still timing
    s1 = state(t, pair)
    p = s1["plant"]
    homes = p["q2"]["homes"]
    ft = p["last_fault_t_ns"]

    def rel(ns):
        return round((ns - ft) / 1e6, 2) if ns is not None and ns >= 0 and ft >= 0 else None
    row = {"case": case, "run": k, "started": True, "fault": spec["fault"], "killed": act, "killed_pid": pid,
           "standby": sb, "failover": fo, "fault_t_ns": ft, "clearing_seen": bool(got)}
    trips = {"R1": trip_of(s0["relay"], s1["relay"])}
    for n in r2_nodes(pair):
        trips["R2 " + ("a" if n == "relay2" else "b")] = trip_of(s0.get(n), s1.get(n))
    row["trips"] = {k_: v for k_, v in trips.items() if v}
    row["tripped_by"] = sorted(row["trips"])
    row["holds"] = {"R1": holds(s0["relay"], s1["relay"])}
    if sb:
        row["holds"]["R2 standby"] = holds(s0[sb], s1.get(sb))
    q1_open, q2_open = not p["own_closed"], not p["q2"]["closed"]
    row["breakers"] = {"q1_open": q1_open, "q2_open": q2_open, "source_open": not p["up_closed"],
                       "q1_ops": {k_: s1["breaker"]["ops"][k_] - s0["breaker"]["ops"][k_] for k_ in ("open_own", "open_upstream")},
                       "q2_ops": {"open_own": s1["breaker2"]["ops"]["open_own"] - s0["breaker2"]["ops"]["open_own"]},
                       "q2_opened_by_goose_of": (s1["breaker2"].get("last_op") or {}).get("relay") if q2_open else None}
    row["homes"] = {"before_q2": homes["before_q2"], "beyond_q2": homes["beyond_q2"], "dark": homes["dark"],
                    "before_q2_dark_from_fault_ms": rel(homes["before_q2_dark_since_ns"]),
                    "beyond_q2_dark_from_fault_ms": rel(homes["beyond_q2_dark_since_ns"])}
    clearing = "Q1" if q1_open else ("Q2" if q2_open else None)
    row["clearing_breaker"] = clearing
    row["fault_to_clearing_open_ms"] = (row["homes"]["before_q2_dark_from_fault_ms"] if clearing == "Q1"
                                        else row["homes"]["beyond_q2_dark_from_fault_ms"] if clearing == "Q2" else None)
    tk = None
    if sb and s1.get(sb):
        lt = (s1[sb].get("redundancy") or {}).get("last_takeover") or {}
        tk = {"reason": lt.get("reason"), "trip_in_first_goose": lt.get("trip"), "role_after": role(s1[sb])}
    row["takeover"] = tk
    row["kill_to_takeover_ms_emulated"] = round(fo["kill_to_detect_us"] / 1000.0, 2) if "kill_to_detect_us" in fo else None
    row["kill_to_first_goose_ms_emulated"] = round(fo["kill_to_goose_us"] / 1000.0, 2) if "kill_to_goose_us" in fo else None

    checks = []

    def check(label, cond):
        checks.append({"check": label, "ok": bool(cond)})
        return bool(cond)
    ok = check("the fault was applied and the active R2 killed", fo.get("kill_rc") == 0 and "fault_written_to_kill_us" in fo)
    ok &= check("a breaker cleared the fault", bool(got))
    if case in ("A", "D"):
        ok &= check("the standby took over on the kernel death notice", (tk or {}).get("reason") == "peer_died")
        ok &= check("Q2 opened, Q1 closed, R1 did not trip", q2_open and not q1_open and "R1" not in row["trips"])
        ok &= check("1,000 homes dark (beyond Q2 only)", homes["dark"] == homes["beyond_q2"])
        lim = 400.0 if case == "A" else 100.0
        f2o = row["fault_to_clearing_open_ms"]
        ok &= check(f"fault to Q2 open below {lim:.0f} ms", f2o is not None and f2o < lim)
    elif case == "B":
        r1t = row["trips"].get("R1") or {}
        om = r1t.get("operate_ms")
        ok &= check("R1 tripped and opened Q1, Q2 stayed closed", q1_open and not q2_open and bool(r1t))
        ok &= check("2,000 homes dark (the whole feeder)", homes["dark"] == homes["before_q2"] + homes["beyond_q2"])
        ok &= check(f"R1 operate within 2 % + 30 ms of {R1_BACKUP_MS} ms",
                    om is not None and abs(om - R1_BACKUP_MS) <= 0.02 * R1_BACKUP_MS + 30.0)
    else:   # C, E
        ok &= check("the standby took over on its heartbeat (no death notice)", (tk or {}).get("reason") == "peer_silent")
        ok &= check("Q2 opened, Q1 closed", q2_open and not q1_open)
        ok &= check("1,000 homes dark (beyond Q2 only)", homes["dark"] == homes["beyond_q2"])
    row["checks"] = checks
    row["as_expected"] = ok

    if not pair:     # R2 back in service for the next run (it has no gt-keep)
        t.sh(f"cd /data/gridtrip/bin && ({args_r2} </dev/null >/data/gridtrip/log/gt-relay2.out 2>&1 &) ; sleep 2")
    return row


def start_config(cfg, a):
    env = dict(os.environ)
    for k_ in ("GT_STANDBY", "GT_RELAY2_ARGS", "GT_KEEP_DELAY_MS", "GT_STANDBY_ARGS"):
        env.pop(k_, None)
    if cfg != "single":
        env["GT_STANDBY"] = "1"
        env["GT_KEEP_DELAY_MS"] = str(a.keep_delay_ms)
        env["GT_RELAY2_ARGS"] = f"-H {a.hb}" + (" -W0" if cfg == "pair_hb" else "")
    r = subprocess.run(["bash", os.path.join(ROOT, "deploy", "start-coord.sh"), a.ip], env=env, capture_output=True, text=True)
    if "started" not in r.stdout:
        raise RuntimeError(f"start-coord.sh did not start {cfg}: {r.stdout[-800:]} {r.stderr[-400:]}")
    time.sleep(10)
    return {"GT_STANDBY": env.get("GT_STANDBY", "0"), "GT_RELAY2_ARGS": env.get("GT_RELAY2_ARGS", ""),
            "GT_KEEP_DELAY_MS": env.get("GT_KEEP_DELAY_MS")}


def quiet_baseline(t, seconds):
    """The pair with no fault and no kill: any takeover in this time is a false one."""
    def snap():
        s = state(t, True)
        return {n: {"pid": s[n].get("pid"), "role": role(s[n]), **{k: (s[n].get("redundancy") or {}).get(k) for k in
                ("takeovers", "stepdowns", "hb_ms", "lag_max", "hb_miss", "death_notice", "last_takeover")}}
                for n in r2_nodes(True) if s.get(n)}
    s0 = snap()
    time.sleep(seconds)
    s1 = snap()
    false = 0
    for n in s1:
        if n in s0 and s0[n]["pid"] == s1[n]["pid"]:
            false += (s1[n]["takeovers"] or 0) - (s0[n]["takeovers"] or 0)
        else:
            false += 1      # a relay restarted: counted as a fault of the baseline
    return {"seconds": seconds, "before": s0, "after": s1, "false_takeovers": false}


def stats(xs):
    xs = [x for x in xs if x is not None]
    if not xs:
        return None
    return {"n": len(xs), "min": round(min(xs), 2), "max": round(max(xs), 2), "mean": round(statistics.mean(xs), 2),
            "median": round(statistics.median(xs), 2)}


def summarise(rows):
    out = {}
    for c in sorted({r["case"] for r in rows}):
        rs = [r for r in rows if r["case"] == c]
        st = [r for r in rs if r["started"]]
        who = {}
        for r in st:
            key = " and ".join(r["tripped_by"]) or "nobody"
            who[key] = who.get(key, 0) + 1
        clr = {}
        for r in st:
            clr[str(r["clearing_breaker"])] = clr.get(str(r["clearing_breaker"]), 0) + 1
        dark = {}
        for r in st:
            dark[str(r["homes"]["dark"])] = dark.get(str(r["homes"]["dark"]), 0) + 1
        out[c] = {"title": CASES[c]["title"], "fault": CASES[c]["fault"], "runs": len(rs), "started": len(st),
                  "as_expected": sum(r["as_expected"] for r in rs),
                  "tripped_by": who, "clearing_breaker": clr, "homes_dark": dark,
                  "fault_to_clearing_open_ms_model_time": stats([r["fault_to_clearing_open_ms"] for r in st]),
                  "kill_to_takeover_ms_emulated": stats([r["kill_to_takeover_ms_emulated"] for r in st]),
                  "kill_to_first_goose_ms_emulated": stats([r["kill_to_first_goose_ms_emulated"] for r in st]),
                  "r1_operate_ms_model_time": stats([(r["trips"].get("R1") or {}).get("operate_ms") for r in st]),
                  "r2_operate_ms_model_time": stats([(r["trips"].get("R2 a") or r["trips"].get("R2 b") or {}).get("operate_ms")
                                                     for r in st]),
                  "fault_written_to_kill_us_emulated": stats([r["failover"].get("fault_written_to_kill_us") for r in st]),
                  "runs_with_a_hold": sum(1 for r in st if any((h or {}).get("holds", 0) > 0 for h in r["holds"].values()))}
    return out


def text_summary(doc):
    L = [f"GridTrip stakes runs, {doc['generated']}", doc["timing_note"], "",
         "Homes: 1,000 before Q2 and 1,000 beyond Q2 (illustrative, 2.5 kVA per home after diversity).", ""]
    for c, s in doc["summary"].items():
        f = s["fault_to_clearing_open_ms_model_time"] or {}
        kt = s["kill_to_takeover_ms_emulated"] or {}
        L.append(f"Case {c}: {s['title']} ({s['fault']})")
        L.append(f"  as expected {s['as_expected']} of {s['runs']}; tripped by {s['tripped_by']}; cleared by {s['clearing_breaker']}")
        L.append(f"  homes dark {s['homes_dark']}")
        L.append(f"  fault to clearing breaker open (model time): median {f.get('median')} ms, {f.get('min')} to {f.get('max')}")
        if kt:
            L.append(f"  kill to takeover ({'emulated' if doc.get('emulated', True) else 'wall clock, hardware'}): median {kt.get('median')} ms, {kt.get('min')} to {kt.get('max')}")
        if s["r1_operate_ms_model_time"]:
            L.append(f"  R1 operate (model time): {s['r1_operate_ms_model_time']}")
        if s["r2_operate_ms_model_time"]:
            L.append(f"  R2 standby decision (model time): {s['r2_operate_ms_model_time']}")
        L.append(f"  runs with a measurement hold in a relay: {s['runs_with_a_hold']}")
        L.append("")
    L.append("Every run:")
    for r in doc["runs"]:
        if not r["started"]:
            L.append(f"  {r['case']}{r['run']:>3}  not started: {r['why']}")
            continue
        L.append(f"  {r['case']}{r['run']:>3}  {'as expected' if r['as_expected'] else 'NOT as expected'}  killed {r['killed']}, "
                 f"tripped by {', '.join(r['tripped_by']) or 'nobody'}, {r['clearing_breaker']} open at "
                 f"{r['fault_to_clearing_open_ms']} ms, {r['homes']['dark']} homes dark, takeover "
                 f"{(r['takeover'] or {}).get('reason')} after {r['kill_to_takeover_ms_emulated']} ms")
        for ch in r["checks"]:
            if not ch["ok"]:
                L.append(f"        failed: {ch['check']}")
    return "\n".join(L) + "\n"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ip")
    ap.add_argument("--runs", type=int, default=10)
    ap.add_argument("--cases", default="ABCDE")
    ap.add_argument("--out", default=None)
    ap.add_argument("--keep-delay-ms", type=int, default=2000)
    ap.add_argument("--hb", default="8,500")
    ap.add_argument("--ifname", default="vtnet0")
    ap.add_argument("--emulated", default="yes")
    ap.add_argument("--baseline-s", type=int, default=0,
                    help="before the heartbeat only cases: run the pair this long with no fault and no kill, count takeovers")
    a = ap.parse_args()
    date = datetime.datetime.now().strftime("%Y-%m-%d")
    out = a.out or os.path.join(ROOT, "evidence", "live", f"{date}-stakes.json")
    t = Target(a.ip)
    _, uname, _ = t.sh("uname -a; pidin info | head -2")
    rows, configs, baselines = [], {}, {}
    order = [("pair_kernel", "AD"), ("pair_hb", "CE"), ("single", "B")]
    for cfg, cs in order:
        cs = [c for c in cs if c in a.cases]
        if not cs:
            continue
        env = start_config(cfg, a)
        _, procs, _ = t.sh("pidin -F '%N %A' | grep -E 'gt-(plant|relay|breaker|keep)'")
        _, r2args, _ = t.sh("pidin -F '%A' | grep 'gt-relay' | grep -- '-n 2' | grep -v gt-keep | head -1")
        r2args = r2args.strip() if r2args.strip().startswith("./gt-relay") else f"./gt-relay -i {a.ifname} -n 2"
        configs[cfg] = {"env": env, "processes": procs.strip().splitlines()}
        print(f"{cfg}: {env}", flush=True)
        if cfg == "pair_hb" and a.baseline_s > 0:
            baselines[cfg] = quiet_baseline(t, a.baseline_s)
            print(f"  quiet baseline: {baselines[cfg]}", flush=True)
        for c in cs:
            for k in range(1, a.runs + 1):
                row = one_run(t, c, k, r2args)
                rows.append(row)
                if not row["started"]:
                    print(f"  {c}{k:>3}  not started: {row['why']}", flush=True)
                    continue
                print(f"  {c}{k:>3}  {'ok ' if row['as_expected'] else 'NOT'}  killed {row['killed']}, tripped by "
                      f"{', '.join(row['tripped_by']) or 'nobody'}, {row['clearing_breaker']} open at {row['fault_to_clearing_open_ms']} ms, "
                      f"{row['homes']['dark']} homes dark, takeover {(row['takeover'] or {}).get('reason')} "
                      f"{row['kill_to_takeover_ms_emulated']} ms", flush=True)
                for ch in row["checks"]:
                    if not ch["ok"]:
                        print(f"        failed: {ch['check']}", flush=True)
    doc = {
        "generated": datetime.datetime.now().astimezone().isoformat(timespec="seconds"),
        "target": {"uname": uname.strip()},
        "emulated": a.emulated == "yes",
        "what": ("The downstream relay R2 of the two relay feeder is killed (SIGKILL) at the inception of a fault beyond Q2, "
                 "with a hot standby that holds the kernel WATCH (A, D), with a standby that only checks heartbeats (C, E), "
                 "and with no standby (B). Plan and pass rules: docs/notes/stakes.md, written before the runs."),
        "homes_note": ("Homes per section are illustrative round numbers from the grid configuration (tap_homes, far_homes): "
                       "1,000 homes for each 2.5 MVA load, 2.5 kVA per home after diversity. A section is dark from the sample "
                       "its supply breaker's auxiliary contact reports open (plant model)."),
        "timing_note": ("Fault to breaker open and operate times are model time (the plant's and relays' sample clock, from the "
                        "fault's exact inception). Kill to takeover and kill to first GOOSE are wall clock on CLOCK_MONOTONIC of "
                        "the target, measured on QNX 8.0 under QEMU/KVM nested in WSL2: emulated. The kill follows the fault "
                        "write at once; the model starts the fault at the next 0 degree point of phase A, so the kill lands up to "
                        "one power cycle (20 ms) before the fault's inception. Standby heartbeat window -H " + a.hb +
                        " (the QEMU setting), gt-keep restart delay " + str(a.keep_delay_ms) + " ms.")
        if a.emulated == "yes" else
        ("Fault to breaker open and operate times are model time (the sample clock). Kill to takeover and kill to first "
         "GOOSE are wall clock on CLOCK_MONOTONIC of the target, measured on hardware. Standby heartbeat window -H " + a.hb +
         ", gt-keep restart delay " + str(a.keep_delay_ms) + " ms."),
        "configs": configs,
        "quiet_baseline": baselines,
        "summary": summarise(rows),
        "runs": rows,
    }
    os.makedirs(os.path.dirname(out), exist_ok=True)
    with open(out, "w") as f:
        json.dump(doc, f, indent=1)
        f.write("\n")
    txt = text_summary(doc)
    with open(os.path.splitext(out)[0] + ".txt", "w") as f:
        f.write(txt)
    print(txt)
    print(f"saved {os.path.relpath(out, ROOT)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
