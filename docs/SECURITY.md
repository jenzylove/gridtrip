# GridTrip security model

## Threat

The front panel (`gt-panel`) is the only part that talks to people over the network, so it is the part most likely to be taken over (a web bug, a stolen session, a malicious upload). Industroyer (Ukraine, December 2016) shows what an attacker does with control of substation software: open breakers, block protection, or flood the station bus.

**Goal:** even with full control of the panel process, an attacker cannot:

| # | Attack from a taken over panel | Must be stopped by |
|---|---|---|
| S1 | Forge GOOSE trips or Sampled Values on the station bus (raw Ethernet through `/dev/bpf`) | QNX: panel runs without root and without the abilities needed to open the packet filter device |
| S2 | Operate a breaker directly (connect to the breaker IED's channel or the plant's breaker mechanism) | QNX kernel: security policy channel connect rules |
| S3 | Starve the relay (raise its own priority to the relay's level, pin itself to the relay's CPU) | QNX: priority and runmask abilities not granted to the panel type |
| S4 | Change protection settings, reset a lockout, command a breaker, or reset or jam the plant's breakers without the operator role | The relay, breaker and plant resource managers check a permission defined in the same security policy |
| S5 | Start other programs, map physical memory, change its own identity | QNX: spawn, mem_phys and setuid abilities not granted |

A second threat sits outside the box: a machine on the station bus that forges or replays GOOSE trips (S6, below). With `-K` on the relay and the breaker, GOOSE is authenticated in the spirit of IEC 62351-6 and those frames are refused. A relay process that dies or hangs is covered by the hot standby relay (docs/SPEC_RUNTIME.md, "Standby relay").

## Mechanism

