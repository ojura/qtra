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
the display server and every process started after child_environment run at a
lower scheduling priority (TEST_NICENESS), and a host draws with a capped
number of software rasterizer threads (TEST_LLVMPIPE_THREADS).
"""

from __future__ import annotations

import os
import select
import shutil
import subprocess
import sys
import time

# A test host draws in software (llvmpipe), which starts one rasterizer thread
# per CPU, 32 on the machine this was measured on, and then took 8 cores on
# average through a test that draws a 2560x1600 window of transparent actors.
# Four threads took 3.4 there, with the test 19% longer; two kept it under the
# 8 frames a second that the test needs. A caller's own LP_NUM_THREADS is kept.
TEST_LLVMPIPE_THREADS = 4
# Live hosts run at niceness 0. At 10 a test host gets about a tenth of the CPU
# time a live host gets while both want more than the machine has, and all of
# it while the live host does not.
TEST_NICENESS = 10
_yield_reported = False


def yield_to_live_hosts() -> int:
    """Lowers this process's scheduling priority to TEST_NICENESS, unless it
    is lower already, so that every process it starts afterwards inherits
    that priority: a display server, a host, agentctl and the hosts it starts,
    a compiler. Says so once on standard error. Returns the niceness now."""
    global _yield_reported
    if os.getpriority(os.PRIO_PROCESS, 0) < TEST_NICENESS:
        os.setpriority(os.PRIO_PROCESS, 0, TEST_NICENESS)
    niceness = os.getpriority(os.PRIO_PROCESS, 0)
    if not _yield_reported:
        _yield_reported = True
        print(f"private_display: test processes run at niceness {niceness}, and their hosts draw with "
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
    the application started with this environment inherits TEST_NICENESS.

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
