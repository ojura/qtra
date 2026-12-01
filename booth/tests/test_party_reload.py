"""The party's modules come up from its manifest and keep their state across
a reload, and the discrete-event controller shared by them stays consistent.

Each test runs on the stage suite's private host (booth/tests/test_stage.py:
a private display, a fake Pulse device, freed memory poisoned). The fixture
loads the orbit and Möbius modules from the build directory and loads the
stage without running it, so agentctl up starts from modules that it did not
load itself.
"""

from __future__ import annotations

import json
import shutil
import sys
import subprocess
import time
import unittest

import test_stage as fixture

sys.path.insert(0, str(fixture.ROOT / "tests"))
from test_module_reload import agentctl  # noqa: E402
from agentctl import ProtocolError  # noqa: E402

ROOT = fixture.ROOT
BUILD = fixture.BUILD
sys.path.insert(0, str(ROOT / "booth/service"))
from stage_host import MANIFEST  # noqa: E402
FILES = [module["path"] for module in json.loads(MANIFEST.read_text())["modules"]]
DECLARED = {"agent_snippet_audio_pulse.so": "render", "agent_snippet_orbit_sphere.so": "render",
            "agent_snippet_mobius_ring.so": "render", "agent_snippet_party_stage.so": "gui",
            "agent_snippet_party_dance.so": "gui", "agent_snippet_song_orbits.so": "render", "agent_snippet_des.so": "gui"}