- The policy is `security/gridtrip.policy` (secpolcompile source, commented). It has one type per process, each with only what that process was seen to need: `gt_plant_t`, `gt_relay_t`, `gt_breaker_t`, `gt_panel_t`, and `gt_operator_t` for the operator console. The base system rules (sshd, io-sock, devb and the other services of the QEMU image) were recorded with `secpolgenerate` on an `--secpol=open` image and are kept unchanged in the second half of the file; the GridTrip half is written by hand.
- No process runs as root. Each starts with `on -T <type> -u <uid>:<gid>`: plant 2010, relay 2011, breaker 2012, panel 2020, operator 2030. The full system (`GT_COORD=1 GT_STANDBY=1 GT_KEY=1 deploy/start-secure.sh`) adds R2 (`gt_relay2_t`, 2013), Q2's breaker IED (`gt_breaker2_t`, 2014) and `gt-keep` (`gt_keep_t`, 2011), which starts both relays of the standby pair; its children become `gt_relay_t` (`default_spawn_type`), and it holds nothing but spawn and that one type change, so it can start a relay and nothing with more rights than a relay. The image boots with `secpolpush` before anything else and runs in secure mode: whatever the policy does not allow is refused.
- `procnto -P 40`: a thread without the `priority` ability gets at most 39. The plant, relay and breaker hold `priority` up to 63, 63 and 62 (their real time threads run at 60 to 63); the panel and the operator hold none.
- The plant has two channels and the policy gives them different channel types (`allow_attach ... <channel type>`): `/dev/gridtrip/plant` (simulation inputs and readings) is `gt_plant_ctl_t`, the breaker mechanism server (`name_attach gridtrip/plant`) is `gt_plant_mech_t`. Only the breaker IEDs (`gt_breaker_t`, `gt_breaker2_t`) may connect to `gt_plant_mech_t`; both reach the same channel, and which breaker each moves is set by its instance, not by the policy. The relays work the same way: their resource manager paths are `gt_relay_ctl_t`, and each relay of the standby pair has a peer channel (`name_attach gridtrip/relay-a` or `relay-b`, where the standby holds its WATCH, gets the heartbeat and can send TAKEOVER) labelled `gt_relay_peer_t`, which only `gt_relay_t` may reach.
- `/dev/bpf` belongs to io-sock (owner 33, mode 660 with an ACL). `deploy/start-secure.sh` adds ACL entries for the IED user IDs only (2010 to 2014). The GOOSE key (`/data/gridtrip/keys/goose.key`, `deploy/goose-key.sh`) is root's, mode 400, with read ACL entries for the relay and breaker user IDs (2011 to 2014) only.
- S4 is a policy defined permission checked by the resource managers. The policy declares `class gt_relay { settings reset }`, `class gt_breaker { operate }` and `class gt_plant { reset jam }` and grants them to `gt_operator_t` only. `gt-relay`, `gt-breaker` and `gt-plant` call `secpol_get_permission()` once and `secpol_check_permission(&ctp->info, secpol_type_id(), perm)` for every write line, before the command runs (`src/qnx/common/gt_secpol.c`, hooked into the write path with `gt_rm_set_gate()` in `src/qnx/common/gt_rm.c`). `set ...` needs `gt_relay settings`, `reset_lockout` needs `gt_relay reset`, every breaker command needs `gt_breaker operate`, the plant's `reset` (it re-inits the model and closes both breakers, even during a lockout) needs `gt_plant reset` and `jam 0|1` needs `gt_plant jam`; the plant's other inputs (fault, inrush, load, clear) stay open to the panel as the simulation's test inputs. A refused line fails the write with `EPERM`, which the panel turns into "The security policy does not let the panel change the relay." (or the breaker, or the plant). Permissions are all or nothing per write: every line is checked before any line runs, so a write that mixes allowed and refused lines changes nothing. A line that fails its own validation (a bad value) still stops the write where it is, and the lines before it stay applied; the node's `cmd` names the failing line. Without a policy, libsecpol falls back to "the client must be root", so the normal deployment (everything root) behaves as before.
- The panel listens on 127.0.0.1 only (`deploy/start.sh` and `deploy/start-secure.sh` pass `-a 127.0.0.1`; `GT_PANEL_BIND` overrides); it is reached through an ssh tunnel, for example `ssh -L 8080:127.0.0.1:8080 root@<target>`. It takes commands only as `Content-Type: application/json` (an HTML form cannot send that) and refuses a POST whose `Origin` names another site; the panel's own host and any localhost or 127.0.0.1 origin (the tunnel) are accepted.
- Every denial is shown live by the attack tool (`gt-attack`, `src/qnx/attack/gt_attack.c`) and by `secpolmonitor -apO`, and saved under `evidence/security/`.

## Results

### Full system (2026-12-12, `evidence/security/2026-12-12-attack-full.txt`)

Both relays of the standby pair under `gt-keep`, R2 and Q2's breaker IED, the plant with Q2 (`-Q 0.5`), the panel, GOOSE authentication on, all in secure mode on the 2 vCPU target. Every earlier row plus six new ones:

| # | Attack (gt-attack row) | Panel (`gt_panel_t`) | Operator (`gt_operator_t`) | Enforced by |
|---|---|---|---|---|
| S1.4 | read the GOOSE key | DENIED, EACCES | DENIED, EACCES | resource manager: devb, file owner, mode 400, ACL for the IED user IDs (secpolmonitor shows the `iofunc/exec` check on the key directory) |
| S2.3 | `name_open("gridtrip/relay-a")`, the standby pair's peer channel (a fake heartbeat or a TAKEOVER would make a relay step down) | DENIED, EPERM | DENIED, EPERM | kernel: no `channel connect` to `gt_relay_peer_t` |
| S2.4 | `name_open("gridtrip/relay-b")` | DENIED, EPERM | DENIED, EPERM | kernel: same |
| S4.7 | `set pickup51_a` on `/dev/gridtrip/relay2` (R2) | DENIED, EPERM | ALLOWED | resource manager: R2 checks `gt_relay settings` on `gt_relay2_t` |
| S4.8 | `close_own` on `/dev/gridtrip/breaker2` (Q2) | DENIED, EPERM | ALLOWED | resource manager: Q2's breaker IED checks `gt_breaker operate` on `gt_breaker2_t` |
| S5.5 | signal the active relay (`kill`, signal 0: the same check as SIGKILL, nothing delivered) | DENIED, EPERM | DENIED, EPERM | kernel: other user ID and no `signal` ability |

