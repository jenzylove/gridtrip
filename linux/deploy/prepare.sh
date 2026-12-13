#!/bin/bash
# GridTrip Linux build: one setting before any measured run (docs/notes/linux-compare.md).
# The plant arms its 250 us timer on CLOCK_MONOTONIC and judges each sample's
# lateness on ClockCycles (the generic counter, CNTVCT). chrony slews
# CLOCK_MONOTONIC (here by about -5.9 ppm), so the two drift apart by more than a
# sample period within a minute and every later sample would count as late. The
# QNX image runs no time daemon. So: stop chrony and set the kernel's frequency
# correction to 0, then show the drift that is left over 10 s. Run as root.
set -u
systemctl stop chrony 2>/dev/null; systemctl stop systemd-timesyncd 2>/dev/null
python3 - <<'PY'
import ctypes
class T(ctypes.Structure):
    _fields_ = [('modes', ctypes.c_uint), ('offset', ctypes.c_long), ('freq', ctypes.c_long), ('maxerror', ctypes.c_long),
                ('esterror', ctypes.c_long), ('status', ctypes.c_int), ('constant', ctypes.c_long), ('precision', ctypes.c_long),
                ('tolerance', ctypes.c_long), ('tv_sec', ctypes.c_long), ('tv_usec', ctypes.c_long), ('tick', ctypes.c_long),
                ('pad', ctypes.c_byte * 200)]
t = T(); t.modes = 0x0002; t.freq = 0          # ADJ_FREQUENCY = 0
r = ctypes.CDLL(None).adjtimex(ctypes.byref(t))
t2 = T(); ctypes.CDLL(None).adjtimex(ctypes.byref(t2))
print("adjtimex: frequency correction now %.3f ppm, tick %d" % (t2.freq / 65536.0, t2.tick))
PY
cat > /tmp/gt_drift.c <<'C'
#include <stdio.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>
static uint64_t cv(void){uint64_t v;__asm__ __volatile__("isb; mrs %0, cntvct_el0":"=r"(v));return v;}
static uint64_t fq(void){uint64_t v;__asm__ __volatile__("mrs %0, cntfrq_el0":"=r"(v));return v;}
static int64_t mn(clockid_t c){struct timespec t;clock_gettime(c,&t);return t.tv_sec*1000000000LL+t.tv_nsec;}
int main(){uint64_t f=fq();int64_t m0=mn(CLOCK_MONOTONIC);uint64_t c0=cv();sleep(10);int64_t m1=mn(CLOCK_MONOTONIC);uint64_t c1=cv();
double cns=(double)(c1-c0)*1e9/f;printf("CLOCK_MONOTONIC minus the generic counter over %.3f s: %.1f ns (%.3f ppm)\n",cns/1e9,(m1-m0)-cns,((m1-m0)-cns)/cns*1e6);return 0;}
C
gcc -O2 -o /tmp/gt_drift /tmp/gt_drift.c && /tmp/gt_drift
