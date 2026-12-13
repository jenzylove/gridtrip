# Spike 3: a standby relay on another node over Qnet

**Question:** can relay b on one QNX node hold its WATCH `MsgSend` on relay a on another node over Qnet (`/net/<node>/...`), so that the kernel death notice covers a whole box failing and not only the relay process dying?

**Verdict: no, not on QNX 8.0.** Qnet is not part of QNX SDP 8.0. There is no Qnet manager in the SDP, none in the QNX Software Center catalog for 8.0, none on a booted QNX 8.0 target, and the QNX 8.0 documentation has no Qnet pages. Step 2 (a cross node standby pair over Qnet) was not built. The standby pair stays as it is: two relay processes in one QNX instance, death notice for a relay process that dies, heartbeat for one that hangs.

Run on 13 December 2026 by following the steps below. Nothing here was tuned or skipped; every check that was run is listed.

## What Qnet would need

On QNX 6.x to 7.1 Qnet is `lsm-qnet.so`, a module loaded into the io-pkt network stack (`io-pkt-v6-hc -p qnet`), which creates `/net/<node>` for every node it finds. Cross node names use `gns` (global name service) with `name_attach(..., NAME_FLAG_ATTACH_GLOBAL)`, or a plain `open("/net/<node>/dev/name/local/<name>")`. QNX 8.0 replaced io-pkt with io-sock, which loads `mods-*.so` modules, not `lsm-*.so`.

## Checks and their output

**1. The installed SDP (`~/qnx800`, QNX SDP 8.0 in WSL Ubuntu).**

```
$ cd ~/qnx800 && find . -iname '*qnet*'
(no output)
$ ls target/qnx/x86_64/lib/dll | grep -i -E '^(lsm|mods)'
mods-pci-diag.so  mods-pci.so  mods-phy-diag.so  mods-phy.so  mods-usb-diag.so  mods-usb.so   (and their .sym)
$ ls target/qnx/x86_64/sbin target/qnx/x86_64/usr/sbin | grep -i -E 'gns|qnet'
(no output)
$ strings target/qnx/x86_64/sbin/io-sock | grep -ci qnet
0
$ strings target/qnx/x86_64/lib/libc.so* | grep -ci qnet
0
$ strings target/qnx/x86_64/boot/sys/procnto-smp-instr | grep -ci qnet
96            (trace event names such as _NTO_TRACE_SEC_QNET_CONNECT)
```

The kernel keeps its Qnet hooks (`NetCred`, `NetVtid`, `NetUnblock`, `NetInfoscoid`, `NetSignalKill` in `sys/neutrino.h`, under "QNET private kernel interface"), but the network manager that would use them is absent: no `lsm-qnet.so`, no io-sock module for it, no `gns`.

`mkqnximage --help` has no Qnet option (searched for `qnet` and `net`: only `--hostname`, `--macaddr` and the NTP note).

**2. The QNX Software Center catalog for this account** (`~/.qnx/swupdate/server-cache/*/content.xml` and `packages.json`, the repositories `qnx800` and `seeds`). All `com.qnx.qnx800.target.net.*` packages: curl, devs (adinphy, cgem, clk.xilinx, cpsw, dpaa2, dwc, dwceqos, ffec, genet, marvellphy, mv_mGphy, mxlphy, ravb, rt, rt9010phy), devsddk, devsfdt, devspci, devsusb, devsvirtio, devutils, dhcp, iosock, iperf2, iperf3, mdnsresponder, modsphy, netmap, nfs, ntp, openSSH, pcap, ptpd2, tcpdump, unbound, utils, utils.if_up, utils.ifwatchd, vdevpeernet, wpa_supplicant (2.10 and 2.11 for io-sock). No qnet package. The one Qnet entry in the whole catalog is `com.qnx.sdp.target.net.qnet` at version `7.0.567`, a dependency of the SDP 7.0 seed: an io-pkt module for QNX 7.0, which cannot load into QNX 8.0's io-sock.

**3. A booted QNX 8.0 target.** New VM `~/qnxvm-qa` (mkqnximage, x86_64, 2 vCPU, 1 GB, hostname `qa`, MAC 52:54:00:46:ec:11, 172.31.3.21 on bridge br2), booted with KVM and checked over SSH:

```
# uname -a
QNX qa 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64
# ls -ld /net
ls: /net: No such file or directory
# ls /dev/io-net /proc/qnetstats
ls: /dev/io-net: No such file or directory
ls: /proc/qnetstats: No such file or directory
# pidin -F "%N %A" | grep -i -E "io-sock|qnet"
io-sock            io-sock -m phy -m pci -m usb -d vtnet_pci
# find / -iname "*qnet*"
(no output)
# ls /dev/name
ls: /dev/name: No such file or directory
# which gns
(no output)
```

The VM was stopped by its PID afterwards. A second VM was not built: with no Qnet on the first there is nothing to connect.

**4. QNX documentation.** HTTP status of the same pages in the 7.1 and 8.0 documentation (curl, 13 December 2026):

```
200 https://www.qnx.com/developers/docs/7.1/com.qnx.doc.neutrino.utilities/topic/l/lsm-qnet.so.html
404 https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.utilities/topic/l/lsm-qnet.so.html
200 https://www.qnx.com/developers/docs/7.1/com.qnx.doc.neutrino.prog/topic/qnet.html
404 https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.prog/topic/qnet.html
200 https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.utilities/topic/i/io-sock.html   (control: the 8.0 docs answer)
```

The io-sock guide and the io-pkt to io-sock migration guide of QNX 8.0 do not mention Qnet.

## What was not measured, and why

None of the planned measurements could run: `ls /net` from node B, a `name_open` and `MsgSend` across `/net`, the time for a blocked `MsgSend` to fail when the remote process is killed, the time when the whole remote VM is killed, and the Qnet options that tune node down detection. No numbers are given for them.

## What this means for GridTrip

- The judge's point stands as stated: the hot standby pair runs in one QNX instance, so the kernel death notice covers a relay process that dies (SIGKILL, crash), not the box failing. That is what the README and docs/notes/stakes.md already claim, and no claim changes.
- A standby on a second box on QNX 8.0 would have to find a dead peer without the kernel: by its missing heartbeat (GOOSE or SV from it stopping, or a UDP heartbeat), which is case C and E of docs/notes/stakes.md (kill to takeover about 500 ms with the QEMU window). That is not built here.
- What the same instance pair does give, and Linux pidfd does too for a local process: a notice with no timer when the relay process dies. What QNX adds on top in the current design is the rest of the same channel: the heartbeat pulse with the sample count (`MsgDeliverEvent`, updateable event), the fencing `TAKEOVER`, and the rejoin by `name_open` and `STATUS`, all over one message passing connection.
