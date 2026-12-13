# Standby relay under load

A live run on 13 December 2026 saw a standby relay trip at 639 ms after taking over, where every run in `evidence/live/2026-12-12-standby.json` trips at 403.75 ms. This note shows where the extra time came from.

## What was run

QNX 8.0 x86_64 under QEMU (4 vCPU), the hot standby pair with GOOSE authentication (`-K`) and `-H 8,500`, right after a fresh install and restart. The plant ran with `-s` alone: one sample per Sampled Values frame, 4000 frames a second, received by two relays.

The fault each time was a temporary three phase fault at 5 km (about 2.4 kA, the 51 band). The kill runs sent SIGKILL to the active relay 150 ms after the fault. The no kill runs used the same fault and the same load.

Evidence: `evidence/live/2026-12-13-standby-under-load.json`. Operate and held times are model time (the relay's sample clock). Timed is operate minus held: the time the relay actually spent timing the fault.

## Under this load the plant starves and the relays hold

The plant could not keep up with one sample per frame. In the kill session it skipped 229,910 of 266,021 samples; in the no kill session it skipped 252,975 samples and sent 181,646.

The relays saw gaps of up to 2.6 s. Each gap too long to bridge puts a relay in a measurement hold: it freezes its timers until it has a whole cycle of samples again. Over the no kill session each relay held about 1,530 times, about 91 s in all.

Hold time counts in the operate time, so operate times went up to seconds. Once the hold time is taken off, the timed values come back near the curve: 383 ms on the IEC curve, 403.75 ms with the cycle the relay needs to measure.

## Active relay killed mid fault

| Run | Killed | Tripped by | Operate (ms) | Held (ms) | Timed (ms) | Kill to first GOOSE (emulated) |
|---|---|---|---|---|---|---|
| 1 | a | b | 403.75 | 0 | 403.75 | 1.9 ms |
| 2 | b | a | 428.0 | 24.25 | 403.75 | 1.1 ms |
| 3 | b | a | 657.25 | 283.25 | 374.0 | 16.0 ms |
| 4 | a | b | 4002.5 | 3621.0 | 381.5 | 1.2 ms |
| 5 | b | a | 631.75 | 256.75 | 375.0 | 4.1 ms |
| 6 | a | b | 3912.25 | 3290.0 | 622.25 | 37.4 ms |

## No kill, same load

| Run | Tripped by | Operate (ms) | Held (ms) | Timed (ms) |
|---|---|---|---|---|
| 1 | a | 904.25 | 521.5 | 382.75 |
| 2 | a | 3472.5 | 3089.5 | 383.0 |
| 3 | a | 1353.75 | 973.0 | 380.75 |
| 4 | a | 1556.0 | 1173.0 | 383.0 |
| 5 | a | 4153.5 | 3749.75 | 403.75 |

## Reading it

A relay that is never killed drifts the same way under this load. Its operate times run from 0.9 to 4.2 s, and its timed values stay between 380.75 and 403.75 ms. So the 639 ms trip is hold time from a starved plant, not the takeover.

The takeover itself is clean. Run 1, the first kill right after the restart, took over in 1.9 ms and tripped at exactly 403.75 ms with no hold.

One kill run does not fit. In run 6 about 220 ms is left after the hold time is taken off. Relay b first picked up 2.3 s after the fault, and there was no dropout before the trip, so its 51 element was not reset at the takeover.

My guess is that hold accounting is not exact when a relay holds over and over (for example, the time spent refilling its window after each gap). This is a guess, not checked. No run without a kill showed it, but five runs are few.

## The committed evidence

The committed evidence uses `GT_PLANT_ARGS="-s -a 8 -b 400"`: 8 samples per frame and up to 100 ms of catch up. With that, all 20 runs in `evidence/live/2026-12-12-standby.json` trip at 403.75 ms with 0 ms held. Record and demonstrate the standby pair with those plant arguments, not with `-s` alone.

## Runner fix found on the way

The relay event stream first replays up to 100 old lines, and on a loaded target that backlog can arrive late. When it did, `deploy/live_standby.py` could take a TRIP from an earlier run. It did so in three no kill runs of a first attempt, which was thrown away.

The runner now does three things:

- It keeps only events newer than the relay's sample time before the fault.
- It takes the TRIP whose time matches the relay's own `last_trip`.
- It saves that TRIP event in the run.

Every run in `evidence/live/2026-12-12-standby.json` agrees with its relay's `last_trip` (403.75 ms), so that evidence stands.
