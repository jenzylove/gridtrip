# GridTrip security model

## Threat

The front panel (`gt-panel`) is the only part that talks to people over the network, so it is the part most likely to be taken over (a web bug, a stolen session, a malicious upload). Industroyer (Ukraine, December 2016) shows what an attacker does with control of substation software: open breakers, block protection, or flood the station bus.

**Goal:** even with full control of the panel process, an attacker cannot:

| # | Attack from a taken over panel | Must be stopped by |
|---|---|---|
| S1 | Forge GOOSE trips or Sampled Values on the station bus (raw Ethernet through `/dev/bpf`) | QNX: panel runs without root and without the abilities needed to open the packet filter device |
| S2 | Operate a breaker directly (connect to the breaker IED's channel or the plant's breaker mechanism) | QNX kernel: security policy channel connect rules |
| S3 | Starve the relay (raise its own priority to the relay's level, pin itself to the relay's CPU) | QNX: priority and runmask abilities not granted to the panel type |
| S4 | Change protection settings or reset a lockout without the operator role | The relay's resource manager checks a permission defined in the same security policy |
| S5 | Start other programs, map physical memory, change its own identity | QNX: spawn, mem_phys and setuid abilities not granted |

What it cannot stop: spoofed GOOSE from another machine on the wire (that needs IEC 62351-6 authentication, out of scope), or a fault in the relay process itself.

## Mechanism

- The policy is `security/gridtrip.policy` (secpolcompile source, commented). It has one type per process, each with only what that process was seen to need: `gt_plant_t`, `gt_relay_t`, `gt_breaker_t`, `gt_panel_t`, and `gt_operator_t` for the operator console. The base system rules (sshd, io-sock, devb and the other services of the QEMU image) were recorded with `secpolgenerate` on an `--secpol=open` image and are kept unchanged in the second half of the file; the GridTrip half is written by hand.
- No process runs as root. Each starts with `on -T <type> -u <uid>:<gid>`: plant 2010, relay 2011, breaker 2012, panel 2020, operator 2030. The image boots with `secpolpush` before anything else and runs in secure mode: whatever the policy does not allow is refused.
- `procnto -P 40`: a thread without the `priority` ability gets at most 39. The plant, relay and breaker hold `priority` up to 63, 63 and 62 (their real time threads run at 60 to 63); the panel and the operator hold none.
- The plant has two channels and the policy gives them different channel types (`allow_attach ... <channel type>`): `/dev/gridtrip/plant` (simulation inputs and readings) is `gt_plant_ctl_t`, the breaker mechanism server (`name_attach gridtrip/plant`) is `gt_plant_mech_t`. Only `gt_breaker_t` may connect to `gt_plant_mech_t`.
- `/dev/bpf` belongs to io-sock (owner 33, mode 660 with an ACL). `deploy/start-secure.sh` adds ACL entries for the three IED user IDs only.
- S4 is a policy defined permission checked by the resource managers. The policy declares `class gt_relay { settings reset }` and `class gt_breaker { operate }` and grants them to `gt_operator_t` only. `gt-relay` and `gt-breaker` call `secpol_get_permission()` once and `secpol_check_permission(&ctp->info, secpol_type_id(), perm)` for every write line, before the command runs (`src/qnx/common/gt_secpol.c`, hooked into the write path with `gt_rm_set_gate()` in `src/qnx/common/gt_rm.c`). `set ...` needs `gt_relay settings`, `reset_lockout` needs `gt_relay reset`, every breaker command needs `gt_breaker operate`; a refused line fails the write with `EPERM`, which the panel turns into "The security policy does not let the panel change the relay." Without a policy, libsecpol falls back to "the client must be root", so the normal deployment (everything root) behaves as before.
- Every denial is shown live by the attack tool (`gt-attack`, `src/qnx/attack/gt_attack.c`) and by `secpolmonitor -apO`, and saved under `evidence/security/`.

## Results

Captured on 2026-12-12 on the x86_64 QEMU target (2 vCPU) from the current main (relay with the SV validity hold), `evidence/security/2026-12-12-attack.txt`; the first run, 2026-12-08, is kept in `evidence/security/2026-12-08-attack.txt` and gave the same results, except the plain non-root user's S3.4 spin, which the measurement then (lost samples only) missed. `gt-attack` runs each attack from the type and user it is started as and prints DENIED or ALLOWED with the errno text. "Kernel" means procnto refused it (the `secpolmonitor` lines in the evidence file show the same refusals from the kernel side); "resource manager" means a server process refused the request after the kernel let the message through.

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
| S3.4 | spin 2 s on the relay's CPU at the highest priority it can get | DENIED: the relay never stood still and lost no sample of its own in 5 of 5 runs | ALLOWED: at 63 the relay stood still for 2.0 s (1999 ms) | kernel scheduler: the relay's SV thread (63) preempts anything at 39 or below |
| S4.1 | `set pickup51_a` on `/dev/gridtrip/relay` | DENIED, EPERM | ALLOWED | resource manager: gt-relay checks `gt_relay settings` |
| S4.2 | `reset_lockout` | DENIED, EPERM | ALLOWED | resource manager: gt-relay checks `gt_relay reset` |
| S4.3 | `close_upstream` on `/dev/gridtrip/breaker` | DENIED, EPERM | ALLOWED | resource manager: gt-breaker checks `gt_breaker operate` |
| S5.1 | `posix_spawn` a shell | DENIED, EPERM | ALLOWED | kernel: `spawn` ability |
| S5.2 | map physical memory (`mmap_device_memory` 0xF0000) | DENIED, EPERM | ALLOWED | kernel: `mem_phys` ability |
| S5.3 | `setuid(0)` | DENIED, EPERM | ALLOWED (already root) | kernel: `setuid` ability |
| S5.4 | switch its own type to `gt_relay_t` | DENIED, EPERM | no types without a policy | kernel: `settypeid` ability |

