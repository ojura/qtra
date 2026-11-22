"""What the booth displays while agentctl replaces the audio and stage modules."""
from pathlib import Path
import shutil
import subprocess
import time
import unittest

import test_stage
from agentctl import reload_modules, run_snippet


@unittest.skipUnless(test_stage.can_draw(), "a private display is required")
class VisualReload(unittest.TestCase):
    def test_replacing_waterfall_and_stage_keeps_the_cube_off_screen(self):
        booth = test_stage.PartyStage()
        self.addCleanup(booth.doCleanups)
        booth.setUp(audio_stub=True)
        client = booth.client
        pid = booth.process.pid
        output = booth.folder / "present-window"
        subprocess.run(["c++", "-std=c++17", "-O2", str(Path(__file__).with_name("present_cube_window.cpp")),
                        "-o", str(output), "-lX11", "-lXcomposite", "-lXfixes", "-lXrender"], check=True)
        windows = subprocess.check_output(["xdotool", "search", "--onlyvisible", "--pid", str(pid),
                                           "--name", "Hotpatch Cube"], text=True, env=booth.environment).splitlines()
        self.assertEqual(len(windows), 1, windows)
        readings = booth.folder / "presentations"
        with readings.open("w") as stream:
            presenter = subprocess.Popen([str(output), windows[0]], env=booth.environment, stdout=stream)
        self.addCleanup(self.stop_presenter, presenter)

        def frames():
            self.assertIsNone(presenter.poll(), "the private presenter stopped")
            data = readings.read_bytes()
            return [tuple(map(int, line.split())) for line in data.split(b"\n")[:-1]]

        def cube(frame):
            _, pixels, longest_run = frame
            return pixels > 800 and longest_run > 40

        def invoke_audio(module, request):
            operation = run_snippet(client, module, "render", request, None, 15)["finished"]["data"]
            self.assertEqual(operation["outcome"], "completed", operation)
            return operation["result"]

        booth.eventually(lambda: sum(map(cube, frames())) >= 3, "the presenter did not see the default cube")
        audio_file = test_stage.BUILD / "agent_snippet_audio_pulse.so"
        audio = client.request("snippet.load", {"path": str(audio_file)})["moduleId"]
        booth.state["scene"]["audioStyle"] = "waterfall"
        booth.write_state()
        invoke_audio(audio, {"device": booth.audio_device, "events": False, "style": "waterfall",
                             "stateFile": str(booth.state_file), "styleKey": "scene.audioStyle"})
        booth.run_stage(stateFile=str(booth.state_file), panel=False, fullscreen=False,
                        composerDraft={"text": "Keep this draft", "cursor": 8, "anchor": 2})
        draft = booth.editor_draft()
        booth.eventually(lambda: invoke_audio(audio, {})["captureHops"] > 4, "the waterfall did not start")
        start = time.monotonic_ns()
        booth.eventually(lambda: len([f for f in frames() if f[0] >= start]) >= 8, "missing waterfall presentations")
        self.assertFalse(any(cube(f) for f in frames() if f[0] >= start), "the initial waterfall showed the cube")

        # agentctl copies each candidate to a fresh name beside its source.
        # Keep both the sources and copies in this test host's directory.
        files = []
        for source in (audio_file, test_stage.BUILD / "agent_snippet_party_stage.so"):
            files.append(Path(shutil.copy2(source, booth.folder / source.name)))
        old = [audio, booth.module]
        begin_reload = time.monotonic_ns()
        rc, replaced, shared = reload_modules(client, files, replace=old, timeout=20)
        self.assertEqual(rc, 0, (replaced, shared))
        incoming = [entry["loaded"]["moduleId"] for entry in replaced]
        self.assertEqual(len(incoming), 2)
        self.assertTrue(set(old).isdisjoint(incoming))
        self.assertEqual(client.request("hello", {})["pid"], pid)
        booth.module = incoming[1]
        self.assertEqual(booth.editor_draft(), draft)
        status = invoke_audio(incoming[0], {})
        self.assertTrue(status["installed"])
        self.assertEqual(status["style"], "waterfall")
        end_reload = time.monotonic_ns()
        booth.eventually(lambda: len([f for f in frames() if f[0] >= end_reload]) >= 8,
                         "missing presentations after replacement")
        observed = [f for f in frames() if f[0] >= begin_reload]
        visible = [f for f in observed if cube(f)]
        self.assertEqual(len(visible), 0, f"cube visible on {len(visible)} of {len(observed)} presentations; "
                         f"first (time ns, face pixels, longest face row): {visible[:1]}")

    @staticmethod
    def stop_presenter(presenter):
        presenter.terminate()
        try:
            presenter.wait(4)
        except subprocess.TimeoutExpired:
            presenter.kill()
            presenter.wait(4)
