#!/usr/bin/env python3
"""Don't trust us, check it.

Reads the committed evidence files, recomputes every headline number that
README.md ("Measured, not guessed", "What it saves", "Why QNX") and the landing
page (hardware band, before and after, proof row, the port, Why QNX, FAQ, the
story steps) state, and prints one line per claim:

    [ok] or [MISMATCH]  claim  | claimed X, recomputed Y | file

The claimed numbers are read out of README.md and site/landing/index.html at
run time. The recomputed numbers come only from the evidence files. Nothing is
hardcoded as a result. Exit code 1 if any claim does not match.

Python 3 standard library only. Run from anywhere: python3 tools/check_claims.py
"""
import json
import re
import statistics
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
LIVE = "evidence/live/"
F_STANDBY = LIVE + "2026-12-12-standby.json"
F_COORD = LIVE + "2026-12-12-coordination.json"
F_STAKES = LIVE + "2026-12-13-stakes.json"
F_SESSION = "web/sessions/coord-q2-jammed.json"
F_HOLD1 = LIVE + "2026-12-08-qemu-hold-run1.json"
F_HOLD2 = LIVE + "2026-12-08-qemu-hold-run2.json"
F_AUTH = "evidence/security/2026-12-12-goose-auth.txt"
F_ATTACK = "evidence/security/2026-12-12-attack-full.txt"
F_HOST = "evidence/host/2026-12-13-host-tests.txt"
F_CSUITE = "evidence/host/2026-12-12-coordination.jsonl"
F_MMS = LIVE + "2026-12-13-mms.json"
README = "README.md"
WHYQNX = "docs/notes/why-qnx.md"
LANDING = "site/landing/index.html"


def text(rel):
    return (ROOT / rel).read_text(encoding="utf-8", errors="replace")


def jload(rel):
    return json.loads(text(rel))


class Missing(Exception):
    """The claim text or the evidence field could not be found."""


def claimed(doc, pattern, group=1):
    """Pull a claimed number out of README/landing text."""
    m = re.search(pattern, text(doc), re.S)
    if not m:
        raise Missing("claim text not found in %s (pattern: %s)" % (doc, pattern))
    return float(m.group(group).replace(",", ""))


def num(x):
    return ("%.4f" % x).rstrip("0").rstrip(".")


RESULTS = []


def claim(label, source, fn):
    """fn returns a list of (what, claimed, recomputed) pairs, or a string note."""
    try:
        pairs = fn()
        ok = all(abs(c - r) < 1e-6 for _, c, r in pairs)
        detail = "; ".join("%s: claimed %s, recomputed %s" % (w, num(c), num(r)) for w, c, r in pairs)
    except Missing as e:
        ok, detail = False, str(e)
    except Exception as e:  # unreadable or changed file format: never pass silently
        ok, detail = False, "could not recompute (%s: %s)" % (type(e).__name__, e)
    RESULTS.append(ok)
    print("%s %s | %s | %s" % ("[ok]" if ok else "[MISMATCH]", label, detail, source))


# ---------------------------------------------------------------- standby
def standby_runs():
    runs = jload(F_STANDBY)["runs"]
    return [r for r in runs if r["kill"]], [r for r in runs if not r["kill"]]


def c_standby_kill():
    kill, _ = standby_runs()
    want = claimed(README, r"trip still landed at ([\d.]+) ms every time")
    n_claim = claimed(README, r"killed 150 ms into a timed fault, (\d+) times")
    hit = sum(1 for r in kill if abs(r["operate_ms"] - want) < 1e-9)
    return [("killed runs", n_claim, len(kill)),
            ("killed runs operating at %s ms" % num(want), n_claim, hit)]


def c_standby_baseline():
    kill, base = standby_runs()
    want = claimed(README, r"trip still landed at ([\d.]+) ms every time")
    n_claim = claimed(README, r"same as the (\d+) runs with no kill")
    same = sum(1 for r in base if abs(r["operate_ms"] - want) < 1e-9)
    return [("no kill runs", n_claim, len(base)),
            ("no kill runs at the same time", n_claim, same)]


def c_standby_median():
    kill, _ = standby_runs()
    ms = [r["failover"]["kill_to_goose_us"] / 1000.0 for r in kill]
    return [("median kill to first GOOSE ms (Measured row)", claimed(README, r"median ([\d.]+) ms from the kill to its first GOOSE"),
             round(statistics.median(ms), 1)),
            ("worst kill to first GOOSE ms (Measured row)", claimed(README, r"its first GOOSE, worst ([\d.]+) ms, emulated, in these (\d+) runs"),
             round(max(ms), 2)),
            ("runs in that set", claimed(README, r"its first GOOSE, worst [\d.]+ ms, emulated, in these (\d+) runs"), len(kill)),
            ("median kill to first GOOSE ms (Why QNX)", claimed(WHYQNX, r"first GOOSE: median ([\d.]+) ms, worst [\d.]+ ms \(emulated\)"),
             round(statistics.median(ms), 1)),
            ("worst kill to first GOOSE ms (Why QNX)", claimed(WHYQNX, r"first GOOSE: median [\d.]+ ms, worst ([\d.]+) ms \(emulated\)"),
             round(max(ms), 2))]


def c_standby_unasked():
    """The no kill run where the standby took over unasked: the one baseline run that fails its checks."""
    _, base = standby_runs()
    bad = [r["run"] for r in base if not r["ok"]]
    n = claimed(README, r"after no kill run (\d+), relay b became the active relay on its own")
    return [("no kill runs failing a check", 1.0, float(len(bad))),
            ("which run", n, float(bad[0]) if bad else -1.0),
            ("Why QNX note names the same run", claimed(WHYQNX, r"took over unasked \(no kill run (\d+) in the README"), float(bad[0]) if bad else -1.0)]


# ------------------------------------------------------------ coordination
def coord_live():
    """(R1 operate, R2 operate) in the live Q2 jammed scenario, and R2 alone in beyond_q2."""
    sc = {s["name"]: s for s in jload(F_COORD)["scenarios"]}
    jam = sc["q2_jammed_r1_backup"]
    return (jam["r1_operate_ms"], jam["r2_operate_ms"],
            sc["beyond_q2_r2_only"]["r2_operate_ms"], jam["margin_ms"])


def coord_session():
    """R1 and R2 operate in the recorded Q2 jammed session, paired by fault time."""
    seen = {}
    for st in jload(F_SESSION)["states"]:
        for key in ("relay", "relay2"):
            lt = (st["d"].get(key) or {}).get("last_trip")
            if lt:
                seen.setdefault(lt["t_fault_ns"], {})[key] = lt["operate_ms"]
    pairs = [(v["relay"], v["relay2"]) for v in seen.values() if "relay" in v and "relay2" in v]
    if not pairs:
        raise ValueError("no R1 and R2 trip pair found in the recording")
    return pairs


def margins():
    r1, r2, _, mlive = coord_live()
    out = [r1 - r2]
    out += [a - b for a, b in coord_session()]
    return out


def c_r2_operate():
    _, r2, r2_beyond, _ = coord_live()
    sess_r2 = [b for _, b in coord_session()]
    allr2 = [r2_beyond, r2] + sess_r2
    pat = r"\(([\d.]+) to ([\d.]+) ms: ([\d.]+) in the recording, ([\d.]+) in the live runs\)"
    return [("R2 fastest operate ms", claimed(README, pat, 1), min(allr2)),
            ("R2 slowest operate ms", claimed(README, pat, 2), max(allr2)),
            ("R2 in the recording", claimed(README, pat, 3), max(sess_r2) if min(sess_r2) == max(sess_r2) else -1.0),
            ("R2 in the live runs", claimed(README, pat, 4), r2 if r2 == r2_beyond else -1.0)]


def c_r1_backup():
    """R1's backup trip: 847.25 ms in the recording, 857.25 ms in the live run, labelled each where shown."""
    r1, _, _, _ = coord_live()
    sess_r1 = [a for a, _ in coord_session()]
    rec = max(sess_r1) if min(sess_r1) == max(sess_r1) else -1.0
    return [("README: R1 in the recording", claimed(README, r"at ([\d.]+) ms in the recording played at /app"), rec),
            ("README: R1 in the live run", claimed(README, r"at ([\d.]+) ms in the live run\."), r1),
            ("landing step: R1 in this recording", claimed(LANDING, r"This recording: it steps in at ([\d.]+) ms"), rec),
            ("landing step: R1 in the live run on Graviton3", claimed(LANDING, r"The live run on Graviton3: ([\d.]+) ms"),
             hw_r1()),
            ("landing step: minimum margin", claimed(LANDING, r"Both at least ([\d.]+) ms after the far relay"), min(margins()))]


def hw_r1():
    """R1's backup trip in the Graviton3 coordination run, Q2 jammed."""
    sc = {x["name"]: x for x in jload(HW + "06-coordination.json")["scenarios"]}
    return find_key(sc["q2_jammed_r1_backup"], "r1_operate_ms")


def c_r1_operate():
    return [("margin low ms (R1 minus R2)", claimed(README, r"backs up ([\d.]+) to [\d.]+ ms later"), min(margins())),
            ("margin high ms (R1 minus R2)", claimed(README, r"backs up [\d.]+ to ([\d.]+) ms later"), max(margins()))]


def c_live_margin_field():
    r1, r2, _, mfield = coord_live()
    return [("live margin, file field vs R1 minus R2", mfield, r1 - r2)]


def c_min_margin():
    return [("min margin ms (README)", claimed(README, r"At least ([\d.]+) ms grading margin"), min(margins()))]


def c_requirement():
    req = jload(F_COORD)["grading_margin_required_ms"] / 1000.0
    above = 1.0 if min(margins()) >= req * 1000.0 else 0.0
    return [("required seconds", claimed(README, r"\(([\d.]+) s required\)"), req),
            ("min margin clears the requirement (1 yes)", 1.0, above)]


def c_csuite():
    rows = [json.loads(l) for l in text(F_CSUITE).splitlines() if l.strip()]
    cases = [r for r in rows if not r.get("summary")]
    summ = [r for r in rows if r.get("summary")][0]
    n = claimed(README, r"(\d+) of \d+ coordination cases pass offline")
    return [("cases passing", n, sum(1 for r in cases if r["pass"] is True)),
            ("cases total", claimed(README, r"\d+ of (\d+) coordination cases pass offline"), len(cases)),
            ("summary row total agrees with the rows", summ["total"], len(cases))]


# -------------------------------------------------------------- GOOSE auth
def auth_phase2():
    t = text(F_AUTH)
    i = t.index("PHASE 2")
    return t[i:]


def c_auth():
    body = auth_phase2()
    refused_lines = [l for l in body.splitlines() if re.match(r"A\d\s", l) and "REFUSED" in l]
    frames = forged = replayed = 0
    for l in refused_lines:
        m = re.search(r"breaker counters moved: (\{.*\})", l)
        d = eval_dict(m.group(1))
        frames += sum(v for k, v in d.items() if k != "accepted")
        replayed += d.get("replay", 0)
        forged += sum(v for k, v in d.items() if k not in ("accepted", "replay"))
    stayed = sum(1 for l in refused_lines if "breaker stayed closed" in l)
    attacks = len([l for l in body.splitlines() if re.match(r"A\d\s", l)])
    worked = 1.0 if re.search(r"real fault.*WORKED", body) else 0.0
    n = claimed(README, r"(\d+) of \d+ bad frames refused")
    return [("frames refused (sum of refusal counters)", n, frames),
            ("frames sent", claimed(README, r"\d+ of (\d+) bad frames refused"), frames),
            ("forged frames refused", claimed(README, r"bad frames refused: (\d+) forged"), float(forged)),
            ("replayed frames refused", claimed(README, r"(\d+) replayed\*\*"), float(replayed)),
            ("attack lines refused, breaker stayed closed", float(attacks), stayed),
            ("landing proof strip frames refused", claimed(LANDING, r"refused: (\d+) of \d+\."), frames),
            ("real trips still worked (1 yes)", 1.0, worked)]


def eval_dict(s):
    """Parse a python style dict of str to int without eval."""
    return {k: int(v) for k, v in re.findall(r"'(\w+)':\s*(\d+)", s)}


