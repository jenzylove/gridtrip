#!/usr/bin/env python3
"""Two relay coordination, live on QNX: faults on a sectionalised feeder.

Needs GridTrip started with deploy/start-coord.sh (gt-plant -Q 0.5, R1
gt-relay -k, R2 gt-relay -n 2, gt-breaker for Q1 and gt-breaker -n 2 for Q2).
Every scenario starts from a healthy feeder, writes plant commands to
/dev/gridtrip/plant and judges the outcome only from what the QNX processes
report: /dev/gridtrip/relay and relay2, breaker and breaker2, plant, and the
two relay event streams /dev/gridtrip/events and events2.

Scenarios:
  beyond_q2   permanent AG fault at 7.5 km (beyond Q2): only R2 trips, Q2
              opens, R1 picks up and resets, the load before Q2 keeps its current
  before_q2   permanent 3PH fault at 3 km (between Q1 and Q2): R1 trips, R2 does not
  q2_jammed   Q2 jammed, same fault as beyond_q2: R2 trips but Q2 stays shut, R1
              backs up at least 0.3 s (the grading margin) after R2
  r2_out      R2's process stopped, same fault: R1 backs up on its own curve; R2 restarted after

Operate times are model time (the sample clock): from the plant's fault
inception to the trip, as each relay reports it in its TRIP event
(operate_ms). The grading margin is R1's operate time minus R2's. Wall clock
numbers on QEMU are labelled emulated.

Usage: live_coord.py <ip> [--out evidence/live/<date>-coordination.json] [--emulated yes|no] [--ifname vtnet0]
"""
import argparse
import datetime
import json
import os
import subprocess
import sys
import threading
import time

SSH_OPTS = ["-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
            "-o", "LogLevel=ERROR", "-o", "BatchMode=yes", "-o", "ConnectTimeout=8"]
if os.environ.get("GT_SSH_KEY"):
    SSH_OPTS += ["-i", os.environ["GT_SSH_KEY"]]
USER = os.environ.get("GT_USER", "root")
MARGIN_MS = 300.0
FAULT_BEYOND = "fault AG 0.75 0 0 perm"
FAULT_BEFORE = "fault 3PH 0.3 0 0 perm"


class Stream:
    """One relay event stream (a blocking read on the relay's resource manager)."""

    def __init__(self, ip, node):
        self.events = []
        self.lock = threading.Lock()
        self.proc = subprocess.Popen(["ssh", "-tt"] + SSH_OPTS + [f"{USER}@{ip}", f"exec cat /dev/gridtrip/{node}"],
                                     stdout=subprocess.PIPE, stdin=subprocess.PIPE, text=True)
        threading.Thread(target=self._pump, daemon=True).start()

    def _pump(self):
        for line in self.proc.stdout:
            line = line.strip()
            if not line.startswith("{"):
                continue
            try:
                e = json.loads(line)
            except ValueError:
                continue
            with self.lock:
                if not self.events or e["seq"] > self.events[-1]["seq"]:
                    self.events.append(e)

    def last_seq(self):
        with self.lock:
            return self.events[-1]["seq"] if self.events else -1

    def since(self, seq):
        with self.lock:
            return [e for e in self.events if e["seq"] > seq]

    def stop(self):
        self.proc.terminate()


class Target:
    def __init__(self, ip):
        self.ip = ip

    def sh(self, cmd, timeout=20):
        r = subprocess.run(["ssh"] + SSH_OPTS + [f"{USER}@{self.ip}", cmd], capture_output=True, text=True, timeout=timeout)
        return r.returncode, r.stdout, r.stderr

    def state(self, relay2=True):
        nodes = ["relay", "breaker", "breaker2", "plant"] + (["relay2"] if relay2 else [])
        rc, out, err = self.sh("; echo '@@'; ".join(f"cat /dev/gridtrip/{n}" for n in nodes))
        if rc != 0:
            raise RuntimeError(f"state read failed: {err.strip()}")
        parts = [json.loads(x) for x in out.split("@@")]
        d = dict(zip(nodes, parts))
        d.setdefault("relay2", None)
        return d

    def write(self, node, line):
        rc, out, err = self.sh(f"echo '{line}' > /dev/gridtrip/{node}")
        return rc == 0, err.strip()


