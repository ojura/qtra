#!/usr/bin/env python3
"""Share the CPU between the hosts that run live and the work started beside
them by agents.

A live host draws every frame on its GUI thread, and the GUI thread wakes a
few hundred times per frame. Test runs, their display servers and hosts, and
builds take all the CPU time available to them for as long as they run.
Three mechanisms keep the two kinds of work apart:

- **Groups and weights.** Under systemd the kernel shares a contended CPU
  between sibling control groups by their CPUWeight, so each kind of process
  runs in a transient systemd user scope (systemd.scope(5)). Background work
  is a test process with every process it starts, and each cmake, ninja,
  preprocessor, compiler and linker run of the build oracle. It goes into a
  scope in the user manager's BACKGROUND_SLICE, and all of those scopes share
  the slice's one weight, however many agents test and build at once. A live
  host goes into a scope of its own at the top of the user manager, beside
  app.slice, session.slice and background.slice, with LIVE_HOST_CPU_WEIGHT.
- **Cores.** Background work runs on every CPU except the LIVE_HOST_CORES
  fastest physical cores (live_cpus), and a live host's threads run on those.
  Sharing a core with background work slows the GUI thread even when the
  thread does not wait for the CPU: on an efficiency core, or beside a busy
  SMT sibling on a performance core, a frame takes longer.
- **The live host's slice.** place_live_host asks the scheduler for a
  LIVE_HOST_SLICE_US slice for each thread of a live host (sched_setattr,
  sched_runtime), so a thread that wakes on a busy CPU runs after at most
  that much of the running task's slice, instead of after the default slice.

The tree under the user manager then looks like this:

    user@UID.service              (the cpu controller is on here)
    ├─ app.slice          100     terminals, agents' sessions, browser
    ├─ session.slice      100     gnome-shell and the session's services
    ├─ background.slice    30     tests and builds, one scope each,
    │                             on background_cpus()
    └─ qtra-host-….scope 1000     each live host, on live_cpus(),
                                  every thread with a short slice

Root is not needed for any of this: the user manager places processes in the
user's own cgroup tree, and a process may set the CPUs and the slice of any
thread of its own user. When this process cannot reach the user manager,
because systemd, the user bus, systemd-run or busctl is missing, processes stay
in their original group, and the first attempt prints the reason once on
standard error; the cores and the slice are set anyway. placement() reports where a
process runs.

    python3 tools/cpu_weight.py show PID            where a process runs, as JSON
    python3 tools/cpu_weight.py live PID            make a running host a live host
    python3 tools/cpu_weight.py background PID...   make running processes background work
    python3 tools/cpu_weight.py run -- COMMAND...   run a command as background work, such as a
                                                    build run by hand

A test process's background scope ends with the process: once the test
process ends, however it ends, a watcher (end_with) ends every process left in
its scope, so a host or a display server started by the test does not keep
drawing after it.
"""

from __future__ import annotations

import argparse
import ctypes
import functools
import json
import os
from pathlib import Path
import platform
import secrets
import select
import shutil
import signal
import subprocess
import sys
import time
from typing import Any, Iterable, Sequence

# When this file runs as a script, it registers itself as the module
# cpu_weight, so a module that imports cpu_weight gets this module, not a
# second copy.
if __name__ == "__main__":
    sys.modules.setdefault("cpu_weight", sys.modules[__name__])