# ---------------------------------------------------------------- attacks
def c_attacks():
    t = text(F_ATTACK).splitlines()
    start = next(i for i, l in enumerate(t) if "as the panel" in l and l.startswith("---"))
    rows, summary = [], None
    for l in t[start + 1:]:
        m = re.match(r"(S\d\.\d)\s+\|\s*(.*?)\s*\|\s*(DENIED|ALLOWED)\s*\|", l)
        if m:
            rows.append(m.groups())
        s = re.match(r"(\d+) denied, (\d+) allowed", l)
        if s:
            summary = s
            break
    denied = [r for r in rows if r[2] == "DENIED"]
    allowed = [r for r in rows if r[2] == "ALLOWED"]
    out = [("panel attacks denied", claimed(README, r"\*\*(\d+) of \d+\*\* \| Attacks from a taken over"), len(denied)),
           ("panel attacks tried", claimed(README, r"\*\*\d+ of (\d+)\*\* \| Attacks from a taken over"), len(rows)),
           ("file's own summary line agrees (denied)", float(summary.group(1)), len(denied)),
           ("landing proof strip denied", claimed(LANDING, r"hijacked panel refused: (\d+) of \d+"), len(denied)),
           ("panel attacks allowed", 1.0, len(allowed))]
    # the one let through must be the one README names: pinning itself to a relay's CPU
    name_claim = re.search(r"The one let through, ([A-Za-z' ]+?), never made", text(README))
    if not name_claim:
        raise Missing("allowed attack name not found in README")
    words = name_claim.group(1)  # "pinning itself to a relay's CPU"
    row_text = allowed[0][1] if allowed else ""
    named = 1.0 if ("pinning" in words and row_text.startswith("pin itself") and "CPU" in words and "CPU" in row_text) else 0.0
    out.append(("the one allowed is '%s' (file row %s: %s)" % (words, allowed[0][0] if allowed else "none", row_text), 1.0, named))
    return out


# ------------------------------------------------------- 51 band timed runs
def timed_runs():
    runs = []
    for f in (F_HOLD1, F_HOLD2):
        for s in jload(f)["scenarios"]:
            if s["name"] == "repeat_51_band_3ph_5km":
                runs += s["runs"]
    return runs


def c_timed():
    runs = timed_runs()
    pat = r"(\d+) of (\d+) tripped at ([\d.]+) ms: the IEC"
    want = claimed(README, pat, 3)
    timed_ok = sum(1 for r in runs if abs(r["operate_minus_held_ms"] - want) < 1e-9)
    exact = sum(1 for r in runs if abs(r["operate_ms"] - want) < 1e-9 and r["held_ms"] == 0)
    late = [r for r in runs if r["held_ms"] > 0]
    allp = r"all (\d+) of (\d+) match ([\d.]+) ms"
    return [("runs tripping at %s ms, no hold" % num(want), claimed(README, pat, 1), exact),
            ("runs in total", claimed(README, pat, 2), len(runs)),
            ("runs delayed by a hold", claimed(README, r"The other (\d+) were delayed by QEMU"), len(late)),
            ("latest trip ms", claimed(README, r"tripped later, up to ([\d.]+) ms"), max(r["operate_ms"] for r in runs)),
            ("runs at %s ms once the held time is taken out" % num(want), claimed(README, allp, 1), timed_ok),
            ("of runs", claimed(README, allp, 2), len(runs)),
            ("the time they match", claimed(README, allp, 3), want)]


# ------------------------------------------------------- the other live runs
F_LIVE5 = [LIVE + "2026-12-08-qemu.json", LIVE + "2026-12-08-qemu-spin-run1.json", LIVE + "2026-12-08-qemu-spin-run2.json",
           F_HOLD1, F_HOLD2]


def first_trip(f, scen, kind, element):
    for s in jload(f)["scenarios"]:
        if s["name"] == scen:
            for t in s.get("trips", []):
                if t["type"] == kind and t["element"] == element:
                    return t["operate_ms_model_time"]
    return None


def c_live_instant():
    """6.0 ms and 10.25 ms instant trips, 160.25 ms breaker failure, 27 of 27 scenarios, in the five live runs."""
    temp = [first_trip(f, "temporary_3ph_reclose", "TRIP", "50") for f in F_LIVE5]
    jam = [first_trip(f, "jammed_breaker_bf_upstream", "TRIP", "50") for f in F_LIVE5]
    bf = [first_trip(f, "jammed_breaker_bf_upstream", "BF_TRIP", "50BF") for f in F_LIVE5]
    t6 = claimed(README, r"\*\*([\d.]+) ms and [\d.]+ ms\*\* \| Instant")
    t10 = claimed(README, r"\*\*[\d.]+ ms and ([\d.]+) ms\*\* \| Instant")
    n5 = claimed(README, r"the same value in each of the (\d+) live runs")
    bfm = r"\*\*([\d.]+) ms\*\* \| Breaker failure \(50BF\).*?([\d.]+) ms in (\d+) of the (\d+) live runs, ([\d.]+) ms in the first"
    passed = sum(sum(1 for s in jload(f)["scenarios"] if s["pass"]) for f in F_LIVE5)
    total = sum(len(jload(f)["scenarios"]) for f in F_LIVE5)
    return [("temporary fault 50 trip ms, runs at that time", n5, float(sum(1 for x in temp if x == t6))),
            ("jammed breaker 50 trip ms, runs at that time", n5, float(sum(1 for x in jam if x == t10))),
            ("live runs", n5, float(len(F_LIVE5))),
            ("50BF ms, runs at that time", claimed(README, bfm, 3), float(sum(1 for x in bf if x == claimed(README, bfm, 1)))),
            ("50BF in the first run (2026-12-08-qemu.json)", claimed(README, bfm, 5), bf[0]),
            ("live scenarios passed", claimed(README, r"\*\*(\d+) of \d+\*\* \| Live scenarios passed"), float(passed)),
            ("live scenarios", claimed(README, r"\*\*\d+ of (\d+)\*\* \| Live scenarios passed"), float(total))]


# ------------------------------------------------------- Linux host, same faults
F_LINUX = "evidence/host/2026-12-13-linux-same-faults.txt"


def c_linux():
    rows = {d["id"]: d for d in (json.loads(l) for l in text(F_LINUX).splitlines() if l.startswith("{"))}
    t51, t50 = rows["ar-3PH-l050-r00"], rows["angle-3PH-000"]
    qnx51 = [r["operate_ms"] for r in timed_runs() if r["held_ms"] == 0]
    qnx51 = qnx51[0] if qnx51 and min(qnx51) == max(qnx51) else -1.0
    qnx50 = first_trip(F_HOLD2, "jammed_breaker_bf_upstream", "TRIP", "50")
    pat = r"([\d.]+) ms instant on both, ([\d.]+) ms timed on Linux against ([\d.]+) ms on QNX"
    return [("Linux instant ms", claimed(README, pat, 1), t50["op_ms"]),
            ("QNX instant ms, same fault", claimed(README, pat, 1), qnx50),
            ("Linux timed ms", claimed(README, pat, 2), t51["op_ms"]),
            ("QNX timed ms", claimed(README, pat, 3), qnx51),
            ("same fault current: Linux within 0.1 A of the median QNX timed run (1 yes)", 1.0,
             1.0 if abs(statistics.median(r["i_a"] for r in timed_runs()) - t51["i_fault_a"]) <= 0.1 + 1e-9 else 0.0),
            ("difference is one sample or less (1 yes)", 1.0, 1.0 if abs(qnx51 - t51["op_ms"]) <= 0.25 + 1e-9 else 0.0)]


# ----------------------------------------------------------- scenario suite
def c_suite():
    t = text(F_HOST)
    m = re.search(r"(\d+) scenarios: (\d+) pass, (\d+) fail, (\d+) ambiguous", t)
    total, passed, fail, amb = (int(x) for x in m.groups())
    cats = sum(int(c) for c in re.findall(r"^\s+[A-Z_0-9]+\s+\d+\s+pass (\d+)$", t, re.M))
    return [("scenarios passing", claimed(README, r"\*\*(\d+) of \d+, 0 wrong\*\*"), passed),
            ("scenarios in total", claimed(README, r"\*\*\d+ of (\d+), 0 wrong\*\*"), total),
            ("passes added up from the category lines", float(passed), cats),
            ("failed (0 wrong)", 0.0, fail),
            ("ambiguous, reported not judged", claimed(README, r"The other (\d+) sit within 10%"), amb)]


def c_checks():
    t = text(F_HOST)
    parts = {"relay": r"test_relay: (\d+) checks, 0 failed", "COMTRADE": r"test_comtrade: (\d+) checks, 0 failed",
             "GOOSE authentication": r"test_goose_auth: (\d+) checks, 0 failed",
             "grid model": r"test_grid: (\d+) passed, 0 failed", "phasors": r"test_phasor: (\d+) checks, 0 failed"}
    got = {k: int(re.search(p, t).group(1)) for k, p in parts.items()}
    out = [("total checks", claimed(README, r"\*\*([\d,]+) checks\*\*"), sum(got.values()))]
    for k, v in got.items():
        out.append(("%s checks" % k, claimed(README, r"%s (\d+)" % re.escape(k)), v))
    return out


# ---------------------------------------------------------------- MMS server (gt-ied)
def c_mms():
    d = jload(F_MMS)
    c = d["client"]
    if not d.get("pass"):
        raise Missing("the MMS run in %s did not pass" % F_MMS)
    return [("logical nodes browsed", claimed(README, r"browsed (\d+) logical nodes"), c["logical_nodes"]),
            ("data objects browsed", claimed(README, r"logical nodes and (\d+) data objects"), c["data_objects"]),
            ("trip report received (1 = yes)", 1.0, float(c["op_reported"])),
            ("breaker open report received (1 = yes)", 1.0, float(c["breaker_open_reported"])),
            ("write refused (1 = yes)", 1.0, float(c["write_refused"]))]


# ---------------------------------------------------------------- stakes
def stakes_case(c):
    return [r for r in jload(F_STAKES)["runs"] if r["case"] == c and r["started"]]


def med(xs):
    return round(statistics.median([x for x in xs if x is not None]), 2)


def c_stakes_row():
    a, b, c = stakes_case("A"), stakes_case("B"), stakes_case("C")
    return [("kernel standby: median kill to takeover (emulated)",
             claimed(README, r"took over a median ([\d.]+) ms after the kill \(wall clock, emulated\)"), med([r["kill_to_takeover_ms_emulated"] for r in a])),
            ("kernel standby: median fault to Q2 open", claimed(README, r"Q2 opened a median ([\d.]+) ms after the fault"),
             med([r["fault_to_clearing_open_ms"] for r in a])),
            ("no standby: median fault to Q1 open", claimed(README, r"Q1 opened a median ([\d.]+) ms after the fault"),
             med([r["fault_to_clearing_open_ms"] for r in b])),
            ("heartbeat only: median kill to takeover (emulated)", claimed(README, r"needed a median ([\d.]+) ms from the kill to take over"),
             med([r["kill_to_takeover_ms_emulated"] for r in c])),
            ("heartbeat only: timeout ms (README)", claimed(README, r"watches heartbeats, with a (\d+) ms timeout"), heartbeat_window_ms()),
            ("kernel standby: homes dark in every run", claimed(README, r"the ([\d,]+) homes beyond Q2 went dark"),
             float(max(r["homes"]["dark"] for r in a))),
            ("no standby: homes dark in every run", claimed(README, r"all ([\d,]+) homes went dark"),
             float(min(r["homes"]["dark"] for r in b)))]


def heartbeat_window_ms():
    """The heartbeat window the heartbeat only pair ran with: -H <frames>,<ms> on its relays."""
    procs = jload(F_STAKES)["configs"]["pair_hb"]["processes"]
    wins = {float(m.group(1)) for p in procs for m in [re.search(r"-H \d+,(\d+)", p)] if m and "-W0" in p}
    if len(wins) != 1:
        raise ValueError("heartbeat window not found once in the heartbeat only config")
    return wins.pop()


def c_stakes_takeover():
    """Kill to takeover, a different measure from fault to breaker open, for the four standby cases."""
    pat = (r"median: ([\d.]+) ms \(timed fault\) and ([\d.]+) ms \(instant fault\) with the kernel notice, "
           r"([\d.]+) ms and ([\d.]+) ms on heartbeats only")
    out = []
    for g, c in ((1, "A"), (2, "D"), (3, "C"), (4, "E")):
        out.append(("case %s median kill to takeover (emulated)" % c, claimed(README, pat, g),
                    med([r["kill_to_takeover_ms_emulated"] for r in stakes_case(c)])))
    m = r"cleared a median ([\d.]+) ms after it started, against ([\d.]+) ms with the kernel notice"
    out.append(("Why QNX note: heartbeat only, instant fault, fault to Q2 open", claimed(WHYQNX, m, 1),
                med([r["fault_to_clearing_open_ms"] for r in stakes_case("E")])))
    out.append(("Why QNX note: kernel notice, instant fault, fault to Q2 open", claimed(WHYQNX, m, 2),
                med([r["fault_to_clearing_open_ms"] for r in stakes_case("D")])))
    out.append(("Why QNX note: heartbeat timeout ms", claimed(WHYQNX, r"we chose (\d+) ms to ride out QEMU stalls"), heartbeat_window_ms()))
    return out


