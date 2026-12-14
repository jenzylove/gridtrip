# GridTrip runtime spec (QNX processes)

Everything here runs on QNX 8.0 (x86_64 in QEMU, aarch64le on QNX OS 8.0.5 on AWS Graviton3; the Raspberry Pi 4 GPIO option below builds but has not run on a Pi). C11 plus the QNX APIs named below. The core (`src/core`) is linked unchanged. IEC 61850 traffic uses the ported libiec61850 (`port/`), static library, raw Ethernet.

```
 gt-plant ──SV 9-2LE 4000/s──▶ gt-relay ──GOOSE trip/close/BF──▶ gt-breaker
    ▲                              ▲                                  │
    │ QNX MsgSend (open/close)     └──────GOOSE breaker status────────┤
    └─────────────────────────────────────────────────────────────────┘
 gt-panel (HTTP :8080) reads/writes /dev/gridtrip/* and serves the front panel
```

## Source layout

- `src/qnx/common/` shared helpers: `gt_rt.h` (priority, runmask, ClockCycles to ns), `gt_iec.h` (dataset and naming constants below), `gt_json.h` (tiny JSON writer, no allocation).
- `src/qnx/failover/` `gt-keep` (restarts a process that dies) and `gt-failover` (kills a relay and times the standby's takeover).
- `src/qnx/plant/`, `src/qnx/relay/`, `src/qnx/breaker/`, `src/qnx/panel/` one directory per process, binary names `gt-plant`, `gt-relay`, `gt-breaker`, `gt-panel`.
- `web/` the front panel (static files, served by gt-panel; no CDN, fonts self hosted).
- `deploy/` scripts: build for QNX, copy to target, start/stop, run the live scenario set.
- CMake: when `CMAKE_SYSTEM_NAME` is QNX, the root CMakeLists also builds the four processes, linking `gtcore` and libiec61850 from `GT_IEC61850_DIR` (the `build-qnx-<arch>` dir produced by `port/build.sh`; headers from its source tree). Host builds are unchanged.

## Network identities (gt_iec.h)

| Item | Value |
|---|---|
| Interface | command line `-i <ifname>` (QEMU `vtnet0`, Pi `genet0` or as found) |
| SV | 9-2LE style, svID `GTMU01`, appId 0x4000, dst 01:0C:CD:04:00:01, VLAN prio 4, one ASDU per frame, smpCnt 0..3999, confRev 1, smpSynch 0. Dataset: IA, IB, IC, IN as INT32 in mA with quality (9-2LE order uses I first then V; we publish 4 currents and 4 voltages, voltages from the model, V in 10 mV units per 9-2LE). |
| Relay GOOSE | goCbRef `GTRELAY01LD0/LLN0$GO$Trip`, appId 0x0001, dst 01:0C:CD:01:00:01, dataset: [Trip BOOLEAN, Close BOOLEAN, BFTrip BOOLEAN, Element INT32 (0,50,51,79), Lockout BOOLEAN] |
| Breaker GOOSE | goCbRef `GTBRK01LD0/LLN0$GO$Pos`, appId 0x0002, dst 01:0C:CD:01:00:02, dataset: [OwnClosed BOOLEAN, UpstreamClosed BOOLEAN, Jammed BOOLEAN] |
| Standby relay GOOSE | only with `gt-relay -R standby` (relay b of a hot standby pair), and only while it is the active relay: goCbRef `GTRELAY1BLD0/LLN0$GO$Trip`, appId 0x0011, dst 01:0C:CD:01:00:11, same dataset as the relay GOOSE |
| GOOSE security trailer | with `-K <key file>` on gt-relay and gt-breaker: 28 bytes after the APDU, outside the header Length (see "GOOSE authentication") |
| GOOSE retransmission | on change: stNum+1, then 2, 4, 8 ... ms up to 1000 ms heartbeat (IEC 61850-8-1 style); timeAllowedToLive 2000 ms |

## Common to the three IED processes

- Real time threads are created with an explicit SCHED_FIFO priority (`gt_rt.c`); pinned threads get a one bit runmask with `ThreadCtl(_NTO_TCTL_RUNMASK)`. Shared objects are guarded by `PTHREAD_PRIO_INHERIT` mutexes; status for readers is published by the real time thread through a sequence lock, so a reader never makes it wait.
- Resource managers (`gt_rm.c`, iofunc + dispatch, one dispatch thread per process). Every node read returns one JSON object followed by a newline, then EOF; a read at offset 0 renders a fresh snapshot. Writes take one command per line. A bad command fails the write with `EINVAL` (or `EIO` when the breaker cannot reach the plant), and every node read carries the last command result in plain words: `"cmd":{"n":<commands so far>,"ok":0|1,"text":"<the command>","msg":"<plain sentence>"}`. Flags are integers 0/1.
- Raw Ethernet: one BPF socket per EtherType, waited on with `poll()` by a thread the process owns, every frame in a BPF buffer drained per wakeup. Port patch 0005 asks BPF for a 512 KiB capture buffer (`BIOCSBLEN`) and exposes its counters (`BIOCGSTATS`).

## gt-plant (primary plant and merging unit)

- Owns a `gt_grid_t` and steps it once per sample period (250 µs), driven by a QNX timer delivering a pulse to its own channel (`timer_create(CLOCK_MONOTONIC, SIGEV_PULSE)`). QNX 8.0 cannot change the system tick at run time (`ClockPeriod()` only reads it; the tick is set at boot with `procnto -C <Hz>`, default 1 kHz), so the timer is a high resolution timer: `timer_settime(TIMER_TOLERANCE)` with a 1 ns tolerance before arming, which programs the timer hardware for each expiry instead of waiting for the 1 ms tick. `-T` uses an ordinary tick timer instead, for comparison (samples then leave in bursts of four). Sample thread at SCHED_FIFO priority 60, pinned with a runmask (`-c`, default the second to last CPU).
- Each sample: publish one SV frame with the four currents and four voltages. The voltages are the bus voltages from the model (`gt_grid_bus_voltage`), the neutral values the sums of the three phases.
- Two pacing modes. Timer mode (default, fit for low power targets): the high resolution timer pulse above. Spin mode (`-s`): the sample thread owns its CPU and busy waits on `ClockCycles()` for each sample's absolute release instant, then steps and sends in the same thread; no timer, no interrupt, no wakeup in the sample path, at the cost of one CPU at 100 %. Use it where a CPU can be spared (the QEMU target runs with `-s`). On 4 or more CPUs the last CPU is the relay SV thread's and the second to last the plant sample thread's; every other thread of the three processes is kept on the remaining CPUs (`gt_housekeeping_cpus`).
- `-a <n>` puts n ASDUs (1 to 8, consecutive samples, aligned on smpCnt) in each SV frame. The default 1 is 9-2LE. IEC 61850-9-2 allows several; on the QEMU target `-a 2` halves the frame rate (2000 frames/s, still 4000 samples/s), because there each BPF write costs more than half a sample period. The relay handles any number (one `gt_relay_step` per ASDU).
- Falling behind: due samples are sent back to back as long as the oldest is at most `-b` samples old (default 80, one cycle). Older ones are still stepped (the model stays on the 250 µs grid) but not sent, and counted in `skipped`; the relay sees them as `lost`.
- Breaker mechanism: registers `name_attach("gridtrip/plant")`; accepts typed messages (`src/qnx/common/gt_msg.h`) `{STATUS, OPEN_OWN, CLOSE_OWN, OPEN_UPSTREAM, CLOSE_UPSTREAM}` (only gt-breaker sends these), applies them with `gt_grid_cmd` / `gt_grid_close_upstream` and replies with the breaker state. A `NOTIFY` message carries a pulse the breaker registered with `MsgRegisterEvent`; the plant `MsgDeliverEvent`s it from the sample thread on every breaker state change.
- Resource manager `/dev/gridtrip/plant`:
  - read: `{"t_ns":..,"own_closed":1,"up_closed":1,"jammed":0,"fault_active":0,"fault_t_ns":-1,"last_fault_t_ns":-1,"fault":null,"i_rms":[..3],"v_rms":[..3],"load_mva":..,"samples":..,"late_samples":..,"max_late_us":..,"p50_late_us":..,"p99_late_us":..,"p999_late_us":..,"skipped":..,"timing_us":{"wake":{"p50","p99","max"},"step":{"p50","p99","max"},"sv_send":{"p50","p99","max"}},"sv_frames":..,"breaker_link":1,"breaker_changes":..,"cmd":{..}}`
    - `t_ns` plant model time (sample index × 250 µs since start).
    - `fault_t_ns` inception of the fault on the line now, -1 when none; `last_fault_t_ns` inception of the most recent fault, kept after it clears (-1 after `reset`). Same clock as `t_ns`.
    - `fault` is `{"type":"3PH","location":0.5,"rf_ohm":0.0,"permanent":0}` while a fault is on the line, else `null`.
    - `i_rms`, `v_rms` true RMS over the last cycle of model samples (sent or skipped) (A, V phase to earth).
    - `late_samples` samples whose SV frame left more than 250 µs after the sample's nominal release instant (ClockCycles); `max_late_us` and percentiles of that lateness (histogram with 1 µs bins up to 5 ms; 5000 means 5 ms or more). `timing_us` splits it: `wake` release to the sample thread running, `step` model step, `sv_send` encoding and handing the frame to BPF.
    - `breaker_link` 1 while gt-breaker is registered for state change pulses.
  - write (one command per line): `fault <3PH|AG|BG|CG|AB|BC|CA> <location 0..1> <rf_ohm 0..1000> <inception_deg> <temp|perm>`, `inrush <peak_a> <tau_s> <h2_share>`, `load <mva 0..30>`, `jam <0|1>`, `clear` (removes a fault), `reset` (re-init the model), `stats_reset` (clears the timing statistics).

## gt-breaker (breaker IED, XCBR)

- Subscribes to the relay GOOSE (receive thread SCHED_FIFO 62). Trip → MsgSend OPEN_OWN to the plant; Close (a pulse) → CLOSE_OWN on its rising edge; BFTrip → OPEN_UPSTREAM. Trip and BFTrip act like energised trip coils: on the rising edge, and again (at most every 200 ms) on later frames while the command is still true and that breaker still reports closed and free, for example after a jammed mechanism is freed. Upstream reclose only by operator (`/dev/gridtrip/breaker` write `close_upstream`).
- Breaker state comes from the plant: the MsgSend reply, and a registered pulse on every change (thread `plant-mon`, SCHED_FIFO 61, which also re-checks every 500 ms and reconnects with `name_open` if the plant restarts). Breaker GOOSE is published on every change and as heartbeat; it starts only once the plant has reported the real state.
- On the Pi: `-g <own_pin>,<up_pin>` drives two BCM2711 GPIO outputs (registers mapped with `mmap_device_memory`, base 0xFE200000), lamp on = breaker closed, `-G` for active low relay modules. The x86_64 build refuses `-g`; on QEMU there is no GPIO and nothing pretends to be one. Not yet run on Pi hardware.
- Resource manager `/dev/gridtrip/breaker`:
  - read: `{"own_closed":1,"up_closed":1,"jammed":0,"state_known":1,"plant_link":1,"plant_t_ns":..,"relay_goose":{"valid","rx","st_num","age_ms","trip","close","bf_trip","element","lockout"},"ops":{"open_own","close_own","open_upstream","close_upstream","failed"},"last_op":{"cmd","source":"relay_goose"|"operator","ok","plant_t_ns","goose_to_plant_us"}|null,"goose_to_plant_us":{"max","p99","n"},"goose":{"started","tx","changes"},"gpio":{"enabled","own_pin","up_pin"},"cmd":{..}}`. `relay_goose.valid` is 0 when no relay GOOSE arrived within twice its timeAllowedToLive. `goose_to_plant_us` is from the relay GOOSE frame read to the plant's reply.
  - write: `close_upstream`, `open_own`, `close_own` (operator commands).

## gt-relay (protection relay)

- SV subscriber thread at SCHED_FIFO priority 63 (highest in the system), pinned to its own CPU (`-c`, default the last CPU): for each ASDU convert to amps and call `gt_relay_step` with `t_ns` = smpCnt based sample time (continuous, wrap aware, starting at the first frame's smpCnt × 250 µs, so relay time and plant time differ by whole seconds), `breaker_closed` from the latest breaker GOOSE.
- Missing samples: a gap in smpCnt of up to `-f` samples (default 4, 1 ms) is bridged by linear interpolation between the last real sample and the next one, so the one cycle DFT stays on the 250 µs grid instead of mixing samples a gap apart. Every bridged sample is counted in `sv.dft_holes` (and the gap in `sv.lost` and `sv.gaps`); longer gaps are not bridged and are counted in `sv.gaps_unfilled`. `-f 0` turns bridging off. Bridged samples also go to the COMTRADE record, which shows what the relay used.
- Measurement hold: an unbridged gap, or a sample whose 9-2LE quality validity bits (0-1) of IA, IB or IC are not good, calls `gt_relay_invalidate`: the relay holds every element (no pickups, no dropouts, timers frozen, RMS held) until one full cycle of contiguous valid samples has refilled its window (core behaviour in `relay.h`). Counted in `sv.holds` and `sv.held_ms`, quality failures in `sv.q_invalid`; `sv.valid` is 0 during a hold; events `SV_INVALID` and `SV_VALID` (at most one pair per second).
- On `cmd` change publish the relay GOOSE immediately from the SV thread (and retransmit from a SCHED_FIFO 61 thread). Record ClockCycles at SV frame read and after the GOOSE send; keep per trip "sample in to trip out" latency and a histogram over every GOOSE change. Relay GOOSE Element: 50 or 51 while Trip is set (the tripping element), 79 during the Close pulse, unchanged during BFTrip, 0 when no command is active.
- COMTRADE: a `gt_rec_t` with 4 cycles pre trigger, triggered by the first PICKUP/TRIP. The post window is 20 cycles and is extended to 20 cycles after every later TRIP, BF_TRIP, BREAKER_OPEN and FAULT_CLEARED, so a record runs from pickup through clearing; capped at 3 s after the trigger. Two recorders alternate; full ones are written by a SCHED_FIFO 10 writer thread to `/data/gridtrip/records/<yyyymmdd-hhmmss>-<n>.cfg/.dat` (UTC).
- Resource manager `/dev/gridtrip/relay`:
  - read: `{"t_ns","picked50":[3],"picked51":[3],"blocked":[3],"trip","close","bf_trip","ar_state":"READY|DEAD|RECLAIM|LOCKOUT","shot","lockout","i_rms":[3],"settings":{...},"trips","bf_trips","last_trip":{"element","phase","i_a","t_fault_ns","t_pickup_ns","t_trip_ns","operate_ms","sample_to_goose_us"}|null,"latency_us":{"max","p99","p50","n"},"proc_us":{"max","p99","n"},"sv":{"frames","lost","late","dup","gap_max_us","gaps","gaps_unfilled","dft_holes","q_invalid","valid","holds","held_ms","bpf_received","bpf_dropped"},"breaker":{"own_closed","up_closed","jammed","valid","rx","st_num","age_ms"},"goose":{"tx","changes"},"records":{"written","missed","dir"},"events_dropped","cmd":{..}}`
    - `last_trip.t_fault_ns` is the start of fault current in relay time, taken from the plant (same node): when the TRIP event is drained, the dispatch thread (not the sample path) reads `/dev/gridtrip/plant`, converts `last_fault_t_ns` to relay time with the whole second offset between the two clocks, and uses the later of that and the last BREAKER_CLOSED event (a reclose onto a permanent fault starts new fault current). -1 if the plant could not be read or the result does not belong to this trip. `operate_ms` = `t_trip_ns - t_fault_ns` in model time, `null` when unknown. `t_pickup_ns` is the relay's own first pickup of the disturbance.
    - `sv.frames` ASDUs (samples) received, `sv.lost` samples missing from the smpCnt sequence, `sv.late` frames read more than 1 ms after the previous one, `bpf_dropped` frames the capture buffer dropped. `proc_us` frame read to relay step done, every sample.
    - `i_rms` comes only from valid windows (held during a measurement hold). `settings` holds every `gt_settings_t` field (including `reset51_ns`); `curve` is `SI|VI|EI|LTI`, `dead_ns` an array of 4.
  - write: `set <name> <value>` for each `gt_settings_t` field (names as in relay.h; the dead times as `dead_ns[0]` .. `dead_ns[3]`; `curve` as SI, VI, EI, LTI or 0..3), `reset_lockout`. Settings are validated with `gt_settings_validate`; invalid writes return EINVAL with the reason in `cmd.msg`.
- Resource manager `/dev/gridtrip/events`: read returns JSON lines, each open file descriptor has its own cursor and starts up to 100 lines back. With nothing new a read blocks until a line arrives (`O_NONBLOCK` gives EAGAIN); `poll()`/`select()` work; a signal unblocks a blocked reader with EINTR. Lines:
  - relay events: `{"seq":n,"t_ns":..,"type":"PICKUP|DROPOUT|TRIP|INRUSH_BLOCK|BREAKER_OPEN|BREAKER_CLOSED|FAULT_CLEARED|BF_TRIP|RECLOSE|RECLAIM_OK|LOCKOUT|RESET|SV_INVALID|SV_VALID","element":"50|51|50BF|79|","phase":"A|B|C"|null,"i_a":..}`; TRIP, BF_TRIP and RECLOSE add `"sample_to_goose_us"`; TRIP and BF_TRIP add `"t_fault_ns"` and `"operate_ms"` (as in `last_trip`) and `"held_ms"`, the time the relay spent in measurement holds since the fault began (`t_fault_ns`, else since the first pickup of the disturbance) (no element timed during it, so `operate_ms - held_ms` is the time actually timed).
  - `{"seq","t_ns","type":"RECORD","name":"<record name>"}` when a COMTRADE record is written; `{"seq","t_ns","type":"SETTINGS"|"OPERATOR","text":"<plain sentence>"}` for setting changes and operator resets.
- Pulses: SV thread notifies the writer and event threads with `MsgSendPulse`, never blocking.

## Two relay coordination (sectionalised feeder)

Opt in; without these flags every process behaves exactly as above. Started together by `deploy/start-coord.sh`, proved live by `deploy/live_coord.py` (evidence in `evidence/live/<date>-coordination.json`). Protection reasoning and settings: `src/core/coord.h`; offline suite: `gt_scenarios --coord`.

```
 gt-plant -Q 0.5 ──SV GTMU01 (CT1)──▶ gt-relay -k   (R1) ──GOOSE GTRELAY01──▶ gt-breaker      (Q1; upstream: source breaker)
          │      ──SV GTMU02 (CT2)──▶ gt-relay -n 2 (R2) ──GOOSE GTRELAY02──▶ gt-breaker -n 2 (Q2; upstream: Q1)
          ▲                                ▲ GTBRK01 / GTBRK02 position GOOSE ◀──┘
          └────────────── QNX MsgSend OPEN/CLOSE (Q1, Q2, upstream) ─────────────┘
```

- **gt-plant `-Q <s>`**: the feeder model gets a second breaker Q2 at fraction s of the line (5 km for 0.5) with its own CT, a 2.5 MVA tap load on the source side of Q2 and 2.5 MVA beyond it (`gt_grid_cfg_sectionalised`, grid.h). The plant is also the merging unit at Q2: a second SV stream, svID `GTMU02`, appId 0x4001, dst 01:0C:CD:04:00:02, same dataset and smpCnt as GTMU01, carrying CT2 and the voltage at the Q2 point. Both streams use the same `-a` framing. On the QEMU target the start script uses `-s -a 8 -b 400`: two BPF writes per frame period cost more than one sample period there, so 8 ASDUs per frame (500 frames/s per stream) and a 100 ms catch up window keep every sample (0 skipped, 0 lost, 0 holds measured with these settings).
  - Mechanism messages: `GT_BRK_OPEN_Q2`, `GT_BRK_CLOSE_Q2` (gt_msg.h). The reply carries `has_q2`, `q2_closed`, `q2_jammed`; a `NOTIFY` with `pad = 2` registers Q2's breaker IED in a second slot, so both breaker IEDs get the state change pulse.
  - `/dev/gridtrip/plant` read adds `"q2":{"location","closed","jammed","i_rms":[3] (CT2, true RMS of the last cycle),"v_rms":[3] (Q2 point),"tap_i_rms":[3] (tap load, steady state of the network solution),"tap_load_mva","fault_side":"before_q2"|"beyond_q2"|null,"sv_frames" (GTMU02),"breaker_link" (Q2's breaker IED registered),"homes":{"before_q2","beyond_q2","dark","before_q2_dark_since_ns","beyond_q2_dark_since_ns","before_q2_dark_ms"|null,"beyond_q2_dark_ms"|null}}`. Homes are illustrative round numbers from the grid configuration (`tap_homes`, `far_homes`: 1,000 each, 2.5 kVA per home after diversity). A section is dark from the sample its supply breaker's auxiliary contact reports open (the source breaker or Q1; beyond Q2 also Q2); `*_dark_since_ns` is that model time, -1 while supplied, and `*_dark_ms` how long it has been dark; `"q2":null` on the single breaker feeder. `load` is then the load beyond Q2.
  - write adds `jam <0|1> q2` (Q2's mechanism ignores open commands; same `gt_plant:jam` permission as `jam`) and `tap_load <mva 0..30>`. `fault` locations stay fractions of the whole line: at or beyond s is beyond Q2.
- **gt-relay `-n 2`** is R2: subscribes to GTMU02, publishes GOOSE `GTRELAY02LD0/LLN0$GO$Trip` (appId 0x0003, dst 01:0C:CD:01:00:03, same dataset), subscribes to Q2's breaker GOOSE GTBRK02, serves `/dev/gridtrip/relay2` and `/dev/gridtrip/events2` (same JSON as relay and events), records COMTRADE to `/data/gridtrip/records2` as device GTRELAY02, logs as `gt-relay2`, starts with the graded R2 settings, and pins its SV thread to the third to last CPU (CPU 1 of 4; R1 has CPU 3, the plant CPU 2). `operate_ms` in its TRIP events is from the same plant fault inception as R1's, so R1 minus R2 is the measured grading margin.
- **gt-relay `-k`** (instance 1) starts R1 with the graded R1 settings (TMS 0.125, 79 off) instead of the single breaker defaults. Settings stay changeable through `/dev/gridtrip/relay` as before.
- **gt-breaker `-n 2`** is Q2's breaker IED: relay GOOSE GTRELAY02 in, position GOOSE `GTBRK02LD0/LLN0$GO$Pos` (appId 0x0004, dst 01:0C:CD:01:00:04) out, `/dev/gridtrip/breaker2`. Its own breaker is Q2 and its upstream breaker is Q1: Trip opens Q2, Close closes Q2, BFTrip (if R2's 50BF is enabled; it is off in the graded settings) opens Q1. `OwnClosed`, `UpstreamClosed` and `Jammed` in its GOOSE and in `breaker2` mean Q2, Q1 and Q2's mechanism. Operator writes as for `breaker` (`open_own`/`close_own` act on Q2, `close_upstream` on Q1).
- **Choice: a second breaker IED process, not one gt-breaker for both.** Each breaker IED is its own XCBR with its own GOOSE subscription and position GOOSE, as at two separate sites; a failure of one leaves the other working, and the existing gt-breaker changes only by an instance table (`src/qnx/common/gt_inst.h`).
- **gt-panel** `/api/state` adds `"relay2"` and `"breaker2"` (the node reads, or `null` when the nodes do not exist), so a front panel can draw Q2 and R2; the Q2 position, CT2 and tap load are in `plant.q2`.

## Standby relay (hot standby pair)

Opt in with `gt-relay -R primary|standby` (instance 1); without `-R` the relay behaves exactly as above. Started by `GT_STANDBY=1 deploy/start.sh`, proved by `GT_STANDBY_RUNS=10 deploy/live-scenarios.sh <ip>` (`deploy/live_standby.py`, evidence `evidence/live/<date>-standby.json`). Code: `src/qnx/relay/gt_relay_peer.c`.

```
                         ┌─▶ gt-relay -R primary  (relay a, CPU 3) ──GOOSE GTRELAY01, only while active──┐
 gt-plant ──SV GTMU01────┤        ▲  QNX: WATCH held, heartbeat pulses, TAKEOVER  │                       ├─▶ gt-breaker
                         └─▶ gt-relay -R standby  (relay b, CPU 1) ──GOOSE GTRELAY1B, only while active──┘
```

- **Design.** Both relays subscribe to the same SV stream and compute every protection element on every sample (hot standby), so the standby's 51 timer, 79 sequence and breaker failure timer are where the active relay's are. Only the active one publishes: the standby's GOOSE publisher is created silent (`gt_gpub_cfg_t.start_silent`), tracks the values every sample and sends nothing. Each relay has its own control block (a GTRELAY01, b GTRELAY1B), as two IEDs would; the breaker IED subscribes to both and keeps the edges of each apart (`relay_goose`, `relay_goose_b` in `/dev/gridtrip/breaker`), so it acts on whichever relay speaks. Why this and not both publishing with a role flag: a substation accepts a breaker that obeys any healthy protection relay wired to it (main 1 and main 2 both trip the coil), not one that must judge which of two talkers is in charge; keeping the standby silent means the breaker needs no new rule and a relay coming back cannot command anything until it is the active one.
- **Liveness, QNX native.** Each relay registers `name_attach("gridtrip/relay-a")` or `relay-b` (protocol in `gt_msg.h`, `GT_PEER_MSG_*`). The standby `name_open`s the active relay and:
  - holds a `MsgSend(WATCH)` that the active relay never answers while it is active. If the active process dies, the kernel fails that MsgSend at once (death notice, no timer involved): reason `peer_died`. A relay stopped with SIGTERM goes silent first and answers the WATCH with `STOPPING`: reason `peer_stopped`.
  - registers a pulse (`MsgRegisterEvent`, `SIGEV_MAKE_UPDATEABLE`); the active relay's SV thread `MsgDeliverEvent`s it every 4 samples with its sample count (smpCnt) as the value. The standby's SV thread compares it with its own count and takes over when the active relay stays more than `lag` samples behind for `ms` milliseconds (`-H lag,ms,every`, default 8 samples, every 4, for 100 ms when the standby holds the kernel WATCH and 20 ms with `-W0`; the WATCH reports deaths, so with it this check only has to catch a relay that is alive but stuck): reason `peer_silent`. It then sends `TAKEOVER` to the silent relay (20 ms timeout), which steps down to standby if it is still alive (fencing).
- **Taking over** is `gt_gpub_enable()`: the standby's current dataset goes out at once as a new state (stNum + 1), then retransmission resumes. If the standby already decided to trip, its first frame carries Trip = TRUE and the breaker opens on that frame.
- **Rejoin.** A relay that starts finds its peer with `name_open` and asks its role (`STATUS`); if the peer is active it stays standby whatever its `-R` preference, so a restarted relay never publishes a second trip. `-R primary` only decides who becomes active when neither is (a standby with no active peer for 1 s takes over: `no_active_peer`). `gt-keep` (`src/qnx/failover/gt_keep.c`) restarts a relay that dies; `deploy/start.sh` runs both relays under it.
- **Relay b's own paths:** `/dev/gridtrip/relay-b`, `/dev/gridtrip/events-b`, slog2 buffer set `gt-relay-b`, COMTRADE names ending in `b`, SV thread on CPU 1 (`GT_STANDBY_CPU`).
- **Read** (both nodes) adds `"pid"`, `"goose_id"` and `"redundancy":{"instance":"a|b","role":"active|standby","prefer_active","peer","peer_pid","watching","hb_every","hb_miss","hb_ms","lag_max","hb_tx","hb_rx","takeovers","stepdowns","last_takeover":{"reason":"peer_died|peer_stopped|peer_silent|no_active_peer|both_standby","detect_mono_ns","goose_mono_ns","detect_to_goose_us","trip","age_ms"}|null}` (`null` without `-R`). `gt-failover -d <ms> -w <node> <pid>` (`src/qnx/failover/gt_failover.c`) sends SIGKILL and reads the standby's node until its takeover is newer than the kill: both time stamps are `CLOCK_MONOTONIC` of the same target.
- **R2 as a pair:** `gt-relay -n 2 -R primary|standby` works the same way for R2: relay b publishes `GTRELAY2BLD0/LLN0$GO$Trip` (appId 0x0012, dst 01:0C:CD:01:00:12), serves `/dev/gridtrip/relay2-b` and `events2-b`, logs as `gt-relay2-b`, and the pair registers `gridtrip/relay2-a` and `relay2-b`. Q2's breaker IED subscribes to GTRELAY2B as Q1's does to GTRELAY1B. Started by `GT_STANDBY=1 deploy/start-coord.sh` (relay b's SV thread on CPU `GT_STANDBY_CPU`, default 0; gt-keep restart delay `GT_KEEP_DELAY_MS`, default 200).
- **Heartbeat only, for comparison:** `gt-relay -W0` leaves the WATCH out, so the standby finds a dead relay only by its missing heartbeat (`peer_silent` after the `-H` window), as a pair built without QNX message passing would. `"death_notice"` in `redundancy` says which. Default `-W1`. `gt-failover -F <plant command>` writes the command (a fault) to `/dev/gridtrip/plant` and then kills at once, adding `fault_mono_ns`, `fault_written_mono_ns` and `fault_written_to_kill_us` to its line. `deploy/live_stakes.py` uses both: docs/notes/stakes.md.
- **Breaker read** adds `"relay_goose_b"` (same fields as `relay_goose`) and `last_op.relay` (`"a"` or `"b"`).

**Measured** on 12 December 2026, QNX 8.0 x86_64 under QEMU (4 vCPU), GOOSE authentication on, `evidence/live/2026-12-12-standby.json`: the same 51 band fault (3PH at 5 km, about 2.4 kA) 10 times with no kill and 10 times with the active relay killed (SIGKILL) 150 ms after the fault, alternately relay a and relay b.

| | no kill | active relay killed mid fault |
|---|---|---|
| tripped on the curve, breaker opened once and reclosed once | 10 of 10 | 10 of 10 (by the standby) |
| operate time, model time | 403.75 ms in every run | 403.75 ms in every run (difference 0.00 ms) |
| fault to breaker open as the relay saw it (breaker GOOSE), model time | 412.0 to 476.0 ms, mean 442.2 | 420.0 to 454.0 ms, mean 444.0 |
| kill to the standby's first GOOSE (emulated) | | median 6.4 ms, 0.92 to 24.1 ms |
| kill to the kernel's death notice reaching the standby (emulated) | | median 5.5 ms, 0.44 to 23.4 ms |
| killed relay restarted by gt-keep and back as a silent standby (0 GOOSE sent) | | 10 of 10 |

All 20 runs judged right except one check in no kill run 2: the trip, the one open and the one reclose were right, but afterwards relay b was the active relay with relay a alive. Only the hang path (`peer_silent`) takes over from a live, running relay, so a QEMU vCPU stall longer than the 500 ms window used on QEMU made the standby take over and relay a step down; the breaker did not move for it. On QEMU single vCPUs stall for hundreds of ms (a 3.5 minute idle soak with a 5 ms window: 22 takeovers, the active relay up to 926 samples, 231 ms, behind), which nothing inside the guest can tell from a hung relay, so the QEMU runs use `-H 8,500`; the default (8 samples for 100 ms with the WATCH, 20 ms with `-W0`) is for hardware. Measured there on 13 December 2026 (QNX OS 8.0.5 on AWS Graviton3, `evidence/hw/2026-12-14-graviton/`): 20 of 20 standby runs right with the default window and GOOSE signed, kill to the standby's first GOOSE median 110.8 µs, worst 126.0 µs; the active relay was never more than 5 samples behind (`lag_max`), and a heartbeat only pair with the 20 ms window ran 5 minutes with no takeover. Under a CPU load with 30 ms bursts at the relay's priority on its CPU, any hang window under 30 ms takes over falsely, with or without the WATCH (510 times in 5 minutes at 20 ms); with the WATCH reporting deaths, `-H 8,1000` had 0 (`evidence/hw/2026-12-14-graviton/10-load.txt`). With the bursts below the relay's priority (50) and a priority 63 burst thread on another CPU, 0 false takeovers with 20 ms, 100 ms and 1 s (`15-load-placement.txt`). Under the priority 63 load, with R2 killed at a fault, the WATCH pair with `-H 8,100` took over a median 0.04 ms after the kill and cleared as with no load, 0 false takeovers (`13-stakes-load-kill.txt`); with R2 frozen by SIGSTOP, which the WATCH does not report, `-H 8,1000` replaced it only after R1's backup (2,000 homes dark in 20 of 20) and `-H 8,100` in about 100 ms (`14-stakes-load-hang.txt`). So the hang window with the WATCH now defaults to 100 ms; death detection does not depend on it.

## GOOSE authentication

Opt in with `-K <key file>` on gt-relay and gt-breaker (`GT_KEY=1 deploy/start.sh` after `deploy/goose-key.sh <ip>`). Model and attack results: docs/SECURITY.md, "GOOSE authentication".

- **Trailer** (`src/core/goose_auth.h`): 28 bytes right after the GOOSE APDU, outside the Length in the GOOSE header, which is where IEC 62351-6 places its security extension; receivers that do not know it parse the frame unchanged (libiec61850 reads Length and ignores the rest). Tag `62 06`, version 1, key id, an 8 byte counter (the sender's CLOCK_REALTIME in µs, kept strictly increasing) and HMAC-SHA256 truncated to 128 bits over the GOOSE PDU (APPID through the APDU) and the first 12 trailer bytes. The layout is GridTrip's own; it follows 62351-6 (MAC over the PDU, key id, freshness), it is not claimed to be byte compatible. The 802.1Q tag is not covered, since switches may rewrite it.
- **Why a trailer and not a dataset member:** a MAC inside the dataset would change the dataset every subscriber decodes, and the dataset is inside the bytes being authenticated. libiec61850 v1.6.2 has security only for routable GOOSE over UDP (R-GOOSE, IEC 61850-90-5), not for Ethernet GOOSE.
- **Sending without patching libiec61850:** gt-relay and gt-breaker link with `-Wl,--wrap=Ethernet_sendPacket`; every frame the library's `GoosePublisher_publish()` sends passes through `__wrap_Ethernet_sendPacket()` (`src/qnx/common/gt_gauth.c`), which copies it, appends the signed trailer and sends it.
- **Receiving:** the GOOSE receive thread calls `gt_gauth_check()` on each raw frame before `GooseReceiver_handleMessage()`. Frames of the APPIDs the process subscribes to (relay: its breaker's; breaker: its relay's and, for instance 1, the standby relay's) pass only if the key id and MAC match, the counter is above the last one accepted from that APPID, and it is within 2 s (the timeAllowedToLive) of the receiver's clock. Others are dropped and counted (`no_mac`, `bad_mac`, `bad_key`, `replay`, `stale`); slog2 gets a line at most once a second with the counts.
- **SHA-256 and HMAC** are self contained (`src/core/sha256.c`, no allocation; HMAC with the key pads hashed once), checked in the host tests against FIPS 180-4 and RFC 4231 vectors (`tests/test_goose_auth.c`). OpenSSL 3 is in the SDP and on the image, but its HMAC allocates per call and cannot be tested in the host suite the same way.
- **Read** (relay and breaker) adds `"auth":{"enabled","key_id","mac","window_ms","signed","sign_us":{"p50","p99","max","mean","n"},"checked","accepted","refused":{"no_mac","bad_mac","replay","stale","bad_key"},"verify_us":{..},"last_refused":{"why","appid","age_ms"}|null}` (`{"enabled":0}` without `-K`).
- **Cost** (emulated, `evidence/security/2026-12-12-goose-auth.txt`): signing a frame p50 9 µs at the relay and 12 µs at the breaker, checking one p50 8 µs at the relay and 20 µs at the breaker; so a trip pays about 30 µs (p50) more from the relay's send to the breaker's decision, on QEMU where a single BPF write costs about 160 µs. Operate times in model time are unchanged (403.75 ms in all 20 standby runs, which ran with authentication on).

## gt-ied (the relay's IEC 61850 MMS server)

Opt in with `GT_MMS=1 deploy/start.sh` (or `deploy/start-secure.sh`); without it nothing changes. Code: `src/qnx/ied/gt_ied.c`. Proof: `deploy/live_mms.sh <ip>`, evidence `evidence/live/<date>-mms.txt` and `.json`.

- **What.** A substation relay is also an IED that SCADA and engineering tools read over MMS (IEC 61850-8-1). gt-ied is that server for R1: libiec61850's MMS server (the ported library, TCP 102 by default, `-p`), with a model built at start up through the dynamic model API (`IedModel_create`, `LogicalNode_create`, the CDC helpers). Any IEC 61850 client can connect, browse, read and take reports.
- **Model.** IED `GTRELAY01`, logical device `LD0` (so `GTRELAY01LD0`, beside the relay's GOOSE control block `GTRELAY01LD0/LLN0$GO$Trip`):

| Logical node | Data objects | From |
|---|---|---|
| LLN0 | Mod, Beh, Health, NamPlt; data set `Events`; unbuffered report control blocks `EventsRCB01`, `EventsRCB02` (data change, GI, integrity) | Health is Alarm (3) when a node cannot be read |
| LPHD1 | PhyNam, PhyHealth, Proxy | |
| PIOC1 (50) | Str, Op (general and phases), StrVal (`pickup50_a`), OpDlTmms (`delay50_ns`) | relay node and TRIP/PICKUP events |
| PTOC1 (51) | Str, Op, StrVal (`pickup51_a`), TmMult (`tms`), TmACrv.setCharact (SI 9, VI 10, EI 12, LTI 14) | relay node and events |
| RBRF1 (50BF) | OpEx, DetValA (`bf_current_a`), FailTmms (`bf_time_ns`) | relay node and BF_TRIP events |
| RREC1 (79) | Op (the close pulse), AutoRecSt (READY 1, DEAD 2, RECLAIM 7, LOCKOUT 10), ShotCnt | relay node and RECLOSE events |
| MMXU1 | A.phsA, phsB, phsC (fundamental RMS, A) | relay `i_rms` |
| XCBR1 | Pos (DPC, ctlModel 0: status only), OpCnt (opens plus closes) | breaker node |
| XCBR2 | Pos of the upstream breaker | breaker `up_closed` |

  Data set `Events`: PIOC1 Str and Op, PTOC1 Str and Op, RBRF1 OpEx, RREC1 Op and AutoRecSt, XCBR1 Pos and OpCnt, XCBR2 Pos.
- **Choice: a process of its own, not a thread in gt-relay.** gt-ied reads the relay the way the panel does, through `/dev/gridtrip/relay`, `/dev/gridtrip/breaker` and `/dev/gridtrip/events`, so the relay's sample thread, its priorities, its CPU and its code are untouched: no TCP stack, no MMS decoding and no allocation enter the relay process, and a bad or hostile MMS connection can crash gt-ied at worst, not the protection loop. The cost is freshness: values come from a poll of the nodes every `-t` ms (default 50), and Str and Op come at once from the events stream (a blocking read), so a trip report leaves on the TRIP event, not on the next poll. A node read takes the relay's mutex for the length of a settings and histogram copy, exactly as every panel read does; the mutex inherits priority, so that copy is the most the sample thread can wait.
- **Read only.** Every data attribute FC that a client could write (SP, SV, CF, DC, SE, SG) is set to deny (`IedServer_setWriteAccessPolicy`), and the breaker position has no control model. Only the report control blocks can be written (enable, GI), as the standard requires. Settings change through `/dev/gridtrip/relay` under the `gt_relay settings` permission, the breaker through `/dev/gridtrip/breaker` under `gt_breaker operate`; gt-ied holds neither.
- **Security type** `gt_ied_t`, uid 2021 (`security/gridtrip.policy`): connect to slogger2, io-sock (its TCP socket), the relays' resource manager channel and the breaker node; no plant channel, no mechanism, no priority, no spawn, no pathspace. On the secure image it listens on TCP 10102 (`deploy/start-secure.sh`): io-sock declares the ability for ports below 1024 for root only, and opening it to a non root type made io-sock abort at boot, so the policy leaves it alone. Measured on the secure image: `evidence/live/2026-12-13-mms-secure.txt` (gt-ied as `gt_ied_t`, the same browse, reads, refused write and trip report).

## Timing on QEMU

Every wall clock number measured on the x86_64 QEMU target (sample lateness, sample to GOOSE, processing) is emulated: QNX runs under KVM nested inside WSL2, where a BPF write costs about 160 µs and a timer wakeup about 140 µs, and the host stalls the guest for tens of ms now and then. Those numbers say the loop works, not how fast QNX is on hardware. Operate times in model time (the sample clock) do not depend on the host.

The same set measured on real hardware (QNX OS 8.0.5 on AWS Graviton3, plant defaults, no spin pacing, one sample per frame): docs/notes/hardware.md.

## gt-panel (front panel server)

- Single process, `poll()` based HTTP/1.1 server on :8080, no third party libraries. Serves `web/` from `/data/gridtrip/www`.
- API (JSON):
  - `GET /api/state` → `{ "relay": <relay read>, "plant": <plant read>, "breaker": <breaker read>, "relay2": <relay2 read>|null, "breaker2": <breaker2 read>|null, "relay_b": <relay-b read>|null, "parts": {..} }`. `relay2` and `breaker2` exist on the sectionalised feeder, `relay_b` (the standby relay's node, `/dev/gridtrip/relay-b`) on a hot standby pair; each is `null` when its node does not exist, so a single relay system reads as before.
  - `GET /api/events` → Server Sent Events, one `data:` per relay event line. When they exist, R2's stream (`/dev/gridtrip/events2`) and the standby relay's (`/dev/gridtrip/events-b`) are merged in, each line with `"src":"2"` or `"src":"b"` added as its first member (lines of the relay's own stream carry no `src`). Each stream has its own reader thread that reopens it every second while it is missing, so an absent or restarting relay never holds up the poll loop; only the relay's own stream counts for `parts.events`. Relay a and relay b of a pair report the same protection events; a client keeps one of each (same `t_ns`, `type`, `phase`, `element`).
  - `GET /api/records` → list; `GET /api/records/<name>` → parsed COMTRADE as JSON `{t_us:[..], ia:[..], ib:[..], ic:[..], trip:[..], brk:[..]}`
  - `POST /api/plant` body `{"cmd":"fault 3PH 0.5 0 0 temp"}` → write to `/dev/gridtrip/plant`
  - `POST /api/relay` body `{"cmd":"set pickup51_a 400"}` or `reset_lockout` → write to `/dev/gridtrip/relay`
  - `POST /api/breaker` body `{"cmd":"close_upstream"}`
- Every error is answered with a plain sentence for the UI (no codes shown to users).
- Runs at normal priority; later confined by the security policy (it can reach the resource managers' write paths only as allowed).

## Rules

- No fake states. The panel shows only what the processes report. If a process is not running the panel says so in words.
- No allocation in the sample paths. Bounded work per sample.
- Every process logs with slog2 (`slog2_register`, buffer set named after the process; read with `slog2info -b gt_plant`, `gt_relay`, `gt_breaker`).
- Clean shutdown on SIGTERM.
