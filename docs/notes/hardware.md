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

## Second session: runs 12 to 16, written before any of them ran

The instance was restarted by the owner at a new address and booted with its clock at 1 January 1970. First step: set the clock to UTC from the host with `toybox date -u -s`, logged in runlog.txt (done at 15:11:33 UTC on 13 December 2026, before these runs). The binaries in /data/gridtrip were still there and are replaced by a fresh aarch64le build of this commit.

These runs answer an outside review: the kernel notice numbers on the landing came from different runs (54.75 ms with a 20 ms hang check, 0 false takeovers with a 1 s one, nobody killed a relay under load with a 1 s hang check); the shipped default (20 ms beside the kernel notice) failed under load like heartbeat only; the kernel notice does nothing for a relay that is hung but alive; and the run 10 load was placed at the relay's own priority on its own CPU.

Configurations for runs 13 and 14, R2 as the hot standby pair on the coordination feeder (`deploy/start-coord.sh`, plant defaults, GOOSE unsigned as in run 5): **K1000** kernel notice with `-H 8,1000`; **K100** kernel notice with `-H 8,100` (added by us: a candidate default, see run 12); **H20** heartbeat only `-W0 -H 8,20`; **H50** heartbeat only `-W0 -H 8,50`.

Load for runs 13 and 14, the run 10 load placed on this feeder: before each run, `gt-load -p 63 -b 2,5,10,20,30 -P 100` pinned to the CPU of whichever R2 relay is active (relay a's SV thread runs on CPU 1, relay b's on CPU 0), and `gt-load -p 61 -c 0 -b 50 -P 100`. Each run: bring the feeder back to normal with no load (as in run 5), start the load, wait 10 s with no fault (any takeover in those 10 s is a false one, counted per configuration), then apply the fault and act on whichever R2 relay is active at that moment, then stop the load once the run is read. So each configuration gets 20 runs × 10 s = 200 s of loaded quiet time per run type.

12. **Default hang check with the kernel notice.** The code default today is 8 samples for 20 ms with or without the kernel notice. The coordinator proposed 1 s for the kernel notice pair. Our reading of the code: with the kernel notice the hang check only matters for a relay that is alive but stuck (deaths are reported by the kernel), and a stuck R2 must be replaced before R1's backup trips, 857 ms after a timed fault beyond Q2, or the whole feeder goes dark. 1 s is longer than that. Rule, fixed now: after runs 13 to 15, the default with the kernel notice becomes 100 ms (`-H 8,100`) if K100 had 0 false takeovers in runs 13, 14 and 15; otherwise 1 s. Heartbeat only (`-W0`) keeps 20 ms. The code, docs/SPEC_RUNTIME.md and the README change after the runs, under that rule, and the aarch64 build is redone.
13. **Stakes under load, relay killed.** `deploy/live_stakes_load.py --mode kill`: for each configuration, a timed fault (`fault AG 0.75 0 0 perm`, as cases A and C) and an instant fault (`fault 3PH 0.6 0 0 perm`, as D and E), 10 runs each, the active R2 killed with SIGKILL at the fault's inception (`gt-failover -F`). Recorded per run: fault to clearing breaker open (model time), which breaker, homes dark, who tripped, kill to takeover and its reason (wall clock, hardware), and the false takeovers in the 10 s before the fault. No pass rule; reported as measured.
14. **Hang under load.** The same, with the active R2 frozen by SIGSTOP at the fault's inception instead of killed (`gt-failover -s`, added for this run: it sends SIGSTOP and times the standby's takeover the same way). The relay code has no hang hook, so SIGSTOP is the hang. After the fault is cleared and 1.5 s more, the frozen relay is killed so gt-keep restarts it (cleanup; its node cannot be read while it is stopped). Recorded: stop to takeover and its reason, fault to clearing, which breaker, homes dark, who tripped. Expected, stated now: the kernel notice does not see a stopped relay, so K1000 takes over about 1 s after the stop, after R1's backup on the timed fault, which would darken all 2,000 homes; K100, H20 and H50 should take over in about their window. For the instant fault we do not predict R1's behaviour. No pass rule; reported as measured, including results that go against the kernel notice.
15. **Load placement.** `deploy/live_load.py --load low`: run 10's pair and length (5 minutes, no fault, no kill), with the bursts (2 to 30 ms, every 100 ms) moved to priority 50 on the active relay's CPU (3), below every relay thread, and a second burst thread at priority 63 on CPU 0, a CPU no relay SV thread uses. Configurations H20, K100, K1000. The question: do false takeovers need a hog at or above the relay's priority on its CPU? Counts reported as measured.
16. **Console sessions on Graviton3.** `tools/gt-record/record.js` through an ssh tunnel to the panel (`ssh -L 8091:127.0.0.1:8091`, `--ssh` for relay b and the R2 event streams), with a new `--target` label: the eight sessions that need no second machine (five single relay, two coordination, standby kill), GOOSE signed for the coordination and standby stacks as before, plant defaults, the standby with the default hang check after run 12. The GOOSE attack session needs a host on the station bus and the secure image, so it stays the QEMU recording, labelled QEMU. index.json puts the Graviton3 sessions first and the app copy says where each was recorded.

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
| Second session: clock set again after the restart | 15:11 | target at 2026-12-13 15:11:33 UTC | runlog.txt |
| Runner check for 13 and 14 (not counted), K1000 timed fault, 1 kill and 1 hang | 15:17 | ran; output kept outside the evidence folder | runlog.txt |
| 13. Stakes under load, R2 killed, K1000 K100 H20 H50, 80 runs | 15:19 | 80 of 80 started, measured (below) | 13-stakes-load-kill.json, .txt |
| 14. Stakes under load, R2 frozen (SIGSTOP), K1000 K100 H20 H50, 80 runs | 15:54 | 80 of 80 started, measured (below) | 14-stakes-load-hang.json, .txt |
| 15. Load placement, H20 K100 K1000, 300 s each | 16:26 | 0 false takeovers in each | 15-load-placement.json, .txt |
| 12. Default changed under the rule, rebuilt, installed | 16:44 | relay b reads hb_ms 100 (kernel notice) and 20 (-W0) | runlog.txt |
| 16. Console sessions, eight on Graviton3 | 16:45 to 16:59:35 | 8 of 8 recorded, 0 lost samples and 0 holds in each; the recorder twice did not exit after writing (stopped by hand once, exited by itself at 21:49 the second time) | web/sessions, runlog.txt |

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

