<p align="center">
  <img src="site/landing/favicon.svg" width="64" height="64" alt="GridTrip logo">
</p>

<h1 align="center">GridTrip</h1>

<p align="center"><b>A QNX 8.0 port of libiec61850, proven on real Arm hardware, and the grid protection relay built on it.</b></p>

<p align="center">
  <a href="https://github.com/jenzylove/gridtrip/actions/workflows/check.yml"><img src="https://github.com/jenzylove/gridtrip/actions/workflows/check.yml/badge.svg" alt="check"></a>
  <img src="https://img.shields.io/badge/QNX-8.0-1f6feb" alt="QNX 8.0">
  <img src="https://img.shields.io/badge/IEC_61850-GOOSE_%26_Sampled_Values-2ea043" alt="IEC 61850">
  <a href="LICENSE"><img src="https://img.shields.io/badge/licence-GPL--3.0-blue" alt="GPL-3.0"></a>
  <a href="https://gridtrip.vercel.app"><img src="https://img.shields.io/badge/live-gridtrip.vercel.app-ff4b3e" alt="Live site"></a>
  <a href="https://youtu.be/c7PPIGBO0R0"><img src="https://img.shields.io/badge/demo-2_min_video-ff0000?logo=youtube&logoColor=white" alt="Demo video"></a>
</p>

libiec61850 is the open IEC 61850 stack that substation devices speak. GridTrip ports it to QNX 8.0 with seven patches and runs its own examples on QNX: **44 of 47** pass, and the three that fail, fail on Linux too. On top of the port it builds a protection relay, the box in every substation that watches a power line and opens the breaker (the big switch) when the line shorts, and measures it on AWS Graviton3 against Linux on the same machine.

![GridTrip landing: a recorded fault on QNX, tripped in 10.25 ms](docs/img/hero.png)

### For judges: one screen

