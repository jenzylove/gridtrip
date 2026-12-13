# The same relay on Linux, same hardware

Written before any measured Linux run. The plan, the metrics, the pass rules and the run counts below are fixed here and pushed before the first counted run. Every run is logged in `evidence/linux/2026-12-13-graviton-ubuntu/runlog.txt`, failures included, and the results are reported whatever they show. If Linux matches or beats QNX on a metric, this note says so.

## Why

GridTrip's README says the relay runs on QNX because of what QNX gives a protection relay: fixed priorities with priority inheritance on message passing, a kernel notice when a process dies, and resource managers. The honest question a judge can ask is what the same code does on Linux on the same machine. This note answers it with numbers.

## Hardware and software

Both machines are AWS c7g.xlarge (Graviton3, Neoverse V1, 4 vCPU, 8 GB), us-east-1d, the network interface is ENA on both.

| | QNX (existing evidence) | Linux (this note) |
|---|---|---|
| OS | QNX 8.0 (8.0.5 SDP), `evidence/hw/2026-12-14-graviton/system.txt` | Ubuntu 26.04.1 LTS |
| Kernel | QNX microkernel | 1. stock `7.0.0-1021-aws` (`CONFIG_PREEMPT_LAZY=y`, `CONFIG_PREEMPT_RT` not set, `HZ=1000`) 2. Ubuntu's `7.0.0-*-realtime` (PREEMPT_RT) from the archive, if it installs without Ubuntu Pro and boots with ENA |
| Boot options | as shipped | as shipped; no `isolcpus`, no `nohz_full`, no `rcu_nocbs` (QNX got no isolation either) |
| Compiler | qcc (QNX SDP 8.0) | gcc 15.2 |
| libiec61850 | v1.6.2.1, BSD BPF HAL with the repo's patch | v1.6.2.1, Linux AF_PACKET HAL with `linux/patches/0001-*.patch` |
| Clock for timings | `ClockCycles()`, the ARM generic counter | `CNTVCT_EL0` read directly, the same counter (1050 MHz on both) |
| Time sync | none running on the image | chrony and timesyncd stopped and the kernel frequency offset set to 0 (`linux/deploy/prepare.sh`), see "Clock" below |

Full details of the Linux box: `evidence/linux/2026-12-13-graviton-ubuntu/system.txt` (written per kernel).

## What was built, and every substitution

The Linux build lives in `linux/` and compiles the QNX tree's relay unchanged: `src/qnx/relay/gt_relay.c`, `src/qnx/common/gt_goose.c`, `gt_gauth.c`, `gt_inst.c`, `gt_json.c`, `src/qnx/failover/gt_keep.c` and all of `src/core/`. What QNX gives that Linux does not have is replaced as follows. Nothing in the protection logic, the trip path, the GOOSE encoding or the timing reads was changed.

