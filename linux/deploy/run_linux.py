#!/usr/bin/env python3
"""Run the QNX runners in deploy/ unchanged against the Linux build.

The runners talk to the target over ssh with QNX shell commands
(cat /dev/gridtrip/relay, echo 'fault ...' > /dev/gridtrip/plant, pidin) and
start the stack with deploy/start.sh. This wrapper loads a runner, rewrites
only those remote commands to their Linux form (gtctl for the resource
manager paths, ps for pidin, linux/deploy/start.sh on the target), and then
calls the runner's own main(). The fault sequences, timing reads, thresholds,
counting and output format are the runner's own code.

Usage: run_linux.py <runner> <runner args...>
  runner: live_latency | live_standby | live_load | live_scenarios
Environment:
  GT_LOAD_PROFILE=low    live_load: run 15's placement (docs/notes/hardware.md):
                         the 2 to 30 ms bursts at priority 50 on the relay's
                         CPU 3, a second burst thread at priority 63 on CPU 0
  GT_BG_LOAD=relay|low   any runner: keep a CPU load running for the whole run
                         (relay: run 10's load, priority 63 bursts of 2 to 30 ms
                         every 100 ms on CPU 3 and priority 61, 50 of every
                         100 ms on CPU 0; low: the GT_LOAD_PROFILE=low load)
"""
import importlib
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, "deploy"))

GTCTL = "/data/gridtrip/bin/gtctl"
LOW = os.environ.get("GT_LOAD_PROFILE") == "low"
REMOTE_START = "/data/gridtrip/linux/deploy/start.sh"


def rewrite(cmd):
    c = cmd
    c = re.sub(r"sed -n '([^']*)' /dev/gridtrip/([\w-]+)", rf"{GTCTL} \2 | sed -n '\1'", c)
    c = re.sub(r"echo '([^']*)' > /dev/gridtrip/([\w-]+)", rf"{GTCTL} \2 '\1'", c)
    c = re.sub(r'echo "([^"]*)" > /dev/gridtrip/([\w-]+)', rf'{GTCTL} \2 "\1"', c)
    c = re.sub(r"cat /dev/gridtrip/(\$?[\w-]+)", rf"{GTCTL} \1", c)
    c = c.replace("pidin -F '%N %A'", "ps -eo comm=,args=")
    c = c.replace("pidin info", "lscpu")
    if LOW:
        c = c.replace("gt-load -p 63 -c 3 -b 2,5,10,20,30", "gt-load -p 50 -c 3 -b 2,5,10,20,30")
        c = c.replace("gt-load -p 61 -c 0 -b 50 -P 100", "gt-load -p 63 -c 0 -b 2,5,10,20,30 -P 100")
    return c


# One shared ssh connection per target (OpenSSH connection sharing), so each remote command
# does not pay a fresh login: from the host used here a fresh login took about 3 s, and now and
# then more than the runners' 20 s command timeout (runs stock/7 and stock/8, runlog.txt).
MUX = ["-o", "ControlMaster=auto", "-o", "ControlPath=~/.ssh/cm-gtlinux-%r@%h-%p", "-o", "ControlPersist=900"]


def fix_argv(args, env):
    a = list(args)
    if a and a[0] in ("ssh", "scp") and os.environ.get("GT_SSH_MUX", "1") == "1":
        a = [a[0]] + MUX + a[1:]
    if a and a[0] == "ssh":
        a[-1] = rewrite(a[-1])
    elif len(a) >= 3 and a[0] == "bash" and a[1].endswith(os.path.join("deploy", "start.sh")):
        # deploy/start.sh <ip> <ifname> on QNX -> linux/deploy/start.sh on the Linux target, same variables
        import live_scenarios
        ip, ifname = a[2], (a[3] if len(a) > 3 else "ens5")
        e = env or os.environ
        keys = ("GT_STANDBY", "GT_RELAY_ARGS", "GT_STANDBY_ARGS", "GT_PLANT_ARGS", "GT_BREAKER_ARGS", "GT_KEY", "GT_STANDBY_CPU",
                "GT_STACK_KB", "GT_DEATH")
        sets = " ".join(f"{k}='{e[k]}'" for k in keys if k in e)
        a = ["ssh"] + MUX + live_scenarios.SSH_OPTS + [f"{live_scenarios.USER}@{ip}", f"env {sets} {REMOTE_START} {ifname}"]
    return a


_run, _popen = subprocess.run, subprocess.Popen


def run(args, *k, **kw):
    return _run(fix_argv(args, kw.get("env")), *k, **kw)


class Popen(_popen):
    def __init__(self, args, *k, **kw):
        super().__init__(fix_argv(args, kw.get("env")), *k, **kw)


subprocess.run = run
subprocess.Popen = Popen


def bg_load(ip, profile, start):
    import live_scenarios
    if profile == "relay":
        loads = ("gt-load -p 63 -c 3 -b 2,5,10,20,30 -P 100 -t 7200", "gt-load -p 61 -c 0 -b 50 -P 100 -t 7200")
    else:
        loads = ("gt-load -p 50 -c 3 -b 2,5,10,20,30 -P 100 -t 7200", "gt-load -p 63 -c 0 -b 2,5,10,20,30 -P 100 -t 7200")
    if start:
        cmd = "; ".join(f"(/data/gridtrip/bin/{c} > /data/gridtrip/log/bg-load{i}.out 2>&1 &)" for i, c in enumerate(loads))
    else:
        cmd = "pkill -INT -x gt-load; sleep 0.5; pkill -KILL -x gt-load; true"
    _run(["ssh"] + live_scenarios.SSH_OPTS + [f"{live_scenarios.USER}@{ip}", cmd], capture_output=True, text=True)
    return list(loads)


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    name = sys.argv[1]
    mod = importlib.import_module(name)
    sys.argv = [os.path.join(ROOT, "deploy", name + ".py")] + sys.argv[2:]
    profile = os.environ.get("GT_BG_LOAD")
    ip = sys.argv[1]
    if profile:
        print("background load:", bg_load(ip, profile, True), flush=True)
    try:
        return mod.main()
    finally:
        if profile:
            bg_load(ip, profile, False)


if __name__ == "__main__":
    sys.exit(main())
