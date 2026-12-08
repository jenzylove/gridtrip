# Spike 1: does libiec61850 cross build for QNX 8.0?

**Question:** can the upstream stack (v1.6.2.1) be built with the QNX SDP 8.0 toolchain (qcc 12.2.0) for x86_64 and aarch64le, and what has to change?

**Run:** `port/build.sh x86_64` and `port/build.sh aarch64le` from a fresh clone, QNX SDP 8.0 (build 141) on Ubuntu in WSL2.

**What broke without patches:**
- The HAL CMake has no QNX branch, so it falls back to the Linux HAL: `linux/filter.h` and `linux/version.h` do not exist on QNX.
- QNX `struct dirent` has no `d_type`.
- The library links `-lpthread -lrt`; on QNX threads and clocks are in libc and there is no libpthread.
- `hal/socket/bsd/socket_bsd.c` sets `pollfd.events = POLL_IN`. `POLL_IN` is a SIGPOLL `si_code` from signal.h, not a poll flag; it only works on Linux and FreeBSD because both define it as 1, the same value as `POLLIN`. QNX does not expose it there, so the build fails. This is an upstream bug on every platform.

**Patches (port/patches):**
1. `0001` CMake: a QNX branch using the BSD socket and BPF Ethernet layers (io-sock is derived from the FreeBSD stack), POSIX threads, and QNX link libraries (`socket`, `m`).
2. `0002` `POLL_IN` to `POLLIN` in the BSD socket layer.
3. `0003` directory listing on QNX: `dircntl(D_FLAG_STAT)` and the `dirent_extra` stat record instead of `d_type`.

**Output:** 459 of 459 build steps for each architecture; `libiec61850.so.1.6.2` and 39 example programs, ELF with interpreter `/usr/lib/ldqnx-64.so.2` (x86_64) and ARM aarch64.

**Verdict:** builds. Still unproven: that it runs on a QNX target, and that raw Ethernet (GOOSE and Sampled Values) works through BPF on io-sock. That is spike 2.
