#!/usr/bin/env python3
"""Drive real faults through a running GridTrip on QNX and check what happened.

Every scenario starts from a healthy feeder, writes plant commands to
/dev/gridtrip/plant on the target, and then judges the outcome only from what
the QNX processes report: /dev/gridtrip/relay, /dev/gridtrip/breaker,
/dev/gridtrip/plant and the relay event stream /dev/gridtrip/events. The
whole loop is real: the plant publishes Sampled Values, the relay trips over
GOOSE, the breaker IED moves the plant's breaker by QNX message passing and
reports its position over GOOSE.

Usage: live_scenarios.py <ip> [--out evidence/live/<date>-qemu.json] [--label qemu]
Wall clock timings measured on QEMU are labelled emulated.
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


class Target:
    def __init__(self, ip):
        self.ip = ip
        self.events = []
        self.lock = threading.Lock()
        self.ev_proc = None

    def sh(self, cmd, timeout=20):
        r = subprocess.run(["ssh"] + SSH_OPTS + [f"{USER}@{self.ip}", cmd],
                           capture_output=True, text=True, timeout=timeout)
        return r.returncode, r.stdout, r.stderr

    def read(self, node):
        rc, out, err = self.sh(f"cat /dev/gridtrip/{node}")
        if rc != 0:
            raise RuntimeError(f"/dev/gridtrip/{node} could not be read: {err.strip()}")
        return json.loads(out)

    def state(self):
        rc, out, err = self.sh("cat /dev/gridtrip/relay; echo '@@'; cat /dev/gridtrip/breaker; echo '@@'; cat /dev/gridtrip/plant")
        if rc != 0:
            raise RuntimeError(f"state read failed: {err.strip()}")
        r, b, p = out.split("@@")
        return json.loads(r), json.loads(b), json.loads(p)

    def write(self, node, line):
        rc, out, err = self.sh(f"echo '{line}' > /dev/gridtrip/{node}")
        return rc == 0, err.strip()

    # The event stream is a blocking read on the relay's resource manager; a
    # pty makes the remote cat go away (SIGHUP, then the relay's io_unblock)
    # when we close the connection.
    def start_events(self):
        self.ev_proc = subprocess.Popen(["ssh", "-tt"] + SSH_OPTS + [f"{USER}@{self.ip}", "exec cat /dev/gridtrip/events"],
                                        stdout=subprocess.PIPE, stdin=subprocess.PIPE, text=True)
        threading.Thread(target=self._pump, daemon=True).start()

    def _pump(self):
        for line in self.ev_proc.stdout:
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

    def stop_events(self):
        if self.ev_proc:
            self.ev_proc.terminate()

    def last_seq(self):
        with self.lock:
            return self.events[-1]["seq"] if self.events else -1

    def events_since(self, seq):
        with self.lock:
            return [e for e in self.events if e["seq"] > seq]


def wait_for(fn, timeout, step=0.1):
    t0 = time.time()
    while time.time() - t0 < timeout:
        v = fn()
        if v:
            return v
        time.sleep(step)
    return None


def healthy(t):
    """Bring the feeder back to normal the way an operator would, then wait for READY.

    The plant model is reset (fault gone, breakers closed, mechanism free); the
    relay's lockout and breaker failure latch are reset by the operator; a trip
    that is still latched opens the feeder breaker again (the breaker IED keeps
    acting on a true Trip), after which the operator closes it."""
    t.write("plant", "reset")
    t.write("relay", "reset_lockout")
    t0 = time.time()
    last_close = 0.0
    while time.time() - t0 < 40:
        r, b, p = t.state()
        if r["lockout"] or r["bf_trip"]:
            t.write("relay", "reset_lockout")
        if p["fault_active"]:
            t.write("plant", "clear")
        if p["jammed"]:
            t.write("plant", "jam 0")
        if not p["up_closed"] and time.time() - last_close > 1.0:
            t.write("breaker", "close_upstream"); last_close = time.time()
        elif p["up_closed"] and not p["own_closed"] and not r["trip"] and time.time() - last_close > 1.0:
            t.write("breaker", "close_own"); last_close = time.time()
        good = (r["ar_state"] == "READY" and not r["trip"] and not r["bf_trip"] and not r["lockout"]
                and not any(r["picked50"]) and not any(r["picked51"])
                and p["own_closed"] and p["up_closed"] and not p["fault_active"] and not p["jammed"]
                and b["own_closed"] and b["up_closed"] and r["breaker"]["own_closed"] and r["breaker"]["valid"]
                and 200 < max(r["i_rms"]) < 330)
        if good:
            time.sleep(0.5)    # one more settled read
            return t.state()
        time.sleep(0.5)
    return None


def types(evs):
    return [e["type"] for e in evs]


def trip_summary(evs):
    """Operate times in model time (the sample clock), as the relay reports
    them: from the start of fault current (the plant's fault inception, or
    the breaker closing again onto a permanent fault) to the trip."""
    out = []
    for e in evs:
        if e["type"] in ("TRIP", "BF_TRIP"):
            out.append({"type": e["type"], "element": e["element"], "phase": e["phase"], "i_a": e["i_a"],
                        "operate_ms_model_time": e.get("operate_ms"),
                        "sample_to_goose_us_emulated": e.get("sample_to_goose_us")})
    return out


def scenario(t, name, desc, commands, wait_fn, judge, timeout, settle=0.0):
    st = healthy(t)
    if not st:
        return {"name": name, "description": desc, "pass": False, "why": "the feeder could not be brought back to normal first"}
    r0, b0, p0 = st
    seq0 = t.last_seq()
    trips0 = r0["trips"]
    t_start = time.time()
    for node, line in commands:
        ok, err = t.write(node, line)
        if not ok:
            return {"name": name, "description": desc, "pass": False, "why": f"command '{line}' refused: {err}"}
    got = wait_for(lambda: wait_fn(t, seq0), timeout, 0.2)
    if settle:
        time.sleep(settle)
    r, b, p = t.state()
    evs = t.events_since(seq0)
    passed, checks = judge(r, b, p, evs, trips0)
    res = {
        "name": name, "description": desc, "commands": [f"{n}: {l}" for n, l in commands],
        "pass": bool(passed and got), "checks": checks,
        "waited_s": round(time.time() - t_start, 2), "condition_reached": bool(got),
        "events": [{k: e[k] for k in e if k != "seq"} for e in evs],
        "event_types": types(evs),
        "trips": trip_summary(evs),
        "final": {
            "relay": {k: r[k] for k in ("trip", "close", "bf_trip", "ar_state", "shot", "lockout", "i_rms", "trips", "bf_trips")},
            "breaker": {k: b[k] for k in ("own_closed", "up_closed", "jammed", "ops")},
            "plant": {k: p[k] for k in ("own_closed", "up_closed", "jammed", "fault_active", "i_rms", "v_rms")},
        },
    }
    if not got:
        res["why"] = "the expected sequence did not complete in time"
    return res


def has(evs, typ, n=1):
    return sum(1 for e in evs if e["type"] == typ) >= n


def count(evs, typ):
    return sum(1 for e in evs if e["type"] == typ)


def check(checks, label, cond):
    checks.append({"check": label, "ok": bool(cond)})
    return bool(cond)


# ---------------- scenarios ----------------

def s_temporary(t):
    def wait(t, s0):
        return has(t.events_since(s0), "RECLAIM_OK")

    def judge(r, b, p, evs, trips0):
        c = []
        ok = check(c, "relay tripped", has(evs, "TRIP"))
        ok &= check(c, "breaker opened (relay saw BREAKER_OPEN)", has(evs, "BREAKER_OPEN"))
        ok &= check(c, "fault current cleared", has(evs, "FAULT_CLEARED"))
        ok &= check(c, "one auto reclose", count(evs, "RECLOSE") == 1)
        ok &= check(c, "breaker closed again", has(evs, "BREAKER_CLOSED"))
        ok &= check(c, "reclaim time passed, sequence reset", has(evs, "RECLAIM_OK"))
        ok &= check(c, "no lockout", not r["lockout"] and not has(evs, "LOCKOUT"))
        ok &= check(c, "plant breaker closed, arc gone", p["own_closed"] and not p["fault_active"])
        ok &= check(c, "load current restored (below 400 A pickup)", max(p["i_rms"]) < 400 and min(p["i_rms"]) > 100)
        return ok, c
    return scenario(t, "temporary_3ph_reclose",
                    "Temporary three phase fault at 10% of the line: high set 50 trips, the arc dies with the line dead, 79 recloses and the feeder stays in",
                    [("plant", "fault 3PH 0.1 0 0 temp")], wait, judge, 16)


def s_permanent(t):
    def wait(t, s0):
        return has(t.events_since(s0), "LOCKOUT")

    def judge(r, b, p, evs, trips0):
        c = []
        ok = check(c, "three trips (first, after shot 1, after shot 2)", count(evs, "TRIP") == 3)
        ok &= check(c, "two auto recloses", count(evs, "RECLOSE") == 2)
        ok &= check(c, "relay locked out", r["lockout"] and has(evs, "LOCKOUT"))
        ok &= check(c, "breaker left open", not p["own_closed"] and not b["own_closed"])
        ok &= check(c, "fault still on the line (permanent)", p["fault_active"])
        ok &= check(c, "no current flows", max(p["i_rms"]) < 5)
        return ok, c
    return scenario(t, "permanent_ag_lockout",
                    "Permanent A to earth fault at 30% of the line: 51 trips, two recloses onto the fault, then lockout",
                    [("plant", "fault AG 0.3 0 90 perm")], wait, judge, 20, settle=0.3)


def s_jammed(t):
    def wait(t, s0):
        r, b, p = t.state()
        return has(t.events_since(s0), "BF_TRIP") and not p["up_closed"] and max(p["i_rms"]) < 5

    def judge(r, b, p, evs, trips0):
        c = []
        ok = check(c, "relay tripped the feeder breaker", has(evs, "TRIP"))
        ok &= check(c, "feeder breaker did not open (jammed)", p["own_closed"] and p["jammed"])
        ok &= check(c, "50BF tripped upstream", has(evs, "BF_TRIP") and r["bf_trip"])
        ok &= check(c, "breaker IED opened the upstream breaker", b["ops"]["open_upstream"] >= 1 and not b["up_closed"])
        ok &= check(c, "plant upstream breaker open, feeder dead", not p["up_closed"] and max(p["i_rms"]) < 5)
        ok &= check(c, "no reclose after a breaker failure trip", not has(evs, "RECLOSE"))
        return ok, c
    return scenario(t, "jammed_breaker_bf_upstream",
                    "Jammed feeder breaker with a permanent three phase fault at 20%: the trip has no effect, 50BF trips the upstream breaker",
                    [("plant", "jam 1"), ("plant", "fault 3PH 0.2 0 0 perm")], wait, judge, 6, settle=0.2)


def s_inrush(t):
    def wait(t, s0):
        return False   # nothing should happen: observe for the full window

    def judge(r, b, p, evs, trips0):
        c = []
        ok = check(c, "second harmonic block reported", has(evs, "INRUSH_BLOCK"))
        ok &= check(c, "no trip", not has(evs, "TRIP") and r["trips"] == trips0)
        ok &= check(c, "breaker stays closed", p["own_closed"] and b["own_closed"])
        return ok, c
    res = scenario(t, "inrush_blocked",
                   "Transformer energisation: 3000 A peak inrush, 0.3 s decay, 35% second harmonic; 51 is restrained, no trip",
                   [("plant", "inrush 3000 0.3 0.35")], wait, judge, 3)
    if res.get("checks"):
        res["pass"] = all(x["ok"] for x in res["checks"])
        res.pop("why", None)
        res["condition_reached"] = True
    return res


def s_load(t):
    def wait(t, s0):
        return False

    def judge(r, b, p, evs, trips0):
        c = []
        ok = check(c, "no pickup", not has(evs, "PICKUP"))
        ok &= check(c, "no trip", not has(evs, "TRIP") and r["trips"] == trips0)
        ok &= check(c, "load current rose to the new level (about 367 A)", 340 < max(p["i_rms"]) < 395)
        ok &= check(c, "breaker stays closed", p["own_closed"] and b["own_closed"])
        return ok, c
    res = scenario(t, "load_step_no_trip",
                   "Load step from 5 to 7 MVA (about 367 A, below the 400 A 51 pickup): the relay must not pick up",
                   [("plant", "load 7")], wait, judge, 3)
    if res.get("checks"):
        res["pass"] = all(x["ok"] for x in res["checks"])
        res.pop("why", None)
        res["condition_reached"] = True
    t.write("plant", "load 5")
    return res


def iec_si(tms, m):
    return float("inf") if m <= 1.0 else tms * 0.14 / (m ** 0.02 - 1.0)


def s_repeat51(t, n=10):
    """The same 51 band fault n times: temporary 3PH at 5 km (about 2.4 kA).
    Each operate time (model time, from the plant's fault inception) is
    compared with the IEC curve at the current the relay measured at the trip."""
    runs = []
    for k in range(n):
        st = healthy(t)
        if not st:
            runs.append({"run": k + 1, "ok": False, "why": "feeder not healthy before the fault"})
            continue
        r0 = st[0]
        holds0 = r0["sv"].get("holds", 0)
        seq0 = t.last_seq()
        t.write("plant", "fault 3PH 0.5 0 0 temp")
        got = wait_for(lambda: has(t.events_since(seq0), "BREAKER_CLOSED") or has(t.events_since(seq0), "LOCKOUT"), 6, 0.2)
        r, b, p = t.state()
        evs = t.events_since(seq0)
        trips = [e for e in evs if e["type"] == "TRIP"]
        row = {"run": k + 1, "events": types(evs), "holds_during": r["sv"].get("holds", 0) - holds0}
        if trips:
            e = trips[0]
            tms = r["settings"]["tms"]; pk = r["settings"]["pickup51_a"]
            curve_ms = iec_si(tms, e["i_a"] / pk) * 1e3
            held = e.get("held_ms") or 0.0
            om = e.get("operate_ms")
            row.update({"element": e["element"], "i_a": e["i_a"], "operate_ms": om, "held_ms": held,
                        "operate_minus_held_ms": round(om - held, 2) if om is not None else None,
                        "curve_ms": round(curve_ms, 1), "sample_to_goose_us_emulated": e.get("sample_to_goose_us")})
            # the relay times nothing while its measurement is held (no valid window):
            # what it timed must match the curve within 2 % plus one cycle and the
            # pickup delay of the one cycle window
            row["ok"] = bool(got) and e["element"] == "51" and om is not None and abs(om - held - curve_ms) <= 0.02 * curve_ms + 30.0
        else:
            row["ok"] = False
            row["why"] = "no trip"
        runs.append(row)
        print(f"    51 repeat {k + 1:2}: {row.get('element', '-')} operate {row.get('operate_ms')} ms, held {row.get('held_ms')} ms, timed {row.get('operate_minus_held_ms')} ms, curve {row.get('curve_ms')} ms, holds {row['holds_during']}", flush=True)
    ops = [x["operate_ms"] for x in runs if x.get("operate_ms") is not None]
    timed = [x["operate_minus_held_ms"] for x in runs if x.get("operate_minus_held_ms") is not None]
    curves = [x["curve_ms"] for x in runs if x.get("curve_ms") is not None]
    res = {"name": "repeat_51_band_3ph_5km", "description":
           f"Temporary three phase fault at 5 km (about 2.4 kA, 51 band) repeated {n} times; operate time against the IEC SI curve at the measured current",
           "pass": all(x["ok"] for x in runs) and len(runs) == n, "runs": runs,
           "operate_ms": {"min": min(ops) if ops else None, "max": max(ops) if ops else None,
                          "mean": round(sum(ops) / len(ops), 2) if ops else None,
                          "spread": round(max(ops) - min(ops), 2) if ops else None},
           "timed_ms": {"min": min(timed) if timed else None, "max": max(timed) if timed else None,
                        "spread": round(max(timed) - min(timed), 2) if timed else None},
           "curve_ms": {"min": min(curves) if curves else None, "max": max(curves) if curves else None},
           "checks": [{"check": f"run {x['run']}: tripped by 51, time timed (operate minus held) within 2 % + 30 ms of the curve", "ok": x["ok"]} for x in runs],
           "trips": [], "condition_reached": True}
    return res


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ip")
    ap.add_argument("--label", default="qemu")
    ap.add_argument("--out", default=None)
    ap.add_argument("--repeat51", type=int, default=0, help="also repeat a 51 band fault this many times")
    ap.add_argument("--emulated", default="yes", help="yes: label wall clock timings as emulated (QEMU)")
    a = ap.parse_args()
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    date = datetime.datetime.now().strftime("%Y-%m-%d")
    out = a.out or os.path.join(root, "evidence", "live", f"{date}-{a.label}.json")

    t = Target(a.ip)
    rc, uname, _ = t.sh("uname -a; pidin info | head -2")
    _, args, _ = t.sh("pidin -F '%N %A' | grep -E 'gt-(plant|relay|breaker)' ")
    t.start_events()
    time.sleep(1.0)
    t.write("plant", "stats_reset")

    results = []
    fns = [s_temporary, s_permanent, s_jammed, s_inrush, s_load]
    if a.repeat51:
        fns.append(lambda t: s_repeat51(t, a.repeat51))
    for fn in fns:
        res = fn(t)
        results.append(res)
        mark = "PASS" if res["pass"] else "FAIL"
        print(f"{mark}  {res['name']}", flush=True)
        for ch in res.get("checks", []):
            if not ch["ok"]:
                print(f"      failed: {ch['check']}", flush=True)
        if res.get("why"):
            print(f"      {res['why']}", flush=True)

    healthy(t)
    r, b, p = t.state()
    t.stop_events()

    lab = " (emulated: QEMU)" if a.emulated == "yes" else ""
    print()
    print(f"{'scenario':32} {'result':6} {'trips':>5} {'operate ms (model time)':>26} {'sample to GOOSE us' + lab:>34}")
    for res in results:
        tr = res.get("trips", [])
        ft = ",".join(str(x.get("operate_ms_model_time", "-")) for x in tr) or "-"
        gl = ",".join(str(x.get("sample_to_goose_us_emulated", "-")) for x in tr) or "-"
        print(f"{res['name']:32} {'PASS' if res['pass'] else 'FAIL':6} {len(tr):>5} {ft:>26} {gl:>34}")
    print()
    print(f"SV: {r['sv']['frames']} frames, {r['sv']['lost']} lost, {r['sv']['late']} late; plant sent {p['sv_frames']}, skipped {p['skipped']}")
    print(f"Plant sample lateness{lab}: p50 {p['p50_late_us']} us, p99 {p['p99_late_us']} us, max {p['max_late_us']} us, over 250 us {p['late_samples']} of {p['samples']} samples ({p['sv_frames']} frames)")
    print(f"Relay sample in to GOOSE out{lab}: n {r['latency_us']['n']}, p50 {r['latency_us']['p50']} us, p99 {r['latency_us']['p99']} us, max {r['latency_us']['max']} us")
    for res in results:
        if res["name"].startswith("repeat_51"):
            o = res["operate_ms"]
            tm = res["timed_ms"]
            print(f"51 repeats: operate min {o['min']} max {o['max']} mean {o['mean']} spread {o['spread']} ms (model time); timed (minus held) min {tm['min']} max {tm['max']} spread {tm['spread']} ms; curve {res['curve_ms']['min']} to {res['curve_ms']['max']} ms")
    print(f"SV holds {r['sv'].get('holds')}, held {r['sv'].get('held_ms')} ms, invalid quality {r['sv'].get('q_invalid')}")
    print(f"At rest: relay i_rms {r['i_rms']} A, plant i_rms {p['i_rms']} A; SV gaps {r['sv'].get('gaps')}, bridged samples {r['sv'].get('dft_holes')}, unbridged gaps {r['sv'].get('gaps_unfilled')}")
    print(f"Relay per sample processing{lab}: p99 {r['proc_us']['p99']} us, max {r['proc_us']['max']} us over {r['proc_us']['n']} samples")

    doc = {
        "generated": datetime.datetime.now().astimezone().isoformat(timespec="seconds"),
        "target": {"label": a.label, "uname": uname.strip(), "processes": args.strip().splitlines()},
        "timing_note": ("All wall clock timings (sample lateness, sample to GOOSE, processing) were measured on QNX 8.0 "
                        "running under QEMU/KVM nested inside WSL2. They are emulated numbers, not hardware results. "
                        "Fault to trip times are model time (the relay's sample clock), which does not depend on the host.")
        if a.emulated == "yes" else "Measured on hardware.",
        "summary": {"pass": sum(1 for x in results if x["pass"]), "fail": sum(1 for x in results if not x["pass"]),
                    "total": len(results)},
        "scenarios": results,
        "end_state": {
            "at_rest_i_rms": {"relay": r["i_rms"], "plant": p["i_rms"]},
            "relay_sv": r["sv"], "relay_latency_us_emulated": r["latency_us"], "relay_proc_us_emulated": r["proc_us"],
            "relay_goose": r["goose"], "relay_records": r["records"],
            "plant_timing_emulated": {k: p[k] for k in ("samples", "late_samples", "max_late_us", "p50_late_us",
                                                         "p99_late_us", "p999_late_us", "skipped", "timing_us")},
            "breaker": {k: b[k] for k in ("ops", "goose_to_plant_us", "goose", "relay_goose")},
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
