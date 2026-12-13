# Check every number yourself

You do not have to trust the numbers in the README or on the landing page. One script reads the committed evidence files and recomputes each headline number from the raw data. It needs Python 3 and nothing else.

```
python3 tools/check_claims.py
```

The numbers being claimed are read out of `README.md` (the "Measured, not guessed" table) and the landing proof strip at run time. The numbers it recomputes come only from the files in `evidence/` and `web/sessions/`. For each claim it prints `[ok]` or `[MISMATCH]`, the claim, the claimed and recomputed values, and the file the data came from. It exits non zero if anything does not match, and also if a file or a claim sentence can no longer be found.

What it covers: hot standby (10 of 10 killed runs at 403.75 ms, same as no kill, median kill to first GOOSE), coordination (R2 and R1 operate times, margins, the 588.75 ms minimum across live and recorded runs, the 0.3 s requirement, 285 of 285 offline cases), GOOSE authentication (15 frames refused, breaker stayed closed), the attacks from a taken over panel (23 of 24 denied, and which one got through), the 20 timed 51 runs (20 of 20 at 403.75 ms once holds are taken off, 15 exact), the scenario suite (194 of 207, 0 wrong) and the 1,355 unit checks.

Output from the run in this repository:

```
[ok] standby: killed runs operate 403.75 ms, 10 of 10 | killed runs: claimed 10, recomputed 10; killed runs operating at 403.75 ms: claimed 10, recomputed 10 | evidence/live/2026-12-12-standby.json
[ok] standby: the 10 no kill runs operate at the same time | no kill runs: claimed 10, recomputed 10; no kill runs at the same time: claimed 10, recomputed 10 | evidence/live/2026-12-12-standby.json
[ok] standby: median kill to first GOOSE (emulated) | median kill to first GOOSE ms: claimed 6.4, recomputed 6.4 | evidence/live/2026-12-12-standby.json
[ok] coordination: R2 operate time range (live and recorded) | R2 fastest operate ms: claimed 258.5, recomputed 258.5; R2 slowest operate ms: claimed 260.25, recomputed 260.25 | evidence/live/2026-12-12-coordination.json and web/sessions/coord-q2-jammed.json
[ok] coordination: R1 backs up R2 by this margin range | margin low ms (R1 minus R2): claimed 588.75, recomputed 588.75; margin high ms (R1 minus R2): claimed 597, recomputed 597 | evidence/live/2026-12-12-coordination.json and web/sessions/coord-q2-jammed.json
[ok] coordination: live margin field equals R1 minus R2 | live margin, file field vs R1 minus R2: claimed 597, recomputed 597 | evidence/live/2026-12-12-coordination.json
[ok] coordination: minimum margin across both | min margin ms (README): claimed 588.75, recomputed 588.75; min margin ms (landing): claimed 588.75, recomputed 588.75 | evidence/live/2026-12-12-coordination.json and web/sessions/coord-q2-jammed.json
[ok] coordination: 0.3 s requirement is cleared | required seconds: claimed 0.3, recomputed 0.3; min margin clears the requirement (1 yes): claimed 1, recomputed 1 | evidence/live/2026-12-12-coordination.json
[ok] coordination: offline cases 285 of 285 | cases passing: claimed 285, recomputed 285; cases total: claimed 285, recomputed 285; summary row total agrees with the rows: claimed 285, recomputed 285 | evidence/host/2026-12-12-coordination.jsonl
[ok] GOOSE auth: 15 frames refused, breaker stayed closed | frames refused (sum of refusal counters): claimed 15, recomputed 15; frames sent: claimed 15, recomputed 15; attack lines refused, breaker stayed closed: claimed 5, recomputed 5; landing proof strip frames refused: claimed 15, recomputed 15; real trips still worked (1 yes): claimed 1, recomputed 1 | evidence/security/2026-12-12-goose-auth.txt
[ok] attacks: panel 23 of 24 denied, the one allowed | panel attacks denied: claimed 23, recomputed 23; panel attacks tried: claimed 24, recomputed 24; file's own summary line agrees (denied): claimed 23, recomputed 23; landing proof strip denied: claimed 23, recomputed 23; panel attacks allowed: claimed 1, recomputed 1; the one allowed is 'pinning itself to a relay's CPU' (file row S3.3: pin itself to the relay's CPU): claimed 1, recomputed 1 | evidence/security/2026-12-12-attack-full.txt
[ok] 51 timed runs: 20 of 20 at 403.75 ms minus held, 15 exact | runs timed at 403.75 ms (operate minus held): claimed 20, recomputed 20; runs in total: claimed 20, recomputed 20; runs tripping at exactly that time, no hold: claimed 15, recomputed 15; latest trip ms: claimed 729.75, recomputed 729.75 | evidence/live/2026-12-08-qemu-hold-run1.json and evidence/live/2026-12-08-qemu-hold-run2.json
[ok] scenario suite: 194 of 207, 0 wrong | scenarios passing: claimed 194, recomputed 194; scenarios in total: claimed 207, recomputed 207; passes added up from the category lines: claimed 194, recomputed 194; failed (0 wrong): claimed 0, recomputed 0; ambiguous, reported not judged: claimed 13, recomputed 13 | evidence/host/2026-12-12-host-tests.txt
[ok] unit tests: 1,355 checks | total checks: claimed 1355, recomputed 1355; relay checks: claimed 1142, recomputed 1142; COMTRADE checks: claimed 138, recomputed 138; grid model checks: claimed 59, recomputed 59; phasors checks: claimed 16, recomputed 16 | evidence/host/2026-12-12-host-tests.txt

14 claims checked, 14 ok, 0 mismatch
```
