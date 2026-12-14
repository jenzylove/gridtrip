# Why the QNX plant sends some samples late

Written before any counted run. The hypotheses, the runs, the metrics and the rule for what changes in the shipped defaults are fixed here and pushed before the first counted run. Every run is logged in `evidence/hw/2026-12-14-plant-timer/runlog.txt`, failures included, and the results are added below whatever they show.

## The finding

On QNX OS 8.0.5 on AWS Graviton3 (c7g.xlarge), the plant (`gt-plant`, the grid model that sends Sampled Values at 4000 a second) sent 469 of 1,775,730 samples more than 250 µs late in the scenario run, the worst 5,557.9 µs (`evidence/hw/2026-12-14-graviton/02-scenarios.json`), and 4,735 of 3,337,113 in the unsigned latency run. The same code on Ubuntu on the same instance type sent none late, the worst 240.1 µs (`docs/notes/linux-compare.md`). The relay lost no sample on either system. QNX had no cyclictest style measurement.

What the existing evidence already says (no new run):

1. The plant splits each sample's lateness into `wake` (release instant to the sample thread running), `step` (the model) and `sv_send` (the publish through BPF). In the scenario run: wake max 5,533.9 µs, step max 40.6 µs, sv_send max 5,401.6 µs. In the unsigned latency run: wake p99 223 µs, max 5,533.9 µs. So the late samples come from the thread not running (wake), and sometimes from the send call taking milliseconds, not from the model.
2. The plant left running at rest for 6.2 hours after the last recording (standby stack, read at 23:12 UTC on 13 December) had 40 of 89,743,727 samples late, wake max 5,431.6 µs, sv_send max 1,287.5 µs. At rest the stalls are rare; during the runners they are frequent.
3. The worst stall is about 5.4 to 5.6 ms in every run, at rest or not.
4. The runners drive the target with shell loops: the latency runner polls `/dev/gridtrip/breaker` with `sed` in a command substitution every 2 ms, so it creates hundreds of processes a second.
5. The system tick (`ClockPeriod`) is 1 ms. The plant's timer is a periodic `CLOCK_MONOTONIC` timer with `TIMER_TOLERANCE` 1 ns (a high resolution timer) delivering a pulse at priority 60 to a thread pinned to CPU 2.
6. On Linux, cyclictest ran with `/dev/cpu_dma_latency` set to 0 (its default), and the plant used `timerfd`.

## Hypotheses

- **H1, QNX timer wake up jitter in general.** The QNX high resolution timer wakes a thread late by milliseconds now and then, even on a quiet box. Test: the cyclictest counterpart, quiet.
- **H2, process churn.** Creating and destroying processes (what the runners do) makes the kernel or the process manager hold off the timer thread on its own CPU for milliseconds. Test: the timer runs with a spawn load that copies the latency runner's loop.
- **H3, the hypervisor.** Nitro takes the vCPU away for milliseconds (steal). Test: a spin loop with interrupts disabled on the plant's CPU; a gap inside a window with interrupts off cannot be the guest kernel or a guest interrupt.
- **H4, wake from idle.** The stall happens only when the timer thread's CPU is idle when the timer fires (the wake from WFI, in QNX's idle path or in the hypervisor's). Test: the same timer run with a priority 1 spinner on the same CPU, so the CPU never idles; and a spin loop with interrupts on.
- **H5, the send path.** Part of the lateness is `SVPublisher_publish` (a BPF write into io-sock) blocking. Test: the timer runs send nothing; if they show no stall but the plant does, the cause is in the plant's own path.

## Tool

