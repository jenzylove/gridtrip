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

7b. **Diagnostic, added after run 7 and before it ran.** Run 7 gave 40 of 47 on aarch64. The TLS client logged "Certificate verification failed", and the target's clock reads 1 January 1970 (the image boots with no time set), before the shipped certificates' start date; the log service journal read is time based too. So: set the target's clock to UTC from the host (`date`), then rerun only the cases of the examples that failed in run 7 apart from the routable GOOSE and SV ones and SNTP (which fail on x86_64 too): `GT_MATRIX_ONLY="tls_server_example tls_client_example server_example_logging iec61850_client_example_log" deploy/port-matrix.sh`. Rules unchanged. The run 7 count stays the coverage figure; this rerun only says whether the clock was the cause, and is reported as such.

Not run here: the security policy attack runs (no secure boot on this image), the Linux to QNX raw Ethernet spike (no second machine on the same L2 network).

## Run log

Times are UTC on 13 December 2026. The step log written by the run scripts: [runlog.txt](../../evidence/hw/2026-12-14-graviton/runlog.txt). The folder is named 2026-12-14 by mistake: every run in it was on 13 December 2026 UTC. runlog.txt starts at run 3a, 11:05:33 UTC, and ends with run 7b, 13:23:53 UTC; before it, the scenario set's JSON says it was generated at 11:05 UTC that day, and the plant spike was committed at 10:59 UTC that day. The name is kept so links keep working. Field names in the JSON that end in `_emulated` come from the shared runners; in these files `timing_note` says "Measured on hardware", and the numbers are hardware numbers.

| Run | Started | Result | Evidence |
|---|---|---|---|
| Spike, plant defaults, 60 s at rest | before 10:40 | holds (see above) | 00-spike-plant-defaults.txt |
| 2. Live scenario set, 20 repeats of the 51 fault | about 10:40, ended 11:05 | 6 of 6 pass; 20 of 20 at 403.75 ms, 0 holds | 02-scenarios.json, .txt |
| 3a. Latency, unsigned, 200 trips | 11:05 | 200 of 200 timed | 03-latency-unsigned.json, .txt |
| 3b. Latency, signed, 200 trips | 11:11 | 200 of 200 timed | 03-latency-signed.json, .txt |
| 4. Hot standby, default window, signed | 11:18 | 20 of 20 | 04-standby.json, .txt |
| 6. Coordination | 11:23 | 4 of 4 | 06-coordination.json, .txt |
| 5a. Stakes, 20 ms window, A to E, quiet baseline | 11:24 | 50 of 50 as expected, 0 false takeovers | 05-stakes-hb20.json, .txt |
| 5b. Stakes, 50 ms window, C and E, quiet baseline | 11:36 | 20 of 20 as expected, 0 false takeovers | 05-stakes-hb50.json, .txt |
| 9. Unit tests and suite on the target | 11:43 | 4 of 5 test programs pass, suite 194 of 207, 0 wrong; test_comtrade failed to start (/tmp is a link to /dev/shmem) | 09-unit-tests-on-target.txt |
| 8. MMS through an ssh tunnel | 11:43 | pass | 2026-12-13-mms-ssh-tunnel.json, .txt |
| 9, rerun of test_comtrade with TMPDIR | 12:00 | not run: ssh timed out (below) | runlog.txt |
| 9, rerun of test_comtrade with TMPDIR, access back | 12:28 | 138 checks, 0 failed | 09-unit-tests-on-target.txt |
| 10. False takeovers under load, H20 H50 K20 K1000, 300 s each | 12:29 | measured (below) | 10-load.json, .txt |
| 7. Port matrix, full build, aarch64 | 12:49 | 40 of 47 | 07-port-matrix.txt, .json, 07-port-raw |
| 7b. Clock set, rerun (first try did not set the clock) | 13:05, 13:14 | 42 of 42 run cases pass | 07b-port-clock-set.txt, .json, 07b-port-raw |

**Lost access at about 12:00.** The owner's public address changed from 102.89.75.221 to 102.89.75.194, and the instance's security group admits only the old one, so ssh timed out from then on. The instance itself was not touched. Runs 7 (port matrix) and 10 (false takeovers under load) and the test_comtrade rerun waited for access, which came back at about 12:27 once the security group admitted the new address.

## Results

**1. Plant without the QEMU workarounds: pass.** Every run used the plant defaults (timer pacing, one sample per frame, 4000 frames a second). Plant skipped 0 samples in every run; the relays lost 0 samples and held 0 times in every run; BPF dropped 0. In the scenario run 469 of 1,775,730 samples left more than 250 µs late, the worst 5.6 ms (p50 19 µs, p99 23 µs); the relay still saw no gap.

**2. Live scenarios: pass.** 6 of 6. Instant trips 6.0 ms and 10.25 ms, breaker failure 160.25 ms, the 51 repeat 403.75 ms in 20 of 20 with 0 held: the same model times as under QEMU, with none of the QEMU holds.

**3. Latency.** Per trip, on the target's ClockCycles, 200 trips each:

| | unsigned p50 / p99 / max (µs) | signed p50 / p99 / max (µs) |
|---|---|---|
| relay: SV frame read to GOOSE send returned | 45.5 / 64.3 / 67.1 | 52.6 / 72.9 / 77.9 |
| breaker: GOOSE frame read to mechanism reply | 23.0 / 39.7 / 50.2 | 28.8 / 52.9 / 56.2 |
| end to end: SV frame read at the relay to mechanism reply | 60.4 / 79.8 / 84.3 | 77.5 / 109.8 / 111.0 |

