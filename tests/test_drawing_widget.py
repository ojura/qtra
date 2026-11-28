"""These tests check that qtra::drawingWidget() (include/agent/painting.h)
bases its answer on Qt's own marks of a drawing in progress. They read it
through tests/drawing_probe_module.cpp on a private host. drawingWidget()
returns null on the GUI thread outside any drawing, the host's OpenGL widget
inside its paint, and the widget inside a frame forced through
grabFramebuffer() outside any paint event. It returns null again once that
frame has returned, although the widget's context is still current with its
framebuffer bound, and it returns the widget while a QPainter is open on it
outside paintGL(). The probe's remedy, releaseCurrentContext, releases a
context left current outside a drawing and refuses inside a drawing.

A rule that reads the current context and the bound framebuffer fails the
assertion after the forced frame, because such a rule returns the widget for
every later call on the GUI thread.

qtra::CurrentContextScope (include/agent/current_context.h), made around a
forced draw, puts back the context that was current before the draw. When the
thread did not have a current context before, the scope releases the context
that is current when it ends. A scope made inside paintGL() leaves the widget's
context current."""

from __future__ import annotations

import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_patch_any_function as fixture  # noqa: E402
from test_patch_any_function import BUILD, Host  # noqa: E402

PROBE = BUILD / "test_drawing_probe.so"
# The object name of the probe's own OpenGL widget. Only the probe's test
# requests draw that widget.
PROBE_WIDGET = "drawingProbeWidget"


def setUpModule() -> None:
    fixture.setUpModule()


def tearDownModule() -> None:
    fixture.tearDownModule()


def widget(reading: dict, name: str) -> dict:
    return next(w for w in reading["openglWidgets"] if w["name"] == name)


def host_widgets(reading: dict) -> list[dict]:
    """Return the host's own OpenGL widgets from a reading, without the probe's
    widget."""
    return [w for w in reading["openglWidgets"] if w["name"] != PROBE_WIDGET]


