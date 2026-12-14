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
