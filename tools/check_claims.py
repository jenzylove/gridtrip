#!/usr/bin/env python3
"""Don't trust us, check it.

Reads the committed evidence files, recomputes every headline number that
README.md ("Measured, not guessed") and the landing proof strip state, and
prints one line per claim:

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
F_HOST = "evidence/host/2026-12-12-host-tests.txt"
F_CSUITE = "evidence/host/2026-12-12-coordination.jsonl"
F_MMS = LIVE + "2026-12-13-mms.json"
README = "README.md"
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
    return [("median kill to first GOOSE ms", claimed(README, r"median ([\d.]+) ms from the kill"),
             round(statistics.median(ms), 1))]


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
    return [("R2 fastest operate ms", claimed(README, r"\(([\d.]+) to [\d.]+ ms across live runs\)"), min(allr2)),
            ("R2 slowest operate ms", claimed(README, r"\([\d.]+ to ([\d.]+) ms across live runs\)"), max(allr2))]


def c_r1_operate():
    return [("margin low ms (R1 minus R2)", claimed(README, r"backs up ([\d.]+) to [\d.]+ ms later"), min(margins())),
            ("margin high ms (R1 minus R2)", claimed(README, r"backs up [\d.]+ to ([\d.]+) ms later"), max(margins()))]


def c_live_margin_field():
    r1, r2, _, mfield = coord_live()
    return [("live margin, file field vs R1 minus R2", mfield, r1 - r2)]


def c_min_margin():
    return [("min margin ms (README)", claimed(README, r"At least ([\d.]+) ms grading margin"), min(margins())),
            ("min margin ms (landing)", claimed(LANDING, r'<b>([\d.]+) ms</b><span>The backup relay waits at least'), min(margins()))]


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
    frames = 0
    for l in refused_lines:
        m = re.search(r"breaker counters moved: (\{.*\})", l)
        d = eval_dict(m.group(1))
        frames += sum(v for k, v in d.items() if k != "accepted")
    stayed = sum(1 for l in refused_lines if "breaker stayed closed" in l)
    attacks = len([l for l in body.splitlines() if re.match(r"A\d\s", l)])
    worked = 1.0 if re.search(r"real fault.*WORKED", body) else 0.0
    n = claimed(README, r"(\d+) of \d+ forged frames refused")
    return [("frames refused (sum of refusal counters)", n, frames),
            ("frames sent", claimed(README, r"\d+ of (\d+) forged frames refused"), frames),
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
    want = claimed(README, r"The relay timed ([\d.]+) ms every time")
    timed_ok = sum(1 for r in runs if abs(r["operate_minus_held_ms"] - want) < 1e-9)
    exact = sum(1 for r in runs if abs(r["operate_ms"] - want) < 1e-9 and r["held_ms"] == 0)
    return [("runs timed at %s ms (operate minus held)" % num(want), claimed(README, r"timed in (\d+) of \d+ runs"), timed_ok),
            ("runs in total", claimed(README, r"timed in \d+ of (\d+) runs"), len(runs)),
            ("runs tripping at exactly that time, no hold", claimed(README, r"(\d+) of \d+ tripped at exactly"), exact),
            ("latest trip ms", claimed(README, r"later, up to ([\d.]+) ms"), max(r["operate_ms"] for r in runs))]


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
             claimed(README, r"took over in a median ([\d.]+) ms \(emulated\)"), med([r["kill_to_takeover_ms_emulated"] for r in a])),
            ("kernel standby: median fault to Q2 open", claimed(README, r"opened Q2 at a median ([\d.]+) ms"),
             med([r["fault_to_clearing_open_ms"] for r in a])),
            ("no standby: median fault to Q1 open", claimed(README, r"backed up at a median ([\d.]+) ms"),
             med([r["fault_to_clearing_open_ms"] for r in b])),
            ("heartbeat only: median kill to takeover (emulated)", claimed(README, r"needed a median ([\d.]+) ms to notice"),
             med([r["kill_to_takeover_ms_emulated"] for r in c])),
            ("kernel standby: homes dark in every run", claimed(README, r"the ([\d,]+) homes beyond Q2 went dark"),
             float(max(r["homes"]["dark"] for r in a))),
            ("no standby: homes dark in every run", claimed(README, r"all ([\d,]+) homes went dark"),
             float(min(r["homes"]["dark"] for r in b)))]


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


def c_stakes_landing():
    """The landing's before and after panels and the Why QNX line, against the same runs."""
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

    def dark_all(rs, n):
        return float(sum(1 for r in rs if r["homes"]["dark"] == n))

    out = []
    for case, breaker in (("B", "q1"), ("A", "q2"), ("E", "q2"), ("D", "q2")):
        rs = stakes_case(case)
        m = fig(case)
        body = m.group(3)
        median = med([r["fault_to_clearing_open_ms"] for r in rs])
        clock = re.search(r'class="fd-clock">([\d.]+)<', body).group(1)
        out.append(("panel %s time shown" % case, float(clock), shown(clock, median)))
        out.append(("panel %s bar length (data-t)" % case, float(m.group(1)), median))
        cleared = {r["clearing_breaker"] for r in rs}
        want = "Q1" if breaker == "q1" else "Q2"
        out.append(("panel %s breaker drawn open is the one that cleared most runs (1 yes)" % case, 1.0,
                    1.0 if sum(1 for r in rs if r["clearing_breaker"] == want) * 2 > len(rs) else 0.0))
        big = re.search(r'<p class="fd-big"><b>([\d,]+)</b> homes dark', body)
        if big:
            n = int(big.group(1).replace(",", ""))
            out.append(("panel %s homes dark %d, in every run" % (case, n), float(len(rs)), dark_all(rs, n)))
    e = stakes_case("E")
    m = re.search(r"In (\d+) of (\d+) runs the substation relay tripped too, and ([\d,]+) homes went dark", fig("E").group(3))
    out.append(("panel E runs where R1 tripped too", float(m.group(1)), float(sum(1 for r in e if "R1" in r["trips"]))))
    out.append(("panel E runs", float(m.group(2)), float(len(e))))
    out.append(("panel E homes dark in that run", float(m.group(3).replace(",", "")),
                float(max(r["homes"]["dark"] for r in e if "R1" in r["trips"]))))
    d = stakes_case("D")
    m = re.search(r"([\d,]+) homes dark in (\d+) of (\d+) runs", fig("D").group(3))
    n = int(m.group(1).replace(",", ""))
    out.append(("panel D homes dark %d, runs" % n, float(m.group(2)), dark_all(d, n)))
    out.append(("panel D runs", float(m.group(3)), float(len(d))))
    m = re.search(r"the power was cut at (\d+) ms\. On heartbeats only, as you would build it without QNX message passing, it took (\d+) ms", h)
    if not m:
        raise Missing("Why QNX line not found in %s" % LANDING)
    out.append(("Why QNX: kernel notice ms", float(m.group(1)), shown(m.group(1), med([r["fault_to_clearing_open_ms"] for r in d]))))
    out.append(("Why QNX: heartbeats only ms", float(m.group(2)), shown(m.group(2), med([r["fault_to_clearing_open_ms"] for r in e]))))
    m = re.search(r"Homes are illustrative: ([\d,]+) for each half of the model line\. Each time is the median of (\d+) live runs", h)
    homes = {r["homes"]["before_q2"] for c in "ABCDE" for r in stakes_case(c)} | {r["homes"]["beyond_q2"] for c in "ABCDE" for r in stakes_case(c)}
    out.append(("homes per half of the line", float(m.group(1).replace(",", "")), float(homes.pop()) if len(homes) == 1 else -1.0))
    out.append(("runs per case", float(m.group(2)), float(min(len(stakes_case(c)) for c in "ABDE"))))
    return out