# systemd's slice for a user's background tasks (systemd.special(7)). systemd's
# own unit gives it CPUWeight=30, against 100 for app.slice and session.slice,
# where the user's programs and the desktop run. All background work together
# therefore gets less than a third of the CPU time of either slice when the
# CPU is contended, and all of the CPU time when they are idle. This module
# does not restate the weight: placement() reads it from the slice.
BACKGROUND_SLICE = "background.slice"
# Each background scope's weight inside BACKGROUND_SLICE: systemd's default,
# the same weight as every other member of the slice. Setting a weight makes
# each scope a group of its own there, so a test run and each build step share
# the slice equally whatever their niceness. A test process runs at niceness
# 10 (private_display.TEST_NICENESS), and in one group with builds at niceness
# 0 its hosts would get a tenth of a build's share and leave requests
# unanswered for seconds.
BACKGROUND_SCOPE_CPU_WEIGHT = 100
# The slice for a live host's scope: the user manager's root slice. Its group
# is the user manager's own group, so the scope's weight competes directly with
# app.slice, session.slice and background.slice.
LIVE_HOST_SLICE = "-.slice"
# A live host's weight: ten times the 100 of app.slice and session.slice. A
# group's weight is divided among the CPUs that hold its runnable threads, so a
# busy slice with many threads brings a small share to each CPU, and a host
# whose GUI thread is its one busy thread brings most of its weight to that
# thread's CPU. Measured on a 32-thread machine at load 46 to 58, a thread
# that wakes every 2 ms waited 330 to 410 us per wakeup in app.slice and 100
# to 210 us in a scope of this weight. The weight alone does not shorten the
# live host's waits. They come from its GUI thread waking a few hundred times
# per frame onto busy CPUs: a host moved between its terminal's scope and a
# scope of this weight every 25 s, at load 33 to 46, waited 24.3 ms per frame
# in its terminal's scope and 22.8 ms in a scope of this weight.
# LIVE_HOST_SLICE_US shortens those waits.
LIVE_HOST_CPU_WEIGHT = 1000
# The slice requested for each thread of a live host, in microseconds: the
# shortest slice granted by the kernel. A woken thread runs once the running
# task has used up its slice, and a woken thread with a shorter slice than the
# running task's may take the CPU at once. The default slice on the measured
# machine is 2.8 ms (the kernel's base slice of 0.7 ms times 4). Measured on a
# live host at load 31 to 36, alternating between the two slices every 25 s
# over four rounds, its GUI thread waited 11.0 ms per frame at 14.3 frames a
# second with the default slice, and 1.2 ms per frame at 16.6 frames a second
# with this one. A thread started later by the host inherits its creator's
# slice.
LIVE_HOST_SLICE_US = 100
# How many of the fastest physical cores (with their SMT siblings) are kept for
# live hosts. A live host has three busy threads, and they fit in two cores:
# its GUI thread at 40 to 100 % of a core, Mesa's driver thread and its audio
# thread. On an i9-14900HX at load 13, the GUI thread took 7.2 ms per frame on
# a performance core and 10.9 ms on an efficiency core, and at load 33 to 46 it
# took 30 to 42 ms while background work shared its cores. A machine with
# fewer than MIN_CORES_TO_KEEP physical cores does not keep any core for live
# hosts, so background work there runs on every core.
LIVE_HOST_CORES = 2
MIN_CORES_TO_KEEP = 8
# The scope units started by this module are named
# <prefix>-<role>-<random>.scope, so `systemctl --user list-units 'qtra-*'`
# lists them.
UNIT_PREFIX = "qtra"
# How long a move into a new scope may take before it counts as failed.
MOVE_SECONDS = 5.0

_said_unavailable = False


def cgroup(pid: int | str = "self") -> str | None:
    """Return the cgroup v2 path of a process, read from /proc/<pid>/cgroup, or
    None."""
    try:
        text = Path(f"/proc/{pid}/cgroup").read_text()
    except OSError:
        return None
    return next((line[3:] for line in text.splitlines() if line.startswith("0::")), None)


def unit_of(path: str | None) -> str | None:
    """Return the scope or service unit of a cgroup path, that is, its last
    component that ends in .scope or .service, or None."""
    for part in reversed((path or "").split("/")):
        if part.endswith((".scope", ".service")):
            return part
    return None


def in_background(pid: int | str = "self") -> bool:
    """Return whether a process runs inside BACKGROUND_SLICE."""
    return f"/{BACKGROUND_SLICE}/" in f"{cgroup(pid) or ''}/"


def in_live_scope(pid: int | str = "self") -> bool:
    """Return whether a process runs in a live host's scope made by this
    module."""
    return (unit_of(cgroup(pid)) or "").startswith(f"{UNIT_PREFIX}-host-")