def c_stakes_table():
    rows = [("A", r"Timed fault, standby told by the kernel"), ("C", r"Timed fault, standby on heartbeats only"),
            ("B", r"Timed fault, no standby"), ("D", r"Instant fault, standby told by the kernel"),
            ("E", r"Instant fault, standby on heartbeats only")]
    out = []
    for c, label in rows:
        rs = stakes_case(c)
        pat = r"\| " + label + r" \|[^|]*\| ([\d.]+) ms \| ([^|]*)\|"
        out.append(("case %s median fault to breaker open" % c, claimed(README, pat, 1), med([r["fault_to_clearing_open_ms"] for r in rs])))
        cell = re.search(pat, text(README)).group(2)
        dark = {}
        for r in rs:
            dark[r["homes"]["dark"]] = dark.get(r["homes"]["dark"], 0) + 1
        if " of " in cell:      # "1,000 in 10 of 10": one count, in every run
            m = re.match(r"\s*([\d,]+) in (\d+) of (\d+)", cell)
            n = int(m.group(1).replace(",", ""))
            out.append(("case %s homes dark %d, runs" % (c, n), float(m.group(2)), float(dark.get(n, 0))))
            out.append(("case %s runs" % c, float(m.group(3)), float(len(rs))))
        else:                   # "1,000 in 9, 2,000 in 1"
            for m in re.finditer(r"([\d,]+) in (\d+)", cell):
                n = int(m.group(1).replace(",", ""))
                out.append(("case %s homes dark %d, runs" % (c, n), float(m.group(2)), float(dark.get(n, 0))))
    e = stakes_case("E")
    out.append(("case E runs where R1 tripped too", claimed(README, r"and R1 too in (\d+) run"),
                float(sum(1 for r in e if "R1" in r["trips"]))))
    return out


# ------------------------------------------------------------ port matrix
F_PORT = "evidence/port/2026-12-14-examples-x86_64.json"
# the x86_64 run the Graviton3 port run (patches 0001 to 0006) is compared with
F_PORT_SIX = "evidence/port/2026-12-13-examples-x86_64.json"


def c_port():
    d = jload(F_PORT)
    out = []
    for key, label in (("full", "all upstream examples"), ("default", "default build")):
        b = d["builds"][key]
        res = b["results"]
        passed = sum(1 for r in res if r["pass"] and r["rules"] > 0 and r["rules_held"] == r["rules"])
        out.append(("%s: examples passing" % label, b["examples_pass"], passed))
        out.append(("%s: examples built" % label, b["examples_built"], len(res)))
    full, default = d["builds"]["full"], d["builds"]["default"]
    out += [("README: examples passing (all)", claimed(README, r"\*\*(\d+) of \d+\*\* libiec61850 examples pass on QNX 8\.0"), full["examples_pass"]),
            ("README: examples built (all)", claimed(README, r"\*\*\d+ of (\d+)\*\* libiec61850 examples pass on QNX 8\.0"), full["examples_built"]),
            ("README: default build passing", claimed(README, r"default build: (\d+) of \d+"), default["examples_pass"]),
            ("README: default build built", claimed(README, r"default build: \d+ of (\d+)"), default["examples_built"])]
    it = d["interop"]
    out += [("README: interop pairs passing", claimed(README, r"(\d+) of \d+ Linux client to QNX server pairs"), it["pairs_pass"]),
            ("README: interop pairs", claimed(README, r"\d+ of (\d+) Linux client to QNX server pairs"), it["pairs"]),
            ("interop pairs passing recomputed from rules", it["pairs_pass"],
             sum(1 for r in it["results"] if r["rules_held"] == r["rules"]))]
    return out


def c_port_landing():
    """The port section on the landing, against the same port evidence and the repo."""
    d = jload(F_PORT)
    h = text(LANDING)
    full, default = d["builds"]["full"], d["builds"]["default"]
    m = re.search(r"<b>(\d+) of (\d+)</b><span>Upstream examples pass on QNX 8\.0\. Default build: (\d+) of (\d+)\.", h)
    i = re.search(r"<b>(\d+) of (\d+)</b><span>Linux clients talk to the QNX servers", h)
    p = re.search(r"<b>(\d+) patches</b>", h)
    tag = re.search(r'TAG="([^"]+)"', text("port/build.sh")).group(1)
    shown_tag = re.search(r"libiec61850 (v[\d.]+) ran on Linux", h)
    fails = re.search(r"(\w+) fail, the routable GOOSE and SV examples", h)
    words = {"one": 1, "two": 2, "three": 3, "four": 4, "five": 5}
    if not (m and i and p and shown_tag and fails):
        raise Missing("port section numbers not found in %s" % LANDING)
    failed = [r["example"] for r in full["results"] if not r["pass"]]
    return [("landing: examples passing (all)", float(m.group(1)), full["examples_pass"]),
            ("landing: examples built (all)", float(m.group(2)), full["examples_built"]),
            ("landing: default build passing", float(m.group(3)), default["examples_pass"]),
            ("landing: default build built", float(m.group(4)), default["examples_built"]),
            ("landing: interop pairs passing", float(i.group(1)), d["interop"]["pairs_pass"]),
            ("landing: interop pairs", float(i.group(2)), d["interop"]["pairs"]),
            ("landing: patches, files in port/patches", float(p.group(1)), float(len(list((ROOT / "port/patches").glob("*.patch"))))),
            ("landing: upstream tag is the one port/build.sh fetches (1 yes)", 1.0, 1.0 if shown_tag.group(1) == tag else 0.0),
            ("landing: examples failing", float(words.get(fails.group(1).lower(), -1)), float(len(failed))),
            ("the ones failing are the routable GOOSE and SV examples (1 yes)", 1.0, 1.0 if failed and all(x.startswith(("r_goose", "r_sv")) for x in failed) else 0.0),
            ("the SNTP client passes, with patch 0007 (1 yes)", 1.0, 0.0 if "sntp_example" in failed else 1.0),
            ("landing Why QNX: attacks refused", claimed(LANDING, r"(\d+) of \d+ attacks refused\. \d+ by the kernel"),
             claimed(README, r"\*\*(\d+) of \d+\*\* \| Attacks from a taken over"))]


F_PBUILD = "evidence/port/2026-12-13-build.txt"


def c_port_build():
    t = text(F_PBUILD)
    steps = re.findall(r"^default (?:x86_64|aarch64le), clean, before 0006: \[(\d+)/(\d+)\]$", t, re.M)
    full = re.findall(r"^full (?:x86_64|aarch64le), clean with 0006: \[(\d+)/(\d+)\]$", t, re.M)
    ex = re.findall(r"^== default build, (?:x86_64|aarch64le): (\d+) example programs$", t, re.M)
    exf = re.findall(r"^== full \(GT_FULL=1\) build, (?:x86_64|aarch64le): (\d+) example programs$", t, re.M)
    if len(steps) != 2 or len(full) != 2 or len(ex) != 2 or len(exf) != 2:
        raise ValueError("build lines for both architectures not found in %s" % F_PBUILD)
    pat = r"\*\*(\d+) of (\d+), (\d+) examples\*\* \| libiec61850 build steps"
    fp = r"\((\d+) of (\d+) steps and (\d+) examples in the full build\)"
    return [("default build steps done, both architectures", claimed(README, pat, 1), float(min(int(a) for a, _ in steps))),
            ("default build steps", claimed(README, pat, 2), float(max(int(b) for _, b in steps))),
            ("every step done (1 yes)", 1.0, 1.0 if all(a == b for a, b in steps + full) else 0.0),
            ("default build examples", claimed(README, pat, 3), float(min(int(x) for x in ex))),
            ("full build steps done", claimed(README, fp, 1), float(min(int(a) for a, _ in full))),
            ("full build steps", claimed(README, fp, 2), float(max(int(b) for _, b in full))),
            ("full build examples", claimed(README, fp, 3), float(min(int(x) for x in exf)))]


# ------------------------------------------------------- real hardware: QNX OS 8.0.5 on AWS Graviton3
HW = "evidence/hw/2026-12-14-graviton/"
F_HW_SCEN = HW + "02-scenarios.json"
F_HW_LATU = HW + "03-latency-unsigned.json"
F_HW_LATS = HW + "03-latency-signed.json"
F_HW_STBY = HW + "04-standby.json"
F_HW_STK20 = HW + "05-stakes-hb20.json"
F_HW_STK50 = HW + "05-stakes-hb50.json"
F_HW_COORD = HW + "06-coordination.json"


def hw_row(label):
    """The text of one row of the README's Graviton3 table, found by its bold first cell."""
    m = re.search(r"^\| \*\*" + label + r".*$", text(README), re.M)
    if not m:
        raise Missing("Graviton3 row '%s' not found in README" % label)
    return m.group(0)


def rx(row, pat, g=1):
    m = re.search(pat, row)
    if not m:
        raise Missing("pattern %s not found in the row" % pat)
    return float(m.group(g).replace(",", ""))


def c_hw_latency():
    row = hw_row(r"[\d.]+ µs median, [\d.]+ µs worst, signed")
    sg, un = jload(F_HW_LATS)["summary"], jload(F_HW_LATU)["summary"]
    for d in (sg, un):
        if d["trips_timed"] != d["trips_asked"] or d["relay_sv_end"]["holds"] != 0:
            raise Missing("a latency run missed trips or held")
    return [("signed: median end to end us", rx(row, r"\*\*([\d.]+) µs median"), sg["total_us"]["p50"]),
            ("signed: worst end to end us", rx(row, r"median, ([\d.]+) µs worst, signed"), sg["total_us"]["max"]),
            ("signed: trips", rx(row, r"over (\d+) trips"), float(sg["trips_timed"])),
            ("unsigned: median us", rx(row, r"Unsigned GOOSE: ([\d.]+) µs median"), un["total_us"]["p50"]),
            ("unsigned: worst us", rx(row, r"Unsigned GOOSE: [\d.]+ µs median, ([\d.]+) µs worst"), un["total_us"]["max"]),
            ("unsigned: trips", rx(row, r"µs worst, (\d+) trips"), float(un["trips_timed"])),
            ("share of the 3 ms TT6 budget, % (worst signed)", rx(row, r"at most ([\d.]+) %"), round(sg["total_us"]["max"] / 30.0, 1)),
            ("relay part unsigned median us", rx(row, r"under QEMU and ([\d.]+) µs here"), un["sample_to_goose_us"]["p50"]),
            ("relay part under QEMU median us (hold run 2)", rx(row, r"was (\d+) µs median under QEMU"),
             float(jload(F_HOLD2)["end_state"]["relay_latency_us_emulated"]["p50"]))]


def c_hw_standby():
    row = hw_row(r"[\d.]+ µs from the kill to the standby's first GOOSE")
    d = jload(F_HW_STBY)
    sm = d["summary"]
    k = sm["kill_to_standby_goose_us_emulated"]
    ops = {r.get("operate_ms") for r in d["runs"]}
    procs = " ".join(d["target"]["processes"])
    return [("median kill to first GOOSE us", rx(row, r"\*\*([\d.]+) µs from the kill"), k["median"]),
            ("worst us", rx(row, r"worst ([\d.]+) µs"), k["max"]),
            ("kill runs", rx(row, r"killed (\d+) times, each"), float(sm["kill_runs"])),
            ("operate ms in every run", rx(row, r"landed at ([\d.]+) ms in all"), ops.pop() if len(ops) == 1 else -1.0),
            ("runs passing", rx(row, r"All (\d+) pass"), float(sm["kill_pass"] + sm["baseline_pass"])),
            ("QEMU median ms for comparison", rx(row, r"\(([\d.]+) ms median under QEMU\)"),
             round(jload(F_STANDBY)["summary"]["kill_to_standby_goose_us_emulated"]["median"] / 1000.0, 1)),
            ("no -H given, so the default window (1 yes)", 1.0, 0.0 if "-H" in procs else 1.0)]


def hw_timed():
    for sc in jload(F_HW_SCEN)["scenarios"]:
        if sc["name"] == "repeat_51_band_3ph_5km":
            return sc["runs"]
    raise Missing("51 repeat not in the hardware run")


