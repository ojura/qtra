"""These tests replace the step function over the socket, on a real build.

They check that patch.load, patch.activate, patch.status and patch.rollback
reach the patching code, that a build containing its own manifest admits the
write, and that the window and the socket give the same answer about the
function reached by the entry.

coverage_admission_selftest checks the admission rule's decision for a given
manifest and the state that holds after a manifest has been read. It writes its
inputs into a temporary directory and needs neither a display nor a build
artifact.

These tests do not edit the build's manifest. They read the manifest written by
the build, so a test process that is killed leaves the manifest as it was.
"""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

# The tests talk to the application through agentctl.py's client, so one
# implementation frames the replies. That client keeps the events that arrive
# during a request and reports a closed socket as an error.
from agentctl import AgentClient, ProtocolError
from private_display import OwnDisplay, can_draw, child_environment, coverage_folder, host_for_tests
from read_build_id import read_build_id

# The build under test. ctest sets RUNTIME_AGENT_TEST_BUILD_DIR to the
# configuration it is running, so release-lto and release-cet run their own
# binaries and not another configuration's. A direct invocation uses
# build/release.
#
# The variable only chooses the binary launched by the test, and the product's
# behavior does not depend on it. The host runs the test process's copy of the
# binary (private_display.host_for_tests), and the copy has its build's
# manifest beside it.
from compile_snippet import preset_tree  # noqa: E402
BUILD = Path(os.environ.get("RUNTIME_AGENT_TEST_BUILD_DIR", preset_tree(ROOT)))
BINARY = BUILD / "qt_runtime_cube"
# The build analyses every function and writes one manifest per build id into a
# folder. CMakeLists.txt states the folder's name once, as
# RUNTIME_AGENT_COVERAGE_FOLDER (private_display.coverage_folder).
MANIFEST = BUILD / (coverage_folder(BUILD) or "") / "last-build-id"
PATCH_MODULE = BUILD / "cube_patch_wobble.so"
BINDER = BUILD / "agent_snippet_bind_probe.so"

# Evaluated at import, before the display exists, so it tells whether a display
# can be started.
CAN_DRAW = can_draw()


def missingArtifacts() -> list[str]:
    """Return the build outputs needed by these tests that are missing.

    This is kept apart from CAN_DRAW because the two cases need opposite
    answers. On a machine without Xvfb these tests do not get a private
    display, so they are skipped. A build that did not produce its own binary
    is broken, and a skip there would report success for a run that did not
    exercise any application, so the tests fail instead.
    """
    return [str(path) for path in (BINARY, MANIFEST, PATCH_MODULE, BINDER)
            if not path.exists()]


def requireArtifacts() -> None:
    """Fail when the build did not produce an output needed by these tests."""
    absent = missingArtifacts()
    if absent:
        raise AssertionError(
            "this build did not produce " + ", ".join(absent)
            + ". These tests run the application, so a build without it is a failure "
              "and not something to skip past")


DISPLAY_FOR_TESTS = OwnDisplay()


def setUpModule() -> None:
    """Start a display of this module's own, or skip.

    Using whatever display is around would put windows on somebody's screen
    just when something has gone wrong.
    """
    if os.environ.get("RUNTIME_AGENT_TEST_DISPLAY") == "host":
        return
    if DISPLAY_FOR_TESTS.start() is None:
        raise unittest.SkipTest(
            "a private display could not be started, and the shell's own display is used "
            "only with RUNTIME_AGENT_TEST_DISPLAY=host"
        )


def tearDownModule() -> None:
    DISPLAY_FOR_TESTS.stop()