**7. Port matrix on aarch64.** 40 of 47 in the full run, 309 of 325 rules (x86_64 with the same six patches: 43 of 47; with patch 0007, 44). The four x86_64 failures fail here too. Three more failed: TLS server and client ("Certificate verification failed" in the client) and the log service server (journal read found no entries). The target's clock read 1 January 1970.

**7b. Clock set.** The first attempt did not set the clock (`date` here is toybox and rejected the format) and so proves nothing; it is in the run log. With `toybox date -u -s` the clock was set to 13 December 2026, 13:14 UTC, and the diagnostic run again. Deviation from the plan: `GT_MATRIX_ONLY` only skips the optional dependency cases, so this run covered 42 of the 47 examples, not just the planned ones. All 42 passed, 302 of 302 rules. The five skipped: the four that fail on x86_64 and the R-GOOSE publisher (passed in run 7). So the three aarch64 only failures were the unset clock. Run 7's 40 of 47 stays the count of the full run.

**11. Instant fault duration (from 5a and 5b).** With the 20 ms window there is no difference: the heartbeat standby took over 20 ms after the kill, before the 50 element's decision (14.5 ms after inception; the kill lands up to one cycle before the inception), so D and E both cleared at 54.75 ms. With the 50 ms window the instant fault cleared a median 85.5 ms after inception against 54.75 ms with the kernel notice: fault current flowed 30.75 ms longer, which at the 1,541 A R2 measured at its trip is about 73,000 A²s more per phase. The timed fault (300.5 ms either way) is not affected by either window.

**13. Stakes under load, R2 killed at the fault's inception.** 10 runs per row, the run 10 load on the active R2's CPU, 10 s of loaded quiet time before each fault. Fault to clearing breaker open is model time; kill to takeover is wall clock.

| Setting | Timed fault: cleared, homes dark | Instant fault: cleared, homes dark | Kill to takeover, median (range) | False takeovers in 200 s loaded |
|---|---|---|---|---|
| K1000 kernel notice, 1 s hang check | Q2 300.5 ms, 1,000 in 10 of 10 | Q2 54.75 ms median (54.75 to 62.75), 1,000 | 0.04 ms (0.03 to 22.85) | 0 |
| K100 kernel notice, 100 ms hang check | Q2 300.5 ms, 1,000 | Q2 54.75 ms (all 10), 1,000 | 0.04 ms (0.03 to 11.67) | 0 |
| H20 heartbeat only, 20 ms | Q2 300.5 ms, 1,000 | Q2 54.75 ms median (54.75 to 66.0), 1,000 | about 20 ms (see below) | 807 |
| H50 heartbeat only, 50 ms | Q2 300.5 ms, 1,000 | Q2 76.25 ms median (54.75 to 88.0), 1,000 | 49.42 and 50.06 ms (21.95 to 50.47) | 0 |