| QNX primitive | Linux substitute | File |
|---|---|---|
| `ClockCycles()` | `isb; mrs cntvct_el0` (same counter QNX reads on aarch64) | `linux/compat/sys/neutrino.h` |
| Channels and pulses (`ChannelCreate`, `MsgSendPulse`, `MsgReceivePulse`) | a non blocking pipe per channel, one pulse per 16 byte write | `linux/src/gt_pulse_linux.c` |
| `TimerTimeout` before a receive | the same timeout passed to `ppoll` | `linux/src/gt_pulse_linux.c` |
| `ThreadCtl` runmask, `SchedSet` | `sched_setaffinity`, `pthread_setschedparam` (SCHED_FIFO, same numbers) | `linux/src/gt_rt_linux.c` |
| Default main thread priority 10 | main thread SCHED_RR 10 | `linux/src/gt_rt_linux.c` |
| No paging, no heap trimming | `mlockall(MCL_CURRENT or MCL_FUTURE)`, `mallopt` no trim, no mmap, one arena | `linux/src/gt_rt_linux.c` |
| slog2 | a 256 line memory ring flushed to stderr by a SCHED_OTHER thread every 20 ms, so no real time thread writes to a file | `linux/src/gt_rt_linux.c` |
| Resource managers `/dev/gridtrip/<node>` (read, follow, write commands) | a Unix stream socket `/run/gridtrip/<node>` with the same read, follow and write semantics, and `gtctl <node> ['command']` as the client; root only, as the QNX secpol rules | `linux/src/gt_rm_linux.c`, `gtctl.c`, `gt_secpol_linux.c` |
| Relay reading `/dev/gridtrip/plant` | `fopen` wrapped at link time to read the same node through its socket | `linux/src/gt_devpath_linux.c` |
| Breaker to plant mechanism (`name_attach`, `MsgSend` with priority inheritance, `MsgDeliverEvent` for notices) | a `SOCK_SEQPACKET` socket; the plant's server thread runs at FIFO 62, the breaker's highest sender, because Linux has no priority inheritance on sockets; notices are non blocking sends | `linux/src/gt_plant_linux.c`, `gt_breaker_linux.c` |
| Plant 250 µs timer pulse | `timerfd` with the same period, the same catch up rules | `linux/src/gt_plant_linux.c` |
| Hot standby peer: connection, heartbeat pulse, kernel death notice when the peer process goes away | a `SOCK_SEQPACKET` connection between the pair, a 4 byte datagram per heartbeat, and as the death notice `pidfd_open` on the peer plus the held connection closing, whichever comes first (variant: a robust process shared mutex, see "Death notice") | `linux/src/gt_relay_peer_linux.c` |
| `gt-failover`, `gt-load` | the QNX tools with the resource manager writes and runmask calls replaced as above | `linux/src/gt_failover_linux.c`, `gt_load_linux.c` |
| BPF on the QNX network stack | AF_PACKET with a VLAN aware classic BPF filter for the SV or GOOSE ethertype, a 512 KiB receive buffer, and the kernel's drop counter read into the same `bpf_dropped` field | `linux/patches/0001-*.patch` |

Priorities and CPUs are the QNX ones: relay SV thread FIFO 63 on CPU 3, plant sample thread FIFO 60 on CPU 2, GOOSE receive 62, GOOSE retransmit 61, peer threads 62, housekeeping on CPUs 0 and 1, the standby relay's SV thread on CPU 1.

The runners are the QNX ones in `deploy/`, unchanged. `linux/deploy/run_linux.py` loads a runner and rewrites only its remote shell commands to their Linux form (`gtctl` for `/dev/gridtrip/*`, `ps` for `pidin`, `linux/deploy/start.sh` on the target for `deploy/start.sh`). The fault sequences, timing reads, thresholds, counting and output format are the runners' own code.

### Clock

The plant paces 4000 samples a second on `CLOCK_MONOTONIC` and reports lateness on the counter. With chrony running, Ubuntu slewed `CLOCK_MONOTONIC` by about 5.9 ppm against the counter, so the plant's reported lateness grew steadily during a smoke run (logged). `linux/deploy/prepare.sh` stops chrony and timesyncd and sets the kernel frequency offset to 0; it prints the measured drift over 10 s (0.005 ppm after the fix). It runs after every boot and before every counted run. The QNX image runs no time sync.

### Death notice

On QNX the kernel tells the standby within about 0.06 ms that the active relay died (`evidence/hw/2026-12-14-graviton/04-standby.txt`). On Linux, the pidfd and the socket close only after the dying process has torn down its address space, which smoke and diagnostic runs (below) put at 1 to 20 ms. A robust process shared mutex held by the active relay is released by the kernel as each thread exits, before that teardown, so it is a faster notice. Both are run and reported: the pidfd and socket notice is the primary Linux configuration, because it is what a Linux developer would reach for first; the mutex is a labelled variant.

## Smoke and diagnostic runs already done (not counted)

These ran while the build was brought up. They are logged in the runlog, their output is in `evidence/linux/2026-12-13-graviton-ubuntu/smoke/`, and none of them is counted. They are stated here because they shaped the hypotheses.

1. Latency, 5 trips, before the clock fix: 5 of 5 timed, operate 10.25 ms, sample to GOOSE p50 31.1 µs, total p50 93.9 µs.
2. Standby, 8 MB default thread stacks, 3 kills: 3 of 3 right, kill to standby GOOSE 12.8 and 18.8 ms (one not timed: a runner read bug since fixed).
3. Standby, 256 KB thread stacks, 2 kills: 2 of 2 right, kill to standby GOOSE 1.86 and 9.44 ms.
4. Kill diagnostics after the one arena malloc fix (4 kills each, no fault): pidfd and socket notice with 8 MB stacks, kill to detect 10.3, 17.2, 20.3, 19.5 ms; with 256 KB stacks 1.1, 8.0, 13.5, 9.1 ms; robust mutex with 8 MB stacks, kill to detect 73, 115, 78, 92 µs and kill to standby GOOSE 117, 162, 128, 144 µs.

