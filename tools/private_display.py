"""Choose the display that shows an application when something automated runs
it, and start and stop that display.

By default the application gets an X display of its own, so a test or a
validation run does not put a window on the screen of someone who is working.
Set RUNTIME_AGENT_TEST_DISPLAY=host to use the display of the current shell,
for runs where watching the application is the point.

This module starts and stops the Xvfb server itself, and the application is
launched directly against it. A launch wrapped in xvfb-run would put a wrapper
between the caller and the process to be stopped, and terminating the wrapper
leaves the application and the server running.

The tests and tools/smoke_test.py start their hosts through this module, so
one rule chooses the application's display, and one implementation stops
every server started for it.

The test process and every process it starts yield to the hosts that run live
on the same machine. Before it starts the display server or a host, the test
process makes itself background work (tools/cpu_weight.py: a scope in the
background slice, off the cores kept for live hosts) and lowers its scheduling
priority to TEST_NICENESS, so the server, the host and every later process it
starts run the same way. A host draws with a capped number of software
rasterizer threads (TEST_LLVMPIPE_THREADS).

A test host runs from a copy of the host executable, taken once by the test
process (host_for_tests), so a build that relinks the executable while tests
run changes neither the hosts already running nor the hosts started later in
the run. The copies of all test processes are kept under one folder
(test_host_root), and the first call of the next run removes the copies of
runs that ended without removing them.
"""

from __future__ import annotations

import atexit
import hashlib
import json
import os
from pathlib import Path
import select
import shutil
import subprocess
import sys
import tempfile
import threading
import time

import cpu_weight

# A test host draws in software with llvmpipe, and llvmpipe starts one
# rasterizer thread per CPU by default. On a machine with 32 CPUs, a test that
# draws a 2560x1600 window of transparent actors then used 8 cores on average.
# With four threads it used 3.4 cores and took 19% longer; with two threads its
# frame rate fell below the 8 frames a second needed by the test. A caller's
# own LP_NUM_THREADS is kept.
TEST_LLVMPIPE_THREADS = 4
# The niceness of a test process and of every process it starts. The CPU
# weight of its background scope (cpu_weight) gives the live hosts priority
# over it, because the live hosts run in groups of their own and niceness only
# takes effect between processes in one group. Niceness orders a test's
# processes against the processes started by the caller in the same group
# before the move, and it is the only priority left where the user manager
# does not place processes in scopes. At niceness 10, a process gets about a
# tenth of the CPU time of a niceness 0 process in its group while both want
# more than the machine has, and all of the CPU time while the other process
# does not want it.
TEST_NICENESS = 10
_yield_reported = False


def yield_to_live_hosts() -> int:
    """Make this process background work (cpu_weight.move_to_background: a
    background scope, off the cores kept for live hosts) and lower its
    scheduling priority to TEST_NICENESS, unless it is lower already, so that
    every process it starts afterwards runs the same way: a display server, a
    host, agentctl and the hosts started by agentctl, a compiler. The first
    call prints on standard error where the process runs. Return the process's
    niceness afterwards."""
    global _yield_reported
    placed = cpu_weight.move_to_background()
    if os.getpriority(os.PRIO_PROCESS, 0) < TEST_NICENESS:
        os.setpriority(os.PRIO_PROCESS, 0, TEST_NICENESS)
    niceness = os.getpriority(os.PRIO_PROCESS, 0)
    if not _yield_reported:
        _yield_reported = True
        group = placed.get("topGroup") or {}
        where = (f"in {placed['unit']} in {group.get('name')} (CPU weight {group.get('weight')})"
                 if placed["kind"] == "background" else f"in {placed['cgroup']}, not in a background scope")
        where += f" on CPUs {placed.get('cpus')}"
        print(f"private_display: test processes run {where} at niceness {niceness}, and their hosts draw with "
              f"LP_NUM_THREADS={os.environ.get('LP_NUM_THREADS', TEST_LLVMPIPE_THREADS)} llvmpipe threads, "
              "below the live hosts", file=sys.stderr)
    return niceness

def on_host() -> bool:
    """Return whether the caller asked to use the display of the current shell
    (RUNTIME_AGENT_TEST_DISPLAY=host)."""
    return os.environ.get("RUNTIME_AGENT_TEST_DISPLAY") == "host"


