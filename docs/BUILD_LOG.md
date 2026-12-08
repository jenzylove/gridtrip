# Build log

| Date | Commit | What now works |
|---|---|---|
| Dec 8 2026 | 2a12996 | Repo, license (GPL-3.0), PRD and plan |
| Dec 8 2026 | fcee8a1, 17b3e66, 2ccde0f | Relay core: one cycle sliding DFT, 50, 51 (IEC 60255-151 curves), second harmonic inrush restraint, trip latch, 50BF, 79 auto reclose, COMTRADE recorder. Unit tests: phasor 16, relay 925, COMTRADE 130 checks |
| Dec 8 2026 | 449a9f9, 39d27e5, ed6fc04 | Feeder model (exact discretised RL network, Z1/Z0 line, faults, breakers with current zero interruption, inrush) with 50 checks; 207 scenario suite and closed loop runner: 194 pass, 0 fail, 13 ambiguous (within 10% of a pickup, reported not judged) |