## Hypotheses, stated before the counted runs

1. Trip latency, quiet: the Linux relay's sample to GOOSE median is at or below QNX's 45.5 µs (smoke: 31 µs). Its worst case over 200 trips is higher than QNX's 67.1 µs on the stock kernel and closer on PREEMPT_RT.
2. Trip latency under a hog at the relay's own priority on its CPU: on both systems a trip can wait for a burst to end (up to 30 ms), because equal priority FIFO does not preempt. This is a property of the configuration, not of either OS.
3. Trip latency under the lower priority hog: unchanged from quiet on both kernels, within the quiet run's spread.
4. Death notice: with the pidfd and socket notice, Linux takes milliseconds where QNX takes 0.06 ms, so kill to standby GOOSE is about 100 times QNX's 110.8 µs. With the robust mutex, Linux is in the same range as QNX.
5. False takeovers under run 10's load: the same pattern as QNX (a hang check shorter than the longest burst takes over falsely, 1 s does not), because the bursts, not the kernel, decide it.
6. Plant sample lateness and lost samples over the long run: 0 lost samples and 0 skipped on both kernels; the worst lateness is larger on the stock kernel than on PREEMPT_RT.

## Runs

Every counted run follows this order on each kernel: boot, `prepare.sh`, then the runs below in this order, each with a fresh start of the stack by its runner. Run names are `L<kernel><n>`, kernel `S` stock and `R` realtime. Raw output: `evidence/linux/2026-12-13-graviton-ubuntu/<kernel>/<n>-<name>.json` and `.txt` (kernel `stock` or `rt`). Commands are from the repository root on the host; `IP` is the Linux instance. As on QNX, runs 1 to 8 need the stack already running: it is started on the target with `env GT_KEY=<0|1> [GT_STANDBY=1] [GT_STACK_KB=..] [GT_DEATH=..] /data/gridtrip/linux/deploy/start.sh ens5`, the Linux form of `deploy/start.sh IP ena0` with plant defaults, fresh before each run. `GT_KEY` and the other variables in the table are those start variables; `GT_BG_LOAD` is read by `run_linux.py`. Runs 9 and 10 start the pair themselves, as on QNX.

| n | What | Command | QNX evidence compared against |
|---|---|---|---|
| 1 | Latency unsigned, 200 trips | start with `GT_KEY=0`, then `run_linux.py live_latency IP --label linux-<k>-latency-unsigned --trips 200 --emulated no` | `03-latency-unsigned` |
| 2 | Latency signed (HMAC SHA256), 200 trips | start with `GT_KEY=1`, then run 1's command with label `...-signed` | `03-latency-signed` |
| 3 | Latency unsigned under run 10's load, 200 trips | `GT_BG_LOAD=relay` with run 1's command: `gt-load -p 63 -c 3 -b 2,5,10,20,30 -P 100` and `gt-load -p 61 -c 0 -b 50 -P 100` for the whole run | none on QNX (command to run it there is in the results) |
| 4 | Latency unsigned under run 15's lower priority load, 200 trips | `GT_BG_LOAD=low`: `gt-load -p 50 -c 3 -b 2,5,10,20,30 -P 100` and `gt-load -p 63 -c 0 -b 2,5,10,20,30 -P 100` | none on QNX |
| 5 | Live scenario set plus 20 repeats of the 51 fault (the long run for sample lateness and lost samples) | start with `GT_KEY=0`, then `run_linux.py live_scenarios IP --label linux-<k>-scenarios --repeat51 20 --emulated no` | `02-scenarios` |
| 6 | Hot standby, signed, 10 runs with no kill and 10 with the active relay killed 150 ms into a timed fault, pidfd and socket notice, default 8 MB stacks | start with `GT_STANDBY=1 GT_KEY=1`, then `run_linux.py live_standby IP --runs 10 --baseline 10 --delay-ms 150 --emulated no` | `04-standby` |
| 7 | Run 6 with `GT_STACK_KB=256` | | `04-standby` |
| 8 | Run 6 with `GT_DEATH=futex` (robust mutex notice) | | `04-standby` |
| 9 | False takeovers under run 10's load, 300 s per configuration | `run_linux.py live_load IP --gt-load <Linux gt-load> --configs H20,H50,K20,K1000 --seconds 300 --ifname ens5` | `10-load` |
| 10 | False takeovers under run 15's lower priority load, 300 s per configuration | the same with `--load low --configs H20,K100,K1000` | run 15 on QNX if it has run by then |
| 11 | Kernel timer latency for context (Linux only, no QNX counterpart): `cyclictest -m -p 63 -a 3 -t 1 -i 250 -D 300 -q`, stack stopped | | none |