def c_hw_scenarios():
    d = jload(F_HW_SCEN)
    runs = hw_timed()
    want = claimed(README, r"\*\*([\d.]+) ms in \d+ of \d+, no holds\*\*")
    sv = d["end_state"]["relay_sv"]
    pl = d["end_state"]["plant_timing_emulated"]
    row = hw_row(r"[\d.]+ ms in \d+ of \d+, no holds")
    row2 = hw_row(r"\d+ of \d+ scenarios, same trip times")
    row3 = hw_row(r"0 samples skipped of")
    trip = lambda n, k, e: [t["operate_ms_model_time"] for s in d["scenarios"] if s["name"] == n
                            for t in s.get("trips", []) if t["type"] == k and t["element"] == e][0]
    return [("51 runs at the time, no hold", claimed(README, r"\*\*[\d.]+ ms in (\d+) of \d+, no holds"),
             float(sum(1 for r in runs if r["operate_ms"] == want and r["held_ms"] == 0))),
            ("51 runs", claimed(README, r"\*\*[\d.]+ ms in \d+ of (\d+), no holds"), float(len(runs))),
            ("samples lost", 0.0, float(sv["lost"])), ("holds", 0.0, float(sv["holds"])),
            ("samples received", rx(row, r"0 lost of the ([\d,]+)"), float(sv["frames"])),
            ("samples the relay counted (0 samples row)", rx(row3, r"The relay counted ([\d,]+)"), float(sv["frames"])),
            ("plant samples sent (0 samples row)", rx(row3, r"it sent ([\d,]+)"), float(pl["samples"])),
            ("scenarios passed", rx(row2, r"\*\*(\d+) of"), float(d["summary"]["pass"])),
            ("scenarios", rx(row2, r"\*\*\d+ of (\d+)"), float(d["summary"]["total"])),
            ("instant, temporary fault ms", rx(row2, r"Instant trips at ([\d.]+) ms"), trip("temporary_3ph_reclose", "TRIP", "50")),
            ("instant, jammed breaker ms", rx(row2, r"Instant trips at [\d.]+ ms and ([\d.]+) ms"), trip("jammed_breaker_bf_upstream", "TRIP", "50")),
            ("breaker failure ms", rx(row2, r"breaker failure at ([\d.]+) ms"), trip("jammed_breaker_bf_upstream", "BF_TRIP", "50BF")),
            ("plant skipped", 0.0, float(pl["skipped"])),
            ("plant samples", rx(row3, r"skipped of ([\d,]+)"), float(pl["samples"])),
            ("samples later than 250 us", rx(row3, r"(\d+) samples left more than 250"), float(pl["late_samples"])),
            ("worst lateness ms", rx(row3, r"the worst ([\d.]+) ms"), round(pl["max_late_us"] / 1000.0, 1)),
            ("BPF dropped", 0.0, float(sv["bpf_dropped"])), ("relay gaps", 0.0, float(sv["gaps"]))]


def hw_stakes(f, c):
    return [r for r in jload(f)["runs"] if r["case"] == c and r["started"]]


def c_hw_stakes():
    row = hw_row(r"[\d.]+ ms, [\d,]+ homes dark, with either standby")
    A, B, C, D, E = (hw_stakes(F_HW_STK20, c) for c in "ABCDE")
    allr = A + B + C + D + E
    base = jload(F_HW_STK20)["quiet_baseline"]["pair_hb"]
    procs = " ".join(jload(F_HW_STK20)["configs"]["pair_hb"]["processes"])
    out = [("all runs as expected (1 yes)", 1.0, 1.0 if all(r["as_expected"] for r in allr) and len(allr) == 50 else 0.0),
           ("timed fault cleared ms, kernel", rx(row, r"\*\*([\d.]+) ms,"), med([r["fault_to_clearing_open_ms"] for r in A])),
           ("timed fault cleared ms, heartbeat", rx(row, r"Both cleared at ([\d.]+) ms"), med([r["fault_to_clearing_open_ms"] for r in C])),
           ("homes dark, both standbys, every run", rx(row, r"with ([\d,]+) homes dark, because"),
            float(max(r["homes"]["dark"] for r in A + C)) if {r["homes"]["dark"] for r in A + C} == {1000} else -1.0),
           ("kernel kill to takeover ms", rx(row, r"took over a median ([\d.]+) ms after the kill; with"),
            med([r["kill_to_takeover_ms_emulated"] for r in A])),
           ("heartbeat window ms (from the processes)", rx(row, r"on a (\d+) ms window"),
            float(re.search(r"-H \d+,(\d+)", procs).group(1))),
           ("heartbeat kill to takeover ms", rx(row, r"a median ([\d.]+) ms\. Both"), med([r["kill_to_takeover_ms_emulated"] for r in C])),
           ("no standby: Q1 open ms", rx(row, r"R1 cleared at ([\d.]+) ms"), med([r["fault_to_clearing_open_ms"] for r in B])),
           ("no standby: homes dark", rx(row, r"feeder, ([\d,]+) homes, went dark"), float(min(r["homes"]["dark"] for r in B))),
           ("instant fault, kernel ms", rx(row, r"Instant fault: ([\d.]+) ms either way"), med([r["fault_to_clearing_open_ms"] for r in D])),
           ("instant fault, heartbeat ms", rx(row, r"Instant fault: ([\d.]+) ms either way"), med([r["fault_to_clearing_open_ms"] for r in E])),
           ("quiet baseline seconds", rx(row, r"ran (\d+) minutes with no fault") * 60, float(base["seconds"])),
           ("false takeovers in the quiet baseline", rx(row, r"took over (\d+) times unasked"), float(base["false_takeovers"]))]
    return out


def c_hw_coord():
    row = hw_row(r"[\d.]+ ms grading margin")
    d = jload(F_HW_COORD)
    sc = {x["name"]: x for x in d["scenarios"]}
    r = sc["q2_jammed_r1_backup"]["result"] if "result" in sc["q2_jammed_r1_backup"] else sc["q2_jammed_r1_backup"]
    return [("checks passed", rx(row, r"(\d+) of \d+ checks pass"), float(d["summary"]["pass"])),
            ("checks", rx(row, r"\d+ of (\d+) checks pass"), float(d["summary"]["total"])),
            ("margin ms", rx(row, r"\*\*([\d.]+) ms grading margin"), find_key(r, "margin_ms")),
            ("R2 ms", rx(row, r"R2 trips at ([\d.]+) ms"), find_key(r, "r2_operate_ms")),
            ("R1 ms", rx(row, r"R1 backs up at ([\d.]+) ms"), find_key(r, "r1_operate_ms")),
            ("landing proof row: margin on real hardware ms", claimed(LANDING, r'<b>([\d.]+) ms</b><span>On real hardware the backup relay waits this long'), find_key(r, "margin_ms"))]


def find_key(d, k):
    """First value of key k anywhere in a nested dict or list."""
    if isinstance(d, dict):
        if k in d:
            return d[k]
        d = list(d.values())
    if isinstance(d, list):
        for v in d:
            x = find_key(v, k)
            if x is not None:
                return x
    return None


def c_hw_whyqnx():
    t = text(WHYQNX)
    A, C = hw_stakes(F_HW_STK20, "A"), hw_stakes(F_HW_STK20, "C")
    k, h = med([r["kill_to_takeover_ms_emulated"] for r in A]), med([r["kill_to_takeover_ms_emulated"] for r in C])
    pat = (r"On Graviton3, with no load \(run 5\), the standby knew a median ([\d.]+) ms after the kill\. A heartbeat watch has to wait out its window: "
           r"with (\d+) ms it took over a median ([\d.]+) ms after the kill, about (\d+) times later, yet still early enough that "
           r"the fault cleared at the same ([\d.]+) ms with the same ([\d,]+) homes dark")
    if not re.search(pat, t):
        raise Missing("Why QNX hardware sentence not found")
    g = lambda i: float(re.search(pat, t).group(i).replace(",", ""))
    return [("kernel notice median ms", g(1), k), ("heartbeat window ms", g(2), heartbeat_hw_ms()),
            ("heartbeat takeover median ms", g(3), h), ("ratio, rounded to hundreds", g(4), round(h / k, -2)),
            ("cleared ms, both", g(5), med([r["fault_to_clearing_open_ms"] for r in C])),
            ("cleared ms, kernel equals heartbeat (1 yes)", 1.0,
             1.0 if med([r["fault_to_clearing_open_ms"] for r in A]) == med([r["fault_to_clearing_open_ms"] for r in C]) else 0.0),
            ("homes dark", g(6), float(max(r["homes"]["dark"] for r in A + C)))]


def heartbeat_hw_ms():
    procs = " ".join(jload(F_HW_STK20)["configs"]["pair_hb"]["processes"])
    return float(re.search(r"-H \d+,(\d+)", procs).group(1))


def c_hw_hb50():
    row = hw_row(r"[\d.]+ ms, [\d,]+ homes dark, with either standby")
    D, E = hw_stakes(F_HW_STK20, "D"), hw_stakes(F_HW_STK50, "E")
    C50 = hw_stakes(F_HW_STK50, "C")
    d_ms, e_ms = med([r["fault_to_clearing_open_ms"] for r in D]), med([r["fault_to_clearing_open_ms"] for r in E])
    ia = med([(r["trips"].get("R2 a") or r["trips"].get("R2 b"))["i_a"] for r in E])
    extra = round(e_ms - d_ms, 2)
    i2t = ia * ia * extra / 1000.0
    procs = " ".join(jload(F_HW_STK50)["configs"]["pair_hb"]["processes"])
    return [("window ms (from the processes)", rx(row, r"With a (\d+) ms window"), float(re.search(r"-H \d+,(\d+)", procs).group(1))),
            ("instant: kill to takeover median ms", rx(row, r"took over a median ([\d.]+) ms after the kill: the timed"),
             med([r["kill_to_takeover_ms_emulated"] for r in E])),
            ("timed fault still cleared ms", rx(row, r"the timed fault still cleared at ([\d.]+) ms"), med([r["fault_to_clearing_open_ms"] for r in C50])),
            ("instant fault cleared ms, 50 ms heartbeat", rx(row, r"cleared a median ([\d.]+) ms after it started instead"), e_ms),
            ("instant fault cleared ms, kernel notice", rx(row, r"instead of ([\d.]+) ms, so"), d_ms),
            ("extra fault current ms", rx(row, r"flowed ([\d.]+) ms longer"), extra),
            ("extra I squared t, A2s, to the thousand", rx(row, r"about ([\d,]+) A²s more"), round(i2t, -3)),
            ("R2 trip current A", rx(row, r"at the ([\d,]+) A R2 measured"), round(ia)),
            ("quiet baseline takeovers", rx(row, r"quiet with (\d+) takeovers"), float(jload(F_HW_STK50)["quiet_baseline"]["pair_hb"]["false_takeovers"])),
            ("all 20 runs as expected (1 yes)", 1.0, 1.0 if all(r["as_expected"] for r in E + C50) and len(E + C50) == 20 else 0.0)]


F_HW_UNIT = HW + "09-unit-tests-on-target.txt"
F_HW_MMS = HW + "2026-12-13-mms-ssh-tunnel.json"


def c_hw_unit():
    t = text(F_HW_UNIT)
    row = hw_row(r"[\d,]+ checks and \d+ of \d+ on the target")
    got = {k: int(re.search(p, t).group(1)) for k, p in (("relay", r"test_relay: (\d+) checks, 0 failed"),
           ("grid model", r"test_grid: (\d+) passed, 0 failed"), ("GOOSE authentication", r"test_goose_auth: (\d+) checks, 0 failed"),
           ("phasors", r"test_phasor: (\d+) checks, 0 failed"), ("COMTRADE", r"test_comtrade exit 0: test_comtrade: (\d+) checks, 0 failed"))}
    m = re.search(r"(\d+) scenarios: (\d+) pass, (\d+) fail, (\d+) ambiguous", t)
    out = [("checks total", rx(row, r"\*\*([\d,]+) checks"), float(sum(got.values())))]
    for k, v in got.items():
        out.append((k, rx(row, re.escape(k) + r": (\d+)"), float(v)))
    out += [("suite pass", rx(row, r"(\d+) pass, 0 wrong"), float(m.group(2))), ("suite total", rx(row, r"The (\d+) scenario suite"), float(m.group(1))),
            ("suite failed", 0.0, float(m.group(3))), ("not judged", rx(row, r"(\d+) not judged"), float(m.group(4))),
            ("test_comtrade failed first, then passed with TMPDIR (1 yes)", 1.0,
             1.0 if re.search(r"test_comtrade exit 1", t) and re.search(r"TMPDIR=\S+ \./test_comtrade|test_comtrade exit 0", t) else 0.0)]
    return out