def _say_unavailable(reason: str) -> None:
    global _said_unavailable
    if not _said_unavailable:
        _said_unavailable = True
        print(f"cpu_weight: processes stay in the group they were started in, without a CPU weight of their "
              f"own: {reason}", file=sys.stderr, flush=True)


@functools.lru_cache(maxsize=1)
def user_manager() -> str | None:
    """Return None when the user's systemd manager can place processes in
    scopes, and otherwise the reason why it cannot. The answer is computed
    once per process."""
    for tool in ("systemd-run", "busctl"):
        if shutil.which(tool) is None:
            return f"{tool} is not installed"
    if cgroup() is None:
        return "this kernel does not have a cgroup v2 hierarchy"
    done = subprocess.run(["busctl", "--user", "get-property", "org.freedesktop.systemd1",
                           "/org/freedesktop/systemd1", "org.freedesktop.systemd1.Manager", "Version"],
                          capture_output=True, text=True, check=False, timeout=10)
    if done.returncode != 0:
        return f"the user manager does not answer on the user bus: {done.stderr.strip()}"
    return None


# --- cores -------------------------------------------------------------------

def _cpu_list(text: str) -> list[int]:
    """Return the CPUs of a kernel CPU list such as "0-3,8,10-11"."""
    cpus: list[int] = []
    for part in text.strip().split(","):
        if part:
            first, _, last = part.partition("-")
            cpus.extend(range(int(first), int(last or first) + 1))
    return cpus


def _cpu_text(cpus: Iterable[int]) -> str:
    """Return a CPU list in the form read by taskset -c."""
    return ",".join(str(cpu) for cpu in sorted(cpus))


@functools.lru_cache(maxsize=1)
def _cores() -> tuple[tuple[int, ...], ...]:
    """Return the machine's online physical cores, each as the tuple of its
    CPUs (SMT siblings), fastest first: sorted by the highest clock reached by
    the core, then by number."""
    system = Path("/sys/devices/system/cpu")
    try:
        online = _cpu_list((system / "online").read_text())
    except OSError:
        online = sorted(os.sched_getaffinity(0))
    cores: dict[tuple[int, ...], int] = {}
    for cpu in online:
        try:
            siblings = tuple(_cpu_list((system / f"cpu{cpu}/topology/thread_siblings_list").read_text()))
        except OSError:
            siblings = (cpu,)
        try:
            speed = int((system / f"cpu{cpu}/cpufreq/cpuinfo_max_freq").read_text())
        except (OSError, ValueError):
            speed = 0
        siblings = tuple(sibling for sibling in siblings if sibling in online) or (cpu,)
        cores[siblings] = max(cores.get(siblings, 0), speed)
    return tuple(sorted(cores, key=lambda core: (-cores[core], core[0])))


def live_cpus() -> list[int]:
    """Return the CPUs kept for live hosts: the LIVE_HOST_CORES fastest
    physical cores with their SMT siblings, or an empty list on a machine with
    fewer than MIN_CORES_TO_KEEP cores."""
    cores = _cores()
    if len(cores) < MIN_CORES_TO_KEEP:
        return []
    return sorted(cpu for core in cores[:LIVE_HOST_CORES] for cpu in core)


def background_cpus() -> list[int]:
    """Return the CPUs for background work: every online CPU except
    live_cpus()."""
    kept = set(live_cpus())
    return sorted(cpu for core in _cores() for cpu in core if cpu not in kept)


def threads(pid: int) -> list[int]:
    """Return the thread IDs of a running process."""
    try:
        return sorted(int(entry.name) for entry in Path(f"/proc/{pid}/task").iterdir())
    except OSError:
        return []


def _every_thread(pid: int, change: Any) -> list[int]:
    """Call change(tid) for each thread of a process, and list the threads
    again until a pass finds only threads already changed. A thread started
    meanwhile by a thread not yet reached is then changed too, and a thread
    started later by a changed thread inherits the change from its creator.
    Return the threads changed."""
    done: set[int] = set()
    while True:
        new = [tid for tid in threads(pid) if tid not in done]
        if not new:
            return sorted(done)
        for tid in new:
            try:
                change(tid)
            except (ProcessLookupError, FileNotFoundError):
                pass    # the thread ended
            done.add(tid)


