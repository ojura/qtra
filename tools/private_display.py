"""Where an application is shown when something automated runs it.

On a display of its own by default, so a test or a validation run does not put
a window on somebody's screen while they are working. Set
RUNTIME_AGENT_TEST_DISPLAY=host to use the display this shell already has,
which is what to do when watching the application is the point.

The server is started here and stopped here, and the application is launched
directly against it. Wrapping each launch in xvfb-run instead puts a wrapper
between the caller and the process it has to stop, and terminating the wrapper
leaves the application and the server behind, which once left five
applications and five Xvfb servers running.

Both the activation tests and tools/smoke_test.py use this, so there is one
answer to which display the application gets and one implementation that stops
what it started.

What this starts also yields to the hosts that run live on the same machine:
the test process makes itself background work (tools/cpu_weight.py: a scope in
the background slice, off the cores kept for live hosts) and lowers its
scheduling priority (TEST_NICENESS) before it starts the display server or a
host, so they and every process it starts afterwards run the same way, and a
host draws with a capped number of software rasterizer threads
(TEST_LLVMPIPE_THREADS).

A test host runs from a copy of the host executable that the test process
takes once (host_for_tests), so a build that relinks the executable while tests
run changes neither the hosts already running nor the ones the run starts
later. The copies of all test processes are kept under one folder
(test_host_root), and the copies of runs that ended without removing theirs
go at the next run's first call.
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

# A test host draws in software (llvmpipe), which starts one rasterizer thread
# per CPU, 32 on the machine this was measured on, and then took 8 cores on
# average through a test that draws a 2560x1600 window of transparent actors.
# Four threads took 3.4 there, with the test 19% longer; two kept it under the
# 8 frames a second that the test needs. A caller's own LP_NUM_THREADS is kept.
TEST_LLVMPIPE_THREADS = 4
# The niceness of a test process and of everything it starts. The CPU weight of
# its background scope (cpu_weight) is what keeps it below the live hosts, which
# run in groups of their own; niceness counts only between processes in one
# group, so it orders a test's processes against those the caller started in
# the same group before the move, and it is what remains where processes cannot
# be placed in scopes. At 10 a process gets about a tenth of the CPU time a
# process at niceness 0 in its group gets while both want more than the
# machine has, and all of it while the other does not.
TEST_NICENESS = 10
_yield_reported = False


def yield_to_live_hosts() -> int:
    """Makes this process background work (cpu_weight.move_to_background: a
    background scope, off the cores kept for live hosts) and lowers its
    scheduling priority to TEST_NICENESS, unless it is lower already, so that
    every process it starts afterwards runs the same way: a display server, a
    host, agentctl and the hosts it starts, a compiler. Says once on standard
    error where it runs. Returns the niceness now."""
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
    """Whether the caller asked to use the display this shell already has."""
    return os.environ.get("RUNTIME_AGENT_TEST_DISPLAY") == "host"


def can_draw() -> bool:
    """Whether a display can be had at all.

    Ask this before starting anything: it reports whether one is obtainable,
    not whether one is running.
    """
    if on_host():
        return bool(os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY"))
    return shutil.which("Xvfb") is not None


class OwnDisplay:
    """An Xvfb server this process starts, owns, and stops."""

    def __init__(self, screen: str = "1280x800x24") -> None:
        self.number: str | None = None
        self.server: subprocess.Popen | None = None
        self.screen = screen

    def start(self) -> str | None:
        """Returns the display to use, or None if there is none to be had.

        None is also what asking for the host display gets, because then there
        is nothing for this to start.
        """
        if on_host():
            return None
        if shutil.which("Xvfb") is None:
            return None

        # The server chooses the display and says which one it took.
        #
        # Choosing here means looking for a free number and then starting a
        # server on it, and two runs that look at the same moment pick the same
        # number. The loser then sees a socket, reports success, and both use one
        # server; when the winner stops it, the loser's application loses its
        # display mid-run. Waiting for the socket to appear cannot tell them
        # apart either, because the socket it sees may be the winner's.
        #
        # -displayfd hands that to Xvfb: it takes a free number itself and writes
        # it to this pipe once it is ready to accept connections, so what comes
        # back names a server this call started and one that is already up.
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
            # Only the read end here. The finally below owns the write end on
            # every path, and closing it twice raises EBADF out of the finally,
            # which would replace this None with an exception on the one path
            # that exists to fail quietly.
            os.close(readable)
            return None
        finally:
            # This end belongs to the child. Holding it open here would leave the
            # read below waiting for a writer that is this process.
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
                    break       # The server closed it without saying a number.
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
        """Stops the server, and is safe to call more than once."""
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


# glibc fills freed memory with this byte, with its per-thread cache off,
# because the cache skips the fill. A host whose code reads or writes a
# destroyed object then crashes in the test that does it, instead of
# corrupting its heap silently.
POISON_FREED_MEMORY = "glibc.malloc.tcache_count=0:glibc.malloc.perturb=165"


def child_environment(display: OwnDisplay | None = None, *, poison_freed: bool = True) -> dict[str, str]:
    """The environment to launch the application with.

    Freed memory is poisoned (POISON_FREED_MEMORY) unless `poison_freed` is
    false, for a test that needs the allocator as it ships. The application
    draws with TEST_LLVMPIPE_THREADS rasterizer threads unless LP_NUM_THREADS
    is set, and this process yields to live hosts (yield_to_live_hosts), so
    the application started with this environment runs as background work
    at TEST_NICENESS.

    Raises RuntimeError when a private display was wanted and there is none.
    The alternative is using whichever display is around, which puts a window on
    somebody's screen at the moment something has already gone wrong.
    """
    environment = dict(os.environ)
    if poison_freed:
        environment["GLIBC_TUNABLES"] = POISON_FREED_MEMORY
    # A virtual display has no GPU behind it, and the host one may be remote.
    environment.setdefault("LIBGL_ALWAYS_SOFTWARE", "1")
    environment.setdefault("LP_NUM_THREADS", str(TEST_LLVMPIPE_THREADS))
    yield_to_live_hosts()
    if on_host():
        if not can_draw():
            raise RuntimeError("asked for the host display and there is none")
        return environment

    # Whatever this shell was given goes, whether or not a private display was
    # started, so nothing can inherit its way onto somebody's screen.
    environment.pop("WAYLAND_DISPLAY", None)
    environment.pop("DISPLAY", None)
    if display is None or display.number is None:
        raise RuntimeError(
            "there is no display of our own to draw on, and using the one this shell "
            "has must be asked for with RUNTIME_AGENT_TEST_DISPLAY=host"
        )
    environment["DISPLAY"] = display.number
    # Qt prefers Wayland where the environment offers one, which would be the
    # session on somebody's screen.
    environment["QT_QPA_PLATFORM"] = "xcb"
    return environment


# How long after its last change a host executable may still be in the middle
# of its build: linked, but its interface record (tools/module_interface.py)
# or its coverage manifest (tools/analyze_coverage.py) not written yet. Both
# run after the link, and the coverage analysis of every function takes
# minutes. host_for_tests waits that long for such a build to finish; an
# executable older than this that still lacks one is taken as it is.
TEST_HOST_SETTLE_SECONDS = 600
_test_hosts: dict[Path, Path] = {}
# One lock per executable, so a call that waits for one build to finish does
# not hold up a call for another executable.
_test_host_locks: dict[Path, threading.Lock] = {}
_test_host_locks_lock = threading.Lock()
# The copy folders of ended runs that this process's first call removed, or
# None before that call.
_ended_removed: list[str] | None = None


def test_host_root() -> Path:
    """The folder under which every test process of this user keeps its
    copies (host_for_tests): one folder per process, named by process_name."""
    return Path(tempfile.gettempdir()) / f"qtra-test-hosts-{os.getuid()}"


def process_name(pid: int) -> str | None:
    """A running process's name for its copy folder: its PID and its start
    time in clock ticks after boot (/proc/<pid>/stat, field 22), so the name
    stays its owner's when the PID is used again. None when no process has
    that PID."""
    try:
        fields = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()
    except (OSError, IndexError):
        return None
    return f"{pid}-{fields[19]}"


def _mapped(folders: list[Path]) -> set[Path]:
    """The folders under which some process this user can read maps a file,
    such as a host still running from a copy whose test process ended."""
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
    """Removes each copy folder under `root` (test_host_root) whose owner, the
    process its name names, no longer runs and under which no process maps a
    file, and returns their names. A folder whose name is not a process's is
    left alone."""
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
    """At exit: this process's copy folder, unless a host it started still
    runs from it; a later run's first call removes it then."""
    if folder not in _mapped([folder]):
        shutil.rmtree(folder, ignore_errors=True)