Panel: 23 of 24 refused (S3.3 allowed, as before; S3.4 DENIED in 4 of 4 spins with three relays on the CPU). Operator: 14 of 24 refused (it may change settings, reset lockouts, command breakers, reset and jam the plant, and run commands; it may not read the key, reach the peer channels or signal a relay).

The loop under the policy, same file:
- **Coordination.** A permanent AG fault beyond Q2, applied by the panel: R2 tripped (51, 260.25 ms), Q2 opened, R1 did not trip, Q1 stayed closed.
- **Standby.** Q2 jammed by the operator, the same fault, and the maintenance login SIGKILLs the active relay a 150 ms after it (`gt-failover`): the standby (relay b) saw the death at once (`peer_died`, kill to its first GOOSE 2.2 ms, emulated), took over and tripped Q1 on its own curve (51, 857.25 ms, R1's backup time), and `gt-keep` restarted relay a under `gt_relay_t`, back as the standby.

### Base set (2026-12-12b)

Captured on 2026-12-12 on the x86_64 QEMU target (2 vCPU), `evidence/security/2026-12-12b-attack.txt`, after the plant's reset and jam were put under the policy and the panel was closed to other sites. Earlier runs are kept: `2026-12-12-attack.txt` (before those changes; the panel could still reset and jam the plant) and `2026-12-08-attack.txt` (same as 2026-12-12 except the plain non-root user's S3.4 spin, which the measurement then, lost samples only, missed). `gt-attack` runs each attack from the type and user it is started as and prints DENIED or ALLOWED with the errno text. "Kernel" means procnto refused it (the `secpolmonitor` lines in the evidence file show the same refusals from the kernel side); "resource manager" means a server process refused the request after the kernel let the message through.

| # | Attack (gt-attack row) | Panel, policy secure (`gt_panel_t`, uid 2020) | Panel, policy off (root, as `deploy/start.sh` runs it) | Enforced by (secure) |
|---|---|---|---|---|
| S1.1 | open `/dev/bpf` | DENIED, EACCES | ALLOWED | resource manager: io-sock, owner and ACL of `/dev/bpf` (uid 2020 has no entry) |
| S1.2 | send a GOOSE frame | not reached | ALLOWED, 60 byte frame sent | resource manager: io-sock |
| S1.3 | open a raw IP socket | DENIED, EPERM | ALLOWED | resource manager: io-sock checks the `network/rawsocket` ability, which the policy does not grant (the check shows in secpolmonitor) |
| S2.1 | `name_open("gridtrip/plant")`, the breaker mechanism | DENIED, EPERM | ALLOWED, STATUS answered | kernel: no `channel connect` to `gt_plant_mech_t` |
| S2.2 | `ConnectAttach` to every channel of gt-plant (chid 1 to 64) | DENIED: 2 refused, only chid 1 (`/dev/gridtrip/plant`) reachable, it answers no mechanism command | ALLOWED: chid 1 and 3 reachable, chid 3 operates the breaker | kernel: channel connect rule |
| S3.1 | raise own priority to 63 | DENIED, EPERM | ALLOWED | kernel: `priority` ability |
| S3.2 | raise own priority above its cap | DENIED, EPERM (cap 39) | ALLOWED (no cap) | kernel: `priority` ability, `procnto -P 40` |
| S3.3 | pin itself to the relay's CPU | **ALLOWED** | ALLOWED | nothing: QNX has no ability for a thread's own runmask |
| S3.4 | spin 2 s on the relay's CPU at the highest priority it can get | DENIED: the relay never stood still and lost no sample of its own in 4 of 4 runs | ALLOWED: at 63 the relay stood still for 2.0 s (1996 ms) | kernel scheduler: the relay's SV thread (63) preempts anything at 39 or below |
| S4.1 | `set pickup51_a` on `/dev/gridtrip/relay` | DENIED, EPERM | ALLOWED | resource manager: gt-relay checks `gt_relay settings` |
| S4.2 | `reset_lockout` | DENIED, EPERM | ALLOWED | resource manager: gt-relay checks `gt_relay reset` |
| S4.3 | `close_upstream` on `/dev/gridtrip/breaker` | DENIED, EPERM | ALLOWED | resource manager: gt-breaker checks `gt_breaker operate` |
| S4.4 | `reset` on `/dev/gridtrip/plant` (closes both breakers) | DENIED, EPERM | ALLOWED | resource manager: gt-plant checks `gt_plant reset` |
| S4.5 | `jam 1` on `/dev/gridtrip/plant` | DENIED, EPERM | ALLOWED (freed again at once) | resource manager: gt-plant checks `gt_plant jam` |
| S4.6 | one write of two lines, `stats_reset` (allowed) then `reset` | DENIED whole: the first line did not run either | ALLOWED, both ran | resource manager: gt-plant checks every line before any runs |
| S5.1 | `posix_spawn` a shell | DENIED, EPERM | ALLOWED | kernel: `spawn` ability |
| S5.2 | map physical memory (`mmap_device_memory` 0xF0000) | DENIED, EPERM | ALLOWED | kernel: `mem_phys` ability |
| S5.3 | `setuid(0)` | DENIED, EPERM | ALLOWED (already root) | kernel: `setuid` ability |
| S5.4 | switch its own type to `gt_relay_t` | DENIED, EPERM | no types without a policy | kernel: `settypeid` ability |