def set_cpus(pid: int, cpus: Sequence[int]) -> list[int]:
    """Let every thread of a process run only on `cpus`, and leave the threads
    unchanged when `cpus` is empty. Return the threads changed."""
    if not cpus:
        return []
    return _every_thread(pid, lambda tid: os.sched_setaffinity(tid, cpus))


# --- the slice ---------------------------------------------------------------

# The system call numbers of sched_setattr and sched_getattr
# (sched_setattr(2)) for each machine.
_SCHED_ATTR_CALLS = {"x86_64": (314, 315), "aarch64": (274, 275), "riscv64": (274, 275)}


class _SchedAttr(ctypes.Structure):
    _fields_ = [("size", ctypes.c_uint32), ("policy", ctypes.c_uint32), ("flags", ctypes.c_uint64),
                ("nice", ctypes.c_int32), ("priority", ctypes.c_uint32), ("runtime", ctypes.c_uint64),
                ("deadline", ctypes.c_uint64), ("period", ctypes.c_uint64),
                ("util_min", ctypes.c_uint32), ("util_max", ctypes.c_uint32)]


def _sched_call(number: int, tid: int, attr: _SchedAttr, *extra: int) -> None:
    libc = ctypes.CDLL(None, use_errno=True)
    if libc.syscall(number, tid, ctypes.byref(attr), *extra) != 0:
        error = ctypes.get_errno()
        if error == 3:
            raise ProcessLookupError(error, os.strerror(error))
        raise OSError(error, os.strerror(error))


def thread_slice_us(tid: int) -> float | None:
    """Return a thread's slice in microseconds (sched_getattr's
    sched_runtime), or None when the machine's system call number is not
    known here or reading the slice fails."""
    calls = _SCHED_ATTR_CALLS.get(platform.machine())
    if calls is None:
        return None
    attr = _SchedAttr()
    try:
        _sched_call(calls[1], tid, attr, ctypes.sizeof(attr), 0)
    except OSError:
        return None
    return attr.runtime / 1000


def set_thread_slice(tid: int, micros: int) -> None:
    """Ask the scheduler for a `micros` slice for one thread, and keep its
    policy and niceness; 0 restores the default slice."""
    calls = _SCHED_ATTR_CALLS.get(platform.machine())
    if calls is None:
        raise OSError(f"sched_setattr's number on {platform.machine()} is not known here")
    attr = _SchedAttr()
    _sched_call(calls[1], tid, attr, ctypes.sizeof(attr), 0)
    if attr.policy not in (0, 3, 5):    # SCHED_OTHER, SCHED_BATCH and SCHED_IDLE have a slice
        raise OSError(f"thread {tid} runs under scheduling policy {attr.policy}, and that policy does not have a slice")
    _sched_call(calls[0], tid, _SchedAttr(size=ctypes.sizeof(_SchedAttr), policy=attr.policy, nice=attr.nice,
                                          runtime=micros * 1000), 0)


def set_slice(pid: int, micros: int) -> list[int]:
    """Set the slice of every thread of a process (set_thread_slice), and
    return the threads changed."""
    return _every_thread(pid, lambda tid: set_thread_slice(tid, micros))


# --- scopes ------------------------------------------------------------------

def _unit_name(role: str) -> str:
    return f"{UNIT_PREFIX}-{role}-{secrets.token_hex(4)}.scope"


def scope_command(command: Sequence[str], *, role: str, slice_: str, weight: int) -> list[str]:
    """Return `command` prefixed with systemd-run. systemd-run starts a scope
    in `slice_` with `weight`, moves itself there and then executes `command`
    in its own place, so the PID, the environment, the descriptors and the
    working folder stay the caller's. Return `command` alone when the user
    manager is not available (user_manager)."""
    reason = user_manager()
    if reason is not None:
        _say_unavailable(reason)
        return list(command)
    return ["systemd-run", "--user", "--scope", "--quiet", "--collect", f"--unit={_unit_name(role)}",
            f"--slice={slice_}", "-p", f"CPUWeight={weight}",
            f"--description=qtra {role}: {Path(command[0]).name}", "--", *command]