So under this load, with the relay killed at the fault, the kernel notice with a long hang check cleared both faults as fast as with no load, with 0 false takeovers. Not every kernel notice was instant under load: 5 of 40 took over 1 ms (1.44, 3.27, 11.67, 22.72 and 22.85 ms), and one of the two slowest cleared the instant fault at 62.75 ms. Our reading, not tested: the standby's watch thread runs on the housekeeping CPUs (0 and 1 on this 4 CPU machine), and the priority 63 bursts run on one of them. H20 cleared as fast as the kernel notice, but its pair was swapping roles the whole time (807 false takeovers in 200 s); in 6 of its 20 runs the takeover gt-failover timed was a later swap, 2.0 to 2.6 s after the kill, while the fault had already been cleared by the relay that was active, so its kill to takeover range is not meaningful. H50 had 0 false takeovers and cleared the instant fault a median 21.5 ms later than the kernel notice.

**14. Hang under load: R2 frozen with SIGSTOP at the fault's inception.**

| Setting | Timed fault | Instant fault | Stop to takeover, median | False takeovers in 200 s loaded |
|---|---|---|---|---|
| K1000 | R1 cleared, Q1 at 897.75 ms, **2,000 homes dark** in 10 of 10 | R1 cleared, Q1 at 585.5 ms, **2,000 homes dark** in 10 of 10 | 1000.06 and 999.91 ms | 0 |
| K100 | Q2 300.5 ms, 1,000 | Q2 128.88 ms median (97.0 to 136.0), 1,000 | 99.88 and 99.78 ms | 0 |
| H20 | Q2 300.5 ms, 1,000 | Q2 54.75 ms median (54.75 to 55.25), 1,000 | 19.89 ms (7 and 10 runs timed) | 1,052 |
| H50 | Q2 300.5 ms, 1,000 | Q2 80.0 ms median (54.75 to 88.5), 1,000 | 49.93 and 49.65 ms | 0 |

As stated before the run, the kernel notice does nothing for a relay that is alive but stuck: only the hang check sees it. With a 1 s hang check the standby took over 1 s after the freeze, after R1's backup had already opened Q1, so the whole feeder went dark on both faults: K1000 is the worst setting here for a hang. With 100 ms the timed fault was unaffected and the instant fault cleared a median 128.88 ms after inception, 74.13 ms later than a death (about 176,000 A²s more per phase at the 1,541 A R2 measured). Heartbeat only with 20 ms handled the hang fastest, at the price of 1,052 false takeovers in 200 s of load. In 3 of the H20 timed runs gt-failover saw no new takeover within 3 s (the pair was swapping roles); Q2 still cleared at 300.5 ms.

**15. Load placement.** The same bursts (2 to 30 ms every 100 ms) at priority 50 on the active relay's CPU, below every relay thread, and at priority 63 on CPU 0: 0 false takeovers in 5 minutes for H20, K100 and K1000; the worst lag was 4 samples (1 ms), against 81 to 122 samples in run 10. Both burst threads ran all 3,000 bursts. So the false takeovers of runs 10, 13 and 14 needed a thread at or above the relay's own priority on the relay's own CPU. A load at the relay's priority on its CPU is a misconfigured box; a lower priority load, even a busy one, does not stall the relay.

**12. Default hang check.** The rule was met: K100 had 0 false takeovers in runs 13 (200 s loaded), 14 (200 s loaded) and 15 (300 s). From this commit `gt-relay` uses 100 ms with the kernel notice and 20 ms with `-W0` when `-H` gives no window. Why not 1 s: run 14 shows a 1 s hang check leaves a frozen relay in place past R1's backup, and the whole feeder went dark in 20 of 20 hang runs. Why not 20 ms: runs 10, 13 and 14 show it takes over falsely when a thread at the relay's priority hogs its CPU. With 100 ms: deaths seen in 0.04 ms median under load, hangs in about 100 ms, 0 false takeovers under either load.

**16. Console sessions.** Recorded with `tools/gt-record/record.js --target "QNX OS 8.0.5 on AWS Graviton3" --emulated no` through an ssh tunnel to gt-panel (port 8080 on the target, 8091 here): the five single relay sessions (plant defaults, GOOSE unsigned), the two coordination sessions (GOOSE signed on both relays and both breakers) and the standby kill (GOOSE signed, the 100 ms default). Every session: 0 samples lost and 0 holds in every relay. The standby kill's relay b took over 123.9 µs after the kill (its first GOOSE, wall clock). The protection times on the sample clock match the QEMU recordings except the breaker times: temp-3ph-2km opens at 50.75 ms (51 ms under QEMU) and closes again at 639.25 ms (639.5); the coordination run opens Q2 at 299 ms (300) and Q1 at 887.75 ms with Q2 jammed (892). The GOOSE attack session needs a host on the station bus and stays the QEMU recording, labelled so. gt-panel now merges R2's and relay b's event streams itself, and the recorder also read them over ssh, so those sessions hold each R2 and relay b event twice; the console already keeps one of each, and the landing extractor now does too (`--side-events no` turns the recorder's copies off for later recordings).