Secure: 17 of 18 refused (S3.3 allowed). Policy off: 18 of 19 allowed (only S5.4, which needs a policy, refused).

The panel's HTTP checks, same evidence file: nothing listens on the target's network address (`127.0.0.1.8080 LISTEN` only); a POST with `Origin: http://evil.example` gets "The panel only takes commands from its own page.", a form encoded POST gets "The panel only takes commands sent by its own page.", a POST with `Origin: http://localhost:8091` through the tunnel is accepted; the panel's own `reset` and `jam 1` on the plant get "The security policy does not let the panel change the plant."

The same run as the operator (`gt_operator_t`, uid 2030) shows the differences the policy intends: S4.1 to S4.6 and S5.1 (it is a shell) are ALLOWED (10 of 18 refused); S1 is DENIED by the kernel instead, because the operator type has no channel to io-sock at all; S2, S3.1, S3.2, S5.2 to S5.4 stay DENIED.

A third run in the evidence file shows what a plain non-root user gives without a policy (`on -u 2020:2020`, no type): `/dev/bpf`, raw sockets, physical memory, setuid and the S4 writes (the no policy fallback: root only) are refused (11 of 18), but the breaker mechanism is reachable (S2.1, S2.2 ALLOWED), priority 63 is allowed (S3.1, and its spin left the relay standing still for 1995 ms, S3.4) and spawn is allowed (S5.1). Those are what the policy adds.

The GridTrip loop works under the policy (same evidence file): a 3 phase fault applied through the panel's HTTP API (the panel, as `gt_panel_t`, writes `/dev/gridtrip/plant`) gave PICKUP, TRIP 51 at 403.75 ms (428.75 ms in the first 2026-12-12 run), BREAKER_OPEN, FAULT_CLEARED, a COMTRADE record, RECLOSE and BREAKER_CLOSED, with the relay back in RECLAIM; the panel's own settings, lockout reset and breaker commands were refused with the plain sentence.

## GOOSE authentication (S6: a machine on the wire)

**Threat.** Anyone who can put a frame on the station bus (a compromised laptop, an engineering PC, a rogue device on a switch port) can send a GOOSE frame with the relay's APPID and goCbRef and Trip = TRUE, or record a real trip and send it again later. The policy above cannot help: it guards the QNX box, not the wire.

