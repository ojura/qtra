"""A host built before it kept every event (the 1b010c0c host trims to 1024)
answers event.history from every event once the event history keeper is
installed; a host built since installs nothing.

A module built here publishes bursts of events into a private host of the
older binary, named by RUNTIME_AGENT_UNMODIFIED_HOST.
"""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_event_history as history  # noqa: E402
import test_patch_any_function as fixture  # noqa: E402
from test_patch_any_function import BUILD, ROOT, Host  # noqa: E402

UNMODIFIED = os.environ.get("RUNTIME_AGENT_UNMODIFIED_HOST", "")
KEEPER = BUILD / "agent_snippet_event_history_keeper.so"


def setUpModule() -> None:
    fixture.setUpModule()


def tearDownModule() -> None:
    fixture.tearDownModule()


def build(folder: Path, source: str, name: str, *extra: str) -> Path:
    (folder / f"{name}.cpp").write_text(source)
    output = folder / f"{name}.so"
    subprocess.run([sys.executable, str(ROOT / "tools" / "agentctl.py"), "--compact", "compile",
                    "--compile-db", str(BUILD / "compile_commands.json"), "--context",
                    "snippets/inspect_cube.cpp", str(folder / f"{name}.cpp"), "--output", str(output),
                    *extra], check=True, stdout=subprocess.DEVNULL, timeout=240)
    return output


@unittest.skipUnless(fixture.CAN_DRAW and UNMODIFIED, "needs a display and RUNTIME_AGENT_UNMODIFIED_HOST")
class KeeperInAnOlderHost(unittest.TestCase):
    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.folder = Path(directory.name)
        self.emitter = build(self.folder, history.EMITTER, "emitter", "--host-binary", UNMODIFIED)
        self.keeper = build(self.folder, (ROOT / "src" / "agent" / "modules" / "event_history_keeper.cpp").read_text(),
                            "keeper", "--host-binary", UNMODIFIED)
        self.host = Host(self.folder, Path(UNMODIFIED))
        self.addCleanup(self.host.close)

    def test_every_event_since_the_install_is_answered(self) -> None:
        emitter = self.host.ok("snippet.load", path=str(self.emitter))["moduleId"]
        keeper = self.host.ok("snippet.load", path=str(self.keeper))["moduleId"]
        installed = self.host.run(keeper, {})
        self.assertTrue(installed["installed"], installed)
        self.assertFalse(installed["hostKeepsItself"], installed)
        # Three bursts, each under the host's 1024, so the keeper's copies keep
        # up: more than the host holds in all.
        for _ in range(3):
            self.host.run(emitter, {"count": 900})
        everything = self.host.ok("event.history", afterSequence="0", limit=100000)
        burst = [e for e in everything if e["event"] == "test.burst"]
        self.assertEqual(len(burst), 2700)
        self.assertEqual([e["data"]["index"] for e in burst[:900]], list(range(900)))
        status = self.host.run(keeper, {"action": "status"})
        self.assertEqual(status["possibleLoss"], 0, status)
        self.assertLessEqual(status["hostHolds"], 1024, status)
        page = self.host.ok("event.history", prefixes=["test.burst"])
        self.assertEqual(len(page), 256)
        # Release puts the host's handler back: it answers from its 1024 again.
        self.host.ok("snippet.release", moduleId=keeper, executor="gui")
        self.host.client.wait_for_event("operation.finished", timeout=20)
        self.assertLessEqual(len(self.host.ok("event.history", afterSequence="0", limit=1024)), 1024)


@unittest.skipUnless(fixture.CAN_DRAW, "no display can be had on this machine")
class KeeperInAHostThatKeepsEverything(unittest.TestCase):
    def test_installs_nothing(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        host = Host(Path(directory.name))
        self.addCleanup(host.close)
        keeper = host.ok("snippet.load", path=str(KEEPER))["moduleId"]
        answer = host.run(keeper, {})
        self.assertEqual((answer["installed"], answer["hostKeepsItself"]), (False, True), answer)


if __name__ == "__main__":
    unittest.main()
