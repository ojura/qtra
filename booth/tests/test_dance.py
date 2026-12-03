"""Tests of the party dance, the visual layer separate from the stage, on a
private display with synthetic beats."""
from __future__ import annotations

import json
import os
import re
from pathlib import Path
import shutil
import socket
import subprocess
import tempfile
import threading
import time
import unittest

import test_stage as fixture
from agentctl import ProtocolError

# PROP_REST_SECONDS is how much of the dance's time the prop test waits,
# in each act, to see every carrier's prop at rest. The test fails when the
# dance draws no frame for fixture.STALL_SECONDS.
PROP_REST_SECONDS = 20


class BeatStream:
    def __init__(self, path):
        self.path = str(path)
        self.server = socket.socket(socket.AF_UNIX)
        self.server.bind(self.path)
        self.server.listen(1)
        self.server.settimeout(.1)
        self.stop_event = threading.Event()
        self.subscribed = threading.Event()
        self.client = None
        self.subscriptions = []
        self.thread = threading.Thread(target=self.serve, daemon=True)
        self.thread.start()

    def serve(self):
        while not self.stop_event.is_set():
            try:
                client, _ = self.server.accept()
            except socket.timeout:
                continue
            except OSError:
                return
            self.client = client
            client.settimeout(.1)
            buffer = b""
            while not self.stop_event.is_set():
                try:
                    chunk = client.recv(4096)
                    if not chunk:
                        break
                    buffer += chunk
                    if b"\n" in buffer:
                        self.subscriptions.append(json.loads(buffer.split(b"\n", 1)[0]))
                        self.subscribed.set()
                        buffer = b""
                except socket.timeout:
                    continue
                except OSError:
                    break
            client.close()

    def beat(self, count):
        self.client.sendall((json.dumps({"event": "audio.beat", "data": {
            "count": count, "strength": 1.1, "bpm": 128, "bass": .8, "centroid": .3}}) + "\n").encode())

    def disconnect(self):
        self.subscribed.clear()
        self.client.shutdown(socket.SHUT_RDWR)

    def stop(self):
        self.stop_event.set()
        if self.client:
            try:
                self.client.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
        self.server.close()
        self.thread.join(2)


