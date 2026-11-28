"""Live hosts share the CPU with the work started by agents
(tools/cpu_weight.py). A test process, with everything it starts, and the build
oracle's compiler runs go into scopes in the user manager's background slice
and run off the cores kept for live hosts. When `agentctl up` starts a host or
attaches to one, the host goes into a scope of its own with the live weight and
runs on those cores, and each of its threads asks for the live slice, unless
the caller is background work itself.

The checks that place processes in scopes need the user's systemd manager.
Without one they are skipped, and the remaining checks verify that commands run
unchanged."""

from __future__ import annotations

import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import cpu_weight  # noqa: E402
from compile_snippet import preset_tree  # noqa: E402
import private_display  # noqa: E402
from private_display import OwnDisplay, can_draw, child_environment, host_for_tests  # noqa: E402

BUILD = Path(os.environ.get("RUNTIME_AGENT_TEST_BUILD_DIR", preset_tree(ROOT)))
HOST = BUILD / "qt_runtime_cube"
PLACES = cpu_weight.user_manager() is None


def ordinary(command: list[str]) -> list[str]:
    """Return `command` wrapped to run as one of the user's programs, as a
    terminal runs a shell: in a scope of its own in app.slice. The scope does
    not set a CPU property, so the cpu controller stays off inside app.slice.
    """
    return ["systemd-run", "--user", "--scope", "--quiet", "--collect", "--slice=app.slice", "--", *command]


def stop(pid: int) -> None:
    try:
        os.kill(pid, signal.SIGTERM)
    except ProcessLookupError:
        return
    deadline = time.monotonic() + 10
    while Path(f"/proc/{pid}").exists() and time.monotonic() < deadline:
        time.sleep(.05)
    if Path(f"/proc/{pid}").exists():
        os.kill(pid, signal.SIGKILL)


