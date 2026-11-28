"""These tests run the window capture module
(src/agent/modules/window_capture.cpp) on a private host.

The module captures the host's window to a file and as bytes, keeps its
installed record in the stash, and lists the windows available for capture when
a request asks for one that is not there. The host keeps the module out of a
paint, and the module does not leave the context of the window's OpenGL widget
current after the capture.
"""

from __future__ import annotations

import base64
import os
import struct
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

from agentctl import AgentClient, ProtocolError  # noqa: E402
from private_display import OwnDisplay, can_draw, child_environment, host_for_tests  # noqa: E402

from compile_snippet import preset_tree  # noqa: E402
BUILD = Path(os.environ.get("RUNTIME_AGENT_TEST_BUILD_DIR", preset_tree(ROOT)))
BINARY = BUILD / "qt_runtime_cube"
MODULE = BUILD / "agent_snippet_window_capture.so"
# The drawing probe module reads which OpenGL context is current
# (tests/drawing_probe_module.cpp).
PROBE = BUILD / "test_drawing_probe.so"


def png_size(data: bytes) -> tuple[int, int]:
    """Return the width and height from a PNG's header."""
    if data[:8] != b"\x89PNG\r\n\x1a\n" or data[12:16] != b"IHDR":
        raise AssertionError("not a PNG")
    return struct.unpack(">II", data[16:24])


class WindowCapture(unittest.TestCase):
    display = OwnDisplay()

    @classmethod
    def setUpClass(cls) -> None:
        if not can_draw():
            raise unittest.SkipTest("a private display is required")
        for path in (BINARY, MODULE):
            if not path.exists():
                raise AssertionError(f"build it first: {path}")
        if cls.display.start() is None:
            raise unittest.SkipTest("no display of our own could be started")
        cls.addClassCleanup(cls.display.stop)

    def setUp(self) -> None:
        folder = tempfile.TemporaryDirectory(prefix="qtra-window-capture-")
        self.addCleanup(folder.cleanup)
        self.folder = Path(folder.name)
        # The environment fills freed memory with a pattern, so a release that
        # touches its freed memory fails here.
        environment = child_environment(self.display)
        self.process = subprocess.Popen([str(host_for_tests(BINARY)), "--agent-socket", str(self.folder / "agent.sock")],
                                        env=environment, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.addCleanup(self.stop)
        self.client = self.connect()
        self.module = self.client.request("snippet.load", {"path": str(MODULE)})["moduleId"]

    def connect(self) -> AgentClient:
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:
            self.assertIsNone(self.process.poll(), "the host exited before it accepted a connection")
            client = AgentClient(str(self.folder / "agent.sock"), timeout=20)
            try:
                client.connect()
            except OSError:
                client.close()
                time.sleep(.05)
                continue
            self.addCleanup(client.close)
            return client
        self.fail("the host never accepted a connection")

    def stop(self) -> None:
        if self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(10)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait(10)

    def run_module(self, request: dict, executor: str = "gui") -> dict:
        operation = self.client.request("snippet.run", {"moduleId": self.module, "executor": executor, "request": request})
        return self.client.wait_for_operation(operation["operationId"], timeout=20)["data"]

    def installed(self) -> bool:
        return any(entry.get("key") == "window capture/installed" for entry in self.client.request("stash.list", {}).get("entries", []))

    def test_captures_the_window_to_a_file_and_as_bytes(self) -> None:
        listed = next(m for m in self.client.request("module.list", {}) if str(m["id"]) == str(self.module))
        self.assertEqual((listed["name"], listed["declaredExecutor"]), ("window capture", "gui"), listed)
        self.assertFalse(self.installed())

        target = self.folder / "window.png"
        captured = self.run_module({"path": str(target)})
        self.assertEqual(captured["outcome"], "completed", captured)
        reply = captured["result"]
        self.assertEqual(reply["path"], str(target))
        self.assertEqual(png_size(target.read_bytes()), tuple(reply["pixels"]))
        self.assertEqual(reply["pixels"], [round(side * reply["devicePixelRatio"]) for side in reply["size"]])
        self.assertTrue(self.installed())

        # The test captures the same window by its name, as bytes.
        named = self.run_module({"window": reply["window"], "bytes": True})
        self.assertEqual(named["outcome"], "completed", named)
        self.assertEqual(png_size(base64.b64decode(named["result"]["png"])), tuple(reply["pixels"]))

        # A request for a window that is not there fails, and the error lists
        # the windows that are there.
        missing = self.run_module({"window": "noSuchWindow", "bytes": True})
        self.assertEqual(missing["outcome"], "failed", missing)
        self.assertIn('no top-level window named "noSuchWindow"', str(missing))
        self.assertIn(reply["window"], str(missing))
        # A request that gives neither a path for the image nor "bytes" fails
        # too.
        self.assertEqual(self.run_module({})["outcome"], "failed")

        # Releasing the module removes its installed record from the stash.
        operation = self.client.request("snippet.release", {"moduleId": self.module, "executor": "gui"})
        self.assertEqual(self.client.wait_for_operation(operation["operationId"], timeout=20)["data"]["outcome"], "completed")
        self.assertFalse(self.installed())
        self.assertIsNone(self.process.poll(), "the host exited")

    def test_the_host_keeps_a_capture_out_of_the_paint(self) -> None:
        # The render executor runs a call inside the cube's paintGL(), and a
        # capture there would draw the widget again. The module declares gui,
        # so the host refuses a run under render before the module runs.
        with self.assertRaises(ProtocolError) as refused:
            self.run_module({"bytes": True}, executor="render")
        self.assertEqual(refused.exception.code, "wrong_executor")
        self.assertFalse(self.installed())
        self.assertEqual(self.run_module({"bytes": True})["outcome"], "completed")

    def test_a_capture_does_not_leave_the_opengl_widgets_context_current(self) -> None:
        # QWidget::grab() draws the window's OpenGL widget through its
        # grabFramebuffer(), and grabFramebuffer() returns with that widget's
        # context current. The capture puts back the context that was current
        # before it, here the context of the probe's own widget. A paint of the
        # window between the capture and the reading makes the window's own
        # context current instead of the widget's. In both cases the OpenGL
        # widget's context is not current, and the test asserts that.
        probe = self.client.request("snippet.load", {"path": str(PROBE)})["moduleId"]

        def read(request: dict) -> dict:
            operation = self.client.request("snippet.run", {"moduleId": probe, "executor": "gui", "request": request})
            data = self.client.wait_for_operation(operation["operationId"], timeout=20)["data"]
            self.assertEqual(data["outcome"], "completed", data)
            return data["result"]

        earlier = read({"action": "forceFrame"})["after"]["current"]
        self.assertIsNotNone(earlier)
        captured = self.run_module({"bytes": True})
        self.assertEqual(captured["outcome"], "completed", captured)
        after = read({})
        widgets = [w for w in after["openglWidgets"] if w["name"] != "drawingProbeWidget"]
        self.assertTrue(widgets, "the window has an OpenGL widget for the capture to draw")
        for widget in widgets:
            self.assertFalse(widget["contextCurrent"], after)


if __name__ == "__main__":
    unittest.main()