def coverage_folder(build: Path) -> str | None:
    """The folder, beside the host executable, in which the build writes the
    coverage manifest of each build ID and the host reads its own: the build's
    RUNTIME_AGENT_COVERAGE_FOLDER, read from its CMake cache. None for a tree
    without a cache or without that entry."""
    try:
        lines = (Path(build) / "CMakeCache.txt").read_text().splitlines()
    except OSError:
        return None
    return next((line.split("=", 1)[1] for line in lines if line.startswith("RUNTIME_AGENT_COVERAGE_FOLDER:")), None)


def _unfinished(copy: Path, binary: Path) -> tuple[str | None, str | None]:
    """What a copy of `binary` lacks that its build writes after the link, or
    None when it is whole, and the copy's build ID."""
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
        # The analysis writes the inline graph after the manifest, so a whole
        # graph means both are there.
        from analyze_coverage import graph_path  # noqa: PLC0415
        graph = graph_path(binary.parent / folder, build_id)
        try:
            json.loads(graph.read_text())
        except (OSError, ValueError):
            return f"the coverage manifest and inline graph of build {build_id} are not written yet ({graph})", build_id
    return None, build_id


def host_for_tests(binary: Path | str) -> Path:
    """The executable a test starts a private host of `binary` from: a copy
    taken whole, once per test process and executable, in this process's
    folder under test_host_root, which it removes when it ends, with the files
    of its build ID from the build's coverage folder (coverage_folder) beside
    it, where the host reads its manifest and the tools its inline graph. The
    first call of a process removes the folders of ended runs
    (remove_ended_copies), which a run killed before its end leaves, and says
    which in the line below. A relink of `binary` while the
    tests run changes neither the copy nor a host running from it, so every
    host this process starts runs the build the run began with. The first call
    says on standard error which build that is: its build ID and the commit its
    interface record names, with the files that differed from that commit.

    A build still writing `binary` is waited for, up to
    TEST_HOST_SETTLE_SECONDS after its last change: a file that changes while
    it is copied, that is not a whole ELF file, that has no interface record
    yet, or whose coverage manifest is not written yet. After that the file is
    taken as it is when it is whole, and the host reports what it lacks;
    RuntimeError when it is not."""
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
