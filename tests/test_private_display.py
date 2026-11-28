"""A host started for a test yields to the live hosts on the same machine
(tools/private_display.py). The host and its display server run at
TEST_NICENESS, and the host draws with TEST_LLVMPIPE_THREADS software
rasterizer threads. It runs from a copy of the build's executable taken once
per test process (host_for_tests), so a relink during the run does not change
the copy, and every test file starts its hosts that way."""

from __future__ import annotations

import ast
import contextlib
import io
import json
import os
import shutil
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

from agentctl import AgentClient  # noqa: E402
from compile_snippet import preset_tree  # noqa: E402
import module_interface  # noqa: E402
import private_display  # noqa: E402
from private_display import OwnDisplay, can_draw, child_environment, coverage_folder, host_for_tests  # noqa: E402
from read_build_id import read_build_id  # noqa: E402
from test_test_files import tracked_test_files  # noqa: E402

BUILD = Path(os.environ.get("RUNTIME_AGENT_TEST_BUILD_DIR", preset_tree(ROOT)))


def niceness(pid: int) -> int:
    return int(Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()[16])


def rasterizer_threads(pid: int) -> int:
    count = 0
    for task in Path(f"/proc/{pid}/task").iterdir():
        try:
            count += task.joinpath("comm").read_text().startswith("llvmpipe")
        except OSError:
            pass
    return count


