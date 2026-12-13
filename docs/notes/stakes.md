# What the standby saves: homes on the two relay feeder

Written on 13 December 2026 before any of these runs. Results are added at the end, below "Results", and every run is kept, failures included.

## Why

Every relay number so far says what GridTrip does. None says what happens without it. This note measures the outage that each way of running the downstream relay R2 leaves behind, in homes and in milliseconds, on the same feeder and the same fault.

## Homes per section

The feeder model has 2.5 MVA of load before Q2 (the tap) and 2.5 MVA beyond it (`gt_grid_cfg_sectionalised`, src/core/grid.c). GridTrip counts each section as 1,000 homes: 2.5 kVA per home after diversity, a round figure. The numbers are illustrative, not from a real network. They live in the grid configuration (`tap_homes`, `far_homes`) and `/dev/gridtrip/plant` reports them under `q2.homes` with which sections are dark and since when (model time).

A section is dark when a breaker between it and the source is open: the section before Q2 when Q1 or the source breaker is open, the section beyond Q2 when any of the three is open. The time a section goes dark is the moment its breaker's auxiliary contact reports open in the plant model (contacts part 40 ms after the trip command; the arc clears at the next current zero, within 10 ms more).

## Setup

QNX 8.0 x86_64 under QEMU (4 vCPU, KVM nested in WSL2), the coordination setup of `deploy/start-coord.sh`: plant `-Q 0.5 -s -a 8 -b 400`, R1 graded settings, R2 graded settings, two breaker IEDs. No GOOSE authentication (the coordination evidence ran without it).

New, opt in, default unchanged:

