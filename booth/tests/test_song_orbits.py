"""The song orbits draw the queue around the playing song, follow the party
state, come and go through the scene's fade as the state's scene.effect
switches them, and hand their state to the next generation.

Each test runs on the stage suite's private host (booth/tests/test_stage.py: a
private display, freed memory filled with a pattern) with its local HTTP
fixture, which serves the covers. The stage is not run: the orbits read the
state file themselves.
"""

from __future__ import annotations

import json
import math
import sys
import time
import unittest

import test_stage as fixture

sys.path.insert(0, str(fixture.ROOT / "tests"))
from test_module_reload import agentctl  # noqa: E402

ORBITS = fixture.BUILD / "agent_snippet_song_orbits.so"
NAME = "songs ahead orbiting the playing song"
# The orbits' bit in scene.effect, and the sphere's, from the scene's effects.
EFFECTS = [effect["action"] for effect in
           json.loads((fixture.ROOT / "booth/plugins/scene-effects.json").read_text(encoding="utf-8"))["effects"]]
ORBITS_BIT, SPHERE_BIT = 1 << EFFECTS.index("actionSongOrbits"), 1 << EFFECTS.index("actionOrbitSphere")
# Each song's cover has a colour of its own.
COVERS = {"now": (40, 200, 90), "first": (220, 60, 60), "second": (60, 90, 230), "third": (230, 200, 40),
          "request": (200, 60, 220), "uncertain": (90, 220, 220)}