@unittest.skipUnless(can_draw() and not private_display.on_host(), "a private display is required")
class TestHostsYield(unittest.TestCase):
    def test_a_spawned_host_and_its_display_run_below_the_live_hosts(self) -> None:
        display = OwnDisplay()
        self.assertIsNotNone(display.start())
        self.addCleanup(display.stop)
        environment = child_environment(display)
        self.assertEqual(environment["LP_NUM_THREADS"], os.environ.get("LP_NUM_THREADS",
                                                                       str(private_display.TEST_LLVMPIPE_THREADS)))
        folder = tempfile.TemporaryDirectory(prefix="qtra-yield-")
        self.addCleanup(folder.cleanup)
        host = subprocess.Popen([str(host_for_tests(BUILD / "qt_runtime_cube")), "--agent-socket", str(Path(folder.name) / "agent.sock")],
                                env=environment, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.addCleanup(host.wait)
        self.addCleanup(host.kill)
        self.assertGreaterEqual(niceness(display.server.pid), private_display.TEST_NICENESS)
        self.assertGreaterEqual(niceness(host.pid), private_display.TEST_NICENESS)
        wanted = int(environment["LP_NUM_THREADS"])
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline and rasterizer_threads(host.pid) < wanted and host.poll() is None:
            time.sleep(.1)
        self.assertIsNone(host.poll(), "the host exited")
        self.assertEqual(rasterizer_threads(host.pid), wanted)


HOST = BUILD / "qt_runtime_cube"


class FakeBuild:
    """A build folder holding a copy of the build's host executable, its CMake
    cache entry for the coverage folder and the coverage files of its build. A
    test relinks the folder's executable, or leaves it half written, as a build
    would."""

    def __init__(self, case: unittest.TestCase) -> None:
        folder = tempfile.TemporaryDirectory(prefix="qtra-fake-build-")
        case.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.binary = self.root / HOST.name
        self.folder = coverage_folder(BUILD)
        case.assertTrue(self.folder, "the build's cache does not set RUNTIME_AGENT_COVERAGE_FOLDER")
        (self.root / "CMakeCache.txt").write_text(f"RUNTIME_AGENT_COVERAGE_FOLDER:STRING={self.folder}\n")
        shutil.copy2(host_for_tests(HOST), self.binary)
        self.build_id = read_build_id(self.binary)
        self.record = module_interface.read(self.binary)
        self.coverage = self.root / self.folder
        self.coverage.mkdir()

    def write_coverage(self) -> None:
        source = host_for_tests(HOST).parent / self.folder
        for path in source.glob(f"{self.build_id}.*"):
            shutil.copy2(path, self.coverage / path.name)

    def relink(self) -> None:
        """Replace the executable with a new file that has another record, and
        prune the coverage files of the old build, as the build's next link,
        record step and coverage analysis leave them."""
        relinked = self.root / "relinked"
        subprocess.run(["objcopy", "--remove-section", module_interface.SECTION, str(self.binary), str(relinked)],
                       check=True)
        module_interface.embed(relinked, {**self.record, "revision": {"commit": "0" * 40, "differsFromCommit": []}})
        os.replace(relinked, self.binary)
        for path in self.coverage.glob(f"{self.build_id}.*"):
            path.unlink()


class TestHostsRunACopy(unittest.TestCase):
    def setUp(self) -> None:
        if not HOST.is_file():
            self.skipTest(f"this build does not have a host at {HOST}")

    def test_a_build_still_writing_the_host_is_waited_for_and_the_copy_named(self) -> None:
        build = FakeBuild(self)
        # The executable is linked, but neither its record nor its coverage
        # files are written yet.
        unrecorded = build.root / "unrecorded"
        subprocess.run(["objcopy", "--remove-section", module_interface.SECTION, str(build.binary), str(unrecorded)],
                       check=True)
        os.replace(unrecorded, build.binary)
        said = io.StringIO()
        found: dict = {}

        def take() -> None:
            with contextlib.redirect_stderr(said):
                found["copy"] = host_for_tests(build.binary)
        started = time.monotonic()
        taking = threading.Thread(target=take)
        taking.start()
        time.sleep(1.5)
        self.assertTrue(taking.is_alive(), "the copy was taken before the build finished")
        module_interface.embed(build.binary, build.record)
        build.write_coverage()
        taking.join(30)
        self.assertGreater(time.monotonic() - started, 1.5)
        copy = found["copy"]
        self.assertNotEqual(copy.parent, build.root)
        self.assertEqual(module_interface.read(copy), build.record)
        self.assertEqual(sorted(p.name for p in (copy.parent / build.folder).iterdir()),
                         sorted(p.name for p in build.coverage.glob(f"{build.build_id}.*")))
        output = said.getvalue()
        self.assertIn("waiting for the build to finish writing", output)
        self.assertIn(f"run {copy}, build ID {build.build_id}, built from {build.record['revision']['commit']}", output)
        # When the process asks again, it gets the same copy.
        self.assertEqual(host_for_tests(build.binary), copy)

    @unittest.skipUnless(can_draw() and not private_display.on_host(), "a private display is required")
    def test_a_relink_during_a_run_leaves_the_running_test_host_as_it_was(self) -> None:
        build = FakeBuild(self)
        build.write_coverage()
        copy = host_for_tests(build.binary)
        display = OwnDisplay()
        self.assertIsNotNone(display.start())
        self.addCleanup(display.stop)
        folder = tempfile.TemporaryDirectory(prefix="qtra-relink-")
        self.addCleanup(folder.cleanup)
        socket_path = Path(folder.name) / "agent.sock"
        host = subprocess.Popen([str(host_for_tests(build.binary)), "--agent-socket", str(socket_path)],
                                env=child_environment(display),
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.addCleanup(host.wait)
        self.addCleanup(host.kill)
        deadline = time.monotonic() + 30
        while not socket_path.exists():
            self.assertIsNone(host.poll(), "the host exited")
            self.assertLess(time.monotonic(), deadline, "the host did not open its socket")
            time.sleep(.1)
        client = AgentClient(str(socket_path), timeout=30)
        client.connect()
        self.addCleanup(client.close)
        before = client.request("hello", {})
        running = Path(f"/proc/{host.pid}/exe")
        self.assertEqual(module_interface.read(running), build.record)

        build.relink()
        self.assertNotEqual(module_interface.read(build.binary), build.record)
        after = client.request("hello", {})
        self.assertEqual(module_interface.read(running), build.record)
        self.assertEqual(after["builtFrom"], before["builtFrom"])
        self.assertEqual(after["builtFrom"], build.record["revision"])
        self.assertEqual(after["coverageManifest"], before["coverageManifest"])
        self.assertTrue(Path(after["coverageManifest"]).is_file(), after["coverageManifest"])
        # Hosts started later in the run use the same copy.
        self.assertEqual(host_for_tests(build.binary), copy)
        self.assertEqual(module_interface.read(copy), build.record)


class CopiesOfEndedRuns(unittest.TestCase):
    """A run killed before its end leaves its copy folder under test_host_root.
    The next process's first call removes the folder and reports the removal,
    unless a process still maps a file in the folder or the folder's owner
    still runs."""

    def owner(self, *, ended: bool) -> str:
        """Return the copy folder name of a process that has ended or still
        runs."""
        process = subprocess.Popen(["sleep", "60"])
        name = private_display.process_name(process.pid)
        self.assertIsNotNone(name)
        if ended:
            process.kill()
            process.wait()
        else:
            self.addCleanup(process.wait)
            self.addCleanup(process.kill)
        return str(name)

    def copy_folder(self, name: str) -> Path:
        folder = private_display.test_host_root() / name / "0123456789ab"
        folder.mkdir(parents=True, mode=0o700)
        self.addCleanup(shutil.rmtree, folder.parent, True)
        return folder

    def test_the_first_call_removes_ended_runs_copies_that_no_process_maps(self) -> None:
        if not HOST.is_file():
            self.skipTest(f"this build does not have a host at {HOST}")
        private_display.test_host_root().mkdir(mode=0o700, exist_ok=True)
        ended = self.copy_folder(self.owner(ended=True))
        (ended / HOST.name).write_bytes(b"a copy")
        # An ended run whose copy is still in use by a running process.
        held = self.copy_folder(self.owner(ended=True))
        shutil.copy2(shutil.which("sleep"), held / "sleep")
        runner = subprocess.Popen([str(held / "sleep"), "60"])
        self.addCleanup(runner.wait)
        self.addCleanup(runner.kill)
        live = self.copy_folder(self.owner(ended=False))
        (live / HOST.name).write_bytes(b"a copy")

        done = subprocess.run([sys.executable, "-c", "import sys; sys.path.insert(0, sys.argv[1]); "
                               "import private_display; print(private_display.host_for_tests(sys.argv[2]))",
                               str(ROOT / "tools"), str(HOST)], capture_output=True, text=True, timeout=120)
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertFalse(ended.parent.exists())
        self.assertTrue((held / "sleep").is_file())
        self.assertTrue((live / HOST.name).is_file())
        line = next(l for l in done.stderr.splitlines() if "test hosts of" in l)
        removed = line.partition("removed the copy folders of ended runs: ")[2].split(", ")
        self.assertIn(ended.parent.name, removed)
        self.assertNotIn(held.parent.name, removed)
        self.assertNotIn(live.parent.name, removed)
        # The copy went into that process's own folder, and the process removed
        # the folder when it ended, because the folder was not mapped by any
        # other process.
        copy = Path(done.stdout.strip())
        self.assertEqual(copy.parent.parent.parent, private_display.test_host_root())
        self.assertFalse(copy.parent.parent.exists())
        # Once the runner ends, the next run's first call removes the held
        # folder too.
        runner.kill()
        runner.wait()
        self.assertIn(held.parent.name, private_display.remove_ended_copies())
        self.assertFalse(held.parent.exists())


def host_starts(source: str, path: Path) -> list[str]:
    """Return one "file:line" for each place in a file's source that starts a
    host from something other than host_for_tests. A place that starts a host
    is an argument list that holds "--agent-socket"."""
    found = []
    for node in ast.walk(ast.parse(source, str(path))):
        if not isinstance(node, ast.List) or not node.elts:
            continue
        if not any(isinstance(e, ast.Constant) and e.value == "--agent-socket" for e in node.elts):
            continue
        first = node.elts[0]
        if not any(isinstance(n, ast.Call) and getattr(n.func, "id", getattr(n.func, "attr", "")) == "host_for_tests"
                   for n in ast.walk(first)):
            found.append(f"{path}:{node.lineno}")
    return found


class TestFilesStartHostsFromTheCopy(unittest.TestCase):
    def test_every_test_file_starts_its_hosts_through_host_for_tests(self) -> None:
        files = [*tracked_test_files(), ROOT / "tools" / "smoke_test.py"]
        found = [place for path in files for place in host_starts(path.read_text(), path)]
        self.assertEqual(found, [], "these start a host from the build's file and not from the test "
                                    "process's copy (private_display.host_for_tests)")
        self.assertEqual(host_starts('subprocess.Popen([str(BUILD / "host"), "--agent-socket", "s"])\n', Path("x")),
                         ["x:1"])


if __name__ == "__main__":
    unittest.main()