def can_draw() -> bool:
    """Return whether a display can be obtained: the shell's display when
    RUNTIME_AGENT_TEST_DISPLAY=host is set, and otherwise an Xvfb server to
    start.

    Ask this before starting anything: it reports whether a display is
    obtainable, not whether one is running.
    """
    if on_host():
        return bool(os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY"))
    return shutil.which("Xvfb") is not None


class OwnDisplay:
    """An Xvfb server started, owned and stopped by this process."""

    def __init__(self, screen: str = "1280x800x24") -> None:
        self.number: str | None = None
        self.server: subprocess.Popen | None = None
        self.screen = screen

    def start(self) -> str | None:
        """Start the server and return its display, such as ":1", or None when
        Xvfb is missing or the server did not start.

        With RUNTIME_AGENT_TEST_DISPLAY=host the method also returns None,
        because the caller then uses the shell's display and there is no server
        to start.
        """
        if on_host():
            return None
        if shutil.which("Xvfb") is None:
            return None

        # The server chooses the display number and reports it.
        #
        # If this process chose, it would look for a free number and then start
        # a server on it, and two runs that look at the same moment would pick
        # the same number. The second run would then see a socket and report
        # success, both runs would use one server, and when the first run stops
        # that server, the second run's application would lose its display
        # mid-run.
        # Waiting for the socket to appear does not tell the two runs apart
        # either, because the socket may belong to the other run's server.
        #
        # With -displayfd, Xvfb takes a free number itself and writes it to this
        # pipe once it is ready to accept connections, so the number read back
        # identifies a server started by this call and already accepting
        # connections.
        readable, writable = os.pipe()
        yield_to_live_hosts()
        try:
            self.server = subprocess.Popen(
                ["Xvfb", "-displayfd", str(writable), "-screen", "0", self.screen,
                 "+extension", "GLX", "+render", "-noreset"],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                pass_fds=(writable,),
            )
        except OSError:
            # Only the read end is closed here. The finally clause below closes
            # the write end on every path. Closing it twice would raise EBADF
            # out of the finally clause and replace this None with an
            # exception, on the one path meant to fail quietly.
            os.close(readable)
            return None
        finally:
            # The write end belongs to the child. If this process kept it open,
            # the read below would wait for a writer that is this process
            # itself.
            os.close(writable)

        try:
            reported = b""
            deadline = time.monotonic() + 10
            while b"\n" not in reported:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    break
                ready, _, _ = select.select([readable], [], [], remaining)
                if not ready:
                    break
                chunk = os.read(readable, 64)
                if not chunk:
                    break       # The server closed the pipe without writing a number.
                reported += chunk
        finally:
            os.close(readable)

        number = reported.decode(errors="replace").strip()
        if number.isdigit() and self.server.poll() is None:
            self.number = f":{number}"
            return self.number

        self.stop()
        return None

    def stop(self) -> None:
        """Stop the server. Calling this more than once is safe."""
        if self.server is not None:
            self.server.terminate()
            try:
                self.server.wait(10)
            except subprocess.TimeoutExpired:
                self.server.kill()
                self.server.wait(5)
            self.server = None
        self.number = None

    def __enter__(self) -> "OwnDisplay":
        self.start()
        return self

    def __exit__(self, exc_type: object, exc: object, traceback: object) -> None:
        self.stop()


# With these tunables, glibc fills freed memory with the byte 165
# (glibc.malloc.perturb), and its per-thread cache is off because the cache
# skips the fill. A host whose code reads or writes a destroyed object then
# crashes in the test that does it, instead of corrupting its heap silently.
POISON_FREED_MEMORY = "glibc.malloc.tcache_count=0:glibc.malloc.perturb=165"


def child_environment(display: OwnDisplay | None = None, *, poison_freed: bool = True) -> dict[str, str]:
    """Return the environment to launch the application with.

    Freed memory is poisoned (POISON_FREED_MEMORY) unless `poison_freed` is
    false, for a test that needs the allocator with its default settings. The
    application draws with TEST_LLVMPIPE_THREADS rasterizer threads unless
    LP_NUM_THREADS is set, and this process yields to live hosts
    (yield_to_live_hosts), so the application started with this environment
    runs as background work at TEST_NICENESS.

    Raise RuntimeError when the host display was asked for and the shell does
    not have one, or when a private display was wanted and `display` is not
    running. Falling back to any available display would put a window on
    someone's screen at a moment when something has already gone wrong.
    """
    environment = dict(os.environ)
    if poison_freed:
        environment["GLIBC_TUNABLES"] = POISON_FREED_MEMORY
    # A virtual display does not have a GPU behind it, and the host display may
    # be remote, so rendering defaults to software.
    environment.setdefault("LIBGL_ALWAYS_SOFTWARE", "1")
    environment.setdefault("LP_NUM_THREADS", str(TEST_LLVMPIPE_THREADS))
    yield_to_live_hosts()
    if on_host():
        if not can_draw():
            raise RuntimeError("asked for the host display and there is none")
        return environment

    # The shell's DISPLAY and WAYLAND_DISPLAY are removed whether or not a
    # private display was started, so a child process does not inherit them
    # and put a window on someone's screen.
    environment.pop("WAYLAND_DISPLAY", None)
    environment.pop("DISPLAY", None)
    if display is None or display.number is None:
        raise RuntimeError(
            "there is no display of our own to draw on, and using the one this shell "
            "has must be asked for with RUNTIME_AGENT_TEST_DISPLAY=host"
        )
    environment["DISPLAY"] = display.number
    # Qt prefers Wayland when the environment offers it, and that Wayland
    # compositor would be the session on someone's screen, so the platform is
    # set to xcb.
    environment["QT_QPA_PLATFORM"] = "xcb"
    return environment


# How long after its last change a host executable may still be in the middle
# of its build: linked, but without its interface record
# (tools/module_interface.py) or its coverage manifest
# (tools/analyze_coverage.py) yet. Both are written after the link, and the
# coverage analysis of every function takes minutes. host_for_tests waits up
# to this long for such a build to finish. An executable whose last change is
# older than this, and that still lacks either file, is used as it is.
TEST_HOST_SETTLE_SECONDS = 600
_test_hosts: dict[Path, Path] = {}
# One lock per executable, so a call that waits for one build to finish does
# not hold up a call for another executable.
_test_host_locks: dict[Path, threading.Lock] = {}
_test_host_locks_lock = threading.Lock()
# The copy folders of ended runs, removed by this process's first call; None
# before that call.
_ended_removed: list[str] | None = None


def test_host_root() -> Path:
    """Return the folder that holds the copies of every test process of this
    user (host_for_tests), in one subfolder per process named by
    process_name()."""
    return Path(tempfile.gettempdir()) / f"qtra-test-hosts-{os.getuid()}"


def process_name(pid: int) -> str | None:
    """Return the name of a running process's copy folder: its PID and its
    start time in clock ticks after boot (/proc/<pid>/stat, field 22), so a
    later process with the same PID gets a different name. Return None when
    the PID does not belong to a running process."""
    try:
        fields = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()
    except (OSError, IndexError):
        return None
    return f"{pid}-{fields[19]}"


def _mapped(folders: list[Path]) -> set[Path]:
    """Return the folders that contain, at any depth, a file mapped by a
    process with maps readable by this user, such as a host still running
    from a copy after its test process ended."""
    prefixes = {folder: f"{folder}/" for folder in folders}
    found: set[Path] = set()
    for maps in Path("/proc").glob("[0-9]*/maps"):
        try:
            text = maps.read_text()
        except OSError:
            continue
        found.update(folder for folder, prefix in prefixes.items() if prefix in text)
        if len(found) == len(prefixes):
            break
    return found


def remove_ended_copies(root: Path | None = None) -> list[str]:
    """Remove each copy folder under `root` (test_host_root) whose owner has
    ended, unless a process still maps a file under it, and return the names
    of the removed folders. The owner is the process identified by the
    folder's name (process_name). A folder whose name does not have the form
    of a process name is left alone."""
    root = test_host_root() if root is None else root
    try:
        entries = [entry for entry in root.iterdir() if entry.is_dir()]
    except OSError:
        return []
    ended = []
    for entry in entries:
        pid, dash, start = entry.name.partition("-")
        if not (pid.isdigit() and dash and start.isdigit()):
            continue
        if process_name(int(pid)) != entry.name:
            ended.append(entry)
    held = _mapped(ended) if ended else set()
    removed = []
    for entry in sorted(ended):
        if entry not in held:
            shutil.rmtree(entry, ignore_errors=True)
            removed.append(entry.name)
    return removed


def _remove_own_copies(folder: Path) -> None:
    """At exit, remove this process's copy folder, unless a host started by
    this process still runs from it; the first call of a later run then
    removes the folder."""
    if folder not in _mapped([folder]):
        shutil.rmtree(folder, ignore_errors=True)


def coverage_folder(build: Path) -> str | None:
    """Return the build's RUNTIME_AGENT_COVERAGE_FOLDER, read from its CMake
    cache. It is the folder beside the host executable where the build writes
    the coverage manifest of each build ID, and where the host reads its own
    manifest. Return None for a tree without a cache or without that entry."""
    try:
        lines = (Path(build) / "CMakeCache.txt").read_text().splitlines()
    except OSError:
        return None
    return next((line.split("=", 1)[1] for line in lines if line.startswith("RUNTIME_AGENT_COVERAGE_FOLDER:")), None)


def _unfinished(copy: Path, binary: Path) -> tuple[str | None, str | None]:
    """Return a description of what is still missing from a copy of `binary`
    (files written by its build after the link), or None when the copy is
    whole, together with the copy's build ID."""
    import elf_file  # noqa: PLC0415
    import module_interface  # noqa: PLC0415
    from read_build_id import BuildIdError, read_build_id  # noqa: PLC0415
    try:
        elf_file.sections(elf_file.read(copy))
        build_id = read_build_id(copy)
    except (elf_file.ElfError, BuildIdError, OSError, ValueError, IndexError) as error:
        return f"it is not a whole ELF file with a build ID ({error})", None
    if module_interface.read(copy) is None:
        return "its interface record is not written yet", build_id
    folder = coverage_folder(binary.parent)
    if folder and (binary.parent / folder).is_dir():
        # The analysis writes the inline graph after the manifest, so a
        # complete graph means that both files are there.
        from analyze_coverage import graph_path  # noqa: PLC0415
        graph = graph_path(binary.parent / folder, build_id)
        try:
            json.loads(graph.read_text())
        except (OSError, ValueError):
            return f"the coverage manifest and inline graph of build {build_id} are not written yet ({graph})", build_id
    return None, build_id


def host_for_tests(binary: Path | str) -> Path:
    """Return the path of a copy of `binary`; the tests start their private
    hosts from this copy.

    The copy is taken whole, once per test process and executable, into this
    process's folder under test_host_root, and the folder is removed when the
    process ends, unless a host still runs from it. The files of the copy's build ID in the build's coverage
    folder (coverage_folder) are copied beside it: the host reads its manifest
    there, and the tools read its inline graph. The first call of a process
    removes the folders left by ended runs, such as a run killed before its
    end (remove_ended_copies), and lists them in the line it prints. A relink
    of `binary` while the tests run changes neither the copy nor a host
    running from it, so every host started by this process runs the same
    build as at the start of the run. Each new copy is reported on standard
    error with its build ID, the commit recorded in its interface record, and
    the files that differed from that commit.

    While a build is still writing `binary`, the call waits, up to
    TEST_HOST_SETTLE_SECONDS after the file's last change. The build counts as
    unfinished when the file changes while it is copied, is not a whole ELF
    file, does not have an interface record yet, or its coverage manifest is
    not written yet. After that time the file is used as it is if it is whole,
    and the host reports the missing parts; otherwise RuntimeError is
    raised."""
    source = Path(binary).resolve()
    with _test_host_locks_lock:
        lock = _test_host_locks.setdefault(source, threading.Lock())
    global _ended_removed
    with lock:
        if source in _test_hosts:
            return _test_hosts[source]
        removed_now: list[str] = []
        with _test_host_locks_lock:
            own = test_host_root() / str(process_name(os.getpid()))
            if _ended_removed is None:
                test_host_root().mkdir(mode=0o700, exist_ok=True)
                _ended_removed = removed_now = remove_ended_copies()
                atexit.register(_remove_own_copies, own)
            own.mkdir(mode=0o700, parents=True, exist_ok=True)
        folder = own / hashlib.sha256(str(source).encode()).hexdigest()[:12]
        shutil.rmtree(folder, ignore_errors=True)
        folder.mkdir()
        staging = folder / (source.name + ".partial")
        waiting_said = False
        while True:
            before = os.stat(source)
            shutil.copy2(source, staging)
            after = os.stat(source)
            if (before.st_ino, before.st_size, before.st_mtime_ns) != (after.st_ino, after.st_size, after.st_mtime_ns):
                problem, build_id = "it changed while it was copied", None
            else:
                problem, build_id = _unfinished(staging, source)
            age = time.time() - after.st_mtime
            if problem is None or (age > TEST_HOST_SETTLE_SECONDS and build_id is not None):
                break
            if age > TEST_HOST_SETTLE_SECONDS:
                raise RuntimeError(f"{source} cannot run as a test host: {problem}")
            if not waiting_said:
                waiting_said = True
                print(f"private_display: waiting for the build to finish writing {source}: {problem}",
                      file=sys.stderr, flush=True)
            time.sleep(1)
        copy = folder / source.name
        os.replace(staging, copy)
        named = coverage_folder(source.parent)
        if named and build_id and (source.parent / named).is_dir():
            (folder / named).mkdir()
            for path in (source.parent / named).glob(f"{build_id}.*"):
                shutil.copy2(path, folder / named / path.name)
        import module_interface  # noqa: PLC0415
        revision = (module_interface.read(copy) or {}).get("revision") or {}
        differs = revision.get("differsFromCommit") or []
        print(f"private_display: test hosts of {source} run {copy}, build ID {build_id}, built from "
              f"{revision.get('commit', 'an unrecorded commit')}"
              + (f" with {len(differs)} files differing from it: {', '.join(differs)}" if differs else "")
              + (f" ({problem})" if problem else "")
              + (f"; removed the copy folders of ended runs: {', '.join(removed_now)}" if removed_now else ""),
              file=sys.stderr, flush=True)
        _test_hosts[source] = copy
        return copy
