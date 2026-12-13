#!/usr/bin/env python3
"""Kill the active relay in the middle of a fault and check the breaker still trips.

Needs a hot standby pair on the target (GT_STANDBY=1 deploy/start.sh): relay a
(/dev/gridtrip/relay) and relay b (/dev/gridtrip/relay-b), each kept running by
gt-keep. Every run applies the same 51 band fault (temporary three phase fault at
5 km, about 2.4 kA, about 400 ms on the IEC curve). In a kill run, gt-failover on
the target sends SIGKILL to the active relay delay_ms after the fault, then reads
the standby's node until it reports its takeover. The standby, which has been
timing the fault since it began, must publish its GOOSE, trip the breaker on the
curve, reclose it, and the killed relay must come back (gt-keep) as the standby
without the breaker moving again. Baseline runs are the same fault with no kill.

Everything is judged from what the QNX processes report: the relay nodes, the
standby's event stream, /dev/gridtrip/breaker and /dev/gridtrip/plant.

Usage: live_standby.py <ip> [--runs 10] [--baseline 10] [--delay-ms 150] [--label standby]
"""
import argparse
import datetime
import json
import os
import statistics
import subprocess
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from live_scenarios import SSH_OPTS, USER, Target, iec_si, wait_for  # noqa: E402

FAULT = "fault 3PH 0.5 0 0 temp"
NODES = {"a": "relay", "b": "relay-b"}
EVENTS = {"a": "events", "b": "events-b"}


class Pump:
    """One relay event stream, read over ssh while a run lasts."""

    def __init__(self, ip, node):
        self.events = []
        self.lock = threading.Lock()
        self.p = subprocess.Popen(["ssh", "-tt"] + SSH_OPTS + [f"{USER}@{ip}", f"exec cat /dev/gridtrip/{node}"],
                                  stdout=subprocess.PIPE, stdin=subprocess.PIPE, text=True)
        threading.Thread(target=self._run, daemon=True).start()

    def _run(self):
        for line in self.p.stdout:
            line = line.strip()
            if line.startswith("{"):
                try:
                    e = json.loads(line)
                except ValueError:
                    continue
                with self.lock:
                    self.events.append(e)

    def last_seq(self):
        with self.lock:
            return self.events[-1]["seq"] if self.events else -1

    def since(self, seq):
        with self.lock:
            return [e for e in self.events if e["seq"] > seq]

    def close(self):
        self.p.terminate()


def pair_state(t):
    rc, out, err = t.sh("for n in relay relay-b breaker plant; do cat /dev/gridtrip/$n 2>/dev/null || echo '{}'; echo '@@'; done")
    parts = [x.strip() for x in out.split("@@")[:4]]
    a, b, brk, p = (json.loads(x) if x else {} for x in parts)
    return {"a": a, "b": b}, brk, p


def roles(rel):
    act = [k for k, r in rel.items() if (r.get("redundancy") or {}).get("role") == "active"]
    sb = [k for k, r in rel.items() if (r.get("redundancy") or {}).get("role") == "standby"]
    return act, sb


def healthy_pair(t, timeout=60):
    t.write("plant", "reset")
    t0 = time.time()
    last_close = 0.0
    while time.time() - t0 < timeout:
        rel, b, p = pair_state(t)
        act, sb = roles(rel)
        if len(act) == 1:
            r = rel[act[0]]
            if r.get("lockout") or r.get("bf_trip"):
                t.write(NODES[act[0]], "reset_lockout")
            if p.get("fault_active"):
                t.write("plant", "clear")
            if p.get("up_closed") and not p.get("own_closed") and not r.get("trip") and time.time() - last_close > 1.0:
                t.write("breaker", "close_own"); last_close = time.time()
            good = (len(sb) == 1 and rel[sb[0]]["redundancy"]["watching"] == 1
                    and r["ar_state"] == "READY" and not r["trip"] and not r["lockout"]
                    and not any(r["picked50"]) and not any(r["picked51"])
                    and p["own_closed"] and p["up_closed"] and not p["fault_active"]
                    and b["own_closed"] and r["breaker"]["valid"] and 200 < max(r["i_rms"]) < 330)
            if good:
                time.sleep(0.5)
                return pair_state(t)
        time.sleep(0.5)
    return None