`tools/gt_cyclic.c`, built with `qcc -Vgcc_ntoaarch64le -O2`, installed as `/data/gridtrip/bin/gt-cyclic`. One thread, `SCHED_FIFO` at `-p`, runmask on `-c`, `mlockall` with `-m`, interval `-i` µs, duration `-D` s. Latency is the time the thread ran minus the instant it asked for, on `ClockCycles()` (the ARM generic counter, 1050 MHz, the plant's clock too). Modes:

- `-M ns`: `clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME | TIMER_PRECISE)`, the cyclictest default method. QNX rounds a sleep up to the 1 ms tick unless the thread's timer tolerance is set below the tick; that tolerance applies to the next blocking timeout only, so the tool calls `TimerTimeout(..., TIMER_TOLERANCE, 1 ns)` before each sleep (a smoke run without it measured an average of 854 µs at a 250 µs interval).
- `-M pulse`: the plant's method, a periodic high resolution timer with a pulse at the thread's priority.
- `-M spin`: no timer; a busy loop on `ClockCycles()` that records every gap over `-g` µs. `-I` disables interrupts in 1 ms windows (`InterruptDisable`), so a gap inside a window is the hypervisor or firmware.

Matched to the Linux run (`cyclictest -m -p 63 -a 3 -t 1 -i 250 -D 300 -q`): priority 63, CPU 3, one thread, 250 µs, 300 s, memory locked, stack stopped. Not matched: cyclictest's `/dev/cpu_dma_latency` 0 has no QNX counterpart, and QNX has no other tuning applied.

`tools/gt_spawn_load.sh <seconds>`: the latency runner's polling loop (a command substitution running `sed` on a small file, `sleep 0.002`, plus `date` each loop), run on the target at normal priority with no runmask.

## Runs

All on the QNX instance (32.200.162.70, QNX OS 8.0.5, c7g.xlarge), 300 s each. "Quiet" means the GridTrip stack is stopped (`deploy/stop.sh`) and nothing else of ours runs. "Load" means `gt_spawn_load.sh 310` started 5 s before the measurement on the target. Raw output in `evidence/hw/2026-12-14-plant-timer/<name>.json` (and `.txt` where there is console output).

| Run | What | Command on the target |
|---|---|---|
| Q1 | cyclictest counterpart, quiet | `gt-cyclic -M ns -m -p 63 -c 3 -i 250 -D 300` |
| Q2 | the plant's timer method at the same place, quiet | `gt-cyclic -M pulse -m -p 63 -c 3 -i 250 -D 300` |
| Q3 | the plant's timer method at the plant's place, quiet | `gt-cyclic -M pulse -m -p 60 -c 2 -i 250 -D 300` |
| L1 | Q3 under the spawn load | as Q3 |
| L2 | Q1 under the spawn load | as Q1 |
| L3 | L1 with a priority 1 spinner on CPU 2 so it never idles | as Q3, plus `gt-cyclic -M spin -p 1 -c 2 -g 1000000 -D 305` |
| L4 | hypervisor check, interrupts off in 1 ms windows, under the spawn load | `gt-cyclic -M spin -I -m -p 60 -c 2 -g 20 -D 300` |
| L5 | the same with interrupts on | `gt-cyclic -M spin -m -p 60 -c 2 -g 20 -D 300` |
| S1 | the stack with plant defaults (timer pacing), GOOSE unsigned, at rest, under the spawn load | `deploy/start.sh IP ena0`, 10 s, `echo reset > /dev/gridtrip/plant`, load and 300 s, read the three nodes |
| S2 | S1 with the plant's spin pacing | the same with `GT_PLANT_ARGS=-s` |

Order: Q1, Q2, Q3, L1, L2, L3, L4, L5, S1, S2. If the target's clock reads 1970 it is set with `toybox date -u -s` from the host's UTC first, and logged.

## Metrics

For gt-cyclic: n, min, average, p50, p99, p99.9 and max in µs, wakes over 100 µs and over 250 µs, and the time of every wake over 100 µs. For spin runs: the count and size of gaps over 20 µs. For S runs: the plant's late samples over 250 µs, its worst lateness and its wake, step and sv_send maxima; plant skipped; relay lost and holds.

## Rules, fixed now

Attribution (what the note will say the cause is):

1. If L4 shows any gap of 1 ms or more with interrupts off, the hypervisor takes the vCPU away for that long, and that is named as a cause, with the count and sizes.
2. If Q1 to Q3 show no wake over 250 µs and L1 or L2 does, process churn on QNX (H2) delays the timer thread, as measured.
3. If L1 shows wakes over 1 ms and L3 shows none, the stall is in waking an idle CPU (H4); together with rule 1 the note says whether it is the guest or the hypervisor, and says plainly when the runs cannot tell them apart.
4. If no gt-cyclic run shows a wake over 250 µs but S1 has late samples, the cause is in the plant's own path (the send or its lock), as split by wake and sv_send.

What may change in the shipped defaults (only this):

- The only candidate is the plant's existing spin pacing (`-s`) becoming its default, with timer pacing kept as an option. It becomes the default if and only if all of these hold: S1 has at least one sample over 250 µs late (the problem reproduced); S2 has none; S2's worst lateness is below S1's; S2 has 0 skipped samples and the relay 0 lost and 0 holds.
- If it changes: `src/qnx/plant/gt_plant.c` is changed so spin is the default and `-t` asks for the timer, rebuilt for aarch64le, installed, and with the new default the scenario set (`GT_EMULATED=no GT_REPEAT51=20 deploy/live-scenarios.sh`) and the signed latency run (`live_latency.py`, 200 trips, `GT_KEY=1`) are run again; before and after are both published, the old files are not overwritten.
- If it does not change, the measured numbers stay as published and this note explains them.
- Nothing else is tuned: no priority, runmask or tick change (QNX 8.0 sets the tick at boot with `procnto -C`), whatever the runs show. Anything else that looks like a fix is reported as a next step, not shipped.

## Addendum, written after L1 to L5 and before any stack run (S or D)

1. **Correction.** The S runs clear the plant's timing statistics with `echo stats_reset > /dev/gridtrip/plant`; the plan said `reset`, which resets the model, not the statistics. The runner is fixed before S1.
2. **Why more runs.** L1 to L5 did not reproduce a stall: under the spawn load the timer woke at worst 46.4 µs late, and with interrupts off the worst gap was 48.2 µs. At rest the plant stalls about twice in six hours, so S1 and S2 (300 s at rest) may not reproduce the problem either. The runs that did reproduce it were the runners driving trips. So two more runs, the latency run that gave 4,735 late samples, repeated as it was then:
   - **D1:** `GT_KEY=0 deploy/start.sh IP ena0` with plant defaults, 10 s, `stats_reset`, then `python3 deploy/live_latency.py IP --label plant-timer-D1 --trips 200 --emulated no --out evidence/hw/2026-12-14-plant-timer/D1.json`. The plant's numbers are the runner's `plant_end`.
   - **D2:** the same with `GT_PLANT_ARGS=-s`, label and file D2.
   - Order: S1, S2, D1, D2.
3. **The rule, widened to both pairs and fixed now.** Spin pacing becomes the plant's default if and only if, in at least one pair (S1 and S2, or D1 and D2), the default run has at least one sample over 250 µs late and the spin run has none, a lower worst lateness, 0 skipped samples and the relay 0 lost and 0 holds; and in the other pair the spin run is no worse than the default run on late samples and worst lateness. Otherwise nothing changes. Nothing else is tuned.
4. **Attribution from the stack runs.** The plant's `wake` and `sv_send` maxima split each stall. A wake stall right after a long send is the send's (the next release has already passed when the send returns); a wake stall with no long send means the sample thread did not run.

## Addendum 2, written after S1 and S2, before D1 and D2 are rerun and before any P run

S1 and S2 showed two effects (the results section gives the numbers). With timer pacing, the sample thread woke a median 162 µs after its release, where the spike and the scenario run measured 8 µs; with spin pacing, 1 µs. In both, the send occasionally blocked for milliseconds. Four runs for attribution only; they do not change the rule above. Order after access returns: D1, D2, P1, P2, P3, P4.

- **P1, does the periodic timer's phase move after an overrun?** `gt-cyclic -M pulse -m -p 60 -c 2 -i 250 -D 60 -e 100`, and 20 s in, a priority 61 spinner on the same CPU for 1 s (`gt-cyclic -M spin -p 61 -c 2 -g 1000000 -D 1`), which holds the timer thread off for 1 s. Metric: the wakes over 100 µs late after the spinner ends (the events list and its count) and the median. If the wakes after the stall stay late by a fixed offset, the timer's phase moved, and every later sample in the plant is measured late by that offset.
- **P2:** the same with `-M ns` (absolute deadlines), the control.
- **P3, the send without the rest of the stack:** the plant alone (`gt-plant -i ena0 -s`, no relay, breaker or panel), the spawn load on, 300 s after `stats_reset`. Metric: the plant's sv_send maximum and late samples.
- **P4:** P3 without the spawn load.

Attribution: if P1 shows a lasting offset and P2 none, the median wake offset in S1 is the periodic pulse timer's phase moving after a stall. If P3 shows send stalls of 1 ms or more and P4 none, the process churn stalls the plant's sends into io-sock even with nothing else on the network stack. If both P3 and P4 show them, the send stalls are io-sock's own.

## Results so far (13 December 2026 23:22 UTC to 14 December 00:32 UTC)

Q1 to Q3, L1 to L5, S1 and S2 ran first. D1 and D2 failed on lost ssh access (from 00:30 UTC this host's public address changed and the security group no longer admitted it, logged). They were rerun with P1 to P4 after access returned, 05:06 to 05:48 UTC; see "Results, D and P runs" below.

### Timer wake up, gt-cyclic (300 s each, 1,200,000 wakes at 250 µs)

| Run | Method, priority, CPU | Load | avg | p99 | p99.9 | max | over 100 µs |
|---|---|---|---|---|---|---|---|
| Q1 | clock_nanosleep, 63, CPU 3 | quiet | 5.8 | 6 | 7 | **22.8** | 0 |
| Q2 | pulse timer, 63, CPU 3 | quiet | 6.6 | 6 | 8 | 23.8 | 0 |
| Q3 | pulse timer, 60, CPU 2 | quiet | 6.3 | 6 | 7 | 23.2 | 0 |
| L1 | pulse timer, 60, CPU 2 | spawn load | 8.3 | 12 | 14 | 43.8 | 0 |
| L2 | clock_nanosleep, 63, CPU 3 | spawn load | 7.1 | 10 | 12 | 408.5 | 1 (at 259.9 s) |
| L3 | pulse timer, 60, CPU 2, CPU kept busy | spawn load | 7.5 | 10 | 13 | 46.4 | 0 |

All values in µs. The spawn load ran 35,677 to 36,962 loops in each loaded run (`.txt` files).

**QNX against Linux, the same measurement on the same instance type:** cyclictest at priority 63 on CPU 3, 250 µs, 300 s, memory locked, stack stopped: QNX worst 22.8 µs (Q1), stock Ubuntu 79 µs, Ubuntu PREEMPT_RT 34 µs (`evidence/linux/2026-12-13-graviton-ubuntu/*/11-cyclictest.txt`). Linux's average was lower: 2 µs on both kernels against QNX's 5.8 µs. Linux's cyclictest also held `/dev/cpu_dma_latency` at 0, and QNX had nothing like it. So on the quiet box QNX's worst timer wake up was the best of the three, and its average the highest.

### Is it the hypervisor? (spin loop on CPU 2, priority 60, under the spawn load, 300 s)

| Run | Interrupts | gaps over 20 µs | worst gap |
|---|---|---|---|
| L4 | off, in 299,990 windows of 1 ms | 7 | 48.2 µs |
| L5 | on | 6 | 47.3 µs |

With interrupts off, nothing in the guest can take the CPU, so the worst the hypervisor took in 5 minutes was 48.2 µs. No millisecond steal showed. Rule 1 does not apply.

### The stack, at rest under the spawn load (S1, S2; 300 s, about 1,226,000 samples each after `stats_reset`)

| | S1, timer pacing (shipped default) | S2, spin pacing (`-s`) |
|---|---|---|
| samples over 250 µs late | 57 | 67 |
| worst lateness | 3,779.0 µs | 1,702.5 µs |
| lateness p50 / p99 / p99.9 | 176 / 218 / 227 µs | 13 / 29 / 47 µs |
| wake p50 / p99 / max | 162 / 200 / 3,530.2 µs | 1 / 1 / 1,454.9 µs |
| sv_send p50 / p99 / max | 13 / 28 / 3,605.0 µs | 13 / 28 / 1,701.9 µs |
| step max | 17.8 µs | 22.9 µs |
| plant skipped, relay lost, holds, BPF dropped | 0, 0, 0, 0 | 0, 0, 0, 0 |
| relay's longest gap between frames | 3,844.4 µs | 1,941.2 µs |

What this shows:

1. **The timer is not what stalls.** No gt-cyclic run, quiet or under the spawn load, woke a thread more than 0.41 ms late, and the plant's timer method (L1, L3) never more than 46.4 µs. The stalls of 1.7 to 5.6 ms are not the QNX timer and not the hypervisor.
2. **The milliseconds are in the send.** In both S runs the worst wake follows the worst send (S1: send 3,605.0 µs, wake 3,530.2 µs; S2: 1,701.9 and 1,454.9 µs). When `SVPublisher_publish` (a BPF write into io-sock, QNX's network stack) blocks for milliseconds, the next release has already passed when it returns, so the next wake is late by about as much. Spin pacing has no timer and still had 67 late samples, every one behind a long send. The scenario run's worst (send 5,401.6 µs, wake 5,533.9 µs) has the same shape.
3. **A second, smaller effect is the timer pacing's own.** With timer pacing, the sample thread woke a median 162 µs after its release in S1, where the spike measured 8 µs. With spin pacing, the median was 1 µs. A thread that wakes 160 to 230 µs late needs only a small extra delay to cross 250 µs. The unsigned latency run's wake p99 of 223 µs is the same effect. P1 and P2 test whether the pulse timer's phase moves after a stall.
4. **The rule, S pair.** The spin run still had samples over 250 µs late (67), so the S pair does not meet the rule.

## Results, D and P runs (14 December 2026, 05:06 to 05:48 UTC)

### The latency runner, 200 trips, GOOSE unsigned (D1 timer pacing, D2 spin pacing)

| | D1, timer pacing (shipped default) | D2, spin pacing (`-s`) |
|---|---|---|
| trips timed, missed, operate time | 200, 0, 10.25 ms | 200, 0, 10.25 ms |
| relay sample to GOOSE p50 / p99 / max | 42.8 / 59.7 / 68.7 µs | 40.7 / 62.2 / 67.9 µs |
| end to end p50 / p99 / max | 57.6 / 77.8 / 80.0 µs | 59.5 / 76.0 / 86.7 µs |
| plant samples over 250 µs late | 2,178 of 1,568,895 | 549 of 1,558,565 |
| worst lateness | 3,478.6 µs | 3,132.2 µs |
| lateness p50 / p99 / p99.9 | 179 / 222 / 666 µs | 13 / 25 / 43 µs |
| wake p50 / p99 / max | 166 / 204 / 3,432.6 µs | 1 / 1 / 2,901.5 µs |
| sv_send p50 / p99 / max | 13 / 24 / 3,231.5 µs | 13 / 25 / 3,131.7 µs |
| plant skipped, relay lost, holds, BPF dropped | 0, 0, 0, 0 | 0, 0, 0, 0 |
| relay's longest gap between frames | 3,512.9 µs | 3,174.6 µs |

### The plant alone, spin pacing, no relay, breaker or panel (P3 with the spawn load, P4 without; 300 s after `stats_reset`)

| | P3, spawn load (34,450 loops) | P4, quiet |
|---|---|---|
| samples over 250 µs late | 0 of 4,708,184 | 0 of 1,302,367 |
| worst lateness | 143.1 µs | 113.5 µs |
| sv_send p50 / p99 / max | 9 / 22 / 68.5 µs | 9 / 9 / 45.8 µs |
| wake max | 130.9 µs | 98.9 µs |

(P3's sample count includes the 15 minutes the plant ran before the hung start ssh was freed; its late, worst and timing counters cover the 300 s after `stats_reset`. Both are logged.)

### P1 and P2: inconclusive

In both counted runs the priority 61 spinner ran for its 1 s (its output is saved), but the measured thread never woke more than 20.7 µs late, so no stall was injected and the runs say nothing about the timer's phase. Why the two did not overlap is not known. A check afterwards, not counted (`smoke-P1-check.txt`), did hold the pulse timer thread off for 3 s, and after it the thread woke at 6 to 11 µs again. So a long stall alone does not move the pulse timer's phase.

## Conclusions

1. **The QNX timer is steady.** The worst wake over 300 s was 22.8 µs quiet (cyclictest's method) and 46.4 µs under process churn (the plant's method). Linux on the same instance type: 79 µs stock, 34 µs PREEMPT_RT. QNX's average wake (5.8 µs) is higher than Linux's (2 µs).
2. **The hypervisor did not take milliseconds.** The worst gap with interrupts off was 48.2 µs in 300 s.
3. **The millisecond stalls are the Sampled Values send, and only with the whole stack.** In every stack run (S1, S2, D1, D2) the worst lateness sits behind a send that blocked for 1.7 to 3.6 ms; the scenario run's 5.6 ms has the same shape. The plant alone sent 6 million samples with the send never over 68.5 µs, with or without the process churn. So the send into io-sock blocks for milliseconds only when the relay and breaker also use BPF on `ena0` through the same io-sock. Where inside io-sock it waits was not measured. The Linux plant sent through AF_PACKET with the same three processes and did not stall.
4. **Most late samples in the latency run come from the timer pacing, not from the stalls.** With timer pacing, under the full stack, the plant's sample thread woke a median 162 to 166 µs after its release (S1, D1). With spin pacing it woke at 1 µs (S2, D2), and late samples fell from 2,178 to 549. The same timer method in gt-cyclic, and the plant in the 60 s spike, woke at 6 to 8 µs; a long stall alone did not move the timer's phase (the uncounted check). What moves the plant's median wake under the full stack is not known.
5. **The relay is unaffected.** In every run the relay lost 0 samples, held 0 times and BPF dropped nothing; the trip times were the same 10.25 ms. The relay fills short gaps, and its longest gap between frames matched the plant's worst send.

## What changed in the shipped defaults

Nothing. The rule asked for a pair in which spin pacing left no sample over 250 µs late. It left 67 in S2 and 549 in D2, because spin pacing cannot remove the send stalls. The plant keeps timer pacing by default, and the published numbers stand. Spin pacing remains `-s`. Next steps, not shipped: find what io-sock waits on when the plant's BPF write blocks (a kernel trace with `tracelogger` during a D run), and why the timer paced plant's median wake moves under the full stack.