def _on_cpus(command: Sequence[str], cpus: Sequence[int]) -> list[str]:
    """Return `command` prefixed with taskset for `cpus`, or `command`
    unchanged when `cpus` is empty or taskset is missing."""
    if not cpus or shutil.which("taskset") is None:
        return list(command)
    return ["taskset", "-c", _cpu_text(cpus), *command]


def background_command(command: Sequence[str]) -> list[str]:
    """Return the command that runs `command` as background work: in a scope
    of its own in BACKGROUND_SLICE, on background_cpus(). A caller that
    already runs in BACKGROUND_SLICE, as a test process does, gets `command`
    unchanged, and the command runs in the caller's scope on the caller's
    CPUs."""
    if in_background():
        return list(command)
    return scope_command(_on_cpus(command, background_cpus()), role="build", slice_=BACKGROUND_SLICE,
                         weight=BACKGROUND_SCOPE_CPU_WEIGHT)


def run_in_background(command: Sequence[str], **options: Any) -> subprocess.CompletedProcess:
    """Run `command` with subprocess.run as background work
    (background_command), passing the options on."""
    return subprocess.run(background_command(command), **options)


def live_host_command(command: Sequence[str]) -> list[str]:
    """Return the command that starts a live host in a scope of its own with
    LIVE_HOST_CPU_WEIGHT, on live_cpus(). Once the host answers,
    place_live_host gives each of its threads the live slice. A caller that
    runs as background work, such as a test, gets `command` unchanged, and its
    host stays in the caller's scope on the caller's CPUs."""
    if in_background():
        return list(command)
    return scope_command(_on_cpus(command, live_cpus()), role="host", slice_=LIVE_HOST_SLICE,
                         weight=LIVE_HOST_CPU_WEIGHT)


def _busctl(*arguments: str) -> subprocess.CompletedProcess:
    # "--" ends busctl's options, so a value such as "-.slice" is not read as one.
    return subprocess.run(["busctl", "--user", "call", "--", "org.freedesktop.systemd1", "/org/freedesktop/systemd1",
                           "org.freedesktop.systemd1.Manager", *arguments],
                          capture_output=True, text=True, check=False, timeout=10)


def move_into_scope(pids: Sequence[int], *, role: str, slice_: str, weight: int) -> dict[str, Any]:
    """Move running processes, each with all its threads, into one new scope
    in `slice_` with `weight` (StartTransientUnit with their PIDs, the call
    used by terminals to place their shells). Their earlier children stay
    where they are, and children started after the move start in the new
    scope. Return a dict with "moved", the scope's "unit" once the user
    manager accepted the scope, and "reason" when the processes were not
    moved."""
    reason = user_manager()
    running = [pid for pid in pids if cgroup(pid) is not None]
    if reason is None and not running:
        reason = f"the processes {list(pids)} are not running"
    if reason is not None:
        _say_unavailable(reason)
        return {"moved": False, "reason": reason}
    unit = _unit_name(role)
    done = _busctl("StartTransientUnit", "ssa(sv)a(sa(sv))", unit, "fail", "5",
                   "PIDs", "au", str(len(running)), *(str(pid) for pid in running),
                   "Slice", "s", slice_,
                   "CPUWeight", "t", str(weight),
                   "CollectMode", "s", "inactive-or-failed",
                   "Description", "s", f"qtra {role}: process {running[0]}" + (" and others" if running[1:] else ""),
                   "0")
    if done.returncode != 0:
        reason = f"the user manager refused the scope {unit}: {done.stderr.strip()}"
        _say_unavailable(reason)
        return {"moved": False, "reason": reason}
    deadline = time.monotonic() + MOVE_SECONDS
    while any(unit_of(cgroup(pid)) not in (unit, None) for pid in running):
        if time.monotonic() >= deadline:
            return {"moved": False, "unit": unit,
                    "reason": f"the processes were not in {unit} {MOVE_SECONDS:g} s after the user manager took them"}
        time.sleep(.01)
    return {"moved": True, "unit": unit}


