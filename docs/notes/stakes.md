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

(Added after the runs.)
