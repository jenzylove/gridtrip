# GridTrip: build plan

Deadline Dec 15 2026, 2:00 PM ET (20:00 Lagos). Each phase ends with a check that proves it is done.

| Day | Build | Done when |
|---|---|---|
| Tue 8 | Repo, PRD, plan. Core relay logic as pure C with host unit tests: DFT phasors, 50, 51 curves, inrush block, 50BF, 79 state machine, COMTRADE writer. Feeder model as pure C. | unit tests pass on host |
| Tue 8 to Wed 9 | QNX SDP 8.0 installed in WSL, QNX QEMU target booting. **Spike 1:** libiec61850 cross builds with qcc and its examples run. **Spike 2:** raw Ethernet send and receive through bpf on io-sock; else R-GOOSE/R-SV over UDP. | `docs/spikes/*.md` with output and verdict |
| Wed 9 to Thu 10 | `gt-grid`, `gt-mu`, `gt-relay`, `gt-breaker` on QNX: full loop in QEMU, SV in, GOOSE out, breaker status back, reclose and lockout. | loop runs on the target, events and COMTRADE written |
| Thu 10 | Resource manager `/dev/gridtrip/relay`, pulses, priorities, pinning, slog2. Scenario suite (about 200 cases) runs on target and writes results. | suite table generated from a real run |
| Thu 10 to Fri 11 | Front panel: one line diagram, indicator lamps, event list, waveform, operate time on curve, settings, fault buttons; served from QNX. | panel drives a fault end to end in the browser |
| Fri 11 | Pi: QNX image, GPIO relay modules and lamp as the breaker. **Spike 3:** GPIO. Timing under storms on the Pi. | lamp goes off and on from a real fault |
| Sat 12 | secpol types with live refusal, SLM restart with state, storms (CPU, network, runaway) default versus real time. | refusal and restart captured; timing results in `evidence/` |
| Sun 13 | Release readiness audit, fixes, README (judge fast path, QNX evidence table, claims table, scope and limits), email to MZ Automation. | audit findings fixed |
| Mon 14 | Fresh clone rebuild from README. Video recorded in one take (own voice). Devpost text. | rebuild works from scratch |
| Tue 15 | Submit before 2:00 PM ET. | submitted |

**Never cut:** the port running on QNX, the closed loop, the scenario suite, the front panel, the QNX evidence section.

**Split:** owner and I: port, relay, QNX config, Pi rig. Teammate: front panel polish, video, docs review.
