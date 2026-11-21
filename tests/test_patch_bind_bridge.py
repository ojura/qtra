"""The general patch_bind delivered into a host built before it, without a restart.

A host built before PatchService answers patch_bind through its cube adapter,
which refuses every target but the step function. agent_patch_bind_bridge.so
redirects that adapter's bind and release to the general path compiled into
the bridge (src/agent/patch_bind_bridge.cpp). This drives such a host, named by
RUNTIME_AGENT_UNMODIFIED_HOST, and is skipped when none is named:

  1. the tracer's patch_bind of an agent function is refused, as the old host
     refuses it;
  2. the bridge loads and redirects the host's bind and release;
  3. the same patch_bind succeeds, the printf appears, patch_unbind removes it;
  4. the host's own path for the step function still answers;
  5. releasing the bridge restores the host's refusal.

The tracer is stamped with the old host's build id, because that host refuses a
module stamped with any other.
"""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_patch_any_function as fixture  # noqa: E402
from test_patch_any_function import BUILD, ROOT, Host  # noqa: E402

UNMODIFIED = os.environ.get("RUNTIME_AGENT_UNMODIFIED_HOST")
# A bridge of an earlier generation, installed first in the successor test.
PREDECESSOR = os.environ.get("RUNTIME_AGENT_PREDECESSOR_BRIDGE")
BRIDGE = BUILD / "agent_patch_bind_bridge.so"
WOBBLE = BUILD / "cube_patch_wobble.so"


def setUpModule() -> None:
    if not UNMODIFIED:
        raise unittest.SkipTest("RUNTIME_AGENT_UNMODIFIED_HOST names no host built before "
                                "the general patch_bind")
    fixture.setUpModule()


def tearDownModule() -> None:
    if UNMODIFIED:
        fixture.tearDownModule()


