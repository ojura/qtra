"""Tests of the booth's display while agentctl replaces the audio and stage
modules."""
from pathlib import Path
import json
import shutil
import subprocess
import time
import unittest

import test_stage
from agentctl import bring_up, reload_modules, run_snippet


@unittest.skipUnless(test_stage.can_draw(), "a private display is required")
class VisualReload(unittest.TestCase):
    audio_color, stage_color = "2359d5", "77db31"

    @classmethod
    def setUpClass(cls):
        test_stage.build_fixture("booth-visual-test-builds")

    def test_replacing_waterfall_and_stage_keeps_the_cube_off_screen(self):
        booth = test_stage.PartyStage()
        self.addCleanup(booth.doCleanups)
        booth.setUp(audio_stub=True)
        client = booth.client
        pid = booth.process.pid
        output = test_stage.BUILD / "test_booth_presenter"
        windows = subprocess.check_output(["xdotool", "search", "--onlyvisible", "--pid", str(pid),
                                           "--name", "Hotpatch Cube"], text=True, env=booth.environment).splitlines()
        self.assertEqual(len(windows), 1, windows)
        readings = booth.folder / "presentations"
        with readings.open("w") as stream:
            presenter = subprocess.Popen([str(output), windows[0], self.audio_color, self.stage_color],
                                         env=booth.environment, stdout=stream)
        self.addCleanup(self.stop_presenter, presenter)

        def frames():
            self.assertIsNone(presenter.poll(), "the private presenter stopped")
            data = readings.read_bytes()
            return [tuple(map(int, line.split())) for line in data.split(b"\n")[:-1]]

        def cube(frame):
            _, pixels, longest_run, *_ = frame
            return pixels > 800 and longest_run > 40

        def invoke_audio(module, request):
            operation = run_snippet(client, module, "render", request, None, test_stage.STALL_SECONDS)["finished"]["data"]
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
        booth.eventually(lambda: invoke_audio(audio, {})["captureHops"] > 4, "the waterfall did not start")
        start = time.monotonic_ns()
        booth.eventually(lambda: len([f for f in frames() if f[0] >= start]) >= 8, "missing waterfall presentations")
        self.assertFalse(any(cube(f) for f in frames() if f[0] >= start), "the initial waterfall showed the cube")

        files = [Path(shutil.copy2(test_stage.BUILD / ("test_" + kind + "_draw.so"), booth.folder))
                 for kind in ("audio", "stage")]
        old = [audio, booth.module]
        exact = [client.request("snippet.load", {"path": str(f)})["moduleId"] for f in files]
        pairs = [dict(outgoing=a, incoming=b) for a, b in zip(old, exact)]

        def owners():
            modules = {m["id"]: m for m in client.request("module.list")}
            return [client.request("stash.get", {"key": modules[i]["name"] + "/installed"})["moduleId"] for i in old]

        def publish(pairs, apply=False):
            return client.request("snippet.replace", {"pairs": pairs, "apply": apply})

        self.assertEqual(owners(), old)
        ready = publish(pairs)
        self.assertTrue(ready["ready"], ready)
        prepared_at = time.monotonic_ns()
        booth.eventually(lambda: len({f[5] for f in frames() if f[0] >= prepared_at}) >= 4,
                         "the old booth did not keep animating while its candidates were waiting")
        self.assertFalse(publish([pairs[0], dict(outgoing=exact[1], incoming=old[1])], True)["ready"])
        self.assertEqual(owners(), old)
        booth.run_stage(composerDraft={"text": "Edited while prepared", "cursor": 8, "anchor": 2})
        draft = booth.editor_draft()
        # Switch to the already-loaded generations and then back to the
        # originals, without reloading either file. Applying the same pairs a
        # second time is a stale set, and it must leave both installed
        # generations as they are.
        self.assertTrue(publish(pairs, True)["applied"])
        self.assertFalse(publish(pairs, True)["ready"])
        self.assertEqual(owners(), exact)
        booth.eventually(lambda: all(n > 64 for n in frames()[-1][3:5]), "new drawing routines did not reach the display")
        self.assertTrue(publish([dict(outgoing=b, incoming=a) for a, b in zip(old, exact)], True)["applied"])
        booth.eventually(lambda: all(n < 64 for n in frames()[-1][3:5]), "old drawing routines were not restored")
        self.assertEqual(owners(), old)
        begin_reload = time.monotonic_ns()
        rc, replaced, shared = reload_modules(client, files, replace=old, timeout=test_stage.STALL_SECONDS)
        self.assertEqual(rc, 0, (replaced, shared))
        incoming = [entry["loaded"]["moduleId"] for entry in replaced]
        self.assertEqual([r.get("mode") for r in replaced], ["coordinated"] * 2)
        self.assertEqual(owners(), incoming)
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
        drawn = [tuple(n > 64 for n in f[3:5]) for f in observed]
        changes = [v for j, v in enumerate(drawn) if j == 0 or v != drawn[j - 1]]
        self.assertEqual(changes, [(False, False), (True, True)])
        modules = {m["id"]: m for m in client.request("module.list")}
        for before, after in zip(old, incoming):
            self.assertEqual(modules[after]["runtimePath"], modules[before]["path"])
            self.assertFalse(any("problem" in share for share in modules[after].get("shares", [])))
            operation = client.request("snippet.release", {"moduleId": before})
            result = client.wait_for_operation(operation["operationId"])["data"]
            self.assertFalse(result["result"]["removed"], result)
        self.assertEqual(owners(), incoming)
        visible = [f for f in observed if cube(f)]
        self.assertEqual(len(visible), 0, f"cube visible on {len(visible)} of {len(observed)} presentations; "
                         f"first (time ns, face pixels, longest face row): {visible[:1]}")

        # A reload with a request that changes the installation state is not a
        # change of the drawing alone, so agentctl refuses it without
        # --release-first.
        rc, refused, _ = reload_modules(client, files, replace=incoming, request={"events": False}, timeout=test_stage.STALL_SECONDS)
        self.assertEqual(rc, 1, refused)
        self.assertIn("--release-first", refused[0]["note"])
        self.assertEqual(owners(), incoming)
        rc, reinstalled, _ = reload_modules(client, files, replace=incoming, release_first=True, timeout=test_stage.STALL_SECONDS)
        self.assertEqual(rc, 0, reinstalled)
        self.assertEqual([r["mode"] for r in reinstalled], ["release-first"] * 2)
        booth.module = reinstalled[1]["loaded"]["moduleId"]
        self.assertEqual(booth.editor_draft(), draft)
        self.assertFalse(booth.server.playback_requests or booth.server.skip_requests or booth.server.requests)

    def test_manifest_replaces_changed_renderers_and_reuses_them_on_the_next_up(self):
        booth = test_stage.PartyStage()
        self.addCleanup(booth.doCleanups)
        booth.setUp(audio_stub=True)
        booth.state["scene"]["audioStyle"] = "waterfall"
        booth.write_state()
        manifest = json.loads((test_stage.ROOT / "booth/stage/modules.json").read_text())
        variants = {"agent_snippet_audio_pulse.so": "test_audio_draw.so",
                    "agent_snippet_party_stage.so": "test_stage_draw.so"}
        manifest["modules"] = [spec for spec in manifest["modules"] if spec["path"] in variants]
        variables = {"stateFile": str(booth.state_file), "baseUrl": booth.state["requestLocalUrl"],
                     "audioDevice": booth.audio_device, "panel": False, "fullscreen": False}

        def up(**options):
            code, result = bring_up(booth.client, manifest, booth.folder, variables, **options)
            self.assertEqual(code, 0, result)
            return result["modules"]

        for name in variants:
            shutil.copy2(test_stage.BUILD / name, booth.folder / name)
        original = up()
        self.assertEqual([m["action"] for m in original], ["loaded"] * 2)
        booth.module = original[1]["id"]
        booth.run_stage(composerDraft={"text": "Keep this during up", "cursor": 4, "anchor": 1})
        draft = booth.editor_draft()
        for name, variant in variants.items():
            # up loads the modules from fresh paths and not from these build
            # outputs.
            shutil.copy2(test_stage.BUILD / variant, booth.folder / name)
        plan = up(plan_only=True)
        self.assertEqual([m["action"] for m in plan], ["would replace"] * 2)
        self.assertEqual([m["current"] for m in plan], [m["id"] for m in original])
        changed = up()
        self.assertEqual([m["mode"] for m in changed], ["coordinated"] * 2)
        booth.module = changed[1]["id"]
        self.assertEqual(booth.editor_draft(), draft)
        same = up()
        self.assertEqual([m["action"] for m in same], ["reused"] * 2)
        self.assertEqual([m["id"] for m in same], [m["id"] for m in changed])

    @staticmethod
    def stop_presenter(presenter):
        presenter.terminate()
        try:
            presenter.wait(4)
        except subprocess.TimeoutExpired:
            presenter.kill()
            presenter.wait(4)