@unittest.skipUnless(fixture.can_draw(), "a private display is required")
class PartyReload(unittest.TestCase):
    def setUp(self) -> None:
        self.stage = fixture.PartyStage()
        self.addCleanup(self.stage.doCleanups)
        self.stage.setUp(audio_stub=True)
        self.client = self.stage.client
        self.socket = self.stage.folder / "agent.sock"
        # The stage fixture's own end-of-test check runs the fixture's stage
        # module, and these tests leave that module unrun, so they turn the
        # check off and check the controller through the installed generations.
        self.stage.check_controller = False

    def agentctl(self, *args: str) -> tuple[int, dict]:
        return agentctl(self.stage.environment, self.socket, *args)

    def up(self) -> dict:
        variables = {"stateFile": str(self.stage.state_file), "baseUrl": f"http://127.0.0.1:{self.stage.server.server_port}",
                     "commandsFile": "", "python": sys.executable,
                     "windowToggleScript": str(ROOT / "booth/service/window_toggle.py"),
                     "dataDir": str(self.stage.folder), "audioDevice": self.stage.audio_device}
        code, report = self.agentctl("up", str(MANIFEST), "--build-dir", str(BUILD),
                                     *(f"--var={name}={value}" for name, value in variables.items()))
        self.assertEqual(code, 0, report)
        self.assertEqual(report["pid"], self.stage.process.pid)
        return {module["path"]: module for module in report["modules"]}

    def run_module(self, module: str, executor: str, **request) -> dict:
        operation = self.client.request("snippet.run", {"moduleId": module, "executor": executor, "request": request})
        result = self.client.wait_for_operation(operation["operationId"], timeout=fixture.STALL_SECONDS)["data"]
        self.assertEqual(result["outcome"], "completed", result)
        return result["result"]

    def reload(self, *files: str, request: str | None = None, code: int = 0, release_first: bool = False) -> dict:
        status, report = self.agentctl("reload", *(str(BUILD / file) for file in files),
                                       *(("--release-first",) if release_first else ()),
                                       *(("--request", request) if request else ()))
        self.assertEqual(status, code, report)
        self.assertIsNone(self.stage.process.poll(), "the host ended during the reload")
        return report

    def executors(self) -> dict:
        return {str(m["id"]): m.get("lastExecutor") for m in self.client.request("module.list", {})}

    def up_for_preview(self) -> dict:
        """Use the booth manifest and a private Pulse source for presentation captures."""
        self.stage.state["scene"]["audioStyle"] = "waterfall"
        self.stage.write_state()
        modules = self.up()
        audio = modules["agent_snippet_audio_pulse.so"]["id"]

        def drawn():
            status = self.run_module(audio, "render")
            self.assertTrue(status["installed"], status)
            self.assertEqual(status["configuredDevice"], self.stage.audio_device)
            self.assertEqual(status["style"], "waterfall")
            self.assertEqual(status["cubeScale"], 0)
            return status["captureHops"] > 4 and status["framesPrepared"] > 1

        self.stage.eventually(drawn, "the private waterfall did not start drawing", seconds=20)
        return modules

    def test_the_manifest_brings_every_module_up(self) -> None:
        modules = self.up_for_preview()
        # The fixture ran the orbit and Möbius modules from their build
        # outputs, and loaded the stage without running it. A generation that
        # never ran has not installed a stage, so up loads a stage of its own.
        self.assertEqual({path: modules[path]["action"] for path in FILES},
                         {"agent_snippet_audio_pulse.so": "loaded", "agent_snippet_orbit_sphere.so": "replaced",
                          "agent_snippet_mobius_ring.so": "replaced", "agent_snippet_party_stage.so": "loaded",
                          "agent_snippet_party_dance.so": "loaded", "agent_snippet_song_orbits.so": "loaded",
                          "agent_snippet_des.so": "loaded"})
        executors = self.executors()
        for path in FILES:
            with self.subTest(path=path):
                self.assertTrue(modules[path]["installed"], modules[path])
                self.assertEqual(executors[modules[path]["id"]], DECLARED[path])
        stage = self.run_module(modules["agent_snippet_party_stage.so"]["id"], "gui")
        self.assertEqual(stage["stateFile"], str(self.stage.state_file))
        self.stage.eventually(lambda: self.run_module(modules["agent_snippet_party_stage.so"]["id"], "gui")
                              ["sceneDepth"]["owners"] >= 2, "the stage and the dance do not share the scene")
        self.assertEqual(sum(1 for o in self.client.request("object.list", {}) if o.get("objectName") == "partyDance"), 1)
        again = self.up()
        self.assertEqual({path: again[path]["action"] for path in FILES}, {path: "reused" for path in FILES})

    def test_every_party_module_declares_its_executor_and_runs_only_under_it(self) -> None:
        # The host reads each module's executor from its descriptor and runs a
        # request that does not specify an executor under the declared one. It
        # refuses a run under the other executor, and the refusal gives the
        # declared executor. The runs use a handover request, and that request
        # does not change the module's state.
        listed = lambda module: next(m for m in self.client.request("module.list", {}) if str(m["id"]) == module)
        for path in FILES:
            module = str(self.client.request("snippet.load", {"path": str(BUILD / path)})["moduleId"])
            declared = DECLARED[path]
            with self.subTest(path=path):
                self.assertEqual(listed(module).get("declaredExecutor"), declared)
                started = self.client.request("snippet.run", {"moduleId": module, "request": {"handover": True}})
                self.assertEqual(started["executor"], declared)
                finished = self.client.wait_for_operation(started["operationId"], timeout=20)["data"]
                self.assertEqual(finished["outcome"], "completed", finished)
                other = "render" if declared == "gui" else "gui"
                with self.assertRaises(ProtocolError) as refused:
                    self.client.request("snippet.run", {"moduleId": module, "executor": other, "request": {"handover": True}})
                self.assertEqual(refused.exception.code, "wrong_executor")
                self.assertIn(f"declares the {declared} executor", str(refused.exception))

    def test_each_party_module_comes_up_with_its_state_after_a_reload(self) -> None:
        ids = {path: module["id"] for path, module in self.up().items()}
        stage, dance = ids["agent_snippet_party_stage.so"], ids["agent_snippet_party_dance.so"]
        audio = ids["agent_snippet_audio_pulse.so"]
        self.run_module(stage, "gui", composerDraft={"text": "Nacrt ide u sljedeću generaciju.", "cursor": 5, "anchor": 1},
                        panel=True)
        draft = self.run_module(stage, "gui", getComposerDraft=True)["composerDraft"]
        self.run_module(stage, "gui", runCommand="/pomoć", sender="test")
        self.stage.eventually(lambda: self.run_module(stage, "gui")["console"]["jobs"], "the command did not make a console row")
        rows = [job["line"] for job in self.run_module(stage, "gui")["console"]["jobs"]]
        self.run_module(audio, "render", style="city")
        self.run_module(dance, "gui", act="tram")
        checks = {
            "agent_snippet_audio_pulse.so": lambda new: self.assertEqual(self.run_module(new, "render")["style"], "city"),
            "agent_snippet_party_stage.so": self.check_stage(draft, rows),
            "agent_snippet_party_dance.so": lambda new: self.assertEqual(self.run_module(new, "gui")["act"], "tram"),
        }
        for path in checks:
            with self.subTest(path=path):
                report = self.reload(path)
                self.assertEqual(report["supersedes"], ids[path])
                new = str(report["loaded"]["moduleId"])
                if path == "agent_snippet_party_dance.so":
                    self.assertEqual(report["mode"], "release-first")
                    self.assertEqual(report["executor"], {"executor": DECLARED[path], "source": "descriptor"})
                    self.assertEqual(self.executors()[new], DECLARED[path])
                else:
                    self.assertEqual(report["mode"], "coordinated")
                    self.assertEqual(report["handover"]["outcome"], "retained")
                    listed = next(m for m in self.client.request("module.list", {}) if m["id"] == new)
                    self.assertEqual(listed["declaredExecutor"], DECLARED[path])
                    self.assertFalse(listed["hadSuccessfulRun"], listed)
                checks[path](new)
                self.assertEqual(self.executors()[new], DECLARED[path])

    def test_playback_press_intent_survives_state_change_and_drawing_switch(self) -> None:
        booth = self.stage
        fixture.admin_token_file(booth.folder).write_text("private-fixture-token")

        def set_paused(paused):
            stamp = int(time.time() * 1000)
            booth.state["revision"] += 1
            booth.state["spotify"] = {"connected": True, "observedAt": stamp}
            booth.state["playbackState"] = {"paused": paused, "buffering": False,
                                            "device": {"id": "fixture-device"}}
            booth.state["nowPlaying"].update(uid="press-fixture", paused=paused, playing=not paused, clockValid=True)
            booth.write_state()

        installed = self.up()
        stage = installed["agent_snippet_party_stage.so"]["id"]
        # Timestamp the observation after startup, once render and GUI are ready,
        # and keep it fresh through the reload below, as the service does.
        set_paused(False)
        booth.keep_spotify_observed()
        win = subprocess.check_output(["xdotool", "search", "--pid", str(booth.process.pid), "--name", "LARICS"],
                                      env=booth.environment, text=True).splitlines()[-1]
        def control():
            return self.run_module(stage, "gui", status=True)["playbackControl"]
        def xdo(*args):
            subprocess.run(["xdotool", *args], env=booth.environment, check=True)
        def down():
            return self.client.request("object.get", {"objectName": "partyPlaybackButton", "property": "down"})
        def press():
            x,y,w,h = control()["bounds"]
            xdo("mousemove", "--sync", "--window", win, str(x + w // 2), str(y + h // 2), "mousedown", "1")
            booth.eventually(down, "Qt did not receive the playback press")

        booth.eventually(lambda: control()["enabled"] and control()["label"].startswith("Svira"), "pause was not presented")
        press()
        try:
            report = self.reload("agent_snippet_audio_pulse.so", "agent_snippet_party_stage.so")
            self.assertTrue(all(row["mode"] == "coordinated" for row in report["reloads"]))
            stage = next(row["loaded"]["moduleId"] for row in report["reloads"]
                         if row["loaded"]["name"] == "LARICS / LYRICS party stage")
            self.assertTrue(down(), "drawing selection cancelled the retained press")
            set_paused(True)
            booth.eventually(lambda: control()["enabled"] and control()["label"].startswith("Pauzirano"),
                              "the new pause state was not presented before release")
        finally:
            xdo("mouseup", "1")
        booth.eventually(lambda: not down(), "Qt did not receive release")
        self.assertEqual(booth.server.playback_requests, [], "release sent resume for a press that intended pause")

        # Dragging out uses Qt's normal cancellation, even with a valid intent.
        set_paused(True)
        booth.eventually(lambda: control()["enabled"], "fake playback became stale before the cancellation check")
        xdo("mousemove", "--sync", "--window", win, "1", "1")
        press()
        try:
            xdo("mousemove", "--sync", "--window", win, "1", "1")
        finally:
            xdo("mouseup", "1")
        booth.eventually(lambda: not down(), "Qt did not cancel the outside release")
        self.assertEqual(booth.server.playback_requests, [])
        # A non-pointer activation uses the currently presented intent, not the cancelled gesture.
        set_paused(True)
        booth.eventually(lambda: control()["enabled"], "fake playback became stale before non-pointer activation")
        self.client.request("widget.click", {"objectName": "partyPlaybackButton"})
        booth.eventually(lambda: len(booth.server.playback_requests) == 1, "activation did not resume")
        self.assertEqual([r["paused"] for r in booth.server.playback_requests], [False])

    def test_two_drawing_replacements_keep_the_original_audio_binding(self) -> None:
        audio, stage = "agent_snippet_audio_pulse.so", "agent_snippet_party_stage.so"
        installed = self.up()
        original = installed[audio]["id"]
        def listed(module):
            return next(m for m in self.client.request("module.list", {}) if m["id"] == module)

        original_path = listed(original)["path"]

        def step():
            entries = [e for e in self.client.request("patch.entries", {}) if e["symbol"] == "cube_step_builtin"]
            self.assertEqual(len(entries), 1, entries)
            return entries[0]

        before = step()
        binding = before["selectedBinding"]
        self.assertEqual(before["selectedOwner"], original)
        self.assertIn({"id": binding, "owner": original}, before["bindings"])
        previous = original
        # First replace audio alone; then switch audio and stage together. The
        # second outgoing audio ID is not the generation that installed the binding.
        for files in ((audio,), (audio, stage)):
            report = self.reload(*files)
            audio_result = next(row for row in report.get("reloads", [report]) if row["supersedes"] == previous)
            self.assertEqual(audio_result["mode"], "coordinated")
            incoming = audio_result["loaded"]["moduleId"]
            self.assertNotIn(incoming, (previous, original))
            name = audio_result["loaded"]["name"]
            self.assertEqual(self.client.request("stash.get", {"key": name + "/installed"})["moduleId"], incoming)
            self.assertEqual(listed(incoming)["runtimePath"], original_path)
            self.assertEqual(step(), before, "selecting drawing code changed the existing patch entry")
            previous = incoming

        # Release through the selected successor. The release uses the
        # original host context to give up the binding that belongs to the
        # retained runtime.
        op = self.client.request("snippet.release", {"moduleId": previous})
        done = self.client.wait_for_operation(op["operationId"], timeout=20)["data"]
        self.assertEqual(done["outcome"], "completed", done)
        self.assertTrue(done["result"]["removed"], done)
        self.assertNotIn(binding, [b["id"] for b in step()["bindings"]])
        reinstall = self.run_module(previous, "render", restore=False, device=self.stage.audio_device)
        self.assertTrue(reinstall["installed"], reinstall)
        fresh = step()
        self.assertEqual(fresh["selectedOwner"], previous)
        self.assertNotEqual(fresh["selectedBinding"], binding)

    def test_the_orbit_and_the_ring_come_up_as_they_were(self) -> None:
        # The stage selects the scene's effects from the party state, so these
        # two are reloaded on the fixture's host, and the stage has not run
        # there.
        orbit, ring = self.stage.geometry_modules["orbit_sphere"], self.stage.geometry_modules["mobius_ring"]
        self.run_module(orbit, "render")
        self.run_module(ring, "render", radius=3.0)
        for path, before in (("agent_snippet_orbit_sphere.so", orbit), ("agent_snippet_mobius_ring.so", ring)):
            with self.subTest(path=path):
                state = self.run_module(before, "render", handover=True)
                self.assertTrue(state["installed"])
                report = self.reload(path)
                self.assertEqual(report["executor"], {"executor": "render", "source": "descriptor"})
                self.assertEqual(self.run_module(str(report["loaded"]["moduleId"]), "render", handover=True), state)
        self.assertEqual(state["radius"], 3.0)

    def test_the_ring_keeps_its_shape_while_it_is_off(self) -> None:
        # A radius set before the ring was switched off stays with the ring: a
        # generation that comes up with the ring off hands the radius on,
        # reload after reload, and the ring comes back with it.
        ring = self.stage.geometry_modules["mobius_ring"]
        self.run_module(ring, "render", radius=4.5)
        self.run_module(ring, "render", remove=True)
        state = self.run_module(ring, "render", handover=True)
        self.assertEqual((state["installed"], state["radius"]), (False, 4.5))
        for generation in range(2):
            with self.subTest(reload=generation + 1):
                ring = str(self.reload("agent_snippet_mobius_ring.so")["loaded"]["moduleId"])
                self.assertEqual(self.run_module(ring, "render", handover=True), state)
        self.assertEqual(self.run_module(ring, "render")["radius"], 4.5)

    def check_stage(self, draft: dict, rows: list):
        def check(stage: str) -> None:
            restored = self.run_module(stage, "gui", getComposerDraft=True)["composerDraft"]
            for field in ("text", "cursor", "anchor"):
                self.assertEqual(restored[field], draft[field], field)
            status = self.run_module(stage, "gui")
            self.assertTrue(status["panelVisible"])
            self.assertEqual([job["line"] for job in status["console"]["jobs"]][:len(rows)], rows)
        return check

    def test_reloading_the_stage_runs_it_under_gui_and_the_host_lives(self) -> None:
        # A reload must run a new stage generation under gui. Under render the
        # generation runs inside the cube's paint, and with the dance in the
        # scene the live host aborted in free() from the stage's playback
        # timer.
        stage = self.up()["agent_snippet_party_stage.so"]["id"]
        for _ in range(3):
            report = self.reload("agent_snippet_party_stage.so", release_first=True)
            self.assertEqual(report["mode"], "release-first")
            self.assertEqual(report["executor"], {"executor": "gui", "source": "descriptor"})
            stage = str(report["loaded"]["moduleId"])
            self.assertEqual(self.executors()[stage], "gui")
            time.sleep(3)
            self.assertIsNone(self.stage.process.poll(), "the host ended after the reload")
            self.assertEqual(self.run_module(stage, "gui")["sceneDepth"]["error"], "")

    def test_a_reload_of_the_stage_and_the_dance_together_keeps_both_states(self) -> None:
        ids = {path: module["id"] for path, module in self.up().items()}
        self.run_module(ids["agent_snippet_party_stage.so"], "gui", composerDraft={"text": "Oboje odjednom.", "cursor": 3, "anchor": 3})
        self.run_module(ids["agent_snippet_party_dance.so"], "gui", act="kolo")
        files = ("agent_snippet_party_stage.so", "agent_snippet_party_dance.so")
        def objects():
            return [self.client.request("object.describe", {"objectName": name})["id"]
                    for name in ("partyStage", "partyDance")]

        before = objects()
        refusal = self.reload(*files, code=1)
        self.assertEqual(objects(), before, "refusing the mixed set must leave both objects in place")
        self.assertEqual(len(refusal["reloads"]), len(files))
        for file, row in zip(files, refusal["reloads"]):
            self.assertEqual(row["mode"], "coordinated-refused", row)
            self.assertFalse(row["installed"])
            mark = self.client.request("stash.get", {"key": row["loaded"]["name"] + "/installed"})
            self.assertEqual(mark["moduleId"], ids[file])
        report = self.reload(*files, release_first=True)
        self.assertTrue(report["installed"], report)
        stage, dance = (str(r["loaded"]["moduleId"]) for r in report["reloads"])
        self.assertEqual(self.run_module(stage, "gui", getComposerDraft=True)["composerDraft"]["text"], "Oboje odjednom.")
        self.assertEqual(self.run_module(dance, "gui")["act"], "kolo")
        self.assertEqual(sum(1 for o in self.client.request("object.list", {}) if o.get("objectName") == "partyDance"), 1)

    def test_a_reload_checks_what_the_party_modules_declare_they_keep(self) -> None:
        # The stage, the dance and the controller's endpoint declare which
        # parts of their state must survive a change (QTRA_KEEP, read from
        # their interface records by tools/host_state.py), and a reload reads
        # the host before and after and compares them. Each declared check is
        # compared here and passes.
        import module_interface
        ids = {path: module["id"] for path, module in self.up().items()}
        stage = ids["agent_snippet_party_stage.so"]
        self.run_module(stage, "gui", composerDraft={"text": "Provjera prije i poslije.", "cursor": 2, "anchor": 2},
                        panel=True)
        self.run_module(ids["agent_snippet_party_dance.so"], "gui", lensZoom=False)
        # The stage retains its drawing runtime and the dance does not, so the
        # two are replaced together by releasing first.
        status, report = self.agentctl("reload", str(BUILD / "agent_snippet_party_stage.so"),
                                       str(BUILD / "agent_snippet_party_dance.so"), "--release-first")
        self.assertEqual(status, 0, report)
        self.assertIsNone(self.stage.process.poll(), "the host ended during the reload")
        results = {result["check"]: result for result in report["checks"]["results"]}
        names = {"agent_snippet_party_stage.so": "LARICS / LYRICS party stage",
                 "agent_snippet_party_dance.so": "LARICS procedural party dance", "agent_snippet_des.so": None}
        declared = []
        for path, name in names.items():
            keep = module_interface.read(BUILD / path)["keep"]
            declared += [f"object:{o}" for o in keep["objects"]]
            declared += [f"{name}#{field}" for spec in keep["requests"] for field in spec["fields"]]
        self.assertIn("object:qtraDes/qtraDesEngine", declared)
        for name in ["host", "stayed", "patch.entries", "shared.index", "successor:LARICS / LYRICS party stage",
                     "successor:LARICS procedural party dance", *declared]:
            with self.subTest(check=name):
                # A performer is listed in keepClear.avoids only after it has
                # moved out of a region. A stage that has just come up has not
                # moved a performer yet, so that one check may find the list
                # empty before and after the reload.
                allowed = {"passed", "not compared"} if name.endswith("keepClear.avoids.*") else {"passed"}
                self.assertIn(results[name]["outcome"], allowed, results[name])
        self.assertEqual(results["LARICS procedural party dance#lensZoom"]["value"], False)
        self.assertTrue(results["LARICS / LYRICS party stage#composerDraft.composerId"]["value"])
        self.assertEqual(results["LARICS / LYRICS party stage#des.problems"]["value"], [])
        # The requests sent by the checks do not change the installation: the
        # installed marks belong to the new generations and stay theirs.
        for result in report["reloads"]:
            name = result["loaded"]["name"]
            self.assertEqual(self.client.request("stash.get", {"key": f"{name}/installed"})["moduleId"],
                             str(result["loaded"]["moduleId"]))

    def test_a_stage_that_fails_to_come_up_leaves_its_state_for_the_previous_generation(self) -> None:
        stage = self.up()["agent_snippet_party_stage.so"]["id"]
        self.run_module(stage, "gui", composerDraft={"text": "Ovo se vraća.", "cursor": 2, "anchor": 2})
        # A composer request to a generation that does not have a stage yet
        # fails before the generation builds one.
        report = self.reload("agent_snippet_party_stage.so", request='{"getComposerDraft": true}', code=1, release_first=True)
        self.assertFalse(report["installed"])
        self.assertEqual(report["mode"], "release-first")
        self.assertEqual(report["handover"]["outcome"], "released")
        self.assertEqual(report["finished"]["data"]["outcome"], "failed")
        self.assertEqual(self.run_module(stage, "gui")["active"], True)
        self.assertEqual(self.run_module(stage, "gui", getComposerDraft=True)["composerDraft"]["text"], "Ovo se vraća.")
        self.assertEqual(self.client.request("stash.get", {"key": "LARICS / LYRICS party stage/installed"})["moduleId"], stage)


    def controller(self, stage: str) -> dict:
        """Return the stage's answer with the controller's model, after checking
        the model against the controller's invariants (des_problems in the
        stage fixture)."""
        status = self.run_module(stage, "gui", desModel=True)
        self.assertEqual(fixture.des_problems(status["desModel"], status["deliveries"]), [], status["des"])
        return status

    def test_coordinated_stage_selection_keeps_the_delivery_in_progress(self) -> None:
        file = "agent_snippet_party_stage.so"
        original = self.up()[file]["id"]
        # Prepare the candidate before starting the robot. The test compares
        # the robot's journey and its claim on a resource across the selection.
        copy = shutil.copy2(BUILD / file, self.stage.folder / file)
        loaded = self.client.request("snippet.load", {"path": str(copy)})
        pair = {"outgoing": original, "incoming": loaded["moduleId"]}
        self.assertTrue(self.client.request("snippet.replace", {"pairs": [pair]})["ready"])
        self.run_module(original, "gui", runCommand="/robot VIV Nastavljam istu dostavu.", sender="test")
        self.stage.eventually(lambda: any(d["kind"] == "VIV" for d in self.run_module(original, "gui")["deliveries"]),
                              "VIV did not start the delivery to be retained")
        before = self.controller(original)
        delivery = next(d for d in before["deliveries"] if d["kind"] == "VIV")
        self.assertIn("robot.VIV", before["des"]["held"])
        selected = self.client.request("snippet.replace", {"pairs": [pair], "apply": True})
        self.assertTrue(selected["applied"], selected)
        self.assertEqual(selected["unconfirmed"], [])
        after = self.controller(loaded["moduleId"])
        self.assertEqual([(d["token"], d["text"]) for d in after["deliveries"] if d["kind"] == "VIV"],
                         [(delivery["token"], delivery["text"])])
        self.assertIn("robot.VIV", after["des"]["held"])

    def test_a_reload_of_the_stage_with_a_delivery_in_progress_returns_its_resources(self) -> None:
        ids = {path: module["id"] for path, module in self.up().items()}
        stage = ids["agent_snippet_party_stage.so"]
        # The agent's rule and the robot on its way belong to different owners:
        # the rule belongs to the controller, and the delivery to the stage
        # generation.
        edit = self.run_module(stage, "gui", rules={"carry.MORUS": None})["rulesEdit"]
        self.assertTrue(edit["applied"], edit)
        self.run_module(stage, "gui", runCommand="/robot VIV Na putu kroz zamjenu.", sender="test")
        self.stage.eventually(lambda: any(d["kind"] == "VIV" for d in self.run_module(stage, "gui")["deliveries"]), "VIV did not set off")
        before = self.controller(stage)
        self.assertIn("robot.VIV", before["des"]["held"])
        token = next(d["token"] for d in before["deliveries"] if d["kind"] == "VIV")
        report = self.reload("agent_snippet_party_stage.so", release_first=True)
        self.assertEqual(report["mode"], "release-first")
        new = str(report["loaded"]["moduleId"])
        after = self.controller(new)
        # The old generation's delivery ended with it and returned the robot;
        # the port, the engine and the agent's rule stayed.
        self.assertNotIn(token, [d["token"] for d in after["deliveries"]])
        self.assertGreaterEqual(after["desModel"]["returnedResources"], before["desModel"]["returnedResources"] + 1)
        self.assertEqual((after["des"]["port"], after["des"]["engineObject"]), (before["des"]["port"], before["des"]["engineObject"]))
        self.assertNotIn("carry.MORUS", {rule["key"] for rule in after["desModel"]["rules"]})
        self.assertEqual([o["source"] for o in after["desModel"]["overlays"]], ["agent"])
        # The new generation sends its own robots.
        self.run_module(new, "gui", runCommand="/robot VIV Opet ja.", sender="test")
        self.stage.eventually(lambda: any(d["kind"] == "VIV" for d in self.run_module(new, "gui")["deliveries"]), "VIV did not set off again")
        self.controller(new)

    def test_a_reload_of_the_stage_hands_over_everything_it_keeps(self) -> None:
        # The new generation hands over the same record as its predecessor, the
        # composer's identity and revision included, so a cue bound to the
        # draft by the DJ's desk before the reload applies after it.
        stage = self.up()["agent_snippet_party_stage.so"]["id"]
        self.run_module(stage, "gui", composerDraft={"text": "Pusti nešto veselo", "cursor": 4, "anchor": 4}, panel=True)
        self.run_module(stage, "gui", runCommand="/pomoć", sender="test")
        self.stage.eventually(lambda: self.run_module(stage, "gui")["console"]["jobs"], "the command did not make a console row")
        before = self.run_module(stage, "gui", handover=True)
        draft = self.run_module(stage, "gui", getComposerDraft=True)["composerDraft"]
        report = self.reload("agent_snippet_party_stage.so")
        self.assertEqual(report["handedOver"]["record"], before, "the stash did not hold the state handed over by the stage")
        new = str(report["loaded"]["moduleId"])
        self.assertEqual(self.run_module(new, "gui", handover=True), before)
        binding = {key: draft[key] for key in ("guestId", "composerId", "draftRevision", "text", "editorMode")}
        self.assertEqual(self.run_module(new, "gui", getComposerDraft=True)["composerDraft"]["composerId"], draft["composerId"])
        result = self.run_module(new, "gui", setSearchIntent={**binding, "intent": "chat"})["searchIntentResult"]
        self.assertEqual(result, {"applied": True, "effectiveIntent": "chat"})

    def test_producer_drain_finishes_countdown_and_stops_rotation(self) -> None:
        installed = self.up()
        stage = installed["agent_snippet_party_stage.so"]["id"]
        dance = installed["agent_snippet_party_dance.so"]["id"]
        endpoint = installed["agent_snippet_des.so"]["id"]

        def drain(action="status"):
            return self.run_module(endpoint, "gui", verb="drain", arguments={"action": action})

        self.run_module(dance, "gui", act="auto", startAct="kolo", formSeconds=1)
        self.run_module(stage, "gui", runCommand="/odbrojavanje 2")
        self.stage.eventually(lambda: self.run_module(stage, "gui", status=True)["des"]["active"].get("counting"),
                              "the first countdown did not start")
        paused = drain("pause")
        self.assertTrue(paused["paused"])
        self.assertFalse(paused["drained"], paused)
        act = self.run_module(dance, "gui", status=True)["act"]
        self.run_module(stage, "gui", runCommand="/odbrojavanje 5")
        self.stage.eventually(lambda: drain()["drained"], "the active countdown or its finale did not finish", seconds=20)
        self.assertEqual(self.run_module(dance, "gui", status=True)["act"], act)
        self.assertGreaterEqual(drain()["rejected"], 1)
        self.assertFalse(drain("resume")["paused"])
        self.stage.eventually(lambda: any(k.startswith("act.") for k in
                                            self.run_module(stage, "gui", status=True)["des"]["active"]),
                              "rotation did not resume")
        self.assertNotIn("counting", self.run_module(stage, "gui", status=True)["des"]["active"])

    def test_a_reload_of_the_dance_continues_the_rotation_where_it_was(self) -> None:
        # The rotation moves on at least once, then waits ten minutes, so the
        # reload happens mid-act with a cycle past the first act and a timer
        # started in the past. The new generation dances the same act, on the
        # floor, and keeps the cycle and the timer's start, whether the dance
        # is reloaded alone or together with the stage.
        ids = {path: module["id"] for path, module in self.up().items()}
        stage, dance = ids["agent_snippet_party_stage.so"], ids["agent_snippet_party_dance.so"]
        for files in (["agent_snippet_party_dance.so"], ["agent_snippet_party_stage.so", "agent_snippet_party_dance.so"]):
            with self.subTest(files=files):
                self.run_module(dance, "gui", act="auto", formSeconds=1)
                self.stage.eventually(lambda: self.run_module(dance, "gui", handover=True)["resume"]["cycle"] > 0,
                                      "the rotation did not move on")
                self.run_module(dance, "gui", formSeconds=600)
                time.sleep(.5)
                before = self.run_module(dance, "gui", handover=True)["resume"]
                act = self.run_module(dance, "gui")["act"]
                self.assertGreater(before["cycle"], 0)
                self.assertLess(before["formStartedAt"], time.time() * 1000)
                report = self.reload(*files, release_first=len(files) > 1)
                reloads = report["reloads"] if "reloads" in report else [report]
                stage, dance = (str(r["loaded"]["moduleId"]) for r in reloads) if len(reloads) == 2 else (stage, str(reloads[0]["loaded"]["moduleId"]))
                handed = reloads[-1]["handedOver"]["record"]["resume"]
                status = self.run_module(dance, "gui")
                self.assertEqual(status["act"], act)
                after = self.run_module(dance, "gui", handover=True)["resume"]
                # Each snapshot records the running act clock and the wall time
                # of that reading. Everything else, including the rotation and
                # confetti start, stays unchanged through release and install.
                def fixed(snapshot):
                    return {k: v for k, v in snapshot.items() if k not in ("clockSeconds", "clockAt")}

                for earlier, later in ((before, handed), (handed, after)):
                    self.assertEqual(fixed(later), fixed(earlier))
                    elapsed = (later["clockAt"] - earlier["clockAt"]) / 1000
                    self.assertGreaterEqual(elapsed, 0)
                    self.assertAlmostEqual(later["clockSeconds"] - earlier["clockSeconds"], elapsed, delta=.5)
                self.assertEqual(status["nextActAt"], before["formStartedAt"] + before["formIntervalMs"])
                acts = lambda: {key for key in self.run_module(stage, "gui")["des"]["active"] if key.startswith("act.")}
                self.stage.eventually(lambda: acts() == {"act." + act}, f"the new generation's {act} did not take the floor")

    def test_a_reload_of_the_dance_with_an_act_on_the_floor_keeps_the_floor_held_once(self) -> None:
        ids = {path: module["id"] for path, module in self.up().items()}
        stage, dance = ids["agent_snippet_party_stage.so"], ids["agent_snippet_party_dance.so"]
        acts = lambda: {key for key in self.run_module(stage, "gui")["des"]["active"] if key.startswith("act.")}
        self.run_module(dance, "gui", act="kolo")
        self.stage.eventually(lambda: acts() == {"act.kolo"}, "the kolo did not take the floor")
        before = self.controller(stage)
        report = self.reload("agent_snippet_party_dance.so")
        new = str(report["loaded"]["moduleId"])
        self.assertEqual(self.run_module(new, "gui")["act"], "kolo")
        # The old generation's act left with it and returned the floor; the new
        # generation's kolo holds it now.
        self.stage.eventually(lambda: acts() == {"act.kolo"}, "the new generation's kolo did not take the floor")
        after = self.controller(stage)
        self.assertGreaterEqual(after["desModel"]["returnedResources"], before["desModel"]["returnedResources"] + 1)
        self.assertEqual(next(r for r in after["desModel"]["resources"] if r["key"] == "floor")["holders"], ["kolo"])


if __name__ == "__main__":
    unittest.main()
