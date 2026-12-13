# GridTrip on real hardware: QNX OS 8.0.5 on AWS Graviton3

Every earlier wall clock number in this repo was measured on QNX 8.0 x86_64 under QEMU, nested in WSL2, and is labelled emulated. This note is the plan for the same evidence set on real hardware, written and pushed before the runs. Results are added below the plan after the runs, and every run is logged, failures included.

## Target

- AWS EC2 c7g.xlarge: 4 vCPU AWS Graviton3 (Arm Neoverse V1; `pidin info` reports CPU id 0x411FD401, ARMv8.4-A, 2600 MHz), 8 GB RAM.
- QNX OS 8.0.5 AMI: `uname` says `QNX localhost 8.0.0 2026/06/05-16:21:14EDT AWS_Graviton3_c7g.xlarge aarch64le`, the kernel's own tag is `QNXOS_805-145` (`use -i /proc/boot/procnto-smp-instr`).
- Network: `ena0` (AWS ENA). Everything runs on this one instance, so Sampled Values and GOOSE go out on `ena0` through BPF and come back to the other processes through BPF on the same interface. The VPC never carries them between instances.
- Only TCP 22 is open, from the owner's address. MMS (TCP 102) and the panel are reached through ssh port forwarding.
- The instance does not boot in secure mode (no secpol policy at boot), so the security policy attack runs are not repeated here. Those results stay the QEMU secure image results.
- System details as captured: [evidence/hw/2026-12-14-graviton/system.txt](../../evidence/hw/2026-12-14-graviton/system.txt).

## Build

Cross built in WSL2 with QNX SDP 8.0 for `aarch64le`: `port/build.sh aarch64le` (default tree), `GT_FULL=1 port/build.sh aarch64le` (all 47 examples), `deploy/build-qnx.sh aarch64le`, installed with `deploy/install.sh <ip> aarch64le`.

One code change before the runs, for run 3 only: the relay's `last_trip` now carries `goose_out_mono_ns` (when its trip GOOSE send returned) and the breaker's `last_op` carries `goose_rx_mono_ns` (when it read the frame that made it act). Both are `ClockCycles()` converted to ns on the same machine, so their difference is the GOOSE hop from the relay's send to the breaker's read. Nothing else in the processes changed.

## Spike, already run

The first thing checked was whether raw Ethernet on `ena0` works at all and whether the plant holds 4000 frames a second with no QEMU workaround. `deploy/start.sh <ip> ena0` with no plant arguments (timer pacing, not spin; one sample per frame, true 9-2LE; catch up 80 samples), then 60 s at rest: 247,627 samples sent, 0 late, 0 skipped, worst lateness 68.7 µs; the relay lost 0 samples, held 0 times, BPF dropped 0; the breaker received the relay's GOOSE. Raw output: [00-spike-plant-defaults.txt](../../evidence/hw/2026-12-14-graviton/00-spike-plant-defaults.txt). So every run below uses the plant defaults (no `-s`, no `-a 8 -b 400`) unless a run fails with them; if it does, the failure is logged and the run is repeated with the QEMU arguments, labelled as such.

## Runs and pass rules

Evidence goes to `evidence/hw/2026-12-14-graviton/`, a `.json` and a `.txt` for each run. "Holds" means relay measurement holds (`sv.holds`), "lost" relay samples missing from the stream (`sv.lost`).