@unittest.skipUnless(fixture.can_draw(), "a private display is required")
class SongOrbits(unittest.TestCase):
    def setUp(self) -> None:
        self.assertTrue(ORBITS.exists(), f"build the song orbits first: {ORBITS}")
        self.stage = fixture.PartyStage()
        self.addCleanup(self.stage.doCleanups)
        self.stage.setUp()
        # The stage is not run in these tests, so its end-of-test check of
        # the controller does not apply.
        self.stage.check_controller = False
        self.client = self.stage.client
        base = f"http://127.0.0.1:{self.stage.server.server_port}"
        for name, rgb in COVERS.items():
            self.stage.server.covers[f"/cover/{name}.png"] = fixture.cover_png(rgb)
        now = int(time.time() * 1000)
        self.stage.state["nowPlaying"].update(uid="now-uid", uri="spotify:track:now", artUrl=f"{base}/cover/now.png",
                                              durationMs=240000, progressMs=60000, observedAt=now, clockValid=True,
                                              playing=True, paused=False)
        self.stage.state["spotify"] = {"connected": True, "observedAt": now}
        self.stage.state["queue"] = [
            {"uid": "first-uid", "uri": "spotify:track:first", "title": "Life Ain't A Game", "durationMs": 212000,
             "artUrl": f"{base}/cover/first.png", "status": "queued"},
            {"uid": "second-uid", "uri": "spotify:track:second", "title": "Stop the Rock", "durationMs": 212000,
             "artUrl": f"{base}/cover/second.png", "status": "queued"},
            {"uid": "third-uid", "uri": "spotify:track:third", "title": "Get Low", "durationMs": 334000,
             "artUrl": f"{base}/cover/third.png", "status": "queued"},
            {"id": "request-id", "uri": "spotify:track:request", "title": "Neki Dječaci", "durationMs": 276731,
             "artUrl": f"{base}/cover/request.png", "status": "pending", "requestedBy": "Gost",
             "dedication": "za Juraja od Lobela"},
            {"id": "uncertain-id", "uri": "spotify:track:uncertain", "title": "Gangsters", "durationMs": 170546,
             "artUrl": f"{base}/cover/uncertain.png", "status": "uncertain", "requestedBy": "DJ"},
        ]
        self.stage.write_state()
        self.stage.keep_spotify_observed()
        self.module = str(self.client.request("snippet.load", {"path": str(ORBITS)})["moduleId"])

    def finished(self, module: str | None = None, **request) -> dict:
        started = self.client.request("snippet.run", {"moduleId": module or self.module, "request": request})
        self.assertEqual(started["executor"], "render")
        return self.client.wait_for_operation(started["operationId"], timeout=fixture.STALL_SECONDS)["data"]

    def run_orbits(self, module: str | None = None, **request) -> dict:
        finished = self.finished(module, **request)
        self.assertEqual(finished["outcome"], "completed", finished)
        return finished["result"]

    def status(self, module: str | None = None) -> dict:
        return self.run_orbits(module, status=True)

    def up(self) -> dict:
        """Run the module for the first time with the orbits' bit set in the
        party state, and wait until the system is drawn with every cover."""
        self.effect(ORBITS_BIT)
        result = self.run_orbits(stateFile=str(self.stage.state_file))
        # The first generation reads the state in its run and fades the
        # system in.
        self.assertTrue(result["installed"] and result["on"] and result["menuToggle"], result)
        self.assertEqual(result["effectBit"], ORBITS_BIT)
        self.assertLess(result["shown"], 1, "the first generation showed the system without its fade")

        def drawn():
            status = self.status()
            return (status["shown"] == 1 and status["menuChecked"] and status["covers"]["held"] == len(COVERS)
                    and len(status["planets"]) == 3 and len(status["comets"]) == 2
                    and all(p["coverShown"] == 1 for p in status["planets"]))
        self.stage.eventually(drawn, "the orbits did not come up with every cover")
        return self.status()

    def write(self) -> None:
        self.stage.state["revision"] += 1
        self.stage.write_state()

    def effect(self, bits: int) -> None:
        """Set the party state's scene effects, as the service does for
        /efekt."""
        self.stage.state["scene"]["effect"] = bits
        self.write()

    def test_the_queue_orbits_the_playing_song_by_its_waiting_time(self) -> None:
        status = self.up()
        self.assertEqual(status["stateError"], "")
        self.assertEqual(status["sun"]["key"], "now-uid")
        self.assertTrue(status["sun"]["playing"] and status["sun"]["clockValid"], status["sun"])
        planets = status["planets"]
        self.assertEqual([p["key"] for p in planets], ["first-uid", "second-uid", "third-uid"])
        # A planet waits for the rest of the playing song and every song
        # before it in the queue.
        remaining = 240000 - status["sun"]["positionMs"]
        self.assertAlmostEqual(planets[0]["startsInMs"], remaining, delta=2000)
        self.assertAlmostEqual(planets[1]["startsInMs"] - planets[0]["startsInMs"], 212000, delta=1)
        self.assertAlmostEqual(planets[2]["startsInMs"] - planets[1]["startsInMs"], 212000, delta=1)
        # Sooner is nearer the sun, and nearer goes round faster, by Kepler's
        # third law.
        radii = [p["radius"] for p in planets]
        self.assertEqual(radii, sorted(radii))
        self.assertGreater(radii[0], status["shape"]["sunRadius"])
        for planet in planets:
            if planet["periodSeconds"] > 3:
                self.assertAlmostEqual(planet["periodSeconds"] / planet["radius"] ** 1.5, status["shape"]["periodAtUnit"], places=3)
        self.assertEqual([r["minutes"] for r in status["rings"]], sorted(r["minutes"] for r in status["rings"]))
        # The requests not yet in the queue are comets; the guest's carries a
        # tag with the dedication.
        comets = {c["key"]: c for c in status["comets"]}
        self.assertEqual(set(comets), {"request-id", "uncertain-id"})
        self.assertTrue(comets["request-id"]["guest"] and comets["request-id"]["labeled"])
        self.assertEqual(comets["request-id"]["dedication"], "za Juraja od Lobela")
        self.assertFalse(comets["uncertain-id"]["guest"] or comets["uncertain-id"]["labeled"])

        def tagged():
            actors = self.status()["actors"]
            return {"songOrbits.tag.first-uid", "songOrbits.tag.request-id", "songOrbits.ring.5"} <= set(actors) \
                and "songOrbits.tag.uncertain-id" not in actors
        self.stage.eventually(tagged, "the tags and the rings' labels are not in the scene")
        self.stage.rise(self.status, "frames", 10, "the orbits stopped drawing")
        # The sun is drawn with its green cover at its place on the screen,
        # and is gone once the system has left. The cube is drawn as a
        # wireframe, as the party's audio styles hide it, so its faces do not
        # cover the sun.
        self.client.request("object.set", {"objectName": "cubeView", "property": "wireframe", "value": True})
        sun = self.status()["sun"]["screen"]
        self.assertGreater(self.green_share(self.capture("orbits-on.png"), sun), .8)
        self.effect(0)
        self.stage.eventually(lambda: self.status()["shown"] == 0, "the system did not leave")
        self.assertLess(self.green_share(self.capture("orbits-off.png"), sun), .2)
        # The shaders compiled, and every cover reply was read while open.
        self.stage.log.flush()
        log = (self.stage.folder / "qtra.log").read_text(errors="replace")
        self.assertNotIn("QOpenGLShader", log)
        self.assertNotIn("device not open", log)

    def capture(self, name: str):
        from PIL import Image
        path = self.stage.folder / name
        self.stage.capture_window(path)
        return Image.open(path).convert("RGB")

    @staticmethod
    def green_share(image, centre) -> float:
        """Return the share of the pixels within 6 pixels of `centre` whose
        colour is the green of the playing song's cover."""
        x, y = round(centre[0]), round(centre[1])
        pixels = [image.getpixel((x + dx, y + dy)) for dx in range(-6, 7, 2) for dy in range(-6, 7, 2)]
        return sum(1 for r, g, b in pixels if g > 120 and g > r + 60 and g > b + 60) / len(pixels)

    def test_a_request_taken_into_the_queue_moves_from_its_comet_into_an_orbit(self) -> None:
        self.up()
        request = self.stage.state["queue"][3]
        request.update(status="queued", uid="request-uid")
        self.stage.state["queue"].insert(1, self.stage.state["queue"].pop(3))
        self.write()

        def captured():
            status = self.status()
            planets = {p["key"]: p for p in status["planets"]}
            return "request-uid" in planets and planets["request-uid"]["moveProgress"] == 1 \
                and [c["key"] for c in status["comets"]] == ["uncertain-id"] and planets
        self.stage.eventually(captured, "the request did not move into its orbit")
        planets = {p["key"]: p for p in self.status()["planets"]}
        self.assertEqual(planets["request-uid"]["arrived"], "comet")
        self.assertEqual([p["key"] for p in self.status()["planets"]], ["first-uid", "request-uid", "second-uid", "third-uid"])
        self.assertAlmostEqual(planets["second-uid"]["startsInMs"] - planets["request-uid"]["startsInMs"], 276731, delta=1)

    def test_the_next_song_falls_into_the_sun(self) -> None:
        self.up()
        first = self.stage.state["queue"].pop(0)
        self.stage.state["nowPlaying"] = {**first, "playing": True, "paused": False, "clockValid": True,
                                          "progressMs": 0, "observedAt": int(time.time() * 1000)}
        self.write()

        def changed():
            status = self.status()
            return status["sun"]["key"] == "first-uid" and status["absorbed"] == "first-uid" \
                and [p["key"] for p in status["planets"]] == ["second-uid", "third-uid"]
        self.stage.eventually(changed, "the first planet did not fall into the sun")
        status = self.status()
        self.assertEqual(status["sun"]["cover"], first["artUrl"])
        self.assertAlmostEqual(status["planets"][0]["startsInMs"], 212000 - status["sun"]["positionMs"], delta=2000)

    def test_the_party_states_effect_switches_the_system_and_the_menu_shows_it(self) -> None:
        self.up()
        # Another effect without the orbits' bit: the system fades out, and
        # the module goes on reading the state and the covers, so they are
        # ready when it comes on again.
        self.effect(SPHERE_BIT)
        self.stage.eventually(lambda: not self.status()["on"] and self.status()["shown"] == 0 and not self.status()["menuChecked"],
                              "the system did not leave after its fade")
        off = self.status()
        self.assertTrue(off["installed"], off)
        self.assertEqual(off["covers"]["held"], len(COVERS), off["covers"])
        self.stage.rise(self.status, "reads", 1, "the module stopped reading the state while the system is off")
        self.assertEqual(self.run_orbits(handover=True).keys(), {"stateFile", "phases"},
                         "the handover holds whether the system is on, which the party state holds")
        # Without the stage, an activation of the menu entry does not change
        # the party state, and the entry shows the state again.
        self.client.request("action.trigger", {"objectName": "actionSongOrbits"})
        self.stage.eventually(lambda: not self.status()["menuChecked"], "the menu entry did not show the state again")
        self.assertFalse(self.status()["on"])
        # The run requests that switched the system before are refused.
        for request in ({"toggle": True}, {"restore": True}, {"remove": True}):
            refused = self.finished(**request)
            self.assertEqual(refused["outcome"], "failed", refused)
            self.assertIn("scene.effect", json.dumps(refused))
        self.assertFalse(self.status()["on"])
        # The orbits' bit with another effect's: the system comes back.
        self.effect(SPHERE_BIT | ORBITS_BIT)
        self.stage.eventually(lambda: self.status()["shown"] == 1 and self.status()["menuChecked"],
                              "the party state did not switch the system on")
        self.assertEqual(self.status()["stateFile"], str(self.stage.state_file))

    def test_a_reload_hands_the_orbits_over(self) -> None:
        self.up()
        before = self.status()
        handed = self.run_orbits(handover=True)["phases"]
        self.assertEqual(len(handed), 5)
        handed_at = time.monotonic()
        socket = self.stage.folder / "agent.sock"
        code, report = agentctl(self.stage.environment, socket, "reload", str(ORBITS))
        self.assertEqual(code, 0, report)
        self.assertEqual(report["executor"], {"executor": "render", "source": "descriptor"})
        new = str(report["loaded"]["moduleId"])
        self.assertNotEqual(new, self.module)
        self.assertEqual(self.client.request("stash.get", {"key": NAME + "/installed"})["moduleId"], new)
        after = self.status(new)
        # A system that is on comes up shown at once in a generation that takes
        # over, with the same file and every body where the previous generation
        # left it.
        self.assertTrue(after["installed"] and after["on"], after)
        self.assertEqual(after["shown"], 1)
        self.stage.eventually(lambda: self.status(new)["menuChecked"], "the new generation did not check its menu entry")
        self.assertEqual(after["stateFile"], before["stateFile"])
        self.stage.eventually(lambda: self.status(new)["phasesTaken"] == 5, "the new generation did not take the phases")
        # The outermost planet goes on from the angle handed over: it has
        # turned at most as far as its speed allows in the time since.
        planet = next(p for p in self.status(new)["planets"] if p["key"] == "third-uid")
        turned = (planet["angle"] - handed["third-uid"]) % (2 * math.pi)
        self.assertLessEqual(turned, 2 * math.pi / planet["periodSeconds"] * (time.monotonic() - handed_at) + .05)
        # Off in the party state, and reloaded again: the next generation
        # comes up off, and comes on when the state switches it on.
        self.effect(0)
        self.stage.eventually(lambda: self.status(new)["shown"] == 0, "the system did not leave")
        code, report = agentctl(self.stage.environment, socket, "reload", str(ORBITS))
        self.assertEqual(code, 0, report)
        last_module = str(report["loaded"]["moduleId"])
        last = self.status(last_module)
        self.assertFalse(last["on"] or last["menuChecked"], last)
        self.assertEqual(last["shown"], 0)
        self.assertEqual(last["stateFile"], before["stateFile"])
        self.effect(ORBITS_BIT)
        self.stage.eventually(lambda: self.status(last_module)["shown"] == 1 and self.status(last_module)["menuChecked"],
                              "the reloaded generation did not follow the party state")


if __name__ == "__main__":
    unittest.main()
