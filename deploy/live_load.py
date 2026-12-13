#!/usr/bin/env python3
"""False takeovers under load: the hot standby pair with no fault and no kill.

For each standby configuration, starts the pair (deploy/start.sh, GT_STANDBY=1,
plant defaults), copies gt-load (tools/gt_load.c) to the target, runs the same
CPU load for --seconds, and counts what the relays report: takeovers and
stepdowns in that time (any takeover is a false one: nothing died), the roles at
the end, and the worst heartbeat lag the standby saw (lag_max, samples).

Load (docs/notes/hardware.md, run 10, written before the run):
  relay CPU   gt-load -p 63 -c <active relay's SV CPU> -b 2,5,10,20,30 -P 100
              (bursts at the relay's own priority on its own CPU, cycling 2 to 30 ms, every 100 ms)
  other CPU   gt-load -p 61 -c 0 -b 50 -P 100
              (50 % of the housekeeping CPU, above the plant's 60, below the relay's 62 and 63)

--load low (run 15, docs/notes/hardware.md): the same bursts at a lower priority than every relay thread
  relay CPU   gt-load -p 50 -c <active relay's SV CPU> -b 2,5,10,20,30 -P 100
  other CPU   gt-load -p 63 -c 0 -b 2,5,10,20,30 -P 100 (a CPU no relay SV thread uses)

Usage: live_load.py <ip> --gt-load <path to the aarch64le gt-load> [--seconds 300]
       [--configs H20,H50,K20,K1000,K100] [--load same|low] [--ifname ena0] [--out ...json]
"""
import argparse
import datetime
import json
import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from live_scenarios import Target, SSH_OPTS, USER  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CONFIGS = {
    "H20": ("heartbeat only, 20 ms window", "-W0 -H 8,20"),
    "H50": ("heartbeat only, 50 ms window", "-W0 -H 8,50"),
    "K20": ("kernel death notice, heartbeat hang check 20 ms (as shipped)", ""),
    "K1000": ("kernel death notice, heartbeat hang check 1 s", "-H 8,1000"),
    "K100": ("kernel death notice, heartbeat hang check 100 ms", "-H 8,100"),
}
LOADS = {
    "same": ("gt-load -p 63 -c {relay} -b 2,5,10,20,30 -P 100", "gt-load -p 61 -c {other} -b 50 -P 100"),
    "low": ("gt-load -p 50 -c {relay} -b 2,5,10,20,30 -P 100", "gt-load -p 63 -c {other} -b 2,5,10,20,30 -P 100"),
}
RELAY_CPU, OTHER_CPU = 3, 0


def snap(t):
    rc, out, err = t.sh("cat /dev/gridtrip/relay; echo '@@'; cat /dev/gridtrip/relay-b; echo '@@'; cat /dev/gridtrip/plant")
    a, b, p = out.split("@@")
    a, b, p = json.loads(a), json.loads(b), json.loads(p)
    red = lambda r: {"pid": r["pid"], **{k: r["redundancy"].get(k) for k in
                     ("role", "takeovers", "stepdowns", "hb_ms", "hb_miss", "death_notice", "lag_max", "hb_rx", "last_takeover")},
                     "sv_lost": r["sv"]["lost"], "sv_holds": r["sv"]["holds"]}
    return {"a": red(a), "b": red(b), "plant": {k: p[k] for k in ("samples", "skipped", "late_samples", "max_late_us")}}


