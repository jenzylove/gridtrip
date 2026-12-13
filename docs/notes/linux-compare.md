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