Run 6 to 8's `K` configurations on Linux mean the Linux death notice of that run. Runs 9 and 10 use the primary notice (pidfd and socket); a takeover there is decided by the hang check, not the notice.

## Metrics, the QNX scripts' own

1. Relay sample in to GOOSE out (`sample_to_goose_us`), GOOSE hop, breaker GOOSE to mechanism reply, and the end to end total, p50, p99, max over 200 trips; trips over the 3 ms TT6 budget.
2. Plant sample lateness (p50, p99, p99.9, max, late samples over 250 µs) and skipped samples; relay lost samples, holds, kernel drops, from each run's end state.
3. Kill to detect and kill to first standby GOOSE, median and worst; right runs out of 20; death notice source per kill.
4. False takeovers, stepdowns, both active at end, worst heartbeat lag in samples, per configuration.

## Pass rules, the QNX ones

1. Latency runs: 200 of 200 trips timed, no missed trip.
2. Scenarios: every scenario passes its own checks; every 51 repeat trips at the same operate time.
3. Standby: 20 of 20 runs right, no unasked takeover in the no kill runs.
4. Across every run: plant 0 skipped samples, relays 0 lost samples and 0 holds. Lateness and kernel drops are reported as measured.
5. Load runs have no pass rule; counts are reported as measured.

## How the comparison is read

Per metric, Linux is "better", "same" or "worse" than QNX by its median, and separately by its worst case. "Same" means within 10 % of the QNX value. Where Linux is better, the results say so plainly. A failed run is reported as failed; it is rerun only if the cause is the harness (logged as such), never to replace a bad number.

## Realtime kernel

Ubuntu 26.04's archive lists `linux-image-unsigned-7.0.0-*-realtime`. It is installed only if apt takes it without an Ubuntu Pro token; nothing is signed up for. It is booted once with `grub-reboot` so a failed boot falls back to the stock kernel (`panic=-1` is on the command line). If it needs Pro, does not boot, or comes up without ENA, the realtime column is left empty and the reason given.

## Results (added after the runs)

Everything above this heading was pushed before the first counted run (commit `4c20033`) and is unchanged. Runs: 11 on the stock kernel and 11 on PREEMPT_RT, plus 3 failed attempts (logged, kept, not counted), all in [runlog.txt](../../evidence/linux/2026-12-13-graviton-ubuntu/runlog.txt). The table prints from the evidence with `python3 tools/linux_compare.py`, and `tools/check_claims.py` checks the README's rows against the same files.