def wait_for(fn, timeout, step=0.2):
    t0 = time.time()
    while time.time() - t0 < timeout:
        v = fn()
        if v:
            return v
        time.sleep(step)
    return None


def has(evs, typ):
    return any(e["type"] == typ for e in evs)


def first(evs, typ):
    for e in evs:
        if e["type"] == typ:
            return e
    return None


def check(checks, label, cond):
    checks.append({"check": label, "ok": bool(cond)})
    return bool(cond)


def healthy(t, relay2=True):
    """Bring the feeder back to normal as an operator would: reset the plant
    model (fault gone, every breaker closed and free), reset both relays; a trip
    still latched opens its breaker again through the breaker IED, then the
    operator closes it."""
    t.write("plant", "reset")
    t.write("relay", "reset_lockout")
    if relay2:
        t.write("relay2", "reset_lockout")
    t0 = time.time()
    last = 0.0
    while time.time() - t0 < 40:
        s = t.state(relay2)
        r1, r2, p = s["relay"], s["relay2"], s["plant"]
        q2 = p["q2"]
        if p["fault_active"]:
            t.write("plant", "clear")
        if r1["lockout"] or r1["bf_trip"]:
            t.write("relay", "reset_lockout")
        if time.time() - last > 1.0:
            if not p["up_closed"]:
                t.write("breaker", "close_upstream"); last = time.time()
            elif not p["own_closed"] and not r1["trip"]:
                t.write("breaker", "close_own"); last = time.time()
            elif not q2["closed"] and not (r2 and r2["trip"]):
                t.write("breaker2", "close_own"); last = time.time()
        good = (not r1["trip"] and not r1["bf_trip"] and not any(r1["picked50"]) and not any(r1["picked51"])
                and p["own_closed"] and p["up_closed"] and q2["closed"] and not p["fault_active"]
                and not p["jammed"] and not q2["jammed"]
                and s["breaker"]["own_closed"] and s["breaker2"]["own_closed"] and s["breaker2"]["up_closed"]
                and r1["breaker"]["valid"] and r1["breaker"]["own_closed"]
                and 180 < max(r1["i_rms"]) < 300)
        if relay2:
            good = good and (not r2["trip"] and not any(r2["picked50"]) and not any(r2["picked51"])
                             and r2["breaker"]["valid"] and r2["breaker"]["own_closed"] and 80 < max(r2["i_rms"]) < 160)
        if good:
            time.sleep(0.5)
            return t.state(relay2)
        time.sleep(0.5)
    return None


def trip_rows(evs, who):
    return [{"relay": who, "type": e["type"], "element": e["element"], "phase": e["phase"], "i_a": e["i_a"],
             "operate_ms_model_time": e.get("operate_ms"), "held_ms": e.get("held_ms"),
             "sample_to_goose_us_emulated": e.get("sample_to_goose_us")}
            for e in evs if e["type"] in ("TRIP", "BF_TRIP")]


def final_state(s):
    p = s["plant"]
    out = {"plant": {k: p[k] for k in ("own_closed", "up_closed", "jammed", "fault_active", "i_rms", "fault", "q2")},
           "relay": {k: s["relay"][k] for k in ("trip", "bf_trip", "i_rms", "trips", "picked50", "picked51")},
           "breaker": {k: s["breaker"][k] for k in ("own_closed", "up_closed", "ops")},
           "breaker2": {k: s["breaker2"][k] for k in ("own_closed", "up_closed", "jammed", "ops")}}
    if s.get("relay2"):
        out["relay2"] = {k: s["relay2"][k] for k in ("trip", "i_rms", "trips", "picked50", "picked51")}
    return out