def c_hw_mms():
    d = jload(F_HW_MMS)
    row = hw_row(r"\d+ logical nodes over MMS, through an ssh tunnel")
    if not d.get("pass"):
        raise Missing("the hardware MMS run did not pass")
    c = d["client"]
    return [("logical nodes", rx(row, r"data objects in (\d+) logical nodes"), float(c["logical_nodes"])),
            ("data objects", rx(row, r"listed (\d+) data objects in"), float(c["data_objects"])),
            ("write refused (1 yes)", 1.0, float(c["write_refused"])), ("trip report (1 yes)", 1.0, float(c["op_reported"])),
            ("operate ms", rx(row, r"50 trip at ([\d.]+) ms"), d["relay_after"]["last_trip"]["operate_ms"]),
            ("through the tunnel: client at 127.0.0.1 (1 yes)", 1.0, 1.0 if d["target"].startswith("127.0.0.1:") else 0.0)]


F_HW_LOAD = HW + "10-load.json"
F_HW_LKILL = HW + "13-stakes-load-kill.json"
F_HW_LHANG = HW + "14-stakes-load-hang.json"
F_HW_PLACE = HW + "15-load-placement.json"
F_RELAY_C = "src/qnx/relay/gt_relay.c"


def hw_lruns(f, cfg, fault=None):
    return [r for r in jload(f)["runs"] if r["config"] == cfg and (fault is None or r["fault"] == fault) and r["started"]]


def lwin(f, cfg):
    return float(re.search(r"-H \d+,(\d+)", jload(f)["configs"][cfg]["GT_RELAY2_ARGS"]).group(1))


def relay_default_hb_ms():
    return float(re.search(r"#define HB_MS_WATCH (\d+)", text(F_RELAY_C)).group(1))


def c_hw_underload():
    """README rows for runs 13 to 15 and the shipped default, against the files and the code."""
    t = text(README)
    out = []
    pl = {r["config"]: r for r in jload(F_HW_PLACE)["runs"]}
    row = hw_row(r"\d+ false takeovers against \d+, under load")
    out += [("placement: false takeovers, every setting", rx(row, r"(\d+) false takeovers with 20 ms, 100 ms and 1 s"),
             float(sum(r["false_takeovers"] for r in pl.values()))),
            ("placement: worst lag samples", rx(row, r"worst lag (\d+) samples"), float(max(r["worst_lag_samples"] for r in pl.values()))),
            ("placement: bursts at priority 50 on the relay CPU (1 yes)", 1.0, 1.0 if all("-p 50 -c 3" in r["loads"][0] and "-p 63 -c 0" in r["loads"][1] for r in pl.values()) else 0.0)]
    row = hw_row(r"[\d.]+ ms and 0 false takeovers, killed under load")
    K = hw_lruns(F_HW_LKILL, "K100")
    KK = hw_lruns(F_HW_LKILL, "K1000") + K
    out += [("killed: K100 median takeover ms", rx(row, r"\*\*([\d.]+) ms and"), med([r["act_to_takeover_ms"] for r in K])),
            ("killed: K100 timed fault ms, every run", rx(row, r"timed fault cleared at ([\d.]+) ms"),
             float({r["fault_to_clearing_open_ms"] for r in K if r["fault"] == "T"}.pop()) if len({r["fault_to_clearing_open_ms"] for r in K if r["fault"] == "T"}) == 1 else -1.0),
            ("killed: K100 instant fault ms, every run", rx(row, r"the instant one at ([\d.]+) ms"),
             float({r["fault_to_clearing_open_ms"] for r in K if r["fault"] == "I"}.pop()) if len({r["fault_to_clearing_open_ms"] for r in K if r["fault"] == "I"}) == 1 else -1.0),
            ("killed: K100 false takeovers", rx(row, r"took over falsely (\d+) times in"), float(sum(r["false_takeovers_quiet"] for r in K))),
            ("killed: K100 loaded quiet seconds", rx(row, r"times in (\d+) s\."), float(sum(r["quiet_window_s"] for r in K))),
            ("killed: kernel notice runs over 1 ms", rx(row, r"(\d+) of the \d+ kernel notice runs"), float(sum(1 for r in KK if r["act_to_takeover_ms"] > 1))),
            ("killed: kernel notice runs", rx(row, r"\d+ of the (\d+) kernel notice runs"), float(len(KK))),
            ("killed: slowest kernel notice ms", rx(row, r"the slowest ([\d.]+) ms"), max(r["act_to_takeover_ms"] for r in KK)),
            ("killed: H20 role swaps", rx(row, r"swapped roles (\d+) times"), float(sum(r["false_takeovers_quiet"] for r in hw_lruns(F_HW_LKILL, "H20")))),
            ("killed: H50 instant median ms", rx(row, r"cleared a median ([\d.]+) ms after inception"),
             med([r["fault_to_clearing_open_ms"] for r in hw_lruns(F_HW_LKILL, "H50", "I")])),
            ("killed: H50 extra against the kernel notice ms", rx(row, r"inception, ([\d.]+) ms later than with the kernel notice"),
             round(med([r["fault_to_clearing_open_ms"] for r in hw_lruns(F_HW_LKILL, "H50", "I")]) - med([r["fault_to_clearing_open_ms"] for r in hw_lruns(F_HW_LKILL, "K100", "I")]), 2)),
            ("killed: no load 50 ms cost ms", rx(row, r"the same 50 ms window cost ([\d.]+) ms"),
             round(med([r["fault_to_clearing_open_ms"] for r in hw_stakes(F_HW_STK50, "E")]) - med([r["fault_to_clearing_open_ms"] for r in hw_stakes(F_HW_STK20, "D")]), 2)),
            ("killed: no load spread low ms", rx(row, r"\(([\d.]+) to [\d.]+ ms with no load"), min(r["fault_to_clearing_open_ms"] for r in hw_stakes(F_HW_STK50, "E"))),
            ("killed: no load spread high ms", rx(row, r"\([\d.]+ to ([\d.]+) ms with no load"), max(r["fault_to_clearing_open_ms"] for r in hw_stakes(F_HW_STK50, "E"))),
            ("killed: loaded spread low ms", rx(row, r"no load, ([\d.]+) to [\d.]+ ms under load"), min(r["fault_to_clearing_open_ms"] for r in hw_lruns(F_HW_LKILL, "H50", "I"))),
            ("killed: loaded spread high ms", rx(row, r"no load, [\d.]+ to ([\d.]+) ms under load"), max(r["fault_to_clearing_open_ms"] for r in hw_lruns(F_HW_LKILL, "H50", "I")))]
    row = hw_row(r"A hung relay: replaced in \d+ ms, not 1 s")
    H = lambda c, f=None: hw_lruns(F_HW_LHANG, c, f)
    out += [("hang: K1000 runs with 2,000 dark", rx(row, r"went dark in (\d+) of"), float(sum(1 for r in H("K1000") if r["homes"]["dark"] == 2000))),
            ("hang: K1000 runs", rx(row, r"went dark in \d+ of (\d+) runs"), float(len(H("K1000")))),
            ("hang: K1000 timed Q1 ms", rx(row, r"Q1 open at ([\d.]+) ms on the timed"), med([r["fault_to_clearing_open_ms"] for r in H("K1000", "T")])),
            ("hang: K1000 instant Q1 ms", rx(row, r"([\d.]+) ms on the instant one"), med([r["fault_to_clearing_open_ms"] for r in H("K1000", "I")])),
            ("hang: K1000 cleared by Q1 every run (1 yes)", 1.0, 1.0 if all(r["clearing_breaker"] == "Q1" for r in H("K1000")) else 0.0),
            ("hang: K100 timed ms", rx(row, r"With 100 ms the timed fault cleared at ([\d.]+) ms"), med([r["fault_to_clearing_open_ms"] for r in H("K100", "T")])),
            ("hang: K100 instant ms", rx(row, r"the instant one a median ([\d.]+) ms"), med([r["fault_to_clearing_open_ms"] for r in H("K100", "I")])),
            ("hang: K100 extra against killed ms", rx(row, r"([\d.]+) ms later than for a killed relay"),
             round(med([r["fault_to_clearing_open_ms"] for r in H("K100", "I")]) - med([r["fault_to_clearing_open_ms"] for r in hw_lruns(F_HW_LKILL, "K100", "I")]), 2)),
            ("hang: K100 false takeovers", 0.0, float(sum(r["false_takeovers_quiet"] for r in H("K100")))),
            ("hang: H20 instant ms", rx(row, r"fastest on a hang \(([\d.]+) ms\)"), med([r["fault_to_clearing_open_ms"] for r in H("H20", "I")])),
            ("hang: H20 false takeovers", rx(row, r"took over falsely ([\d,]+) times in 200 s"), float(sum(r["false_takeovers_quiet"] for r in H("H20")))),
            ("hang: H50 instant ms", rx(row, r"with 50 ms, ([\d.]+) ms and"), med([r["fault_to_clearing_open_ms"] for r in H("H50", "I")])),
            ("shipped default with the kernel notice ms", rx(row, r"now defaults to (\d+) ms"), relay_default_hb_ms()),
            ("shipped default with -W0 ms", 20.0, float(re.search(r"#define HB_MS_NO_WATCH (\d+)", text(F_RELAY_C)).group(1)))]
    m = re.search(r"So the hang check beside the kernel notice now defaults to (\d+) ms \(a frozen relay then costs the instant fault ([\d.]+) ms\)", text(WHYQNX))
    if not m:
        raise Missing("Why QNX default sentence not found")
    out += [("Why QNX: default ms", float(m.group(1)), relay_default_hb_ms()),
            ("Why QNX: frozen relay extra ms", float(m.group(2)),
             round(med([r["fault_to_clearing_open_ms"] for r in H("K100", "I")]) - med([r["fault_to_clearing_open_ms"] for r in hw_lruns(F_HW_LKILL, "K100", "I")]), 2))]
    return out


def c_hw_load():
    row = hw_row(r"\d+ false takeovers against \d+, under load")
    runs = {r["config"]: r for r in jload(F_HW_LOAD)["runs"]}
    if not all(r["started"] and r["same_processes"] and r["seconds"] == 300 for r in runs.values()):
        raise Missing("a load run did not start or a relay restarted")
    t = text(WHYQNX)
    whyq = re.search(r"a 20 ms hang window took over falsely (\d+) times in (\d+) minutes, and a 50 ms one held but let an instant "
                     r"fault burn ([\d.]+) ms longer", t, re.S)
    if not whyq:
        raise Missing("Why QNX load sentence not found")
    return [("H20 false takeovers", rx(row, r"\*\*(\d+) false takeovers"), float(runs["H20"]["false_takeovers"])),
            ("K20 false takeovers, same as H20", rx(row, r"\*\*(\d+) false takeovers"), float(runs["K20"]["false_takeovers"])),
            ("stepdowns H20", rx(row, r"(\d+) stepdowns"), float(runs["H20"]["stepdowns"])),
            ("stepdowns K20", rx(row, r"(\d+) stepdowns"), float(runs["K20"]["stepdowns"])),
            ("both active at the end, any setting (0 no)", 0.0, float(any(r["both_active_at_end"] for r in runs.values()))),
            ("H50 false takeovers", rx(row, r"50 ms heartbeat window: (\d+)"), float(runs["H50"]["false_takeovers"])),
            ("K1000 false takeovers", rx(row, r"hang check at 1 s: (\d+)"), float(runs["K1000"]["false_takeovers"])),
            ("worst lag samples", rx(row, r"worst lag seen was (\d+) samples"), float(max(r["worst_lag_samples"] for r in runs.values()))),
            ("worst lag ms", rx(row, r"samples \(([\d.]+) ms\)"), max(r["worst_lag_samples"] for r in runs.values()) * 0.25),
            ("K1000 hang window from its arguments ms", 1000.0, float(re.search(r"-H \d+,(\d+)", runs["K1000"]["relay_args"]).group(1))),
            ("K20 then the default: no -H, no -W0 (1 yes)", 1.0, 1.0 if runs["K20"]["relay_args"] == "" else 0.0),
            ("Why QNX: 20 ms false takeovers", float(whyq.group(1)), float(runs["H20"]["false_takeovers"])),
            ("Why QNX: minutes", float(whyq.group(2)) * 60, float(runs["H20"]["seconds"])),
            ("Why QNX: extra instant fault ms", float(whyq.group(3)),
             round(med([r["fault_to_clearing_open_ms"] for r in hw_stakes(F_HW_STK50, "E")]) -
                   med([r["fault_to_clearing_open_ms"] for r in hw_stakes(F_HW_STK20, "D")]), 2)),
            ]


# ---------------------------------------------------------------- same hardware, Linux
LX = "evidence/linux/2026-12-13-graviton-ubuntu/"


def lx_row(label):
    """One row of the README's "Same hardware, Linux" table: the numbers in the QNX, stock and realtime cells."""
    sec = re.search(r"### Same hardware, Linux(.*?)\n#", text(README), re.S)
    if not sec:
        raise Missing("README section 'Same hardware, Linux' not found")
    m = re.search(r"^\| " + label + r" \|(.*)$", sec.group(1), re.M)
    if not m:
        raise Missing("Linux row '%s' not found in README" % label)
    cells = [c.strip() for c in m.group(1).split("|")][:3]
    return [[float(x.replace(",", "")) for x in re.findall(r"\d[\d,]*(?:\.\d+)?", c)] for c in cells]