@unittest.skipUnless(fixture.CAN_DRAW, "this machine does not provide a display")
class DrawingWidget(unittest.TestCase):
    def setUp(self) -> None:
        if not PROBE.exists():
            raise AssertionError(f"this build did not produce {PROBE}")
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.host = Host(Path(directory.name))
        self.addCleanup(self.host.close)
        self.module = self.host.ok("snippet.load", path=str(PROBE))["moduleId"]
        # The tests read which context is current on the GUI thread across
        # requests, and every paint of the host's window makes the window's
        # own context current, so the window is hidden unless a test shows it.
        self.ran({"action": "window", "shown": False})

    def finished(self, request: dict, executor: str = "gui") -> dict:
        started = self.host.ok("snippet.run", moduleId=self.module, executor=executor, request=request)
        return self.host.client.wait_for_operation(started["operationId"], timeout=20)["data"]

    def ran(self, request: dict, executor: str = "gui") -> dict:
        data = self.finished(request, executor)
        self.assertEqual(data.get("outcome"), "completed", data)
        return data["result"]

    def test_null_on_the_gui_thread_outside_any_drawing(self) -> None:
        reading = self.ran({"action": "status"})
        self.assertTrue(reading["guiThread"], reading)
        self.assertIsNone(reading["drawingWidget"], reading)
        self.assertTrue(host_widgets(reading), "the host has an OpenGL widget to read")
        for entry in reading["openglWidgets"]:
            self.assertFalse(entry["paintingActive"], entry)

    def test_the_host_names_the_executor_an_invocation_runs_under(self) -> None:
        """The host reports the executor of each invocation
        (invocation_executor), and a module that must refuse one executor reads
        that report."""
        self.assertEqual(self.ran({"action": "status"})["invocationExecutor"], "gui")
        self.ran({"action": "window", "shown": True})
        self.assertEqual(self.ran({"action": "status"}, executor="render")["invocationExecutor"],
                         "render")

    def test_the_hosts_widget_inside_its_paint(self) -> None:
        self.ran({"action": "window", "shown": True})
        reading = self.ran({"action": "status"}, executor="render")
        drawing = [w for w in host_widgets(reading) if w["paintingActive"]]
        self.assertEqual(len(drawing), 1, reading)
        self.assertEqual(reading["drawingWidget"], drawing[0]["name"], reading)
        self.assertTrue(drawing[0]["contextCurrent"], reading)

    def test_inside_a_forced_frame_and_null_after_it_with_its_context_left_current(self) -> None:
        frame = self.ran({"action": "forceFrame"})
        self.assertTrue(frame["drawn"], frame)
        self.assertIsNone(frame["before"]["drawingWidget"], frame["before"])

        inside = frame["inside"]
        own = widget(inside, PROBE_WIDGET)
        self.assertEqual(inside["drawingWidget"], PROBE_WIDGET, inside)
        # A paint event is not in progress, so Qt's mark of the OpenGL painting
        # gives the answer.
        self.assertFalse(own["inPaintEvent"], own)
        self.assertTrue(own["paintingActive"], own)
        self.assertEqual(own["contextDefaultFramebuffer"], own["framebuffer"], own)

        after = frame["after"]
        own = widget(after, PROBE_WIDGET)
        self.assertIsNone(after["drawingWidget"], after)
        self.assertFalse(own["paintingActive"], own)
        # grabFramebuffer() returned with the widget's context current and its
        # framebuffer bound, and drawingWidget() does not take that state for a
        # drawing.
        self.assertTrue(own["contextCurrent"], own)
        self.assertEqual(after["current"]["context"], own["context"], after)
        self.assertEqual(after["current"]["drawFramebuffer"], own["framebuffer"], after)

        # A later call on the GUI thread finds the same state and gets the same
        # answer.
        later = self.ran({"action": "status"})
        self.assertIsNone(later["drawingWidget"], later)

    def test_while_a_painter_is_open_on_the_widget_outside_paint_gl(self) -> None:
        painted = self.ran({"action": "painter"})
        self.assertEqual(painted["open"]["drawingWidget"], PROBE_WIDGET, painted["open"])
        self.assertFalse(widget(painted["open"], PROBE_WIDGET)["inPaintEvent"], painted["open"])
        self.assertIsNone(painted["ended"]["drawingWidget"], painted["ended"])

    def test_the_remedy_releases_a_context_left_current_and_refuses_inside_a_drawing(self) -> None:
        frame = self.ran({"action": "forceFrame"})
        left = frame["after"]["current"]
        self.assertIsNotNone(left, frame)

        released = self.ran({"action": "releaseCurrentContext"})
        self.assertTrue(released["released"], released)
        self.assertEqual(released["before"]["context"], left["context"], released)
        self.assertIsNone(released["after"], released)
        self.assertIsNone(self.ran({"action": "status"})["current"])

        self.ran({"action": "window", "shown": True})
        refused = self.finished({"action": "releaseCurrentContext"}, executor="render")
        self.assertEqual(refused["outcome"], "failed", refused)
        self.assertIn("is drawing, and the probe did not change its state", str(refused))

    def test_the_scope_puts_back_the_context_current_before(self) -> None:
        # Drawing the host's own widget outside its paint without a scope
        # leaves that widget's context current, so the test starts from a known
        # current context that is not the probe's.
        application = host_widgets(self.ran({}))[0]["name"]
        left = self.ran({"action": "forceFrame", "widget": application})["after"]
        self.assertTrue(widget(left, application)["contextCurrent"], left)
        earlier = left["current"]

        frame = self.ran({"action": "forceFrame", "keepContext": True})
        self.assertEqual(frame["inside"]["drawingWidget"], PROBE_WIDGET, frame["inside"])
        after = frame["after"]["current"]
        self.assertIsNotNone(after, frame)
        self.assertEqual((after["context"], after["surface"]), (earlier["context"], earlier["surface"]), frame)
        self.assertFalse(widget(frame["after"], PROBE_WIDGET)["contextCurrent"], frame["after"])

    def test_with_no_context_current_before_the_scope_leaves_none(self) -> None:
        self.ran({"action": "releaseCurrentContext"})
        self.assertIsNone(self.ran({})["current"])
        frame = self.ran({"action": "forceFrame", "keepContext": True})
        self.assertEqual(frame["inside"]["drawingWidget"], PROBE_WIDGET, frame["inside"])
        self.assertIsNone(frame["after"]["current"], frame["after"])

    def test_a_scope_made_inside_paint_gl_leaves_the_widgets_context_current(self) -> None:
        # A forced draw can happen inside a paint, for example in a nested
        # event loop run by a callback inside paintGL(). grabFramebuffer() then
        # skips the render, and the scope must not take the context away from
        # the paint.
        frame = self.ran({"action": "forceFrame", "nested": True})
        nested = frame["insideAfterNested"]
        own = widget(nested, PROBE_WIDGET)
        self.assertTrue(own["contextCurrent"], nested)
        self.assertEqual(nested["drawingWidget"], PROBE_WIDGET, nested)
        self.assertEqual(nested["current"]["context"], frame["inside"]["current"]["context"], frame)

    def test_reads_under_either_executor_and_refuses_an_unknown_action(self) -> None:
        listed = next(m for m in self.host.ok("module.list") if str(m["id"]) == self.module)
        self.assertIsNone(listed.get("declaredExecutor"), listed)
        self.assertEqual(self.ran({"action": "status"}, executor="render")["invocationExecutor"], "render")
        self.assertTrue(self.ran({})["guiThread"])
        unknown = self.finished({"action": "draw"})
        self.assertEqual(unknown["outcome"], "failed", unknown)
        self.assertIn("releaseCurrentContext", str(unknown))

    def test_release_deletes_its_own_widget(self) -> None:
        self.ran({"action": "forceFrame"})
        self.assertIn(PROBE_WIDGET, [w["name"] for w in self.ran({})["openglWidgets"]])
        started = self.host.ok("snippet.release", moduleId=self.module, executor="gui")
        released = self.host.client.wait_for_operation(started["operationId"], timeout=20)["data"]
        self.assertEqual(released["outcome"], "completed", released)
        self.assertNotIn(PROBE_WIDGET, [w["name"] for w in self.ran({})["openglWidgets"]])
        self.assertIsNone(self.host.process.poll(), "the host exited")


if __name__ == "__main__":
    unittest.main()