def run(t, ev1, ev2, name, desc, commands, done, judge, timeout, relay2=True, settle=1.0):
    st = healthy(t, relay2)
    if not st:
        return {"name": name, "description": desc, "pass": False, "why": "the feeder could not be brought back to normal first"}
    s1, s2 = ev1.last_seq(), ev2.last_seq() if ev2 else -1
    t0 = time.time()
    for node, line in commands:
        ok, err = t.write(node, line)
        if not ok:
            return {"name": name, "description": desc, "pass": False, "why": f"command '{line}' refused: {err}"}
    got = wait_for(lambda: done(t, ev1.since(s1), ev2.since(s2) if ev2 else []), timeout)
    time.sleep(settle)
    s = t.state(relay2)
    e1, e2 = ev1.since(s1), (ev2.since(s2) if ev2 else [])
    passed, checks, extra = judge(s, e1, e2)
    res = {"name": name, "description": desc, "commands": [f"{n}: {l}" for n, l in commands],
           "pass": bool(passed and got), "condition_reached": bool(got), "waited_s": round(time.time() - t0, 2),
           "checks": checks, "trips": trip_rows(e1, "R1") + trip_rows(e2, "R2"),
           "events_r1": [{k: e[k] for k in e if k != "seq"} for e in e1],
           "events_r2": [{k: e[k] for k in e if k != "seq"} for e in e2],
           "final": final_state(s)}
    res.update(extra)
    if not got:
        res["why"] = "the expected sequence did not complete in time"
    return res


def op(e):
    return e.get("operate_ms") if e else None


def timed(e):
    """Operate time minus the time the relay held its measurement (no element
    timed while a QEMU host stall left gaps in the samples): what it timed."""
    if not e or e.get("operate_ms") is None:
        return None
    return round(e["operate_ms"] - (e.get("held_ms") or 0.0), 2)


def s_beyond(t, ev1, ev2):
    def done(t, e1, e2):
        if not has(e2, "BREAKER_OPEN"):
            return False
        p = t.state()["plant"]
        return not p["q2"]["closed"] and max(p["q2"]["i_rms"]) < 5

    def judge(s, e1, e2):
        c, p = [], s["plant"]
        q2 = p["q2"]
        tr2 = first(e2, "TRIP")
        ok = check(c, "R2 tripped", tr2 is not None)
        ok &= check(c, "R1 did not trip", not has(e1, "TRIP") and not s["relay"]["trip"])
        ok &= check(c, "R1 saw the fault current (picked up) and reset", has(e1, "PICKUP") and not any(s["relay"]["picked51"]))
        ok &= check(c, "Q2 open (plant and Q2's breaker IED), Q1 closed", not q2["closed"] and not s["breaker2"]["own_closed"] and p["own_closed"])
        ok &= check(c, "section beyond Q2 dead: CT2 below 5 A", max(q2["i_rms"]) < 5)
        ok &= check(c, "load before Q2 keeps its current: CT1 within 10 % of the tap load and above 100 A",
                    min(p["i_rms"]) > 100 and abs(max(p["i_rms"]) - max(q2["tap_i_rms"])) < 0.1 * max(q2["tap_i_rms"]))
        ok &= check(c, "the permanent fault is still on the dead section", p["fault_active"] and q2["fault_side"] == "beyond_q2")
        return ok, c, {"r2_operate_ms": op(tr2), "r2_timed_ms": timed(tr2), "r2_element": tr2["element"] if tr2 else None,
                       "ct1_after_a": p["i_rms"], "tap_i_rms_a": q2["tap_i_rms"], "ct2_after_a": q2["i_rms"]}
    return run(t, ev1, ev2, "beyond_q2_r2_only",
               "Permanent AG fault at 7.5 km, beyond Q2: R2 trips, Q2 opens, only the far section goes dark; R1 picks up and resets; the load before Q2 keeps its supply",
               [("plant", FAULT_BEYOND)], done, judge, 6)


