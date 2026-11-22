"""A host started for a test yields to the live hosts on the same machine
(tools/private_display.py): it and its display server run at TEST_NICENESS,
and it draws with TEST_LLVMPIPE_THREADS software rasterizer threads."""

from __future__ import annotations

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

from compile_snippet import preset_tree  # noqa: E402
import private_display  # noqa: E402
from private_display import OwnDisplay, can_draw, child_environment  # noqa: E402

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
        host = subprocess.Popen([str(BUILD / "qt_runtime_cube"), "--agent-socket", str(Path(folder.name) / "agent.sock")],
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


if __name__ == "__main__":
    unittest.main()