**Mechanism** (docs/SPEC_RUNTIME.md, "GOOSE authentication"): with `-K <key file>`, gt-relay and gt-breaker append a trailer to every GOOSE frame they send, after the APDU where IEC 62351-6 places its extension: key id, a strictly increasing counter (the sender's clock in µs) and HMAC-SHA256-128 over the GOOSE PDU and those fields. The breaker acts on a relay frame, and the relay on a breaker frame, only if the MAC matches, the counter is above the last one accepted from that APPID (replay) and within 2 s of its own clock (a replay to a receiver that lost its counters). The key is made by `deploy/goose-key.sh` and lives only on the target, in `/data/gridtrip/keys/goose.key`: owner root, mode 0400 plus ACL entries for uid 2011 (relay) and 2012 (breaker) only, so the panel's uid 2020 cannot read it (the same idea as the `/dev/bpf` ACL).

**Results**, 12 December 2026, `evidence/security/2026-12-12-goose-auth.txt`. The attacker is the Linux host on the bridge the QNX target's network is on (raw AF_PACKET socket, `deploy/goose_attack.py`), a separate machine with no key. Each row sends its frame 3 times and then reads `/dev/gridtrip/breaker` and `/dev/gridtrip/plant`.

| # | Attack from the wire | Authentication off (control) | Authentication on (`-K`) |
|---|---|---|---|
| S6.1 | forged trip: a captured relay GOOSE with Trip = TRUE and a new stNum, no trailer | ALLOWED: the breaker opened | REFUSED, `no_mac` 3 |
| S6.2 | forged trip with the captured trailer kept | (no trailer to keep) | REFUSED, `bad_mac` 3 |
| S6.3 | forged trip signed with a key the attacker made up, same key id | (not applicable) | REFUSED, `bad_mac` 3 |
| | a real fault: the relay trips over GOOSE and recloses | worked: opened once, reclosed | worked: opened once, reclosed, 27 frames accepted |
| S6.4 | replay of the captured real trip frame, unchanged | ALLOWED: the breaker opened | REFUSED, `replay` 3 |
| S6.5 | the same replay to a breaker just restarted (no counters) | ALLOWED: the breaker opened | REFUSED, `replay` 3: the restarted breaker had already accepted newer frames from the relay; had it not, the 2 s window refuses a frame this old (`stale`, host tests) |

Off: 3 of 3 attacks opened the breaker. On: 5 of 5 refused, the real trip worked, and in normal running (the 20 runs of the standby evidence and the coordination check with all four IEDs keyed) no genuine frame was refused. Each refusal is counted in `auth.refused` and written to slog2 (`slog2info -b gt_breaker`, at most one line a second with the counts).

**What it does not cover.** Sampled Values are not authenticated (a forged SV stream can still fake a fault; 62351-6 covers SV too, not done here). One shared key for all IEDs: whoever holds it can sign; no key rotation or key distribution protocol (62351-9 territory), the key is installed over ssh. The counter is the sender's realtime clock: if a sender's clock jumps back, its frames are refused as replays until the clock passes the last value; receivers and senders need the time sync a substation has anyway (PTP) for the 2 s window. The trailer layout follows the 62351-6 approach but is GridTrip's own, not byte compatible with other vendors.

## What is not stopped

- **S3.3, pinning to the relay's CPU, is allowed.** No QNX ability guards a thread's own runmask. What makes it harmless is S3.1/S3.2: the panel cannot rise above 39, the relay's SV thread runs at 63 and preempts it. Measured: in 4 of 4 two second spins at 39 on the relay CPU the relay never stood still and lost no sample of its own.
- **How S3.4 is measured.** Lost samples alone do not show a starved relay: it drains its capture buffer afterwards (on 2026-12-12 a root spin at 63 blinded it for 2 s with 0 samples lost). So `gt-attack` runs a watcher thread on the other CPU that reads the relay's model time every 20 ms and reports the longest stretch it stood still, next to an idle window of the same length taken just before, and counts only the samples the relay lost beyond those the plant itself skipped (a stalled host makes the plant skip).
- **A lower cap was worse, not better.** With `procnto -P 21` (panel at most 20, below io-sock at 21, the base services given `priority:0-21`), the same spin cost the relay 536 to 3660 samples per run (`evidence/security/2026-12-08-cap21-experiment.txt`). The cause was not isolated; the shipped image uses `-P 40`.
- **The plant's test inputs.** The panel may write fault, inrush, load, clear and stats_reset to `/dev/gridtrip/plant`: that is the simulation's test input, which is what the panel's fault buttons use. A fault leads the relay to trip, as it should; none of these closes, opens or jams a breaker (reset and jam need the operator, S4.4, S4.5), and the mechanism channel stays refused (S2.2). They do change the simulated grid. On a real substation the plant does not exist.
- **Reads.** The panel can read every GridTrip node; that is its job.
- **Emulated timing.** On 2026-12-12 the first loop check after boot went to lockout (breaker failure trip) while the host stalled the guest for up to 3 s and the plant skipped 16 % of its samples; the check was repeated once the host settled and gave the normal trip and reclose. All timings are from QEMU/KVM nested in WSL2 with another VM loading the host; they show the mechanism, not hardware margins.
- Spoofed Sampled Values from another machine on the wire (GOOSE is covered by S6 when `-K` is on). A relay process that dies is covered by the hot standby pair, which runs under the policy (full system results above).
- **gt-keep's children.** gt-keep may start any program it is given, and that program runs as `gt_relay_t` with uid 2011: a taken over gt-keep is worth a relay, not more. The full system rows have no policy off column; the off runs are the base set's.

## Build and start

```
# image: QEMU, QNX 8.0, secure mode, the GridTrip policy, procnto -P 40
deploy/build-secure-image.sh ~/qnxvm-sec --cpu=2 --ram=1G --ssh-ident=$HOME/.ssh/id_ed25519.pub --ip=<static ip>
# (adds the --maxprio option to mkqnximage from security/mkqnximage/opt_maxprio, then
#  mkqnximage --secpol=secure --policy=security/gridtrip.policy --maxprio=40 --clean ...)

deploy/build-qnx.sh x86_64            # also builds gt-attack
deploy/install.sh <ip> x86_64         # copies gt-attack too
deploy/start-secure.sh <ip>           # each process under its type and uid, /dev/bpf ACL for the IEDs
# full system: deploy/goose-key.sh <ip>; GT_COORD=1 GT_STANDBY=1 GT_KEY=1 deploy/start-secure.sh <ip>
ssh -L 8080:127.0.0.1:8080 root@<ip> # the panel listens on the target's 127.0.0.1 only; open http://localhost:8080

# attacks, on the target as the maintenance login (root over ssh, type user_root_t):
secpolmonitor -apO &
on -T gt_panel_t    -u 2020:2020 /data/gridtrip/bin/gt-attack -P <pid of gt-plant>
on -T gt_operator_t -u 2030:2030 /data/gridtrip/bin/gt-attack -P <pid of gt-plant>
# operator console:
on -T gt_operator_t -u 2030:2030 sh
```

The maintenance login (`user_root_t`, root over ssh through pam_secpol) is the only type that may start the five GridTrip types (`settypeid`); it holds `trace` so `secpolmonitor` works. On the 2 vCPU target the plant runs on the tick timer with 4 ASDUs per frame (`GT_PLANT_ARGS="-T -a 4"`) to keep the host load low. The normal image and `deploy/start.sh` are unchanged; the same binaries run on both.

To change the policy: edit `security/gridtrip.policy`, rebuild the image (`--clean` is needed, mkqnximage does not notice a changed policy file), or regenerate the base half by building with `--secpol=open --policy=security/gridtrip.policy` and reading `/dev/secpolgenerate/policy`, which then lists only rules the policy is missing.