def s_before(t, ev1, ev2):
    def done(t, e1, e2):
        if not has(e1, "BREAKER_OPEN"):
            return False
        return max(t.state()["plant"]["i_rms"]) < 5

    def judge(s, e1, e2):
        c, p = [], s["plant"]
        tr1 = first(e1, "TRIP")
        ok = check(c, "R1 tripped", tr1 is not None)
        ok &= check(c, "R2 did not trip", not has(e2, "TRIP") and not s["relay2"]["trip"])
        ok &= check(c, "Q1 open, Q2 still closed", not p["own_closed"] and p["q2"]["closed"])
        ok &= check(c, "whole feeder dead: CT1 and CT2 below 5 A", max(p["i_rms"]) < 5 and max(p["q2"]["i_rms"]) < 5)
        ok &= check(c, "fault was before Q2", p["q2"]["fault_side"] == "before_q2")
        return ok, c, {"r1_operate_ms": op(tr1), "r1_element": tr1["element"] if tr1 else None}
    return run(t, ev1, ev2, "before_q2_r1_only",
               "Permanent three phase fault at 3 km, between Q1 and Q2: only R1 sees fault current and trips Q1; R2 sees its load fall away",
               [("plant", FAULT_BEFORE)], done, judge, 6)


def s_jammed(t, ev1, ev2):
    def done(t, e1, e2):
        if not (has(e1, "TRIP") and has(e1, "BREAKER_OPEN")):
            return False
        return max(t.state()["plant"]["i_rms"]) < 5

    def judge(s, e1, e2):
        c, p = [], s["plant"]
        tr1, tr2 = first(e1, "TRIP"), first(e2, "TRIP")
        m = round(op(tr1) - op(tr2), 2) if tr1 and tr2 and op(tr1) is not None and op(tr2) is not None else None
        ok = check(c, "R2 tripped", tr2 is not None)
        ok &= check(c, "Q2 did not open (jammed)", p["q2"]["closed"] and p["q2"]["jammed"])
        ok &= check(c, "R1 backed up: tripped and Q1 open", tr1 is not None and not p["own_closed"])
        ok &= check(c, f"R1 operated at least {MARGIN_MS:.0f} ms after R2 (grading margin)", m is not None and m >= MARGIN_MS)
        ok &= check(c, "feeder dead: CT1 and CT2 below 5 A", max(p["i_rms"]) < 5 and max(p["q2"]["i_rms"]) < 5)
        ok &= check(c, "no breaker failure trip of the source breaker", not has(e1, "BF_TRIP") and p["up_closed"])
        mt = round(timed(tr1) - timed(tr2), 2) if timed(tr1) is not None and timed(tr2) is not None else None
        return ok, c, {"r1_operate_ms": op(tr1), "r2_operate_ms": op(tr2), "margin_ms": m,
                       "r1_timed_ms": timed(tr1), "r2_timed_ms": timed(tr2), "margin_timed_ms": mt,
                       "r1_element": tr1["element"] if tr1 else None, "r2_element": tr2["element"] if tr2 else None}
    return run(t, ev1, ev2, "q2_jammed_r1_backup",
               "Q2 jammed, permanent AG fault at 7.5 km: R2 trips but Q2 stays shut; R1 backs up after the grading margin and trips Q1",
               [("plant", "jam 1 q2"), ("plant", FAULT_BEYOND)], done, judge, 8, settle=1.0)