def lx_cols(label, fn):
    """Compare each number of a row's QNX, stock and realtime cells with fn(column) -> list of numbers."""
    row = lx_row(label)
    out = []
    for col, claimed_nums in zip(("qnx", "stock", "rt"), row):
        rec = fn(col)
        if len(rec) != len(claimed_nums):
            raise Missing("row '%s', %s: %d numbers in the README, %d recomputed" % (label, col, len(claimed_nums), len(rec)))
        out += [("%s %s #%d" % (label, col, i + 1), c, r) for i, (c, r) in enumerate(zip(claimed_nums, rec))]
    return out


def lx_file(col, linux_name, qnx_file):
    return jload(qnx_file if col == "qnx" else LX + col + "/" + linux_name + ".json")


def c_linux_same_hw():
    def lat(name, qf, key, signed):
        def f(col):
            s = lx_file(col, name, qf)["summary"]
            if s["trips_timed"] != s["trips_asked"] or s["relay_sv_end"]["holds"] != 0:
                raise Missing("a latency run missed trips or held")
            if (s["relay_auth"].get("enabled", 0) == 1) != signed:
                raise Missing("signed and unsigned runs mixed up")
            return [s[key]["p50"], s[key]["max"]]
        return f

    def plant(col):
        p = lx_file(col, "5-scenarios", F_HW_SCEN)["end_state"]["plant_timing_emulated"]
        return [float(p["late_samples"]), float(p["samples"]), p["max_late_us"]]

    def stby(name, notice):
        def f(col):
            if col == "qnx" and notice != "kernel":
                return []
            d = lx_file(col, name, F_HW_STBY)
            sm = d["summary"]
            k = sm["kill_to_standby_goose_us_emulated"]
            return [k["median"], k["max"], float(sm["kill_pass"] + sm["baseline_pass"]), float(sm["kill_runs"] + sm["baseline_runs"])]
        return f

    def load(cfgs):
        def f(col):
            runs = {r["config"]: r for r in lx_file(col, "9-load", F_HW_LOAD)["runs"]}
            if not all(r["started"] and r["same_processes"] and r["seconds"] == 300 for r in runs.values()):
                raise Missing("a load run did not start or a relay restarted")
            return [float(runs[c]["false_takeovers"]) for c in cfgs]
        return f

    def cyc(col):
        if col == "qnx":
            return [float(json.load(open(ROOT / "evidence/hw/2026-12-14-plant-timer/Q1.json"))["max_us"])]
        m = re.search(r"Max:\s+(\d+)", text(LX + col + "/11-cyclictest.txt"))
        return [float(m.group(1))]

    out = []
    out += lx_cols(r"Relay, sample in to GOOSE out, unsigned", lat("1-latency-unsigned", F_HW_LATU, "sample_to_goose_us", False))
    out += lx_cols(r"Relay, sample in to GOOSE out, signed", lat("2-latency-signed", F_HW_LATS, "sample_to_goose_us", True))
    out += lx_cols(r"Breaker, GOOSE to mechanism reply, unsigned", lat("1-latency-unsigned", F_HW_LATU, "goose_to_plant_us", False))
    out += lx_cols(r"Trip end to end, unsigned", lat("1-latency-unsigned", F_HW_LATU, "total_us", False))
    out += lx_cols(r"Trip end to end, signed", lat("2-latency-signed", F_HW_LATS, "total_us", True))
    out += lx_cols(r"Plant samples over 250 µs late, scenario run", plant)
    out += lx_cols(r"Kill to the standby's first GOOSE, standard death notice \(Linux: pidfd and socket, default 8 MB thread stacks\)", stby("6-standby", "kernel"))
    out += lx_cols(r"Kill to the standby's first GOOSE, pidfd and socket, 256 KB thread stacks", stby("7-standby-256k", "stack"))
    out += lx_cols(r"Kill to the standby's first GOOSE, robust mutex", stby("8-standby-futex", "mutex"))
    out += lx_cols(r"False takeovers in 5 minutes under load, 20 ms and 1 s hang check", load(["H20", "K1000"]))
    out += lx_cols(r"Timer wake up, worst over 5 minutes \(cyclictest; QNX: gt-cyclic, same priority, CPU, interval and length\)", cyc)
    return out


def c_hw_landing():
    """The landing's hardware band, before and after panels, Why QNX line and FAQ, against the Graviton3 runs."""
    h = text(LANDING)

    def fig(case):
        m = re.search(r'<figure class="fd[^"]*" data-t="([\d.]+)" data-open="(q\d)" data-case="%s">(.*?)</figure>' % case, h, re.S)
        if not m:
            raise Missing("before and after panel %s not found in %s" % (case, LANDING))
        return m

    def shown(claim_text, value):
        """A shown number is the median rounded to the places it is written with."""
        places = len(claim_text.split(".")[1]) if "." in claim_text else 0
        return round(value, places)

    def need(pat, where=None):
        m = re.search(pat, h if where is None else where, re.S)
        if not m:
            raise Missing("landing text not found (pattern: %s)" % pat)
        return m

    out = []
    # before and after: case B and A from the 20 ms run, D from the 20 ms run, E from the 50 ms run
    for case, f, c, breaker in (("B", F_HW_STK20, "B", "q1"), ("A", F_HW_STK20, "A", "q2"),
                                ("H50L", F_HW_LKILL, "H50 I", "q2"), ("K100L", F_HW_LKILL, "K100 I", "q2")):
        rs = hw_stakes(f, c) if f != F_HW_LKILL else hw_lruns(f, *c.split())
        m = fig(case)
        body = m.group(3)
        median = med([r["fault_to_clearing_open_ms"] for r in rs])
        clock = re.search(r'class="fd-clock">([\d.]+)<', body).group(1)
        out.append(("panel %s time shown" % case, float(clock), shown(clock, median)))
        out.append(("panel %s bar length (data-t)" % case, float(m.group(1)), shown(m.group(1), median)))
        want = "Q1" if breaker == "q1" else "Q2"
        out.append(("panel %s breaker drawn open cleared every run (1 yes)" % case, 1.0,
                    1.0 if m.group(2) == breaker and all(r["clearing_breaker"] == want for r in rs) else 0.0))
        if f != F_HW_LKILL:
            out.append(("panel %s all runs as expected (1 yes)" % case, 1.0, 1.0 if all(r["as_expected"] for r in rs) else 0.0))
        else:
            out.append(("panel %s: 10 runs, each 1,000 homes dark (1 yes)" % case, 1.0,
                        1.0 if len(rs) == 10 and all(r["homes"]["dark"] == 1000 for r in rs) else 0.0))
        big = re.search(r'<p class="fd-big"><b>([\d,]+)</b> homes dark', body)
        if big:
            n = int(big.group(1).replace(",", ""))
            out.append(("panel %s homes dark %d, in every run" % (case, n), float(len(rs)),
                        float(sum(1 for r in rs if r["homes"]["dark"] == n))))
    load = {r["config"]: r for r in jload(F_HW_LOAD)["runs"]}
    H50, K100, H20 = hw_lruns(F_HW_LKILL, "H50", "I"), hw_lruns(F_HW_LKILL, "K100", "I"), hw_lruns(F_HW_LKILL, "H20")
    e = fig("H50L").group(3)
    m = need(r"A (\d+)&nbsp;ms heartbeat window took over by mistake (\d+) times in these runs\. A (\d+)&nbsp;ms window holds, but under this load the fault burns ([\d.]+)&nbsp;ms longer", e)
    out += [("panel H50L: short window ms", float(m.group(1)), lwin(F_HW_LKILL, "H20")),
            ("panel H50L: false takeovers at 20 ms in the same runs", float(m.group(2)), float(sum(r["false_takeovers_quiet"] for r in H20))),
            ("panel H50L: window of the panel's runs ms", float(m.group(3)), lwin(F_HW_LKILL, "H50")),
            ("panel H50L: 50 ms window holds (false takeovers in its runs)", 0.0, float(sum(r["false_takeovers_quiet"] for r in hw_lruns(F_HW_LKILL, "H50")))),
            ("panel H50L: extra ms against the kernel notice", float(m.group(4)),
             round(med([r["fault_to_clearing_open_ms"] for r in H50]) - med([r["fault_to_clearing_open_ms"] for r in K100]), 2))]
    d = fig("K100L").group(3)
    m = need(r"tells the standby in ([\d.]+)&nbsp;ms that the relay died\. Its hang check sits at (\d+)&nbsp;ms: (\d+) mistaken takeovers in the same runs", d)
    out += [("panel K100L: kill to takeover median ms", float(m.group(1)), med([r["act_to_takeover_ms"] for r in K100])),
            ("panel K100L: every takeover the kernel's death notice (1 yes)", 1.0,
             1.0 if all(r["takeover"]["reason"] == "peer_died" for r in K100) else 0.0),
            ("panel K100L: hang check ms", float(m.group(2)), lwin(F_HW_LKILL, "K100")),
            ("panel K100L: hang check is the shipped default", float(m.group(2)), relay_default_hb_ms()),
            ("panel K100L: false takeovers in its configuration's runs", float(m.group(3)),
             float(sum(r["false_takeovers_quiet"] for r in hw_lruns(F_HW_LKILL, "K100"))))]
    m = need(r"the 100&nbsp;ms hang check replaces it, and the instant fault then cleared at ([\d.]+)&nbsp;ms; with a 1&nbsp;s hang check the whole line went dark")
    out += [("note: hung relay, instant fault, 100 ms hang check ms", float(m.group(1)),
             med([r["fault_to_clearing_open_ms"] for r in hw_lruns(F_HW_LHANG, "K100", "I")])),
            ("note: 1 s hang check on a hang, 2,000 homes dark in every run (1 yes)", 1.0,
             1.0 if all(r["homes"]["dark"] == 2000 for r in hw_lruns(F_HW_LHANG, "K1000")) else 0.0)]
    m = need(r"Homes are illustrative: ([\d,]+) for each half of the model line\. Each time is the median of (\d+) runs")
    allr = [r for c in "ABCDE" for r in hw_stakes(F_HW_STK20, c)] + [r for c in "CE" for r in hw_stakes(F_HW_STK50, c)]
    halves = {r["homes"]["before_q2"] for r in allr} | {r["homes"]["beyond_q2"] for r in allr}
    out += [("homes per half of the line", float(m.group(1).replace(",", "")), float(halves.pop()) if len(halves) == 1 else -1.0),
            ("runs per panel", float(m.group(2)), float(min(len(hw_stakes(F_HW_STK20, c)) for c in "AB") if len(H50) == len(K100) == 10 else -1))]
    A = hw_stakes(F_HW_STK20, "A")
    # hardware band
    sg = jload(F_HW_LATS)["summary"]
    sb = jload(F_HW_STBY)["summary"]
    sc = jload(F_HW_SCEN)
    runs = hw_timed()
    m = need(r"<b>([\d.]+) µs</b><span>A signed trip, from the sample to the breaker\. Median of (\d+)\. Worst ([\d.]+) µs\. The whole path, on one machine, used ([\d.]+)% of the 3&nbsp;ms the standard gives the network alone")
    out += [("band: signed trip median us", float(m.group(1)), sg["total_us"]["p50"]),
            ("band: trips", float(m.group(2)), float(sg["trips_timed"])),
            ("band: worst us", float(m.group(3)), sg["total_us"]["max"]),
            ("band: share of 3 ms, %", float(m.group(4)), round(sg["total_us"]["max"] / 30.0, 1))]
    m = need(r"<b>([\d.]+) µs</b><span>From killing the relay to the standby's first trip message\. Median of (\d+) kills")
    out += [("band: kill to standby GOOSE median us", float(m.group(1)), sb["kill_to_standby_goose_us_emulated"]["median"]),
            ("band: kills", float(m.group(2)), float(sb["kill_runs"]))]
    m = need(r"<b>([\d.]+) ms</b><span>The timed trip, in (\d+) of (\d+) runs\. No holds")
    t = float(m.group(1))
    out += [("band: timed runs at that time with no hold", float(m.group(2)), float(sum(1 for r in runs if r["operate_ms"] == t and r["held_ms"] == 0))),
            ("band: timed runs", float(m.group(3)), float(len(runs)))]
    m = need(r"<b>0 lost</b><span>The plant sent ([\d,]+) samples and skipped (\d+)\. The relay, started after it, counted ([\d,]+) and lost (\d+)\.")
    pl, sv = sc["end_state"]["plant_timing_emulated"], sc["end_state"]["relay_sv"]
    out += [("band: samples sent", float(m.group(1).replace(",", "")), float(pl["samples"])),
            ("band: plant skipped", float(m.group(2)), float(pl["skipped"])),
            ("band: samples the relay counted", float(m.group(3).replace(",", "")), float(sv["frames"])),
            ("band: relay lost", float(m.group(4)), float(sv["lost"]))]
    # FAQ
    m = need(r"The timed trip lands at ([\d.]+) ms under QEMU and on Graviton3 alike.*?On Graviton3 the whole signed path from sample to breaker took ([\d.]+) µs median\. The kernel told the standby a relay died in ([\d.]+) ms")
    out += [("FAQ: timed trip on Graviton3 ms, every run", float(m.group(1)), float(runs[0]["operate_ms"]) if len({r["operate_ms"] for r in runs}) == 1 else -1.0),
            ("FAQ: same under QEMU once holds are taken out (1 yes)", 1.0,
             1.0 if claimed(README, r"all 20 of 20 match ([\d.]+) ms") == float(m.group(1)) else 0.0),
            ("FAQ: signed path median us", float(m.group(2)), sg["total_us"]["p50"]),
            ("FAQ: kernel notice ms", float(m.group(3)), med([r["kill_to_takeover_ms_emulated"] for r in A]))]
    return out


