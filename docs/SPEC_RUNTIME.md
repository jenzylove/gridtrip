# GridTrip runtime spec (QNX processes)

Everything here runs on QNX 8.0 (x86_64 in QEMU, aarch64le on a Raspberry Pi 4). C11 plus the QNX APIs named below. The core (`src/core`) is linked unchanged. IEC 61850 traffic uses the ported libiec61850 (`port/`), static library, raw Ethernet.

```
 gt-plant ──SV 9-2LE 4000/s──▶ gt-relay ──GOOSE trip/close/BF──▶ gt-breaker
    ▲                              ▲                                  │
    │ QNX MsgSend (open/close)     └──────GOOSE breaker status────────┤
    └─────────────────────────────────────────────────────────────────┘
 gt-panel (HTTP :8080) reads/writes /dev/gridtrip/* and serves the front panel
```

## Source layout

- `src/qnx/common/` shared helpers: `gt_rt.h` (priority, runmask, ClockCycles to ns), `gt_iec.h` (dataset and naming constants below), `gt_json.h` (tiny JSON writer, no allocation).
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
  - `/dev/gridtrip/plant` read adds `"q2":{"location","closed","jammed","i_rms":[3] (CT2, true RMS of the last cycle),"v_rms":[3] (Q2 point),"tap_i_rms":[3] (tap load, steady state of the network solution),"tap_load_mva","fault_side":"before_q2"|"beyond_q2"|null,"sv_frames" (GTMU02),"breaker_link" (Q2's breaker IED registered)}`; `"q2":null` on the single breaker feeder. `load` is then the load beyond Q2.
  - write adds `jam <0|1> q2` (Q2's mechanism ignores open commands; same `gt_plant:jam` permission as `jam`) and `tap_load <mva 0..30>`. `fault` locations stay fractions of the whole line: at or beyond s is beyond Q2.
- **gt-relay `-n 2`** is R2: subscribes to GTMU02, publishes GOOSE `GTRELAY02LD0/LLN0$GO$Trip` (appId 0x0003, dst 01:0C:CD:01:00:03, same dataset), subscribes to Q2's breaker GOOSE GTBRK02, serves `/dev/gridtrip/relay2` and `/dev/gridtrip/events2` (same JSON as relay and events), records COMTRADE to `/data/gridtrip/records2` as device GTRELAY02, logs as `gt-relay2`, starts with the graded R2 settings, and pins its SV thread to the third to last CPU (CPU 1 of 4; R1 has CPU 3, the plant CPU 2). `operate_ms` in its TRIP events is from the same plant fault inception as R1's, so R1 minus R2 is the measured grading margin.
- **gt-relay `-k`** (instance 1) starts R1 with the graded R1 settings (TMS 0.125, 79 off) instead of the single breaker defaults. Settings stay changeable through `/dev/gridtrip/relay` as before.
- **gt-breaker `-n 2`** is Q2's breaker IED: relay GOOSE GTRELAY02 in, position GOOSE `GTBRK02LD0/LLN0$GO$Pos` (appId 0x0004, dst 01:0C:CD:01:00:04) out, `/dev/gridtrip/breaker2`. Its own breaker is Q2 and its upstream breaker is Q1: Trip opens Q2, Close closes Q2, BFTrip (if R2's 50BF is enabled; it is off in the graded settings) opens Q1. `OwnClosed`, `UpstreamClosed` and `Jammed` in its GOOSE and in `breaker2` mean Q2, Q1 and Q2's mechanism. Operator writes as for `breaker` (`open_own`/`close_own` act on Q2, `close_upstream` on Q1).
- **Choice: a second breaker IED process, not one gt-breaker for both.** Each breaker IED is its own XCBR with its own GOOSE subscription and position GOOSE, as at two separate sites; a failure of one leaves the other working, and the existing gt-breaker changes only by an instance table (`src/qnx/common/gt_inst.h`).
- **gt-panel** `/api/state` adds `"relay2"` and `"breaker2"` (the node reads, or `null` when the nodes do not exist), so a front panel can draw Q2 and R2; the Q2 position, CT2 and tap load are in `plant.q2`.

## Timing on QEMU

Every wall clock number measured on the x86_64 QEMU target (sample lateness, sample to GOOSE, processing) is emulated: QNX runs under KVM nested inside WSL2, where a BPF write costs about 160 µs and a timer wakeup about 140 µs, and the host stalls the guest for tens of ms now and then. Those numbers say the loop works, not how fast QNX is on hardware. Operate times in model time (the sample clock) do not depend on the host.

## gt-panel (front panel server)

- Single process, `poll()` based HTTP/1.1 server on :8080, no third party libraries. Serves `web/` from `/data/gridtrip/www`.
- API (JSON):
  - `GET /api/state` → `{ "relay": <relay read>, "plant": <plant read>, "breaker": <breaker read> }`
  - `GET /api/events` → Server Sent Events, one `data:` per relay event line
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