| Metric | QNX 8.0.5 | Ubuntu, stock kernel | Ubuntu, PREEMPT_RT | Linux against QNX |
|---|---|---|---|---|
| Relay, sample in to GOOSE out, unsigned, p50 / p99 / max µs | 45.5 / 64.3 / 67.1 | 29.4 / 39.5 / 48.3 | 32.5 / 40.4 / 48.1 | **better**, median and worst, both kernels |
| Relay, sample in to GOOSE out, signed | 52.6 / 72.9 / 77.9 | 34.4 / 43.1 / 44.3 | 37.0 / 46.7 / 48.5 | **better**, both |
| GOOSE hop, relay send to breaker read, unsigned | -9.9 / 17.1 / 20.3 | 8.3 / 40.5 / 50.3 | 4.6 / 18.6 / 32.6 | worse |
| Breaker, GOOSE to mechanism reply, unsigned | 23.0 / 39.7 / 50.2 | 66.6 / 92.4 / 95.8 | 91.0 / 113.3 / 116.8 | worse, 2.9 and 4.0 times the median |
| Trip end to end, unsigned | 60.4 / 79.8 / 84.3 | 105.5 / 130.5 / 136.3 | 131.4 / 154.3 / 158.6 | worse |
| Trip end to end, signed | 77.5 / 109.8 / 111.0 | 101.6 / 133.8 / 166.5 | 129.5 / 156.7 / 184.2 | worse |
| Trips timed, and over the 3 ms TT6 budget | 400 of 400, 0 | 400 of 400, 0 | 400 of 400, 0 | same |
| Relay under run 10's load (hog at 63 on its CPU), sample in to GOOSE out | not run | 31.1 / 44.5 / 46.4 | 33.6 / 43.2 / 45.3 | no QNX run |
| Same, longest wait between frames read, frames read late | not run | 30,169.2 µs, 4,055 | 30,152.9 µs, 3,837 | no QNX run |
| Relay under the lower priority load, end to end | not run | 96.2 / 117.3 / 120.1 | 117.6 / 143.8 / 147.7 | no QNX run |
| Same, longest wait between frames, frames late | not run | 874.1 µs, 0 | 3,149.7 µs, 1 | no QNX run |
| Scenario set, and the 51 repeats | 6 of 6, 20 of 20 at 403.75 ms | 6 of 6, 20 of 20 at 403.75 ms | 6 of 6, 20 of 20 at 403.75 ms | same |
| Plant samples over 250 µs late, scenario run (worst) | 469 of 1,775,730 (5,557.9 µs) | 0 of 2,298,192 (240.1 µs) | 0 of 1,417,059 (129.0 µs) | **better** |
| Plant samples over 250 µs late, unsigned latency run (worst) | 4,735 of 3,337,113 (5,557.9 µs) | 0 of 1,681,162 (158.7 µs) | 10 of 1,730,527 (2,466.3 µs) | **better** |
| Relay samples lost, holds, kernel drops, every run | 0, 0, 0 | 0, 0, 0 | 0, 0, 0 | same |
| Kill to the standby's first GOOSE, median / worst, standard notice (QNX kernel; Linux pidfd and socket), 8 MB stacks | 110.8 / 126.0 µs | 19,495.25 / 20,517.9 µs | 19,569.55 / 20,387.5 µs | worse, about 176 times |
| Runs right of 20 (QNX pass rule) | 20 | **15** | **16** | worse: in 5 and 4 kills the 20 ms heartbeat fired before the notice |
| Same, 256 KB thread stacks | | 9,821.8 / 14,066.7 µs, 20 of 20 | 9,175.65 / 11,480.1 µs, 20 of 20 | worse |
| Same, robust process shared mutex as the notice | | 126.75 / 157.2 µs, 20 of 20 | 290.8 / 350.1 µs, 20 of 20 | stock: worse by 14 % median, 25 % worst; RT: worse |
| False takeovers in 5 minutes, run 10's load, hang check H20 / H50 / K20 / K1000 | 510 / 0 / 510 / 0 | 1,254 / 0 / 1,322 / 0 | 1,288 / 0 / 1,200 / 0 | same pattern, more flapping at 20 ms |
| False takeovers, lower priority load, H20 / K100 / K1000 | 0 / 0 / 0 (run 15) | 0 / 0 / 0 | 0 / 0 / 0 | same |
| Timer wake up, worst over 5 minutes, cyclictest at 250 µs on CPU 3 | | 79 µs | 34 µs | no QNX counterpart |

Evidence: QNX in [evidence/hw/2026-12-14-graviton/](../../evidence/hw/2026-12-14-graviton/) (02, 03, 04, 10, 15). Linux in [evidence/linux/2026-12-13-graviton-ubuntu/stock/](../../evidence/linux/2026-12-13-graviton-ubuntu/stock/) and [rt/](../../evidence/linux/2026-12-13-graviton-ubuntu/rt/), runs numbered as in the plan.

### What the numbers say