F_HW_PORT = HW + "07-port-matrix.json"


def c_hw_port():
    row = hw_row(r"\d+ of \d+ libiec61850 examples on aarch64")
    a = jload(F_HW_PORT)
    x = jload(F_PORT_SIX)["builds"]["full"]
    fa = sorted(r["example"] for r in a["results"] if not r["pass"])
    fx = sorted(r["example"] for r in x["results"] if not r["pass"])
    extra = [e for e in fa if e not in fx]
    return [("examples passing on aarch64", rx(row, r"\*\*(\d+) of"), float(a["examples_pass"])),
            ("examples built", rx(row, r"\*\*\d+ of (\d+)"), float(a["examples_built"])),
            ("x86_64 count for comparison", rx(row, r"\((\d+) of \d+ there with the same six\)"), float(x["examples_pass"])),
            ("every x86_64 failure also fails here (1 yes)", 1.0, 1.0 if all(e in fa for e in fx) else 0.0),
            ("failures beyond x86_64 (the word in the row)",
             {"one": 1.0, "two": 2.0, "three": 3.0, "four": 4.0}[re.search(r"(\w+) more fail here", row).group(1)], float(len(extra))),
            ("those are the TLS pair and the log server (1 yes)", 1.0,
             1.0 if extra == ["server_example_logging", "tls_client_example", "tls_server_example"] else 0.0),
            ("all three pass in the clock set rerun (1 yes)", 1.0,
             1.0 if all(r["pass"] for r in jload(HW + "07b-port-clock-set.json")["results"] if r["example"] in extra) else 0.0),
            ("clock set run: examples with rules", rx(row, r"covered (\d+) of the 47"),
             float(sum(1 for r in jload(HW + "07b-port-clock-set.json")["results"] if r["rules"] > 0))),
            ("clock set run: all of those passed", rx(row, r"all (\d+) passed"), float(jload(HW + "07b-port-clock-set.json")["examples_pass"])),
            ("clock set run: rules held", rx(row, r"(\d+) of \d+ rules\. The five"), float(jload(HW + "07b-port-clock-set.json")["rules_held"])),
            ("clock set run: rules", rx(row, r"\d+ of (\d+) rules\. The five"), float(jload(HW + "07b-port-clock-set.json")["rules"])),
            ("skipped ones = x86_64 failures plus the R-GOOSE publisher, which passed in the full run (1 yes)", 1.0,
             1.0 if sorted(r["example"] for r in jload(HW + "07b-port-clock-set.json")["results"] if r["rules"] == 0)
             == sorted(fx + ["r_goose_publisher_example"]) and "r_goose_publisher_example" not in fa else 0.0),
            ]



# ------------------------------------------------- death notices, Linux race, Why QNX five points, judges block
def section(doc, start, end):
    t = text(doc)
    i = t.find(start)
    if i < 0:
        raise Missing("section '%s' not found in %s" % (start, doc))
    j = t.find(end, i + len(start))
    return t[i:j if j > 0 else len(t)]


def lx_kill_runs(col, name):
    return [r for r in jload(LX + col + "/" + name + ".json")["runs"] if r.get("kill")]


def hb_first(col):
    """Linux kills in run 6 where the heartbeat fired before the standard notice (takeover reason peer_silent)."""
    return float(sum(1 for r in lx_kill_runs(col, "6-standby") if r["failover"]["reason"] == "peer_silent"))


def lx_all_kill_operate():
    ops = {r["operate_ms"] for col in ("stock", "rt") for n in ("6-standby", "7-standby-256k", "8-standby-futex")
           for r in lx_kill_runs(col, n)}
    return ops.pop() if len(ops) == 1 else -1.0


def lx_med_ms(col, name, places):
    return round(jload(LX + col + "/" + name + ".json")["summary"]["kill_to_standby_goose_us_emulated"]["median"] / 1000.0, places)


def attack_rows():
    t = text(F_ATTACK).splitlines()
    start = next(i for i, l in enumerate(t) if "as the panel" in l and l.startswith("---"))
    rows = []
    for l in t[start + 1:]:
        m = re.match(r"(S\d\.\d)\s+\|[^|]*\|\s*(DENIED|ALLOWED)\s*\|[^|]*\|\s*([^|]*)", l)
        if m:
            rows.append((m.group(1), m.group(2), m.group(3).strip()))
        if re.match(r"\d+ denied, \d+ allowed", l):
            break
    den = [r for r in rows if r[1] == "DENIED"]
    return {"kernel": sum(1 for r in den if r[2].startswith("kernel") and "scheduler" not in r[2]),
            "own": sum(1 for r in den if re.match(r"resource manager \(gt-", r[2])),
            "system": sum(1 for r in den if r[2].startswith("resource manager") and not re.match(r"resource manager \(gt-", r[2])),
            "sched": sum(1 for r in den if "scheduler" in r[2]), "denied": len(den)}


def c_death_notice_labels():
    """Each death notice figure, named by its run: 0.06 ms run 4 detect, 0.05 ms run 5, 0.04 ms run 13; the Linux race."""
    det = round(jload(F_HW_STBY)["summary"]["kill_to_detect_us_emulated"]["median"] / 1000.0, 2)
    goose = jload(F_HW_STBY)["summary"]["kill_to_standby_goose_us_emulated"]["median"]
    A = hw_stakes(F_HW_STK20, "A")
    K = hw_lruns(F_HW_LKILL, "K100")
    note = text(WHYQNX)
    m = re.search(r"0\.06 ms is kill to detect in the standby test with no load \(run 4\); 0\.05 ms is kill to takeover in the feeder runs "
                  r"with no load \(run 5\); 0\.04 ms is kill to takeover in the feeder runs under CPU load \(run 13\)", note)
    if not m:
        raise Missing("death notice key not found in %s" % WHYQNX)
    sec = section(README, "Linux did some things better", "\n")
    g = lambda p: rx(sec, p)
    return [("note: run 4 kill to detect median ms", 0.06, det), ("note: run 5 kill to takeover median ms", 0.05, med([r["kill_to_takeover_ms_emulated"] for r in A])),
            ("note: run 13 K100 kill to takeover median ms", 0.04, med([r["act_to_takeover_ms"] for r in K])),
            ("README Linux: QNX run 4 detect ms", g(r"partner was dead a median ([\d.]+) ms after the kill"), det),
            ("README Linux: QNX run 4 first GOOSE us", g(r"first GOOSE left ([\d.]+) µs after it"), goose),
            ("README Linux: stock first GOOSE ms, 8 MB stacks", g(r"first GOOSE left about ([\d.]+) ms after the kill"), lx_med_ms("stock", "6-standby", 1)),
            ("README Linux: heartbeat first, stock", g(r"fired first in (\d+) of \d+ kills on the stock kernel"), hb_first("stock")),
            ("README Linux: kills, stock", g(r"fired first in \d+ of (\d+) kills on the stock"), float(len(lx_kill_runs("stock", "6-standby")))),
            ("README Linux: heartbeat first, RT", g(r"\((\d+) of \d+ on PREEMPT_RT\)"), hb_first("rt")),
            ("README Linux: trip in every Linux kill run ms", g(r"trip still landed at ([\d.]+) ms in every Linux kill run"), lx_all_kill_operate()),
            ("README Linux: 256 KB stacks median ms", g(r"about ([\d.]+) ms median on the stock kernel"), lx_med_ms("stock", "7-standby-256k", 1)),
            ("README Linux: robust mutex us", g(r"brings Linux to ([\d.]+) µs"), jload(LX + "stock/8-standby-futex.json")["summary"]["kill_to_standby_goose_us_emulated"]["median"])]


def c_readme_whyqnx():
    """The README's five Why QNX points and the Linux line, against the Graviton3, Linux and attack evidence."""
    sec = section(README, "## Why QNX, and what is not QNX", "## QNX evidence")
    g = lambda p: rx(sec, p)
    A = hw_stakes(F_HW_STK20, "A")
    K = hw_lruns(F_HW_LKILL, "K100")
    load = {r["config"]: r for r in jload(F_HW_LOAD)["runs"]}
    un = jload(F_HW_LATU)["summary"]
    lun = jload(LX + "stock/1-latency-unsigned.json")["summary"]
    ar = attack_rows()
    pl = jload(F_HW_SCEN)["end_state"]["plant_timing_emulated"]
    lpl = jload(LX + "stock/5-scenarios.json")["end_state"]["plant_timing_emulated"]
    return [("1: no load median ms", g(r"Median kill to takeover: ([\d.]+) ms with no load \(run 5\)"), med([r["kill_to_takeover_ms_emulated"] for r in A])),
            ("1: under load median ms", g(r"([\d.]+) ms under CPU load \(run 13\)"), med([r["act_to_takeover_ms"] for r in K])),
            ("1: both under a tenth of a ms (1 yes)", 1.0, 1.0 if max(med([r["kill_to_takeover_ms_emulated"] for r in A]), med([r["act_to_takeover_ms"] for r in K])) < 0.1 else 0.0),
            ("1: hang check ms, shipped default", g(r"can sit at (\d+) ms: 0 mistaken"), relay_default_hb_ms()),
            ("1: mistaken takeovers with it under load (run 13)", 0.0, float(sum(r["false_takeovers_quiet"] for r in K))),
            ("1: 20 ms heartbeat, run 10", g(r"by mistake (\d+) times in 5 minutes \(run 10\)"), float(load["H20"]["false_takeovers"])),
            ("1: 20 ms heartbeat, run 13", g(r"and (\d+) times in 200 s \(run 13\)"), float(sum(r["false_takeovers_quiet"] for r in hw_lruns(F_HW_LKILL, "H20")))),
            ("1: Linux standard notice ms", g(r"came about ([\d.]+) ms after the kill\. Linux needs"), lx_med_ms("stock", "6-standby", 1)),
            ("1: robust mutex us", g(r"to match QNX \(([\d.]+) µs\)"), jload(LX + "stock/8-standby-futex.json")["summary"]["kill_to_standby_goose_us_emulated"]["median"]),
            ("2: QNX trip unsigned us", g(r"([\d.]+) µs median against [\d.]+ µs on stock Ubuntu"), un["total_us"]["p50"]),
            ("2: Linux trip unsigned us", g(r"against ([\d.]+) µs on stock Ubuntu"), lun["total_us"]["p50"]),
            ("2: QNX message pass us", g(r"one QNX message pass \(([\d.]+) µs"), un["goose_to_plant_us"]["p50"]),
            ("2: Linux socket round trip us", g(r"against a ([\d.]+) µs Linux socket"), lun["goose_to_plant_us"]["p50"]),
            ("3: attacks refused", g(r"(\d+) of \d+ attacks from a taken over panel"), float(ar["denied"])),
            ("3: by the kernel", g(r"(\d+) were the kernel enforcing"), float(ar["kernel"])),
            ("3: by GridTrip's resource managers", g(r"(\d+) were GridTrip's own resource managers"), float(ar["own"])),
            ("3: by system resource managers", g(r"(\d+) were system resource managers"), float(ar["system"])),
            ("3: scheduling outcome", g(r"and (\d+) is a scheduling outcome"), float(ar["sched"])),
            ("Linux line: relay math us, Linux", g(r"faster \(([\d.]+) against [\d.]+ µs\)"), lun["sample_to_goose_us"]["p50"]),
            ("Linux line: relay math us, QNX", g(r"faster \([\d.]+ against ([\d.]+) µs\)"), un["sample_to_goose_us"]["p50"]),
            ("Linux line: Linux late samples", g(r"\((\d+) samples over 250 µs late"), float(lpl["late_samples"])),
            ("Linux line: QNX late samples", g(r"against (\d+) on QNX\)"), float(pl["late_samples"]))]


