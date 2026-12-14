# GridTrip: product requirements

> Written on 8 December 2026, before the build. What changed since: `gt-grid` and `gt-mu` became one process, `gt-plant`; the SLM restart became a hot standby relay pair under `gt-keep`, with the QNX kernel reporting a dead relay; the Raspberry Pi run became QNX OS 8.0.5 on AWS Graviton3 (the Pi GPIO lamp code builds but has not run on a Pi). The [README](../README.md) describes what shipped.

**What it is:** an open source grid protection relay that runs on QNX 8.0. It sees a fault on a power line, cuts the power in milliseconds, tries to restore it, and locks out if the fault is still there.

**Hackathon:** QNX Global Hackathon (Devpost). Category: Open Source Contribution & Ports. Bonus target: Best use of QNX specific technologies.
**Deadline:** Dec 15 2026, 2:00 PM ET (19:00 UTC, 20:00 Lagos).
**Upstream:** [libiec61850](https://github.com/mz-automation/libiec61850) by MZ Automation (GPLv3), pinned by tag and fetched at build time. Never copied, never forked.

---

## 1. Problem

A protection relay is the box in every substation that decides, many times a second, whether a line is healthy. When a branch, an animal or a broken insulator shorts a line, the relay has a few power cycles to open the breaker before conductors overheat and equipment burns. Then it tries the power again, because most faults on overhead lines are temporary.

- **Hard deadlines.** IEC 61850 carries this traffic. Sampled Values stream line currents at 80 samples per cycle (4,000 per second at 50 Hz, IEC 61850-9-2LE). GOOSE carries the trip straight on Ethernet with a 3 ms transfer class for trips (IEC 61850-5 Ed.2, TT6).
- **The open stack has no real time home.** libiec61850 is the leading open IEC 61850 stack; it runs on Linux, Windows and BSD. There is no public QNX port.
- **Relays are attack targets.** Industroyer (Ukraine, December 2016) cut power in Kyiv and carried an IEC 61850 module. A relay whose web panel or network service is compromised must still not be able to fire or block a trip.
- **QNX already sells into industrial control.** A working, documented path from the open grid stack to QNX opens a vertical for the ecosystem.

## 2. Users and the front door

- Grid equipment engineers evaluating an RTOS for relays, bay controllers and merging units.
- University power labs and students who use libiec61850 and need deterministic timing.
- The QNX ecosystem: a new industry port with a working product on top.

**First ten seconds:** the relay front panel. A one line diagram of the feeder with live current, the relay's indicator lamps (50, 51, BF, 79, inrush block), and a big Fault button. Press it: the lamp on the bench goes dark, the trip lamps light, the event list fills, the waveform appears, the operate time lands on the curve. Half a second later the breaker recloses and the lamp comes back.

## 3. The loop (full scope)

| Step | Part | What it does | Runs on |
|---|---|---|---|
| 1 | `gt-grid` | Feeder model: source, line impedance, loads, transformer energising, faults (phase, ground, temporary, permanent). Ground truth clock. | QNX |
| 2 | `gt-mu` | Merging unit: samples the model and publishes IEC 61850 Sampled Values (9-2LE, 80 samples per cycle) through libiec61850 | QNX |
| 3 | `gt-relay` | Subscribes to SV. Per sample: one cycle DFT phasors. Elements: 50 instantaneous overcurrent, 51 inverse time overcurrent (IEC 60255 standard, very and extremely inverse), second harmonic inrush blocking, 50BF breaker failure, 79 auto reclose (shots, dead time, reclaim, lockout). Publishes GOOSE TRIP and CLOSE. Writes a COMTRADE record per event. | QNX |
| 4 | `gt-breaker` | Breaker IED: subscribes to GOOSE, operates the breaker (Pi: GPIO drives a real relay module and a lamp; QEMU: modelled with a mechanical delay), publishes breaker status GOOSE | QNX |
| 5 | back to 1 | The model sees the breaker open; current falls to zero; the relay confirms clearing. Jammed breaker scenario: 50BF trips the upstream breaker (second relay module). | QNX |
| 6 | `gt-panel` | Front panel web app served from the relay: one line diagram, indicator lamps, event list, waveform, operate time on the curve, settings, fault buttons | host browser, served by QNX |

## 4. QNX specific technology (bonus)

| Technology | Where | Proof |
|---|---|---|
| Real time priorities, `SCHED_FIFO`, priority inheritance mutexes, CPU pinning (runmask) | sample path and trip path in `gt-relay`, `gt-breaker` | thread table and timing under storms |
| Resource manager `/dev/gridtrip/relay` | settings and live state readable and writable as a file (`cat`, `echo`) | shell capture in README |
| Pulses | sample arrival and trip events between threads | code paths named in README |
| Security policy (secpol) types | front panel and network services run as a type the kernel refuses on the trip and settings channels | live refusal in the panel and in the video |
| System Launch and Monitor (SLM) | relay restarts with its state kept in shared memory; the gap is measured | restart demo |
| slog2 | structured logs from every process | log capture |

Note on scheduling: QNX 8.0 discontinued adaptive partitioning. The trip path runs at the highest FIFO priority, pinned to its own core, with priority inheritance on shared locks, so lower priority load cannot delay it. That is the right tool for one hard deadline path; partitioning would matter for budgeting many peers.

## 5. Claims and how each is proven

| Claim | Proof |
|---|---|
| libiec61850 builds and runs on QNX 8.0 | build log, upstream examples and tests run on the target, `uname` in the capture |
| Sampled Values and GOOSE flow between QNX processes and boards | packet captures and the loop running |
| The relay trips correctly | scenario suite (about 200 cases): trip or no trip checked against the scenario label from the grid model (fault, inrush, load), misses published |
| Operate time follows the IEC curve | measured from fault start on the model clock, plotted against the curve; the gap is the relay's own added delay |
| Inrush does not trip | inrush cases in the suite with the block on and off |
| Breaker failure and reclose work | jammed breaker and temporary versus permanent fault cases with expected outcomes |
| Trip path holds its deadline under load | CPU storm, network flood and runaway process; default versus real time setup; headline numbers from the Pi on real Ethernet; QEMU runs labelled emulated |
| A compromised panel cannot fire or block a trip | secpol refusal logged and shown live |

## 6. Judging criteria

- **Technological Implementation:** a real port plus a working relay with five protection elements, measured on hardware.
- **Design:** a front panel that looks and behaves like a relay HMI, built around the loop; one unbroken journey in the video.
- **Potential Impact:** protection timing and security are real, dated problems in a market QNX serves; why real time is shown with numbers.
- **Innovation:** the first open IEC 61850 relay on QNX, with kernel enforced separation between the panel and the trip path.

## 7. What it does not do

- It is not a certified relay and must not protect real equipment.
- The grid is modelled, not measured from real CTs.
- GOOSE and SV are not authenticated (IEC 62351 is out of scope); secpol guards the relay box, not the wire.
- QEMU timing is emulated and is labelled that way.

## 8. Risks

| Risk | Status | Plan |
|---|---|---|
| Raw Ethernet send through bpf on QNX 8.0 io-sock | needs a spike | upstream BSD Ethernet layer first; fallback R-GOOSE and R-SV over UDP, stated honestly |
| libiec61850 builds on QNX | needs a spike | CMake toolchain for qcc; minimal patches |
| GPIO on the Pi QNX image | needs a spike when the Pi arrives | QNX Pi GPIO resource manager |
| Pi arrives late | known | everything runs in QEMU first; the Pi adds the physical breaker and the headline timing |
| KVM not available in WSL | known | QEMU emulation works, slower; nested virtualization can be enabled |
| Contribution upstream | known | GitHub pull requests are disabled on libiec61850; email MZ Automation about contributing and report the answer |

## 9. Submission checklist

Met in the repository: the port, its build files and patches in `port/`, build and run steps in the README, and the evidence for every number in `evidence/`, recomputed by `tools/check_claims.py`.