- `gt-relay -n 2 -R primary|standby`: a hot standby pair for R2 (relay b publishes `GTRELAY2B`, serves `/dev/gridtrip/relay2-b` and `events2-b`; Q2's breaker IED subscribes to it).
- `gt-relay -W0`: the standby does not hold the kernel WATCH on the active relay. It finds a dead relay only by its missing heartbeat, the way a pair is built without QNX message passing.
- `GT_STANDBY=1 deploy/start-coord.sh`: R2 as a pair under gt-keep (restart delay `GT_KEEP_DELAY_MS`).
- `gt-failover -F <plant command>`: writes the fault to `/dev/gridtrip/plant`, then sends SIGKILL at once, and prints both CLOCK_MONOTONIC times. This is "killed at fault inception": the kill follows the fault write by well under a millisecond (wall clock, emulated).

Heartbeat window: `-H 8,500` for both pairs, the QEMU setting of the committed standby evidence. On QEMU a single vCPU stalls for hundreds of ms, so a shorter window makes a live relay look dead. A heartbeat only pair must wait out that window; the kernel death notice does not.

gt-keep restarts a killed relay after `GT_KEEP_DELAY_MS=2000` in these runs, so that a restarted relay cannot step in before the heartbeat window of case C runs out. The same delay is used in case A for a fair comparison.

## What will run (10 runs each)

Fault for cases A, B, C: permanent AG fault at 7.5 km (`fault AG 0.75 0 0 perm`), the coordination evidence's fault beyond Q2. There R2 trips on its 51 curve at 260.25 ms and R1 backs up at 857.25 ms.

- **A. Kernel death notice.** R2 as a standby pair. The active R2 is killed at fault inception (alternately relay a and relay b, whichever is active).
- **B. No standby.** R2 alone, killed at fault inception, not restarted during the run.
- **C. Heartbeat only.** R2 as a standby pair started with `-W0`, killed at fault inception.

Fault for D and E: permanent three phase fault at 6 km (`fault 3PH 0.6 0 0 perm`, about 2 kA at CT2, above R2's 1500 A high set), so R2 trips instantly (50).

- **D. Instant trip, kernel death notice.** As A with this fault.
- **E. Instant trip, heartbeat only.** As C with this fault.

## What each run records

From the QNX processes only: the plant (`q2.homes`, fault time, breaker states), both relays' nodes, the TRIP events of every relay, the breaker IEDs, and gt-failover's JSON line. Per run: who tripped (R1, R2 relay a or relay b) and on which element, the relay's operate time (model time), fault to the clearing breaker open (model time, from the plant), homes dark and when they went dark, kill to takeover (wall clock, emulated), and the takeover reason.

## Pass rules, fixed now

A run is "as expected" when:

- A and D: the standby took over with reason `peer_died`; Q2 opened and Q1 stayed closed; R1 did not trip; 1,000 homes dark (beyond Q2 only). A: fault to Q2 open below 400 ms. D: fault to Q2 open below 100 ms.
- B: R1 tripped and opened Q1; Q2 stayed closed; 2,000 homes dark; R1's operate time within 2 % + 30 ms of 857.25 ms.
- C and E: the standby took over with reason `peer_silent`; Q2 opened and Q1 stayed closed; 1,000 homes dark. No time is required: the time is the measurement. Expected, not a pass rule: kill to takeover about 500 ms or more, so fault to Q2 open about 550 ms (C) and about 550 ms instead of tens of ms (E). If R1 trips first in any C or E run, that run is reported as such, not dropped.

Every run is kept in the evidence file, with the reason when it is not as expected. A run that could not start (the feeder not healthy first) is logged too.

Evidence: `evidence/live/2026-12-13-stakes.json` and `evidence/live/2026-12-13-stakes.txt`, written by `deploy/live_stakes.py`.

## Results

Ran on 13 December 2026, 09:04 to 09:20 (Lagos), all 50 runs in one go of `deploy/live_stakes.py 172.31.3.10 --runs 10`. Evidence: `evidence/live/2026-12-13-stakes.json` (every run, every check) and `evidence/live/2026-12-13-stakes.txt`.

| Case | Who trips | Breaker open after the fault, median (model time) | Kill to takeover, median (emulated) | Homes dark | As expected |
|---|---|---|---|---|---|
| A. Kernel death notice, timed fault | R2's standby | Q2 at 310.12 ms (303.25 to 1330.0) | 28.14 ms | 1,000 in 10 of 10 | 9 of 10 |
| B. No standby, timed fault | R1 | Q1 at 905.0 ms (898.5 to 1145.0) | | 2,000 in 10 of 10 | 9 of 10 |
| C. Heartbeat only, timed fault | R2's standby | Q2 at 540.75 ms (502.0 to 666.0) | 508.83 ms | 1,000 in 10 of 10 | 10 of 10 |
| D. Kernel death notice, instant fault | R2's standby | Q2 at 63.0 ms (57.75 to 88.75) | 12.22 ms | 1,000 in 10 of 10 | 10 of 10 |
| E. Heartbeat only, instant fault | R2's standby; R1 as well in 1 run | Q2 at 527.88 ms (460.0 to 599.5) | 495.94 ms | 1,000 in 9, 2,000 in 1 | 9 of 10 |

How long the homes stay dark: the section beyond Q2 holds a permanent fault, so it is dark until the line is repaired in every case. The 1,000 homes before Q2 stay lit in A, C and D. In B (and in run E6) they are dark until a crew opens Q2 by hand and closes Q1; the model has no repair or travel time, so no number is given for that.

The runs that were not as expected, as they happened:

- **A5.** The standby took over 0.63 ms after the kill and tripped on its curve, but QEMU froze the guest during the fault: the standby's operate time was 1266.25 ms with 1006 ms held in the run window, which leaves 260.25 ms, its curve time. Q2 opened at 1330 ms, above the 400 ms rule. The same freeze would hold any relay.
- **B10.** R1 tripped at 1103.5 ms with 246 ms held in the run window, which leaves 857.5 ms, its curve time. The rule (857.25 ms within 2 % + 30 ms) is on operate time, so the run fails it.
- **E6.** The standby decided at 14.5 ms but could say so only after its heartbeat window, 514.77 ms after the kill. Q2 opened at 540 ms model time; R1, timing the same 2 kA on its 51 curve, had reached its trip at 545.25 ms and opened Q1 at 599.5 ms. All 2,000 homes went dark. With the kernel death notice (D) this never came close: Q2 was open by 88.75 ms at the latest.

The "runs with a measurement hold" count in the summary is over each run's whole window (from the healthy check to the final read, a few seconds), not only the fault. QEMU froze the guest for up to about 3 s a few times a minute during this session (another VM was running on the same host). In every run but A5 and B10 the tripping relay's operate time equals its curve time (260.25, 14.5, 857.25 or 857.5 ms), so those holds fell outside the timing.

Kill to takeover in C and E is the 500 ms heartbeat window plus up to one scheduling delay; on hardware a shorter window would be used, but it must still be longer than the worst stall of a live relay, and the kernel notice needs no window at all.

## Shakedown runs, not in the evidence

Before the evidence run, two shakedown runs went to /tmp (one run per case, then two runs each of C and E). They found a bug, fixed before the evidence run (commit "Standby: a peer silent for the whole heartbeat window takes over ..."):

- The heartbeat check compares sample counts that wrap every 4000 samples (1 s). A relay dead for half a second looks ahead of the standby, so the check reset itself. In the first shakedown the heartbeat only standby took over 1506.66 ms after the kill in C, and not within 3 s in E; R1 tripped in both. The standby now also takes over when no heartbeat arrived while it took in the window's worth of samples (counted in samples, so a freeze of the whole guest does not count as silence).
- After the fix, C took over at 496.53 and 520.32 ms; E at 592.85 and 498.41 ms, and in both E runs R1 tripped as well (as in E6 above).

The shakedown results agree in kind with the evidence: the kernel death notice cleared at 303 ms (A) and 58 ms (D), no standby at 900 ms with 2,000 homes dark (B).
