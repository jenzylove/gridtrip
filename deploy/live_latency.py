#!/usr/bin/env python3
"""Trip latency on the target, one trip at a time, many times.

Applies the same instant fault (default: temporary 3PH at 20 %, the 50 element)
N times to a running GridTrip (deploy/start.sh) and, for each trip, reads the
relay's last_trip and the breaker's last_op right after the breaker acted. The
loop runs on the target in one ssh session (a ksh script polling the nodes every
few ms), so the reads land before the reclose overwrites last_op.

Per trip, all on the target's own clock (ClockCycles, the same counter in both
processes):
  sample_to_goose_us   relay: SV frame read to its trip GOOSE send returned
  goose_hop_us         breaker frame read (goose_rx_mono_ns) minus relay send returned
                       (goose_out_mono_ns): the GOOSE path through io-sock and BPF
  goose_to_plant_us    breaker: frame read to the breaker mechanism's MsgReply
  total_us             the sum: the trip sample read at the relay to the mechanism's reply

Signed GOOSE (-K) puts the MAC in the relay's send and the check in the breaker's
goose_to_plant, so the same three parts cover it.

Usage: live_latency.py <ip> --label <label> [--trips 200] [--fault 'fault 3PH 0.2 0 0 temp']
       [--reclaim-ms 1000] [--out evidence/.../x.json] [--emulated no]
The relay's reclaim time is set to --reclaim-ms for the run (so it is ready again
sooner) and put back afterwards.
"""
import argparse
import datetime
import json
import os
import statistics
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from live_scenarios import Target, healthy  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

LOOP = r'''
N=%(n)d
b_open() { sed -n 's/.*"open_own":\([0-9]*\).*/\1/p' /dev/gridtrip/breaker; }
ar() { sed -n 's/.*"ar_state":"\([A-Z]*\)".*/\1/p' /dev/gridtrip/relay; }
i=0
while [ $i -lt $N ]; do
  w=0; while [ "$(ar)" != READY ] && [ $w -lt 600 ]; do sleep 0.02; w=$((w+1)); done
  sleep 0.2
  o0=$(b_open)
  echo '%(fault)s' > /dev/gridtrip/plant
  w=0; while [ "$(b_open)" = "$o0" ] && [ $w -lt 1000 ]; do sleep 0.002; w=$((w+1)); done
  echo "T $i $w"
  echo "R $(cat /dev/gridtrip/relay)"
  echo "B $(cat /dev/gridtrip/breaker)"
  i=$((i+1))
done
echo DONE
'''


def pct(xs, p):
    xs = sorted(xs)
    if not xs:
        return None
    k = max(0, min(len(xs) - 1, int(round(p / 100.0 * len(xs) + 0.5)) - 1))
    return xs[k]