def s_r2_out(t, ev1, ifname, r2_normal_ms, r2_normal_timed):
    # R2's command line as it runs now (with -K when GOOSE authentication is on),
    # so the restart below brings it back the same way and breaker2 accepts its frames
    _, r2_args, _ = t.sh("pidin -F '%A' | grep 'gt-relay' | grep -- '-n 2' | head -1")
    r2_args = r2_args.strip() if r2_args.strip().startswith("./gt-relay") else f"./gt-relay -i {ifname} -n 2"
    # stop only R2's process (SIGTERM, clean shutdown): R1 keeps running untouched
    _, killed, _ = t.sh("for p in $(pidin -F '%a %A' | grep 'gt-relay' | grep -- '-n 2' | awk '{print $1}'); do kill $p && echo $p; done")
    wait_for(lambda: "relay2" not in t.sh("ls /dev/gridtrip")[1].split(), 10)
    ev1b = ev1

    def done(t, e1, e2):
        if not (has(e1, "TRIP") and has(e1, "BREAKER_OPEN")):
            return False
        return max(t.state(False)["plant"]["i_rms"]) < 5

    def judge(s, e1, e2):
        c, p = [], s["plant"]
        tr1 = first(e1, "TRIP")
        m = round(op(tr1) - r2_normal_ms, 2) if tr1 and op(tr1) is not None and r2_normal_ms is not None else None
        ok = check(c, "R2 out of service (no /dev/gridtrip/relay2)", s.get("relay2") is None)
        ok &= check(c, "R1 backed up: tripped and Q1 open", tr1 is not None and not p["own_closed"])
        ok &= check(c, f"R1 operated at least {MARGIN_MS:.0f} ms after R2's operate time in beyond_q2", m is not None and m >= MARGIN_MS)
        ok &= check(c, "feeder dead: CT1 and CT2 below 5 A", max(p["i_rms"]) < 5 and max(p["q2"]["i_rms"]) < 5)
        mt = round(timed(tr1) - r2_normal_timed, 2) if timed(tr1) is not None and r2_normal_timed is not None else None
        return ok, c, {"r2_pid_stopped": killed.strip(), "r1_timed_ms": timed(tr1), "r2_timed_ms_in_beyond_q2": r2_normal_timed,
                       "margin_timed_vs_beyond_q2_ms": mt, "r1_operate_ms": op(tr1), "r2_operate_ms_in_beyond_q2": r2_normal_ms, "margin_vs_beyond_q2_ms": m,
                       "r1_element": tr1["element"] if tr1 else None}
    res = run(t, ev1b, None, "r2_out_r1_backup",
              "R2's process stopped, permanent AG fault at 7.5 km: nothing trips Q2; R1 backs up on its own curve",
              [("plant", FAULT_BEYOND)], done, judge, 8, relay2=False)
    # R2 back in service
    t.sh(f"cd /data/gridtrip/bin && ({r2_args} </dev/null >/data/gridtrip/log/gt-relay2.out 2>&1 &) ; sleep 2; ls /dev/gridtrip")
    return res, ev1b


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ip")
    ap.add_argument("--out", default=None)
    ap.add_argument("--emulated", default="yes")
    ap.add_argument("--ifname", default="vtnet0")
    a = ap.parse_args()
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    date = datetime.datetime.now().strftime("%Y-%m-%d")
    out = a.out or os.path.join(root, "evidence", "live", f"{date}-coordination.json")

    t = Target(a.ip)
    _, uname, _ = t.sh("uname -a; pidin info | head -2")
    _, procs, _ = t.sh("pidin -F '%N %A' | grep -E 'gt-(plant|relay|breaker)'")
    s0 = t.state()
    ev1, ev2 = Stream(a.ip, "events"), Stream(a.ip, "events2")
    time.sleep(1.0)
    t.write("plant", "stats_reset")

    results = []
    for fn in (s_beyond, s_before, s_jammed):
        res = fn(t, ev1, ev2)
        results.append(res)
        print(f"{'PASS' if res['pass'] else 'FAIL'}  {res['name']}", flush=True)
        for ch in res.get("checks", []):
            if not ch["ok"]:
                print(f"      failed: {ch['check']}", flush=True)
        if res.get("why"):
            print(f"      {res['why']}", flush=True)
    r2_normal = results[0].get("r2_operate_ms")
    ev2.stop()
    res, ev1 = s_r2_out(t, ev1, a.ifname, r2_normal, results[0].get("r2_timed_ms"))
    results.append(res)
    print(f"{'PASS' if res['pass'] else 'FAIL'}  {res['name']}", flush=True)
    for ch in res.get("checks", []):
        if not ch["ok"]:
            print(f"      failed: {ch['check']}", flush=True)
    time.sleep(2.0)
    end = healthy(t, True)
    s = t.state()
    ev1.stop()
    _, procs_end, _ = t.sh("pidin -F '%N %A' | grep -E 'gt-(plant|relay|breaker)'")

    lab = " (emulated: QEMU)" if a.emulated == "yes" else ""
    print()
    for r in results:
        print(f"{r['name']:24} {'PASS' if r['pass'] else 'FAIL'}  R1 {r.get('r1_operate_ms')} ms  R2 {r.get('r2_operate_ms', r.get('r2_operate_ms_in_beyond_q2'))} ms  "
              f"margin {r.get('margin_ms', r.get('margin_vs_beyond_q2_ms'))} ms, timed (minus held) "
              f"{r.get('margin_timed_ms', r.get('margin_timed_vs_beyond_q2_ms'))} ms (model time)")
    p = s["plant"]
    print(f"Plant{lab}: {p['samples']} samples, late {p['late_samples']}, p99 {p['p99_late_us']} us, skipped {p['skipped']}, "
          f"SV frames {p['sv_frames']} + {p['q2']['sv_frames']} (GTMU02)")
    print(f"R1 SV lost {s['relay']['sv']['lost']} holds {s['relay']['sv']['holds']}; R2 SV lost {s['relay2']['sv']['lost']} holds {s['relay2']['sv']['holds']}")

    margins = [r.get("margin_ms") for r in results if r.get("margin_ms") is not None] + \
              [r.get("margin_vs_beyond_q2_ms") for r in results if r.get("margin_vs_beyond_q2_ms") is not None]
    tms = [r.get("margin_timed_ms") for r in results if r.get("margin_timed_ms") is not None] + \
          [r.get("margin_timed_vs_beyond_q2_ms") for r in results if r.get("margin_timed_vs_beyond_q2_ms") is not None]
    doc = {
        "generated": datetime.datetime.now().astimezone().isoformat(timespec="seconds"),
        "target": {"uname": uname.strip(), "processes": procs.strip().splitlines(), "processes_at_end": procs_end.strip().splitlines()},
        "timing_note": ("Operate times and the grading margin are model time (the relays' sample clock, from the plant's fault "
                        "inception to the trip) and do not depend on the host, except that a host stall which leaves a gap in the "
                        "samples makes the relay hold (no element times during a hold, as a real relay on missing data): "
                        "held_ms per trip, and *_timed_ms = operate minus held, the time actually timed. All wall clock numbers (sample lateness, sample to "
                        "GOOSE) were measured on QNX 8.0 under QEMU/KVM nested inside WSL2: emulated, not hardware results.")
        if a.emulated == "yes" else "Measured on hardware.",
        "feeder": {"q2_location": s0["plant"]["q2"]["location"] if s0["plant"].get("q2") else None,
                   "tap_load_mva": s0["plant"]["q2"]["tap_load_mva"] if s0["plant"].get("q2") else None,
                   "load_mva_beyond_q2": s0["plant"]["load_mva"]},
        "settings": {"R1": s0["relay"]["settings"], "R2": s0["relay2"]["settings"]},
        "grading_margin_required_ms": MARGIN_MS,
        "summary": {"pass": sum(1 for r in results if r["pass"]), "fail": sum(1 for r in results if not r["pass"]),
                    "total": len(results), "min_margin_ms": min(margins) if margins else None,
                    "min_margin_timed_ms": min(tms) if tms else None},
        "scenarios": results,
        "end_state": {
            "healthy_again": end is not None,
            "plant_timing_emulated": {k: p[k] for k in ("samples", "late_samples", "max_late_us", "p50_late_us", "p99_late_us",
                                                         "p999_late_us", "skipped", "sv_frames", "timing_us")},
            "plant_q2": p["q2"],
            "relay_sv": s["relay"]["sv"], "relay2_sv": s["relay2"]["sv"],
            "relay_latency_us_emulated": s["relay"]["latency_us"], "relay2_latency_us_emulated": s["relay2"]["latency_us"],
            "breaker": {k: s["breaker"][k] for k in ("ops", "goose_to_plant_us")},
            "breaker2": {k: s["breaker2"][k] for k in ("ops", "goose_to_plant_us")},
        },
    }
    os.makedirs(os.path.dirname(out), exist_ok=True)
    with open(out, "w") as f:
        json.dump(doc, f, indent=1)
        f.write("\n")
    print(f"\nsaved {os.path.relpath(out, root)}")
    return 0 if doc["summary"]["fail"] == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
