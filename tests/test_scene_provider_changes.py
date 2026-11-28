"""A scene provider runs inside the cube's paint, and a widget shown, hidden,
moved, resized, restyled or raised there by the provider is repainted in a
separate pass of the window. The scene counts each such change by the
provider's owner and by the change, and keeps the last providerChangeRecords
(16) of them (sceneDepth.providerWidgetChanges, include/demo/scene.h). This
test reads that record through tests/scene_provider_probe.cpp on a private
host; the probe's provider moves a label of the probe's own on each recorded
frame."""

from __future__ import annotations

import sys
import tempfile
import time
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_patch_any_function as fixture  # noqa: E402
from test_patch_any_function import BUILD, Host  # noqa: E402

PROBE = BUILD / "test_scene_provider_probe.so"


def setUpModule() -> None:
    fixture.setUpModule()


def tearDownModule() -> None:
    fixture.tearDownModule()


@unittest.skipUnless(fixture.CAN_DRAW, "this machine does not provide a display")
class SceneProviderChanges(unittest.TestCase):
    def setUp(self) -> None:
        if not PROBE.exists():
            raise AssertionError(f"this build did not produce {PROBE}")
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.host = Host(Path(directory.name))
        self.addCleanup(self.host.close)
        self.module = self.host.ok("snippet.load", path=str(PROBE))["moduleId"]

    def ran(self, request: dict) -> dict:
        started = self.host.ok("snippet.run", moduleId=self.module, executor="gui", request=request)
        data = self.host.client.wait_for_operation(started["operationId"], timeout=20)["data"]
        self.assertEqual(data.get("outcome"), "completed", data)
        return data["result"]

    def test_a_widget_a_provider_moves_is_counted_by_owner_and_change(self) -> None:
        self.assertTrue(self.ran({"action": "start"})["started"])
        deadline = time.monotonic() + 10
        record = {}
        while time.monotonic() < deadline:
            record = self.ran({})["scene"]["providerWidgetChanges"]
            if record["count"] >= 3:
                break
            time.sleep(.1)
        self.assertGreaterEqual(record["count"], 3, f"the scene did not count the provider's moves: {record}")
        self.assertIn("sceneProviderProbe", record["owners"], record)
        self.assertTrue(any(change.startswith("move: sceneProviderProbeLabel") for change in record["changes"]), record)
        self.assertEqual(record["records"], 16)
        self.assertLessEqual(len(record["last"]), record["records"])
        self.assertEqual(record["last"][-1]["owner"], "sceneProviderProbe", record)


if __name__ == "__main__":
    unittest.main()