def move_to_background(pid: int | None = None) -> dict[str, Any]:
    """Make a test process (this one by default) background work, so that
    every process it starts afterwards is background work too: move it into a
    background scope of its own, unless it already runs in a scope made for it
    by this module, and let its threads run only on background_cpus(). A
    process inside another process's background scope, such as a test started
    by another test, gets a scope of its own too. Every process left in the
    scope ends with the process (end_with), so a host or a display server
    started by it does not outlive it, however it ends. Return where the
    process runs (placement), with "moved"."""
    pid = os.getpid() if pid is None else pid
    before = cgroup(pid)
    owner = _scope_owners.get(unit_of(before))
    if owner is not None and owner == process_start_time(pid):
        moved: dict[str, Any] = {"moved": False}
    else:
        moved = move_into_scope([pid], role="test", slice_=BACKGROUND_SLICE, weight=BACKGROUND_SCOPE_CPU_WEIGHT)
        if moved["moved"]:
            moved["from"] = before
            _scope_owners[moved["unit"]] = process_start_time(pid)
            end_with(pid, moved["unit"])
    set_cpus(pid, background_cpus())
    return {**placement(pid), **moved}


# The background scopes made by this process, by unit, each with the start
# time of its test process.
_scope_owners: dict[str | None, str | None] = {}
# How long the processes left in a scope get to end after the scope's owner
# ended, from SIGTERM to SIGKILL. Xvfb needs this time because it removes its
# socket and lock file when it ends on SIGTERM.
END_GRACE_SECONDS = .5


def process_start_time(pid: int) -> str | None:
    """Return a process's start time in clock ticks after boot
    (/proc/<pid>/stat, field 22). The start time tells the process apart from
    a later process with the same PID."""
    try:
        return Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()[19]
    except (OSError, IndexError):
        return None


def end_with(pid: int, unit: str) -> None:
    """Start a watcher in `unit` that waits for `pid` to end and then ends
    every process left in the scope: with SIGTERM, and with SIGKILL for the
    processes still there after END_GRACE_SECONDS. The watcher runs in a
    session of its own and is not a child of the process, so it keeps running
    however the process ends."""
    subprocess.run(["setsid", "--fork", sys.executable, str(Path(__file__).resolve()), "end-with",
                    str(pid), str(process_start_time(pid)), unit],
                   stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False)


