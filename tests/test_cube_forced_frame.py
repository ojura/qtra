"""The cube draws a frame outside a paint in two places, both through
grabFramebuffer(): the watchdog that drains queued render work when a paint
does not arrive (CubeWidget::drainRenderQueueIfStalled), and the capture
command (cube.capture, CubeWidget::captureFramebuffer). grabFramebuffer()
returns with the cube's context current and its framebuffer bound, and both
places put back the context that was current before (qtra::CurrentContextScope,
include/agent/current_context.h). These tests read the current context through
tests/drawing_probe_module.cpp on a private host.

The cube's window is hidden in both tests, so a paint does not make another
context current between the readings, and the render run goes through the
watchdog. Before each draw of the cube, the context of the probe's own widget
is current, because the probe's forced frame leaves it current."""

from __future__ import annotations

import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_patch_any_function as fixture  # noqa: E402
from test_patch_any_function import BUILD, Host  # noqa: E402

PROBE = BUILD / "test_drawing_probe.so"
CUBE = "cubeView"


def setUpModule() -> None:
    fixture.setUpModule()


def tearDownModule() -> None:
    fixture.tearDownModule()


def widget(reading: dict, name: str) -> dict:
    return next(w for w in reading["openglWidgets"] if w["name"] == name)


@unittest.skipUnless(fixture.CAN_DRAW, "this machine does not provide a display")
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
        # The probe's forced frame leaves the context of the probe's own widget
        # current, and that context is current before each draw of the cube.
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


if __name__ == "__main__":
    unittest.main()