# ------------------------------------------------------------ port matrix
F_PORT = "evidence/port/2026-12-13-examples-x86_64.json"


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


def main():
    claim("standby: killed runs operate 403.75 ms, 10 of 10", F_STANDBY, c_standby_kill)
    claim("standby: the 10 no kill runs operate at the same time", F_STANDBY, c_standby_baseline)
    claim("standby: median kill to first GOOSE (emulated)", F_STANDBY, c_standby_median)
    claim("coordination: R2 operate time range (live and recorded)", F_COORD + " and " + F_SESSION, c_r2_operate)
    claim("coordination: R1 backs up R2 by this margin range", F_COORD + " and " + F_SESSION, c_r1_operate)
    claim("coordination: live margin field equals R1 minus R2", F_COORD, c_live_margin_field)
    claim("coordination: minimum margin across both", F_COORD + " and " + F_SESSION, c_min_margin)
    claim("coordination: 0.3 s requirement is cleared", F_COORD, c_requirement)
    claim("coordination: offline cases 285 of 285", F_CSUITE, c_csuite)
    claim("stakes: homes dark with and without the standby (Measured row)", F_STAKES, c_stakes_row)
    claim("stakes: What it saves table, five cases", F_STAKES, c_stakes_table)
    claim("stakes: landing before and after, and the Why QNX line", F_STAKES, c_stakes_landing)
    claim("GOOSE auth: 15 frames refused, breaker stayed closed", F_AUTH, c_auth)
    claim("attacks: panel 23 of 24 denied, the one allowed", F_ATTACK, c_attacks)
    claim("51 timed runs: 20 of 20 at 403.75 ms minus held, 15 exact", F_HOLD1 + " and " + F_HOLD2, c_timed)
    claim("scenario suite: 194 of 207, 0 wrong", F_HOST, c_suite)
    claim("unit tests: 1,355 checks", F_HOST, c_checks)
    claim("MMS: a standard IEC 61850 client browsed the relay and got the trip report", F_MMS, c_mms)
    claim("port: libiec61850 examples passing on QNX, and the interop pairs", F_PORT, c_port)
    bad = RESULTS.count(False)
    print("\n%d claims checked, %d ok, %d mismatch" % (len(RESULTS), RESULTS.count(True), bad))
    if bad:
        print("A mismatch means the README or landing states a number the data does not support. The data is not edited.")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