class Agent:
    """The demo application, listening on a private socket."""

    def __init__(self, socket_path: Path) -> None:
        self.socket_path = socket_path
        # The demo needs a real display, because the cube is a QOpenGLWidget
        # and Qt's offscreen platform does not support one: the platform
        # reports that, fails to compile the shaders, and the demo exits before
        # the socket is useful.
        #
        # setUpModule has already skipped when the private display could not be
        # started. This raises instead of falling back, so a caller that goes
        # around setUpModule gets an error and not a window on somebody's
        # screen.
        environment = child_environment(DISPLAY_FOR_TESTS)
        self.process = subprocess.Popen(
            [str(host_for_tests(BINARY)), "--agent-socket", str(socket_path)],
            env=environment,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        try:
            self.connection = self._connect()
        except BaseException:
            # The demo is already running. Failing out of the constructor
            # without this call would leave it running, because a stop has not
            # been registered yet.
            self.close()
            raise

    def _connect(self) -> AgentClient:
        # The client connects once, so the test retries: the demo is still
        # starting and has not bound the socket yet, and the caller that
        # launched the demo can give up when the demo exits.
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            if self.process.poll() is not None:
                raise RuntimeError("the demo exited before it accepted a connection")
            client = AgentClient(str(self.socket_path), timeout=20)
            try:
                client.connect()
            # Catching OSError covers both ConnectionError and TimeoutError.
            except OSError:
                client.close()
                time.sleep(0.05)
                continue
            return client
        raise RuntimeError("the demo never accepted a connection")

    def call(self, command: str, **params: object) -> dict:
        """Return the whole reply, for a test that checks the refusal."""
        return self.connection.exchange(command, params)

    def ok(self, command: str, **params: object) -> dict:
        try:
            return self.connection.request(command, params)
        except ProtocolError as refusal:
            raise AssertionError(f"{command} refused: {refusal}") from refusal

    def close(self) -> None:
        """Stop the demo; calling this more than once is safe.

        A polite request alone is not enough, because a demo that hangs would
        stay running, so this terminates the process, waits ten seconds, and
        then kills it.
        """
        connection = getattr(self, "connection", None)
        if connection is not None:
            connection.close()
            self.connection = None
        if self.process is None:
            return
        if self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(10)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait(10)
        self.process = None


@unittest.skipUnless(CAN_DRAW, "this machine does not provide a display")
class PatchActivation(unittest.TestCase):
    def setUp(self) -> None:
        # Printed so a log shows which binary ran. ctest hides the output of a
        # passing test, so it shows under -V or on failure.
        # RUNTIME_AGENT_TEST_BUILD_DIR above makes each configuration run its
        # own binary, and this line only reports it.
        requireArtifacts()
        print(f"running {host_for_tests(BINARY)}, a copy of {BINARY.resolve()}", flush=True)

        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.agent = Agent(Path(directory.name) / "agent.sock")
        self.addCleanup(self.agent.close)

    def test_the_host_reads_its_manifest_from_the_folder_the_build_wrote(self) -> None:
        """The folder's name is stated once, as RUNTIME_AGENT_COVERAGE_FOLDER in
        CMakeLists.txt: the build writes the manifests there and passes the
        name to the runtime. A host built with another folder than the default
        reads its manifest from that folder, beside itself."""
        folder = coverage_folder(BUILD)
        self.assertTrue(folder, "the build's cache does not set RUNTIME_AGENT_COVERAGE_FOLDER")
        path = Path(self.agent.ok("hello")["coverageManifest"])
        self.assertEqual(path.parent.name, folder)
        # The manifest of the build is beside the host's executable, and that
        # executable is a copy of the build's (private_display.host_for_tests).
        self.assertEqual(path.parent.parent.resolve(), host_for_tests(BINARY).parent.resolve())
        self.assertTrue(path.is_file(), f"there is no manifest at {path}")
        self.assertEqual(path.stem, read_build_id(host_for_tests(BINARY)))

    def test_activate_and_roll_back_a_replacement(self) -> None:
        module = self.agent.ok("patch.load", path=str(PATCH_MODULE))["moduleId"]

        before = self.agent.ok("patch.status")
        self.assertEqual(before["entryState"], "pristine")

        self.agent.ok("patch.activate", moduleId=module, acceptIncompleteCoverage=False)

        active = self.agent.ok("patch.status")
        self.assertEqual(active["entryState"], "replacement")
        self.assertEqual(active["mode"], "entry")
        # The write happened for a stated reason, and the reason is reported.
        self.assertTrue(active["quiescedBy"])
        self.assertTrue(active["coverage"]["allow"])

        self.agent.ok("patch.rollback")

        # The gateway stays once installed. Rolling back selects the original
        # function through the gateway with a single store, and does not
        # restore the entry's original bytes.
        after = self.agent.ok("patch.status")
        self.assertEqual(after["entryState"], "original")
        self.assertEqual(after["gatewaySlot"], active["gatewaySlot"])


    def test_status_names_the_module_that_bound_through_the_host(self) -> None:
        """patch.status reports a module's binding made through patch_bind, so
        a snippet that replaces the step function through the host ABI is not
        reported as the built-in one.

        The bind probe binds through the host and does not need anything else,
        so the test also runs on a machine without an audio server, such as a
        container.
        """
        module = self.agent.ok("snippet.load", path=str(BINDER))["moduleId"]
        self.agent.ok("snippet.run", moduleId=module, executor="gui", request={})

        # snippet.run returns an operation id and finishes later.
        for _ in range(100):
            status = self.agent.ok("patch.status")
            if status["entryState"] == "replacement":
                break
            time.sleep(0.05)

        self.assertEqual(status["entryState"], "replacement")
        self.assertEqual(status["mode"], "entry")
        self.assertEqual(status["moduleId"], str(module))



@unittest.skipUnless(CAN_DRAW, "this machine does not provide a display")
class ModalDialogOverTheSocket(unittest.TestCase):
    """A request opens a modal dialog, and its client is gone by the time the
    dialog closes.

    action.trigger on the About action opens a QMessageBox, and the message box
    runs a nested event loop inside the request handler, so the reply waits for
    the dialog. A client that gives up meanwhile disconnects inside that loop,
    and Qt runs the socket's deferred delete there, so a reply sent through a
    raw pointer once the dialog closes would use freed memory and crash the
    application. Other clients that connect while the dialog is open insert
    into the client table, and the outer handler holds an iterator into that
    table.
    """

    def setUp(self) -> None:
        requireArtifacts()
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.socket_path = Path(directory.name) / "agent.sock"
        self.agent = Agent(self.socket_path)
        self.addCleanup(self.agent.close)

    def test_a_client_that_gives_up_on_a_modal_dialog_does_not_crash_the_application(self) -> None:
        impatient = AgentClient(str(self.socket_path), timeout=1.5)
        impatient.connect()
        with self.assertRaises(TimeoutError):
            impatient.request("action.trigger", {"objectName": "actionAbout"})
        impatient.close()

        # Other clients come and go while the dialog's loop runs.
        boxes = []
        for _ in range(12):
            with AgentClient(str(self.socket_path), timeout=10) as other:
                listing = other.request("object.list", {})
                boxes = [entry for entry in listing if entry.get("class") == "QMessageBox"]
        self.assertEqual(len(boxes), 1, "the About box should be open")

        self.agent.ok("object.invoke", id=boxes[0]["id"], method="accept")
        time.sleep(0.5)
        self.assertIsNone(self.agent.process.poll(), "the application exited when the dialog closed")
        self.assertIn("pid", self.agent.ok("hello"))


@unittest.skipUnless(CAN_DRAW, "this machine does not provide a display")
class JackTuning(unittest.TestCase):
    """These tests retune the jack's spring while it runs and check the
    overshoot measured afterwards."""

    def setUp(self) -> None:
        requireArtifacts()
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.agent = Agent(Path(directory.name) / "agent.sock")
        self.addCleanup(self.agent.close)
        self.jack = self.agent.ok("snippet.load", path=str(BUILD / "agent_snippet_jack_in_the_box.so"))["moduleId"]

    def run_jack(self, **request: object) -> dict:
        started = self.agent.ok("snippet.run", moduleId=self.jack, executor="render", request=request)
        return self.agent.connection.wait_for_operation(started["operationId"], timeout=20)["data"]

    def tune(self, **request: object) -> dict:
        finished = self.run_jack(**request)
        self.assertEqual(finished["outcome"], "completed", finished)
        self.passes = finished["result"].get("passes", 0)
        return finished["result"]["tuning"]

    def next_peak(self) -> dict:
        """Return the first swing of the first pass that started after the last
        tune()."""
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            for event in self.agent.ok("event.history", afterSequence="0", prefixes=["jack.peaked"]):
                if event["data"]["pass"] > self.passes:
                    return event["data"]
            time.sleep(0.2)
        self.fail(f"the jack did not report a swing after pass {self.passes} within 20 seconds")

    def pops_reported(self) -> list[int]:
        return [event["data"]["pops"]
                for event in self.agent.ok("event.history", afterSequence="0", prefixes=["jack.popped"])]

    def test_the_reply_describes_the_tuning_as_a_second_order_system(self) -> None:
        default = self.tune()
        self.assertEqual(default["stiffness"], 62.0)
        self.assertEqual(default["damping"], 2.2)
        self.assertAlmostEqual(default["zeta"], 0.14, places=2)
        self.assertAlmostEqual(default["naturalHz"], 1.253, places=3)
        self.assertEqual(default["poles"], [[-1.1, 7.797], [-1.1, -7.797]])
        self.assertAlmostEqual(default["stepOvershootPercent"], 64.2, places=1)

        critical = self.tune(zeta=1.0)
        self.assertEqual(critical["zeta"], 1.0)
        self.assertEqual(critical["stepOvershootPercent"], 0.0)
        self.assertEqual(critical["poles"], [[-7.874, 0.0], [-7.874, 0.0]])

        # The values are held inside the limits that keep the integrator stable
        # at its longest step.
        limited = self.tune(stiffness=1000, damping=99, smoothing=9)
        self.assertEqual((limited["stiffness"], limited["damping"], limited["smoothingSeconds"]), (200.0, 30.0, 2.0))

        refused = self.run_jack(zeta="lots")
        self.assertEqual(refused["outcome"], "failed")
        self.assertEqual(self.tune()["stiffness"], 200.0, "a refused request leaves the tuning as it was")
        self.assertEqual(self.tune(defaultTuning=True), default)

    def test_the_charts_come_and_go_with_the_request_and_the_jack(self) -> None:
        def charted() -> bool:
            return "jackResponseCharts" in {entry.get("objectName") for entry in self.agent.ok("object.list")}

        def eventually(check, what: str) -> None:
            deadline = time.monotonic() + 5
            while time.monotonic() < deadline and not check():
                time.sleep(0.1)
            self.assertTrue(check(), what)

        shown = self.run_jack(chart=True)["result"]
        self.assertTrue(shown["chart"])
        self.assertTrue(charted(), "the charts are over the cube")
        self.assertFalse(self.run_jack(chart=False)["result"]["chart"])
        eventually(lambda: not charted(), "chart false takes them away")

        self.run_jack(chart=True)
        self.assertTrue(charted())
        self.run_jack(restore=True)
        eventually(lambda: not charted(), "taking the jack off takes its charts with it")

    def test_the_measured_first_swing_follows_the_damping(self) -> None:
        # The cube turns faster, so pops come every 2.4 seconds. A faster sweep
        # is still a monotone rise of the target, and the response of this
        # linear system to a monotone rise peaks at most as high as its
        # response to a step, so the bounds below hold at any speed.
        self.agent.ok("object.set", objectName="cubeView", property="angularVelocity", value=150)
        started = time.monotonic()
        self.tune(side="front")
        # The side can already be turning away when the jack goes in, and that
        # cuts the first pass short. Every pass that starts later is whole,
        # because a pass starts as the side comes into view.
        self.next_peak()
        self.tune()
        default = self.next_peak()
        # A step through the 0.18 s filter peaks at 1.30; see the README.
        self.assertGreater(default["overshootPercent"], 1.0)
        self.assertLess(default["overshootPercent"], 31.0)

        self.tune(zeta=1.0)
        critical = self.next_peak()
        # On a cube this fast, the side turns away before a critically damped
        # head is fully out, so this pass may also end without a pop.
        self.assertLess(critical["overshootPercent"], 0.5, "critical damping does not overshoot")

        self.tune(zeta=0.05)
        light = self.next_peak()
        self.assertGreater(light["overshootPercent"], default["overshootPercent"])
        self.assertAlmostEqual(light["zeta"], 0.05, places=3)

        # At this damping, ringing moves the head back below fully out and up
        # again several times, and each pass still counts at most one pop.
        pops = self.pops_reported()
        self.assertEqual(pops, list(range(1, len(pops) + 1)))
        turns = (time.monotonic() - started) * 150.0 / 360.0
        self.assertGreater(len(pops), 0)
        self.assertLessEqual(len(pops), int(turns) + 1, f"{len(pops)} pops in {turns:.1f} turns")


@unittest.skipUnless(CAN_DRAW, "this machine does not provide a display")
class SoliloquyIntermission(unittest.TestCase):
    """These tests show captions over the cube, use the menu entries that
    control them, and restore everything afterwards."""

    def setUp(self) -> None:
        requireArtifacts()
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.agent = Agent(Path(directory.name) / "agent.sock")
        self.addCleanup(self.agent.close)
        self.stage = self.agent.ok("snippet.load", path=str(BUILD / "agent_snippet_soliloquy_intermission.so"))[
            "moduleId"]
        self.title = self.agent.ok("object.get", objectName="mainWindow", property="windowTitle")

    def cue(self, executor: str = "gui", **request: object) -> None:
        self.agent.ok("snippet.run", moduleId=self.stage, executor=executor, request=request)

    def get(self, name: str, prop: str) -> object:
        return self.agent.ok("object.get", objectName=name, property=prop)

    def eventually(self, check, what: str, seconds: float = 6.0) -> None:
        # The wait asks again about a widget that is not there yet, and does
        # not report it as missing: the curtain's words, for example, appear
        # only once the curtain has closed.
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            try:
                if check():
                    return
            except AssertionError:
                pass
            time.sleep(0.1)
        self.fail(what)

    def test_cards_switch_a_scene_snippet_on_for_their_act_and_off_after(self) -> None:
        sphere = self.agent.ok("snippet.load", path=str(BUILD / "agent_snippet_orbit_sphere.so"))["moduleId"]
        # Running it with restore creates its menu entry without drawing anything.
        self.agent.ok("snippet.run", moduleId=sphere, executor="render", request={"restore": True})
        self.eventually(lambda: self.get("actionOrbitSphere", "checked") is False, "the sphere has a menu entry")

        self.cue(title="A test of the stage",
                 cards=[{"text": "first", "ms": 1500, "effect": "actionOrbitSphere"},
                        {"text": "second", "ms": 1500}])
        self.eventually(lambda: self.get("soliloquyCaption", "text") == "first", "the first card shows")
        self.assertEqual(self.get("mainWindow", "windowTitle"), "A test of the stage")
        self.eventually(lambda: self.get("actionOrbitSphere", "checked") is True, "its act switches the sphere on")
        self.eventually(lambda: self.get("soliloquyCaption", "text") == "second", "the second card shows")
        self.eventually(lambda: self.get("actionOrbitSphere", "checked") is False, "the next card switches it off")
        self.eventually(lambda: self.get("mainWindow", "windowTitle") == self.title,
                        "the title comes back when the script ends")

    def test_the_soliloquy_slows_the_cube_and_stop_puts_it_back(self) -> None:
        speed = self.get("cubeView", "angularVelocity")
        self.cue(play="soliloquy", guest="Tester", host="Host")
        self.assertEqual(self.get("mainWindow", "windowTitle"), "An apology to Tester, in one act")
        self.eventually(lambda: abs(self.get("cubeView", "angularVelocity") - 18.0) < 0.5, "the cube slows to 18")
        self.cue(stop=True)
        self.assertEqual(self.get("mainWindow", "windowTitle"), self.title)
        self.eventually(lambda: abs(self.get("cubeView", "angularVelocity") - speed) < 0.5,
                        "the speed eases back to where it was")

    def test_marked_lines_that_fit_are_kept(self) -> None:
        self.cue(cards=[{"text": "One short line<br>and another", "ms": 4000}])
        self.eventually(lambda: self.get("soliloquyCaption", "text") == "One short line<br>and another",
                        "the card shows with its break")
        widest = self.get("cubeView", "width") * 0.86
        self.assertLess(self.get("soliloquyCaption", "width"), widest * 0.6,
                        "the caption is only as wide as its longer line")

    def test_a_marked_line_too_long_to_fit_is_wrapped_evenly_instead(self) -> None:
        # Wrapped at the caption's full width, the first line would break short
        # and leave its last words alone on a line before the forced break.
        first = " ".join(["overlong"] * 30)
        self.cue(cards=[{"text": f"{first}<br>and the end", "ms": 4000}])
        self.eventually(lambda: self.get("soliloquyCaption", "text") == f"{first} and the end",
                        "the break becomes a space")
        widest = self.get("cubeView", "width") * 0.86
        self.assertLessEqual(self.get("soliloquyCaption", "width"), widest + 1)

    def test_a_long_card_after_another_is_not_squeezed(self) -> None:
        # The first card leaves its width set on the caption, and the second
        # card must not take that width as the narrowest width it can measure.
        first = " ".join(["overlong"] * 30)
        second = " ".join(["different"] * 28)
        self.cue(cards=[{"text": first, "ms": 1500}, {"text": second, "ms": 4000}])
        self.eventually(lambda: self.get("soliloquyCaption", "text") == second, "the second card shows")
        widest = self.get("cubeView", "width") * 0.86
        self.assertGreater(self.get("soliloquyCaption", "width"), widest * 0.6)

    def test_cards_change_on_time(self) -> None:
        # A coarse timer fires a 6.5 s card about a third of a second late,
        # and over a long script that cuts later cards short.
        self.cue(cards=[{"text": "first", "ms": 6500}, {"text": "second", "ms": 3000}])
        started = time.monotonic()
        self.eventually(lambda: self.get("soliloquyCaption", "text") == "first", "the first card shows")
        while self.get("soliloquyCaption", "text") != "second":
            self.assertLess(time.monotonic() - started, 9.0, "the second card never came")
            time.sleep(0.02)
        self.assertAlmostEqual(time.monotonic() - started, 6.5, delta=0.15)

    def test_a_script_of_cards_can_end_with_the_curtain(self) -> None:
        self.cue(guest="Tester", cards=[{"text": "the last word", "ms": 1500}], curtainAtEnd=True)
        self.eventually(lambda: self.get("soliloquyCaption", "text") == "the last word", "the card shows")
        self.eventually(lambda: self.get("curtainWords", "text") == "Thank you, Tester",
                        "the curtain closes after the last card", seconds=10)
        self.eventually(lambda: self.get("cubeView", "angularVelocity") < 0.5, "the cube comes to rest")

    def test_the_curtain_closes_and_release_opens_it(self) -> None:
        self.cue(guest="Tester", curtain="close")
        self.eventually(lambda: self.get("curtainWords", "text") == "Thank you, Tester",
                        "the curtain closes and thanks the guest")
        self.agent.ok("snippet.release", moduleId=self.stage)
        names = lambda: {entry.get("objectName") for entry in self.agent.ok("object.list")}
        self.eventually(lambda: not ({"curtainLeft", "curtainRight", "curtainWords", "soliloquyCaption"} & names()),
                        "releasing takes the curtain and the caption away")
        self.assertEqual(self.get("mainWindow", "windowTitle"), self.title)


@unittest.skipUnless(CAN_DRAW, "this machine does not provide a display")
class MixedGenerations(unittest.TestCase):
    """The window's label and patch.status report the function reached by the
    entry, through a stack bound both ways.

    The two answer one question, so both must change together: when a host
    generation is released, the label must stop showing the module that let go,
    and after a protocol rollback it must not show a module that has stopped
    running.

    The binder is always built and needs only the host ABI, so these tests run
    wherever the demo runs.
    """

    def setUp(self) -> None:

        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        requireArtifacts()
        print(f"running {host_for_tests(BINARY)}, a copy of {BINARY.resolve()}", flush=True)
        self.agent = Agent(Path(directory.name) / "agent.sock")
        self.addCleanup(self.agent.close)

    def label(self) -> str:
        # object.get answers with the value itself.
        return self.agent.ok("object.get", objectName="cubeView", property="activePatch")

    def module_names(self) -> dict:
        return {m["id"]: m["name"] for m in self.agent.ok("module.list")}

    def assert_agrees(self, where: str) -> dict:
        """The label shows exactly the module reported as running by
        patch.status.

        A check that the label is not "builtin" would also pass while the label
        showed a module that had just let go.
        """
        status = self.agent.ok("patch.status")
        label = self.label()
        if status["mode"] == "builtin":
            self.assertEqual(label, "builtin", where)
        else:
            expected = self.module_names().get(status["moduleId"])
            self.assertIsNotNone(expected, f"{where}: status reported an unknown module")
            self.assertEqual(label, f"entry: {expected}", where)
        return status

    def bind_through_host(self) -> str:
        module = self.agent.ok("snippet.load", path=str(BINDER))["moduleId"]
        self.agent.ok("snippet.run", moduleId=module, executor="gui", request={})
        self.wait_for(module)
        return module

    def wait_for(self, module: str) -> None:
        for _ in range(100):
            if self.agent.ok("patch.status")["moduleId"] == module:
                return
            time.sleep(0.05)

    def activate_protocol(self) -> str:
        module = self.agent.ok("patch.load", path=str(PATCH_MODULE))["moduleId"]
        self.agent.ok("patch.activate", moduleId=module, acceptIncompleteCoverage=False)
        return module

    def test_protocol_then_host_then_release_the_host_one(self) -> None:
        self.assert_agrees("before anything")
        protocol = self.activate_protocol()
        self.assertEqual(self.assert_agrees("after the protocol bind")["moduleId"], protocol)

        host = self.bind_through_host()
        self.assertEqual(self.assert_agrees("with both bound")["moduleId"], host)

        # Releasing the selected host generation reveals the protocol
        # generation, and the label must then show the protocol generation's
        # module.
        self.agent.ok("snippet.run", moduleId=host, executor="gui",
                      request={"release": True})
        self.wait_for(protocol)
        self.assertEqual(
            self.assert_agrees("after releasing the host binding")["moduleId"], protocol
        )

        self.agent.ok("patch.rollback")
        final = self.assert_agrees("after rolling back")
        self.assertEqual(final["mode"], "builtin")
        self.assertEqual(final["entryState"], "original")

    def test_host_then_protocol_then_roll_the_protocol_one_back(self) -> None:
        """In the other order, a rollback reveals a host binding underneath.

        The protocol's own rollback must relabel the window in this case too;
        if it only cleared its fields and returned, the window would show a
        module that had stopped running.
        """
        host = self.bind_through_host()
        self.assertEqual(self.assert_agrees("after the host bind")["moduleId"], host)

        protocol = self.activate_protocol()
        self.assertEqual(self.assert_agrees("with both bound")["moduleId"], protocol)

        self.agent.ok("patch.rollback")
        self.wait_for(host)
        revealed = self.assert_agrees("after rolling the protocol binding back")
        self.assertEqual(revealed["moduleId"], host)
        self.assertEqual(revealed["mode"], "entry")

    def test_releasing_a_binding_that_is_not_selected_changes_nothing(self) -> None:
        host = self.bind_through_host()
        protocol = self.activate_protocol()
        self.assertEqual(self.assert_agrees("with both bound")["moduleId"], protocol)

        # The host binding is underneath, so releasing it leaves the selection
        # as it is. Releasing out of order is safe, and the selection must stay
        # the same.
        self.agent.ok("snippet.run", moduleId=host, executor="gui",
                      request={"release": True})
        after = self.assert_agrees("after releasing the binding below the newest one")
        self.assertEqual(after["moduleId"], protocol)
        self.assertEqual(after["mode"], "entry")


# The replacements that displace the whole mesh, by the suffix of their module
# file, the module that writes the originals back behind their back, and the
# module that injects faults into a replacement's reads and records.
WHOLE_MESH = ("catmull_clark", "pillow_cube", "tesseract", "kangaroo_planet")
WRITER = BUILD / "test_mesh_writer.so"
FAULT = BUILD / "test_mesh_fault.so"
JACK = BUILD / "agent_snippet_jack_in_the_box.so"


@unittest.skipUnless(CAN_DRAW, "this machine does not provide a display")
class MeshClaims(unittest.TestCase):
    """A mesh replacement claims the part of the widget's vertex buffer that it
    displaces, and its release drops the claim once the displacement is over
    (snippets/cube_mesh.h). The displacement is over when the release writes
    the originals back, and also when the buffer has been written since the
    install, as the widget's initializeGL() does when its context is created
    again."""

    def setUp(self) -> None:
        requireArtifacts()
        for module in (WRITER, FAULT):
            if not module.exists():
                self.fail(f"this build did not produce {module}")
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.agent = Agent(Path(directory.name) / "agent.sock")
        self.addCleanup(self.agent.close)
        self.modules: dict[Path, str] = {}

    def run_module(self, path: Path, outcome: str = "completed", executor: str = "render",
                   **request: object) -> dict:
        if path not in self.modules:
            self.modules[path] = self.agent.ok("snippet.load", path=str(path))["moduleId"]
        started = self.agent.ok("snippet.run", moduleId=self.modules[path], executor=executor, request=request)
        finished = self.agent.connection.wait_for_operation(started["operationId"], timeout=20)["data"]
        self.assertEqual(finished["outcome"], outcome, finished)
        return finished.get("result", finished)

    def claims(self) -> list[str]:
        return sorted(entry["key"] for entry in self.agent.ok("stash.list")["entries"]
                      if entry["key"].endswith("/claimed"))

    def fault(self, **request: object) -> dict:
        return self.run_module(FAULT, executor="gui", **request)

    def write_back(self, claim: str) -> None:
        """Write the originals recorded for a claim's region back into the
        buffer. A claim's key is the region's key (cube.vertexBuffer/<offset>+
        <floats>) followed by "/claimed"."""
        region = claim.removeprefix("cube.vertexBuffer/").removesuffix("/claimed")
        offset, length = (int(part) for part in region.split("+"))
        self.assertGreater(self.run_module(WRITER, offsetFloats=offset, lengthFloats=length)["wroteBytes"], 0)

    def drop_records(self) -> None:
        """Drop the region records left after a case, as a driver does once it
        has checked a release. A replacement's saved originals stay in the
        stash after its release, and another replacement refuses to record
        over them."""
        for entry in self.agent.ok("stash.list")["entries"]:
            if entry["key"].startswith("cube.vertexBuffer/"):
                self.agent.ok("stash.drop", key=entry["key"])

    def test_a_release_drops_the_claim_after_writing_the_originals_back(self) -> None:
        for name in WHOLE_MESH:
            with self.subTest(module=name):
                path = BUILD / f"agent_snippet_{name}.so"
                try:
                    self.run_module(path)
                    self.assertEqual(len(self.claims()), 1, "the install claims the whole mesh")
                    self.run_module(path, restore=True)
                    self.assertEqual(self.claims(), [], "the release kept its claim")
                finally:
                    self.drop_records()

    def test_a_release_drops_the_claim_when_the_buffer_was_written_since_the_install(self) -> None:
        for name in WHOLE_MESH:
            with self.subTest(module=name):
                path = BUILD / f"agent_snippet_{name}.so"
                try:
                    self.run_module(path)
                    self.assertGreater(self.run_module(WRITER)["wroteBytes"], 0)
                    self.run_module(path, restore=True)
                    self.assertEqual(self.claims(), [],
                                     "the write ended the displacement, and the release kept its claim")
                finally:
                    self.drop_records()
        # The buffer is free after those releases, so the next replacement
        # installs without a refusal.
        self.assertTrue(self.run_module(BUILD / "agent_snippet_jack_in_the_box.so")["installed"])

    def test_an_install_refused_over_another_replacements_record_reports_the_records_key(self) -> None:
        # The two replacements record the whole mesh under the same key, so the
        # second refuses to record over the record left by the first.
        for first, second in (("catmull_clark", "pillow_cube"), ("pillow_cube", "catmull_clark")):
            with self.subTest(first=first, second=second):
                path = BUILD / f"agent_snippet_{first}.so"
                try:
                    self.run_module(path)
                    self.run_module(path, restore=True)
                    refused = self.run_module(BUILD / f"agent_snippet_{second}.so", outcome="failed")
                    self.assertIn("cube.vertexBuffer/0+", refused["error"])
                finally:
                    self.drop_records()

    def test_a_release_keeps_the_claim_when_the_buffer_cannot_be_read_back(self) -> None:
        # The fault module makes the replacement's reads of the buffer fail, so
        # its release cannot tell whether the region still holds its zeros.
        for path, install in [(BUILD / f"agent_snippet_{name}.so", {}) for name in WHOLE_MESH] + [
                (JACK, {"side": "front"})]:
            with self.subTest(module=path.name):
                claims: list[str] = []
                try:
                    self.run_module(path, **install)
                    claims = self.claims()
                    self.assertEqual(len(claims), 1, "the install claims its region")
                    self.assertEqual(self.fault(action="failReads", caller=path.name)["code"], 0)
                    released = self.run_module(path, restore=True)
                    self.assertEqual(self.claims(), claims,
                                     "the release dropped its claim without knowing what the region holds")
                    # Catmull-Clark, pillow and the jack report the kept claim
                    # in their answer; tesseract and the kangaroo planet log it.
                    if "note" in released:
                        self.assertIn("could not be read back", released["note"])
                finally:
                    restored = self.fault(action="restoreReads")
                    self.assertEqual(restored["code"], 0, restored)
                    if claims:
                        self.assertGreater(restored["failedReads"], 0, "the release did not read the buffer")
                        # The region still holds the replacement's zeros, so the
                        # originals are written back for the next case.
                        self.write_back(claims[0])
                    self.drop_records()

    def test_the_jacks_refusal_over_another_modules_record_reports_the_records_key(self) -> None:
        # A normal install of the jack shows the key of its face's record.
        # After the release, the fault module records under that key, so the
        # jack refuses to record its originals over another module's entry.
        try:
            self.run_module(JACK, side="front")
            [claim] = self.claims()
            key = claim.removesuffix("/claimed")
            self.run_module(JACK, restore=True)
            self.drop_records()
            self.assertEqual(self.fault(action="record", key=key)["code"], 0)
            refused = self.run_module(JACK, outcome="failed", side="front")
            self.assertIn(f"could not be recorded: {key} belongs to another snippet", refused["error"])
        finally:
            self.drop_records()


if __name__ == "__main__":
    unittest.main()