**The port:** a finished QNX 8.0 port of libiec61850, on real Arm hardware (AWS Graviton3) and x86_64, with a Linux comparison. 7 patches, applied at build time; **44 of 47** upstream examples pass on QNX 8.0 x86_64, and 4 of 4 Linux client to QNX server pairs pass. Every example that passes on Linux passes on QNX: the three that fail also fail on Linux, for three upstream causes: a length check that rejects the library's own R-GOOSE and R-SV frames, an example pair that never shares an APPID, and both programs of a pair binding UDP port 102 on one machine. With the length fix and a matching APPID, R-GOOSE and R-SV pass between QNX and Linux in both directions ([proposed diff and runs](evidence/port/2026-12-14-routable-goose-sv.txt)).<br>
**Hot standby on the kernel death notice:** the relay killed mid fault 10 times, the standby's first GOOSE 110.8 µs later and the trip at 403.75 ms every time; it takes over a median 0.05 ms after the kill, against 19.66 ms with heartbeats (no load); under CPU load 0 mistaken takeovers, against 510 with a 20 ms heartbeat window.<br>
**Signed GOOSE:** forged and replayed trips are refused; a real fault still trips.<br>
**0 samples skipped of 1,775,730** on Graviton3, and a signed trip from sample to breaker in 77.5 µs median.<br>
**Upstream:** [libiec61850#634](https://github.com/mz-automation/libiec61850/issues/634) (also explains FreeBSD report #474), the patches emailed to the maintainers as their README asks, [qnx-ports/build-files#380](https://github.com/qnx-ports/build-files/pull/380), [qnx/codelabs#139](https://github.com/qnx/codelabs/pull/139).<br>
**Why QNX, in five lines:**<br>
1. A dead relay is known a median 0.05 ms after the kill (no load) through the message passing it already uses, so the hang check can be long.<br>
2. The trip reaches the breaker faster on the same machine: 60.4 µs against 105.5 µs on Linux, unsigned.<br>
3. The security policy cages the front panel: 23 of 24 attacks refused (QEMU secure image).<br>
4. Every part is a resource manager: one checked door per process, readable with `cat`.<br>
5. The same microkernel has a certified variant (QNX OS for Safety 8.0); GridTrip itself is not certified.<br>
**Try it:** [apply your own fault in the browser](https://gridtrip.vercel.app/app/?sim), the relay core compiled to WebAssembly.<br>
**Links:** [demo video, 2 min](https://youtu.be/c7PPIGBO0R0) · [codelab](https://gridtrip.vercel.app/codelab/) · [port PR qnx-ports/build-files#380](https://github.com/qnx-ports/build-files/pull/380) · [upstream issue libiec61850#634](https://github.com/mz-automation/libiec61850/issues/634) · [evidence](evidence) · [checker](docs/CHECK.md) (`python3 tools/check_claims.py`)

## What it does

1. A fault lands on the line: a branch, an animal or a broken insulator shorts it.
2. GridTrip trips the breaker in 6 to 10.25 ms for a heavy fault, or on the IEC time curve for a lighter one.
3. After 0.5 s it closes the breaker again, because most faults on overhead lines are temporary.
4. If the fault is still there after two tries, it locks out and waits for a crew.
5. Two relays share the feeder: the one nearest the fault trips first, so only that section goes dark; the substation relay backs it up if its breaker sticks.
6. Kill the relay in the middle of a fault and a hot standby relay takes over in about a tenth of a millisecond; the trip still lands on time.
7. Trip messages are signed. A forged or replayed trip from the network is refused, and a taken over front panel cannot reach the breakers, the relays or the key.

**Why it matters.** In a substation a trip message gets 3 ms to cross the network (transfer class TT6, IEC 61850-5 Ed.2). In December 2016 the Industroyer malware cut power in Kyiv, and it carried an IEC 61850 module ([docs/PRD.md](docs/PRD.md), [Industroyer](https://en.wikipedia.org/wiki/Industroyer)). A relay must be fast, and it must keep working when the software around it is hostile.

**Who it is for.** A relay maker weighing QNX for its next protection device: GridTrip is a working reference for how the pieces map onto QNX (one resource manager per process, message passing to the breaker, a standby that learns of a death from the kernel, a security policy around the network facing panel), with the numbers measured on real hardware and on Linux beside it. A utility's protection or substation automation team, to test and teach: apply a fault, watch the trip, the record and the GOOSE on the wire, and attack it. And anyone porting IEC 61850 software to QNX: the libiec61850 port and its seven patches are the reusable part.

**What is missing for real use.** A certified OS (QNX OS for Safety, not the standard QNX 8.0 used here) and type testing of the relay itself (IEC 60255); real current and voltage inputs or merging units on a process bus with PTP time sync, instead of the plant model; IEC 61850 conformance testing; authenticated Sampled Values; the protection a transmission line needs beyond overcurrent (distance, differential); and redundant station networks (PRP or HSR). These are listed under [Scope of this build](#scope-of-this-build).

## Judges: start here

| Path | What you see | Sign in | Minutes |
|---|---|---|---|
| **A. Open the site** | [gridtrip.vercel.app](https://gridtrip.vercel.app) tells the story. [/app](https://gridtrip.vercel.app/app/) is the relay console playing back nine real runs, eight recorded on QNX OS 8.0.5 on AWS Graviton3 and the attack on QNX 8.0 under QEMU: a temporary fault, a lockout, a timed trip, a jammed breaker, a transformer inrush, the relay killed mid fault, two coordination runs and a forged trip attack. No setup. | None | 3 |
| **A2. Apply your own fault** | [/app/?sim](https://gridtrip.vercel.app/app/?sim) runs the relay core and grid model live in your browser: the same C files GridTrip runs on QNX ([src/core](src/core)), compiled to WebAssembly by [web/sim/build.sh](web/sim/build.sh) and stepped 4,000 samples a second in the same console. Pick a fault type, location and resistance, jam the breaker, energise a transformer. It trips like QNX: CI rebuilds it and [web/sim/check.mjs](web/sim/check.mjs) checks 10.25 ms, 403.75 ms and 404 ms against the Graviton3 runs. The QNX processes around the core (message passing, GOOSE on the wire, the standby, the security policy) are not in the browser. | None | 2 |
| **B. Run it live on QNX** | The full loop on QNX 8.0 x86_64 in QEMU, or on real hardware with the QNX OS 8.0.5 image on an AWS Graviton3 instance ([step 4b](#4b-or-real-hardware-qnx-on-aws-graviton)), the console at port 8080, and the attack tool against the security policy (QEMU secure image). Steps in [Build and run](#build-and-run). | QNX SDP 8.0 licence (free for non commercial use) | 45 |
| **C. Read the evidence** | Every number below links to the run that produced it, in [evidence/](evidence). | None | 10 |

<p align="center">
  <img src="docs/img/console-trip.png" width="49%" alt="Relay console: fault on the line, tripped by 50 in 10.25 ms">
  <img src="docs/img/console-lockout.png" width="49%" alt="Relay console: permanent fault, locked out after 2 tries">
</p>

## How it works

A model of the grid stands in for the real line. The relay cannot tell the difference: it gets the same network messages a substation sends, and every part of the loop is its own QNX process.

<p align="center">
  <img src="docs/img/architecture.svg" width="100%" alt="GridTrip architecture: gt-plant streams Sampled Values to relays R1 (with standby relay b under gt-keep) and R2; signed GOOSE trips go to the breaker IEDs for Q1 and Q2, which open the breakers over QNX message passing; every process serves a /dev/gridtrip node that the front panel reads inside the QNX security policy">
</p>

**The tour, one fault from start to finish**

1. **The grid model streams the line current 4000 times a second.** `sample_thread()` in [gt_plant.c](src/qnx/plant/gt_plant.c#L165) steps an 11 kV feeder model ([`gt_grid_step()`](src/core/grid.c#L769)) every 250 µs and sends each sample as an IEC 61850 Sampled Values frame over raw Ethernet, as a merging unit does.
2. **The relay reads every sample on a CPU of its own.** `sv_thread()` in [gt_relay.c](src/qnx/relay/gt_relay.c#L348) runs at priority 63, the highest in the system, and hands each sample to [`process_sample()`](src/qnx/relay/gt_relay.c#L178).
3. **The relay decides.** [`gt_relay_step()`](src/core/relay.c#L301) turns the last cycle into phasors ([`gt_dft_push()`](src/core/phasor.c#L38)) and runs five protection elements: 50 instant, 51 timed on the IEC curves ([`gt_iec_time_s()`](src/core/relay.c#L154)), inrush blocking, 50BF breaker failure and 79 auto reclose. It is plain C11 with no OS calls, so the host test suite runs the same code.
4. **A trip leaves on the same sample, signed.** `process_sample()` publishes the relay's command as GOOSE with [`gt_gpub_update()`](src/qnx/common/gt_goose.c#L134). Every frame passes through [`__wrap_Ethernet_sendPacket()`](src/qnx/common/gt_gauth.c#L78), which appends a 28 byte trailer: key id, counter and an HMAC SHA256 tag.
5. **The breaker IED checks the frame, then obeys it.** `goose_rx_thread()` in [gt_breaker.c](src/qnx/breaker/gt_breaker.c#L259) drops any frame that fails [`gt_gauth_check()`](src/qnx/common/gt_gauth.c#L94). On a trip, [`operate()`](src/qnx/breaker/gt_breaker.c#L159) calls [`plant_cmd()`](src/qnx/breaker/gt_breaker.c#L133), a QNX `MsgSend` to the breaker mechanism.
6. **The breaker opens and the relay hears it.** The mechanism server [`server_thread()`](src/qnx/plant/gt_plant.c#L343) opens the modelled breaker and replies. The plant then fires a QNX pulse to each breaker IED ([`MsgDeliverEvent`](src/qnx/plant/gt_plant.c#L258)), and the IED sends its new position back to the relay as GOOSE ([`brk_listener()`](src/qnx/relay/gt_relay.c#L381)).
7. **The relay recloses, or locks out.** [`ar_step()`](src/core/relay.c#L262) waits 0.5 s of dead time and sends a GOOSE close, because most faults on overhead lines are temporary. If the fault is still there after two tries, it locks out until an operator resets it.
8. **A standby relay covers a dead one.** Relay b computes every sample too but sends nothing. It holds a `MsgSend(WATCH)` on relay a ([`watch_thread()`](src/qnx/relay/gt_relay_peer.c#L196)); if relay a dies, the kernel fails that call at once and [`takeover()`](src/qnx/relay/gt_relay_peer.c#L76) starts relay b's GOOSE. [gt-keep](src/qnx/failover/gt_keep.c) restarts the dead relay as the new standby.
9. **Two relays share the feeder.** R2 at Q2 guards the far half of the line; R1 at the substation guards the near half and backs up the far one, on graded settings ([coord.h](src/core/coord.h)). The one nearest the fault trips first, and R1 backs up if Q2 sticks.
10. **Every process is also a file, and the panel only reads files.** Each process serves its `/dev/gridtrip/*` node through a QNX resource manager ([gt_rm.c](src/qnx/common/gt_rm.c)); the panel's [`api_state()`](src/qnx/panel/gt_panel.c#L511) reads them over HTTP. Every write first passes the security policy check ([`check()`](src/qnx/common/gt_secpol.c#L25)), and the panel runs as its own type under [gridtrip.policy](security/gridtrip.policy).

<p align="center">
  <img src="docs/img/loop.svg" width="100%" alt="The protection loop in the recorded run temp-3ph-2km: fault at 0 ms, trip at 10.25 ms, breaker open at 50.75 ms, fault cleared at 78.75 ms, reclose at 578.75 ms and closed again at 639.25 ms; or lockout after two tries">
</p>

The times above are from [temp-3ph-2km](web/sessions/temp-3ph-2km.json), recorded on QNX OS 8.0.5 on AWS Graviton3 and played back at [/app](https://gridtrip.vercel.app/app/).

## Measured, not guessed

Check every number yourself: `python3 tools/check_claims.py` ([what it does and its output](docs/CHECK.md)).

### QNX OS 8.0.5 on AWS Graviton3, real hardware

Run on 13 December 2026 on an AWS c7g.xlarge: 4 vCPU Graviton3 (Arm Neoverse V1), QNX OS 8.0.5 for aarch64. The c7g.xlarge is a virtual machine on the AWS Nitro hypervisor, not a bare metal instance. It is real Arm silicon running the real QNX OS 8.0.5, with no emulator in the path. The plant runs with its defaults: timer pacing, one sample per Sampled Values frame, 4000 frames a second, none of the QEMU workarounds. The whole loop runs on the one instance, so GOOSE and Sampled Values go out and come back through BPF on its network interface (`ena0`); no cable or switch is in these numbers. Wall clock times are on the target's own clock. The plan and pass rules were pushed before the runs: [docs/notes/hardware.md](docs/notes/hardware.md). The evidence folder is named 2026-12-14 by mistake: every run in it was on 13 December 2026 UTC, as [runlog.txt](evidence/hw/2026-12-14-graviton/runlog.txt) and the scenario set's own timestamp show. The name is kept so links keep working. Some field names in these JSON files end in `_emulated` (`relay_latency_us_emulated`, `plant_timing_emulated`, `kill_to_takeover_ms_emulated`). The names come from the runner scripts shared with the QEMU runs. How a file was measured is in its `timing_note` field, and in the Graviton3 runs it says measured on hardware (the runners were started with `--emulated no`).

| On Graviton3 | What it means | Evidence |
|---|---|---|
| **77.5 µs median, 111.0 µs worst, signed** | A trip from end to end: from the relay reading the Sampled Values frame that trips, through the signed GOOSE (HMAC SHA256), to the breaker mechanism's reply over QNX message passing, over 200 trips. Unsigned GOOSE: 60.4 µs median, 84.3 µs worst, 200 trips. A trip message gets 3 ms in transfer class TT6 for the network alone; this whole path, on one machine with no cable or switch, relay and breaker work included, took at most 3.7 % of it. The relay's own part (sample in to GOOSE out, unsigned) was 273 µs median under QEMU and 45.5 µs here. | [signed](evidence/hw/2026-12-14-graviton/03-latency-signed.txt), [unsigned](evidence/hw/2026-12-14-graviton/03-latency-unsigned.txt) |
| **110.8 µs from the kill to the standby's first GOOSE** | The active relay killed 10 times, each 150 ms into a timed fault, GOOSE signed: the hot standby's first GOOSE left a median 110.8 µs after the kill, worst 126.0 µs (6.4 ms median under QEMU). The trip landed at 403.75 ms in all 20 runs, kill or no kill. All 20 pass with the heartbeat window that was then the default, 20 ms: no standby took over unasked. The default beside the kernel notice is now 100 ms, after the runs below. | [standby runs](evidence/hw/2026-12-14-graviton/04-standby.txt) |
| **403.75 ms in 20 of 20, no holds** | The timed (51) fault repeated 20 times: every run tripped at 403.75 ms with no measurement hold, because no sample went missing (0 lost of the 1,775,293 the relay counted from when it started). Under QEMU 5 of 20 needed their held time taken out. | [scenario run](evidence/hw/2026-12-14-graviton/02-scenarios.txt) |
| **6 of 6 scenarios, same trip times** | Temporary fault and reclose, permanent fault and lockout, jammed breaker, inrush, load step, and the 51 repeat: all pass. Instant trips at 6.0 ms and 10.25 ms and breaker failure at 160.25 ms, the same model times as under QEMU. | [scenario run](evidence/hw/2026-12-14-graviton/02-scenarios.json) |
| **0 samples skipped of 1,775,730** | The plant on its timer, one sample per frame: it sent 1,775,730 and skipped none. The relay counted 1,775,293, because the start script starts the plant first and the relay after it, and the relay counts from the first frame it reads. Of those it lost none (no gap in the sample counter), held none, and BPF dropped none. 469 samples left more than 250 µs late, the worst 5.6 ms; each still reached the relay, which never had a gap to bridge. | [scenario run](evidence/hw/2026-12-14-graviton/02-scenarios.json) `end_state` |
| **300.5 ms, 1,000 homes dark, with either standby** | R2 killed at the inception of a fault beyond Q2, 10 runs each, with no load (run 5). With the kernel death notice the standby took over a median 0.05 ms after the kill; with heartbeats only, on a 20 ms window, a median 19.66 ms. Both cleared at 300.5 ms with 1,000 homes dark, because a 20 ms takeover still lands before the trip decision. No standby: R1 cleared at 897.62 ms and the whole feeder, 2,000 homes, went dark. Instant fault: 54.75 ms either way. With the 20 ms window and no load, the pair ran 5 minutes with no fault and took over 0 times unasked. With a 50 ms window the heartbeat standby took over a median 49.72 ms after the kill: the timed fault still cleared at 300.5 ms, but the instant fault cleared a median 85.5 ms after it started instead of 54.75 ms, so with no load fault current flowed 30.75 ms longer, about 73,000 A²s more per phase at the 1,541 A R2 measured. That pair also ran 5 minutes quiet with 0 takeovers, with no load. | [stakes, 20 ms window](evidence/hw/2026-12-14-graviton/05-stakes-hb20.txt), [50 ms window](evidence/hw/2026-12-14-graviton/05-stakes-hb50.txt) |
| **40 of 47 libiec61850 examples on aarch64** | The port's coverage run on the instance, with patches 0001 to 0006 (before the SNTP patch 0007) and the rules unchanged from x86_64 (43 of 47 there with the same six). The four that failed on x86_64 fail here too (R-GOOSE subscriber, both R-SV examples, SNTP), and three more fail here: the TLS server and client and the log service server. The image booted with its clock at 1 January 1970, before the TLS certificates' start date, and the log journal is read by time. With the clock set, a second run (meant for those cases only, but the filter skips only the optional dependency cases) covered 42 of the 47: all 42 passed, 302 of 302 rules. The five it skipped are the four that fail on x86_64 and the R-GOOSE publisher, which passed in the full run. | [full run](evidence/hw/2026-12-14-graviton/07-port-matrix.txt), [clock set rerun](evidence/hw/2026-12-14-graviton/07b-port-clock-set.txt) |
| **510 false takeovers against 0, under load** | The standby pair with no fault and no kill, 5 minutes per setting, under a fixed CPU load: a busy thread at the relay's own priority on the active relay's CPU (bursts of 2 to 30 ms, one every 100 ms) and one at priority 61 on CPU 0. A 20 ms hang window took over falsely 510 times, both heartbeat only and with the kernel notice beside the 20 ms hang check that was then its default. Each was fenced: 510 stepdowns, and neither setting ended with both relays active. A 50 ms heartbeat window: 0. The kernel notice with the hang check at 1 s: 0. The worst lag seen was 122 samples (30.5 ms), the longest burst. The same bursts at priority 50 on the relay's CPU, below every relay thread, and at 63 on a CPU no relay uses: 0 false takeovers with 20 ms, 100 ms and 1 s, worst lag 4 samples. So the false takeovers need a thread at or above the relay's priority on its own CPU, a misconfigured box; a busy lower priority load does not stall the relay. | [load run](evidence/hw/2026-12-14-graviton/10-load.txt), [placement](evidence/hw/2026-12-14-graviton/15-load-placement.txt) |
| **0.04 ms and 0 false takeovers, killed under load** | R2 killed at the inception of a fault beyond Q2 while the load above ran, 10 runs per fault and setting, with 10 s of loaded quiet time before each fault. With the kernel notice and the 100 ms hang check now shipped, the standby took over a median 0.04 ms after the kill; the timed fault cleared at 300.5 ms and the instant one at 54.75 ms, 1,000 homes dark, as with no load, and the pair took over falsely 0 times in 200 s. Not every notice was instant under load: 5 of the 40 kernel notice runs (100 ms and 1 s hang checks) took over 1 ms, the slowest 22.85 ms. Heartbeat only with 20 ms cleared as fast, but swapped roles 807 times in its 200 s; with 50 ms it took over falsely 0 times and the instant fault cleared a median 76.25 ms after inception, 21.5 ms later than with the kernel notice. With no load the same 50 ms window cost 30.75 ms (row above). Both took over about 50 ms after the kill, and the evidence does not explain why the loaded runs cleared sooner; the clearing times spread widely in both sets (71.0 to 89.0 ms with no load, 54.75 to 88.0 ms under load). | [killed under load](evidence/hw/2026-12-14-graviton/13-stakes-load-kill.txt) |
| **A hung relay: replaced in 100 ms, not 1 s** | The same runs with R2 frozen by SIGSTOP instead of killed: alive but stuck, which the kernel notice does not report. Only the hang check finds it. With a 1 s hang check the standby took over 1 s after the freeze, after R1 had backed up, so all 2,000 homes went dark in 20 of 20 runs (Q1 open at 897.75 ms on the timed fault, 585.5 ms on the instant one). With 100 ms the timed fault cleared at 300.5 ms with 1,000 homes dark, and the instant one a median 128.88 ms after inception, 74.13 ms later than for a killed relay; 0 false takeovers. Heartbeat only with 20 ms was fastest on a hang (54.75 ms) but took over falsely 1,052 times in 200 s; with 50 ms, 80.0 ms and 0 false takeovers. This is why the hang check beside the kernel notice now defaults to 100 ms. | [hung under load](evidence/hw/2026-12-14-graviton/14-stakes-load-hang.txt) |
| **597.25 ms grading margin** | Two relays on one feeder (0.3 s is the minimum), plant defaults, two Sampled Values streams: 4 of 4 checks pass. R2 trips at 260.25 ms, R1 backs up at 857.5 ms when Q2 is jammed or R2 is out. | [coordination](evidence/hw/2026-12-14-graviton/06-coordination.txt) |
| **1,482 checks and 194 of 207 on the target** | The core unit tests, cross built for aarch64 and run on the instance: relay: 1142, COMTRADE: 138, grid model: 135, GOOSE authentication: 51, phasors: 16, all pass. The 207 scenario suite: 194 pass, 0 wrong, 13 not judged, as on the desktop. COMTRADE failed on its first run, because /tmp on this image is a link to /dev/shmem where it cannot make its temp directory; it passed with TMPDIR set to a directory on disk. | [tests on the target](evidence/hw/2026-12-14-graviton/09-unit-tests-on-target.txt) |
| **9 logical nodes over MMS, through an ssh tunnel** | A Linux IEC 61850 client reached gt-ied on the instance through an ssh tunnel, since only port 22 is open: its browse listed 47 data objects in 9 logical nodes, had a settings write refused, and received the trip report for a 50 trip at 10.25 ms. | [MMS run](evidence/hw/2026-12-14-graviton/2026-12-13-mms-ssh-tunnel.txt) |

What changed from QEMU: the trip times on the sample clock are the same, as they should be; every wall clock number fell by one to two orders of magnitude; the QEMU workarounds (spin pacing, 8 samples per frame) are not needed; and the heartbeat comparison changed, see [Why QNX, the long version](docs/notes/why-qnx.md).

### Same hardware, Linux

The same relay, plant and breaker built for Ubuntu 26.04 and run on the same instance type (c7g.xlarge, Graviton3), on the stock kernel and on Ubuntu's PREEMPT_RT kernel, with the same runners, faults, counts and pass rules. The relay's C files are compiled unchanged; every QNX service (pulses, resource managers, message passing, the kernel death notice) is replaced by its nearest Linux form, listed in the plan, which was pushed before the first counted run: [docs/notes/linux-compare.md](docs/notes/linux-compare.md). Median / worst unless stated.

| Measure | QNX 8.0.5 | Ubuntu, stock kernel | Ubuntu, PREEMPT_RT | Evidence |
|---|---|---|---|---|
| Relay, sample in to GOOSE out, unsigned | 45.5 / 67.1 µs | 29.4 / 48.3 µs | 32.5 / 48.1 µs | [QNX](evidence/hw/2026-12-14-graviton/03-latency-unsigned.txt), [stock](evidence/linux/2026-12-13-graviton-ubuntu/stock/1-latency-unsigned.txt), [RT](evidence/linux/2026-12-13-graviton-ubuntu/rt/1-latency-unsigned.txt) |
| Relay, sample in to GOOSE out, signed | 52.6 / 77.9 µs | 34.4 / 44.3 µs | 37.0 / 48.5 µs | [QNX](evidence/hw/2026-12-14-graviton/03-latency-signed.txt), [stock](evidence/linux/2026-12-13-graviton-ubuntu/stock/2-latency-signed.txt), [RT](evidence/linux/2026-12-13-graviton-ubuntu/rt/2-latency-signed.txt) |
| Breaker, GOOSE to mechanism reply, unsigned | 23.0 / 50.2 µs | 66.6 / 95.8 µs | 91.0 / 116.8 µs | as above |
| Trip end to end, unsigned | 60.4 / 84.3 µs | 105.5 / 136.3 µs | 131.4 / 158.6 µs | as above |
| Trip end to end, signed | 77.5 / 111.0 µs | 101.6 / 166.5 µs | 129.5 / 184.2 µs | as above |
| Plant samples over 250 µs late, scenario run | 469 of 1,775,730, worst 5,557.9 µs | 0 of 2,298,192, worst 240.1 µs | 0 of 1,417,059, worst 129.0 µs | [QNX](evidence/hw/2026-12-14-graviton/02-scenarios.json), [stock](evidence/linux/2026-12-13-graviton-ubuntu/stock/5-scenarios.json), [RT](evidence/linux/2026-12-13-graviton-ubuntu/rt/5-scenarios.json) |
| Kill to the standby's first GOOSE, standard death notice (Linux: pidfd and socket, default 8 MB thread stacks) | 110.8 / 126.0 µs, 20 of 20 right | 19,495.25 / 20,517.9 µs, 15 of 20 right | 19,569.55 / 20,387.5 µs, 16 of 20 right | [QNX](evidence/hw/2026-12-14-graviton/04-standby.txt), [stock](evidence/linux/2026-12-13-graviton-ubuntu/stock/6-standby.json), [RT](evidence/linux/2026-12-13-graviton-ubuntu/rt/6-standby.json) |
| Kill to the standby's first GOOSE, pidfd and socket, 256 KB thread stacks | no such variant | 9,821.8 / 14,066.7 µs, 20 of 20 right | 9,175.65 / 11,480.1 µs, 20 of 20 right | [stock](evidence/linux/2026-12-13-graviton-ubuntu/stock/7-standby-256k.json), [RT](evidence/linux/2026-12-13-graviton-ubuntu/rt/7-standby-256k.json) |
| Kill to the standby's first GOOSE, robust mutex | no such variant | 126.75 / 157.2 µs, 20 of 20 right | 290.8 / 350.1 µs, 20 of 20 right | [stock](evidence/linux/2026-12-13-graviton-ubuntu/stock/8-standby-futex.json), [RT](evidence/linux/2026-12-13-graviton-ubuntu/rt/8-standby-futex.json) |
| False takeovers in 5 minutes under load, 20 ms and 1 s hang check | 510 and 0 | 1,254 and 0 | 1,288 and 0 | [QNX](evidence/hw/2026-12-14-graviton/10-load.txt), [stock](evidence/linux/2026-12-13-graviton-ubuntu/stock/9-load.txt), [RT](evidence/linux/2026-12-13-graviton-ubuntu/rt/9-load.txt) |
| Timer wake up, worst over 5 minutes (cyclictest; QNX: gt-cyclic, same priority, CPU, interval and length) | 22.8 µs | 79 µs | 34 µs | [QNX](evidence/hw/2026-12-14-plant-timer/Q1.json), [stock](evidence/linux/2026-12-13-graviton-ubuntu/stock/11-cyclictest.txt), [RT](evidence/linux/2026-12-13-graviton-ubuntu/rt/11-cyclictest.txt) |

Linux did some things better, and this says so plainly. It ran the relay's own work faster: 29.4 µs from sample in to GOOSE out against 45.5 µs on QNX, and its worst of 200 trips was below QNX's median when signed. Its test plant sent fewer late samples: none more than 250 µs late in 2.3 million, where QNX had 469 and one 5.6 ms stall. That stall is not the QNX timer. A cyclictest counterpart on QNX, at the same priority, CPU, interval and length, woke at worst 22.8 µs late in five minutes, against 79 µs on stock Ubuntu and 34 µs on PREEMPT_RT. The late samples come from the plant's Sampled Values send, a BPF write into QNX's network stack, which now and then blocks for a few milliseconds while the relay and breaker use the same stack. The plant alone sent 6 million samples with none late. The relay lost no sample. Details: [docs/notes/plant-timer.md](docs/notes/plant-timer.md). What QNX did better is the part the operating system does. A trip from the sample to the breaker mechanism's reply took 60.4 µs on QNX and 105.5 µs on stock Ubuntu, because the breaker's command to the mechanism is a QNX message pass (23.0 µs) against a Linux socket round trip (66.6 µs). And in the standby test with no load (QNX run 4, Linux run 6), the QNX kernel told the standby its partner was dead a median 0.06 ms after the kill, and the standby's first GOOSE left 110.8 µs after it. With Linux's standard notices, a pidfd or the held connection closing, and the default 8 MB thread stacks, the first GOOSE left about 19.5 ms after the kill. That is late enough that the 20 ms heartbeat fired first in 5 of 10 kills on the stock kernel (4 of 10 on PREEMPT_RT). The trip still landed at 403.75 ms in every Linux kill run, so the cost is a race over which detector fires, not a late trip. With 256 KB thread stacks the notice came sooner, about 9.8 ms median on the stock kernel. A robust shared mutex brings Linux to 126.75 µs, close to QNX, but that is a mechanism you have to know to build. Every trip on every system stayed far inside the 3 ms budget, and no sample was lost anywhere. Full table, hypotheses and caveats: [docs/notes/linux-compare.md](docs/notes/linux-compare.md).

### Earlier runs: QNX 8.0 x86_64 under QEMU

All these runs were made on 8, 12 and 13 December 2026 on QNX 8.0 x86_64 under QEMU. Trip times are counted on the relay's own sample clock (model time), which does not depend on the host. Wall clock delays measured under QEMU are marked **emulated**: they show the loop works, not how fast QNX is on hardware.

| Number | What it means | Evidence |
|---|---|---|
| **1,000 homes dark, not 2,000** | The mid line relay R2 killed at the inception of a fault beyond its breaker, 10 times each way. With a hot standby told of the death by the QNX kernel, the standby took over a median 28.14 ms after the kill (wall clock, emulated) and Q2 opened a median 310.12 ms after the fault (model time): the 1,000 homes beyond Q2 went dark, the 1,000 before it kept their power. With no standby, the substation relay backed up and Q1 opened a median 905.0 ms after the fault, and all 2,000 homes went dark. A standby that only watches heartbeats, with a 500 ms timeout, needed a median 508.83 ms from the kill to take over. Home counts are illustrative. | [stakes runs](evidence/live/2026-12-13-stakes.json), [plan and results](docs/notes/stakes.md) |
| **Trip unchanged with the relay killed** | The active relay was killed 150 ms into a timed fault, 10 times. The hot standby relay took over (median 6.4 ms from the kill to its first GOOSE, worst 24.07 ms, emulated, in these 10 runs) and the trip still landed at 403.75 ms every time, the same as the 10 runs with no kill. One thing we did not ask for: after no kill run 2, relay b became the active relay on its own. Run 2 still tripped on time, the log does not keep the trigger, and the likely cause is relay b's heartbeat watchdog firing on a QEMU stall. So 9 of the 10 no kill runs pass every check. | [standby runs](evidence/live/2026-12-12-standby.json) |
| **At least 588.75 ms grading margin** | Two relays on one feeder (0.3 s required). A fault beyond the mid line breaker: only the downstream relay trips (258.5 to 260.25 ms: 258.5 in the recording, 260.25 in the live runs) and the first half of the line keeps its power. With that breaker jammed, the substation relay backs up 588.75 to 597 ms later: at 847.25 ms in the recording played at /app, at 857.25 ms in the live run. 285 of 285 coordination cases pass offline. | [live runs](evidence/live/2026-12-12-coordination.json), [recorded runs](web/sessions), [suite](evidence/host/2026-12-12-coordination.jsonl) |
| **15 of 15 bad frames refused: 9 forged, 6 replayed** | GOOSE authentication (HMAC SHA-256, replay counter). Forged trips with no MAC, a stale MAC or a made up key, and replays of a real trip, sent from another machine: the breaker refused all 15 frames and stayed closed. Real trips still worked, about 30 µs added per hop (emulated). | [auth run](evidence/security/2026-12-12-goose-auth.txt) |
| **403.75 ms timed, 20 of 20 once holds are taken out** | A fault in the timed (51) band, repeated 20 times live on QNX. 15 of 20 tripped at 403.75 ms: the IEC standard inverse curve's 382.9 ms plus about one power cycle to measure. The other 5 were delayed by QEMU pausing the guest; the relay held, as a real relay does on missing data, and tripped later, up to 729.75 ms. Take each run's held time out and all 20 of 20 match 403.75 ms. Each run's held time is in the file. | [hold run 1](evidence/live/2026-12-08-qemu-hold-run1.json), [hold run 2](evidence/live/2026-12-08-qemu-hold-run2.json) |
| **6.0 ms and 10.25 ms** | Instant (50) trips on heavy faults: 6.0 ms on the temporary fault and 10.25 ms on the jammed breaker fault, the same value in each of the 5 live runs. | [all five live runs](evidence/live) |
| **160.25 ms** | Breaker failure (50BF): the feeder breaker is jammed, so the relay trips the breaker upstream. 160.25 ms in 4 of the 5 live runs, 165.5 ms in the first. | [evidence/live](evidence/live) |
| **27 of 27** | Live scenarios passed on QNX across five runs: temporary fault and reclose, permanent fault and lockout, jammed breaker, inrush that must not trip, load step that must not trip, and the 51 repeat. | [evidence/live](evidence/live) |
| **194 of 207, 0 wrong** | Fault scenarios judged right by the closed loop suite on a desktop. The other 13 sit within 10% of a pickup and are reported, not judged. | [host run](evidence/host/2026-12-13-host-tests.txt), [build log](docs/BUILD_LOG.md) |
| **1,482 checks** | Unit tests of the relay core on a desktop: relay 1142, COMTRADE 138, grid model 135, GOOSE authentication 51, phasors 16. All pass. | [host run](evidence/host/2026-12-13-host-tests.txt) |
| **23 of 24** | Attacks from a taken over front panel refused with the whole system under the QNX security policy: forging trips, operating either breaker, changing either relay, killing or signalling a relay, faking the relays' heartbeat, reading the GOOSE key, raising priority, spawning. The one let through, pinning itself to a relay's CPU, never made the relay stand still. | [full system attack run](evidence/security/2026-12-12-attack-full.txt), [docs/SECURITY.md](docs/SECURITY.md) |
| **0 ms vs 1996 ms** | A hostile process spinning for 2 s on the relay's own CPU. Policy on (the panel capped at priority 39): the relay never stood still, in 5 of 5 runs. Policy off (the attacker running as root at the relay's own priority, 63): the relay stood still for 1996 ms. | [attack run](evidence/security/2026-12-12b-attack.txt), [docs/SECURITY.md](docs/SECURITY.md) |
| **1,314,619 frames, 0 dropped by the filter** | Raw Ethernet frames the relay's packet filter took in during hold run 2 with none dropped at the filter. In the same run the QEMU host paused the guest often, so 47,806 samples never arrived and the relay held 1,200 times (35.8 s in total); every hold is counted in the file. | [hold run 2](evidence/live/2026-12-08-qemu-hold-run2.json) |
| **Within 0.1 A** | At rest, the relay's reading of the line against the grid model's own value (about 262.4 A). | [hold run 2](evidence/live/2026-12-08-qemu-hold-run2.json) `end_state` |
| **273 µs median, 1571 µs p99 (emulated)** | From the Sampled Values frame arriving to the GOOSE trip leaving, over 118 trip and close messages. | [hold run 2](evidence/live/2026-12-08-qemu-hold-run2.json) `relay_latency_us_emulated` |
| **425 µs max (emulated)** | From the breaker hearing the GOOSE trip to the breaker mechanism replying over QNX message passing, 60 operations. | [hold run 2](evidence/live/2026-12-08-qemu-hold-run2.json) `goose_to_plant_us` |
| **9 logical nodes, trip report over MMS** | A standard IEC 61850 client (libiec61850 built for Linux, across the network) connected to the relay on QNX over MMS, browsed 9 logical nodes and 47 data objects, read the breaker position and the settings, had a settings write refused, enabled a report, and received the relay's 50 operate (PIOC1.Op), the breaker open (XCBR1.Pos), the reclose and the breaker closed again as reports. | [MMS run](evidence/live/2026-12-13-mms.txt), [summary](evidence/live/2026-12-13-mms.json) |
| **459 of 459, 39 examples** | libiec61850 build steps for each architecture in the default build, and the example programs built for QNX (705 of 705 steps and 47 examples in the full build). | [build](evidence/port/2026-12-13-build.txt), [spike 1](docs/spikes/01-libiec61850-qnx-build.md), [aarch64le build](evidence/build/2026-12-12-aarch64le.txt) |

### What it saves

On Graviton3, with the heartbeat window a real relay pair would use (20 ms), the two kinds of standby tie: both clear the fault beyond Q2 with 1,000 homes dark, and only the no standby case darkens all 2,000 (the Graviton3 table above). The table below is the earlier QEMU run, where the heartbeat window had to be 500 ms to ride out guest stalls, and there the heartbeat standby was slower to clear. The same faults on the two relay feeder (1,000 homes before Q2, 1,000 beyond it, illustrative), with R2 killed at the fault's inception, 10 live runs each on QNX under QEMU. **When** is the median from the fault to the clearing breaker opening (model time).

| Case | Who trips | When | Homes dark |
|---|---|---|---|
| Timed fault, standby told by the kernel | R2's standby | 310.12 ms | 1,000 in 10 of 10 |
| Timed fault, standby on heartbeats only | R2's standby | 540.75 ms | 1,000 in 10 of 10 |
| Timed fault, no standby | R1 at the substation | 905.0 ms | 2,000 in 10 of 10 |
| Instant fault, standby told by the kernel | R2's standby | 63.0 ms | 1,000 in 10 of 10 |
| Instant fault, standby on heartbeats only | R2's standby, and R1 too in 1 run | 527.88 ms | 1,000 in 9, 2,000 in 1 |

Kill to takeover is a different measure (wall clock from the kill, emulated), median: 28.14 ms (timed fault) and 12.22 ms (instant fault) with the kernel notice, 508.83 ms and 495.94 ms on heartbeats only. The homes beyond Q2 hold the fault, so they stay dark until it is repaired. When R1 trips, the 1,000 homes before Q2 stay dark too, until a crew opens Q2 and closes Q1 by hand. Two runs were slowed by QEMU freezing the guest (one at 1330 ms, one at 1145 ms); every run, and why, is in [docs/notes/stakes.md](docs/notes/stakes.md).

## Why QNX, and what is not QNX

The trip times above are not a QNX result. They come from the protection logic and the relay's sample clock, and the same core on Linux trips within a quarter millisecond (one sample) of QNX: 10.25 ms instant on both, 403.5 ms timed on Linux against 403.75 ms on QNX, where the Linux fault starts at 90 degrees instead of 0 ([Linux run](evidence/host/2026-12-13-linux-same-faults.txt)). What QNX gives the relay is the part around the logic. Five points, each one measured, and each one still true after the same relay ran on Linux on the same machine ([Same hardware, Linux](#same-hardware-linux)):

1. **A dead relay is known a median under a tenth of a millisecond after it dies, so the hang check can be long.** Why not QNX's slm or server-monitor? They restart or report a process after it dies, and GridTrip needs that too: gt-keep restarts the killed relay as the new standby, a job slm could take in a production image. But a fault cannot wait for a restart, so the standby itself must learn of the death the moment it happens. The standby holds a blocked `MsgSend` on the active relay, the same message passing the relay already uses, and the kernel fails that call when the relay dies. Median kill to takeover: 0.05 ms with no load (run 5), 0.04 ms under CPU load (run 13). Deaths need no timeout, so the hang check that catches a frozen relay can sit at 100 ms: 0 mistaken takeovers under load, where a 20 ms heartbeat took over by mistake 510 times in 5 minutes (run 10) and 807 times in 200 s (run 13). On Linux the standard notices, a pidfd or a socket closing, came about 19.5 ms after the kill. Linux needs a purpose built mechanism, a robust shared mutex, to match QNX (126.75 µs).
2. **The trip reaches the breaker faster on the same machine.** 60.4 µs median against 105.5 µs on stock Ubuntu, unsigned, because the breaker's command to the mechanism is one QNX message pass (23.0 µs against a 66.6 µs Linux socket round trip).
3. **The security policy cages the front panel.** Each process runs as its own secpol type, and `procnto -P 40` caps what the panel can reach below the relay's priority: 23 of 24 attacks from a taken over panel were refused. To be exact about who refused them: 11 were the kernel enforcing the policy (channel connects, spawn, physical memory, setuid, type switch, signals, priority), 8 were GridTrip's own resource managers checking their secpol permissions (relay settings and reset, breaker operate, plant commands), 3 were system resource managers (io-sock and the file system), and 1 is a scheduling outcome: the panel spun on the relay's CPU and the relay, above the cap, never stood still. This ran on the QEMU secure image; the Graviton3 image does not boot in secure mode.
4. **Every part is a resource manager.** Relay, breaker and plant each serve one `/dev/gridtrip/*` node. That node is the one checked door into the process: every write passes a permission check before it changes anything, and anyone can read the relay with `cat /dev/gridtrip/relay`.
5. **The same microkernel has a certification path.** QNX states that QNX OS for Safety 8.0 "is certified by TUV Rheinland" to ISO 26262 ASIL D, IEC 61508 SIL3, IEC 62304 Class C and ISO/SAE 21434 ([QNX OS and OS for Safety](https://qnx.software/en/software/products-and-solutions/qnx-os-and-os-for-safety)). GridTrip runs on standard QNX 8.0, not on the safety variant, and GridTrip is not a certified relay. The point is the path: a relay built this way can move to a certified OS with the same architecture. The Ubuntu it was compared with has no such certificate.

What Linux did better, plainly: it ran the relay's own math faster (29.4 against 45.5 µs) and its test plant sent fewer late samples (0 samples over 250 µs late, against 469 on QNX). Those come from the plant's network send blocking in QNX's network stack when the relay and breaker share it, not the timer: QNX had the steadiest timer of the three, 22.8 µs worst wake against 79 µs stock and 34 µs PREEMPT_RT. Every trip on both stayed far inside the 3 ms budget.

The long version, with the heartbeat trade offs, the hang check default and the QEMU runs: [docs/notes/why-qnx.md](docs/notes/why-qnx.md).

## QNX evidence

Each QNX feature is there for one outcome. Every row names the file and function, and the output that shows it running.

| QNX feature | Where in the code | Output that shows it |
|---|---|---|
| **Message passing** (`name_attach`, `MsgReceive`, `MsgReply`, `MsgSend`) | Breaker mechanism server: `server_thread()` in [gt_plant.c#L343](src/qnx/plant/gt_plant.c#L343) calls `name_attach("gridtrip/plant")`. Client: `plant_cmd()` in [gt_breaker.c#L133](src/qnx/breaker/gt_breaker.c#L133) calls `MsgSend`. Message types in [gt_msg.h](src/qnx/common/gt_msg.h). | Breaker `ops` in every live run (hold run 2: 32 opens, 28 closes, 0 failed) and `goose_to_plant_us`. Attack S2.1 in [attack.txt](evidence/security/2026-12-08-attack.txt) shows the same channel refused to the panel. |
| **Pulses and events** (`MsgRegisterEvent`, `MsgDeliverEvent`, `MsgSendPulse`, `MsgReceivePulse`) | `plant_thread()` in [gt_breaker.c#L188](src/qnx/breaker/gt_breaker.c#L188) registers a pulse with `MsgRegisterEvent`; `sample_thread()` in [gt_plant.c#L258](src/qnx/plant/gt_plant.c#L258) fires it with `MsgDeliverEvent` on each breaker change. `process_sample()` in [gt_relay.c#L178](src/qnx/relay/gt_relay.c#L178) wakes the event and record threads with `MsgSendPulse`, never blocking. GOOSE retransmission in [gt_goose.c](src/qnx/common/gt_goose.c). | Event streams and COMTRADE records in the live runs: hold run 2 wrote 37 records, 0 missed (`relay_records`). |
| **Resource managers** (`resmgr_attach`, `iofunc`, `dispatch`) | `gt_rm_create()`, `attach()`, `io_read()`, `io_write()`, `io_notify()` in [gt_rm.c](src/qnx/common/gt_rm.c). Nodes `/dev/gridtrip/relay` and `/dev/gridtrip/events` at [gt_relay.c#L878](src/qnx/relay/gt_relay.c#L878), `/dev/gridtrip/plant` at [gt_plant.c#L665](src/qnx/plant/gt_plant.c#L665), `/dev/gridtrip/breaker` in gt_breaker.c. | The live runner ([deploy/live_scenarios.py](deploy/live_scenarios.py)) drives and judges every scenario with `echo ... > /dev/gridtrip/plant` and `cat /dev/gridtrip/relay`. The JSON in [evidence/live](evidence/live) is what those files returned. |
| **Real time priorities** (`SCHED_FIFO`, priority inheritance) | `gt_thread_start()` and `gt_mutex_init_pi()` (`PTHREAD_PRIO_INHERIT`) in [gt_rt.c#L91](src/qnx/common/gt_rt.c#L91). Relay threads at [gt_relay.c#L901](src/qnx/relay/gt_relay.c#L901): sample 63, GOOSE in 62, retransmit 61, record writer 10. Plant sample 60, breaker 62 and 61. | Attack S3.4: a panel spinning at its cap of 39 on the relay's CPU never made the relay stand still in 5 of 5 runs; at 63 with the policy off the relay stood still for 1996 ms ([attack run](evidence/security/2026-12-12b-attack.txt)). |
| **Runmasks** (CPU pinning) | `gt_thread_pin_self()` with `ThreadCtl(_NTO_TCTL_RUNMASK)` in [gt_rt.c#L80](src/qnx/common/gt_rt.c#L80); On 4 or more CPUs, `gt_housekeeping_cpus()` keeps every other thread off the two real time CPUs ([gt_rt.c#L61](src/qnx/common/gt_rt.c#L61)). Relay `-c` and plant `-c` pick the CPU. | Attack S3.3 and S3.4 in [attack.txt](evidence/security/2026-12-08-attack.txt) find the relay's sample thread on CPU 1, the last CPU of the 2 vCPU target. |
| **High resolution timer and spin pacing** (`timer_create`, `SIGEV_PULSE`, `TIMER_TOLERANCE`, `ClockCycles`) | `sample_thread()` in [gt_plant.c#L165](src/qnx/plant/gt_plant.c#L165): a `CLOCK_MONOTONIC` timer delivering a pulse every 250 µs, set to 1 ns tolerance so it fires between system ticks; or `-s` spin mode, busy waiting on `ClockCycles()` on a CPU of its own. | `gt-plant -i vtnet0 -s` in the process list of every hold and spin run, with `plant_timing_emulated` (wake, step, send) in [evidence/live](evidence/live). |
| **io-sock and BPF raw Ethernet** | Port patches [0004](port/patches/0004-ethernet-bsd-cloning-bpf-device-VLAN-aware-filter-fixes.patch) and [0005](port/patches/0005-ethernet-bsd-larger-BPF-buffer-and-drop-counters.patch). `gt_l2_open()` and `gt_l2_stats()` (`BIOCGSTATS`) in [gt_goose.c](src/qnx/common/gt_goose.c); `sv_setup()` in gt_plant.c; `sv_thread()` in [gt_relay.c#L348](src/qnx/relay/gt_relay.c#L348). | `bpf_received` 1,314,619 and `bpf_dropped` 0 in [hold run 2](evidence/live/2026-12-08-qemu-hold-run2.json); host `tcpdump` captures in [spike 2](docs/spikes/02-raw-ethernet-goose-sv-on-qnx.md). |
| **slog2** | `gt_log_init()` with `slog2_register()` in [gt_rt.c#L129](src/qnx/common/gt_rt.c#L129), one buffer set per process; panel at [gt_panel.c#L125](src/qnx/panel/gt_panel.c#L125). | `slog2info -b gt_relay` lines showing a refused lockout reset in [attack.txt](evidence/security/2026-12-08-attack.txt). |
| **Security policy** (secpol types, `on -T`, `secpol_check_permission`) | [security/gridtrip.policy](security/gridtrip.policy): one type per process, two channel types for the plant, permission classes `gt_relay { settings reset }` and `gt_breaker { operate }`. `check()` calls `secpol_get_permission()` and `secpol_check_permission()` in [gt_secpol.c#L25](src/qnx/common/gt_secpol.c#L25), hooked into every write with `gt_rm_set_gate()` ([gt_relay.c#L881](src/qnx/relay/gt_relay.c#L881), [gt_breaker.c#L422](src/qnx/breaker/gt_breaker.c#L422)). Processes start with `on -T <type> -u <uid>` in [deploy/start-secure.sh](deploy/start-secure.sh). Attack tool: [gt_attack.c](src/qnx/attack/gt_attack.c). | 23 of 24 attacks refused (full system), `secpolmonitor -apO` kernel denials, and the full loop tripping at 403.75 ms under the policy, all in [attack.txt](evidence/security/2026-12-12-attack-full.txt). |
| **Priority cap** (`procnto -P`) | mkqnximage option [security/mkqnximage/opt_maxprio](security/mkqnximage/opt_maxprio) boots `procnto -P 40`. | `procnto-smp-instr ... -P 40` and "highest priority it can get: 39" in [attack.txt](evidence/security/2026-12-08-attack.txt). |
| **mkqnximage QEMU images** | Normal image (below) and secure image [deploy/build-secure-image.sh](deploy/build-secure-image.sh). | `uname`: `QNX noname 8.0.0 ... x86pc x86_64` at the top of every file in [evidence/live](evidence/live). |
| **IEC 61850 MMS server** (libiec61850 `IedServer` over io-sock TCP, a resource manager client, its own secpol type) | [gt_ied.c](src/qnx/ied/gt_ied.c): `build_model()` builds the relay's model with the dynamic model API; `poll_once()` reads `/dev/gridtrip/relay` and `/dev/gridtrip/breaker`; `events_thread()` blocks on `/dev/gridtrip/events` so a trip report leaves on the TRIP event. Type `gt_ied_t` in [gridtrip.policy](security/gridtrip.policy). | libiec61850's own `mms_utility` and [gt_mms_client.c](tools/gt_mms_client.c) on Linux browse the relay and receive the trip report: [MMS run](evidence/live/2026-12-13-mms.txt). |
| **Hardened binaries** (`qchecksec` from the SDP) | Default QNX toolchain flags through [port/cmake](port/cmake); nothing turned off. | All 10 binaries that ran on the Graviton3 instance, copied back and checked: full RELRO, stack canary, PIE and NX on every one, no RPATH or RUNPATH. FORTIFY reads unknown: the build does not set `_FORTIFY_SOURCE`. [qchecksec run](evidence/hw/2026-12-14-graviton/16-qchecksec.txt) |
| **Device memory** (`mmap_device_memory`) | `gpio_init()` in [gt_breaker.c#L78](src/qnx/breaker/gt_breaker.c#L78) drives Raspberry Pi 4 GPIO lamps with `-g`. | Builds for aarch64le ([aarch64le build](evidence/build/2026-12-12-aarch64le.txt)); not run on Pi hardware. |

## Talk to it like a real relay

Every real relay is also an IED that SCADA reads over MMS (IEC 61850-8-1). GridTrip's is `gt-ied`, the ported library's MMS server in a process of its own: it reads the relay and the breaker through their QNX resource managers, so the relay's sample thread is untouched, and it is read only (no settings writes, no breaker control over MMS). Start it with the stack and point any IEC 61850 client at port 102:

```sh
GT_MMS=1 GT_PLANT_ARGS="-s -a 8 -b 400" deploy/start.sh <ip>   # gt-ied beside the relay
deploy/live_mms.sh <ip>                                         # a Linux IEC 61850 client: browse, read, report, fault, trip report
```

What the client saw on QNX 8.0 ([transcript](evidence/live/2026-12-13-mms.txt)):

```
IDENTIFY vendor "GridTrip" model "gt-ied" revision "1.0"
  logical device GTRELAY01LD0
    LLN0     NamPlt Beh Health Mod  [data set Events]  [report EventsRCB01]  [report EventsRCB02]
    PIOC1    OpDlTmms StrVal Beh Health Mod Op Str
    PTOC1    StrVal TmACrv TmMult Beh Health Mod Op Str
    RREC1    AutoRecSt Beh Health Mod Op ShotCnt
    XCBR1    Pos Beh Health Mod OpCnt          (and LPHD1, MMXU1, RBRF1, XCBR2)
  GTRELAY01LD0/PIOC1.StrVal.setMag.f [SP]      3000.000000
WRITE PTOC1.StrVal.setMag.f = 1.0 A: refused by the server (read only)
FAULT applied on the target: echo 'fault 3PH 0.2 0 0 temp' > /dev/gridtrip/plant
    PIOC1.Op[ST]     data-change {true,true,false,false,...}   OPERATE
    XCBR1.Pos[ST]    data-change {01,...}                       breaker open (off)
    RREC1.Op[ST]     data-change {true,...}                     RECLOSE
    XCBR1.Pos[ST]    data-change {10,...}                       breaker closed (on)
```

The relay tripped by 50 in 10.25 ms of model time, as in every other run; the trip report reached the client across the QEMU bridge. The same run on the secure image, with gt-ied under its own security type `gt_ied_t` (TCP 10102 there, since io-sock keeps ports below 1024 for root), passed the same way: [secure run](evidence/live/2026-12-13-mms-secure.txt). Model, design choice and security type: [docs/SPEC_RUNTIME.md](docs/SPEC_RUNTIME.md) ("gt-ied").

## The port

**Category: Open-Source Contribution & Ports.** Upstream: [mz-automation/libiec61850](https://github.com/mz-automation/libiec61850) by MZ Automation (GPL-3.0), the open source IEC 61850 stack. It runs on Linux, Windows and BSD; GridTrip adds a QNX 8.0 target.

[port/build.sh](port/build.sh) fetches libiec61850 at tag `v1.6.2.1`, applies seven patches and cross builds it for QNX 8.0. Upstream code is fetched at build time, never copied into this repo and never forked.

| Patch | What it fixes |
|---|---|
| [0001](port/patches/0001-cmake-add-QNX-target.patch) | Adds a QNX target to the CMake build: the BSD socket and BPF Ethernet layers (io-sock comes from the FreeBSD network stack), POSIX threads, and the QNX libraries `socket` and `m` instead of `pthread` and `rt`. |
| [0002](port/patches/0002-socket-bsd-use-POLLIN-poll-flag.patch) | `POLL_IN` is a signal code, not a poll flag. It worked on Linux and FreeBSD because both give it the value 1. Now `POLLIN`. A bug on every platform. |
| [0003](port/patches/0003-filesystem-QNX-directory-type-via-dirent-extra.patch) | QNX `struct dirent` has no `d_type`. Directory listing now asks for a stat record per entry with `dircntl(D_FLAG_STAT)`. |
| [0004](port/patches/0004-ethernet-bsd-cloning-bpf-device-VLAN-aware-filter-fixes.patch) | Four bugs in the BSD Ethernet layer, found on QNX, that affect every BSD style system: tries the cloning `/dev/bpf` device first; sets non blocking mode with `fcntl` instead of passing a pointer as the flags; accepts GOOSE and SV behind an 802.1Q VLAN tag (Linux strips the tag first, so the bug never showed there); builds the address filter from the address bytes in network order instead of the bytes of a pointer. |
| [0005](port/patches/0005-ethernet-bsd-larger-BPF-buffer-and-drop-counters.patch) | Asks BPF for a 512 KiB capture buffer (`BIOCSBLEN`) so 4000 frames a second survive a short stall, and exposes the drop counters (`BIOCGSTATS`). |
| [0006](port/patches/0006-examples-never-pass-NULL-to-printf-s.patch) | Found by the coverage run below: four example servers died with SIGSEGV on their first client request. Each printed a string the stack hands it as NULL (a whole RCB read, a file directory request, a whole logical node read); glibc prints `(null)`, the QNX C library faults. The examples now print `-`. No library change. |
| [0007](port/patches/0007-sntp-compare-the-host-part-of-the-reply-source.patch) | The SNTP client ignored every reply on every platform: the socket layer reports the source as `host:port` and the client compared it with the bare server address. It now compares the host part, and requires the `:` right after it. Reported upstream in [#634](https://github.com/mz-automation/libiec61850/issues/634#issuecomment-7674869861). |

**Output:** `libiec61850.so.1.6.2`, the static library, and 39 example programs for x86_64 and aarch64le (459 of 459 build steps each, [spike 1](docs/spikes/01-libiec61850-qnx-build.md)). `GT_FULL=1 port/build.sh` adds mbedtls 3.6.0 and sqlite the way upstream documents it and builds all 47 examples upstream CMake knows, TLS, R-GOOSE, R-SV, SNTP and the log service among them (705 of 705 steps on each architecture, [build](evidence/port/2026-12-13-build.txt)). Raw Ethernet GOOSE and SV were proven in both directions between QNX and a Linux host ([spike 2](docs/spikes/02-raw-ethernet-goose-sv-on-qnx.md)).

**Coverage on QNX 8.0:** libiec61850 has no C unit test suite, so its 47 example programs are the test. [deploy/port-matrix.sh](deploy/port-matrix.sh) runs every one on QNX 8.0 x86_64 in QEMU beside a partner that exercises it, and judges it only by its own output against rules written in the script before the first run; it must also leave no core file. **44 of 47** libiec61850 examples pass on QNX 8.0 (default build: 38 of 39, the log client has no log server without sqlite). Across the bridge to the QNX network stack, not loopback, 4 of 4 Linux client to QNX server pairs pass ([deploy/port-interop.sh](deploy/port-interop.sh)). [Every rule and verdict](evidence/port/2026-12-14-examples-x86_64.txt), [raw logs](evidence/port/2026-12-14-raw).

| Examples | Partner | Pass on QNX | Pass on Linux |
|---|---|---|---|
| 17 MMS servers (basic I/O, control, reporting, files, logging on sqlite, password and access control, setting groups, substitution, deadband, dynamic and config file models, threadless) | their client example over TCP 102, or `mms_utility` identify, browse and read | 17 of 17 | not run |
| 16 MMS clients and tools (`client_example1` to `5`, async, reporting, control, arrays, files, GoCB, SV client, log client, `mms_utility`, `file-tool`) | the matching server example | 16 of 16 | not run |
| 4 GOOSE over raw Ethernet (publisher, subscriber, observer, GOOSE server) | each other on `vtnet0` through BPF | 4 of 4 | not run |
| 3 Sampled Values over raw Ethernet (publisher, subscriber, IEC 61850-9-2 LE merging unit) | each other on `vtnet0` through BPF | 3 of 3 | not run |
| 2 MMS over TLS (server, client) | each other, shipped certificates, mutual authentication | 2 of 2 | not run |
| 4 routable GOOSE and SV over UDP (R-GOOSE, R-SV) | each other, unicast and multicast | 1 of 4 | 1 of 4, [same rules](deploy/port-linux-baseline.sh) |
| 1 SNTP client | QNX's own `ntpd` | 1 of 1 | not run |

Two clients, the SV client and the log client, ask for objects no shipped server has (`simpleIOGenericIO/LLN0.Volt`, `TestIEDGenericIO`), so their rule is only that the server answers the request. Every example that passes on Linux passes on QNX. The three that fail, the R-GOOSE subscriber and both R-SV examples, fail on Linux too, from the same tree with the same commands and rules ([Linux baseline](evidence/port/linux-baseline)). The cause is upstream and on every OS ([details](evidence/port/2026-12-14-routable-goose-sv.txt)): the session sender writes each message's length plus 2 ([r_session.c:1131](https://github.com/mz-automation/libiec61850/blob/v1.6.2.1/src/r_session/r_session.c#L1131)), and since upstream commit [8ee3f5a](https://github.com/mz-automation/libiec61850/commit/8ee3f5a) the receiver rejects that length ([r_session.c:673](https://github.com/mz-automation/libiec61850/blob/v1.6.2.1/src/r_session/r_session.c#L673)), so every R-GOOSE and R-SV message is dropped. The R-GOOSE pair also cannot match on any OS: the publisher sends APPID 0x4001 ([publisher line 59](https://github.com/mz-automation/libiec61850/blob/v1.6.2.1/examples/r_goose_publisher_example/r_goose_publisher_example.c#L59)) and the subscriber listens for 1000 ([subscriber line 69](https://github.com/mz-automation/libiec61850/blob/v1.6.2.1/examples/r_goose_receiver_example/r_goose_subscriber_example.c#L69)). With a [proposed fix](evidence/port/proposed-rsession-asdu-length.diff) and matching APPIDs, R-GOOSE and R-SV pass in both directions between QNX and Linux ([deploy/port-routable-crosshost.sh](deploy/port-routable-crosshost.sh)); that check is not counted in the 47. The Linux column covers the two cases that fail on QNX; the other 43 examples, all passing on QNX, were not rerun on Linux.

**Fuzzing:** upstream's seven fuzz targets ran against the patched source on the Linux host with libFuzzer and AddressSanitizer, 20 minutes each ([tools/port_fuzz.sh](tools/port_fuzz.sh)). One crash: a one byte heap overflow in the BER bit string encoder, already fixed on upstream master (d75cdd0) but not in the v1.6.2.1 tag; reproducer and cause in [the fuzz run](evidence/port/2026-12-13-fuzz.txt). Six targets ran clean; one of them (GOOSE) found no coverage past its first input, so it proves little.

**Upstream status:** libiec61850 has pull requests switched off on GitHub, so the fixes were reported upstream as an issue with the patches inline: [mz-automation/libiec61850#634](https://github.com/mz-automation/libiec61850/issues/634). It also explains an open FreeBSD report from 2023 (#474) that the VLAN aware filter fixes. The SNTP bug behind patch 0007 and the fuzzing result followed in [a comment](https://github.com/mz-automation/libiec61850/issues/634#issuecomment-7674869861). The R-GOOSE and R-SV length bug is reported in [a second comment](https://github.com/mz-automation/libiec61850/issues/634#issuecomment-7699174687), with a proposed fix. The patches were also emailed to the maintainers, as the libiec61850 README asks for contributions. The patches are published here in `git apply` form, each one self contained. The port is also offered to QNX's official ports repo as [qnx-ports/build-files#380](https://github.com/qnx-ports/build-files/pull/380), and the codelab to [qnx/codelabs#139](https://github.com/qnx/codelabs/pull/139).

## Build and run

| | |
|---|---|
| QNX version | QNX SDP 8.0 (build 141), target OS QNX 8.0.0 |
| Toolchain | `qcc` 12.2.0, targets `gcc_ntox86_64` and `gcc_ntoaarch64le`; CMake toolchain files in [port/cmake](port/cmake); CMake 3.20 or newer and Ninja |
| Host | Linux x86_64 (built and tested on Ubuntu 24.04 in WSL2) |
| Target, run | QNX OS 8.0.5 aarch64le on an AWS Graviton3 instance (c7g.xlarge, 4 vCPU: a Nitro virtual machine on real Graviton3 silicon, no emulator), and QNX 8.0 x86_64 in QEMU with KVM, built with `mkqnximage` |
| Target, builds for | QNX 8.0 aarch64le (Graviton3 run above; Raspberry Pi 4 class, Pi GPIO not run on a Pi) and x86_64 |

### 1. Toolchain

```sh
source ~/qnx800/qnxsdp-env.sh       # the scripts read $QNX_SDP, default ~/qnx800
qcc -V                              # lists 12.2.0,gcc_ntox86_64 and 12.2.0,gcc_ntoaarch64le
```

### 2. Port libiec61850 and build GridTrip

```sh
git clone https://github.com/jenzylove/gridtrip && cd gridtrip
port/build.sh x86_64                # or aarch64le; output in third_party/libiec61850/build-qnx-<arch>
deploy/build-qnx.sh x86_64          # gt-plant, gt-relay, gt-breaker, gt-attack in build/qnx-x86_64, gt-panel in build/qnx-x86_64/src/qnx/panel
```

`deploy/build-qnx.sh` runs `port/build.sh` itself when the library is missing.

### 3. A QNX 8.0 target in QEMU

```sh
mkdir ~/qnxvm && cd ~/qnxvm
mkqnximage --type=qemu --arch=x86_64 --cpu=4 --ram=2G --root=yes \
  --ssh-ident=$HOME/.ssh/id_ed25519.pub --run
```

These are the options of the image the live runs used (4 vCPU, 2 GB RAM, root login over ssh with your key). On the QNX console, `ifconfig vtnet0` shows the target address, used as `<ip>` below.

### 4. Install, start and open the panel

```sh
deploy/install.sh <ip> x86_64                  # binaries to /data/gridtrip/bin, console to /data/gridtrip/www
GT_PLANT_ARGS=-s deploy/start.sh <ip>          # plant in spin mode, then relay, breaker, panel
ssh -L 8080:localhost:8080 root@<ip>           # then open http://localhost:8080
```

`start.sh` waits for each `/dev/gridtrip/*` node to appear and prints the running GridTrip processes. Press **Apply fault** in the console and watch the trip, the reclose and the record. On the target you can also read the relay as a file:

```sh
cat /dev/gridtrip/relay                         # live state and settings, one JSON object
echo "fault 3PH 0.5 0 0 temp" > /dev/gridtrip/plant
cat /dev/gridtrip/events                        # every pickup, trip and reclose as it happens
```

### 4b. Or real hardware: QNX on AWS Graviton

The hardware numbers above came from the QNX OS 8.0.5 image on an AWS c7g.xlarge (Graviton3, 4 vCPU), with only TCP 22 open. The whole stack runs on the one instance; Sampled Values and GOOSE go out on `ena0` and come back through BPF.

```sh
export GT_SSH_KEY=~/.ssh/<your key>              # every deploy script and runner reads it
port/build.sh aarch64le && deploy/build-qnx.sh aarch64le
ssh -i $GT_SSH_KEY root@<ip> 'for a in head tail tr sort cut wc; do [ -e /usr/bin/$a ] || ln -s /usr/bin/toybox /usr/bin/$a; done'
deploy/install.sh <ip> aarch64le
deploy/start.sh <ip> ena0                         # no plant arguments: timer pacing, one sample per frame, 4000 frames/s
GT_STANDBY=1 GT_KEY=1 deploy/start.sh <ip> ena0   # or the hot standby pair, GOOSE signed (key first: deploy/goose-key.sh <ip>)
GT_EMULATED=no GT_REPEAT51=20 deploy/live-scenarios.sh <ip> graviton
python3 deploy/live_latency.py <ip> --label graviton-latency --trips 200
GT_PLANT_ARGS= deploy/start-coord.sh <ip> ena0 && python3 deploy/live_coord.py <ip> --emulated no --ifname ena0
ssh -i $GT_SSH_KEY -L 8080:127.0.0.1:8080 root@<ip>   # the console, as in step 4
```

The image is minimal (toybox supplies `head` and friends, hence the links). No QEMU workaround is needed there: the plant runs with its defaults. Every command, pass rule and result of that run: [docs/notes/hardware.md](docs/notes/hardware.md).

### 5. Run the live scenario set

```sh
GT_REPEAT51=10 deploy/live-scenarios.sh <ip> qemu-hold-run1
```

It applies each fault through `/dev/gridtrip/plant`, judges the outcome from what the QNX processes report, and writes `evidence/live/<date>-<label>.json`. `GT_REPEAT51=10` adds ten repeats of the 51 band fault. On real hardware set `GT_EMULATED=no` so timings are not labelled emulated. `deploy/stop.sh <ip>` stops everything cleanly.

### 5b. The hot standby pair and the two relay feeder

```sh
GT_STANDBY=1 GT_PLANT_ARGS="-s -a 8 -b 400" deploy/start.sh <ip>   # relay a primary, relay b standby, both under gt-keep
GT_STANDBY_RUNS=10 deploy/live-scenarios.sh <ip> standby               # 10 runs with no kill, then 10 with relay a killed mid fault

deploy/start-coord.sh <ip>                                             # sectionalised feeder: R1 and Q1 at the substation, R2 and Q2 at 5 km
python3 deploy/live_coord.py <ip>                                      # the four coordination checks
```

Both need the plant at `-s -a 8 -b 400` (spin pacing, 8 samples per frame, catch up to 400 samples). With `-s` alone the plant under QEMU skips most samples, the relays hold, and standby results stop being consistent; that run is written up in [docs/notes/standby-under-load.md](docs/notes/standby-under-load.md).

### 6. The secure image and the attack tool

```sh
deploy/build-secure-image.sh ~/qnxvm-sec --cpu=2 --ram=1G \
  --ssh-ident=$HOME/.ssh/id_ed25519.pub --ip=<static ip> --run=-h
deploy/install.sh <ip> x86_64
GT_PLANT_ARGS="-T -a 4" deploy/start-secure.sh <ip>   # each process under its own type and user ID
```

The image boots in secure mode with [security/gridtrip.policy](security/gridtrip.policy) and `procnto -P 40`. On 2 vCPU the plant uses the tick timer with 4 samples per frame to keep host load low. Then, on the target, attack the relay as the panel and as the operator:

```sh
secpolmonitor -apO &
on -T gt_panel_t    -u 2020:2020 /data/gridtrip/bin/gt-attack -P <pid of gt-plant>
on -T gt_operator_t -u 2030:2030 /data/gridtrip/bin/gt-attack -P <pid of gt-plant>
```

### 7. Host tests (no QNX needed)

```sh
cmake -S . -B build/host -G Ninja && cmake --build build/host
ctest --test-dir build/host                     # phasor, relay, COMTRADE and grid model tests
build/host/gt_scenarios                         # 207 scenarios: 194 pass, 0 fail, 13 not judged
```

## Safe by design

The front panel is the part that talks to people over the network, so it is the part most likely to be taken over. We took it over and attacked the relay from it, with the panel's own user and security type. With the policy on, the panel could not send a forged trip onto the network, reach the breaker mechanism, change a setting or reset a lockout, raise its priority to outrun the relay, start programs, map physical memory, become root or take the relay's identity. It could pin itself to the relay's CPU, since QNX has no ability for a thread's own runmask, and that never made the relay stand still, because the relay runs above anything the panel can reach. The operator type, by design, may change settings and reset the lockout.

Full model, every attack row and who enforced it (kernel or resource manager): [docs/SECURITY.md](docs/SECURITY.md). Raw output: the full system run with 23 of 24 refused, [evidence/security/2026-12-12-attack-full.txt](evidence/security/2026-12-12-attack-full.txt), and the policy on and off spin comparison, [evidence/security/2026-12-12b-attack.txt](evidence/security/2026-12-12b-attack.txt) (earlier runs kept alongside).

## Repo map

| Folder | What is in it |
|---|---|
| [src/core](src/core) | Relay core in plain C11: phasors, the five protection elements, grid model, COMTRADE writer |
| [src/qnx](src/qnx) | The QNX processes (`plant`, `relay`, `breaker`, `panel`), the attack tool, and shared QNX helpers in `common/` |
| [port](port) | The libiec61850 port: `build.sh`, seven patches, CMake toolchain files for QNX |
| [deploy](deploy) | Build, install, start, stop, secure image and live scenario scripts |
| [security](security) | The QNX security policy and the mkqnximage priority cap option |
| [evidence](evidence) | Every run behind a number: `hw/` QNX OS 8.0.5 on AWS Graviton3, `linux/` the same relay on Ubuntu, `live/` QNX under QEMU, `security/` attack runs, `port/` the port matrix, `host/` and `build/` |
| [web](web) | The relay console, plus nine sessions recorded on QNX for playback (eight on Graviton3, the attack under QEMU), and `sim/`: the relay core built for the browser |
| [site/landing](site/landing) | The public landing page |
| [tests](tests) | Unit tests and the 207 scenario suite definitions |
| [linux](linux) | The same relay core and processes built for Linux, for the side by side comparison on the same Graviton3 |
| [tools](tools) | `check_claims.py` (recomputes every published number from the evidence), `gt_scenarios` closed loop runner, `gt-record` (records a live QNX run for playback), `gt_cyclic.c` (cyclictest counterpart for QNX), `linux_compare.py` |
| [docs](docs) | Requirements, specs, security model, build log, port spikes, run notes in `notes/`, the codelab source, and [CHECK.md](docs/CHECK.md) |

## Scope of this build

- The grid is a model; the relay sees real IEC 61850 messages, not current transformers on a real line.
- GridTrip is a research and teaching relay, not a certified protection device.
- Timings measured under QEMU are emulated and labelled that way; trip times are on the sample clock.
- GOOSE can be authenticated in the spirit of IEC 62351-6 (`-K`, an HMAC-SHA256-128 trailer with replay protection; [docs/SECURITY.md](docs/SECURITY.md)); Sampled Values are not authenticated.
- The aarch64le build runs on real hardware (QNX OS 8.0.5 on AWS Graviton3). On one machine the GOOSE and Sampled Values frames go out and back through BPF on the instance's own network interface; they never cross a cable or a substation switch. The Raspberry Pi GPIO lamps have not been run on a Pi.
- The security policy runs are on the QEMU secure image only; the Graviton3 image does not boot in secure mode.

## Licence

GPL-3.0, see [LICENSE](LICENSE). libiec61850 is by MZ Automation (copyright Michael Zillgith), GPL-3.0, fetched from [github.com/mz-automation/libiec61850](https://github.com/mz-automation/libiec61850) at tag v1.6.2.1 and used under its licence. QNX is a trademark of BlackBerry Limited.

Built for the QNX Global Hackathon 2026.