1. **Linux runs the relay's own work faster.** From reading the Sampled Values frame that trips to the GOOSE send returning, Ubuntu took 29.4 µs median against QNX's 45.5 µs, and its worst of 200 (48.3 µs) was below QNX's median signed time. Signed, 34.4 against 52.6 µs. PREEMPT_RT is close to stock. The same C file is compiled for both; the difference includes the compiler (gcc 15.2 against qcc) and the network path (AF_PACKET against BPF on io-sock), and this run does not separate them.
2. **QNX delivers the trip faster.** End to end, from the frame read to the breaker mechanism's reply, QNX took 60.4 µs median, stock Ubuntu 105.5 µs and PREEMPT_RT 131.4 µs. The gap is in the parts that are OS services: the GOOSE hop between processes and above all the breaker's command to the plant mechanism, a QNX `MsgSend` that hands the CPU straight to the server against a Linux `SOCK_SEQPACKET` round trip that wakes a server thread and then the sender (23.0 µs against 66.6 and 91.0 µs median). Every trip on every system stayed far inside the 3 ms TT6 budget (worst 184.2 µs, 6.1 % of it).
3. **The Linux plant timer was steadier.** In the scenario run QNX sent 469 samples more than 250 µs late, the worst 5.6 ms; stock Ubuntu sent none late of 2.3 million, the worst 240 µs, and PREEMPT_RT none, the worst 129 µs. Neither the relay nor the plant lost or skipped a sample on any system, so the trip times on the sample clock are identical everywhere.
4. **QNX's death notice is the difference that matters for the standby.** In the standby test with no load (QNX run 4), the kernel told the QNX standby its partner died a median 0.06 ms after the kill; the first GOOSE from the standby left 110.8 µs after the kill. Linux's obvious equivalents, a pidfd and the closing of the held connection, arrive only after the dead process's memory is torn down: about 19.5 ms median with the default 8 MB thread stacks, so in 5 of 10 kills (4 on PREEMPT_RT) the 20 ms heartbeat fired first and the run failed the QNX pass rule. The trip still landed at 403.75 ms in every Linux kill run, so the cost is a race over which detector fires, not a late trip. With 256 KB thread stacks it halves, to about 9.8 ms median on the stock kernel (kill to first GOOSE 9,821.8 µs). A robust process shared mutex, which the kernel releases as each thread exits, brings stock Linux to 126.75 µs median, 14 % behind QNX; on PREEMPT_RT the same mutex took 290.8 µs. So Linux can come close, but only with a mechanism a developer has to know to build; QNX gives it with the message passing the relay already uses.
5. **False takeovers under load follow the hang check, not the OS.** With a hog at the relay's own priority on its CPU, a 20 ms hang check took over falsely on every system and a 50 ms or 1 s one never did; with the hog below the relay's priority, nothing took over anywhere. Linux flapped more often than QNX with the 20 ms check (1,200 to 1,322 against 510 in 5 minutes); why was not looked into.
6. **Hypotheses.** 1: the median at or below QNX held; the worst case was expected higher on stock Linux and was lower, on both kernels. 2: under the equal priority hog, frames waited up to 30.2 ms on both kernels (3,837 and 4,055 read late), as expected; the runner's sample in to GOOSE out starts at the frame read, so it does not show that wait, and the operate time on the sample clock stayed 10.25 ms. 3: the lower priority load left the relay's numbers within the quiet runs' spread, as expected. 4: held, in both halves. 5: the pattern held, the counts did not match. 6: 0 lost and 0 skipped held; PREEMPT_RT's worst lateness was lower than stock in the scenario run and higher in the latency run (2.5 ms once), so "RT is steadier" did not hold across runs.

### Caveats

- The Linux build replaces every QNX service with a Linux one written for this comparison (the table near the top). A better Linux design of the breaker to plant path (shared memory, or both in one process) could close part of the end to end gap; the same is true of tuning the QNX side. Nothing was tuned on either after the plan.
- The Linux relay and plant were built from the tree before commit `12ea5c3`, so the shipped hang check in these runs is 20 ms, as in QNX runs 4 and 10.
- Runs stock 1 to 5 ran on a Linux build with a resource manager bug later fixed (logged); the fix touched only the socket that serves `gtctl`, not the trip path. Stock 7 and 8 were rerun after ssh timeouts from the host; the first attempts are kept as `-failed` files.
- A diagnostic ran on the target during the first minutes of stock run 9 (logged); its H20 count is reported with that note.
- QNX has no latency run under load. To compare like for like, run on the QNX instance: `GT_KEY=0 deploy/start.sh <ip> ena0`, then over ssh `/data/gridtrip/bin/gt-load -p 63 -c 3 -b 2,5,10,20,30 -P 100 -t 900 &` and `/data/gridtrip/bin/gt-load -p 61 -c 0 -b 50 -P 100 -t 900 &`, then `python3 deploy/live_latency.py <ip> --label graviton-latency-load --emulated no --out evidence/hw/2026-12-14-graviton/17-latency-load.json`; and the same with `-p 50 -c 3` and `-p 63 -c 0 -b 2,5,10,20,30` for the lower priority load.
