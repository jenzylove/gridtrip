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

## gt-plant (primary plant and merging unit)

- Owns a `gt_grid_t` and steps it once per sample period (250 µs), driven by a QNX timer delivering a pulse to its own channel (`timer_create(CLOCK_MONOTONIC, SIGEV_PULSE)`); `ClockPeriod` set to 50 µs or finer at start (document the effect). Sample thread at SCHED_FIFO priority 60, pinned with a runmask.
- Each sample: publish one SV frame with the four currents and voltages.
- Breaker mechanism: registers `name_attach("gridtrip/plant")`; accepts typed messages `{OPEN_OWN, CLOSE_OWN, OPEN_UPSTREAM, CLOSE_UPSTREAM}` (only gt-breaker sends these) and applies them with `gt_grid_cmd`.
- Resource manager `/dev/gridtrip/plant`:
  - read: one JSON object `{"t_ns":..,"own_closed":1,"up_closed":1,"jammed":0,"fault_active":0,"fault_t_ns":-1,"i_rms":[..3],"load_mva":..,"samples":..,"late_samples":..,"max_late_us":..}`
  - write (one command per line): `fault <3PH|AG|BG|CG|AB|BC|CA> <location 0..1> <rf_ohm> <inception_deg> <temp|perm>`, `inrush <peak_a> <tau_s> <h2_share>`, `load <mva>`, `jam <0|1>`, `clear` (removes a fault), `reset` (re-init the model).
- Timing stats: lateness of each sample versus its deadline (ClockCycles), max and count over 250 µs late.

## gt-breaker (breaker IED, XCBR)

- Subscribes to the relay GOOSE. Rising Trip → MsgSend OPEN_OWN to the plant; Close pulse → CLOSE_OWN; BFTrip → OPEN_UPSTREAM. Upstream reclose only by operator (`/dev/gridtrip/breaker` write `close_upstream`).
- Reads breaker state back from the plant (MsgSend reply carries the state) and publishes breaker GOOSE on every change and as heartbeat.
- On the Pi: drives two GPIO outputs (own breaker relay module, upstream relay module). Lamp ON = breaker closed. GPIO pins by command line; absent on QEMU.
- Resource manager `/dev/gridtrip/breaker`: read JSON state, write `close_upstream`, `open_own`, `close_own` (operator commands).
- Receive thread SCHED_FIFO priority 62.

## gt-relay (protection relay)

- SV subscriber thread at SCHED_FIFO priority 63 (highest in the system), pinned to its own CPU: for each ASDU convert to amps and call `gt_relay_step` with `t_ns` = smpCnt based sample time (continuous, wrap aware), `breaker_closed` from the latest breaker GOOSE.
- On `cmd` change publish the relay GOOSE immediately (and retransmit). Record ClockCycles at SV frame receive and at GOOSE send; keep per trip "sample in to trip out" latency and a histogram.
- COMTRADE: a `gt_rec_t` with 4 cycles pre and 20 cycles post trigger; trigger on first PICKUP/TRIP; files written by a low priority writer thread to `/data/gridtrip/records/<yyyymmdd-hhmmss>-<n>.cfg/.dat`.
- Resource manager `/dev/gridtrip/relay`:
  - read: JSON status `{"t_ns","picked50":[3],"picked51":[3],"blocked":[3],"trip","close","bf_trip","ar_state","shot","lockout","i_rms":[3],"settings":{...},"trips":n,"last_trip":{"element","phase","i_a","t_fault_ns","t_trip_ns","sample_to_goose_us"},"latency_us":{"max","p99","n"},"sv":{"frames","lost","late"}}`
  - write: `set <name> <value>` for each `gt_settings_t` field (names as in relay.h), `reset_lockout`. Settings are validated with `gt_settings_validate`; invalid writes return EINVAL.
- Resource manager `/dev/gridtrip/events`: read returns new events as JSON lines (per open file descriptor cursor), blocking read supported so the panel can stream.
- Pulses: SV thread notifies the writer and event threads with `MsgSendPulse`, never blocking.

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
- Every process logs with slog2 (`slog2_register`, buffer set named after the process).
- Clean shutdown on SIGTERM.
