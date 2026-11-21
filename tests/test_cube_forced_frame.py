"""The cube draws a frame outside a paint in two places, both through
grabFramebuffer(): the watchdog that drains queued render work when no paint
arrives (CubeWidget::drainRenderQueueIfStalled) and the capture command
(cube.capture, CubeWidget::captureFramebuffer). grabFramebuffer() returns with
the cube's context current and its framebuffer bound; both put back the context
that was current before (qtra::CurrentContextScope,
include/agent/current_context.h), read here through
tests/drawing_probe_module.cpp on a private host.

The cube's window is hidden in both tests, so no paint makes another context
current between the readings and the render run goes through the watchdog. The
context current before is the probe's own widget's, which its forced frame
leaves current.

A cube built before the scope (the 1b010c0c host, RUNTIME_AGENT_UNMODIFIED_HOST)
leaves its own context current instead; snippets/cube_forced_frame_context.cpp
puts the earlier one back there by binding a replacement of each of the two
functions through the patch-service module. OlderCubeThroughTheModule checks
that with the same readings."""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_patch_any_function as fixture  # noqa: E402
from test_patch_any_function import BUILD, ROOT, Host  # noqa: E402

PROBE = BUILD / "test_drawing_probe.so"
CUBE = "cubeView"
UNMODIFIED = os.environ.get("RUNTIME_AGENT_UNMODIFIED_HOST")
BRIDGE = BUILD / "agent_patch_bind_bridge.so"


def setUpModule() -> None:
    fixture.setUpModule()


def tearDownModule() -> None:
    fixture.tearDownModule()


def widget(reading: dict, name: str) -> dict:
    return next(w for w in reading["openglWidgets"] if w["name"] == name)


@unittest.skipUnless(fixture.CAN_DRAW, "no display can be had on this machine")
class CubeForcedFrame(unittest.TestCase):
    def setUp(self) -> None:
        if not PROBE.exists():
            raise AssertionError(f"this build did not produce {PROBE}")
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.folder = Path(directory.name)
        self.host = Host(self.folder)
        self.addCleanup(self.host.close)
        self.module = self.host.ok("snippet.load", path=str(PROBE))["moduleId"]
        self.assertEqual(self.ran({"action": "window", "shown": False})["shown"], False)
        # The context current before each draw of the cube: the probe's own
        # widget's, left current by its forced frame.
        self.earlier = self.ran({"action": "forceFrame"})["after"]["current"]
        self.assertIsNotNone(self.earlier)

    def ran(self, request: dict, executor: str = "gui") -> dict:
        started = self.host.ok("snippet.run", moduleId=self.module, executor=executor, request=request)
        data = self.host.client.wait_for_operation(started["operationId"], timeout=20)["data"]
        self.assertEqual(data.get("outcome"), "completed", data)
        return data["result"]

    def assert_earlier_context_current(self, reading: dict) -> None:
        current = reading["current"]
        self.assertIsNotNone(current, reading)
        self.assertEqual((current["context"], current["surface"]), (self.earlier["context"], self.earlier["surface"]), reading)
        self.assertFalse(widget(reading, CUBE)["contextCurrent"], reading)

    def test_the_capture_command_puts_back_the_context_current_before(self) -> None:
        captured = self.host.ok("cube.capture", path=str(self.folder / "capture.png"))
        self.assertGreater(captured["bytes"], 0, captured)
        self.assert_earlier_context_current(self.ran({}))

    def test_render_work_drained_by_the_watchdog_puts_back_the_context_current_before(self) -> None:
        inside = self.ran({}, executor="render")
        self.assertEqual(inside["drawingWidget"], CUBE, inside)
        self.assertFalse(widget(inside, CUBE)["inPaintEvent"], "the window is hidden, so the watchdog forced the frame")
        self.assert_earlier_context_current(self.ran({}))
        self.assertIsNone(self.ran({})["drawingWidget"])


@unittest.skipUnless(fixture.CAN_DRAW and UNMODIFIED,
                     "needs a display and RUNTIME_AGENT_UNMODIFIED_HOST, a host built before the scope")