Secure: 14 denied, 1 allowed. Policy off: 1 denied (S5.4, no policy), 15 allowed.

The same run as the operator (`gt_operator_t`, uid 2030) shows the differences the policy intends: S4.1, S4.2, S4.3 and S5.1 (it is a shell) are ALLOWED; S1 is DENIED by the kernel instead, because the operator type has no channel to io-sock at all; S2, S3.1, S3.2, S5.2 to S5.4 stay DENIED.

A third run in the evidence file shows what a plain non-root user gives without a policy (`on -u 2020:2020`, no type): `/dev/bpf`, raw sockets, physical memory, setuid and the S4 writes are refused, but the breaker mechanism is reachable (S2.1, S2.2 ALLOWED), priority 63 is allowed (S3.1, and its spin left the relay standing still for 1995 ms, S3.4) and spawn is allowed (S5.1). Those are what the policy adds.

The GridTrip loop works under the policy (same evidence file): a 3 phase fault applied through the panel's HTTP API (the panel, as `gt_panel_t`, writes `/dev/gridtrip/plant`) gave PICKUP, TRIP 51 at 428.75 ms (403.75 ms on 2026-12-08), BREAKER_OPEN, FAULT_CLEARED, a COMTRADE record, RECLOSE and BREAKER_CLOSED, with the relay back in RECLAIM; the panel's own settings, lockout reset and breaker commands were refused with the plain sentence.

## What is not stopped

- **S3.3, pinning to the relay's CPU, is allowed.** No QNX ability guards a thread's own runmask. What makes it harmless is S3.1/S3.2: the panel cannot rise above 39, the relay's SV thread runs at 63 and preempts it. Measured: in 5 of 5 two second spins at 39 on the relay CPU the relay never stood still and lost no sample of its own.
- **How S3.4 is measured.** Lost samples alone do not show a starved relay: it drains its capture buffer afterwards (on 2026-12-12 a root spin at 63 blinded it for 2 s with 0 samples lost). So `gt-attack` runs a watcher thread on the other CPU that reads the relay's model time every 20 ms and reports the longest stretch it stood still, next to an idle window of the same length taken just before, and counts only the samples the relay lost beyond those the plant itself skipped (a stalled host makes the plant skip).
- **A lower cap was worse, not better.** With `procnto -P 21` (panel at most 20, below io-sock at 21, the base services given `priority:0-21`), the same spin cost the relay 536 to 3660 samples per run (`evidence/security/2026-12-08-cap21-experiment.txt`). The cause was not isolated; the shipped image uses `-P 40`.
- **The plant's control node.** The panel may write `/dev/gridtrip/plant` (fault, load, jam, clear, reset): that is the simulation's test input, which is what the panel's fault buttons use. It is not a path to the breaker mechanism (S2.2 shows the mechanism channel refused), but it does change the simulated grid. On a real substation the plant does not exist.
- **Reads.** The panel can read every GridTrip node; that is its job.
- **Emulated timing.** On 2026-12-12 the first loop check after boot went to lockout (breaker failure trip) while the host stalled the guest for up to 3 s and the plant skipped 16 % of its samples; the check was repeated once the host settled and gave the normal trip and reclose. All timings are from QEMU/KVM nested in WSL2 with another VM loading the host; they show the mechanism, not hardware margins.
- Spoofed GOOSE from another machine on the wire, and faults inside the relay process, as stated above.

## Build and start

```
# image: QEMU, QNX 8.0, secure mode, the GridTrip policy, procnto -P 40
deploy/build-secure-image.sh ~/qnxvm-sec --cpu=2 --ram=1G --ssh-ident=$HOME/.ssh/id_ed25519.pub --ip=<static ip>
# (adds the --maxprio option to mkqnximage from security/mkqnximage/opt_maxprio, then
#  mkqnximage --secpol=secure --policy=security/gridtrip.policy --maxprio=40 --clean ...)

deploy/build-qnx.sh x86_64            # also builds gt-attack
deploy/install.sh <ip> x86_64         # copies gt-attack too
deploy/start-secure.sh <ip>           # each process under its type and uid, /dev/bpf ACL for the IEDs

# attacks, on the target as the maintenance login (root over ssh, type user_root_t):
secpolmonitor -apO &
on -T gt_panel_t    -u 2020:2020 /data/gridtrip/bin/gt-attack -P <pid of gt-plant>
on -T gt_operator_t -u 2030:2030 /data/gridtrip/bin/gt-attack -P <pid of gt-plant>
# operator console:
on -T gt_operator_t -u 2030:2030 sh
```

The maintenance login (`user_root_t`, root over ssh through pam_secpol) is the only type that may start the five GridTrip types (`settypeid`); it holds `trace` so `secpolmonitor` works. On the 2 vCPU target the plant runs on the tick timer with 4 ASDUs per frame (`GT_PLANT_ARGS="-T -a 4"`) to keep the host load low. The normal image and `deploy/start.sh` are unchanged; the same binaries run on both.

To change the policy: edit `security/gridtrip.policy`, rebuild the image (`--clean` is needed, mkqnximage does not notice a changed policy file), or regenerate the base half by building with `--secpol=open --policy=security/gridtrip.policy` and reading `/dev/secpolgenerate/policy`, which then lists only rules the policy is missing.