def c_judges_block():
    sec = section(README, "### For judges: one screen", "\n## ")
    g = lambda p: rx(sec, p)
    d = jload(F_PORT)
    sg, sb = jload(F_HW_LATS)["summary"], jload(F_HW_STBY)["summary"]
    ops = {r.get("operate_ms") for r in jload(F_HW_STBY)["runs"] if r.get("kill")}
    load = {r["config"]: r for r in jload(F_HW_LOAD)["runs"]}
    return [("patches", g(r"(\d+) patches"), float(len(list((ROOT / "port/patches").glob("*.patch"))))),
            ("examples passing", g(r"\*\*(\d+) of \d+\*\* upstream"), float(d["builds"]["full"]["examples_pass"])),
            ("examples", g(r"\*\*\d+ of (\d+)\*\* upstream"), float(d["builds"]["full"]["examples_built"])),
            ("interop pairs", g(r"(\d+) of \d+ Linux client"), float(d["interop"]["pairs_pass"])),
            ("signed trip us", g(r"breaker in ([\d.]+) µs median"), sg["total_us"]["p50"]),
            ("kills", g(r"mid fault (\d+) times"), float(sb["kill_runs"])),
            ("standby GOOSE us", g(r"first GOOSE ([\d.]+) µs later"), sb["kill_to_standby_goose_us_emulated"]["median"]),
            ("trip ms every kill", g(r"the trip at ([\d.]+) ms every time"), ops.pop() if len(ops) == 1 else -1.0),
            ("kernel notice under load, 1 s hang check, false takeovers", 0.0, float(load["K1000"]["false_takeovers"])),
            ("20 ms heartbeat false takeovers", g(r"against (\d+) with a 20 ms heartbeat"), float(load["H20"]["false_takeovers"])),
            ("death known median ms, no load", g(r"known a median ([\d.]+) ms after the kill \(no load\)"), med([r["kill_to_takeover_ms_emulated"] for r in hw_stakes(F_HW_STK20, "A")])),
            ("trip to breaker QNX us", g(r"same machine: ([\d.]+) µs against"), jload(F_HW_LATU)["summary"]["total_us"]["p50"]),
            ("trip to breaker Linux us", g(r"against ([\d.]+) µs on Linux"), jload(LX + "stock/1-latency-unsigned.json")["summary"]["total_us"]["p50"]),
            ("attacks refused", g(r"(\d+) of \d+ attacks refused"), float(attack_rows()["denied"]))]


def c_landing_new():
    """The landing's labelled 50 ms costs, the Linux race in Why QNX, the attack breakdown and the FAQ comparison."""
    h = text(LANDING)
    g = lambda p: claimed(LANDING, p)
    D, E50 = hw_stakes(F_HW_STK20, "D"), hw_stakes(F_HW_STK50, "E")
    H50, K100 = hw_lruns(F_HW_LKILL, "H50", "I"), hw_lruns(F_HW_LKILL, "K100", "I")
    ar = attack_rows()
    un, lun = jload(F_HW_LATU)["summary"], jload(LX + "stock/1-latency-unsigned.json")["summary"]
    return [("ba note: no load 50 ms cost ms", g(r"With no load the same 50&nbsp;ms window cost ([\d.]+)&nbsp;ms"),
             round(med([r["fault_to_clearing_open_ms"] for r in E50]) - med([r["fault_to_clearing_open_ms"] for r in D]), 2)),
            ("ba note: both took over about 50 ms (1 yes)", 1.0,
             1.0 if abs(med([r["kill_to_takeover_ms_emulated"] for r in E50]) - 50) < 1 and abs(med([r["act_to_takeover_ms"] for r in H50]) - 50) < 1 else 0.0),
            ("Why QNX: no load median ms", g(r"a median ([\d.]+) ms after the kill with no load"), med([r["kill_to_takeover_ms_emulated"] for r in hw_stakes(F_HW_STK20, "A")])),
            ("Why QNX: under load median ms", g(r"with no load, ([\d.]+) ms under CPU load"), med([r["act_to_takeover_ms"] for r in hw_lruns(F_HW_LKILL, "K100")])),
            ("Why QNX: hang check ms", g(r"can sit at (\d+) ms: 0 mistaken"), relay_default_hb_ms()),
            ("Why QNX: 20 ms heartbeat mistakes", g(r"took over by mistake (\d+) times in 5 minutes"), float({r["config"]: r for r in jload(F_HW_LOAD)["runs"]}["H20"]["false_takeovers"])),
            ("Why QNX: Linux notice ms", g(r"standard death notice came about ([\d.]+) ms after the kill"), lx_med_ms("stock", "6-standby", 1)),
            ("Why QNX: heartbeat first, stock", g(r"fired first in (\d+) of \d+ kills on the stock kernel"), hb_first("stock")),
            ("Why QNX: heartbeat first, RT", g(r"\((\d+) of \d+ on PREEMPT_RT\)"), hb_first("rt")),
            ("Why QNX: trip in every Linux kill run ms", g(r"trip still landed at ([\d.]+) ms in every Linux kill run"), lx_all_kill_operate()),
            ("Why QNX: trip to breaker QNX us", g(r"<span>([\d.]+) µs against [\d.]+ µs on Linux, same machine"), un["total_us"]["p50"]),
            ("Why QNX: trip to breaker Linux us", g(r"against ([\d.]+) µs on Linux, same machine"), lun["total_us"]["p50"]),
            ("Why QNX: by the kernel", g(r"refused\. (\d+) by the kernel"), float(ar["kernel"])),
            ("Why QNX: by GridTrip's resource managers", g(r"(\d+) by GridTrip&rsquo;s own resource managers"), float(ar["own"])),
            ("Why QNX: by system resource managers", g(r"(\d+) by system resource managers"), float(ar["system"])),
            ("Why QNX: scheduling outcome", g(r"and (\d+) is a scheduling outcome"), float(ar["sched"])),
            ("Linux line: relay math Linux us", g(r"math faster \(([\d.]+) against"), lun["sample_to_goose_us"]["p50"]),
            ("Linux line: relay math QNX us", g(r"math faster \([\d.]+ against ([\d.]+) µs\)"), un["sample_to_goose_us"]["p50"]),
            ("FAQ: relay math Linux us", g(r"faster, ([\d.]+) µs against [\d.]+ µs, and its test plant"), lun["sample_to_goose_us"]["p50"]),
            ("FAQ: relay math QNX us", g(r"faster, [\d.]+ µs against ([\d.]+) µs, and its test plant"), un["sample_to_goose_us"]["p50"]),
            ("FAQ: trip to breaker QNX us", g(r"breaker faster, ([\d.]+) µs against"), un["total_us"]["p50"]),
            ("FAQ: trip to breaker Linux us", g(r"breaker faster, [\d.]+ µs against ([\d.]+) µs"), lun["total_us"]["p50"]),
            ("FAQ: QNX standby first GOOSE us, no load", g(r"first trip message left in ([\d.]+) µs"), jload(F_HW_STBY)["summary"]["kill_to_standby_goose_us_emulated"]["median"]),
            ("FAQ: Linux first GOOSE ms, 8 MB stacks", g(r"it left about ([\d.]+) ms after the kill"), lx_med_ms("stock", "6-standby", 1))]

def main():
    claim("standby: killed runs operate 403.75 ms, 10 of 10", F_STANDBY, c_standby_kill)
    claim("standby: the 10 no kill runs operate at the same time", F_STANDBY, c_standby_baseline)
    claim("standby: kill to first GOOSE, median and worst (emulated)", F_STANDBY, c_standby_median)
    claim("standby: the one no kill run where the standby took over unasked", F_STANDBY, c_standby_unasked)
    claim("coordination: R2 operate time range (live and recorded)", F_COORD + " and " + F_SESSION, c_r2_operate)
    claim("coordination: R1 backs up R2 by this margin range", F_COORD + " and " + F_SESSION, c_r1_operate)
    claim("coordination: R1 backup trip, recording and live run labelled", F_COORD + " and " + F_SESSION, c_r1_backup)
    claim("coordination: live margin field equals R1 minus R2", F_COORD, c_live_margin_field)
    claim("coordination: minimum margin across both", F_COORD + " and " + F_SESSION, c_min_margin)
    claim("coordination: 0.3 s requirement is cleared", F_COORD, c_requirement)
    claim("coordination: offline cases 285 of 285", F_CSUITE, c_csuite)
    claim("stakes: homes dark with and without the standby (Measured row)", F_STAKES, c_stakes_row)
    claim("stakes: What it saves table, five cases", F_STAKES, c_stakes_table)
    claim("stakes: kill to takeover per case, and the README Why QNX numbers", F_STAKES, c_stakes_takeover)
    claim("GOOSE auth: 15 frames refused, breaker stayed closed", F_AUTH, c_auth)
    claim("attacks: panel 23 of 24 denied, the one allowed", F_ATTACK, c_attacks)
    claim("51 timed runs: 20 of 20 at 403.75 ms minus held, 15 exact", F_HOLD1 + " and " + F_HOLD2, c_timed)
    claim("live runs: 6.0 and 10.25 ms instant, 160.25 ms breaker failure, 27 of 27", ", ".join(F_LIVE5), c_live_instant)
    claim("Linux host: same faults within one sample of QNX", F_LINUX + " and " + F_HOLD2, c_linux)
    claim("scenario suite: 194 of 207, 0 wrong", F_HOST, c_suite)
    claim("unit tests: 1,482 checks", F_HOST, c_checks)
    claim("MMS: a standard IEC 61850 client browsed the relay and got the trip report", F_MMS, c_mms)
    claim("port: libiec61850 examples passing on QNX, and the interop pairs", F_PORT, c_port)
    claim("port: the landing's port section", F_PORT + " and port/", c_port_landing)
    claim("port: build steps and example programs, both architectures", F_PBUILD, c_port_build)
    claim("Graviton3: trip end to end, signed and unsigned, against TT6", F_HW_LATS + " and " + F_HW_LATU, c_hw_latency)
    claim("Graviton3: hot standby, kill to first GOOSE, 20 of 20", F_HW_STBY, c_hw_standby)
    claim("Graviton3: scenarios, 51 repeats, plant with its defaults", F_HW_SCEN, c_hw_scenarios)
    claim("Graviton3: stakes with a 20 ms heartbeat window, quiet baseline", F_HW_STK20, c_hw_stakes)
    claim("Graviton3: coordination and grading margin", F_HW_COORD, c_hw_coord)
    claim("Graviton3: Why QNX, kernel notice against a 20 ms heartbeat", F_HW_STK20, c_hw_whyqnx)
    claim("Graviton3: 50 ms heartbeat window, instant fault duration and I squared t", F_HW_STK20 + " and " + F_HW_STK50, c_hw_hb50)
    claim("Graviton3: unit tests and the scenario suite on the target", F_HW_UNIT, c_hw_unit)
    claim("Graviton3: MMS through an ssh tunnel", F_HW_MMS, c_hw_mms)
    claim("Graviton3: port coverage on aarch64", F_HW_PORT + " and " + F_PORT_SIX, c_hw_port)
    claim("Graviton3: false takeovers under load, heartbeat windows and the kernel notice", F_HW_LOAD, c_hw_load)
    claim("Graviton3: killed and hung under load, load placement, and the shipped hang check default", F_HW_LKILL, c_hw_underload)
    claim("Same hardware, Linux: QNX against Ubuntu stock and PREEMPT_RT", LX, c_linux_same_hw)
    claim("Graviton3: landing hardware band, before and after, Why QNX and FAQ", HW, c_hw_landing)
    claim("Death notice figures named by run, and the Linux detector race", F_HW_STBY + ", " + F_HW_STK20 + ", " + F_HW_LKILL + " and " + LX, c_death_notice_labels)
    claim("README Why QNX: the five points and what Linux did better", HW + ", " + LX + " and " + F_ATTACK, c_readme_whyqnx)
    claim("README: the one screen block for judges", F_PORT + ", " + HW + " and " + LX, c_judges_block)
    claim("Landing: 50 ms costs by condition, Why QNX points, FAQ comparison", HW + ", " + LX + " and " + F_ATTACK, c_landing_new)
    bad = RESULTS.count(False)
    print("\n%d claims checked, %d ok, %d mismatch" % (len(RESULTS), RESULTS.count(True), bad))
    if bad:
        print("A mismatch means the README or landing states a number the data does not support. The data is not edited.")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