@unittest.skipUnless(PLACES, f"the user manager cannot place processes: {cpu_weight.user_manager()}")
class BackgroundWork(unittest.TestCase):
    def test_an_oracle_compile_runs_in_a_background_scope_while_its_caller_stays(self) -> None:
        """When an ordinary caller compiles through the oracle, the compiler
        runs in a background scope, and the caller's own scope does not change.
        """
        folder = tempfile.TemporaryDirectory(prefix="qtra-cpu-weight-")
        self.addCleanup(folder.cleanup)
        root = Path(folder.name)
        source = root / "src" / "widget.cpp"
        source.parent.mkdir()
        source.write_text("extern \"C\" int widget() { return 1; }\n", encoding="utf-8")
        seen = root / "compiler-cgroup"
        compiler = root / "c++"
        compiler.write_text(f"#!/bin/sh\ncat /proc/self/cgroup >> {seen}\n"
                            f"grep Cpus_allowed_list /proc/self/status >> {seen}\nexec /usr/bin/c++ \"$@\"\n")
        compiler.chmod(0o755)
        database = root / "compile_commands.json"
        database.write_text(json.dumps([{"directory": str(root), "file": str(source),
                                         "output": "CMakeFiles/app.dir/src/widget.cpp.o",
                                         "arguments": [str(compiler), "-O2", "-fPIC", "-c", str(source),
                                                       "-o", "widget.o"]}]))
        output = root / "widget.so"
        caller = root / "caller-cgroup"
        done = subprocess.run(ordinary([
            sys.executable, "-c",
            "import sys; from pathlib import Path; sys.path.insert(0, sys.argv[1]); "
            "Path(sys.argv[5]).write_text(Path('/proc/self/cgroup').read_text()); "
            "from compile_snippet import compile_module; "
            "compile_module(Path(sys.argv[2]), Path(sys.argv[3]), output=Path(sys.argv[4]), interface=False)",
            str(ROOT / "tools"), str(source), str(database), str(output), str(caller)]),
            capture_output=True, text=True, timeout=120)
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertTrue(output.is_file())
        self.assertNotIn(f"/{cpu_weight.BACKGROUND_SLICE}/", caller.read_text())
        compiled = seen.read_text().split("0::", 1)[1].splitlines()
        self.assertIn(f"/{cpu_weight.BACKGROUND_SLICE}/{cpu_weight.UNIT_PREFIX}-build-", compiled[0])
        cpus = compiled[1].split(":", 1)[1].strip()
        self.assertEqual(cpu_weight._cpu_list(cpus), cpu_weight.background_cpus())

    def test_a_command_run_by_hand_runs_as_background_work(self) -> None:
        done = subprocess.run(ordinary([sys.executable, str(ROOT / "tools" / "cpu_weight.py"), "run", "--", "sh", "-c",
                                        "cat /proc/self/cgroup; grep Cpus_allowed_list /proc/self/status"]),
                              capture_output=True, text=True, timeout=60)
        self.assertEqual(done.returncode, 0, done.stderr)
        group, cpus = done.stdout.splitlines()
        self.assertIn(f"/{cpu_weight.BACKGROUND_SLICE}/{cpu_weight.UNIT_PREFIX}-build-", group)
        self.assertEqual(cpu_weight._cpu_list(cpus.split(":", 1)[1]), cpu_weight.background_cpus())

    @unittest.skipUnless(can_draw() and not private_display.on_host(), "a private display is required")
    def test_a_test_process_its_display_and_its_host_run_in_one_background_scope(self) -> None:
        display = OwnDisplay()
        self.assertIsNotNone(display.start())
        self.addCleanup(display.stop)
        environment = child_environment(display)
        own = cpu_weight.placement()
        self.assertEqual(own["kind"], "background", own)
        self.assertTrue(own["unit"].startswith(f"{cpu_weight.UNIT_PREFIX}-test-"), own)
        self.assertEqual(own["weight"], cpu_weight.BACKGROUND_SCOPE_CPU_WEIGHT)
        self.assertEqual(own["topGroup"]["name"], cpu_weight.BACKGROUND_SLICE)
        self.assertEqual(sorted(os.sched_getaffinity(0)), cpu_weight.background_cpus())
        folder = tempfile.TemporaryDirectory(prefix="qtra-cpu-weight-")
        self.addCleanup(folder.cleanup)
        host = subprocess.Popen([str(host_for_tests(HOST)), "--agent-socket", str(Path(folder.name) / "agent.sock")],
                                env=environment, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.addCleanup(host.wait)
        self.addCleanup(host.kill)
        self.assertEqual(cpu_weight.cgroup(display.server.pid), own["cgroup"])
        self.assertEqual(cpu_weight.cgroup(host.pid), own["cgroup"])
        for pid in (display.server.pid, host.pid):
            self.assertEqual(sorted(os.sched_getaffinity(pid)), cpu_weight.background_cpus())
        # When the test process asks up to start a host or to attach to one,
        # the host stays in the test's scope.
        self.assertEqual(cpu_weight.live_host_command(["true"]), ["true"])
        self.assertFalse(cpu_weight.place_live_host(host.pid)["moved"])
        self.assertEqual(cpu_weight.cgroup(host.pid), own["cgroup"])


@unittest.skipUnless(PLACES, f"the user manager cannot place processes: {cpu_weight.user_manager()}")
class EndWithTheTest(unittest.TestCase):
    @unittest.skipUnless(HOST.is_file() and can_draw() and not private_display.on_host(),
                         "a host build and a private display are required")
    def test_a_killed_test_process_takes_its_host_and_display_with_it(self) -> None:
        """A test process started by this one starts a display and a host, as
        every test does, and is killed with SIGKILL. The display and the host
        are gone within a second."""
        folder = tempfile.TemporaryDirectory(prefix="qtra-cpu-weight-")
        self.addCleanup(folder.cleanup)
        socket_path = Path(folder.name) / "agent.sock"
        test = subprocess.Popen([sys.executable, "-c", """
import subprocess, sys, time
sys.path.insert(0, sys.argv[1])
from private_display import OwnDisplay, child_environment, host_for_tests
display = OwnDisplay()
display.start()
host = subprocess.Popen([str(host_for_tests(sys.argv[2])), "--agent-socket", sys.argv[3]],
                        env=child_environment(display), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
print(display.server.pid, host.pid, flush=True)
time.sleep(600)
""", str(ROOT / "tools"), str(HOST), str(socket_path)], stdout=subprocess.PIPE, text=True)
        self.addCleanup(test.wait)
        self.addCleanup(test.kill)
        started = [int(pid) for pid in test.stdout.readline().split()]
        self.assertEqual(len(started), 2, "the test process did not start a display and a host")
        for pid in started:
            self.addCleanup(stop, pid)
        deadline = time.monotonic() + 30
        while not socket_path.exists():
            self.assertLess(time.monotonic(), deadline, "the host did not open its socket")
            time.sleep(.05)
        # The test process has a scope of its own, although it was started
        # inside this process's scope.
        scope = cpu_weight.cgroup(test.pid)
        self.assertNotEqual(scope, cpu_weight.cgroup())
        self.assertEqual([cpu_weight.cgroup(pid) for pid in started], [scope, scope])
        test.kill()
        test.wait()
        killed = time.monotonic()
        while any(Path(f"/proc/{pid}").exists() and cpu_weight.cgroup(pid) is not None for pid in started):
            self.assertLess(time.monotonic() - killed, 1.0, "the host or the display outlived its test process")
            time.sleep(.01)
        # Every process leaves the scope, the watcher included.
        deadline = time.monotonic() + 2
        while Path("/sys/fs/cgroup", scope.lstrip("/")).exists() and time.monotonic() < deadline:
            time.sleep(.02)
        self.assertFalse(Path("/sys/fs/cgroup", scope.lstrip("/"), "cgroup.procs").exists()
                         and Path("/sys/fs/cgroup", scope.lstrip("/"), "cgroup.procs").read_text().strip())


@unittest.skipUnless(PLACES, f"the user manager cannot place processes: {cpu_weight.user_manager()}")
class LiveHosts(unittest.TestCase):
    def assert_live(self, placed: dict) -> None:
        self.assertEqual(placed["kind"], "live", placed)
        self.assertTrue(placed["unit"].startswith(f"{cpu_weight.UNIT_PREFIX}-host-"), placed)
        self.assertEqual(placed["weight"], cpu_weight.LIVE_HOST_CPU_WEIGHT)
        # The scope is a direct child of the user manager, so it competes with
        # app.slice and session.slice by its own weight.
        self.assertEqual(placed["topGroup"], {"name": placed["unit"], "weight": cpu_weight.LIVE_HOST_CPU_WEIGHT})

    def assert_live_threads(self, pid: int) -> None:
        """Check that every thread of the process runs on the live cores with
        the live slice, including a thread started afterwards (the process's
        first thread creates it)."""
        for tid in cpu_weight.threads(pid):
            with self.subTest(tid=tid):
                if cpu_weight.live_cpus():
                    self.assertEqual(sorted(os.sched_getaffinity(tid)), cpu_weight.live_cpus())
                self.assertEqual(cpu_weight.thread_slice_us(tid), cpu_weight.LIVE_HOST_SLICE_US)

    def test_a_running_process_is_moved_into_a_live_scope_once(self) -> None:
        # The process has a thread running before the move and starts another
        # after it.
        process = subprocess.Popen(ordinary([sys.executable, "-c",
                                             "import threading, time; threading.Thread(target=time.sleep, "
                                             "args=(60,)).start(); time.sleep(2); threading.Thread(target=time.sleep, "
                                             "args=(60,)).start(); time.sleep(60)"]))
        self.addCleanup(process.wait)
        self.addCleanup(process.kill)
        deadline = time.monotonic() + 10
        while "app.slice" not in (cpu_weight.cgroup(process.pid) or "") and time.monotonic() < deadline:
            time.sleep(.02)
        before = cpu_weight.cgroup(process.pid)
        moved = cpu_weight.place_live_host(process.pid)
        self.assertTrue(moved["moved"], moved)
        self.assertEqual(moved["from"], before)
        self.assert_live(moved)
        time.sleep(2.5)
        self.assertEqual(len(cpu_weight.threads(process.pid)), 3)
        self.assert_live_threads(process.pid)
        again = cpu_weight.place_live_host(process.pid)
        self.assertFalse(again["moved"])
        self.assertEqual(again["cgroup"], moved["cgroup"])

    @unittest.skipUnless(HOST.is_file() and can_draw() and not private_display.on_host(),
                         "a host build and a private display are required")
    def test_a_host_up_starts_runs_in_a_live_scope_unless_its_caller_is_background_work(self) -> None:
        display = OwnDisplay()
        self.assertIsNotNone(display.start())
        self.addCleanup(display.stop)
        environment = child_environment(display)
        binary = host_for_tests(HOST)
        for caller in ("ordinary", "background"):
            with self.subTest(caller=caller):
                folder = tempfile.TemporaryDirectory(prefix="qtra-cpu-weight-")
                self.addCleanup(folder.cleanup)
                manifest = Path(folder.name) / "host.json"
                manifest.write_text(json.dumps({"host": binary.name, "modules": []}))
                pid_file = Path(folder.name) / "host.pid"
                command = [sys.executable, str(ROOT / "tools" / "agentctl.py"), "--compact",
                           "--socket", str(Path(folder.name) / "agent.sock"), "--wait", "30",
                           "up", str(manifest), "--build-dir", str(binary.parent), "--pid-file", str(pid_file)]
                done = subprocess.run(ordinary(command) if caller == "ordinary" else command, env=environment,
                                      capture_output=True, text=True, timeout=120)
                if pid_file.is_file():
                    self.addCleanup(stop, int(pid_file.read_text()))
                self.assertEqual(done.returncode, 0, done.stderr)
                report = json.loads(done.stdout)
                placed = cpu_weight.placement(report["pid"])
                self.assertEqual(report["cpu"]["cgroup"], placed["cgroup"])
                if caller == "ordinary":
                    self.assert_live(placed)
                    self.assert_live_threads(report["pid"])
                else:
                    self.assertEqual(placed["cgroup"], cpu_weight.cgroup(), "the host left its caller's scope")
                    self.assertEqual(placed["kind"], "background")
                    self.assertEqual(sorted(os.sched_getaffinity(report["pid"])), cpu_weight.background_cpus())
                stop(report["pid"])


@unittest.skipUnless(PLACES, f"the user manager cannot place processes: {cpu_weight.user_manager()}")
class RunningProcesses(unittest.TestCase):
    def test_running_processes_are_made_background_work_with_all_their_threads(self) -> None:
        processes = [subprocess.Popen(ordinary([sys.executable, "-c", "import threading, time; "
                                                "threading.Thread(target=time.sleep, args=(60,)).start(); "
                                                "time.sleep(60)"])) for _ in range(2)]
        for process in processes:
            self.addCleanup(process.wait)
            self.addCleanup(process.kill)
        deadline = time.monotonic() + 10
        while any(len(cpu_weight.threads(p.pid)) < 2 for p in processes) and time.monotonic() < deadline:
            time.sleep(.02)
        made = cpu_weight.make_background([p.pid for p in processes])
        self.assertTrue(made["moved"], made)
        for process in processes:
            self.assertEqual(cpu_weight.unit_of(cpu_weight.cgroup(process.pid)), made["unit"])
            self.assertEqual(made["threads"][process.pid], 2)
            for tid in cpu_weight.threads(process.pid):
                self.assertEqual(sorted(os.sched_getaffinity(tid)), cpu_weight.background_cpus())


class Cores(unittest.TestCase):
    def test_live_and_background_cores_split_the_machine_by_whole_cores(self) -> None:
        cores = cpu_weight._cores()
        everything = sorted(cpu for core in cores for cpu in core)
        live, background = cpu_weight.live_cpus(), cpu_weight.background_cpus()
        self.assertEqual(sorted(live + background), everything)
        if len(cores) < cpu_weight.MIN_CORES_TO_KEEP:
            self.assertEqual(live, [])
            return
        kept = [core for core in cores if set(core) & set(live)]
        self.assertEqual(len(kept), cpu_weight.LIVE_HOST_CORES)
        self.assertEqual(sorted(cpu for core in kept for cpu in core), live, "a kept core's SMT sibling went to "
                                                                               "background work")

    def test_a_cpu_list_reads_as_the_kernel_writes_it(self) -> None:
        self.assertEqual(cpu_weight._cpu_list("0-3,8,10-11\n"), [0, 1, 2, 3, 8, 10, 11])
        self.assertEqual(cpu_weight._cpu_text([3, 1, 2]), "1,2,3")


class WithoutAUserManager(unittest.TestCase):
    def test_commands_run_unchanged_and_processes_stay(self) -> None:
        with mock.patch.object(cpu_weight, "user_manager", return_value="no user bus"), \
                mock.patch.object(cpu_weight, "in_background", return_value=False), \
                mock.patch.object(cpu_weight, "_said_unavailable", True):
            # The cores still apply.
            for command, cpus in ((cpu_weight.background_command(["cc", "x.c"]), cpu_weight.background_cpus()),
                                  (cpu_weight.live_host_command(["host", "-x"]), cpu_weight.live_cpus())):
                self.assertNotIn("systemd-run", command)
                self.assertEqual(command, ["taskset", "-c", cpu_weight._cpu_text(cpus), *command[-2:]]
                                 if cpu_weight.live_cpus() else command[-2:])
            moved = cpu_weight.move_into_scope([os.getpid()], role="test", slice_=cpu_weight.BACKGROUND_SLICE,
                                               weight=cpu_weight.BACKGROUND_SCOPE_CPU_WEIGHT)
            self.assertFalse(moved["moved"])
            self.assertEqual(moved["reason"], "no user bus")


if __name__ == "__main__":
    unittest.main()