def one_run(t, k, kill, delay_ms):
    st = healthy_pair(t)
    if not st:
        return {"run": k, "kill": kill, "ok": False, "why": "the pair was not healthy before the fault"}
    rel0, b0, p0 = st
    act, sb = roles(rel0)
    act, sb = act[0], sb[0]
    watch = sb if kill else act              # the relay that trips in this run
    pump = Pump(t.ip, EVENTS[watch])
    time.sleep(1.0)
    seq0 = pump.last_seq()
    ops0 = b0["ops"]
    pid = rel0[act]["pid"]
    trips0 = rel0[watch]["trips"]
    t0_relay = rel0[watch]["t_ns"]              # the stream replays up to 100 old lines, sometimes late: keep only newer ones
    if kill:
        cmd = f"echo '{FAULT}' > /dev/gridtrip/plant && /data/gridtrip/bin/gt-failover -d {delay_ms} -w /dev/gridtrip/{NODES[sb]} {pid}"
    else:
        cmd = f"echo '{FAULT}' > /dev/gridtrip/plant"
    rc, out, err = t.sh(cmd)
    fo = None
    if kill:
        try:
            fo = json.loads(out.strip().splitlines()[-1])
        except (ValueError, IndexError):
            fo = {"error": (out + err).strip()}
    # done when the relay that trips reports a new trip and the breaker is closed again (reclosed)
    def done():
        rel, b, p = pair_state(t)
        r = rel.get(watch) or {}
        return r.get("trips", 0) > trips0 and p.get("own_closed") and r.get("ar_state") in ("RECLAIM", "READY")
    got = wait_for(done, 10, 0.3)
    time.sleep(0.5)
    evs = [e for e in pump.since(seq0) if e.get("t_ns", -1) > t0_relay]
    pump.close()
    row = {"run": k, "kill": kill, "active_before": act, "tripped_by": watch, "events": [e["type"] for e in evs]}
    trips = [e for e in evs if e["type"] == "TRIP"]
    opens = [e for e in evs if e["type"] == "BREAKER_OPEN"]
    checks = []

    def check(label, cond):
        checks.append({"check": label, "ok": bool(cond)})
        return bool(cond)

    r_after = pair_state(t)[0][watch]
    lt = r_after.get("last_trip") or {}
    row["last_trip_node"] = lt
    if trips and lt:                            # the TRIP the relay itself reports as its last one
        trips = [e for e in trips if e.get("t_ns") == lt.get("t_trip_ns")]
    row["trip_source"] = "events" if trips else "node"
    if not trips and r_after.get("trips", 0) > trips0 and lt:
        # the event stream missed the line: the relay's own record of its last trip
        trips = [{"element": lt["element"], "i_a": lt["i_a"], "operate_ms": lt["operate_ms"], "held_ms": None,
                  "t_fault_ns": lt["t_fault_ns"], "sample_to_goose_us": lt["sample_to_goose_us"]}]
    ok = check("the relay tripped and the breaker reclosed", bool(got) and bool(trips))
    if trips:
        e = trips[0]
        row["trip_event"] = e
        tms = r_after["settings"]["tms"]; pk = r_after["settings"]["pickup51_a"]
        curve_ms = iec_si(tms, e["i_a"] / pk) * 1e3
        om = e.get("operate_ms"); held = e.get("held_ms")          # None: only the node's record, hold time unknown
        row.update({"element": e["element"], "i_a": e["i_a"], "operate_ms": om, "held_ms": held,
                    "timed_ms": round(om - held, 2) if om is not None and held is not None else None,
                    "curve_ms": round(curve_ms, 1), "sample_to_goose_us_emulated": e.get("sample_to_goose_us")})
        ok &= check("tripped by 51 on the curve (timed within 2 % + 30 ms)",
                    e["element"] == "51" and om is not None and abs(om - (held or 0.0) - curve_ms) <= 0.02 * curve_ms + 30.0)
        if opens and e.get("t_fault_ns", -1) >= 0:
            row["fault_to_breaker_open_ms"] = round((opens[0]["t_ns"] - e["t_fault_ns"]) / 1e6, 2)
    if kill:
        row["failover"] = fo
        ok &= check("the standby saw the active relay die (kernel death notice)", (fo or {}).get("reason") == "peer_died")
        ok &= check("the standby's first GOOSE left after the kill", (fo or {}).get("kill_to_goose_us", -1) > 0)
    # rejoin: the killed relay comes back (gt-keep) as the standby and stays silent
    time.sleep(0.5)
    rej = wait_for(lambda: (lambda rel: roles(rel)[0] == [watch] and len(roles(rel)[1]) == 1
                            and rel[roles(rel)[1][0]]["redundancy"]["watching"] == 1)(pair_state(t)[0]), 10, 0.3)
    time.sleep(1.0)
    rel1, b1, p1 = pair_state(t)
    d_open = b1["ops"]["open_own"] - ops0["open_own"]
    d_close = b1["ops"]["close_own"] - ops0["close_own"]
    row["breaker_ops"] = {"open_own": d_open, "close_own": d_close, "last_relay": (b1.get("last_op") or {}).get("relay")}
    ok &= check("the breaker opened once and closed once (no double trip)", d_open == 1 and d_close == 1)
    ok &= check("the relay that tripped is the active one afterwards", roles(rel1)[0] == [watch])
    if kill:
        other = act
        r_new = rel1.get(other) or {}
        row["rejoined"] = {"role": (r_new.get("redundancy") or {}).get("role"), "pid": r_new.get("pid"),
                           "old_pid": pid, "goose_tx": (r_new.get("goose") or {}).get("tx"),
                           "watching": (r_new.get("redundancy") or {}).get("watching")}
        ok &= check("the killed relay was restarted and rejoined as the standby", bool(rej) and r_new.get("pid") != pid
                    and row["rejoined"]["role"] == "standby")
        ok &= check("the rejoined standby has sent no GOOSE", row["rejoined"]["goose_tx"] == 0)
    row["checks"] = checks
    row["ok"] = ok
    return row