@unittest.skipUnless(fixture.can_draw(), "a private display is required")
class PartyDance(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        fixture.build_fixture("test_party_dance_layout_shift")

    def setUp(self):
        self.stage = fixture.PartyStage()
        self.addCleanup(self.stage.doCleanups)
        self.stage.setUp()
        self.client = self.stage.client
        self.stage.state["scene"]["audioActStartedAt"] = int(time.time() * 1000)
        self.stage.write_state()
        self.stage.run_stage(stateFile=str(self.stage.state_file))
        windows = subprocess.check_output(["xdotool", "search", "--pid", str(self.stage.process.pid),
                                           "--name", "LARICS"], env=self.stage.environment, text=True).splitlines()
        subprocess.run(["xdotool", "windowsize", "--sync", windows[-1], "2560", "1600"],
                       env=self.stage.environment, check=True)
        subprocess.run(["xdotool", "windowfocus", windows[-1]], env=self.stage.environment, check=True)
        self.beats = BeatStream(self.stage.folder / "beats.sock")
        self.addCleanup(self.beats.stop)
        self.module = self.client.request("snippet.load", {
            "path": str(fixture.BUILD / "agent_snippet_party_dance.so")})["moduleId"]
        # The stage's end-of-test check of the controller runs in the stage's
        # own cleanups, and this test would not report a failure there, so the
        # check runs in this test's cleanup instead.
        self.stage.check_controller = False
        self.addCleanup(self.check_controller)

    def check_controller(self):
        self.stage.check_controller = True
        try:
            self.stage.check_controller_after_test()
        finally:
            self.stage.check_controller = False

    def new_generation(self, name):
        """Load a copy of a module's library as a new generation."""
        copy = self.stage.folder / f"{name}-next-{time.monotonic_ns()}.so"
        shutil.copyfile(fixture.BUILD / f"agent_snippet_{name}.so", copy)
        return self.client.request("snippet.load", {"path": str(copy)})["moduleId"]

    def run_dance(self, **request):
        operation = self.client.request("snippet.run", {"moduleId": self.module, "executor": "gui", "request": request})
        result = self.client.wait_for_operation(operation["operationId"], timeout=fixture.STALL_SECONDS)["data"]
        self.assertEqual(result["outcome"], "completed", result)
        return result["result"]

    def board_client(self, name):
        """Forget the test client's registrations before checking the controller, even if an assertion fails."""
        endpoint = self.stage.load_endpoint()
        self.addCleanup(self.stage.release_endpoint, endpoint)

        def request(verb, *, refused=False, **arguments):
            reply = endpoint(verb=verb, arguments=arguments, client=name)
            if refused:
                self.assertIn("error", reply, reply)
            else:
                self.assertNotIn("error", reply, reply)
            return reply

        self.addCleanup(request, "forget")
        return request

    def test_every_word_of_every_command_is_listed_and_completed(self):
        """The command list for "/" and the output of /moduli and /pomoć
        contain every word of every registered command, the act jumps
        included, and completion offers exactly the words that start with the
        typed text. /pomoć gives each command one row, so each word appears
        once, and a run that writes more lines than the console keeps reports
        the number of lines left out."""
        import unicodedata

        def fold(word):
            word = word.casefold().replace("đ", "d")
            return "".join(c for c in unicodedata.normalize("NFD", word) if unicodedata.category(c) != "Mn")

        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path)
        words = ["/" + w for command in self.stage.run_stage()["magicCommands"]["commands"] for w in command["words"]]
        for act in ("disko", "trake", "konga", "stadion", "kolo", "tramvaj", "matrica"):
            self.assertIn("/" + act, words)
        listed = [s.strip() for s in self.stage.magic("/", enter=False)["commands"]["suggestions"]]
        self.assertEqual(sorted(listed), sorted(words), "the list for / is not every word")
        for line in ("/moduli", "/pomoć"):
            self.stage.magic(line)
            job = self.stage.console_job(line, "ok")
            self.assertEqual(job["omitted"], 0, f"{line} wrote more lines than the console keeps")
            text = [o["text"] for o in job["output"]]
            shown = [token.strip(",") for row in text for token in row.split()]
            self.assertEqual([w for w in words if w not in shown], [], f"{line} leaves words out")
        # /pomoć writes a group heading, then one row per command that starts
        # with the command's first word, so every word is shown exactly once.
        listed_commands = [c for c in self.stage.run_stage()["magicCommands"]["commands"] if c["words"]]
        rows = [o["text"] for o in self.stage.console_job("/pomoć", "ok")["output"] if o["kind"] == "info"]
        self.assertEqual([row.split()[0] for row in rows], ["/" + c["words"][0] for c in listed_commands])
        shown = [word for row in rows
                 for word in [row.split()[0]] + (row.split("  = ")[1].split(", ") if "  = " in row else [])]
        self.assertEqual(sorted(shown), sorted(words), "/pomoć shows a word twice or leaves one out")
        # A run that writes more lines than the console keeps reports the
        # number of lines left out, and 90 declared commands make /pomoć that
        # long.
        self.stage.run_stage(commands=[{"name": f"proba{i}", "steps": [{"caption": "Proba"}]} for i in range(90)])
        self.stage.magic("/pomoć")
        job = self.stage.console_job("/pomoć", "ok")
        commands = [c for c in self.stage.run_stage()["magicCommands"]["commands"] if c["words"]]
        written = len(commands) + len({c["group"] for c in commands})
        self.assertEqual((len(job["output"]), job["omitted"]), (80, written - 80), job["notice"])
        self.stage.run_stage(commands=[])
        for prefix in sorted({fold(w)[:2] for w in words}):
            offered = [s.strip() for s in self.stage.magic(prefix, enter=False)["commands"]["suggestions"]]
            self.assertEqual(sorted(offered), sorted(w for w in words if fold(w).startswith(prefix)), prefix)

    def test_beat_animation_act_change_and_release_preserve_desk(self):
        self.stage.set_text("partyMessage", "Dino, pa još Dino.\nI ples!")
        self.client.request("object.invoke", {"objectName": "partyMessage", "method": "setFocus"})
        self.assertTrue(self.client.request("object.get", {"objectName": "partyMessage", "property": "focus"}))
        original = self.stage.run_stage(getComposerDraft=True)
        original_bounds = self.stage.magic_bounds()
        first = self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path)
        self.assertEqual(first["act"], "disco")
        self.assertTrue(self.beats.subscribed.wait(3), "beat stream did not subscribe")
        self.assertEqual(self.beats.subscriptions[0]["params"]["prefixes"], ["audio.beat"])
        self.beats.beat(7)
        self.stage.eventually(lambda: self.run_dance()["beats"] == 7, "beat did not reach the layer")
        active = self.run_dance()
        self.assertGreater(active["pulse"], 0)
        self.assertEqual(active["bpm"], 128)
        self.assertEqual(active["width"], active["parentWidth"])
        self.assertLess(active["width"], 2560)
        # The animation must repaint without help from status calls. A status
        # call repaints at most once, so more than two frames between two
        # status calls were drawn by the animation's timer.
        self.stage.rise(self.run_dance, "frames", 2, "animation timer stopped")
        for index, (title, theme) in enumerate([
                ("Volim piti", "bottles"), ("Koktel ljubavi", "cocktail"),
                ("Gdje Sam Bio", "compass"), ("Podigla Me Iz Pepela", "embers"),
                ("Maslačak", "dandelion")]):
            self.stage.state["nowPlaying"].update(uid=f"song-{index}", uri=f"spotify:track:fixture{index}", title=title)
            self.stage.write_state()
            self.stage.eventually(lambda: self.run_dance()["theme"] == theme, f"theme did not follow {title}")
        song = self.run_dance()
        self.stage.state["nowPlaying"]["progressMs"] += 1000
        self.stage.state["queue"] = [{"title": "Volim piti", "uid": "queued-only"}]
        self.stage.write_state()
        time.sleep(.6)
        self.assertEqual(self.run_dance()["songRevision"], song["songRevision"], "progress/queue changed the current song artwork")
        for occurrence in ("unmatched-one", "unmatched-two"):
            revision = self.run_dance()["songRevision"]
            self.stage.state["nowPlaying"].update(uid=occurrence, title="An original fixture tune")
            self.stage.write_state()
            self.stage.eventually(lambda: self.run_dance()["songRevision"] > revision, "new occurrence did not update the artwork")
            current = self.run_dance()
            if occurrence == "unmatched-one": first_default = current["theme"]
            else: self.assertNotEqual(current["theme"], first_default, "default musical motif did not change")
        self.stage.state["scene"]["audioActStartedAt"] += 600000
        self.stage.write_state()
        time.sleep(.55)
        self.assertEqual(self.run_dance()["act"], "disco", "a background anchor still controls the independent form cycle")
        self.run_dance(act="streamers")
        self.stage.eventually(lambda: self.run_dance()["act"] == "streamers", "scheduled act did not change")
        self.beats.disconnect()
        self.assertTrue(self.beats.subscribed.wait(3), "beat stream did not reconnect")
        self.beats.beat(8)
        self.stage.eventually(lambda: self.run_dance()["beats"] == 8, "beat stream did not recover")
        self.run_dance(act="conga")
        self.stage.eventually(lambda: self.run_dance()["act"] == "conga", "third act did not start")
        self.run_dance(act="stadium")
        self.stage.eventually(lambda: self.run_dance()["act"] == "stadium", "fourth act did not start")
        after = self.stage.run_stage(getComposerDraft=True)
        self.assertEqual(after["composerDraft"], original["composerDraft"])
        self.assertEqual(self.stage.magic_bounds(), original_bounds)
        self.assertTrue(self.client.request("object.get", {"objectName": "partyMessage", "property": "focus"}))
        self.assertTrue(self.run_dance(restore=True)["removed"])
        with self.assertRaises(ProtocolError):
            self.client.request("object.get", {"objectName": "partyDance", "property": "width"})
        self.assertEqual(self.stage.run_stage(getComposerDraft=True)["composerDraft"], original["composerDraft"])
        reloaded = self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path)
        self.assertEqual(reloaded["act"], "stadium")
        self.assertEqual(reloaded["songRevision"], current["songRevision"])
        self.assertEqual(reloaded["theme"], current["theme"])
        resumed = self.run_dance(act="auto", startAct="disco")
        self.assertEqual(resumed["act"], "disco")
        self.assertTrue(resumed["autoActs"])
        self.run_dance(restore=True)

    def test_kolo_and_tram_rotate_independently_and_preserve_desk(self):
        self.stage.set_text("partyMessage", "Kolo i tramvaj, molim.")
        self.client.request("object.invoke", {"objectName": "partyMessage", "method": "setFocus"})
        draft = self.stage.run_stage(getComposerDraft=True)["composerDraft"]
        bounds = self.stage.magic_bounds()
        first = self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path, act="kolo")
        self.assertEqual(first["formIntervalMs"], 60000)
        self.assertEqual(first["formation"], "closed-ring")
        self.assertEqual(first["availableActs"], ["disco", "streamers", "conga", "stadium", "kolo", "tram", "matrix"])
        self.stage.eventually(lambda: self.run_dance()["frames"] > 3, "the new circle did not render")
        before = self.run_dance()["frames"]
        tram = self.run_dance(act="tram")
        self.assertEqual(tram["formation"], "tram-passengers")
        self.stage.eventually(lambda: self.run_dance()["frames"] > before + 3, "the tram did not render")
        self.run_dance(act="auto", startAct="kolo", formSeconds=1)
        self.stage.state_file.write_text("{broken")
        self.stage.eventually(lambda: self.run_dance()["act"] == "tram", "form rotation depended on state-file updates")
        self.assertTrue(self.run_dance()["stateError"])
        # The rotation moves on while the test reads, releases and reloads the
        # dance. Tram is put on stage again with an interval of
        # fixture.STALL_SECONDS, so the reload finishes before the rotation
        # moves on, also on a slow host, and the reloaded dance must keep the
        # act and the remaining interval.
        scheduled = self.run_dance(startAct="tram", formSeconds=fixture.STALL_SECONDS)
        self.assertEqual(scheduled["act"], "tram")
        self.run_dance(restore=True)
        reloaded = self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path)
        self.assertEqual(reloaded["act"], "tram")
        self.assertEqual(reloaded["nextActAt"], scheduled["nextActAt"], "reload restarted the remaining form interval")
        self.assertEqual(reloaded["formIntervalMs"], fixture.STALL_SECONDS * 1000)
        # With a two-second interval, the rotation reaches the board and wraps
        # within the test.
        self.run_dance(formSeconds=2)
        self.stage.write_state()
        self.stage.eventually(lambda: self.run_dance()["act"] == "matrix", "the controller's board did not follow the tram")
        self.stage.eventually(lambda: self.run_dance()["act"] == "disco", "the seven-form cycle did not wrap")
        self.run_dance(act="kolo", formSeconds=1)
        time.sleep(1.15)
        held = self.run_dance()
        self.assertEqual(held["act"], "kolo", "automatic rotation overrode a manual form choice")
        self.assertFalse(held["autoActs"])
        self.assertEqual(held["nextActAt"], 0)
        self.assertEqual(self.stage.run_stage(getComposerDraft=True)["composerDraft"], draft)
        self.assertEqual(self.stage.magic_bounds(), bounds)
        self.assertTrue(self.client.request("object.get", {"objectName": "partyMessage", "property": "focus"}))
        self.assertFalse(self.stage.server.playback_requests or self.stage.server.skip_requests or self.stage.server.requests
                         or self.stage.server.message_attempts, "a visual form issued a playback or guest action")
        self.run_dance(restore=True)

    def test_acts_place_the_fleet_on_their_marks(self):
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path, act="tram")

        def actors():
            return {a["name"]: a for a in self.stage.run_stage()["sceneDepth"]["actors"]}

        def bottom(actor):
            return actor["bounds"][1] + actor["bounds"][3]

        self.stage.eventually(lambda: {"dance.tram.body", "fleet-VIV"} <= actors().keys(), "the tram act did not render")
        scene = actors()
        tram = scene["dance.tram.body"]
        for walker in ("fleet-VIV", "fleet-Navines"):
            # Walkers wait on the platform: nearer than the tram and below its wheels.
            self.assertLess(scene[walker]["depth"], tram["depth"], walker)
            self.assertGreater(bottom(scene[walker]), bottom(tram), walker)
        # The flyer stays above the roof, in front of the overhead wire.
        drone = scene["fleet-EagleRed"]
        self.assertLess(drone["depth"], tram["depth"])
        self.assertLessEqual(bottom(drone), tram["bounds"][1] + 4)
        for name in ("EagleRed", "VIV", "Navines"):
            self.assertIn(f"fleet-{name}-tag", scene)

        self.run_dance(act="kolo")
        self.stage.eventually(lambda: any(n.startswith("dance.kolo.dancer.") for n in actors()), "the kolo did not render")
        scene = actors()
        dancers = [a for n, a in scene.items() if n.startswith("dance.kolo.dancer.")]
        left = min(a["bounds"][0] for a in dancers)
        right = max(a["bounds"][0] + a["bounds"][2] for a in dancers)
        for walker in ("fleet-VIV", "fleet-Navines"):
            # The pair turns its own ring inside the kolo and does not block the dancers' path.
            box = scene[walker]["bounds"]
            self.assertLess(left, box[0]); self.assertGreater(right, box[0] + box[2])
        self.assertIn("fleet-EagleRed-shadow", scene)
        first = scene["fleet-VIV"]["bounds"]
        self.stage.eventually(lambda: actors()["fleet-VIV"]["bounds"][:2] != first[:2], "the inner pair did not move")
        self.run_dance(restore=True)

    def test_magic_box_drives_acts_and_confetti_and_follows_module_lifetime(self):
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path, act="auto")

        def names():
            return {c["name"] for c in self.stage.run_stage()["magicCommands"]["commands"]}

        self.stage.eventually(lambda: {"ples", "konfeti"} <= names(), "the dance did not register its commands")
        self.stage.magic("/kolo")
        self.assertEqual(self.run_dance()["act"], "kolo")
        self.assertTrue(self.run_dance()["autoActs"], "jumping to an act stopped the rotation")
        self.stage.magic("/ples zadrži")
        self.assertFalse(self.run_dance()["autoActs"])
        self.stage.magic("/ples tramvaj")
        self.assertEqual(self.run_dance()["act"], "tram")
        self.stage.magic("/konfeti")
        self.assertEqual(self.run_dance()["bursts"], 1)
        self.stage.eventually(lambda: any(a["name"].startswith("dance.confetti.burst.") for a in self.stage.run_stage()["sceneDepth"]["actors"]),
                              "the confetti burst did not reach the scene")
        # Confetti fly over the whole stage, photographs and cards included: every
        # piece of both kinds is a front actor on the top layer, outside scene depth.
        scene = self.stage.run_stage()["sceneDepth"]
        front = [a["name"] for a in scene["actors"] if a["front"]]
        self.assertTrue(front and all(name.startswith("dance.confetti.") for name in front), scene["actors"])
        self.assertTrue(any(name.startswith("dance.confetti.burst.") for name in front), front)
        self.assertTrue(scene["front"]["visible"], scene["front"])
        # The layer copies the pieces out of the scene's atlas.
        self.assertTrue(scene["front"]["sharesAtlas"], scene["front"])
        self.assertEqual(scene["front"]["quads"], len(front), scene["front"])
        before = scene["front"]["paints"]
        self.stage.eventually(lambda: self.stage.run_stage()["sceneDepth"]["front"]["paints"] > before + 2,
                              "the front layer did not repaint with the scene")
        # The countdown's finale rule feeds the confetti's input, and the dance
        # owns that input, so the dance's cannons fire with the finale.
        self.stage.magic("/odbrojavanje 1")
        self.stage.eventually(lambda: self.run_dance()["bursts"] == 2, "the countdown finale did not fire the confetti", seconds=6)
        fired = self.stage.fired()
        self.assertEqual((fired["count.zero"], fired["fire"]), (1, 2))
        fed = [e for e in self.stage.des_model()["events"] if e["kind"] == "input" and e["key"] == "confetti"]
        self.assertEqual(len(fed), 2, "the finale did not feed the confetti's input")
        # The acts are jobs of the shared controller: one holds the floor.
        des = lambda: self.stage.run_stage()["des"]
        self.assertEqual({key for key in des()["active"] if key.startswith("act.")}, {"act.tram"})
        self.assertIn("floor", des()["held"])
        # Releasing the dance takes its commands with it, and its jobs, rules
        # and the floor leave the controller; a new generation brings them back.
        self.run_dance(restore=True)
        self.stage.eventually(lambda: not {"ples", "konfeti"} & names(), "released dance commands stayed registered")
        self.stage.eventually(lambda: "floor" not in des()["held"] and not any(key.startswith("act.") for key in des()["active"]),
                              "the released dance left its act in the controller")
        self.stage.magic("/kolo")
        self.stage.eventually(lambda: self.stage.run_stage()["panelNotice"] == "Nepoznata naredba /kolo. Upiši / za popis.",
                              "a released command still ran")
        copy = self.stage.folder / "party-dance-next.so"
        shutil.copyfile(fixture.BUILD / "agent_snippet_party_dance.so", copy)
        self.module = self.client.request("snippet.load", {"path": str(copy)})["moduleId"]
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path)
        self.stage.eventually(lambda: {"ples", "konfeti"} <= names(), "the new dance generation did not register")
        self.stage.magic("/disko")
        self.assertEqual(self.run_dance()["act"], "disco")
        self.assertEqual({key for key in des()["active"] if key.startswith("act.")}, {"act.disco"})
        self.run_dance(restore=True)

    def test_modules_leave_and_return_around_each_others_jobs(self):
        stage = self.stage
        held = lambda: stage.run_stage()["des"]["held"]
        floor = lambda model: next(r for r in model["resources"] if r["key"] == "floor")["holders"]
        port = lambda: stage.run_stage()["des"]["port"]
        self.run_dance(stateFile=str(stage.state_file), agentSocket=self.beats.path, act="kolo")
        stage.eventually(lambda: self.run_dance()["act"] == "kolo", "the kolo did not take the floor")
        the_port = port()
        # The stage has work in progress: a delivery and a countdown.
        stage.run_stage(runCommand="/robot VIV Ostajem do kraja.", sender="test")
        stage.run_stage(runCommand="/odbrojavanje 30", sender="test")
        stage.eventually(lambda: {"robot.VIV", "dial", "floor"} <= set(held()), "the stage's work did not start")
        stage.assert_des_consistent("with both modules at work")
        before = stage.des_model()

        # The stage leaves while the dance holds the floor: the stage's
        # elements and rules go, and the parts in its jobs return their
        # resources. The dance changes acts without the stage.
        stage.run_stage(restore=True)
        self.assertEqual(self.run_dance()["act"], "kolo")
        self.run_dance(act="tram")
        stage.eventually(lambda: self.run_dance()["act"] == "tram", "the dance did not change acts without the stage")
        # A new generation of the stage joins the same controller. The floor
        # there still has one act, and the counts go on.
        stage.module = self.new_generation("party_stage")
        stage.run_stage(stateFile=str(stage.state_file))
        after = stage.des_model()
        self.assertEqual(port(), the_port)
        self.assertGreater(after["tokens"], before["tokens"])
        self.assertGreater(after["events"][-1]["sequence"], before["events"][-1]["sequence"])
        self.assertEqual(floor(after), ["tramvaj"])
        self.assertGreaterEqual(after["returnedResources"], before["returnedResources"] + 2)
        status = stage.run_stage()
        self.assertFalse(status["countdown"]["active"])
        self.assertNotIn("dial", status["des"]["held"])
        stage.assert_des_consistent("after the stage returned")

        # The dance leaves while the stage has work in progress, and that work
        # goes on: the delivery finishes, and the countdown reaches its finale
        # without the confetti and frees the dial.
        stage.eventually(lambda: not stage.run_stage()["deliveries"], "the new stage's first delivery did not finish", seconds=30)
        stage.run_stage(runCommand="/robot Navines Bez plesa.", sender="test")
        stage.run_stage(runCommand="/odbrojavanje 2 Bez konfeta", sender="test")
        stage.eventually(lambda: {"robot.Navines", "dial"} <= set(held()), "the stage's work did not start")
        counted = stage.fired()["count.end"]
        returned = stage.des_model()["returnedResources"]
        self.run_dance(restore=True)
        stage.eventually(lambda: "floor" not in {r["key"] for r in stage.des_model()["resources"]}, "the dance's floor stayed in the controller")
        # Only the act's part held a resource of the dance's own, the floor, so
        # one resource is returned.
        self.assertEqual(stage.des_model()["returnedResources"], returned + 1)
        stage.eventually(lambda: stage.fired()["count.end"] == counted + 1 and "dial" not in held(),
                         "the countdown did not finish without the dance", seconds=10)
        stage.eventually(lambda: not stage.run_stage()["deliveries"] and held() == [], "the delivery did not finish without the dance", seconds=30)
        self.assertEqual(stage.run_stage()["des"]["problems"], [])
        stage.assert_des_consistent("after the dance left")

        # A new generation of the dance takes the floor again, on the same port.
        self.module = self.new_generation("party_dance")
        self.run_dance(stateFile=str(stage.state_file), agentSocket=self.beats.path, act="disco")
        stage.eventually(lambda: floor(stage.des_model()) == ["disko"], "the returning dance did not take the floor")
        self.assertEqual(port(), the_port)
        stage.assert_des_consistent("after the dance returned")
        # A volley that waits for the cannons when the dance leaves still
        # answers its run, so the console does not show it as running forever.
        # The cannons stay busy until the previous volley has run its life on
        # the act's clock. The test fires that volley at clock 1000 and sets
        # the clock back to 0, so the cannons are still busy when the dance
        # leaves, however long the host takes to get there.
        self.run_dance(clockSeconds=1000)
        stage.run_stage(runCommand="/konfeti", sender="test")
        self.run_dance(clockSeconds=0)
        stage.run_stage(runCommand="/bum", sender="test")
        self.assertIn({"kind": "progress", "text": "čeka: topovi konfeta"}, stage.console_job("/bum", "running")["output"])
        self.run_dance(restore=True)
        self.assertEqual(stage.console_job("/bum", "failed")["notice"], "Konfeti nisu ispaljeni: modul plesa je uklonjen.")

    def test_the_next_volley_waits_for_the_pieces_of_this_one(self):
        # The dance draws one volley of confetti at a time, so the cannons stay
        # busy until a volley's pieces have fallen, Burst::life (4.6 s) on the
        # act's clock after it fired: a second /konfeti waits and does not cut
        # the first one's pieces off in the air, and it fires in the first
        # frame after they have fallen. The test sets the act's clock to reach
        # those moments, whatever the host's frame rate: it fires the first
        # volley near clock 1000 and holds the clock at 990 while it checks
        # that the second waits, so the first one's pieces cannot fall
        # meanwhile, however slowly the host draws.
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path, act="disco", clockSeconds=1000)
        self.stage.eventually(lambda: "konfeti" in {c["name"] for c in self.stage.run_stage()["magicCommands"]["commands"]},
                              "the dance did not register /konfeti")
        self.stage.run_stage(runCommand="/konfeti", sender="test")
        self.assertEqual(self.run_dance()["bursts"], 1)
        self.run_dance(clockSeconds=990)
        self.stage.run_stage(runCommand="/bum", sender="test")
        self.assertIn({"kind": "progress", "text": "čeka: topovi konfeta"}, self.stage.console_job("/bum", "running")["output"])

        def frames_later(count):
            frames = self.run_dance()["frames"]
            self.stage.eventually(lambda: self.run_dance()["frames"] >= frames + count, "the dance stopped drawing")

        # While the first volley's pieces have not fallen, the second waits,
        # also through Burst::life of wall time. A hold of the cannons counted
        # in wall time would end within that time, so the second volley still
        # waiting shows that the hold follows the act's clock.
        time.sleep(5)
        frames_later(3)
        self.assertEqual(self.run_dance()["bursts"], 1, "the second volley cut the first one's pieces off")
        self.assertEqual(self.stage.console_job("/bum")["state"], "running")
        self.assertTrue(self.run_dance()["burstActive"])
        # Once they have fallen, the cannons fire the second volley.
        self.run_dance(clockSeconds=1010)
        self.stage.eventually(lambda: self.run_dance()["bursts"] == 2, "the second volley did not fire after the first one's pieces fell")
        self.assertEqual(self.stage.console_job("/bum", "ok")["notice"], "Konfeti!")
        self.run_dance(restore=True)

    def test_the_host_refuses_the_dance_under_the_render_executor(self):
        # The dance declares gui, and the host refuses a run under render
        # before the module runs, so the dance does not build its widgets
        # inside the cube's paint.
        with self.assertRaises(ProtocolError) as refused:
            self.client.request("snippet.run", {"moduleId": self.module, "executor": "render",
                                                "request": {"stateFile": str(self.stage.state_file)}})
        self.assertEqual(refused.exception.code, "wrong_executor")
        self.assertIn("declares the gui executor", str(refused.exception))
        self.assertNotIn("partyDance", {o.get("objectName") for o in self.client.request("object.list", {})})
        self.assertNotIn("floor", {r["key"] for r in self.stage.des_model()["resources"]})
        self.assertEqual(self.run_dance(stateFile=str(self.stage.state_file))["act"], "disco")

    def board_model(self):
        """Return the controller's model as the stage reads it, and the key of
        each element as the board labels it ("<kind>:<key>")."""
        model = self.stage.run_stage(desModel=True)["desModel"]
        kinds = {"jobs": "job", "resources": "resource", "inputs": "input", "outputs": "output", "rules": "rule"}
        keys = {f"{kind}:{element['key']}" for plural, kind in kinds.items() for element in model[plural]}
        return model, keys

    def assert_lens_labels_fit(self, board):
        for flow in board["flows"]:
            with self.subTest(tracks=flow["tracks"], box=flow["box"]):
                framing = flow["lensFraming"]
                x, y, w, h = framing["frame"]
                lx, ly, lw, lh = framing["labels"]
                self.assertGreater(lw, 0)
                self.assertGreater(lh, 0)
                self.assertGreater(lx, x, "the lens cuts into the left label margin")
                self.assertGreater(ly, y, "the lens cuts into the top label margin")
                self.assertLess(lx + lw, x + w, "the lens cuts into the right label margin")
                self.assertLess(ly + lh, y + h, "the lens cuts into the bottom label margin")

    def test_matrix_act_draws_the_live_controller(self):
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path, act="matrix")

        def actors():
            return {a["name"]: a for a in self.stage.run_stage()["sceneDepth"]["actors"]}

        def board():
            return self.run_dance()["matrix"]

        self.stage.eventually(lambda: {"dance.matrix.board", "dance.matrix.floor", "fleet-VIV"} <= actors().keys(),
                              "the controller's board did not render")
        # The board lays every element of the model out, and its labels cover
        # neither each other nor a place. The matrices have a column for each
        # rule and a row for each place of each block, F_D's dispatched places
        # and S_u's fed inputs included.
        model, keys = self.board_model()
        counts = {kind: len(model[kind]) for kind in ("jobs", "resources", "inputs", "outputs", "rules")}
        shown = board()
        self.assertEqual(shown["unplaced"], [])
        self.assertEqual(shown["placed"], sum(counts.values()))
        self.assertEqual(set(shown["positions"]), keys)
        self.assertEqual(shown["overlaps"], [])
        self.assert_lens_labels_fit(shown)
        panel = actors()["dance.matrix.board"]["bounds"]
        for key, (x, y) in shown["positions"].items():
            self.assertTrue(panel[0] <= x <= panel[0] + panel[2] and panel[1] <= y <= panel[1] + panel[3], key)
        dispatched = model["matrices"]["FD"]["columns"]
        self.assertEqual(shown["matrix"], [counts["rules"], 2 * (counts["jobs"] + counts["resources"] + counts["inputs"])
                                           + dispatched + 1 + counts["outputs"]])
        self.assertEqual(model["circularWaits"], [])
        # A family of rules is laid out as tracks, one for each value of its set.
        tracks = [flow["tracks"] for flow in shown["flows"] if flow["tracks"]]
        self.assertIn(["EagleRed", "VIV", "Navines", "MORUS"], tracks)
        self.assertIn(["disco", "streamers", "conga", "stadium", "kolo", "tram", "matrix"], tracks)
        # The act on the floor is itself a job of the controller drawn by the
        # act; the job's place lights once the dot of the rule that started
        # the act has arrived.
        self.stage.eventually(lambda: "job:act.matrix" in board()["lit"], "the act's own job did not light")
        self.assertIn("resource:band", board()["lit"])
        self.assertNotIn("resource:floor", board()["lit"])
        # The robots with a "mark" are placed on docks in the model's order,
        # below the board and in front of it.
        marked = [r for r in model["resources"] if r["attrs"].get("mark")]
        self.assertEqual([(d["key"], d["mark"]) for d in shown["docks"]], [(r["key"], r["attrs"]["mark"]) for r in marked])
        # The docks are spaced as far apart as the robots' published
        # footprints need, and the stage centre's ring is drawn at the position
        # published by the stage (centreX).
        self.stage.eventually(lambda: all(r["attrs"].get("footprint") for r in self.board_model()[0]["resources"] if r["attrs"].get("mark")),
                              "the stage did not publish its robots' footprints")
        model, _ = self.board_model()
        footprints = {r["key"]: r["attrs"]["footprint"] for r in model["resources"] if r["attrs"].get("mark")}
        self.stage.eventually(lambda: board()["docks"] and all(
            b["x"] - a["x"] + 1 >= self.run_dance()["width"] * (footprints[a["key"]] + footprints[b["key"]]) / 2
            for a, b in zip(board()["docks"], board()["docks"][1:])), "the docks are closer together than the robots' footprints")
        centre = next(r for r in model["resources"] if r["attrs"].get("floor") == "centre")
        self.assertEqual(board()["centreX"], centre["attrs"]["x"])
        self.stage.eventually(lambda: not self.stage.run_stage()["deliveries"], "the first delivery did not finish", seconds=30)
        self.stage.eventually(lambda: {"fleet-EagleRed", "fleet-VIV", "fleet-Navines"} <= actors().keys(), "the fleet did not return to its docks")
        scene = actors()
        panel = scene["dance.matrix.board"]
        width = self.run_dance()["width"]
        for dock in board()["docks"]:
            robot = scene["fleet-" + dock["key"].split(".", 1)[1]]
            self.assertAlmostEqual(robot["bounds"][0] + robot["bounds"][2] / 2, dock["x"], delta=width * .035, msg=dock["key"])
            self.assertGreaterEqual(robot["bounds"][1], panel["bounds"][1] + panel["bounds"][3] * .5, dock["key"])
            self.assertLess(robot["depth"], panel["depth"], dock["key"])
        # A rule that fires sends dots along its arcs, is read out as its row
        # of F and its column of S, and its job's place is lit while the job
        # runs.
        builds = shown["builds"]
        rules = [rule["key"] for rule in model["rules"]]
        number = lambda key: "".join(chr(0x2080 + int(digit)) for digit in str(1 + rules.index(key)))
        # The board shows each firing large in turn; a firing that would wait
        # longer than its allowed lag behind the others is shown only on the
        # map. The test therefore waits until the delivery's firings have
        # ended.
        self.stage.eventually(lambda: board()["focus"]["kind"] != "fired" and board()["focus"]["queued"] == 0,
                              "the board did not finish showing the delivery's firings", seconds=40)
        self.stage.magic("/konfeti")
        self.stage.eventually(lambda: board()["flying"] > 0, "dots did not run along the fired rule's arcs", seconds=2)
        self.stage.eventually(lambda: board()["readingRule"] == "fire", "the fired rule was not read out")
        # The lens holds still on the fired rule before its dots run: 1.1 s
        # after it opened on the rule's flow (openedMs after the rule's entry
        # began), or 0.6 s after the entry began when it was open on that
        # flow already.
        self.stage.eventually(lambda: board()["focus"]["rule"] == "fire" and board()["focus"]["leadMs"] >= 0,
                              "the lens did not open on the fired rule's flow", seconds=10)
        focus = board()["focus"]
        self.assertEqual(focus["leadMs"], 600 if focus["openedMs"] <= 0 else focus["openedMs"] + 1100,
                         f"the lens did not hold still on the fired rule before its dots ran: {focus}")
        self.assertEqual(board()["reading"], "x%s = /konfeti ⊗ topovi konfeta   →   salva" % number("fire"))
        # The rule's flow lifts out of the map with labels large enough to
        # read from across a room, while the volley's place lights. The volley
        # ends after 2 s, before the board shows its dot arriving, and from
        # the dot's arrival the volley's place glows for as long as the volley
        # ran.
        seen = {"lens": None, "volley": False}

        def watch():
            shown = board()
            if shown["focus"]["rule"] == "fire" and shown["focus"]["lens"] > .9:
                seen["lens"] = shown["focus"]
            seen["volley"] = seen["volley"] or "job:volley" in shown["lit"]
            return seen["lens"] is not None and seen["volley"]

        self.stage.eventually(watch, "the fired rule's flow was not shown large, or the volley's place did not light")
        self.assertEqual(seen["lens"]["kind"], "fired")
        self.assertGreaterEqual(seen["lens"]["labelPixels"], 28)
        self.assertGreaterEqual(board()["lensImages"], 1)
        self.stage.eventually(lambda: board()["readingRule"] == "reload" and "resource:cannons" in board()["lit"],
                              "the cannons did not return to the board", seconds=6)
        # The reading of a rule that feeds an input lists the input together
        # with the rule's other outcomes.
        self.stage.eventually(lambda: board()["focus"]["kind"] != "fired" and board()["focus"]["queued"] == 0,
                              "the board did not finish showing the volley's firings", seconds=20)
        self.stage.magic("/odbrojavanje 1")
        # The countdown's end and the volley fed by it fire in one step, a
        # second after the countdown began; each gets the top line and the
        # lens in turn, the volley two entries (10.4 s) after the countdown.
        # The top line shows each rule's reading while the rule is shown
        # (reading, readingRule).
        shown, read = set(), {}

        def step():
            now = board()
            shown.add(now["focus"]["rule"])
            if now["readingRule"]:
                read[now["readingRule"]] = now["reading"]
            return {"count.zero", "fire"} <= shown

        self.stage.eventually(step, "the rules that fired in one step were not shown in turn", seconds=20)
        # count.zero competes with count.cut for the counting job, so the
        # dispatcher's grant is one of its conditions.
        self.assertEqual(read.get("count.zero"), "x%s = odbrojavanje ⊗ nula ⊗ uD   →   finale, /konfeti" % number("count.zero"),
                         "the countdown's end was not read out")
        # A robot sent out by the controller leaves its dock for the lane, and
        # a second robot waits for the stage centre held by the first one.
        self.stage.magic("/robot VIV Na matrici sam.")
        self.stage.eventually(lambda: "job:arrive.VIV" in board()["lit"] and "fleet-VIV" not in actors() and "fleet-delivery-VIV" in actors(),
                              "VIV did not leave its dock for the lane")
        self.assertNotIn("resource:robot.VIV", board()["lit"])
        self.stage.magic("/robot Navines I ja.")
        self.stage.eventually(lambda: any(w["rule"] == "tells.Navines" and "resource:centre" in w["lacks"] for w in board()["waiting"]),
                              "Navines did not wait for the stage centre", seconds=20)
        # The scene's condition is a lamp: the quiet scene switches it off.
        self.stage.state["scene"]["mode"] = "quiet"
        self.stage.write_state()
        self.stage.eventually(lambda: "input:awake" not in board()["lit"], "the quiet scene left its lamp on")
        self.stage.state["scene"]["mode"] = "robots"
        self.stage.write_state()
        self.stage.eventually(lambda: "input:awake" in board()["lit"], "the lamp did not return")
        # While the controller is idle, the board goes through its flows,
        # reading one rule of each family with its flow shown large, and then
        # through the terms of the rule base.
        self.stage.eventually(lambda: not self.stage.run_stage()["deliveries"], "the deliveries did not finish", seconds=40)
        self.stage.eventually(lambda: board()["focus"]["kind"] == "tourRule" and board()["focus"]["lens"] > .5,
                              "the idle board did not show its flows in turn", seconds=30)
        # The board's two images are drawn once for a model and a window
        # size; frames only copy from them.
        frames = self.run_dance()["frames"]
        self.stage.eventually(lambda: self.run_dance()["frames"] > frames + 20, "the board stopped drawing")
        self.assertEqual(board()["builds"], builds)
        self.assertEqual(self.stage.run_stage()["sceneDepth"]["error"], "")
        self.run_dance(restore=True)

    def test_an_act_fades_in_and_the_one_it_replaces_fades_out(self):
        # Each act is a fade group of the scene (scene::Fade): the act that
        # comes on fades in, and the replaced act keeps its last actors on
        # screen, fading out, until it has gone. The stage's panels fade under
        # the matrix act's board and back after it, and the stage's control
        # buttons grow faint with them.
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path, act="disco")

        def fades():
            return self.stage.run_stage()["sceneDepth"]["fades"]

        def check_transition(fade, target):
            self.assertEqual(fade["target"], target)
            self.assertGreater(fade["start"], 0)
            self.assertGreaterEqual(fade["partialAt"], fade["start"])
            self.assertGreater(fade["end"], fade["partialAt"])
            self.assertLess(0, fade["partial"])
            self.assertLess(fade["partial"], 1)

        self.stage.eventually(lambda: fades().get("dance.act.disco", {}).get("shown") == 1, "disco did not fade in fully")
        self.run_dance(act="matrix")
        self.stage.eventually(lambda: "dance.act.disco" not in fades(), "disco did not finish fading out")
        self.stage.eventually(lambda: fades().get("dance.act.matrix", {}).get("shown") == 1, "the matrix act did not finish fading in")
        self.stage.eventually(lambda: self.stage.run_stage()["covered"] == 1, "the stage's panels did not fade out under the board")
        status = self.stage.run_stage()
        transitions = status["sceneDepth"]["fadeTransitions"]
        leaving, arriving = transitions["dance.act.disco"], transitions["dance.act.matrix"]
        check_transition(leaving, False)
        check_transition(arriving, True)
        self.assertEqual(leaving["start"], arriving["start"])
        self.assertGreater(leaving["retained"], 0, "the leaving act did not draw retained actors during its fade")
        check_transition(status["coverTransition"], True)
        self.run_dance(act="disco")
        self.stage.eventually(lambda: self.stage.run_stage()["covered"] == 0, "the panels did not come back")
        status = self.stage.run_stage()
        check_transition(status["coverTransition"], False)
        self.assertEqual(status["faintControls"], [])
        self.run_dance(restore=True)

    def test_a_change_of_the_acts_cover_repaints_with_the_frame(self):
        """The stage learns of an act's cover inside the cube's paint, when the
        scene records its frame. The stage's repaint and its controls' update
        under the cover wait for the next step of the scene's frame clock
        (requestRepaint, controlsDue_), and the dance's lens button is placed
        in the dance's frame step. The window therefore does not composite a
        pass of its own as the board covers the stage's panels and gives them
        back (sceneDepth.window), and the scene's providers do not change
        widgets (sceneDepth.providerWidgetChanges keeps its count)."""
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path, act="disco")
        self.stage.eventually(lambda: self.stage.run_stage()["sceneDepth"].get("frameStepOwners", 0) >= 1,
                              "the stage did not step on the scene's clock")
        time.sleep(1)
        depth = lambda: self.stage.run_stage()["sceneDepth"]
        before = depth()["window"]["passesWithoutCubeFrame"]
        changes = depth()["providerWidgetChanges"]["count"]
        self.run_dance(act="matrix")
        self.stage.eventually(lambda: self.stage.run_stage()["actCovers"], "the board did not cover the stage")
        self.stage.eventually(lambda: self.stage.run_stage()["covered"] == 1, "the stage's panels did not fade out under the board")
        # The lens button comes with the matrix act and goes with it, placed
        # in the dance's frame step (onFrame), not in its scene provider.
        self.stage.eventually(lambda: self.run_dance()["lensButton"]["visible"], "the lens button did not show in the matrix act")
        self.run_dance(act="disco")
        self.stage.eventually(lambda: not self.stage.run_stage()["actCovers"] and self.stage.run_stage()["covered"] == 0,
                              "the board's cover stayed after the act changed")
        self.stage.eventually(lambda: not self.run_dance()["lensButton"]["visible"], "the lens button stayed after the act changed")
        time.sleep(.5)
        after = depth()
        self.assertEqual(after["window"]["passesWithoutCubeFrame"] - before, 0,
                         f"a change of the cover or the lens button made the window composite outside a frame: {after['window']['offFrame']['last'][-3:]}")
        self.assertEqual(after["providerWidgetChanges"]["count"] - changes, 0,
                         f"a scene provider changed a widget inside the cube's paint: {after['providerWidgetChanges']['last']}")

    def test_the_board_covers_the_stages_panels_and_shows_the_song_card_in_its_cut(self):
        # The matrix act's board is placed at the top of the pane at its
        # earlier size, so its arrangement is the same as when it was a
        # quarter of the pane lower. It covers the stage's own header and
        # cards, the QR code included (Formation::covers): the stage leaves
        # them out, shows its control buttons faintly over the board, and shows
        # the song card in the cut left by the board's outline at its lower
        # left (Formation::songCard). In the cut, performers do not keep clear
        # of the song card. The board does not push performers, and the robots
        # stay in front of it.
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path, act="matrix")

        def view():
            return self.run_dance()["matrix"]

        def inside(inner, outer, slack=1):
            return (outer[0] - slack <= inner[0] and inner[0] + inner[2] <= outer[0] + outer[2] + slack
                    and outer[1] - slack <= inner[1] and inner[1] + inner[3] <= outer[1] + outer[3] + slack)

        self.stage.eventually(lambda: self.stage.run_stage()["actCovers"] and view()["cut"], "the stage did not learn that the board covers it")
        # The covered cards leave by the scene's fade (coverOver), so the test
        # waits for them to go.
        self.stage.eventually(lambda: self.stage.run_stage()["requestCardBounds"][2] == 0
                              and self.stage.run_stage()["qrBounds"][2] == 0, "the request card stayed under the board")
        dance = self.run_dance()
        shown, stage = dance["matrix"], self.stage.run_stage()
        self.assertLess(shown["area"][1], dance["height"] * .05, "the board does not start at the top of the pane")
        self.assertAlmostEqual(shown["area"][3], dance["height"] * .488, delta=2, msg="the board's height changed")
        self.assertEqual([[round(v) for v in c] for c in stage["actCovers"]], [shown["area"]])
        self.assertEqual(stage["requestCardBounds"][2], 0, "the request card was drawn under the board")
        self.assertEqual(stage["qrBounds"][2], 0, "the QR code was drawn under the board")
        self.assertEqual([round(v) for v in stage["songCardPlace"]], shown["songCard"])
        self.assertTrue(inside(shown["songCard"], shown["cut"]), "the song card's place is not inside the board's cut")
        self.assertTrue(inside(stage["playingCardBounds"], stage["songCardPlace"]), "the song card left its place")
        self.stage.eventually(lambda: view()["cutCrossed"] == [], "a flow or an enlarged flow reaches into the board's cut")
        regions = {r["name"] for r in self.run_dance()["keepClear"]}
        self.assertFalse({"dance.matrix.reading", "dance.matrix.focus"} & regions, f"the board still pushes performers: {regions}")
        panels = {r["name"] for r in self.run_dance()["keepClear"] if r["kind"] == "panel"}
        self.assertFalse(panels & {"stage.playing", "stage.request", "stage.qr"}, f"a covered card still repels: {panels}")
        def controls_at_full_cover():
            status = self.stage.run_stage()
            if status["covered"] == 1 and status["playbackControl"]["wait"]["strength"] == 1:
                return True

        self.stage.eventually(controls_at_full_cover, "the playback wait and board did not finish fading in")
        opacity = self.stage.run_stage()["controlOpacity"]
        for name in ("partyPlaybackButton", "partyPlaybackStatus"):
            self.assertAlmostEqual(opacity[name], .08, msg=name)
        scene = {a["name"]: a for a in self.stage.run_stage()["sceneDepth"]["actors"]}
        board = scene["dance.matrix.board"]
        # A flyer's shadow is drawn on the ground (frame.ground), and the
        # ground lies behind everything placed on the stage, the board
        # included.
        for name, actor in scene.items():
            if name.startswith("fleet-") and not name.endswith("ambience") and not actor["ground"]:
                self.assertLess(actor["depth"], board["depth"], f"{name} is behind the board")
        # Another act gives the stage its panels back.
        self.run_dance(act="disco")
        self.stage.eventually(lambda: not self.stage.run_stage()["actCovers"], "the board's cover stayed after the act changed")
        self.stage.eventually(lambda: self.stage.run_stage()["requestCardBounds"][2] > 0, "the request card did not come back")
        stage = self.stage.run_stage()
        self.assertEqual(stage["faintControls"], [])
        self.assertEqual(stage["songCardPlace"][2], 0)
        self.run_dance(restore=True)

    def test_the_lens_button_and_matrica_zumiraj_turn_the_enlarging_on_and_off(self):
        # In the matrix act a button in the board's lower right corner turns
        # the lens's enlarging on and off; /matrica zumiraj uključeno|isključeno
        # does the same without changing the act, and the handover keeps it.
        # With the enlarging off, the flow in focus stays in place and only the
        # rest steps back.
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path, act="matrix")
        self.stage.eventually(lambda: self.run_dance()["lensButton"]["visible"], "the lens button did not show in the matrix act")
        dance = self.run_dance()
        self.assertTrue(dance["lensZoom"])
        self.assertTrue(dance["lensButton"]["checked"])
        area = dance["matrix"]["area"]
        x, y, w, h = dance["lensButton"]["bounds"]
        self.assertTrue(area[0] <= x and x + w <= area[0] + area[2] and area[1] <= y and y + h <= area[1] + area[3], "the button left the board")
        self.stage.run_stage(runCommand="/matrica zumiraj isključeno", sender="test")
        self.stage.eventually(lambda: not self.run_dance()["lensZoom"], "/matrica zumiraj isključeno did not turn the enlarging off")
        dance = self.run_dance()
        self.assertEqual(dance["act"], "matrix")
        self.assertFalse(dance["lensButton"]["checked"])
        self.assertFalse(dance["matrix"]["focus"]["lensZoom"])
        self.assertFalse(self.run_dance(handover=True)["lensZoom"])
        self.run_dance(lensZoom=True)
        self.assertTrue(self.run_dance()["lensButton"]["checked"])
        # The same switch is the dance's setting for /postavi. It is listed
        # with the stage's settings and set through the same function as
        # /matrica zumiraj.
        zoom = {s["key"]: s for s in self.stage.run_stage()["commands"]["settings"]}["zumiranje"]
        self.assertEqual((zoom["value"], zoom["values"]), ("uključeno", ["uključeno", "isključeno"]))
        self.stage.run_stage(runCommand="/postavi zumiranje=isključeno", sender="test")
        self.stage.eventually(lambda: not self.run_dance()["lensZoom"], "/postavi zumiranje=isključeno did not turn the enlarging off")
        self.assertFalse(self.run_dance()["lensButton"]["checked"])
        self.stage.run_stage(runCommand="/postavi zoom on", sender="test")
        self.stage.eventually(lambda: self.run_dance()["lensZoom"], "/postavi zoom on did not turn the enlarging on")
        self.run_dance(act="disco")
        self.stage.eventually(lambda: not self.run_dance()["lensButton"]["visible"], "the lens button stayed after the act changed")
        self.run_dance(restore=True)

    def test_the_lens_setting_holds_across_a_new_layout_of_the_board(self):
        # The board holds the lens setting (DesBoard::Settings) and shows each
        # new layout without changing the setting, so the enlarging stays off
        # after the board lays out again: in the board's focus, in the dance's
        # status and on the button, and the button only shows the setting.
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path, act="matrix")
        self.stage.eventually(lambda: self.run_dance()["matrix"]["placed"] > 0, "the controller's board did not render")
        self.stage.eventually(lambda: self.run_dance()["lensButton"]["visible"], "the lens button did not show in the matrix act")
        self.stage.run_stage(runCommand="/postavi zumiranje=isključeno", sender="test")
        self.stage.eventually(lambda: not self.run_dance()["lensZoom"], "/postavi zumiranje=isključeno did not turn the enlarging off")
        builds = self.run_dance()["matrix"]["builds"]
        # A program declares an element through the controller's endpoint,
        # and the board lays the model out again.
        des = self.board_client("lensProbe")
        des("declare", kind="resource", key="lensProbe", label="proba", group="gosti")
        self.stage.eventually(lambda: self.run_dance()["matrix"]["builds"] > builds, "the board did not lay the model out again")
        dance = self.run_dance()
        self.assertFalse(dance["lensZoom"], "the dance's setting changed with the layout")
        self.assertFalse(dance["matrix"]["focus"]["lensZoom"], "the board's new layout turned the enlarging back on")
        self.assertFalse(dance["lensButton"]["checked"])
        self.assertTrue(dance["lensButton"]["showsSetting"], "the button shows another state than the setting")
        self.run_dance(lensZoom=True)
        self.run_dance(restore=True)

    def test_the_lens_button_keeps_clear_of_the_stages_panels(self):
        # The lens button is an act's control over the stage, and an act's
        # control must not cover one of the stage's panels or controls
        # (party::placeControl). The stage publishes all its cards and all its
        # widgets over the set as panels. With the karaoke card shown in the
        # matrix act, the card is published. The button is placed after each
        # frame against the panels published at that moment (placedAgainst):
        # in every sample, the visible button is clear of each of them, and
        # where one of them meets the button's place, the button reports it in
        # keptClearOf. A panel published after that placement can meet the
        # button until the next frame places it again, so such a meeting must
        # end once the dance has drawn more frames. The frames, not a span of
        # time, decide this, so a slow host passes.
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path, act="matrix")
        self.stage.eventually(lambda: self.run_dance()["lensButton"]["visible"], "the lens button did not show in the matrix act")

        def overlaps(a, b):
            return a[0] < b[0] + b[2] and b[0] < a[0] + a[2] and a[1] < b[1] + b[3] and b[1] < a[1] + a[3]

        self.stage.run_stage(lyricsMode=True)
        self.stage.eventually(lambda: "bounds" in self.stage.run_stage()["karaoke"], "the karaoke card was not drawn")
        self.stage.eventually(lambda: any(r["name"] == "stage.lyrics" for r in self.run_dance()["keepClear"]),
                              "the karaoke card was not published as one of the stage's panels")
        names, met_later, start = set(), {}, time.monotonic()
        while time.monotonic() - start < 5:
            dance = self.run_dance()
            button = dance["lensButton"]
            placed = button["placedAgainst"]
            names.update(r["name"] for r in dance["keepClear"] if r["kind"] == "panel")
            met = [r["name"] for r in placed if overlaps(button["wanted"], r["box"])]
            if met:
                self.assertIn(button["keptClearOf"], met, "the button did not say which panel it kept clear of")
            else:
                self.assertEqual(button["keptClearOf"], "")
            if button["visible"]:
                for panel in placed:
                    self.assertFalse(overlaps(button["bounds"], panel["box"]), f"the lens button covers {panel['name']}")
                for panel in dance["keepClear"]:
                    if panel["kind"] == "panel" and overlaps(button["bounds"], panel["box"]):
                        met_later.setdefault(panel["name"], dance["frames"])

        def cleared(name, frame):
            dance = self.run_dance()
            boxes = [r["box"] for r in dance["keepClear"] if r["name"] == name]
            button = dance["lensButton"]
            return dance["frames"] > frame + 1 and not (button["visible"] and any(overlaps(button["bounds"], box) for box in boxes))

        for name, frame in met_later.items():
            self.stage.eventually(lambda: cleared(name, frame), f"the lens button stayed over {name} after later frames placed it")
        # The stage's widgets over the set are published as its panels too.
        self.assertIn("partyPlaybackButton", names)
        self.stage.run_stage(lyricsMode=False)
        self.run_dance(restore=True)

    def test_board_lays_out_what_is_added_while_it_runs(self):
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path, act="matrix")

        def board():
            return self.run_dance()["matrix"]

        self.stage.eventually(lambda: board()["placed"] > 0, "the controller's board did not render")
        builds = board()["builds"]
        # A program on the agent's socket declares elements of its own through
        # the controller's endpoint, with a rule that feeds the dance's
        # confetti, and the stage's overlay adds a family that is new to the
        # board: MORUS brings the playlist's news in the quiet scene too.
        des = self.board_client("zdravica")

        des("declare", kind="input", key="toast", label="/zdravica", group="gosti")
        des("declare", kind="resource", key="glasses", label="čaše", group="gosti")
        des("declare", kind="job", key="cheers", label="nazdravlja", group="gosti", leaseMs=20000)
        des("declare", kind="output", key="toasts", label="nazdravljeno", group="gosti")
        self.assertEqual(des("rules", text="raise: toast ⊗ glasses → cheers\ndrink: cheers → glasses, toasts, confetti", group="gosti")["problems"], [])
        edit = self.stage.run_stage(rules={"brings.quiet.{R}": "news ⊗ robot.{R} → arrive.{R}"}, sets={"R": ["MORUS"]})["rulesEdit"]
        self.assertEqual(edit, {"applied": True, "errors": [], "notes": []})

        def settled():
            model, keys = self.board_model()
            shown = board()
            return shown["placed"] == len(keys) and set(shown["positions"]) == keys and shown["unplaced"] == []

        self.stage.eventually(settled, "the board did not lay out what was added", seconds=6)
        shown = board()
        self.assertEqual(shown["overlaps"], [])
        for key in ("input:toast", "resource:glasses", "job:cheers", "output:toasts", "rule:raise", "rule:drink", "rule:brings.quiet.MORUS"):
            self.assertIn(key, shown["positions"])
        self.assertGreater(shown["builds"], builds)
        # The new family joins MORUS's track, beside its other ways to arrive,
        # and each family keeps its column in every track.
        positions = shown["positions"]
        self.assertIn("/robot", shown["headers"])
        self.assertEqual(positions["input:call.MORUS"][0], positions["input:call.VIV"][0])
        self.assertEqual(positions["rule:carry.MORUS"][1] - positions["job:arrive.MORUS"][1],
                         positions["rule:carry.VIV"][1] - positions["job:arrive.VIV"][1])
        self.assertEqual(positions["rule:brings.quiet.MORUS"][0], positions["rule:brings.MORUS"][0])
        self.assertLess(abs(positions["rule:brings.quiet.MORUS"][1] - positions["job:arrive.MORUS"][1]),
                        abs(positions["job:arrive.MORUS"][1] - positions["job:arrive.Navines"][1]))
        # A fed input of another flow is reached by an arc between flows: the
        # countdown's finale and the client's drink both feed the confetti.
        self.assertEqual(shown["crossFlowArcs"], 2)
        # The new rules fire like the party's own.
        model, _ = self.board_model()
        rules = [rule["key"] for rule in model["rules"]]
        number = lambda key: "".join(chr(0x2080 + int(digit)) for digit in str(1 + rules.index(key)))
        readings = lambda: {entry["rule"]: entry["text"] for entry in board()["readings"]}
        offer = des("post", key="toast", data={})
        self.assertTrue(offer["started"], offer)
        self.stage.eventually(lambda: "raise" in readings() and "job:cheers" in board()["lit"], "the new rule did not fire on the board")
        self.assertEqual(readings()["raise"], "x%s = /zdravica ⊗ čaše   →   nazdravlja" % number("raise"))
        des("complete", key="cheers", token=offer["token"])
        self.stage.eventually(lambda: "drink" in readings(), "the client's completion did not fire its rule")
        self.assertEqual(readings()["drink"], "x%s = nazdravlja   →   nazdravljeno, /konfeti, slobodno: čaše" % number("drink"))
        # When the client leaves, its elements leave the board.
        built = board()["builds"]
        des("forget")
        self.stage.eventually(settled, "the board kept the element removed by the client", seconds=6)
        self.assertNotIn("input:toast", board()["positions"])
        self.assertGreater(board()["builds"], built)
        self.assertEqual(self.stage.run_stage(rules={})["rulesEdit"]["applied"], True)
        self.stage.eventually(settled, "the board kept the rule removed by the overlay", seconds=6)
        self.assertNotIn("rule:brings.quiet.MORUS", board()["positions"])
        self.run_dance(restore=True)

    def test_condition_labels_clear_arcs_between_ordinary_lanes(self):
        # Two inputs each start their own job. A third input can start either
        # job, so its arcs cross the other rules' rows in the same column.
        des = self.board_client("boardProbe")
        for kind, keys in (("input", ("probeFirst", "probeSecond", "probeEither")), ("job", ("probeLeft", "probeRight"))):
            for key in keys:
                des("declare", kind=kind, key=key, label=key, group="probe")
        des("declare", kind="input", key="probeReady", label="spremno za prikaz", group="probe", admit="condition")
        rows = (("first", "probeFirst", "probeLeft"), ("second", "probeSecond", "probeRight"),
                ("left", "probeEither", "probeLeft"), ("right", "probeEither", "probeRight"))
        rules = "\n".join(f"probe.{name}: {source} ⊗ probeReady → {target}" for name, source, target in rows)
        self.assertEqual(des("rules", text=rules, group="probe")["problems"], [])
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path, act="matrix")

        def board():
            return self.run_dance()["matrix"]

        self.stage.eventually(lambda: "rule:probe.right" in board()["positions"], "the new flow did not appear")
        shown = board()
        places = shown["positions"]
        self.assertEqual(len({places["rule:probe." + name][0] for name, _, _ in rows}), 1)
        self.assertLess(places["job:probeLeft"][1], places["rule:probe.second"][1])
        self.assertLess(places["rule:probe.second"][1], places["rule:probe.left"][1])
        self.assertEqual(shown["overlaps"], [])
        self.run_dance(restore=True)

    def test_board_names_the_conditions_that_are_off_or_have_just_changed(self):
        # Every condition is a lamp on the board's top line. The conditions
        # that are off, and those that changed in the last seconds, are listed
        # by name beside the lamps, the latest change first; the others show as
        # lamps only. The stage's own conditions and six conditions declared by
        # a client through the controller's endpoint all get a place.
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path, act="matrix")

        def board():
            return self.run_dance()["matrix"]

        def off():
            return {i["key"] for i in self.stage.des_model()["inputs"] if i["admit"] == "condition" and not i["on"]}

        self.stage.eventually(lambda: board()["placed"] > 0 and not board()["layoutPending"], "the controller's board did not render")
        des = self.board_client("rasvjeta")

        lights = [("lights.hall", "svjetla u dvorani"), ("lights.stage", "svjetla na pozornici"), ("fog", "magla"),
                  ("laser", "laser"), ("strobe", "stroboskop"), ("mirrorball", "disko kugla")]
        for key, label in lights:
            des("declare", kind="input", key=key, label=label, group="rasvjeta", admit="condition")
        cue = next(i for i in self.stage.des_model()["inputs"] if i["key"] == "cue")
        refusal = des("declare", refused=True, kind="input", key="cue", label="/svjetla", group="rasvjeta")["problem"]
        self.assertEqual(refusal["code"], "ownerTaken")
        self.assertEqual(refusal["names"], ["cue", "partyStage"])
        status = des("status")
        self.assertIn(refusal, status["problems"])
        preserved = next(i for i in status["inputs"] if i["key"] == "cue")
        self.assertEqual((preserved["label"], preserved["group"]), (cue["label"], cue["group"]))
        des("declare", kind="input", key="lights.cue", label="/svjetla", group="rasvjeta")
        des("declare", kind="job", key="show", label="svjetlosni show", group="rasvjeta")
        conditions = " ⊗ ".join(key for key, _ in lights)
        self.assertEqual(des("rules", text=f"light.show: lights.cue ⊗ {conditions} → show", group="rasvjeta")["problems"], [])

        def settled():
            model, keys = self.board_model()
            shown = board()
            return not shown["layoutPending"] and shown["placed"] == len(keys) and set(shown["positions"]) == keys and shown["unplaced"] == []

        self.stage.eventually(settled, "the board did not lay the conditions out", seconds=10)
        shown = board()
        self.assertEqual(shown["overlaps"], [])
        self.assert_lens_labels_fit(shown)
        model, _ = self.board_model()
        self.assertGreaterEqual(sum(i["admit"] == "condition" for i in model["inputs"]), 12)
        # The client's conditions start off and are listed by name with the
        # stage's conditions that are off.
        self.stage.eventually(lambda: set(board()["conditionsNamed"]) == off(), "the top line did not list the conditions that are off")
        self.assertTrue({key for key, _ in lights} <= set(board()["conditionsNamed"]))
        # A condition just switched on is listed first for a few seconds, and
        # then shows as its lit lamp only.
        switched = {"lights.hall", "lights.stage", "fog"}
        for key in switched:
            des("level", key=key, on=True)
        self.stage.eventually(lambda: set(board()["conditionsNamed"][:3]) == switched, "the conditions just switched on were not listed first", seconds=3)
        self.stage.eventually(lambda: not switched & set(board()["conditionsNamed"]), "the conditions switched on stayed in the list", seconds=8)
        self.assertTrue({"input:lights.hall", "input:lights.stage", "input:fog"} <= set(board()["lit"]))
        self.assertIn("laser", board()["conditionsNamed"])
        self.assertNotIn("input:laser", board()["lit"])
        # With every one of its conditions on, the client's rule fires. Its
        # flow is shown large, with the names of its conditions on their lamps,
        # and its reading lists each condition.
        for key in ("laser", "strobe", "mirrorball"):
            des("level", key=key, on=True)
        rules = [rule["key"] for rule in self.board_model()[0]["rules"]]
        number = "".join(chr(0x2080 + int(digit)) for digit in str(1 + rules.index("light.show")))
        # The board shows each firing large in turn; a firing that would wait
        # longer than its allowed lag behind the others is shown only on the
        # map. The test therefore waits until the stage's first delivery and
        # its firings have ended.
        self.stage.eventually(lambda: not self.stage.run_stage()["deliveries"], "the first delivery did not finish", seconds=40)
        self.stage.eventually(lambda: board()["focus"]["kind"] != "fired" and board()["focus"]["queued"] == 0,
                              "the board did not finish showing the delivery's firings", seconds=40)
        self.assertTrue(des("post", key="lights.cue", data={})["started"])
        seen = {}

        def watch():
            shown = board()
            if shown["focus"]["rule"] == "light.show" and shown["focus"]["lens"] > .9:
                seen["lens"] = shown["focus"]
            return "lens" in seen

        self.stage.eventually(watch, "the client's rule was not shown large")
        self.assertGreaterEqual(seen["lens"]["labelPixels"], 28)
        readings = {entry["rule"]: entry["text"] for entry in board()["readings"]}
        self.assertEqual(readings["light.show"], "x%s = /svjetla ⊗ %s   →   svjetlosni show" % (number, " ⊗ ".join(label for _, label in lights)))
        des("forget")
        self.assertNotIn(refusal, des("status")["problems"])
        self.stage.eventually(settled, "the board kept the conditions the client took away", seconds=10)
        self.assertFalse({key for key, _ in lights} & set(board()["conditionsNamed"]))
        self.assertEqual(board()["overlaps"], [])
        self.run_dance(restore=True)

    def test_board_takes_attribute_changes_without_laying_out(self):
        # An element's attributes have a revision of their own. The board
        # applies a change of attributes alone to the layout on show, and the
        # docks follow; it does not lay the model out again, start a worker,
        # fade an element in or make an element glow. The stage republishes
        # its robots' footprints while they move, and a client sets an
        # attribute ten times a second.
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path, act="matrix")

        def board():
            return self.run_dance()["matrix"]

        self.stage.eventually(lambda: board()["placed"] > 0 and not board()["layoutPending"], "the controller's board did not render")
        des = self.board_client("rasvjeta")

        des("declare", kind="resource", key="spot", label="reflektor", group="rasvjeta", attrs={"level": 0})
        self.stage.eventually(lambda: "resource:spot" in board()["positions"] and not board()["layoutPending"],
                              "the board did not lay the client's resource out", seconds=6)
        before = board()
        for step in range(30):
            des("attrs", key="spot", attrs={"level": step + 1})
            time.sleep(.1)
        after = board()
        revision = des("revision")
        self.assertEqual(after["builds"], before["builds"])
        self.assertEqual(after["structure"], before["structure"])
        self.assertFalse(after["layoutPending"])
        # The field "added" holds the number of elements added by the layout on
        # show (the client's resource) until another layout is shown, and the
        # attribute changes did not add to it.
        self.assertEqual(after["added"], before["added"])
        self.assertGreater(after["attrsRevision"], before["attrsRevision"])
        self.assertLessEqual(after["attrsRevision"], revision["attrs"])
        self.assertGreater(after["repositions"], before["repositions"])
        self.assertEqual(after["overlaps"], [])
        # The robots' published footprints do not change the layout, so the
        # board does not build a new one.
        builds = board()["builds"]
        until = time.monotonic() + 5
        while time.monotonic() < until:
            self.assertEqual(board()["builds"], builds)
            time.sleep(.25)
        self.run_dance(restore=True)

    def test_board_lays_changes_out_off_the_frame_path(self):
        # A change to the controller's structure is laid out on a worker
        # thread. The frames go on: the board's longest frame while the
        # structure changes again and again stays within the budget, the GUI
        # thread spends little on each change, the board ends with the newest
        # structure, with every element placed and without overlaps, and a
        # layout overtaken by a newer change is dropped and not shown.
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path, act="matrix")

        def board():
            return self.run_dance()["matrix"]

        self.stage.eventually(lambda: board()["placed"] > 0 and not board()["layoutPending"], "the controller's board did not render")
        # The budget is one frame at the stage's 62.5 frames a second, or twice
        # the board's longest frame in a quiet second when that is longer, as
        # it is on a loaded machine.
        quiet = 0.0
        until = time.monotonic() + 1.5
        while time.monotonic() < until:
            quiet = max(quiet, board()["frameMs"])
        budget = max(16.0, 2 * quiet)
        builds = board()["builds"]
        des = self.board_client("zdravica")
        longest, changes = 0.0, 0

        def watch():
            nonlocal longest
            shown = board()
            longest = max(longest, shown["frameMs"])
            return shown

        for _ in range(3):
            self.assertTrue(self.stage.run_stage(rules={"brings.quiet.{R}": "news ⊗ robot.{R} → arrive.{R}"}, sets={"R": ["MORUS"]})["rulesEdit"]["applied"])
            watch()
            for kind, key, label in (("input", "toast", "/zdravica"), ("resource", "glasses", "čaše"), ("job", "cheers", "nazdravlja")):
                des("declare", kind=kind, key=key, label=label, group="gosti")
                watch()
            des("rules", text="raise: toast ⊗ glasses → cheers", group="gosti")
            watch()
            des("forget")
            watch()
            self.assertTrue(self.stage.run_stage(rules={})["rulesEdit"]["applied"])
            watch()
            changes += 7

        def settled():
            model, keys = self.board_model()
            shown = watch()
            return (not shown["layoutPending"] and shown["structure"] == model["structure"] and shown["placed"] == len(keys)
                    and set(shown["positions"]) == keys and shown["unplaced"] == [])

        self.stage.eventually(settled, "the board did not end with the newest structure", seconds=10)
        shown = board()
        self.assertEqual(shown["overlaps"], [])
        self.assertLessEqual(longest, budget, f"a frame took {longest} ms against a budget of {budget} ms")
        self.assertLessEqual(shown["structureMs"], budget)
        # The board builds at most one layout per structure shown: changes that
        # came faster than a layout were laid out once, for the newest of them.
        self.assertGreaterEqual(shown["builds"] - builds, 1)
        self.assertLessEqual(shown["builds"] - builds, changes)
        # A module that leaves while a layout is under way waits for the
        # layout and does not leave a pointer into the board behind. The host
        # poisons freed memory, and it keeps running.
        self.stage.run_stage(rules={"brings.quiet.{R}": "news ⊗ robot.{R} → arrive.{R}"}, sets={"R": ["MORUS"]})
        self.run_dance(restore=True)
        self.assertIsNone(self.stage.process.poll(), "the host exited when the dance left during a layout")
        self.assertEqual(self.stage.run_stage()["sceneDepth"]["error"], "")
        self.stage.run_stage(rules={})

    def test_confetti_cover_a_photograph_on_screen(self):
        # Only the composited screen shows the front layer's pieces: Qt blends
        # the layer's texture over the stage's widgets when it presents the
        # window, and a window grab paints the layers itself.
        if not shutil.which("import"):
            self.skipTest("ImageMagick's import reads the composited screen")
        grey = (128, 128, 128)
        photo = self.stage.folder / "grey.ppm"
        photo.write_bytes(b"P6\n160 100\n255\n" + bytes(grey) * (160 * 100))
        self.stage.state["revision"] += 1
        self.stage.state["bookMoment"] = {"imagePath": str(photo), "title": "Konfeti preko fotografije", "page": 1,
                                          "expiresAt": int(time.time() * 1000) + 600000}
        self.stage.write_state()
        self.stage.eventually(lambda: self.stage.run_stage()["bookImageBounds"][3] > 0, "the photograph did not show")
        self.run_dance(stateFile=str(self.stage.state_file), act="disco")
        window = subprocess.check_output(["xdotool", "search", "--pid", str(self.stage.process.pid), "--name", "LARICS"],
                                         env=self.stage.environment, text=True).splitlines()[-1]

        def screen():
            data = subprocess.run(["import", "-window", window, "-depth", "8", "ppm:-"], env=self.stage.environment,
                                  check=True, capture_output=True).stdout
            magic, size, depth, pixels = data.split(b"\n", 3)
            self.assertEqual((magic, depth), (b"P6", b"255"))
            return int(size.split()[0]), pixels

        x, y, width, height = (int(v) for v in self.stage.run_stage()["bookImageBounds"])
        columns, pixels = screen()

        def pixel(px, py):
            index = (py * columns + px) * 3
            return tuple(pixels[index:index + 3])

        self.assertEqual(pixel(x + 3, y + 3), grey, "the photograph is not where the stage reports it")
        # The burst sends many opaque pieces across the photograph; the act's
        # drifting pieces are fainter.
        self.stage.magic("/konfeti")
        covered, darkened = 0, 0
        for _ in range(6):
            time.sleep(.5)
            columns, pixels = screen()
            inside = [pixel(px, py) for py in range(y + 4, y + height - 4, 2) for px in range(x + 4, x + width - 4, 2)]
            confetti = [p for p in inside if p != grey]
            covered = max(covered, len(confetti))
            # Every confetti colour has a channel brighter than this grey, so a
            # piece composited over it never darkens all three channels. A layer
            # that handed Qt premultiplied colour would darken all three,
            # because Qt multiplies the layer's colour by its alpha once more.
            darkened = max(darkened, sum(1 for p in confetti if max(p) < 126))
        self.assertGreater(covered, 200, "the confetti did not fly over the photograph")
        self.assertEqual(darkened, 0, "the confetti darkened the photograph")

    def test_hidden_front_layer_survives_fullscreen_stage_release(self):
        # Releasing the stage restores the menu and status bars, and that lays
        # the fullscreen window out again and repaints the cube. The release
        # must still work after the dance's front layer has been shown and
        # hidden.
        self.stage.run_stage(stateFile=str(self.stage.state_file), fullscreen=True)
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path, act="kolo")
        self.stage.eventually(lambda: self.stage.run_stage()["sceneDepth"]["front"]["visible"], "the front layer did not show")
        self.run_dance(restore=True)
        self.stage.eventually(lambda: not self.stage.run_stage()["sceneDepth"]["front"]["visible"], "the front layer did not hide")
        self.stage.run_stage(restore=True)
        names = {o.get("objectName") for o in self.client.request("object.list", {})}
        self.assertNotIn("partyStage", names)
        self.assertEqual(self.client.request("hello", {})["pid"], self.stage.process.pid, "the host did not survive the release")

    def test_every_carrier_holds_or_wears_every_prop_theme(self):
        # A held prop stays beside its carrier, clear of the carrier's drawn
        # head and body; a worn prop sits on the carrier's head box, with a cup
        # on each side and the band above. Every prop also keeps clear of the
        # regions published by the act with its marks (its other performers,
        # its scenery and its text) and of the other props. The test checks
        # every theme listed by the dance, in every act, over several frames.
        # The toasting performers hold a cocktail whatever the song's theme.
        carriers = {
            "disco": {"dance.fan.0", "dance.fan.1"},
            "streamers": {"dance.fan.0", "dance.fan.1"},
            "stadium": {"dance.stadium.fan.5", "dance.stadium.fan.6"},
            "conga": {"dance.conga.robot.0", "dance.conga.robot.3"},
            "kolo": set(),
            "tram": set(),
            # The seventh act draws the controller's board, and its performers do not carry props.
            "matrix": set(),
        }
        self.stage.state["nowPlaying"].update(uid="current", uri="spotify:track:props", title="An original fixture tune")
        self.stage.write_state()
        status = self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path)
        carry = {theme["name"]: theme["carry"] for theme in status["propThemes"]}
        self.assertEqual(carry["headphones"], "worn")
        self.assertEqual(set(status["availableActs"]), set(carriers))

        def overlap(a, b):
            return a[0] < b[0] + b[2] and b[0] < a[0] + a[2] and a[1] < b[1] + b[3] and b[1] < a[1] + a[3]

        for theme in carry:
            self.stage.state["scene"]["songVisual"] = {"trackUid": "current", "theme": theme}
            self.stage.write_state()
            self.stage.eventually(lambda: self.run_dance()["theme"] == theme, f"the dance did not take the theme {theme}")
            for act, expected in carriers.items():
                self.run_dance(act=act)
                self.stage.eventually(lambda: {prop["carrier"] for prop in self.run_dance()["props"]} == expected
                                      and all(prop["theme"] in (theme, "cocktail") for prop in self.run_dance()["props"]),
                                      f"{act} {theme}: the carriers did not report {sorted(expected)}")
                # A held prop on its way out of something's path, or to its
                # other hand, moves by the booth's motion rule (scene::motion)
                # and may still overlap its old region on the way, so a prop is
                # judged only while it is still, and the test waits until it has
                # seen each carrier's prop still. The wait follows the dance's
                # own time. The act's scenery, such as the streamers' records,
                # moves by the dance's clock (clockSeconds), and a prop moves by
                # each frame's time, at most the motion rule's longestStep. So
                # the test waits until the clock has advanced PROP_REST_SECONDS
                # and the frames drawn amount to as many seconds of motion, and
                # a machine that draws fewer frames waits longer. In the
                # streamers act a record crosses a fan's prop places every few
                # seconds, and a prop moved for up to 5 s of the clock at a time
                # in a recording of 40 s.
                still = set()
                sample, first, drawn_at = 0, None, time.monotonic()
                while True:
                    sample += 1
                    status = self.run_dance()
                    if first is None or status["frames"] != last["frames"]:
                        drawn_at = time.monotonic()
                    self.assertLess(time.monotonic() - drawn_at, fixture.STALL_SECONDS,
                                    f"{act} {theme}: the dance did not draw a frame for {fixture.STALL_SECONDS} s")
                    first, last = first or status, status
                    for prop in status["props"]:
                        label = f"{act} {theme}: {prop['carrier']} {prop['carry']} {prop['theme']} {prop['pose']} {prop['side']}"
                        self.assertEqual(prop["carry"], carry[prop["theme"]], label)
                        box, head, body = prop["box"], prop["head"], prop["body"]
                        if prop["carry"] == "worn":
                            # A worn prop goes where the head goes, so anything that
                            # crosses it crosses the head; it is judged by its fit.
                            self.assertTrue(prop["fits"], label)
                            self.assertLess(box[0], head[0], f"{label}: the cups do not cover the head's left side")
                            self.assertGreater(box[0] + box[2], head[0] + head[2], f"{label}: the cups do not cover the head's right side")
                            self.assertLess(box[1], head[1], f"{label}: the band is not above the head")
                            self.assertLess(box[2], 2 * head[2], f"{label}: wider than the head that wears it")
                            still.add(prop["carrier"])
                            continue
                        if prop["moving"] or prop["resizing"]:
                            continue
                        still.add(prop["carrier"])
                        self.assertTrue(prop["clear"], label)
                        self.assertEqual(prop["collisions"], [], label)
                        self.assertFalse(overlap(box, head), f"{label}: {box} covers the head {head}")
                        self.assertFalse(overlap(box, body), f"{label}: {box} covers the body {body}")
                        for region in status["keepClear"]:
                            if region["name"] != prop["carrier"]:
                                self.assertFalse(overlap(box, region["box"]),
                                                 f"{label}: {box} covers the {region['kind']} {region['name']} {region['box']}")
                        for other in status["props"]:
                            if other["carrier"] != prop["carrier"] and other["carry"] == "held":
                                self.assertFalse(overlap(box, other["box"]), f"{label}: {box} covers the prop of {other['carrier']}")
                    if sample >= 3 and still >= expected:
                        break
                    shown = status["clockSeconds"] - first["clockSeconds"]
                    moved = (status["frames"] - first["frames"]) * status["motion"]["longestStep"]
                    if sample >= 3 and min(shown, moved) >= PROP_REST_SECONDS:
                        break
                    time.sleep(.15)
                self.assertEqual(still, expected, f"{act} {theme}: a carrier's prop was not seen at rest")
        self.stage.state["scene"].pop("songVisual")
        self.stage.write_state()
        self.run_dance(restore=True)

    def test_fleet_tags_sit_against_their_own_robots_in_every_act(self):
        # A tag must read as its robot's: it touches the outline drawn by its
        # robot in this frame, a flyer's tag sits above (a carried record hangs
        # below), and tags do not cover each other. Several frames per act
        # cover moving marks. Every text drawn by the scene (tags, the tram's
        # sign) stays in its box.
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path)
        for act in ("disco", "streamers", "conga", "stadium", "kolo", "tram"):
            self.run_dance(act=act)
            self.stage.eventually(lambda: any(t["owner"] == "fleet-VIV" for t in self.stage.run_stage()["sceneDepth"]["tags"]),
                                  f"{act}: the fleet tags did not render")
            texts = set()
            for _ in range(4):
                report = self.stage.run_stage()["text"]
                self.stage.check_text_report(report)
                texts |= report["boxes"].keys()
                scene = self.stage.run_stage()["sceneDepth"]
                names = {a["name"] for a in scene["actors"]}
                for tag in scene["tags"]:
                    label = f"{act}: {tag['name']}"
                    self.assertIn(tag["owner"], names, label)
                    self.assertIn(tag["name"], names, label)
                    self.assertGreaterEqual(tag["gap"], 0, label)
                    self.assertLessEqual(tag["gap"], 12, label)
                    self.assertFalse(tag["overlaps"], label)
                    if tag["owner"] == "fleet-EagleRed":
                        self.assertEqual(tag["side"], "above", label)
                boxes = [t["box"] for t in scene["tags"]]
                for i, a in enumerate(boxes):
                    for b in boxes[i + 1:]:
                        self.assertFalse(a[0] < b[0] + b[2] and b[0] < a[0] + a[2] and a[1] < b[1] + b[3] and b[1] < a[1] + a[3],
                                         f"{act}: tags overlap {a} {b}")
                time.sleep(.3)
            if act == "tram":
                self.assertLessEqual({"dance.tram.route", "dance.tram.sign"}, texts, "the tram's sign was not fitted")
        self.run_dance(restore=True)

    def test_props_keep_clear_of_the_stages_panels(self):
        # The stage publishes its panels over the set (the card of the song
        # playing, the request card, the QR code, the queue preview), and every
        # act's props keep clear of them as they do of the act's own set. A
        # prop that fails to clear a panel lists the panel in its collisions.
        # In the conga a prop held overhead reaches toward the header, and
        # there a prop in its place must not cross a panel.
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path)

        def overlaps(a, b):
            return a[0] < b[0] + b[2] and b[0] < a[0] + a[2] and a[1] < b[1] + b[3] and b[1] < a[1] + a[3]

        for act in ("disco", "streamers", "conga", "kolo", "tram", "stadium"):
            self.run_dance(act=act)
            panels_seen, start = set(), time.monotonic()
            while time.monotonic() - start < 8:
                status = self.run_dance()
                panels = [r for r in status["keepClear"] if r["kind"] == "panel"]
                panels_seen.update(r["name"] for r in panels)
                for prop in status["props"]:
                    if prop["carry"] != "held":
                        continue
                    for panel in panels:
                        if overlaps(prop["box"], panel["box"]):
                            self.assertIn(panel["name"], prop["collisions"],
                                          f"{act}: {prop['carrier']}'s prop crosses {panel['name']} without saying so")
                            # A prop on its way to another hand may pass a panel; one in its place must not.
                            if not prop["moving"]:
                                self.assertNotEqual(act, "conga", f"conga: {prop['carrier']}'s prop crosses {panel['name']}")
            self.assertIn("stage.playing", panels_seen, f"{act}: the stage's panels did not reach the dance")
        self.run_dance(restore=True)

    def test_a_held_prop_eases_to_its_other_hand(self):
        # When moving scenery takes a held prop's place, the prop changes
        # hand, height or size. It moves there from where it was drawn by the
        # motion rule (scene::motion in include/demo/scene.h), and the dance
        # reports the rule's limits: a change seen between two samples less
        # than 0.3 s apart must find the prop still on its way, and every prop
        # moves at most at the rule's top speed and resizes at most at its
        # scale rate.
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path)
        changes = 0
        for act in ("disco", "streamers", "conga", "kolo", "tram", "stadium"):
            self.run_dance(act=act)
            previous, start = {}, time.monotonic()
            while time.monotonic() - start < 12:
                sampled = time.monotonic()
                status = self.run_dance()
                rule = status["motion"]
                props = {p["carrier"]: p for p in status["props"] if p["carry"] == "held"}
                for carrier, prop in props.items():
                    self.assertLessEqual(prop["speed"], rule["topSpeed"] * 1.001, f"{act}: {carrier}'s prop moves too fast")
                    self.assertLessEqual(prop["resizing"], rule["scaleRate"] * 1.001, f"{act}: {carrier}'s prop resizes too fast")
                    before = previous.get(carrier)
                    if before and (before[1]["side"], before[1]["pose"]) != (prop["side"], prop["pose"]):
                        changes += 1
                        if sampled - before[0] < .3:
                            self.assertTrue(prop["moving"], f"{act}: {carrier}'s prop jumped to its {prop['side']} hand")
                    previous[carrier] = (sampled, prop)
        self.assertGreater(changes, 0, "a held prop did not change hand or height in any act, so the check did not run")
        self.run_dance(restore=True)

    def test_performers_keep_clear_of_the_acts_text(self):
        # An act's text (the tram's sign, the stadium's card) must not be
        # covered by a visiting performer, its record, its name tag or its
        # bubble; each of them keeps clear of the text only and passes the
        # props by depth. A delivery crosses every act while the stage is
        # sampled frame by frame; in the stadium the act's clock is set so the
        # card shows while the delivery passes it. Every sample checks every
        # fleet and delivery actor against the regions used by the stage in
        # that frame.
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path)
        self.stage.eventually(lambda: self.stage.run_stage()["marks"]["active"], "the stage did not read the dance's marks")

        def overlaps(a, b):
            return a[0] < b[0] + b[2] and b[0] < a[0] + a[2] and a[1] < b[1] + b[3] and b[1] < a[1] + a[3]

        def inside(inner, outer):
            return (inner[0] >= outer[0] - 1 and inner[1] >= outer[1] - 1 and inner[0] + inner[2] <= outer[0] + outer[2] + 1
                    and inner[1] + inner[3] <= outer[1] + outer[3] + 1)

        # The conga starts at its clock's zero, where the flying leader of
        # the line is about to leave the stage on the right and comes back on
        # the left about 13 s later.
        plan = [("disco", "EagleRed", None), ("streamers", "VIV", None), ("conga", "Navines", 0), ("kolo", "MORUS", None),
                ("tram", "MORUS", None), ("tram", "VIV", None), ("stadium", "MORUS", 22 * 5 - 4.6)]
        moved = {}
        for act, kind, clock in plan:
            request = {"act": act}
            if clock is not None:
                request["clockSeconds"] = clock
            self.run_dance(**request)
            self.stage.magic(f"/robot {kind} Dostava za ekipu")
            start, passed, last = time.monotonic(), set(), {}
            while time.monotonic() - start < 17.5:
                status = self.stage.run_stage()
                regions = [r for r in status["keepClear"]["regions"] if r["shown"]]
                performers = {a["name"]: a["bounds"] for a in status["sceneDepth"]["actors"]
                              if a["name"].startswith("fleet-") and a["name"] != "fleet-ambience"}
                if "bubble" in status["delivery"]:
                    performers["bubble"] = status["delivery"]["bubble"]
                texts = status["text"]["boxes"]
                moving = status["motion"]["moving"]
                for speed in moving.values():
                    self.assertLessEqual(speed, status["motion"]["topSpeed"] * 1.001, f"{act}: a performer moves too fast {moving}")
                # A robot's bubble and name tag move with the robot; a record
                # moves to its landing, and on the way it moves out of any
                # region in its path.
                owner = lambda name: (f"fleet-delivery-{kind}" if name == "bubble"
                                      else name.removesuffix("-tag").removesuffix("-shadow"))
                # Every performer keeps clear of the text only and passes props
                # by depth, and its name tag with it; the stage reports the
                # kinds of region avoided by each performer (avoids) and by
                # each tag (tagAvoids).
                avoids, tag_avoids = status["keepClear"]["avoids"], status["keepClear"]["tagAvoids"]
                for name, kinds in list(avoids.items()) + list(tag_avoids.items()):
                    self.assertEqual(kinds, ["text"], f"{act}: {name} keeps clear of more than the act's text")

                def avoided(name, region):
                    if name.endswith("-tag"):
                        self.assertIn(name, tag_avoids, f"the stage does not say what {name} keeps clear of")
                        return region.get("kind", "text") in tag_avoids[name]
                    return region.get("kind", "text") in avoids.get(owner(name), ["text"])
                for region in regions:
                    label = f"{act} with {kind} at {status['delivery']['age']:.1f} s: {region['name']}"
                    delivery = performers.get(f"fleet-delivery-{kind}")
                    if delivery and delivery[0] < region["box"][0] + region["box"][2] and region["box"][0] < delivery[0] + delivery[2]:
                        passed.add(region["name"])
                    if region["name"] in texts:
                        self.assertTrue(inside(texts[region["name"]]["box"], region["box"]), f"{label} does not enclose its text")
                    for name, bounds in performers.items():
                        if not avoided(name, region):
                            continue
                        self.assertFalse(overlaps(bounds, region["box"]), f"{label} is covered by {name} {bounds}")
                # Only a region moves a performer off its own path: when the
                # act has not announced a text, a flyer drifts back toward its
                # mark and follows its path off the stage and back, and it is
                # not held at the edge. The first two seconds let a drift from
                # the previous act's text come to a stop.
                text_announced = any(r.get("kind", "text") == "text" for r in status["keepClear"]["regions"])
                for key, (dx, dy) in status["keepClear"]["shifts"].items():
                    if regions and abs(dx) + abs(dy) > 1:
                        moved.setdefault(act, set()).add(key)
                    size = abs(dx) + abs(dy)
                    if not text_announced and time.monotonic() - start > 2:
                        self.assertLessEqual(size, last.get(key, size) + 1,
                                             f"{act}: {key} was moved {dx:.0f}, {dy:.0f} without text in its way")
                    last[key] = size
                time.sleep(.08)
            if act in ("tram", "stadium"):
                # The stage reported the text as shown in a frame where the
                # delivery crossed its columns, so the delivery passed the text.
                self.assertTrue(passed, f"{act}: the delivery never passed its text while the stage reported it shown")
        # The text was in the way somewhere, so the check above saw performers
        # that moved, and not only performers that were clear anyway.
        # Each robot on the delivery lane is an actor of its own,
        # fleet-delivery-<robot>, and its record is the actor
        # fleet-delivery-<robot>-record. The record's landing moves by the
        # shift -record, and its flight by the shift -record-flight.
        robots = lambda act: {k for k in moved.get(act, set()) if k.startswith("fleet-delivery-") and "-record" not in k}
        records = lambda act: {k for k in moved.get(act, set()) if k.startswith("fleet-delivery-") and "-record" in k}
        self.assertTrue(robots("tram"), moved)
        self.assertTrue(records("tram"), moved)
        self.assertTrue(robots("stadium"), moved)
        self.run_dance(restore=True)

    def test_a_performer_changes_sides_of_an_actor_only_beside_it(self):
        # Every visiting performer's depth goes through one rule
        # (scene::OverlapSides, booth/docs/stage.md "Fleet marks"). Where the
        # performer and an actor overlapped by it both stand on the floor (a
        # robot on its wheels, an actor added by the dance with Frame::stand),
        # the performer takes the side given by their floor points, in every
        # frame. Where one of them does not stand (a flyer, a record in the
        # air, hung or set scenery), the nearer of the two changes only where
        # their drawings do not overlap. The stage checks that in every frame
        # it draws against the frame before (comparedOver and swappedOver
        # under overlapSides). Two samples taken here are one or more frames
        # apart, and a performer may pass beside an actor and change sides in
        # a frame between them, so the test reads the stage's counts and does
        # not compare its own samples. The test samples every act, and a
        # flying delivery with its record. The conga starts 15 s into its
        # clock: about 3 s later, the drone's floor point on the line's wavy
        # path asks to swap sides with the leader while the drone hovers over
        # the leader's raised prop, and the stage must refuse that swap and
        # report it under overlapSides. The walkers take the floor points' side
        # of each dancer and fan on their way.
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path)
        self.stage.eventually(lambda: self.stage.run_stage()["marks"]["active"], "the stage did not read the dance's marks")

        def overlaps(a, b):
            return a[0] < b[0] + b[2] and b[0] < a[0] + a[2] and a[1] < b[1] + b[3] and b[1] < a[1] + a[3]

        def counted(key, sides, since):
            """Return how much the stage's count `key` grew over all
            performers from the overlapSides `since` to `sides`."""
            return sum(report[key] - since.get(performer, {}).get(key, 0) for performer, report in sides.items())

        def sample(label, seconds, since, until=None):
            """Sample the scene and return the performers seen, the walkers
            that took a floor order, and the stage's overlapSides at the end.
            Fail when a performer was drawn on the other side of an actor while
            drawn over it, in any frame since the overlapSides `since`."""
            seen, walked, start = set(), set(), time.monotonic()
            status = self.stage.run_stage()
            while time.monotonic() - start < seconds and not (until and until(status)):
                status = self.stage.run_stage()
                sides = status["overlapSides"]
                # The stage's performers are the actors moved out of the text
                # by the stage, a delivery and its record among them.
                performers = list(status["keepClear"]["avoids"])
                actors = {a["name"]: a for a in status["sceneDepth"]["actors"] if not a.get("ground") and not a.get("front")}
                for performer in (p for p in performers if p in actors and p in sides):
                    seen.add(performer)
                    own = performer.removesuffix("-record").removesuffix("-flight")
                    report = sides[performer]
                    for name, actor in actors.items():
                        # "drawn" is the bounds of each actor's drawing in
                        # this frame; "bounds" adds the rasterized margin.
                        if name.startswith(own) or not overlaps(actors[performer]["drawn"], actor["drawn"]):
                            continue
                        stands = sides[name]["stands"] if name in sides else actor.get("stands", False)
                        if report["stands"] and stands and not report["conflicting"]:
                            # For two standing drawings, the floor points decide the side.
                            floor = sides[name]["floor"] if name in sides else actor["depth"]
                            if abs(report["floor"] - floor) > .01:
                                self.assertEqual(actors[performer]["depth"] < actor["depth"], report["floor"] < floor,
                                                 f"{label}: {performer} took the wrong side of standing {name}: {report}")
                for performer, report in sides.items():
                    if report["stands"] and any(h["floor"] for h in report["holds"]) and performer.startswith("fleet-") \
                            and "-delivery-" not in performer:
                        walked.add(performer)
                time.sleep(.05)
            sides = status["overlapSides"]
            for performer, report in sides.items():
                for hold in report["holds"]:
                    self.assertIn(hold["side"], ("front", "behind"), report)
                self.assertEqual(report["swappedOver"], since.get(performer, {}).get("swappedOver", 0),
                                 f"{label}: {performer} swapped sides of an actor while drawn over it: {report.get('lastSwappedOver')}")
            return seen, walked, sides

        refused = lambda sides, performer: sides.get(performer, {}).get("refused", 0)
        walkers = set()
        # Each act's check starts where the one before ended, so the stage's
        # counts cover every frame from here to the delivery's end.
        last = self.stage.run_stage()["overlapSides"]
        for act, clock, seconds in [("disco", None, 8), ("streamers", None, 6), ("conga", 15, 8), ("stadium", None, 6),
                                    ("kolo", None, 8), ("tram", None, 6)]:
            request = {"act": act}
            if clock is not None:
                request["clockSeconds"] = clock
            before = self.stage.run_stage()["overlapSides"]
            self.run_dance(**request)
            seen, walked, sides = sample(act, seconds, last)
            last = sides
            walkers |= walked
            if act == "conga":
                self.assertTrue(counted("comparedOver", sides, before),
                                "conga: the drone did not overlap an actor of the line, so the comparison did not run")
                shadows = {a["name"] for a in self.stage.run_stage()["sceneDepth"]["actors"] if a["name"].endswith("-shadow")}
                drone = next((f for f in seen if f + "-shadow" in shadows), None)
                self.assertIsNotNone(drone, "conga: a flyer was not drawn")
                self.assertGreater(refused(sides, drone), refused(before, drone),
                                   f"conga: {drone}'s floor point never asked to swap sides while over the line: {sides.get(drone)}")
        # Somewhere in the acts, a walker took the floor points' side of a
        # standing actor on its way: a dancer, a fan or the tram.
        self.assertTrue(walkers, "a walker did not overlap a standing actor, so the floor order was not exercised")
        # A flying delivery and its record go through the same rule.
        flying = next(a["name"].removeprefix("fleet-").removesuffix("-shadow") for a in self.stage.run_stage()["sceneDepth"]["actors"]
                      if a["name"].endswith("-shadow") and not a["name"].startswith("fleet-delivery-"))
        self.run_dance(act="stadium")
        self.stage.run_stage(runCommand=f"/robot {flying} Let preko publike", sender="test")
        delivery = f"fleet-delivery-{flying}"
        self.stage.eventually(lambda: delivery in {a["name"] for a in self.stage.run_stage()["sceneDepth"]["actors"]},
                              f"{flying}'s delivery did not set off", seconds=20)
        seen, walked, sides = sample("delivery", 20, last, until=lambda status: not status["deliveries"])
        self.assertIn(delivery, seen, "the flying delivery was not sampled as a performer")
        self.assertIn(delivery, sides, "the flying delivery's depth did not go through OverlapSides")
        self.run_dance(restore=True)

    def test_shared_scene_budget_and_independent_generation_release(self):
        self.stage.run_stage(composerDraft={"text": "Jedan zajednički prostor, isti nacrt.", "cursor": 20, "anchor": 4})
        draft = self.stage.editor_draft()
        first = self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path, act="kolo")
        self.assertTrue(self.beats.subscribed.wait(3))

        def scene_id():
            objects = [o for o in self.client.request("object.list", {}) if o.get("objectName") == "sceneDepth"]
            self.assertLessEqual(len(objects), 1, "separate module registries duplicated the compositor")
            return objects[0]["id"] if objects else None

        self.stage.eventually(lambda: self.stage.run_stage()["sceneDepth"]["owners"] == 2
                              and self.run_dance()["frames"] >= 3, "both modules did not join the scene")
        shared = scene_id()
        self.assertIsNotNone(shared)
        scene = self.stage.run_stage()["sceneDepth"]
        self.assertEqual(scene["error"], "")
        self.assertTrue(any(a["name"].startswith("dance.kolo.dancer.") for a in scene["actors"]))
        names = {a["name"] for a in scene["actors"]}
        self.assertIn("fleet-VIV", names)
        # Name tags are separate scene items, so the floor in front of a robot
        # does not cover its tag; the flyer's floor shadow marks its depth.
        self.assertTrue({"fleet-EagleRed-tag", "fleet-VIV-tag", "fleet-Navines-tag", "fleet-EagleRed-shadow"} <= names, names)
        # The busiest act uses 41 items; the fleet adds at most ten (ambience,
        # three bodies, their tags, the flyer's shadow, a delivery and its tag).
        self.assertLessEqual(len(scene["actors"]), 51)
        capture = os.environ.get("PARTY_DEPTH_CAPTURE")
        if capture:
            self.stage.capture_window(str(Path(capture).with_suffix(".kolo.png")))

        # A real 4K widget exercises the wide streamer path. Every actor is drawn
        # into at most four window-sized atlas pages; all seven ribbons and both
        # prop holders survive.
        window = subprocess.check_output(["xdotool", "search", "--pid", str(self.stage.process.pid), "--name", "LARICS"],
                                         env=self.stage.environment, text=True).splitlines()[-1]
        subprocess.run(["xdotool", "windowsize", "--sync", window, "3840", "2160"],
                       env=self.stage.environment, check=True)
        before = self.run_dance()["frames"]
        self.run_dance(act="streamers")
        self.stage.eventually(lambda: self.run_dance()["frames"] > before + 2
                              and self.run_dance()["height"] >= 2100, "the4K actor surface did not render")
        large = self.stage.run_stage()["sceneDepth"]
        names = [a["name"] for a in large["actors"]]
        self.assertEqual(sum(n.startswith("dance.streamer.") for n in names), 7, large)
        self.assertEqual(sum(n.startswith("dance.fan.") for n in names), 2, large)
        atlas = large["atlas"]
        self.assertLessEqual(atlas["pages"], 4, large)
        self.assertLessEqual(large["rasterPixels"], atlas["pages"] * atlas["width"] * atlas["pageHeight"], large)
        self.assertEqual(large["error"], "")
        if capture:
            self.stage.capture_window(str(Path(capture).with_suffix(".streamers4k.png")))
        subprocess.run(["xdotool", "windowsize", "--sync", window, "2560", "1600"],
                       env=self.stage.environment, check=True)

        # Release the registry's first module generation while the second still
        # owns it, then load a distinct DSO and rejoin the exact same QObject.
        before = self.run_dance()["frames"]
        self.stage.run_stage(restore=True)
        self.assertEqual(scene_id(), shared)
        self.stage.eventually(lambda: self.run_dance()["frames"] > before + 2, "dance stopped when the first owner left")
        stage_copy = self.stage.folder / "party-stage-next.so"
        shutil.copyfile(fixture.BUILD / "agent_snippet_party_stage.so", stage_copy)
        self.stage.module = self.client.request("snippet.load", {"path": str(stage_copy)})["moduleId"]
        self.stage.run_stage(stateFile=str(self.stage.state_file), composerDraft=draft)
        self.stage.eventually(lambda: self.stage.run_stage()["sceneDepth"]["owners"] == 2, "the new stage generation did not join")
        self.assertEqual(scene_id(), shared)
        self.assertEqual(self.stage.editor_draft(), draft)
        self.run_dance(restore=True)
        self.assertEqual(scene_id(), shared)
        self.assertEqual(self.stage.run_stage()["sceneDepth"]["owners"], 1)
        dance_copy = self.stage.folder / "party-dance-next.so"
        shutil.copyfile(fixture.BUILD / "agent_snippet_party_dance.so", dance_copy)
        self.module = self.client.request("snippet.load", {"path": str(dance_copy)})["moduleId"]
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path)
        self.stage.eventually(lambda: self.stage.run_stage()["sceneDepth"]["owners"] == 2, "the new dance generation did not join")
        self.assertEqual(scene_id(), shared)
        self.run_dance(restore=True); self.stage.run_stage(restore=True)
        self.assertIsNone(scene_id(), "last-owner release retained the registry")

        # In the reverse order of acquisition, the dance DSO creates the
        # registry, the stage joins, and the dance that created the registry
        # can leave first.
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path, act="conga")
        reverse = scene_id(); self.assertIsNotNone(reverse)
        self.stage.run_stage(stateFile=str(self.stage.state_file), composerDraft=draft)
        self.stage.eventually(lambda: self.stage.run_stage()["sceneDepth"]["owners"] == 2, "reverse load order failed")
        self.assertEqual(scene_id(), reverse)
        self.run_dance(restore=True)
        before = self.stage.run_stage()["sceneDepth"]["frames"]
        self.stage.eventually(lambda: self.stage.run_stage()["sceneDepth"]["frames"] > before + 2,
                              "the stage stopped when the creating dance owner left")
        self.assertEqual(self.stage.editor_draft(), draft)
        self.assertFalse(self.stage.server.playback_requests or self.stage.server.skip_requests or self.stage.server.requests
                         or self.stage.server.message_attempts)
        self.stage.run_stage(restore=True)
        self.assertIsNone(scene_id())


    def test_shared_scene_keeps_its_owners_when_a_release_elsewhere_is_refused(self):
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path, act="kolo")
        self.stage.run_stage(composerDraft={"text": "Sačuvaj nacrt pri odbijenom uklanjanju.", "cursor": 18, "anchor": 4})
        draft = self.stage.editor_draft()
        self.stage.eventually(lambda: self.stage.run_stage()["sceneDepth"]["owners"] == 2, "owners did not join")
        registry = next(o["id"] for o in self.client.request("object.list", {}) if o.get("objectName") == "sceneDepth")
        # Both modules declare gui, so the host refuses a release under another
        # executor before the module runs, and the shared scene, its owners and
        # the composer's draft stay; the release under gui then goes through.
        for owner in (self.stage.module, self.module):
            with self.assertRaises(ProtocolError) as refused:
                self.client.request("snippet.release", {"moduleId": owner, "executor": "object", "target": {"id": "1"}})
            self.assertEqual(refused.exception.code, "wrong_executor")
            self.assertEqual(self.stage.run_stage()["sceneDepth"]["owners"], 2)
            self.assertEqual(next(o["id"] for o in self.client.request("object.list", {})
                                  if o.get("objectName") == "sceneDepth"), registry)
            self.assertEqual(self.stage.editor_draft(), draft)
        for owner, remaining in ((self.module, 1), (self.stage.module, 0)):
            operation = self.client.request("snippet.release", {"moduleId": owner, "executor": "gui"})
            result = self.client.wait_for_operation(operation["operationId"], timeout=fixture.STALL_SECONDS)["data"]
            self.assertEqual(result["outcome"], "completed", result)
            if remaining:
                self.assertEqual(self.stage.run_stage()["sceneDepth"]["owners"], remaining)
                self.assertEqual(self.stage.editor_draft(), draft)
            else:
                self.assertFalse(any(o.get("objectName") == "sceneDepth" for o in self.client.request("object.list", {})))
        self.assertFalse(self.stage.server.playback_requests or self.stage.server.skip_requests or self.stage.server.requests
                         or self.stage.server.message_attempts)


    def test_song_visual_cue_tracks_occurrence_and_recovers_without_reset(self):
        self.stage.state["nowPlaying"].update(uid="current", uri="spotify:track:original", title="An original fixture tune")
        self.stage.write_state()
        original = self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path)
        self.assertEqual(original["themeSource"], "automatic")
        self.assertEqual(original["theme"], original["automaticTheme"])
        identity = {key: original[key] for key in ("songKey", "songRevision", "act")}

        def expect(theme, source, identity_expected=identity):
            self.stage.eventually(lambda: self.run_dance()["theme"] == theme and self.run_dance()["themeSource"] == source,
                                  f"expected {source} artwork {theme}")
            current = self.run_dance()
            self.assertEqual({key: current[key] for key in identity_expected}, identity_expected)
            return current

        self.stage.state["scene"]["songVisual"] = {"trackUid": "current", "theme": "cocktail"}
        self.stage.write_state()
        cue = expect("cocktail", "cue")
        self.assertEqual(cue["automaticTheme"], original["automaticTheme"])
        self.stage.state["nowPlaying"]["progressMs"] += 1000
        self.stage.state["queue"] = [{"uid": "next", "title": "Another original tune"}]
        self.stage.write_state()
        time.sleep(.6)
        expect("cocktail", "cue")

        self.stage.state["scene"]["songVisual"]["theme"] = "compass"
        self.stage.write_state()
        expect("compass", "cue")
        self.stage.state_file.unlink()
        self.stage.eventually(lambda: bool(self.run_dance()["stateError"]), "missing state was not observed")
        expect("compass", "cue")
        self.stage.write_state()
        self.stage.eventually(lambda: not self.run_dance()["stateError"], "identical restored state did not clear its error")
        expect("compass", "cue")
        self.stage.state_file.write_text("{broken")
        self.stage.eventually(lambda: bool(self.run_dance()["stateError"]), "invalid state was not observed")
        self.run_dance(restore=True)
        reloaded = self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path)
        self.assertTrue(reloaded["stateError"])
        expect("compass", "cue")
        self.stage.write_state()
        self.stage.eventually(lambda: not self.run_dance()["stateError"], "state did not recover")

        current_track = self.stage.state["nowPlaying"]
        self.stage.state["nowPlaying"] = None
        self.stage.write_state()
        expect(original["automaticTheme"], "automatic")
        self.run_dance(restore=True)
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path)
        expect(original["automaticTheme"], "automatic")
        self.stage.state["nowPlaying"] = current_track
        self.stage.write_state()
        expect("compass", "cue")

        for cue in (None, {"trackUid": "current", "theme": "unknown"}, {"trackUid": "next", "theme": "dandelion"}):
            self.stage.state["scene"]["songVisual"] = cue
            self.stage.write_state()
            time.sleep(.55)
            expect(original["automaticTheme"], "automatic")
        self.stage.state["nowPlaying"].update(uid="next", uri="spotify:track:next")
        self.stage.write_state()
        self.stage.eventually(lambda: self.run_dance()["songRevision"] == original["songRevision"] + 1,
                              "new occurrence did not advance identity")
        current = self.run_dance()
        next_identity = {key: current[key] for key in ("songKey", "songRevision", "act")}
        expect("dandelion", "cue", next_identity)
        self.stage.state["scene"].pop("songVisual")
        self.stage.write_state()
        expect(current["automaticTheme"], "automatic", next_identity)
        self.run_dance(restore=True)

    # The tests below run two builds of the party registries in one host, at
    # two identities (include/agent/shared_object.h). The second build is the
    # dance built with QTRA_SHARED_IDENTITY_VARIANT=shift, from the build
    # target test_party_dance_layout_shift.

    def registry_probe(self, shift):
        """Loads a probe of the party registries into this test's host, at the
        dance's identity (shift 0) or at the shifted dance's (shift 1), and
        returns a function that runs it. Run with front=True, the probe adds an
        owner of its identity's scene that submits one front actor; front=False
        removes that owner."""
        probes = type(self).__dict__.get("_registry_probes")
        if probes is None:
            folder = tempfile.TemporaryDirectory(prefix="qtra-registry-probe-")
            type(self).addClassCleanup(folder.cleanup)
            probes = {"folder": Path(folder.name)}
            type(self)._registry_probes = probes
        if shift not in probes:
            source = probes["folder"] / "registry_probe.cpp"
            source.write_text(REGISTRY_PROBE)
            library = probes["folder"] / f"registry_probe_{shift}.so"
            compiled = subprocess.run([fixture.sys.executable, str(fixture.ROOT / "tools" / "agentctl.py"), "--compact", "compile",
                "--compile-db", str(fixture.BUILD / "compile_commands.json"), "--context", fixture.STAGE_CONTEXT,
                str(source), "--output", str(library),
                *(["--extra=-DQTRA_SHARED_IDENTITY_VARIANT=shift"] if shift else [])], capture_output=True, text=True)
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            probes[shift] = library
        module = self.client.request("snippet.load", {"path": str(probes[shift])})["moduleId"]
        return lambda **request: self.run_module(module, **request)

    def run_module(self, module, **request):
        operation = self.client.request("snippet.run", {"moduleId": module, "executor": "gui", "request": request})
        result = self.client.wait_for_operation(operation["operationId"], timeout=fixture.STALL_SECONDS)["data"]
        self.assertEqual(result["outcome"], "completed", result)
        return result["result"]

    def layouts(self, probe, name):
        """Return the identities of the cube's registries whose objectName is
        `name`, in child order."""
        return [layout for registry, layout in probe()["registries"] if registry == name]

    def start_second_layout(self):
        """Runs the shifted dance beside the stage and checks that each identity
        draws and keeps its commands and marks in its own registries. Returns
        the shifted module's id, the two probes, and the identities of the
        normal and of the shifted build."""
        path = fixture.BUILD / "test_party_dance_layout_shift.so"
        normal, shifted = self.registry_probe(0), self.registry_probe(1)
        layout = normal()["layout"]
        other = shifted()["layout"]
        self.assertEqual(set(other), set(layout))
        self.assertTrue(all(other[key] != layout[key] for key in layout), (layout, other))
        module = self.client.request("snippet.load", {"path": str(path)})["moduleId"]
        self.assertEqual(self.run_module(module, stateFile=str(self.stage.state_file), agentSocket=self.beats.path,
                                         act="kolo")["act"], "kolo")
        # The older layout's objects come first among the cube's children, and
        # a module that uses QObject::findChild relies on that order.
        self.assertEqual(self.layouts(normal, "sceneDepth"), [layout["scene"], other["scene"]])
        self.assertEqual(self.layouts(normal, "partyCommands"), [layout["commands"], other["commands"]])
        self.assertEqual(self.layouts(normal, "partyFormations"), [layout["formations"], other["formations"]])

        def frames():
            return normal()["scene"]["frames"], shifted()["scene"]["frames"]

        self.stage.eventually(lambda: any(a["name"] == "fleet-VIV" for a in normal()["scene"]["actors"])
                              and any(a["name"].startswith("dance.kolo.dancer.") for a in shifted()["scene"]["actors"]),
                              "the two layouts' scenes did not both draw their actors")
        before = frames()
        self.stage.eventually(lambda: all(after > first + 2 for after, first in zip(frames(), before)),
                              "the two scenes did not both keep drawing")
        ours, theirs = normal(), shifted()
        for probe in (ours, theirs):
            self.assertEqual(probe["scene"]["owners"], 1, probe["scene"])
            self.assertEqual(probe["scene"]["error"], "", probe["scene"])
        ours_names = {a["name"] for a in ours["scene"]["actors"]}
        theirs_names = {a["name"] for a in theirs["scene"]["actors"]}
        self.assertFalse(any(name.startswith("dance.") for name in ours_names), ours_names)
        self.assertFalse(any(name.startswith("fleet-") for name in theirs_names), theirs_names)
        # The stage reports the scene of its own layout.
        stage = self.stage.run_stage()
        self.assertEqual(stage["sceneDepth"]["owners"], 1)
        self.assertIn("fleet-VIV", {a["name"] for a in stage["sceneDepth"]["actors"]})
        # Commands and marks stay within their layout: the stage's desk lists
        # only its own layout's commands, and the dance publishes its marks
        # where only the shifted layout's cast would read them.
        self.assertEqual(set(theirs["commands"]["names"]), {"ples", "konfeti"})
        self.assertFalse({"ples", "konfeti"} & set(ours["commands"]["names"]))
        self.assertFalse({"ples", "konfeti"} & {c["name"] for c in stage["magicCommands"]["commands"]})
        # Settings go with the commands: the dance's switch is in its own layout.
        self.assertEqual(theirs["commands"]["settings"], ["zumiranje"])
        self.assertNotIn("zumiranje", ours["commands"]["settings"])
        self.assertTrue(ours["commands"]["console"])
        self.assertFalse(theirs["commands"]["console"])
        self.assertFalse(ours["formations"]["active"])
        self.assertTrue(theirs["formations"]["active"])
        self.assertGreater(theirs["formations"]["walkers"], 0)
        # Each scene's front layer copies its own scene's front actors out of
        # that scene's atlas, after that scene's fence, in the same frames: the
        # probe's actor in the normal layout's scene, the shifted dance's
        # confetti in the other.
        normal(front=True)

        def fronts():
            return normal()["scene"], shifted()["scene"]

        def shown(scene):
            front = [a for a in scene["actors"] if a["front"]]
            return (scene["front"]["visible"] and scene["front"]["sharesAtlas"] and front
                    and scene["front"]["quads"] == len(front))

        self.stage.eventually(lambda: all(shown(scene) for scene in fronts()),
                              "the two scenes' front layers did not both show their own actors")
        ours, theirs = fronts()
        self.assertEqual([a["name"] for a in ours["actors"] if a["front"]], ["probe.front"])
        self.assertTrue(all(a["name"].startswith("dance.confetti.") for a in theirs["actors"] if a["front"]), theirs["actors"])
        before = [scene["front"]["paints"] for scene in (ours, theirs)]
        self.stage.eventually(lambda: all(scene["front"]["paints"] > first + 2 for scene, first in zip(fronts(), before)),
                              "the two front layers did not both keep painting")
        for scene in fronts():
            self.assertEqual(scene["error"], "", scene)
        normal(front=False)
        self.stage.eventually(lambda: normal()["scene"]["owners"] == 1 and normal()["scene"]["front"]["quads"] == 0,
                              "the probe's front actor did not leave the normal layout's scene")
        return module, normal, shifted, layout, other

    def test_two_registry_layouts_draw_side_by_side_and_part_with_the_stage_released_first(self):
        module, normal, shifted, layout, other = self.start_second_layout()
        self.stage.run_stage(restore=True)
        # The stage's scene, command and marks registries leave with the stage,
        # their last owner, because a dance of the normal build does not run
        # beside it.
        self.assertEqual(self.layouts(normal, "sceneDepth"), [other["scene"]])
        self.assertEqual(self.layouts(normal, "partyCommands"), [other["commands"]])
        self.assertEqual(self.layouts(normal, "partyFormations"), [other["formations"]])
        before = shifted()["scene"]["frames"]
        self.stage.eventually(lambda: shifted()["scene"]["frames"] > before + 2, "the shifted dance stopped with the stage")
        self.run_module(module, restore=True)
        self.assertEqual(self.layouts(normal, "sceneDepth"), [])
        self.assertEqual(self.layouts(normal, "partyCommands"), [])
        self.assertEqual(self.layouts(normal, "partyFormations"), [])
        self.assertNotIn("formations", shifted())
        self.assertFalse(any(o.get("objectName") == "partyDance" for o in self.client.request("object.list", {})))
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path, act="kolo")
        self.assertEqual(self.layouts(normal, "sceneDepth"), [layout["scene"]])
        self.assertEqual(self.layouts(normal, "partyCommands"), [layout["commands"]])
        self.assertEqual(self.layouts(normal, "partyFormations"), [layout["formations"]])
        final = normal()
        self.assertEqual(final["scene"]["owners"], 1)
        self.assertEqual(set(final["commands"]["names"]), {"ples", "konfeti"})
        self.assertEqual(final["commands"]["settings"], ["zumiranje"])
        self.assertTrue(final["formations"]["active"])
        self.assertNotIn("formations", shifted())
        before = self.run_dance()["frames"]
        self.stage.eventually(lambda: self.run_dance()["frames"] > before + 2, "the normal dance did not draw")
        self.assertEqual(normal()["scene"]["error"], "")
        self.run_dance(restore=True)
        self.assertEqual(normal()["registries"], [])
        self.assertEqual(self.client.request("hello", {})["pid"], self.stage.process.pid)

    def test_two_registry_layouts_part_with_the_dance_replaced_first(self):
        module, normal, shifted, layout, other = self.start_second_layout()
        self.stage.run_stage(composerDraft={"text": "Nacrt ostaje dok se ples mijenja.", "cursor": 5, "anchor": 2})
        draft = self.stage.editor_draft()
        self.run_module(module, restore=True)
        # The shifted identity's scene, commands and marks leave with the
        # shifted dance, their last owner.
        self.assertEqual(self.layouts(normal, "sceneDepth"), [layout["scene"]])
        self.assertEqual(self.layouts(normal, "partyCommands"), [layout["commands"]])
        self.assertEqual(self.layouts(normal, "partyFormations"), [layout["formations"]])
        self.assertNotIn("formations", shifted())
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path, act="kolo")
        self.stage.eventually(lambda: self.stage.run_stage()["sceneDepth"]["owners"] == 2, "the normal dance did not join the stage's scene")
        self.stage.eventually(lambda: {"ples", "konfeti"} <= {c["name"] for c in self.stage.run_stage()["magicCommands"]["commands"]},
                              "the stage's desk did not list the normal dance's commands")
        self.assertTrue(normal()["formations"]["active"])
        self.assertEqual(self.stage.editor_draft(), draft)
        self.stage.run_stage(restore=True)
        self.assertEqual(self.layouts(normal, "sceneDepth"), [layout["scene"]])
        self.assertEqual(self.layouts(normal, "partyCommands"), [layout["commands"]])
        self.assertEqual(self.layouts(normal, "partyFormations"), [layout["formations"]])
        final = normal()
        self.assertEqual(final["scene"]["owners"], 1)
        self.assertEqual(set(final["commands"]["names"]), {"ples", "konfeti"})
        self.assertFalse(final["commands"]["console"])
        self.assertTrue(final["formations"]["active"])
        before = final["scene"]["frames"]
        self.stage.eventually(lambda: normal()["scene"]["frames"] > before + 2, "the dance stopped with the stage")
        self.run_dance(restore=True)
        self.assertEqual(normal()["registries"], [])

    def test_command_and_marks_registries_leave_with_their_last_owner(self):
        normal = self.registry_probe(0)
        layout = normal()["layout"]

        def marks():
            """Return the agent's ids of the cube's marks registries."""
            return [o["id"] for o in self.client.request("object.list", {}) if o.get("objectName") == "partyFormations"]

        # The stage registers commands and owns the marks registry through its
        # panels; the registry does not have a provider yet.
        self.assertEqual(self.layouts(normal, "partyCommands"), [layout["commands"]])
        self.assertEqual(self.layouts(normal, "partyFormations"), [layout["formations"]])
        self.assertFalse(normal()["formations"]["active"])
        registry = marks()
        self.assertEqual(len(registry), 1)
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path, act="tram")
        self.assertTrue(normal()["formations"]["active"])
        self.assertEqual(marks(), registry)
        # The marks registry stays when its provider leaves, owned by the
        # stage's panels; the command registry keeps the stage's commands.
        self.run_dance(restore=True)
        self.assertEqual(marks(), registry)
        self.assertFalse(normal()["formations"]["active"])
        self.assertEqual(self.layouts(normal, "partyCommands"), [layout["commands"]])
        self.assertFalse({"ples", "konfeti"} & set(normal()["commands"]["names"]))
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path, act="tram")
        self.assertEqual(marks(), registry)
        self.assertTrue(normal()["formations"]["active"])
        # The command and marks registries leave when the stage, its desk and
        # the dance have all left, together with the scene; while the dance
        # stays, it keeps the marks registry as its provider.
        self.stage.run_stage(restore=True)
        self.assertEqual(self.layouts(normal, "partyCommands"), [layout["commands"]])
        self.assertEqual(set(normal()["commands"]["names"]), {"ples", "konfeti"})
        self.assertEqual(marks(), registry)
        self.run_dance(restore=True)
        self.assertEqual(normal()["registries"], [])
        self.assertEqual(marks(), [])
        # The next acquire creates the scene, the command and the marks
        # registry again, and the first registration keeps them.
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path, act="tram")
        self.assertEqual(self.layouts(normal, "sceneDepth"), [layout["scene"]])
        self.assertEqual(self.layouts(normal, "partyCommands"), [layout["commands"]])
        registry = marks()
        self.assertEqual(len(registry), 1)
        self.assertEqual(set(normal()["commands"]["names"]), {"ples", "konfeti"})
        self.assertTrue(normal()["formations"]["active"])
        self.stage.run_stage(stateFile=str(self.stage.state_file))
        self.stage.eventually(lambda: self.stage.run_stage()["sceneDepth"]["owners"] == 2, "the stage did not join the new scene")
        stage = self.stage.run_stage()
        self.assertTrue({"ples", "konfeti"} <= {c["name"] for c in stage["magicCommands"]["commands"]})
        self.assertTrue(normal()["commands"]["console"])
        self.assertEqual(self.layouts(normal, "partyCommands"), [layout["commands"]])
        self.assertEqual(marks(), registry)
        self.stage.run_stage(restore=True)
        self.run_dance(restore=True)
        self.assertEqual(normal()["registries"], [])
        self.assertEqual(marks(), [])

    def test_the_act_clock_and_the_dancers_continue_across_a_reload(self):
        # The dancers' motion and the confetti follow the act's clock
        # (clockSeconds). The dance hands the clock over with the wall time of
        # the reading, and a new generation continues it, counting the time
        # between the handover and its take-over. The dancers are then where
        # the act has them at that moment, and not where they were at the
        # act's start, and a volley of confetti in the air goes on falling.
        # Drawn at the same clock, the new generation puts each dancer where
        # the old one did, within a dancer's movement between the two compared
        # frames; those frames are at most one frame apart.
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path, act="kolo", clockSeconds=400)

        def drawn():
            """Return the act's clock of the dance's last frame and the boxes
            of the kolo's dancers in that frame."""
            frame = self.run_dance()["drawn"]
            return frame["clockSeconds"], {name: box for name, box in frame["actors"].items() if name.startswith("dance.kolo.dancer.")}

        def moved(a, b):
            return max(max(abs(x - y) for x, y in zip(a[name], b[name])) for name in a)

        self.stage.eventually(lambda: len(drawn()[1]) >= 2, "the kolo's dancers were not drawn")
        # Measure how fast the dancers move, in pixels per second of the act's
        # clock.
        first = drawn()
        second = drawn()
        while second[0] == first[0]:
            second = drawn()
        self.assertEqual(set(first[1]), set(second[1]), "the kolo's cast changed between two frames")
        speed = moved(first[1], second[1]) / (second[0] - first[0])
        self.stage.magic("/konfeti")
        fired = time.monotonic()
        reference = drawn()
        before = self.run_dance()
        self.assertTrue(before["burstActive"], "the confetti did not fly")
        clock, wall = before["clockSeconds"], time.monotonic()
        self.run_dance(restore=True)
        self.module = self.new_generation("party_dance")
        after = self.run_dance()
        elapsed = time.monotonic() - wall
        self.assertAlmostEqual(after["clockSeconds"] - clock, elapsed, delta=.5,
                               msg=f"the act's clock went from {clock:.2f} to {after['clockSeconds']:.2f} s across a reload "
                                   f"that took {elapsed:.2f} s")
        # A volley lasts 4.6 s (Burst::life); one fired less than 4 s ago is
        # still in the air after the reload.
        if time.monotonic() - fired < 4:
            self.assertTrue(after["burstActive"], "the confetti in the air vanished with the reload")
        # The new generation, set to the clock of the old one's last frame,
        # draws the dancers where that frame did.
        self.run_dance(clockSeconds=reference[0])
        again = drawn()
        while not reference[0] <= again[0] < reference[0] + 1:
            again = drawn()
        self.assertEqual(set(again[1]), set(reference[1]), "the new generation drew another cast")
        self.assertLessEqual(moved(reference[1], again[1]), speed * (again[0] - reference[0]) + 2,
                             f"at the act's clock {reference[0]:.3f} s the dancers were elsewhere after the reload")
        self.run_dance(restore=True)

    def test_stage_fleet_follows_the_marks_of_a_replaced_dance(self):
        # The stage acquires the marks registry once (booth/stage/stage.cpp,
        # PartyStage's constructor) and reads it through that pointer. The
        # registry stays when the dance that provides the marks is released,
        # so the next dance publishes its marks where the stage reads them.
        def actors():
            return {a["name"]: a for a in self.stage.run_stage()["sceneDepth"]["actors"]}

        def walkers_on_the_platform():
            scene = actors()
            tram = scene.get("dance.tram.body")
            return tram is not None and all(
                walker in scene and scene[walker]["depth"] < tram["depth"]
                and scene[walker]["bounds"][1] + scene[walker]["bounds"][3] > tram["bounds"][1] + tram["bounds"][3]
                for walker in ("fleet-VIV", "fleet-Navines"))

        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path, act="tram")
        self.stage.eventually(walkers_on_the_platform, "the first dance's marks did not place the walkers")
        self.run_dance(restore=True)
        self.run_dance(stateFile=str(self.stage.state_file), agentSocket=self.beats.path, act="tram")
        self.stage.eventually(walkers_on_the_platform, "the replaced dance's marks did not place the walkers")


