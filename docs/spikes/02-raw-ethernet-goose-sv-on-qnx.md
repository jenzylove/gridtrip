# Spike 2: raw Ethernet GOOSE and Sampled Values on QNX 8.0 io-sock

**Question:** can libiec61850 send and receive IEC 61850 GOOSE (EtherType 0x88B8) and Sampled Values (0x88BA) as raw Ethernet frames through BPF on QNX 8.0 io-sock, or do we need the routable UDP variants?

**Setup:** QNX 8.0 x86_64 under QEMU with KVM (mkqnximage), virtio-net `vtnet0` bridged to `br0` on the Ubuntu (WSL2) host. Host runs a native Linux build of the same libiec61850 tag.

**Run 1, send:** `goose_publisher_example vtnet0` and `sv_publisher_example vtnet0` on QNX; `tcpdump -i br0 'ether proto 0x88b8 or ether proto 0x88ba'` on the host.
- First attempt: `Error opening BPF file handle!`. The BSD layer only tries `/dev/bpf0` to `/dev/bpf98`; QNX 8.0 (like current FreeBSD) provides the cloning device `/dev/bpf`.
- After the fix: the host captured GOOSE `fe..14 > 01:0c:cd:01:00:01, 802.1Q vlan 0 p 4, ethertype 0x88b8`, gocbRef `simpleIOGenericIO/LLN0$GO$gcbAnalogValues`, stNum and sqNum counting; and SV `0x88ba` with svID `svpub1`, `svpub2`.

**Run 2, receive:** host `goose_publisher_example br0`, QNX `goose_subscriber_example vtnet0`.
- QNX's own `tcpdump -i vtnet0` saw the frames, but the subscriber reported nothing.
- Cause: the BPF filter compared the EtherType at offset 12 only. GOOSE is VLAN tagged, so offset 12 holds 0x8100 and the frame was dropped. BPF on BSD stacks sees the tag; Linux strips it before the packet socket, which is why this never showed on Linux.
- After the fix: `GOOSE event: stNum 1 sqNum 0, 1, 2 ... message is valid, allData {1234,19840101000000.000Z,5678}`.

**Upstream bugs found and fixed in patch 0004 (they affect every BSD platform, not only QNX):**
1. BPF device: try the cloning `/dev/bpf` first.
2. Non blocking mode: `ioctl(fd, F_GETFL)` and `fcntl(fd, F_SETFL, &optval)` (a pointer passed as the flags) replaced by `fcntl(F_GETFL)` and `fcntl(F_SETFL, optval)`.
3. EtherType filter accepts the type directly or behind an 802.1Q tag.
4. Destination address filter: it copied the bytes of the pointer `&addr` and used host byte order; BPF loads big endian words. Now built from the address bytes in network order.

**Verdict:** raw Ethernet GOOSE and SV work on QNX 8.0 in both directions. No UDP fallback is needed.