The GOOSE hop alone (breaker read minus relay send returned) came out negative at the median (minus 9.9 µs both ways): on one machine the breaker reads the frame through BPF before the relay's send call has returned. So the hop cannot be reported on its own, but the end to end figure is exact: the relay's send time cancels out of the sum. Against the 3 ms of TT6 the worst signed trip used 3.7 %. Not in these numbers: a cable and a switch between two boxes.

**4. Hot standby: pass.** 20 of 20 with the default 20 ms window, GOOSE signed. Kill to the standby's first GOOSE median 110.8 µs, 98.5 to 126.0 µs; kill to the death notice reaching the standby median 61.35 µs. The standby was never more than 5 samples behind.

**5. Stakes.** 20 ms window: A, B, C, D, E 10 of 10 each. Kernel notice and heartbeat both cleared the timed fault at 300.5 ms and the instant fault at 54.75 ms with 1,000 homes dark; no standby, R1 at 897.62 ms with 2,000 dark. Kill to takeover: kernel 0.05 ms median, heartbeat 19.66 ms (timed) and 20.02 ms (instant). 50 ms window: C and E 10 of 10 each, takeover 49.97 and 49.72 ms; timed fault still 300.5 ms, instant fault 85.5 ms (71.0 to 89.0). Quiet baselines, 5 minutes each with no load: 0 takeovers with either window.

**6. Coordination: pass.** 4 of 4, margin 597.25 ms (R2 260.25 ms, R1 857.5 ms).

**8. MMS through an ssh tunnel: pass.** 9 logical nodes, 47 data objects, write refused, trip report received.

**9. Unit tests on the target.** relay 1142, grid model 135, GOOSE authentication 51, phasors 16 checks, all pass; 207 scenarios: 194 pass, 0 fail, 13 not judged. test_comtrade failed at start: /tmp on this image is a link to /dev/shmem, where it cannot make its temp directory. Rerun with TMPDIR on /data: 138 checks, 0 failed. So all five test programs pass on the target, 1,482 checks.

**10. False takeovers under load.** Same load for every setting (priority 63 bursts of 2, 5, 10, 20, 30 ms every 100 ms on the active relay's CPU 3; priority 61, 50 ms of every 100 ms on CPU 0), 300 s each, no fault, no kill, plant 0 skipped throughout:

| Setting | False takeovers | Stepdowns | Both active at the end | Worst lag |
|---|---|---|---|---|
| H20 heartbeat only, 20 ms | 510 | 510 | no | 81 samples (20.25 ms) |
| H50 heartbeat only, 50 ms | 0 | 0 | no | 121 samples (30.25 ms) |
| K20 kernel notice, 20 ms hang check (as shipped) | 510 | 510 | no | 81 samples (20.25 ms) |
| K1000 kernel notice, 1 s hang check | 0 | 0 | no | 122 samples (30.5 ms) |

As expected before the run: the hang check, not the death detection, decides false takeovers, and any window shorter than the longest stall (30 ms here) fires. In H20 and K20 the last takeover came about 100 s into the 5 minutes; the log does not say why they stopped, and the count is what was measured. The worst lag where a takeover fired is capped by the window (lag tracking restarts at each takeover). What the kernel notice gives: K1000 had 0 false takeovers and still detects a death in 0.05 ms (run 5a), where a heartbeat only pair must pick a window: 20 ms gave 510 false takeovers here, 50 ms gave none but cleared an instant fault 30.75 ms later (run 11). The shipped default (`-H 8,20` beside the kernel notice) took over falsely as often as heartbeat only; on a loaded box the hang check should be set long.

**7. Port matrix on aarch64.** 40 of 47 in the full run, 309 of 325 rules (x86_64: 43 of 47). The four x86_64 failures fail here too. Three more failed: TLS server and client ("Certificate verification failed" in the client) and the log service server (journal read found no entries). The target's clock read 1 January 1970.

**7b. Clock set.** The first attempt did not set the clock (`date` here is toybox and rejected the format) and so proves nothing; it is in the run log. With `toybox date -u -s` the clock was set to 13 December 2026, 13:14 UTC, and the diagnostic run again. Deviation from the plan: `GT_MATRIX_ONLY` only skips the optional dependency cases, so this run covered 42 of the 47 examples, not just the planned ones. All 42 passed, 302 of 302 rules. The five skipped: the four that fail on x86_64 and the R-GOOSE publisher (passed in run 7). So the three aarch64 only failures were the unset clock. Run 7's 40 of 47 stays the count of the full run.

**11. Instant fault duration (from 5a and 5b).** With the 20 ms window there is no difference: the heartbeat standby took over 20 ms after the kill, before the 50 element's decision (14.5 ms after inception; the kill lands up to one cycle before the inception), so D and E both cleared at 54.75 ms. With the 50 ms window the instant fault cleared a median 85.5 ms after inception against 54.75 ms with the kernel notice: fault current flowed 30.75 ms longer, which at the 1,541 A R2 measured at its trip is about 73,000 A²s more per phase. The timed fault (300.5 ms either way) is not affected by either window.