@unittest.skipUnless(fixture.CAN_DRAW, "no display can be had on this machine")
class BridgeIntoAnOlderHost(unittest.TestCase):
    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.directory = Path(directory.name)
        tracer = self.directory / "tracer-for-this-host.so"
        subprocess.run(
            [sys.executable, str(ROOT / "tools" / "agentctl.py"), "--compact", "compile",
             str(ROOT / "tests" / "patch_tracer_module.cpp"),
             "--compile-db", str(BUILD / "compile_commands.json"),
             "--context", "test_patch_tracer.dir/tests/patch_tracer_module.cpp.o",
             "--output", str(tracer), "--host-binary", UNMODIFIED],
            check=True, stdout=subprocess.DEVNULL)
        self.copy_of_tracer = self.directory / "another-module-for-this-host.so"
        self.copy_of_tracer.write_bytes(tracer.read_bytes())
        self.host = Host(self.directory, Path(UNMODIFIED))
        self.addCleanup(self.host.close)
        self.tracer = self.host.ok("snippet.load", path=str(tracer))["moduleId"]

    def bind(self) -> dict:
        return self.host.run(self.tracer, {"action": "bind", "oneByOne": True,
                                           "acceptIncomplete": True})

    def activate_step_patch(self) -> dict:
        """The host's own path for its one target, as a reply to compare."""
        wobble = self.host.ok("patch.load", path=str(WOBBLE))["moduleId"]
        reply = self.host.client.exchange("patch.activate",
                                          {"moduleId": wobble, "acceptIncompleteCoverage": True})
        if reply.get("ok"):
            self.host.ok("patch.rollback")
            return {"ok": True}
        return {"ok": False, "error": reply["error"]["message"]}

    def test_the_bridge_makes_any_function_a_target(self) -> None:
        own_path_before = self.activate_step_patch()
        refused = self.bind()
        self.assertEqual(refused["code"], -1, refused)
        self.assertIn("one target so far",
                      self.host.ok("event.history", prefixes=["patch.bindRefused"])[-1]
                      ["data"]["error"])

        bridge = self.host.ok("snippet.load", path=str(BRIDGE))["moduleId"]
        installed = self.host.run(bridge, {})
        self.assertTrue(installed["redirected"], installed)
        for entry in installed["entries"]:
            self.assertEqual(entry["installedUnder"]["provider"], "spin-and-drain", entry)

        bound = self.bind()
        self.assertEqual(bound["code"], 0, bound)
        self.host.run(self.tracer, {"action": "status"})
        # Any module this host accepts gets numbered; a copy of the tracer is one.
        self.host.ok("snippet.load", path=str(self.copy_of_tracer))
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline and len(self.host.traced_lines()) < 2:
            time.sleep(0.05)
        lines = self.host.traced_lines()
        self.assertTrue(any("parseUnsignedInteger" in line for line in lines), lines)
        self.assertTrue(any("nextId" in line for line in lines), lines)

        released = self.host.run(self.tracer, {"action": "unbind", "oneByOne": True})
        self.assertEqual(released["code"], 0, released)
        count = len(self.host.traced_lines())
        self.host.run(self.tracer, {"action": "status"})
        time.sleep(0.3)
        self.assertEqual(len(self.host.traced_lines()), count)

        # The host's own target still goes through the host's own path, which
        # answers as it did before the bridge.
        self.assertEqual(self.activate_step_patch(), own_path_before)

        self.host.ok("snippet.release", moduleId=bridge, executor="gui", request={})
        time.sleep(0.5)
        again = self.bind()
        self.assertEqual(again["code"], -1, again)

    @unittest.skipUnless(PREDECESSOR, "RUNTIME_AGENT_PREDECESSOR_BRIDGE names no earlier bridge")
    def test_a_successor_takes_over_from_an_installed_bridge(self) -> None:
        earlier = self.host.ok("snippet.load", path=PREDECESSOR)["moduleId"]
        self.assertTrue(self.host.run(earlier, {})["redirected"])
        before = self.bind()
        self.assertEqual(before["code"], 0, before)
        self.assertLess(int(before["bindingIds"][0]), 2 << 48)

        successor = self.host.ok("snippet.load", path=str(BRIDGE))["moduleId"]
        installed = self.host.run(successor, {})
        self.assertTrue(installed["tookOverBind"] and installed["tookOverRelease"], installed)
        self.assertTrue(installed["stillSelected"])

        # A binding made through the earlier bridge is released through it.
        released = self.host.run(self.tracer, {"action": "unbind", "oneByOne": True})
        self.assertEqual(released["code"], 0, released)
        # Entries the earlier bridge redirected stay its own.
        again = self.bind()
        self.assertEqual(again["code"], 0, again)
        self.assertLess(int(again["bindingIds"][0]), 2 << 48)
        self.assertEqual(self.host.run(self.tracer, {"action": "unbind", "oneByOne": True})["code"], 0)

        # A function nobody redirected yet goes to the successor.
        logged = self.host.run(self.tracer, {"action": "bindLog"})
        self.assertEqual(logged["code"], 0, logged)
        self.assertGreaterEqual(int(logged["logBinding"]), 2 << 48)
        counted = self.host.run(self.tracer, {"action": "log"})["logCalls"]
        self.assertGreater(counted, 0)

        # The operator releases it without the tracer's help.
        let_go = self.host.run(successor, {"action": "release",
                                           "bindingIds": [logged["logBinding"]],
                                           "removeGateways": True})
        self.assertEqual(let_go["released"], [logged["logBinding"]])
        self.assertEqual(self.host.run(self.tracer, {"action": "log"})["logCalls"], counted)

        # The module check, when the bridge was built with this host's record.
        if installed.get("moduleCheck"):
            checked = self.directory / "checked-copy.so"
            checked.write_bytes(self.copy_of_tracer.read_bytes())
            self.host.ok("snippet.load", path=str(checked))
            self.assertGreaterEqual(
                self.host.run(successor, {"action": "status"})["admittedByInterface"], 1)

        # Releasing the successor hands the redirects back to the earlier bridge.
        self.host.ok("snippet.release", moduleId=successor, executor="gui", request={})
        time.sleep(0.5)
        third = self.bind()
        self.assertEqual(third["code"], 0, third)
        self.assertEqual(self.host.run(self.tracer, {"action": "unbind", "oneByOne": True})["code"], 0)


if __name__ == "__main__":
    unittest.main()