def stats(xs):
    xs = [x for x in xs if x is not None]
    if not xs:
        return None
    return {"n": len(xs), "min": round(min(xs), 2), "max": round(max(xs), 2), "mean": round(statistics.mean(xs), 2),
            "median": round(statistics.median(xs), 2)}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ip")
    ap.add_argument("--runs", type=int, default=10, help="kill runs")
    ap.add_argument("--baseline", type=int, default=10, help="runs with no kill")
    ap.add_argument("--delay-ms", type=int, default=150, help="kill this long after the fault is applied")
    ap.add_argument("--label", default="standby")
    ap.add_argument("--emulated", default="yes")
    ap.add_argument("--out", default=None)
    a = ap.parse_args()
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    date = datetime.datetime.now().strftime("%Y-%m-%d")
    out = a.out or os.path.join(root, "evidence", "live", f"{date}-{a.label}.json")
    t = Target(a.ip)
    _, uname, _ = t.sh("uname -a")
    _, procs, _ = t.sh("pidin -F '%N %A' | grep -E 'gt-(plant|relay|breaker|keep)'")
    rel, b, p = pair_state(t)
    stand0 = {k: (r.get("redundancy") or {}) for k, r in rel.items()}

    runs = []
    plan = [False] * a.baseline + [True] * a.runs
    for i, kill in enumerate(plan):
        row = one_run(t, i + 1, kill, a.delay_ms)
        runs.append(row)
        fo = row.get("failover") or {}
        print(f"  run {i + 1:2} {'KILL ' + row.get('active_before', '?') if kill else 'no kill':8} "
              f"{'PASS' if row['ok'] else 'FAIL'}  tripped by {row.get('tripped_by')} {row.get('element', '-')} "
              f"operate {row.get('operate_ms')} ms (held {row.get('held_ms')}, timed {row.get('timed_ms')}), fault to open {row.get('fault_to_breaker_open_ms')} ms"
              + (f", kill to GOOSE {fo.get('kill_to_goose_us')} us ({fo.get('reason')})" if kill else ""), flush=True)
        for c in row.get("checks", []):
            if not c["ok"]:
                print(f"      failed: {c['check']}", flush=True)
        if row.get("why"):
            print(f"      {row['why']}", flush=True)

    base = [r for r in runs if not r["kill"]]
    kills = [r for r in runs if r["kill"]]
    rel, b, p = pair_state(t)
    summary = {
        "baseline_pass": sum(r["ok"] for r in base), "baseline_runs": len(base),
        "kill_pass": sum(r["ok"] for r in kills), "kill_runs": len(kills),
        "operate_ms_model_time": {"baseline": stats([r.get("operate_ms") for r in base]),
                                  "kill": stats([r.get("operate_ms") for r in kills])},
        "timed_ms_model_time": {"baseline": stats([r.get("timed_ms") for r in base]),
                                "kill": stats([r.get("timed_ms") for r in kills])},
        "fault_to_breaker_open_ms_model_time": {"baseline": stats([r.get("fault_to_breaker_open_ms") for r in base]),
                                                "kill": stats([r.get("fault_to_breaker_open_ms") for r in kills])},
        "kill_to_standby_goose_us_emulated": stats([(r.get("failover") or {}).get("kill_to_goose_us") for r in kills]),
        "kill_to_detect_us_emulated": stats([(r.get("failover") or {}).get("kill_to_detect_us") for r in kills]),
    }
    for key in ("operate_ms_model_time", "timed_ms_model_time"):
        ob, ok_ = summary[key]["baseline"], summary[key]["kill"]
        if ob and ok_:
            summary[key]["mean_difference_kill_minus_baseline"] = round(ok_["mean"] - ob["mean"], 2)
    doc = {
        "generated": datetime.datetime.now().astimezone().isoformat(timespec="seconds"),
        "target": {"label": a.label, "uname": uname.strip(), "processes": procs.strip().splitlines()},
        "what": ("Hot standby relays: the active relay is killed with SIGKILL "
                 f"{a.delay_ms} ms after a 51 band fault is applied ({FAULT}); the standby must take over and trip the breaker. "
                 "Baseline runs: the same fault, no kill."),
        "timing_note": ("Operate and fault to breaker open times are model time (the relays' sample clock). "
                        "Kill to GOOSE and kill to detection are wall clock on CLOCK_MONOTONIC of the target, measured "
                        "under QEMU/KVM nested in WSL2: emulated numbers." if a.emulated == "yes" else "Measured on hardware."),
        "summary": summary,
        "runs": runs,
        "redundancy_start": stand0,
        "redundancy_end": {k: (r.get("redundancy") or {}) for k, r in rel.items()},
        "breaker_end": {k: b.get(k) for k in ("ops", "relay_goose", "relay_goose_b", "auth")},
    }
    os.makedirs(os.path.dirname(out), exist_ok=True)
    with open(out, "w") as f:
        json.dump(doc, f, indent=1)
        f.write("\n")
    print(json.dumps(summary, indent=1))
    print(f"saved {os.path.relpath(out, root)}")
    return 0 if all(r["ok"] for r in runs) else 1


if __name__ == "__main__":
    sys.exit(main())