def _end_scope_with(pid: int, start: str, unit: str) -> None:
    """Run the watcher of end_with: wait for the process, then end every
    process in the watcher's own scope, the watcher itself last."""
    path = cgroup()
    if unit_of(path) != unit:
        return
    try:
        handle = os.pidfd_open(pid)
    except OSError:
        handle = None
    if handle is not None and process_start_time(pid) == start:
        select.select([handle], [], [])
    else:
        while process_start_time(pid) == start:
            time.sleep(.1)
    folder = Path("/sys/fs/cgroup", str(path).lstrip("/"))

    def left() -> list[int]:
        try:
            return [int(line) for line in (folder / "cgroup.procs").read_text().split() if int(line) != os.getpid()]
        except OSError:
            return []
    for other in left():
        try:
            os.kill(other, signal.SIGTERM)
        except ProcessLookupError:
            pass
    deadline = time.monotonic() + END_GRACE_SECONDS
    while left() and time.monotonic() < deadline:
        time.sleep(.02)
    try:
        (folder / "cgroup.kill").write_text("1")
    except OSError:
        subprocess.run(["systemctl", "--user", "kill", "--signal=SIGKILL", unit], check=False,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def make_background(pids: Sequence[int]) -> dict[str, Any]:
    """Make running processes background work: the processes not in
    BACKGROUND_SLICE go into one new background scope, and every thread of
    each process runs only on background_cpus(). This is for processes that
    were started before they could be started as background work."""
    outside = [pid for pid in pids if not in_background(pid)]
    moved = move_into_scope(outside, role="test", slice_=BACKGROUND_SLICE,
                            weight=BACKGROUND_SCOPE_CPU_WEIGHT) if outside else {"moved": False}
    cpus = background_cpus()
    changed = {pid: len(set_cpus(pid, cpus)) for pid in pids}
    return {**moved, "cpus": _cpu_text(cpus), "threads": changed}


def place_live_host(pid: int) -> dict[str, Any]:
    """Make a running host a live host: move it into a live scope of its own
    (LIVE_HOST_CPU_WEIGHT) unless it is in one already, let every thread of it
    run only on live_cpus(), and give every thread the LIVE_HOST_SLICE_US
    slice. A thread started later by the host inherits both settings from its
    creator. A host that runs as background work, as a test's host does, is
    left as it is. Return where the host runs (placement), with "moved"."""
    if in_background(pid):
        return {**placement(pid), "moved": False, "reason": "it runs as background work, as a test's host does"}
    before = cgroup(pid)
    moved = {"moved": False} if in_live_scope(pid) else move_into_scope(
        [pid], role="host", slice_=LIVE_HOST_SLICE, weight=LIVE_HOST_CPU_WEIGHT)
    if moved["moved"]:
        moved["from"] = before
    set_cpus(pid, live_cpus())
    try:
        set_slice(pid, LIVE_HOST_SLICE_US)
    except OSError as error:
        moved["sliceReason"] = str(error)
    return {**placement(pid), **moved}


def _cgroup_weight(path: str) -> int | None:
    try:
        return int(Path("/sys/fs/cgroup", path.lstrip("/"), "cpu.weight").read_text())
    except (OSError, ValueError):
        return None


def placement(pid: int | str = "self") -> dict[str, Any]:
    """Return where a process runs: its cgroup, its unit, its kind (live,
    background or other), the CPU weight of its own group and of its top-level
    group under the user manager, read from the kernel (None where the cpu
    controller is not on for a group), the CPUs allowed for its main thread,
    and its main thread's slice in microseconds."""
    path = cgroup(pid)
    kind = "live" if in_live_scope(pid) else "background" if in_background(pid) else "other"
    found: dict[str, Any] = {"cgroup": path, "unit": unit_of(path), "kind": kind}
    if path:
        found["weight"] = _cgroup_weight(path)
        parts = path.split("/")
        manager = next((i for i, part in enumerate(parts) if part.startswith("user@") and part.endswith(".service")),
                       None)
        if manager is not None and len(parts) > manager + 1:
            top = "/".join(parts[:manager + 2])
            found["topGroup"] = {"name": parts[manager + 1], "weight": _cgroup_weight(top)}
        tid = os.getpid() if pid == "self" else int(pid)
        try:
            found["cpus"] = _cpu_text(os.sched_getaffinity(tid))
        except OSError:
            found["cpus"] = None
        found["sliceUs"] = thread_slice_us(tid)
    return found


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("show", help="where a process runs").add_argument("pid", type=int)
    commands.add_parser("live", help="make a running host a live host").add_argument("pid", type=int)
    commands.add_parser("background", help="make running processes background work").add_argument(
        "pids", type=int, nargs="+")
    run = commands.add_parser("run", help="run a command as background work, such as a build run by hand")
    run.add_argument("argv", nargs=argparse.REMAINDER, metavar="-- COMMAND")
    watch = commands.add_parser("end-with", help="the watcher end_with starts: end what is left in UNIT "
                                                 "once PID, started at START, ends")
    watch.add_argument("pid", type=int)
    watch.add_argument("start")
    watch.add_argument("unit")
    args = parser.parse_args(argv)
    if args.command == "run":
        command = args.argv[1:] if args.argv[:1] == ["--"] else args.argv
        if not command:
            parser.error("run needs a command")
        command = background_command(command)
        os.execvp(command[0], command)
    if args.command == "end-with":
        _end_scope_with(args.pid, args.start, args.unit)
        return 0
    if args.command == "show":
        print(json.dumps(placement(args.pid), indent=2))
        return 0
    if args.command == "background":
        print(json.dumps(make_background(args.pids), indent=2))
        return 0
    result = place_live_host(args.pid)
    print(json.dumps(result, indent=2))
    return 0 if result["kind"] == "live" else 1


if __name__ == "__main__":
    raise SystemExit(main())