# REGISTRY_PROBE reports the cube's party registries in child order, with
# their identities, and the state of the registries of the probe's own
# identity.
REGISTRY_PROBE = r"""#include "agent/agent_abi.h"
#include "cube_widget.h"
#include "commands.h"
#include "formation.h"
#include "demo/scene.h"
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
namespace {
void run(const RuntimeAgentHost* host) {
    using namespace scene;
    using namespace party;
    auto* cube=static_cast<CubeWidget*>(host->find_qobject(host->agent_context,"cubeView"));
    const auto request=QJsonDocument::fromJson(QByteArray(host->request_json(host->invocation_context))).object();
    if(request.contains("front")) {
        // An owner of this identity's scene that submits one front actor.
        const QString name=QStringLiteral("registryProbeFront ")+qtra::joinIdentity<Scene>();
        delete cube->findChild<QObject*>(name,Qt::FindDirectChildrenOnly);
        if(request.value("front").toBool()) {
            auto* owner=new QObject(cube); owner->setObjectName(name);
            Scene::acquire(cube,owner)->addOwner(owner,[](Frame& frame) {
                frame.front("probe.front",[](QPainter& p) { p.fillRect(QRectF(40,40,60,60),QColor(255,200,0)); });
            });
        }
    }
    QJsonArray registries;
    for(QObject* child:cube->children()) {
        const QString name=child->objectName();
        if(name=="sceneDepth"||name=="partyCommands"||name=="partyFormations")
            registries.append(QJsonArray{name,child->property(qtra::sharedIdentityProperty).toString()});
    }
    QJsonObject result{{"registries",registries},
        {"layout",QJsonObject{{"scene",qtra::joinIdentity<Scene>()},{"commands",qtra::joinIdentity<Commands>()},
                              {"formations",qtra::joinIdentity<Formations>()}}}};
    if(auto* scene=qtra::findShared<Scene>(cube))
        result.insert("scene",scene->status());
    if(auto* commands=qtra::findShared<Commands>(cube)) {
        QJsonArray names; for(const auto* command:commands->list()) names.append(command->name);
        QJsonArray settings; for(const auto* setting:commands->settings()) settings.append(setting->key);
        result.insert("commands",QJsonObject{{"names",names},{"settings",settings},{"console",commands->hasConsole()}});
    }
    if(auto* formations=qtra::findShared<Formations>(cube))
        result.insert("formations",QJsonObject{{"active",formations->active()},
            {"walkers",int(formations->current().walkers.size())}});
    host->complete_json(host->invocation_context,QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
}
const RuntimeAgentSnippet descriptor{RUNTIME_AGENT_ABI,sizeof(RuntimeAgentSnippet),"private party registry probe",&run};
}
extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init(){return &descriptor;}
"""


if __name__ == "__main__":
    unittest.main()