1. **Plant without the QEMU workarounds.** Pass: across every run below, the plant reports 0 skipped samples and the relays 0 lost samples and 0 holds. The plant's lateness (p50, p99, max) and the relay's BPF counters are reported as measured.
2. **Live scenario set.** `GT_EMULATED=no GT_REPEAT51=20 deploy/live-scenarios.sh <ip> <label>`: the five scenarios plus a sixth with 20 repeats of the 51 band fault. Pass: every scenario passes its own checks; every 51 repeat trips at the same operate time (the QEMU runs give 403.75 ms when no hold happened); holds 0. Instant and breaker failure times are reported as measured; the QEMU values were 6.0 ms, 10.25 ms and 160.25 ms.
3. **Latency.** A new runner, `deploy/live_latency.py`, applies the same instant fault (temporary 3PH at 20 %, the 50 element) 200 times. Reclaim time set to 1 s for this run only, so the relay is ready again sooner; nothing in the trip path depends on it. For each trip: sample to GOOSE at the relay (frame read to send returned), GOOSE hop (relay send returned to breaker frame read), breaker GOOSE to mechanism reply, and their sum. Reported as p50, p99 and max over the 200 trips. Run once with GOOSE unsigned and once signed (`-K`, HMAC SHA256), 200 trips each. The budget compared against is IEC 61850-5 transfer class TT6, 3 ms for a trip message. Pass: the runner completes 200 trips each way with no missed trip; the numbers are reported whatever they are.
4. **Hot standby.** `GT_STANDBY=1` with the default heartbeat window (`-H` not given: 8 samples for 20 ms), GOOSE signed. `GT_STANDBY_RUNS=10 GT_EMULATED=no deploy/live-scenarios.sh <ip> standby`: 10 runs with no kill, 10 with the active relay killed 150 ms into a timed fault. Pass: 20 of 20 runs right, including no unasked takeover in the no kill runs with the 20 ms window. Kill to first standby GOOSE reported as median, worst.
5. **Stakes, fair heartbeat window.** `deploy/live_stakes.py --emulated no --ifname ena0`, 10 runs per case. Cases A, B, D (kernel notice, no standby) once. Heartbeat only cases C and E with `--hb 8,20` and again with `--hb 8,50`. Before the heartbeat cases, a quiet baseline with each window: the pair runs with no fault and no kill for 5 minutes (changed from 10 before any stakes run, for time), and any takeover (`takeovers` in `redundancy`) is a false takeover, counted and reported. Pass rules are the ones in `deploy/live_stakes.py` (docs/notes/stakes.md). The 500 ms QEMU results stay in the README as earlier runs.
6. **Coordination.** `deploy/start-coord.sh <ip> ena0` with the plant defaults, `python3 deploy/live_coord.py <ip> --emulated no --ifname ena0`. Pass: 4 of 4 checks, grading margin at least 300 ms.
7. **Port matrix on aarch64.** `deploy/port-matrix.sh <ip> aarch64le ena0` on the full build, the rules unchanged from the x86_64 run. Reported as N of 47. Linux to QNX: only TCP 22 is open, so the 4 Linux client to QNX server pairs of `deploy/port-interop.sh` are not run. Instead, if it works, one MMS pair runs through an ssh tunnel (`ssh -L 10102:127.0.0.1:102`), labelled as through an ssh tunnel.
8. **MMS IED.** `GT_MMS=1 deploy/start.sh`, then `deploy/live_mms.sh` against the tunnel, labelled as through an ssh tunnel. Pass: the same checks as the QEMU run (browse, reads, refused write, trip report).
9. **Unit tests on the target.** The core unit tests (`test_relay`, `test_phasor`, `test_grid`, `test_comtrade`, `test_goose_auth`) and the 207 scenario suite (`gt_scenarios`) are cross built for aarch64le; run them on the target. Pass: same counts as the host run.

10. **False takeovers under load (added after runs 1 to 9, before it ran).** The question: what does the kernel death notice give that a fair heartbeat window does not? `deploy/live_load.py`: the hot standby pair (`GT_STANDBY=1 deploy/start.sh`, plant defaults, GOOSE unsigned) with no fault and no kill for 5 minutes under a fixed CPU load, once per configuration: H20 heartbeat only (`-W0 -H 8,20`), H50 heartbeat only (`-W0 -H 8,50`), K20 kernel death notice with the heartbeat hang check as shipped (`-H 8,20`), K1000 kernel death notice with the hang check at 1 s (`-H 8,1000`). The load is `tools/gt_load.c`: one thread at the relay's own priority 63 on the active relay's CPU (3), busy for 2, 5, 10, 20 and 30 ms in turn, once every 100 ms; and one at priority 61 on the housekeeping CPU 0, busy 50 ms of every 100 ms. No network load: only port 22 reaches the instance and the image has no traffic tool. Nothing dies, so every takeover is a false one. Reported per configuration: takeovers, stepdowns, whether both relays ended active, and the worst heartbeat lag (`lag_max`, samples). No pass rule; the counts are reported as measured. Expected, stated before the run: a hang check shorter than the longest burst (30 ms) takes over falsely whatever the death detection, so the difference the kernel notice makes is that it lets the hang check be long without slowing death detection.
11. **Fault duration on an instant fault, from runs 5a and 5b (no new run).** Cases D (kernel notice) and E (heartbeat only) of the stakes runs: fault to breaker open and kill to takeover for each window. Where the median differs, the extra time the fault current flowed and the extra I squared t per phase at the current R2 measured at its trip (`i_a` in its TRIP), computed by `tools/check_claims.py` from the files.

Not run here: the security policy attack runs (no secure boot on this image), the Linux to QNX raw Ethernet spike (no second machine on the same L2 network).

## Run log

Filled in as the runs happen.
