# Build log

| Date | Commit | What now works |
|---|---|---|
| Dec 8 2026 | 2a12996 | Repo, license (GPL-3.0), PRD and plan |
| Dec 8 2026 | fcee8a1, 17b3e66, 2ccde0f | Relay core: one cycle sliding DFT, 50, 51 (IEC 60255-151 curves), second harmonic inrush restraint, trip latch, 50BF, 79 auto reclose, COMTRADE recorder. Unit tests: phasor 16, relay 925, COMTRADE 130 checks |
| Dec 8 2026 | 449a9f9, 39d27e5, ed6fc04 | Feeder model (exact discretised RL network, Z1/Z0 line, faults, breakers with current zero interruption, inrush) with 50 checks; 207 scenario suite and closed loop runner: 194 pass, 0 fail, 13 ambiguous (within 10% of a pickup, reported not judged) |
| Dec 8 2026 | b01897d, c6b2d9d | Relay: high set 50 at 3000 A (above maximum transformer inrush, no harmonic restraint), operates in about 2 ms; inrush events only at pickup |
| Dec 8 2026 | a7cd42d | libiec61850 v1.6.2.1 cross builds for QNX 8.0 x86_64 and aarch64le: CMake QNX target, POLLIN fix, QNX directory listing (spike 1) |
| Dec 8 2026 | latest | Raw Ethernet GOOSE and Sampled Values send and receive on QNX 8.0 io-sock through BPF, after four BSD layer fixes (spike 2); scenario suite 207: 194 pass, 0 fail, 13 ambiguous |
| Dec 8 2026 | latest | QNX runtime: gt-plant (high resolution timer, SV publisher, breaker mechanism server, /dev/gridtrip/plant), gt-relay (SV thread SCHED_FIFO 63 pinned, GOOSE out with retransmission, COMTRADE writer, /dev/gridtrip/relay and events), gt-breaker (GOOSE to MsgSend, state pulses from the plant, breaker GOOSE). Closed loop over real SV and GOOSE on QNX 8.0 under QEMU: live scenario set 5 of 5 pass (evidence/live/2026-12-08-qemu.json); QEMU timings are emulated |
| Dec 8 2026 | 713c54a, 4c7fd36, 52e3666, 63d5101 | QNX runtime: gt-plant (SV 9-2LE), gt-relay, gt-breaker, gt-panel on QNX 8.0; full loop over real GOOSE and SV; live scenario set 5 of 5 on QEMU; front panel web app |
| Dec 8 2026 | f253d03 | Plant spin pacing on its own CPU, relay pinned, SV gap counting and short gap fill; at rest relay reads 262.4 A against plant 262.5 A; live 5 of 5 twice (QEMU timing labelled emulated) |
| Dec 8 2026 | 6473fd8 | Relay holds protection on invalid or missing SV data (as 9-2 relays do), 51 definite reset 40 ms; 51 band fault repeated 20 times on QNX: timed 403.75 ms every time (curve 382.9 ms plus one cycle), host stalls reported separately as held time; live 6 of 6 twice |