def one(t, ip, name, args, seconds, ifname, load="same"):
    env = dict(os.environ, GT_STANDBY="1", GT_RELAY_ARGS=args, GT_STANDBY_ARGS=args, GT_PLANT_ARGS="", GT_KEY="0", GT_MMS="0")
    r = subprocess.run(["bash", os.path.join(ROOT, "deploy", "start.sh"), ip, ifname], env=env, capture_output=True, text=True)
    if "started" not in r.stdout:
        return {"config": name, "started": False, "why": (r.stdout + r.stderr)[-600:]}
    time.sleep(8)
    s0 = snap(t)
    loads = tuple("/data/gridtrip/bin/" + c.format(relay=RELAY_CPU, other=OTHER_CPU) + f" -t {seconds}" for c in LOADS[load])
    t.sh("; ".join(f"({c} > /data/gridtrip/log/gt-load{i}.out 2>&1 &)" for i, c in enumerate(loads)))
    time.sleep(seconds + 3)
    s1 = snap(t)
    _, lo, _ = t.sh("cat /data/gridtrip/log/gt-load0.out /data/gridtrip/log/gt-load1.out")
    same = s0["a"]["pid"] == s1["a"]["pid"] and s0["b"]["pid"] == s1["b"]["pid"]
    tk = sum((s1[k]["takeovers"] or 0) - (s0[k]["takeovers"] or 0) for k in "ab")
    st = sum((s1[k]["stepdowns"] or 0) - (s0[k]["stepdowns"] or 0) for k in "ab")
    return {"config": name, "what": CONFIGS[name][0], "relay_args": args, "started": True, "seconds": seconds,
            "loads": list(loads), "load_output": lo.strip().splitlines(), "same_processes": same,
            "false_takeovers": tk, "stepdowns": st,
            "both_active_at_end": s1["a"]["role"] == "active" and s1["b"]["role"] == "active",
            "worst_lag_samples": max(s1["a"]["lag_max"] or 0, s1["b"]["lag_max"] or 0),
            "before": s0, "after": s1}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ip")
    ap.add_argument("--gt-load", required=True)
    ap.add_argument("--seconds", type=int, default=300)
    ap.add_argument("--configs", default="H20,H50,K20,K1000")
    ap.add_argument("--ifname", default="ena0")
    ap.add_argument("--load", choices=sorted(LOADS), default="same")
    ap.add_argument("--out", default=None)
    a = ap.parse_args()
    out = a.out or os.path.join(ROOT, "evidence", "live", datetime.date.today().isoformat() + "-load.json")
    t = Target(a.ip)
    subprocess.run(["scp", "-q"] + SSH_OPTS + [a.gt_load, f"{USER}@{a.ip}:/data/gridtrip/bin/gt-load"], check=True)
    _, uname, _ = t.sh("uname -a")
    rows = []
    for name in a.configs.split(","):
        row = one(t, a.ip, name, CONFIGS[name][1], a.seconds, a.ifname, a.load)
        rows.append(row)
        print(f"{name:6} {row.get('what', '')}: false takeovers {row.get('false_takeovers')}, stepdowns {row.get('stepdowns')}, "
              f"worst lag {row.get('worst_lag_samples')} samples, both active at end {row.get('both_active_at_end')}", flush=True)
    doc = {"generated": datetime.datetime.now().astimezone().isoformat(timespec="seconds"), "target": {"uname": uname.strip()},
           "what": ("The hot standby pair with no fault and no kill under a fixed CPU load, once per standby configuration. "
                    "Nothing dies, so every takeover is a false one. Plan: docs/notes/hardware.md, "
                    + ("run 10." if a.load == "same" else "run 15 (bursts below the relay's priority on its CPU, and at 63 on CPU 0).")),
           "load": a.load,
           "timing_note": "Measured on hardware. lag is in samples (250 us each) behind the standby's own count.",
           "runs": rows}
    os.makedirs(os.path.dirname(out), exist_ok=True)
    with open(out, "w") as f:
        json.dump(doc, f, indent=1)
        f.write("\n")
    L = [f"GridTrip standby pair under load, {doc['generated']}", doc["what"], doc["timing_note"], ""]
    for r in rows:
        if not r["started"]:
            L.append(f"{r['config']}: not started: {r['why']}")
            continue
        L.append(f"{r['config']:6} {r['what']} (relay args '{r['relay_args']}'), {r['seconds']} s:")
        L.append(f"   false takeovers {r['false_takeovers']}, stepdowns {r['stepdowns']}, both active at end {r['both_active_at_end']}, "
                 f"worst heartbeat lag {r['worst_lag_samples']} samples ({r['worst_lag_samples'] * 0.25} ms), same processes {r['same_processes']}")
        L.append(f"   load: {'; '.join(r['load_output'])}")
        L.append(f"   last takeover: a {r['after']['a']['last_takeover']}, b {r['after']['b']['last_takeover']}")
        L.append(f"   plant: {r['after']['plant']}")
    txt = "\n".join(L) + "\n"
    with open(os.path.splitext(out)[0] + ".txt", "w") as f:
        f.write(txt)
    print(txt)
    return 0


if __name__ == "__main__":
    sys.exit(main())