def stats(xs):
    xs = [x for x in xs if x is not None]
    if not xs:
        return None
    return {"n": len(xs), "min": round(min(xs), 1), "p50": round(statistics.median(xs), 1),
            "p99": round(pct(xs, 99), 1), "max": round(max(xs), 1), "mean": round(statistics.mean(xs), 1)}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ip")
    ap.add_argument("--label", required=True)
    ap.add_argument("--trips", type=int, default=200)
    ap.add_argument("--fault", default="fault 3PH 0.2 0 0 temp")
    ap.add_argument("--reclaim-ms", type=int, default=1000)
    ap.add_argument("--out", default=None)
    ap.add_argument("--emulated", default="no")
    a = ap.parse_args()
    date = datetime.datetime.now().strftime("%Y-%m-%d")
    out = a.out or os.path.join(ROOT, "evidence", "live", f"{date}-{a.label}.json")
    t = Target(a.ip)
    _, uname, _ = t.sh("uname -a")
    _, procs, _ = t.sh("pidin -F '%N %A' | grep -E 'gt-(plant|relay|breaker)'")
    if not healthy(t):
        print("the feeder could not be brought to normal first")
        return 1
    r0 = t.read("relay")
    old_reclaim = r0["settings"]["reclaim_ns"]
    t.write("relay", f"set reclaim_ns {a.reclaim_ms * 1000000}")
    script = LOOP % {"n": a.trips, "fault": a.fault}
    rc, o, err = t.sh(script, timeout=60 + a.trips * 15)
    t.write("relay", f"set reclaim_ns {old_reclaim}")
    rows, cur = [], None
    for line in o.splitlines():
        if line.startswith("T "):
            _, i, w = line.split()
            cur = {"trip": int(i), "polls": int(w)}
            rows.append(cur)
        elif line.startswith("R ") and cur is not None:
            cur["relay"] = json.loads(line[2:])
        elif line.startswith("B ") and cur is not None:
            cur["breaker"] = json.loads(line[2:])
    trips = []
    for c in rows:
        r, b = c.get("relay") or {}, c.get("breaker") or {}
        lt, lo = r.get("last_trip") or {}, b.get("last_op") or {}
        ok = lo.get("cmd") == "open_own" and lo.get("source") == "relay_goose" and lo.get("ok") == 1
        out_ns, rx_ns = lt.get("goose_out_mono_ns"), lo.get("goose_rx_mono_ns")
        hop = (rx_ns - out_ns) / 1000.0 if ok and out_ns and rx_ns and out_ns > 0 and rx_ns > 0 else None
        s2g, g2p = lt.get("sample_to_goose_us"), lo.get("goose_to_plant_us") if ok else None
        trips.append({"trip": c["trip"], "breaker_acted": ok, "element": lt.get("element"), "operate_ms": lt.get("operate_ms"),
                      "sample_to_goose_us": s2g, "goose_hop_us": round(hop, 1) if hop is not None else None,
                      "goose_to_plant_us": g2p,
                      "total_us": round(s2g + hop + g2p, 1) if None not in (s2g, hop, g2p) else None,
                      "relay_trips": r.get("trips"), "holds": (r.get("sv") or {}).get("holds"),
                      "lost": (r.get("sv") or {}).get("lost")})
    end_r, end_b, end_p = t.state()
    good = [x for x in trips if x["breaker_acted"] and x["total_us"] is not None]
    summ = {
        "trips_asked": a.trips, "trips_seen": len(trips), "trips_timed": len(good),
        "missed": a.trips - len(good),
        "operate_ms": sorted({x["operate_ms"] for x in trips}),
        "sample_to_goose_us": stats([x["sample_to_goose_us"] for x in good]),
        "goose_hop_us": stats([x["goose_hop_us"] for x in good]),
        "goose_to_plant_us": stats([x["goose_to_plant_us"] for x in good]),
        "total_us": stats([x["total_us"] for x in good]),
        "tt6_budget_us": 3000,
        "total_over_budget": sum(1 for x in good if x["total_us"] > 3000),
        "relay_latency_hist_us_all_goose_changes": end_r["latency_us"],
        "relay_sv_end": end_r["sv"], "relay_auth": end_r.get("auth"), "breaker_auth": end_b.get("auth"),
        "breaker_goose_to_plant_hist_us": end_b["goose_to_plant_us"],
        "plant_end": {k: end_p[k] for k in ("samples", "late_samples", "max_late_us", "p50_late_us", "p99_late_us",
                                             "p999_late_us", "skipped", "timing_us")},
    }
    doc = {
        "generated": datetime.datetime.now().astimezone().isoformat(timespec="seconds"),
        "target": {"label": a.label, "uname": uname.strip(), "processes": procs.strip().splitlines()},
        "what": ("The same instant fault (%s) applied %d times; per trip the relay's sample to GOOSE, the GOOSE hop from "
                 "the relay's send to the breaker's read, and the breaker's GOOSE to mechanism reply, all on the target's "
                 "ClockCycles. Reclaim set to %d ms for the run." % (a.fault, a.trips, a.reclaim_ms)),
        "timing_note": ("Wall clock on QEMU: emulated." if a.emulated == "yes" else "Measured on hardware."),
        "summary": summ,
        "trips": trips,
    }
    os.makedirs(os.path.dirname(out), exist_ok=True)
    with open(out, "w") as f:
        json.dump(doc, f, indent=1)
        f.write("\n")
    L = [f"GridTrip trip latency, {doc['generated']}, {a.label}", doc["what"], doc["timing_note"], "",
         f"trips asked {a.trips}, seen {len(trips)}, timed {len(good)}, operate times {summ['operate_ms']} ms", ""]
    for k in ("sample_to_goose_us", "goose_hop_us", "goose_to_plant_us", "total_us"):
        s = summ[k] or {}
        L.append(f"{k:20s} p50 {s.get('p50')}  p99 {s.get('p99')}  max {s.get('max')}  min {s.get('min')}  n {s.get('n')}")
    L.append(f"total over the 3 ms TT6 budget: {summ['total_over_budget']} of {len(good)}")
    L.append(f"relay GOOSE latency histogram (every GOOSE change): {summ['relay_latency_hist_us_all_goose_changes']}")
    L.append(f"relay auth: {json.dumps(summ['relay_auth'])}")
    L.append(f"breaker auth: {json.dumps(summ['breaker_auth'])}")
    L.append(f"relay sv at end: {json.dumps(summ['relay_sv_end'])}")
    L.append(f"plant at end: {json.dumps(summ['plant_end'])}")
    L.append("")
    L.append("Every trip: n, operate ms, sample to GOOSE, hop, GOOSE to plant, total (us)")
    for x in trips:
        L.append(f"  {x['trip']:>4} {x['operate_ms']} {x['sample_to_goose_us']} {x['goose_hop_us']} "
                 f"{x['goose_to_plant_us']} {x['total_us']}{'' if x['breaker_acted'] else '  breaker did not act'}")
    txt = "\n".join(L) + "\n"
    with open(os.path.splitext(out)[0] + ".txt", "w") as f:
        f.write(txt)
    print(txt[:3000])
    return 0 if len(good) == a.trips else 1


if __name__ == "__main__":
    sys.exit(main())