class OlderCubeThroughTheModule(unittest.TestCase):
    """The 1b010c0c cube leaves its context current after grabFramebuffer();
    the module's replacements put the earlier context back, and its status
    counts what they saw."""

    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.folder = Path(directory.name)
        probe = self.built(ROOT / "tests" / "drawing_probe_module.cpp", "probe.so")
        module = self.built(ROOT / "snippets" / "cube_forced_frame_context.cpp", "context.so")
        self.host = Host(self.folder, Path(UNMODIFIED))
        self.addCleanup(self.host.close)
        # Both load through the older host's own stamp check, before the
        # patch-service module's check is installed.
        self.probe = self.host.ok("snippet.load", path=str(probe))["moduleId"]
        self.module = self.host.ok("snippet.load", path=str(module))["moduleId"]
        bridge = self.host.ok("snippet.load", path=str(BRIDGE))["moduleId"]
        self.assertTrue(self.host.run(bridge, {})["redirected"])
        self.assertEqual(self.ran({"action": "window", "shown": False})["shown"], False)
        self.earlier = self.ran({"action": "forceFrame"})["after"]["current"]
        self.assertIsNotNone(self.earlier)

    def built(self, source: Path, name: str) -> Path:
        output = self.folder / name
        subprocess.run([sys.executable, str(ROOT / "tools" / "agentctl.py"), "--compact", "compile", str(source),
                        "--build-dir", str(BUILD), "--output", str(output), "--host-binary", UNMODIFIED],
                       check=True, stdout=subprocess.DEVNULL)
        return output

    def ran(self, request: dict, executor: str = "gui") -> dict:
        started = self.host.ok("snippet.run", moduleId=self.probe, executor=executor, request=request)
        data = self.host.client.wait_for_operation(started["operationId"], timeout=20)["data"]
        self.assertEqual(data.get("outcome"), "completed", data)
        return data["result"]

    def capture(self) -> None:
        captured = self.host.ok("cube.capture", path=str(self.folder / "capture.png"))
        self.assertGreater(captured["bytes"], 0, captured)

    def test_without_the_module_the_older_cube_leaves_its_context_current(self) -> None:
        self.capture()
        self.assertTrue(widget(self.ran({}), CUBE)["contextCurrent"])

    def test_the_module_refuses_without_the_operators_acceptance_where_no_coverage_was_recorded(self) -> None:
        started = self.host.ok("snippet.run", moduleId=self.module, executor="gui", request={})
        data = self.host.client.wait_for_operation(started["operationId"], timeout=20)["data"]
        self.assertNotEqual(data.get("outcome"), "completed", data)
        self.assertIn("acceptIncompleteCoverage", str(data))
        self.assertFalse(self.host.run(self.module, {"action": "status"})["installed"])

    def test_with_the_module_the_capture_and_the_watchdog_put_back_the_earlier_context(self) -> None:
        described = self.host.run(self.module, {"describe": True})
        self.assertEqual((described["executor"], described["installed"]), ("gui", False), described)
        installed = self.host.run(self.module, {"acceptIncompleteCoverage": True})
        self.assertTrue(installed["installed"], installed)

        self.capture()
        reading = self.ran({})
        self.assertEqual((reading["current"]["context"], reading["current"]["surface"]),
                         (self.earlier["context"], self.earlier["surface"]), reading)
        self.assertFalse(widget(reading, CUBE)["contextCurrent"], reading)
        capture = self.host.run(self.module, {"action": "status"})["capture"]
        self.assertEqual((capture["calls"], capture["leftAnotherContext"], capture["putBack"]), (1, 1, 1), capture)
        self.assertEqual(capture["last"], {"before": "other", "afterOriginal": "cube", "afterScope": "other"})

        inside = self.ran({}, executor="render")
        self.assertEqual(inside["drawingWidget"], CUBE, inside)
        self.assertFalse(widget(self.ran({}), CUBE)["contextCurrent"])
        drain = self.host.run(self.module, {"action": "status"})["drain"]
        self.assertGreaterEqual(drain["putBack"], 1, drain)

    def test_releasing_the_module_gives_back_the_cubes_own_behaviour(self) -> None:
        self.host.run(self.module, {"acceptIncompleteCoverage": True})
        started = self.host.ok("snippet.release", moduleId=self.module, executor="gui", request={})
        released = self.host.client.wait_for_operation(started["operationId"], timeout=20)["data"]
        self.assertEqual(released.get("outcome"), "completed", released)
        self.assertFalse(released["result"]["installed"], released)
        self.capture()
        self.assertTrue(widget(self.ran({}), CUBE)["contextCurrent"])


if __name__ == "__main__":
    unittest.main()
