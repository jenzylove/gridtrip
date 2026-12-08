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

- Each process runs under its own security policy type: `gt_plant_t`, `gt_relay_t`, `gt_breaker_t`, `gt_panel_t`, and an `gt_operator_t` for the operator console.
- The compiled policy is loaded at boot; the system runs in secure mode.
- Every denial is shown live (attack tool output and `secpolmonitor`) and saved under `evidence/security/`.
- Each row states whether the kernel enforces it or a resource manager enforces a policy defined permission.
