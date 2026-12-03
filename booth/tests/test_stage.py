"""The party stage follows atomic state updates and sends real widget requests.

The tests use a private X display, a private qtra process and a local HTTP
fixture, and they do not change a Spotify account, a desktop window or a party
state file.
"""

from __future__ import annotations

import json
import math
import copy
import ctypes
import os
from pathlib import Path
import shutil
import subprocess
import struct
import sys
import tempfile
import threading
import time
import unittest
import zlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlsplit

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
from agentctl import AgentClient, ProtocolError, handed_over
from private_display import OwnDisplay, can_draw, child_environment, host_for_tests

from compile_snippet import build_tree_lock, preset_tree  # noqa: E402
from cpu_weight import run_in_background  # noqa: E402
from file_lock import exclusive  # noqa: E402
# The guest input bounds and the admin token file come from the service's own
# modules, as the service publishes them in its state.
sys.path.insert(0, str(ROOT / "booth" / "service"))
from limits import GUEST_INPUT  # noqa: E402
from state_dir import admin_token_file  # noqa: E402
BUILD = Path(os.environ.get("RUNTIME_AGENT_TEST_BUILD_DIR", preset_tree(ROOT)))
# STAGE_CONTEXT identifies the stage module's compilation, and a fixture built
# against the stage takes that compilation's flags (agentctl compile
# --context). It is the object's path, because other targets compile
# booth/stage/stage.cpp too, such as the drawing-only generation
# test_stage_draw.
STAGE_CONTEXT = "agent_snippet_party_stage.dir/stage/stage.cpp.o"
# ENDPOINT is the controller's endpoint module.
ENDPOINT = BUILD / "agent_snippet_des.so"
WINDOW_CAPTURE = BUILD / "agent_snippet_window_capture.so"
# DRAWING_PROBE reads the answer of qtra::drawingWidget(), the GL state beside
# it and the controller's refusal, and shows or hides the cube's window
# (tests/drawing_probe_module.cpp).
DRAWING_PROBE = BUILD / "test_drawing_probe.so"
# MOBIUS_NAME is the Möbius module's descriptor name and the prefix of its
# handover entry.
MOBIUS_NAME = "rotating translucent Mobius strip around the scene"
# STALL_SECONDS is how long a test waits for a host's own progress, such as
# frames drawn, before it fails. Test hosts draw in software at a low CPU
# priority, so a busy machine slows them down. A test that waits for the
# progress itself, for at most STALL_SECONDS, passes on a slow host and fails
# on a stopped one.
STALL_SECONDS = 30
# OBSERVATION_REFRESH_SECONDS is how often keep_spotify_observed stamps the
# Spotify observation. It leaves an observation at most a fifth of the stage's
# 10 s limit old.
OBSERVATION_REFRESH_SECONDS = 2


def build_fixture(target):
    """Build an optional test target before starting the hosts that load it."""
    with exclusive(build_tree_lock(BUILD)):
        run_in_background(["cmake", "--build", str(BUILD), "--target", target], check=True)


def cover_png(rgb, width=64, height=64):
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xffffffff)
    pixels = (b"\0" + bytes(rgb) * width) * height
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(pixels)) + chunk(b"IEND", b""))


def des_problems(model, deliveries=None):
    """Return the problems of the discrete-event controller as sentences, read
    from the stage's desModel reply; the list is empty when the controller is
    consistent. The controller is consistent when each resource is taken as
    often as parts in jobs hold it, every release went through a part that
    held the resource (strayReleases), every evaluation ran without reaching
    the depth limit (depthLimited), the resources wait for one another without
    a circuit, and the problem list is empty. Given the stage's delivery lane,
    each robot must also have as many parts in its arrive, tell and leave jobs
    as it has places on the lane, and at most one."""
    problems = [f"{key} is {model[key]}" for key in ("strayReleases", "depthLimited") if model[key]]
    if model["circularWaits"]:
        problems.append(f"circular waits {model['circularWaits']}")
    problems += [f"problem: {problem}" for problem in model["problems"]]
    held = {}
    for job in model["jobs"]:
        for part in job["active"] + job["done"]:
            for key in part["holds"]:
                held[key] = held.get(key, 0) + 1
    for resource in model["resources"]:
        taken = resource["capacity"] - resource["idle"]
        if taken != held.get(resource["key"], 0):
            problems.append(f"{resource['key']} is taken {taken} times and held by {held.get(resource['key'], 0)} parts")
    if deliveries is not None:
        parts = {job["key"]: len(job["active"]) + len(job["done"]) for job in model["jobs"]}
        lane = [delivery["kind"] for delivery in deliveries]
        for name in (resource["key"].split(".", 1)[1] for resource in model["resources"] if resource["key"].startswith("robot.")):
            jobs = sum(parts.get(f"{step}.{name}", 0) for step in ("arrive", "tell", "leave"))
            if lane.count(name) != jobs or jobs > 1:
                problems.append(f"{name} is on the lane {lane.count(name)} times with {jobs} parts in its jobs")
    return problems


class Service(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def reply(self, value, status=200):
        body = json.dumps(value).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        try:
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def do_GET(self):
        url = urlsplit(self.path)
        if url.path == "/api/admin/lyrics":
            query = parse_qs(url.query, keep_blank_values=True)
            record = {"query": query, "authorization": self.headers.get("Authorization"),
                      "operator": self.headers.get("X-DJ-Operator")}
            self.server.lyrics_requests.append(record)
            if record["authorization"] != "Bearer private-fixture-token":
                return self.reply({"error": "Private fixture authentication failed"}, 401)
            uid = query.get("expectedCurrentUid", [""])[0]
            target = {"uid": uid, "uri": query.get("expectedUri", [""])[0],
                      "deviceId": query.get("expectedDeviceId", [""])[0]}
            payload = {"requestId": query.get("requestId", [""])[0], "target": target,
                       **copy.deepcopy(self.server.lyrics_results.get(uid, {
                           "availability": "unavailable", "timing": "none", "provider": None, "lines": []}))}
            if uid in self.server.lyrics_mutators:
                self.server.lyrics_mutators[uid](payload)
            status = self.server.lyrics_statuses.get(uid, 200)
            gate = self.server.lyrics_gates.get(uid)
            if gate:
                gate.wait(10)
            return self.reply(payload, status)
        if url.path == "/api/state":
            self.server.state_reads += 1
            state = copy.deepcopy(self.server.state_snapshot)
            if self.server.state_reply_gate:
                self.server.state_reply_gate.wait(10)
            return self.reply(state)
        if url.path.startswith("/cover/"):
            self.server.cover_requests.append((url.path, self.headers.get("Authorization")))
            if url.path == "/cover/slow.png" and self.server.cover_reply_gate:
                self.server.cover_reply_gate.wait(10)
            body = self.server.covers.get(url.path, cover_png((80, 160, 200)))
            self.send_response(200); self.send_header("Content-Type", "image/png")
            self.send_header("Content-Length", str(len(body))); self.end_headers()
            try:
                self.wfile.write(body)
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if url.path == "/api/search/describe":
            identifier = parse_qs(url.query)["id"][0]
            self.server.description_polls.append(identifier)
            result = dict(self.server.descriptions[identifier])
            if self.server.description_reply_gate:
                self.server.description_reply_gate.wait(10)
            return self.reply({"search": result})
        if url.path == "/api/search":
            values = parse_qs(url.query); query = values["q"][0]
            identifier = values.get("searchId", [""])[0]
            self.server.search_attempts.append((query, identifier))
            self.server.searches.append(query)
            if query in self.server.search_gates:
                self.server.search_gates[query].wait(10)
            if identifier in self.server.search_cancelled:
                return self.reply({"tracks": [], "cancelled": True, "searchId": identifier})
            self.server.search_admitted.append((query, identifier))
            def search_reply(value):
                return self.reply({"searchId": self.server.search_reply_ids.get(query, identifier), "cancelled": False, **value})
            if query in self.server.search_tracks:
                return search_reply({"tracks": copy.deepcopy(self.server.search_tracks[query])})
            if query == "http failure":
                self.send_error(503, "Private catalogue outage")
                return
            if query == "offline":
                return search_reply({"error": "Search unavailable"})
            if query == "slow":
                time.sleep(.7)
            title = "Robot karaoke" if query == "robot" else f"Song {query}"
            if query == "long":
                title = "A very long song title " * 25
            return search_reply({"tracks": [{"id": "test", "uri": "spotify:track:test",
                                           "title": title, "artist": "LARICS house band",
                                           "album": "After hours", "durationMs": 180000}]})
        if url.path == "/api/chat":
            after = int(parse_qs(url.query).get("after", [0])[0])
            self.server.chat_requests += 1
            if getattr(self.server, "chat_error", ""):
                return self.reply({"error": self.server.chat_error}, 503)
            data = copy.deepcopy({"messages": [m for m in self.server.messages if m["id"] > after and m["id"] not in self.server.withdrawn_ids],
                               "withdrawnMessageIds": self.server.withdrawn_ids,
                               "dj": {"status": "listening", "lastSeen": int(time.time() * 1000),
                                      "llm": self.server.llm, "messageWork": self.server.message_work}})
            if self.server.chat_reply_gate:
                self.server.chat_reply_gate.wait(10)
            self.reply(data); self.server.chat_last_llm_reply = data["dj"]["llm"]; self.server.chat_finished += 1
            return
        self.send_error(404)

    def do_POST(self):
        data = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        if self.path == "/api/search/cancel":
            self.server.search_cancels.append(data)
            self.server.search_cancelled.add(data["searchId"])
            if self.server.search_cancel_reply_gate:
                self.server.search_cancel_reply_gate.wait(10)
            return self.reply({"searchId": data["searchId"], "cancelRequested": True})
        if self.path == "/api/admin/skip":
            self.server.skip_requests.append(data)
            self.server.skip_operators.append(self.headers.get("X-DJ-Operator"))
            if self.headers.get("Authorization") != "Bearer private-fixture-token":
                return self.reply({"error": "Private fixture authentication failed", "dispatched": False})
            state = copy.deepcopy(self.server.state_snapshot)
            now, actual = state["nowPlaying"], state["playbackState"]
            stamp = int(time.time() * 1000)
            if data.get("expectedCurrentUid") != now.get("uid") or data.get("expectedDeviceId") != actual.get("device", {}).get("id"):
                return self.reply({"error": "Observed target changed", "dispatched": False})
            before = {"currentUid": now["uid"], "uri": now.get("uri"), "deviceId": actual["device"]["id"],
                      "positionMs": now["progressMs"], "observedAt": stamp, "clockValid": True, "buffering": False}
            # Model the service's next normal observation after a rejected
            # command: the stage's guard requires an observation newer than the
            # attempt before it opens the control again.
            state["spotify"]["observedAt"] = stamp; now["observedAt"] = stamp
            self.server.state_snapshot = state
            direction = data["direction"]
            outcome = "restarted" if direction == "previous" and now["progressMs"] >= 3000 else direction
            error = self.server.skip_error
            if not error or error.get("dispatched") is True:
                self.server.skip_commands.append(direction)
                if outcome != "restarted":
                    now.update(uid=f"fixture-{direction}-{len(self.server.skip_commands)}", uri=f"spotify:track:{direction}-{len(self.server.skip_commands)}",
                               title=f"Original {direction} recording")
                now.update(progressMs=0, observedAt=stamp, clockValid=True, buffering=False)
                state["revision"] += 1; state["spotify"]["observedAt"] = stamp
                self.server.state_snapshot = state
            result = {"ok": True, "action": "skip", "direction": direction, "changed": True, "outcome": outcome,
                      "fromUid": before["currentUid"], "toUid": now["uid"], "device": actual["device"], "before": before,
                      "dispatchedAt": stamp, "status": {"nowPlaying": now, "playbackState": actual, "observedAt": stamp}}
            if self.server.skip_reply_mutator:
                self.server.skip_reply_mutator(result)
            if self.server.skip_reply_gate:
                self.server.skip_reply_gate.wait(10)
            return self.reply(error if error else result)
        if self.path == "/api/admin/karaoke" and data.get("command") == "stage":
            # Record the stage's report of its karaoke panel and answer as the
            # service does.
            self.server.karaoke_reports.append(data)
            if self.headers.get("Authorization") != "Bearer private-fixture-token":
                return self.reply({"error": "DJ access required."}, 401)
            return self.reply({"externalKaraoke": {}})
        if self.path == "/api/admin/playback":
            self.server.playback_requests.append(data)
            self.server.playback_operators.append(self.headers.get("X-DJ-Operator"))
            if self.headers.get("Authorization") != "Bearer private-fixture-token":
                return self.reply({"error": "Private fixture authentication failed", "dispatched": False})
            state = copy.deepcopy(self.server.state_snapshot)
            now, actual = state["nowPlaying"], state["playbackState"]
            stamp = int(time.time() * 1000)
            state["spotify"]["observedAt"] = stamp; now["observedAt"] = stamp
            self.server.state_snapshot = state
            if data.get("expectedCurrentUid") != now.get("uid") or data.get("expectedDeviceId") != actual.get("device", {}).get("id"):
                return self.reply({"error": "Observed target changed", "dispatched": False})
            error = self.server.playback_error
            if not error or error.get("dispatched") is True:
                now.update(paused=data["paused"], playing=not data["paused"]); actual["paused"] = data["paused"]
                self.server.playback_commands.append(data["paused"])
                self.server.state_snapshot = state
            if self.server.playback_reply_gate:
                self.server.playback_reply_gate.wait(10)
            if error:
                return self.reply(error)
            observed = {"nowPlaying": now, "playbackState": actual, "observedAt": stamp, "queue": state.get("queue", [])}
            return self.reply({"ok": True, "action": "setPaused", "paused": data["paused"], "changed": True,
                               "device": actual["device"], "status": observed})
        if self.path in ("/api/admin/cue", "/api/admin/speak", "/api/admin/scene", "/api/admin/configure", "/api/admin/book"):
            # Answer the Magic box's service actions as the party service does.
            action = self.path.rsplit("/", 1)[-1]
            self.server.admin_actions.append({"action": action, "body": data, "operator": self.headers.get("X-DJ-Operator")})
            if self.headers.get("Authorization") != "Bearer private-fixture-token":
                return self.reply({"error": "DJ access required."}, 401)
            if action == "speak":
                if self.server.speak_reply_gate:
                    self.server.speak_reply_gate.wait(10)
                return self.reply({"queued": False, "error": "Croatian speech is unavailable; the text stays on screen."})
            if action == "configure":
                # The service answers with its switches as they are now set.
                return self.reply({"speech": {"available": True, "enabled": bool(data.get("speechEnabled", False))},
                                   **{key: data[key] for key in ("autoJokes", "bookEnabled") if key in data}})
            if action == "book":
                return self.reply({"bookMoment": {"title": "Fixture photo"}})
            if action == "scene":
                if self.server.scene_reply_gate:
                    self.server.scene_reply_gate.wait(10)
                return self.reply({"scene": data})
            return self.reply({"queued": True})
        if self.path == "/api/search/describe":
            self.server.description_posts.append(data)
            identifier = data["requestId"]
            result = self.server.descriptions.setdefault(identifier, {"id": identifier, "text": data["text"],
                "status": "pending", "tracks": [], "note": ""})
            return self.reply({"search": result})
        if self.path == "/api/message/recall":
            self.server.recall_attempts.append(data)
            if self.server.reject_recalls:
                self.server.reject_recalls -= 1
                return self.reply({"error": "Recall interrupted; try again"})
            identifier = data["messageId"]
            if identifier in self.server.recalled:
                return self.reply({"recalled": self.server.recalled[identifier]})
            own = [m for m in self.server.messages if m.get("guestId") == data["guestId"] and m["id"] not in self.server.withdrawn_ids]
            if not own or own[-1]["id"] != identifier:
                return self.reply({"error": "Only your latest message can be recalled."})
            message = own[-1]
            if message.get("acceptedAt") or str(identifier) in self.server.message_work:
                return self.reply({"error": "The DJ has already accepted this message."})
            result = {"id": identifier, "text": message["text"], "requestId": message["requestId"]}
            self.server.recalled[identifier] = result
            self.server.withdrawn_ids.append(identifier)
            if self.server.lose_recall_replies:
                self.server.lose_recall_replies -= 1
                return self.reply({"error": "Recall reply lost; try again"})
            if self.server.recall_reply_gate:
                self.server.recall_reply_gate.wait(10)
            return self.reply({"recalled": result})
        if self.path == "/api/request":
            self.server.request_attempts.append(data)
            if self.server.reject_requests:
                self.server.reject_requests -= 1
                return self.reply({"error": "Request interrupted; try again"})
            self.server.requests.append(data)
            return self.reply({"status": "queued"})
        if self.path == "/api/message":
            self.server.message_attempts.append(data)
            if self.server.reject_messages:
                self.server.reject_messages -= 1
                return self.reply({"error": "Message interrupted; try again"})
            self.server.posts.append(data)
            message = {"id": len(self.server.messages) + 1, "role": "user",
                       "name": data["name"], "text": data["text"], "createdAt": int(time.time() * 1000),
                       "guestId": data["guestId"], "requestId": data["requestId"], "status": "delivered", "acceptedAt": None}
            self.server.messages.append(message)
            if self.server.message_reply_gate:
                self.server.message_reply_gate.wait(10)
            return self.reply({"message": message})
        self.send_error(404)


@unittest.skipUnless(can_draw(), "a private display is required")
class PartyStage(unittest.TestCase):
    def setUp(self, audio_stub=False, poison_freed=True):
        for path in (BUILD / "qt_runtime_cube", BUILD / "agent_snippet_party_stage.so",
                     BUILD / "agent_snippet_orbit_sphere.so", BUILD / "agent_snippet_mobius_ring.so"):
            self.assertTrue(path.exists(), f"build the party stage first: {path}")
        self.directory = tempfile.TemporaryDirectory(prefix="qtra-party-")
        self.addCleanup(self.directory.cleanup)
        self.folder = Path(self.directory.name)
        # state_lock serializes writes of the state file, which come from the
        # test and from keep_spotify_observed. observing is set by
        # keep_spotify_observed.
        self.state_lock = threading.Lock()
        self.observing = False
        # Match the laptop's physical screen: pointer tests must not target an
        # enlarged qtra window outside a smaller Xvfb viewport.
        self.display = OwnDisplay(screen="2560x1600x24")
        self.assertIsNotNone(self.display.start())
        self.addCleanup(self.display.stop)
        self.assertIsNotNone(self.display.server)
        self.assertIsNone(self.display.server.poll())
        environment = child_environment(self.display, poison_freed=poison_freed)
        self.assertEqual(environment["DISPLAY"], self.display.number)
        self.assertEqual(environment["QT_QPA_PLATFORM"], "xcb")
        self.assertNotIn("WAYLAND_DISPLAY", environment)
        environment["XDG_CONFIG_HOME"] = str(self.folder / "config")
        if audio_stub:
            # Only this qtra child process sees the fake Pulse symbols
            # (LD_PRELOAD). The stub rejects every device except its private
            # token and does not connect to a server, and PULSE_SERVER points at
            # a socket that does not exist, with a private client config, so a
            # call that bypasses the stub does not reach a real server either.
            self.audio_device = "qtra-depth-fixture-" + self.folder.name
            pulse = self.folder / "pulse_stub.c"
            pulse.write_text(r"""#include <pulse/simple.h>
#include <pulse/error.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
struct pa_simple { uint64_t frame; };
pa_simple *pa_simple_new(const char *server,const char *name,pa_stream_direction_t direction,
 const char *device,const char *stream,const pa_sample_spec *spec,const pa_channel_map *map,
 const pa_buffer_attr *attr,int *error) {
 const char *expected=getenv("QTRA_PRIVATE_AUDIO_DEVICE");
 if(!expected || !device || strcmp(device,expected) || direction!=PA_STREAM_RECORD || !spec
    || spec->format!=PA_SAMPLE_FLOAT32NE || spec->channels!=2 || spec->rate!=48000) {
  if(error)*error=PA_ERR_INVALID; return NULL;
 }
 return calloc(1,sizeof(struct pa_simple));
}
int pa_simple_read(pa_simple *stream,void *data,size_t bytes,int *error) {
 if(!stream || bytes==0 || bytes>65536 || bytes%(2*sizeof(float))) {
  if(error)*error=PA_ERR_INVALID; return -1;
 }
 size_t frames=bytes/(2*sizeof(float)); float *samples=data;
 for(size_t n=0;n<frames;++n) {
  double t=(double)stream->frame++/48000.;
  float value=.28f*sin(2.*3.141592653589793*120.*t)+.10f*sin(2.*3.141592653589793*2400.*t);
  samples[2*n]=samples[2*n+1]=value;
 }
 struct timespec delay={0,(long)(frames*1000000000ULL/48000)};
 nanosleep(&delay,NULL); return 0;
}
void pa_simple_free(pa_simple *stream) { free(stream); }
""")
            library = self.folder / "pulse_stub.so"
            compiled = subprocess.run(["cc", "-shared", "-fPIC", "-O2", str(pulse), "-o", str(library), "-lm"],
                                      capture_output=True, text=True)
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            config = self.folder / "pulse-client.conf"
            config.write_text("autospawn = no\n")
            environment.update(LD_PRELOAD=str(library), QTRA_PRIVATE_AUDIO_DEVICE=self.audio_device,
                               PULSE_SERVER="unix:" + str(self.folder / "no-pulse-server"),
                               PULSE_CLIENTCONFIG=str(config))

        self.environment = environment
        self.log = (self.folder / "qtra.log").open("w+")
        self.addCleanup(self.log.close)
        self.process = subprocess.Popen([str(host_for_tests(BUILD / "qt_runtime_cube")), "--agent-socket", str(self.folder / "agent.sock")],
                                        env=environment, stdout=self.log, stderr=self.log)
        self.addCleanup(self.stop)
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            self.assertIsNone(self.process.poll(), "qtra exited during startup")
            self.client = AgentClient(str(self.folder / "agent.sock"), timeout=STALL_SECONDS)
            try:
                self.client.connect()
                break
            except OSError:
                self.client.close()
                time.sleep(.05)
        else:
            self.fail("qtra socket did not appear")
        self.addCleanup(self.client.close)
        self.geometry_modules = {}
        for name in ("orbit_sphere", "mobius_ring"):
            module = self.client.request("snippet.load", {"path": str(BUILD / f"agent_snippet_{name}.so")})["moduleId"]
            self.geometry_modules[name] = module
            operation = self.client.request("snippet.run", {"moduleId": module, "executor": "render", "request": {"restore": True}})
            finished = self.client.wait_for_operation(operation["operationId"], timeout=STALL_SECONDS)["data"]
            self.assertEqual(finished["outcome"], "completed", finished)
        self.server = ThreadingHTTPServer(("127.0.0.1", 0), Service)
        self.assertNotEqual(self.server.server_port, 8787, "the fixture must not use the party service port")
        self.assertEqual(self.client.request("hello", {})["pid"], self.process.pid)
        self.server.searches, self.server.requests, self.server.posts = [], [], []
        self.server.search_tracks = {}; self.server.llm = {}
        self.server.search_attempts, self.server.search_admitted, self.server.search_cancels = [], [], []
        self.server.search_gates, self.server.search_cancelled, self.server.search_reply_ids = {}, set(), {}
        self.server.search_cancel_reply_gate = None
        self.server.chat_requests = self.server.chat_finished = 0
        self.server.chat_reply_gate = None
        self.server.chat_error = ""
        self.server.request_attempts, self.server.message_attempts = [], []
        self.server.reject_requests = self.server.reject_messages = 0
        self.server.message_reply_gate = None
        self.server.message_work = {}
        self.server.lyrics_requests = []
        self.server.admin_actions = []
        self.server.speak_reply_gate = self.server.scene_reply_gate = None
        self.server.lyrics_results, self.server.lyrics_gates, self.server.lyrics_statuses, self.server.lyrics_mutators = {}, {}, {}, {}
        self.server.state_reads = 0
        self.server.state_snapshot = {}
        self.server.cover_requests, self.server.playback_requests, self.server.playback_commands, self.server.playback_operators = [], [], [], []
        self.server.karaoke_reports = []
        self.server.covers = {}
        self.server.cover_reply_gate = self.server.playback_reply_gate = None
        self.server.state_reply_gate = None
        self.server.playback_error = None
        self.server.skip_requests, self.server.skip_commands, self.server.skip_operators = [], [], []
        self.server.skip_error = self.server.skip_reply_mutator = self.server.skip_reply_gate = None
        self.server.withdrawn_ids, self.server.recall_attempts, self.server.description_posts, self.server.description_polls = [], [], [], []
        self.server.recalled, self.server.descriptions = {}, {}
        self.server.reject_recalls = self.server.lose_recall_replies = 0
        self.server.recall_reply_gate = self.server.description_reply_gate = None
        self.server.messages = [{"id": 1, "role": "assistant", "name": "DJ",
                                 "text": "Welcome to the lab. What should play next?", "createdAt": int(time.time() * 1000)}]
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()
        self.addCleanup(self.stop_server)
        self.module = self.client.request("snippet.load", {"path": str(BUILD / "agent_snippet_party_stage.so")})["moduleId"]
        self.state = {"revision": 1, "autoJokes": False,
                      "adminTokenFile": str(admin_token_file(self.folder)),
                      "limits": {"guestInput": copy.deepcopy(GUEST_INPUT)},
                      "requestLocalUrl": f"http://127.0.0.1:{self.server.server_port}",
                      "nowPlaying": {"title": "Atomic Song", "artist": "LARICS house band", "playing": True,
                                     "durationMs": 180000, "progressMs": 30000, "observedAt": int(time.time() * 1000)},
                      "scene": {"mode": "robots", "energy": .7}, "mood": {"label": "Dobra frekvencija"}}
        self.state_file = self.folder / "state.json"
        self.write_state()
        # Every test that ran the stage ends with the controller consistent.
        # The dance suite turns this off and runs the check from its own
        # cleanup, because this instance's cleanup failures are not reported there.
        self.check_controller = True
        self.addCleanup(self.check_controller_after_test)

    def check_controller_after_test(self):
        if not self.check_controller or self.process.poll() is not None:
            return
        # When the test has released the stage, a run request would make a new
        # stage, so the check is skipped.
        if "partyStage" not in {item.get("objectName") for item in self.client.request("object.list", {})}:
            return
        self.assert_des_consistent("at the end of the test")

    def des_model(self):
        return self.run_stage(desModel=True)["desModel"]

    def assert_des_consistent(self, where=""):
        status = self.run_stage(desModel=True)
        problems = des_problems(status["desModel"], status["deliveries"])
        self.assertEqual(problems, [], f"controller {where}: {json.dumps(status['des'], ensure_ascii=False)}")
        return status

    def fired(self):
        """Return how often each of the controller's rules has fired."""
        return {rule["key"]: rule["fired"] for rule in self.des_model()["rules"]}

    def stop(self):
        if self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(5)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait(5)

    def stop_server(self):
        self.server.shutdown()
        self.server.server_close()
        self.thread.join(3)

    def write_state(self):
        """Write self.state to the state file and serve it as the service's
        state. While keep_spotify_observed runs, a connected Spotify's
        observation is stamped with the current time first."""
        with self.state_lock:
            spotify = self.state.get("spotify")
            if self.observing and isinstance(spotify, dict) and spotify.get("connected"):
                spotify["observedAt"] = int(time.time() * 1000)
            self.publish_state(copy.deepcopy(self.state))

    def publish_state(self, state):
        # Callers hold state_lock.
        self.server.state_snapshot = state
        staged = self.state_file.with_suffix(".new")
        staged.write_text(json.dumps(state))
        staged.replace(self.state_file)

    def keep_spotify_observed(self):
        """Stamp a connected Spotify's observation with the current time
        every OBSERVATION_REFRESH_SECONDS and publish the state again, as the
        service does while Spotify answers, until the test ends. The stage
        takes an observation older than 10 s as stale (TrackClock::holdsMs)
        and then disables the playback controls. A test that holds a connected
        Spotify across steps that a busy machine slows down, such as a module
        reload, keeps the observation fresh with this. A test of a stale
        observation does not call it. The refresh publishes the state last
        written by the test, so it never publishes a change the test is still
        making."""
        stop = threading.Event()

        def refresh():
            while not stop.wait(OBSERVATION_REFRESH_SECONDS):
                with self.state_lock:
                    state = copy.deepcopy(self.server.state_snapshot)
                    spotify = state.get("spotify") if isinstance(state, dict) else None
                    if isinstance(spotify, dict) and spotify.get("connected"):
                        spotify["observedAt"] = int(time.time() * 1000)
                        self.publish_state(state)

        self.observing = True
        thread = threading.Thread(target=refresh, daemon=True)
        thread.start()
        self.addCleanup(thread.join, 5)
        self.addCleanup(stop.set)

    def run_stage(self, **request):
        # The explicit private URL must reach the constructor before the
        # stage's first fetch on becoming visible, also when this test
        # supplies an invalid state.
        request.setdefault("requestBaseUrl", getattr(self, "request_base_url", f"http://127.0.0.1:{self.server.server_port}"))
        started = self.client.request("snippet.run", {"moduleId": self.module, "executor": "gui", "request": request})
        finished = self.client.wait_for_operation(started["operationId"], timeout=STALL_SECONDS)["data"]
        self.assertEqual(finished["outcome"], "completed", finished)
        return finished["result"]

    def eventually(self, check, message, seconds=STALL_SECONDS):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            if check():
                return
            time.sleep(.08)
        self.fail(message)

    def rise(self, read, key, more_than, message, seconds=STALL_SECONDS):
        """Wait until read()[key] grows by more than `more_than` between two
        consecutive reads, and return those two readings. The pause between
        reads starts at a quarter of a second and doubles up to 4 s, so a host
        that draws slowly is given longer pauses instead of failing. A counter
        that a read advances by one at most, such as a frame count that a
        status call repaints, still has to grow by itself between the reads.
        Fail when the counter has not grown that much for `seconds`."""
        previous, pause, deadline = read(), .25, time.monotonic() + seconds
        while time.monotonic() < deadline:
            time.sleep(pause)
            current = read()
            if current[key] - previous[key] > more_than:
                return previous, current
            previous, pause = current, min(pause * 2, 4)
        self.fail(message)

    def set_text(self, object_name, value):
        prop = "plainText" if object_name == "partyMessage" else "text"
        self.client.request("object.set", {"objectName": object_name, "property": prop, "value": value})

    def composer_text(self):
        return self.client.request("object.get", {"objectName": "partyMessage", "property": "plainText"})

    def editor_draft(self):
        draft = self.run_stage(getComposerDraft=True)["composerDraft"]
        return {key: draft[key] for key in ("text", "cursor", "anchor", "query", "queryCursor", "queryAnchor", "selectedTrack")}

    def magic_bounds(self):
        # The generic property bridge does not serialize QRect; use the native
        # panel's explicit measurements of the actual widgets.
        return self.run_stage()["panelBounds"]

    def key(self, combination):
        windows = subprocess.check_output(["xdotool", "search", "--pid", str(self.process.pid), "--name", "LARICS"],
                                          env=self.environment, text=True).splitlines()
        self.assertTrue(windows)
        subprocess.run(["xdotool", "windowfocus", windows[-1]], env=self.environment, check=True)
        self.client.request("object.invoke", {"objectName": "partyMessage", "method": "setFocus"})
        subprocess.run(["xdotool", "key", "--clearmodifiers", combination], env=self.environment, check=True)

    def popup_point(self, y=30):
        """Return a point `y` pixels below the top of the Magic box popup's
        list, at its middle, in the main window's coordinates, once the popup
        has stopped moving. The popup unfolds upwards from the composer and
        follows its rows' height, so the point is read until two readings a
        frame or more apart agree."""
        objects = self.client.request("object.list", {})
        by_id = {item["id"]: item for item in objects}
        list_item = next(item for item in objects if item.get("objectName") == "partyResults")

        def reading():
            item = list_item
            x, top = self.client.request("object.get", {"id": item["id"], "property": "width"}) // 2, y
            while item.get("objectName") != "mainWindow":
                x += self.client.request("object.get", {"id": item["id"], "property": "x"}) or 0
                top += self.client.request("object.get", {"id": item["id"], "property": "y"}) or 0
                item = by_id[item["parentId"]]
            return x, top

        previous, deadline = reading(), time.monotonic() + 5
        while time.monotonic() < deadline:
            time.sleep(.1)
            point = reading()
            if point == previous:
                return point
            previous = point
        self.fail(f"the popup kept moving; last at {previous}")

    def cursor_image(self):
        # Read the server's actual displayed ARGB cursor, not QWidget's cached
        # cursor property. This connection is only to the fixture-owned Xvfb.
        self.assertIsNotNone(self.display.server)
        self.assertIsNone(self.display.server.poll())
        self.assertEqual(self.environment["DISPLAY"], self.display.number)
        class CursorImage(ctypes.Structure):
            _fields_ = [("x", ctypes.c_short), ("y", ctypes.c_short),
                        ("width", ctypes.c_ushort), ("height", ctypes.c_ushort),
                        ("xhot", ctypes.c_ushort), ("yhot", ctypes.c_ushort),
                        ("serial", ctypes.c_ulong), ("pixels", ctypes.POINTER(ctypes.c_ulong)),
                        ("atom", ctypes.c_ulong), ("name", ctypes.c_char_p)]
        x11, fixes = ctypes.CDLL("libX11.so.6"), ctypes.CDLL("libXfixes.so.3")
        x11.XOpenDisplay.argtypes = [ctypes.c_char_p]; x11.XOpenDisplay.restype = ctypes.c_void_p
        x11.XCloseDisplay.argtypes = [ctypes.c_void_p]
        x11.XFree.argtypes = [ctypes.c_void_p]
        fixes.XFixesGetCursorImage.argtypes = [ctypes.c_void_p]
        fixes.XFixesGetCursorImage.restype = ctypes.POINTER(CursorImage)
        display = x11.XOpenDisplay(self.display.number.encode())
        self.assertTrue(display)
        try:
            image = fixes.XFixesGetCursorImage(display)
            self.assertTrue(image)
            try:
                item = image.contents
                return {"width": item.width, "height": item.height,
                        "hotspot": [item.xhot, item.yhot],
                        "opaque": sum((item.pixels[i] >> 24) & 255 > 0 for i in range(item.width * item.height))}
            finally:
                x11.XFree(image)
        finally:
            x11.XCloseDisplay(display)

    def test_shared_scene_crosses_real_gl_depth_and_preserves_screen_ui(self):
        # This probe draws a real opaque scene plane into the host's camera and
        # depth buffer. It is installed before the real compositor, on the
        # private display.
        source = self.folder / "scene_depth_probe.cpp"
        source.write_text(r"""#include "agent/agent_abi.h"
#include "cube_widget.h"
#include "demo/scene.h"
#include <QJsonDocument>
#include <QOpenGLShaderProgram>
#include <QOpenGLVersionFunctionsFactory>
#include <QPointer>
#include <memory>
namespace {
QPointer<CubeWidget> cube;
QMetaObject::Connection before, after;
std::unique_ptr<QOpenGLShaderProgram> program;
GLuint vao=0, buffer=0, sampler=0;
float depth=9;
bool stateRestored=true;
int checks=0;
float oldScale=1;
bool oldRunning=true;
void draw() {
    auto* gl=QOpenGLVersionFunctionsFactory::get<QOpenGLFunctions_3_3_Core>(QOpenGLContext::currentContext());
    if (!gl || !gl->initializeOpenGLFunctions()) return;
    GLint oldProgram,oldVao,oldBuffer,oldDepth;
    GLboolean oldMask,oldCull,oldBlend,oldTest;
    gl->glGetIntegerv(GL_CURRENT_PROGRAM,&oldProgram); gl->glGetIntegerv(GL_VERTEX_ARRAY_BINDING,&oldVao);
    gl->glGetIntegerv(GL_ARRAY_BUFFER_BINDING,&oldBuffer); gl->glGetIntegerv(GL_DEPTH_FUNC,&oldDepth);
    gl->glGetBooleanv(GL_DEPTH_WRITEMASK,&oldMask);
    oldCull=gl->glIsEnabled(GL_CULL_FACE); oldBlend=gl->glIsEnabled(GL_BLEND); oldTest=gl->glIsEnabled(GL_DEPTH_TEST);
    if (!program) {
        program=std::make_unique<QOpenGLShaderProgram>();
        program->addShaderFromSourceCode(QOpenGLShader::Vertex,
            "#version 330 core\nlayout(location=0) in vec3 p; uniform mat4 projection; void main(){gl_Position=projection*vec4(p,1);}");
        program->addShaderFromSourceCode(QOpenGLShader::Fragment,
            "#version 330 core\nout vec4 color; void main(){color=vec4(.1,.8,.3,1);}");
        program->link(); gl->glGenVertexArrays(1,&vao); gl->glGenBuffers(1,&buffer); gl->glGenSamplers(1,&sampler);
    }
    float vertices[18]; int offset=0;
    for (auto point : {QPointF(.08,.60),QPointF(.08,.84),QPointF(.92,.84),
                       QPointF(.08,.60),QPointF(.92,.84),QPointF(.92,.60)}) {
        vertices[offset++]=(2*point.x()-1)*depth/cube->m_projection(0,0);
        vertices[offset++]=(1-2*point.y())*depth/cube->m_projection(1,1);
        vertices[offset++]=-depth;
    }
    program->bind(); program->setUniformValue("projection",cube->m_projection);
    gl->glBindVertexArray(vao); gl->glBindBuffer(GL_ARRAY_BUFFER,buffer);
    gl->glBufferData(GL_ARRAY_BUFFER,sizeof(vertices),vertices,GL_STREAM_DRAW);
    gl->glEnableVertexAttribArray(0); gl->glVertexAttribPointer(0,3,GL_FLOAT,GL_FALSE,3*sizeof(float),nullptr);
    gl->glEnable(GL_DEPTH_TEST); gl->glDepthMask(GL_TRUE); gl->glDepthFunc(GL_LEQUAL);
    gl->glDisable(GL_CULL_FACE); gl->glDisable(GL_BLEND); gl->glDrawArrays(GL_TRIANGLES,0,6);
    gl->glUseProgram(oldProgram); gl->glBindVertexArray(oldVao); gl->glBindBuffer(GL_ARRAY_BUFFER,oldBuffer);
    gl->glDepthFunc(oldDepth); gl->glDepthMask(oldMask);
    oldCull?gl->glEnable(GL_CULL_FACE):gl->glDisable(GL_CULL_FACE);
    oldBlend?gl->glEnable(GL_BLEND):gl->glDisable(GL_BLEND);
    oldTest?gl->glEnable(GL_DEPTH_TEST):gl->glDisable(GL_DEPTH_TEST);
    // Distinct valid states catch a compositor leaking/resetting its neighbors.
    if (after) {
        gl->glBindSampler(0,sampler); gl->glActiveTexture(GL_TEXTURE3);
        gl->glPixelStorei(GL_UNPACK_ALIGNMENT,8); gl->glPixelStorei(GL_UNPACK_ROW_LENGTH,17);
        gl->glPixelStorei(GL_UNPACK_SKIP_PIXELS,2); gl->glPixelStorei(GL_UNPACK_SKIP_ROWS,3);
    }
}
void check() {
    auto* gl=QOpenGLVersionFunctionsFactory::get<QOpenGLFunctions_3_3_Core>(QOpenGLContext::currentContext());
    GLint active,alignment,row,pixels,rows,bound;
    gl->glGetIntegerv(GL_ACTIVE_TEXTURE,&active); gl->glGetIntegerv(GL_UNPACK_ALIGNMENT,&alignment);
    gl->glGetIntegerv(GL_UNPACK_ROW_LENGTH,&row); gl->glGetIntegerv(GL_UNPACK_SKIP_PIXELS,&pixels);
    gl->glGetIntegerv(GL_UNPACK_SKIP_ROWS,&rows); gl->glGetIntegeri_v(GL_SAMPLER_BINDING,0,&bound);
    stateRestored=stateRestored && active==GL_TEXTURE3 && alignment==8 && row==17 && pixels==2 && rows==3 && GLuint(bound)==sampler;
    ++checks;
    gl->glBindSampler(0,0); gl->glActiveTexture(GL_TEXTURE0); gl->glPixelStorei(GL_UNPACK_ALIGNMENT,4);
    gl->glPixelStorei(GL_UNPACK_ROW_LENGTH,0); gl->glPixelStorei(GL_UNPACK_SKIP_PIXELS,0); gl->glPixelStorei(GL_UNPACK_SKIP_ROWS,0);
}
void release(const RuntimeAgentHost* host) {
    QObject::disconnect(before); QObject::disconnect(after);
    if (cube && program) {
        cube->makeCurrent();
        auto* gl=QOpenGLVersionFunctionsFactory::get<QOpenGLFunctions_3_3_Core>(QOpenGLContext::currentContext());
        gl->glDeleteBuffers(1,&buffer); gl->glDeleteVertexArrays(1,&vao); gl->glDeleteSamplers(1,&sampler);
        program.reset(); cube->doneCurrent();
    }
    if(cube){cube->m_scale=oldScale;cube->setRunning(oldRunning);}
    cube.clear(); host->complete_json(host->invocation_context,"{\"removed\":true}");
}
void run(const RuntimeAgentHost* host) {
    const auto request=QJsonDocument::fromJson(QByteArray(host->request_json(host->invocation_context))).object();
    if(request.value("restore").toBool()){release(host);return;}
    if(!cube){
        cube=static_cast<CubeWidget*>(host->find_qobject(host->agent_context,"cubeView"));
        // Keep the unrelated private cube away from VIV's sampling region.
        // The controlled opaque plane supplies the real front/back crossing.
        oldScale=cube->m_scale;oldRunning=cube->isRunning();cube->setRunning(false);cube->m_scale=.25F;
        before=QObject::connect(cube,&CubeWidget::frameRendered,cube,[](qulonglong,float){draw();},Qt::DirectConnection);
    }
    if(request.contains("depth")) depth=request.value("depth").toDouble();
    if(request.value("watch").toBool() && !after)
        after=QObject::connect(cube,&CubeWidget::frameRendered,cube,[](qulonglong,float){check();},Qt::DirectConnection);
    QJsonObject result;
    if(request.value("sample").toBool()) {
        const auto image=cube->grabFramebuffer();
        result.insert("imageSize",QJsonArray{image.width(),image.height()});
        result.insert("programLinked",program && program->isLinked());
        result.insert("programLog",program ? program->log() : QString());
        auto* object=cube->findChild<QObject*>("sceneDepth",Qt::FindDirectChildrenOnly);
        if(object) {
            auto* scene=static_cast<scene::Scene*>(object);
            const auto metadata=scene->status(); result.insert("scene",metadata);
            for(const auto actor:metadata.value("actors").toArray()) {
                const auto value=actor.toObject();
                if(value.value("name").toString()!="fleet-VIV") continue;
                const auto bounds=value.value("bounds").toArray();
                QRect rect(bounds[0].toInt(),bounds[1].toInt(),bounds[2].toInt(),bounds[3].toInt());
                rect=rect.intersected(image.rect());
                int rose=0,green=0,transparent=0;
                QMap<QRgb,int> colors;
                for(int y=rect.top();y<=rect.bottom();++y)for(int x=rect.left();x<=rect.right();++x) {
                    const auto color=image.pixelColor(x,y);
                    ++colors[color.rgb()];
                    if(std::abs(color.red()-241)<15 && std::abs(color.green()-124)<15 && std::abs(color.blue()-117)<15)++rose;
                    if(std::abs(color.red()-26)<12 && std::abs(color.green()-204)<12 && std::abs(color.blue()-77)<12)++green;
                    if(color.alpha()<250)++transparent;
                }
                result.insert("rosePixels",rose); result.insert("greenPixels",green);
                result.insert("roiPixels",rect.width()*rect.height()); result.insert("transparentPixels",transparent);
                QJsonArray common;
                for(int i=0;i<6 && !colors.isEmpty();++i) {
                    auto found=std::max_element(colors.begin(),colors.end());
                    const auto color=QColor::fromRgb(found.key());
                    common.append(QJsonArray{color.red(),color.green(),color.blue(),found.value()}); colors.erase(found);
                }
                result.insert("commonColors",common);
            }
        }
    }
    result.insert("stateRestored",stateRestored);result.insert("stateChecks",checks);
    host->complete_json(host->invocation_context,QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
}
const RuntimeAgentSnippet descriptor{RUNTIME_AGENT_ABI,sizeof(RuntimeAgentSnippet),"private scene depth fixture",&run,&release};
}
extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init(){return &descriptor;}
""")
        library = self.folder / "scene_depth_probe.so"
        compiled = subprocess.run([sys.executable, str(ROOT / "tools" / "agentctl.py"), "--compact", "compile",
            "--compile-db", str(BUILD / "compile_commands.json"), "--context", STAGE_CONTEXT,
            str(source), "--output", str(library)], capture_output=True, text=True)
        self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
        module = self.client.request("snippet.load", {"path": str(library)})["moduleId"]

        def probe(**request):
            operation = self.client.request("snippet.run", {"moduleId": module, "executor": "gui", "request": request})
            result = self.client.wait_for_operation(operation["operationId"], timeout=STALL_SECONDS)["data"]
            self.assertEqual(result["outcome"], "completed", result)
            return result["result"]

        probe()
        self.state["nowPlaying"] = None  # Without a song playing, a delivery does not cross the fixed test region.
        self.state["scene"]["graphicsScale"] = 1.5
        self.write_state(); self.run_stage(stateFile=str(self.state_file))
        window = subprocess.check_output(["xdotool", "search", "--pid", str(self.process.pid), "--name", "LARICS"],
                                         env=self.environment, text=True).splitlines()[-1]
        subprocess.run(["xdotool", "windowsize", "--sync", window, "2560", "1600"], env=self.environment, check=True)
        self.run_stage(composerDraft={"text": "Sačuvaj ovaj nacrt dok roboti prolaze.", "cursor": 18, "anchor": 5})
        draft, bounds = self.editor_draft(), self.magic_bounds()
        probe(watch=True)
        self.eventually(lambda: any(a["name"] == "fleet-VIV" for a in self.run_stage()["sceneDepth"]["actors"]),
                        "the fleet never entered the shared scene")
        far = probe(depth=9, sample=True)
        capture = os.environ.get("PARTY_DEPTH_CAPTURE")
        if capture:
            self.capture_window(str(Path(capture).with_suffix(".far.png")))
        self.assertEqual(far["scene"]["error"], "")
        self.assertGreater(far["rosePixels"], 150, far)
        self.assertGreater(far["greenPixels"], far["roiPixels"] * .25, "transparent actor padding hid the farther scene")
        near = probe(depth=3, sample=True)
        self.assertLess(near["rosePixels"], 5, "the nearer real GL plane failed to occlude VIV")
        self.assertGreater(near["greenPixels"], far["greenPixels"])
        if capture:
            self.capture_window(str(Path(capture).with_suffix(".near.png")))
        crossed = probe(depth=9, sample=True)
        self.assertGreater(crossed["rosePixels"], 150, "VIV failed to reappear in front of the farther plane")
        self.assertTrue(crossed["stateRestored"], "the compositor leaked sampler/pixel-store/active-texture state")
        self.assertGreater(crossed["stateChecks"], 1)
        self.assertEqual(self.editor_draft(), draft)
        self.assertEqual(self.magic_bounds(), bounds)
        self.assertFalse(self.run_stage()["karaoke"]["mode"])
        self.assertFalse(self.server.playback_requests or self.server.skip_requests or self.server.requests or self.server.message_attempts)
        self.run_stage(restore=True)
        self.assertFalse(any(o.get("objectName") == "sceneDepth" for o in self.client.request("object.list", {})),
                         "the final owner left a compositor behind")
        probe(restore=True)


    def test_book_caption_band_and_state_layer(self):
        self.run_stage(stateFile=str(self.state_file))
        windows = subprocess.check_output(["xdotool", "search", "--pid", str(self.process.pid), "--name", "LARICS"],
                                          env=self.environment, text=True).splitlines()
        subprocess.run(["xdotool", "windowsize", "--sync", windows[-1], "2560", "1600"], env=self.environment, check=True)
        self.eventually(lambda: int(self.run_stage()["paintCount"]) > 2, "the overlay did not paint")
        time.sleep(.6)
        # The parts of the overlay that depend on the state are drawn into a
        # layer once per change; the progress line keeps repainting its own
        # region without redrawing that layer.
        before = self.run_stage()
        time.sleep(1.5)
        after = self.run_stage()
        self.assertEqual(after["overlayLayerPaints"], before["overlayLayerPaints"], "an unchanged state redrew the overlay layer")
        self.assertGreater(int(after["paintCount"]), int(before["paintCount"]), "the progress line did not advance")

        # A photograph whose lower part is white, like a scanned book page.
        photo = self.folder / "white-bottom.ppm"
        width, height = 160, 100
        photo.write_bytes(b"P6\n%d %d\n255\n" % (width, height) + bytes(
            component for y in range(height) for x in range(width) for component in ((250, 250, 250) if y >= 60 else (40, 45, 60))))
        self.state["revision"] += 1
        self.state["bookMoment"] = {"imagePath": str(photo), "title": "Glasovi ROBOBAND-a", "page": 307,
                                    "expiresAt": int(time.time() * 1000) + 60000}
        self.write_state()
        self.eventually(lambda: self.run_stage()["bookCaptionBounds"][3] > 0, "the photograph and caption did not show")
        shown = self.run_stage()
        self.assertGreater(shown["overlayLayerPaints"], after["overlayLayerPaints"])
        image, caption = shown["bookImageBounds"], shown["bookCaptionBounds"]
        self.assertLessEqual(image[1] + image[3], caption[1], "the photograph reaches into its caption band")
        capture = self.folder / "book.ppm"
        self.capture_window(str(capture))
        # Qt writes binary PPM as three header lines (P6, the size, 255) and then RGB rows.
        data = capture.read_bytes()
        magic, size, depth, pixels = data.split(b"\n", 3)
        self.assertEqual((magic, depth), (b"P6", b"255"))
        columns = int(size.split()[0])
        offset = len(data) - len(pixels)

        def luminance(x, y):
            index = offset + (int(y) * columns + int(x)) * 3
            red, green, blue = data[index:index + 3]
            return .2126 * red + .7152 * green + .0722 * blue

        self.assertGreater(luminance(image[0] + 6, image[1] + image[3] - 6), 200, "the test photograph's white edge is not where expected")
        # The caption's band is dark next to and between its lines of text.
        middle = caption[1] + caption[3] / 2
        for x in (caption[0] + 8, caption[0] + caption[2] - 8):
            self.assertLess(luminance(x, middle), 60, "the caption band does not back its text")

    def test_controller_shares_the_centre_and_follows_the_scene(self):
        admin_token_file(self.folder).write_text("private-fixture-token")
        self.run_stage(stateFile=str(self.state_file))
        des = lambda: self.run_stage()["des"]
        model = self.des_model()
        # Every rule declared by the stage is in the matrices, and the
        # resources do not wait for each other in a circle.
        self.assertEqual((model["circularWaits"], model["refusedRules"], des()["problems"]), ([], [], []))
        rules, jobs, resources = len(model["rules"]), len(model["jobs"]), len(model["resources"])
        matrices = model["matrices"]
        self.assertEqual((matrices["Fv"]["rows"], matrices["Fv"]["columns"]), (rules, jobs))
        self.assertEqual((matrices["Sr"]["rows"], matrices["Sr"]["columns"]), (resources, rules))
        self.assertEqual([len(line) for line in matrices["Fv"]["cells"]], [jobs] * rules)
        # A robot keeps itself while it waits for the stage centre, and the
        # robots are the only resources that wait.
        fleet = [r["key"].split(".", 1)[1] for r in model["resources"] if r["key"].startswith("robot.")]
        self.assertEqual(fleet, ["EagleRed", "VIV", "Navines", "MORUS"])
        self.assertEqual(sorted(map(tuple, model["waits"])), sorted((f"robot.{name}", "centre") for name in fleet))
        # The inputs posted by Magic box commands are labelled with the command.
        labels = {i["key"]: i["label"] for i in model["inputs"]}
        self.assertEqual([labels[key] for key in ("delivery", "countdown", "say", "pause", "next", "previous", "call.VIV")],
                         ["/dostava", "/odbrojavanje", "/reci", "/pauza", "/dalje", "/natrag", "/robot VIV"])

        # The first song's delivery is under way. A second robot sets off at
        # once, since it needs only itself, and waits its turn for the centre.
        lane = lambda: {d["kind"]: d["phase"] for d in self.run_stage()["deliveries"]}
        self.eventually(lambda: len(lane()) == 1, "the first song was not announced")
        first = next(iter(lane()))
        self.assertEqual(lane()[first], "arriving")
        second = "Navines" if first == "VIV" else "VIV"
        self.run_stage(runCommand=f"/robot {second} Čekam red.", sender="test")
        self.eventually(lambda: "telling" in lane().values(), "neither robot reached the stage centre", seconds=14)
        self.assertEqual([name for name, phase in lane().items() if phase == "telling"], [first],
                         "the robot that set off second took the stage centre first")
        self.eventually(lambda: lane().get(second) == "waiting", "the second robot did not wait for the stage centre", seconds=10)
        self.assertTrue({"centre", f"robot.{first}", f"robot.{second}"} <= set(des()["held"]), des())
        self.assert_des_consistent("while one robot waits for the centre")
        self.eventually(lambda: lane().get(second) == "telling" and lane().get(first) in ("leaving", None),
                        "the centre did not pass to the waiting robot", seconds=14)
        self.eventually(lambda: not lane(), "the lane did not clear", seconds=24)
        self.assertEqual(des()["held"], [])

        # While the scene is quiet, the stage does not show anything
        # unprompted: the service's photograph and the new song's delivery
        # wait.
        photo = self.folder / "quiet.ppm"
        photo.write_bytes(b"P6\n8 8\n255\n" + bytes([90, 120, 160]) * 64)
        shown = lambda: self.run_stage()["bookCaptionBounds"][3] > 0
        self.state["scene"]["mode"] = "quiet"
        self.state["bookMoment"] = {"imagePath": str(photo), "title": "Tiha fotografija", "expiresAt": int(time.time() * 1000) + 90000}
        self.state["nowPlaying"]["title"] = "Uspavanka"
        self.state["revision"] += 1
        self.write_state()
        self.eventually(lambda: "awake" in des()["conditionsOff"] and self.run_stage()["bookLoaded"], "the quiet scene did not reach the controller")
        time.sleep(.6)
        self.assertFalse(shown(), "a photograph showed in the quiet scene")
        self.assertEqual(self.run_stage()["deliveries"], [], "the new song's delivery set off in the quiet scene")
        self.assertEqual(des()["waiting"], {"news": 1, "photo": 1})
        # Only showing a photograph is blocked: the menu marks iduća and
        # prethodna, and it leaves the switch and the status unmarked, because
        # those commands only ask the service.
        listed = self.magic("/slika ", enter=False)["commands"]
        self.assertEqual(listed["blocked"], {"/slika iduća": "živa scena", "/slika prethodna": "živa scena"}, listed)
        # /foto reports the missing condition and does not ask the service.
        before = len(self.server.admin_actions)
        self.magic("/foto")
        refused = self.console_job("/foto", "failed")
        self.assertIn({"kind": "missing", "text": "živa scena"}, refused["output"])
        self.assertEqual(refused["notice"], "Fotografija nije prikazana: nedostaje živa scena.")
        self.assertEqual(len(self.server.admin_actions), before, "a refused photograph reached the service")
        # A command still gets its robot.
        self.magic("/robot MORUS Laku noć!")
        self.eventually(lambda: "MORUS" in lane(), "a commanded delivery did not start in the quiet scene")
        # When the scene wakes, the waiting photograph takes the centre (at
        # once if MORUS has not reached it, otherwise after MORUS), and the
        # song's delivery sets off with the next free robot.
        self.state["scene"]["mode"] = "robots"
        self.state["revision"] += 1
        self.write_state()
        self.eventually(lambda: any(d["text"] == "Posebna dostava: Uspavanka" for d in self.run_stage()["deliveries"]),
                        "the waiting song's delivery did not set off when the scene woke")
        self.eventually(shown, "the photograph did not show when the scene woke", seconds=20)
        self.assertNotEqual(lane().get("MORUS"), "telling", "a robot told its message over the photograph")
        self.assertEqual(des()["waiting"], {})
        self.assert_des_consistent("while the photograph has the centre")
        # Entering the quiet scene takes the photograph down although the
        # service still offers it, and a waiting robot takes the centre.
        self.state["scene"]["mode"] = "quiet"
        self.state["revision"] += 1
        self.write_state()
        self.eventually(lambda: not shown() and "telling" in lane().values(), "the quiet scene left the photograph on screen", seconds=12)
        self.assertTrue(self.run_stage()["bookLoaded"], "the photograph is still offered")
        self.assertNotIn("showing", des()["active"])
        self.assertTrue(any(e["kind"] == "askedToFinish" and e["key"] == "showing" for e in self.des_model()["events"]))

        # A newer countdown takes the dial: the one in progress is cut short
        # and does not reach its finale.
        self.magic("/odbrojavanje 9")
        self.magic("/odbrojavanje 1 Kraj")
        self.assertIn({"kind": "warning", "text": "prekinuto novim odbrojavanjem"}, self.console_job("/odbrojavanje 9")["output"])
        self.eventually(lambda: self.fired()["count.end"] == 1, "the second countdown did not reach its finale", seconds=10)
        counts = self.fired()
        self.assertEqual((counts["count.begin"], counts["count.cut"], counts["count.zero"]), (2, 1, 1))
        self.assertFalse(self.run_stage()["countdown"]["active"])
        after = self.assert_des_consistent("after the countdowns")["desModel"]
        # Every module stayed, so every resource went back through a rule.
        self.assertEqual(after["returnedResources"], 0)

    def test_deliveries_queue_for_the_centre_and_follow_the_dispatcher(self):
        admin_token_file(self.folder).write_text("private-fixture-token")
        self.run_stage(stateFile=str(self.state_file))
        # fleet lists the robots in the stage's declaration order, and the
        # dispatcher takes them in turn in that order.
        fleet = [r["key"].split(".", 1)[1] for r in self.des_model()["resources"] if r["key"].startswith("robot.")]
        self.assertEqual(len(fleet), 4)
        first, second, third, fourth = fleet
        lane = lambda: [(d["kind"], d["phase"], d["text"]) for d in self.run_stage()["deliveries"]]
        told = []

        def watch(until, message, seconds):
            """Follow the lane until the condition holds. The stage centre has
            one robot at a time, and told records each robot and its words as
            the robots reach the centre, one after another."""
            deadline = time.monotonic() + seconds
            while time.monotonic() < deadline:
                current = lane()
                telling = [(kind, words) for kind, phase, words in current if phase == "telling"]
                self.assertLessEqual(len(telling), 1, f"two robots at the stage centre: {current}")
                if telling and (not told or told[-1] != telling[0]):
                    told.append(telling[0])
                if until(current):
                    return
                time.sleep(.1)
            self.fail(message)

        # The first song's delivery takes the fourth robot, the first in turn.
        # Three commands follow at once: /robot asks for the first robot;
        # /dostava takes the next free robot after the fourth, and that is the
        # second, because the first is out; /posveta prefers the first but
        # takes the next free one in turn while the first is out, and that is
        # the third.
        self.eventually(lambda: [kind for kind, _, _ in lane()] == [fourth], "the first song did not send the fourth robot")
        for line in (f"/robot {first} Prva poruka", "/dostava Druga poruka", "/posveta Treća poruka"):
            self.run_stage(runCommand=line, sender="test")
        sent = [(fourth, "Posebna dostava: Atomic Song"), (first, "Prva poruka"), (second, "Druga poruka"), (third, "Treća poruka")]
        self.assertEqual([(kind, words) for kind, _, words in lane()], sent, "the robots did not set off as the dispatcher chose")
        self.assertEqual(self.console_job("/dostava Druga poruka", "ok")["notice"], f"{second} dostavlja.")

        # With every robot out, a delivery that does not ask for a robot waits
        # for any of them, one that asks for its robot waits for that robot,
        # and of a burst of song changes only the newest waits.
        self.run_stage(runCommand="/dostava Četvrta poruka", sender="test")
        self.run_stage(runCommand=f"/robot {second} Peta poruka", sender="test")
        self.assertIn({"kind": "progress", "text": "čeka: " + " ili ".join(fleet)},
                      self.console_job("/dostava Četvrta poruka", "running")["output"])
        self.assertIn({"kind": "progress", "text": f"čeka: {second}"}, self.console_job(f"/robot {second} Peta poruka", "running")["output"])
        for number in (1, 2, 3):
            self.state["nowPlaying"].update(title=f"Pjesma {number}", uid=f"burst-{number}")
            self.state["revision"] += 1
            self.write_state()
            self.eventually(lambda: self.run_stage()["trackTitle"] == f"Pjesma {number}", "the song change did not arrive")
            self.assertEqual(self.run_stage()["des"]["waiting"], {"delivery": 1, f"call.{second}": 1, "news": 1},
                             "a song change did not replace the waiting one")
        self.assert_des_consistent("while three deliveries wait for robots")

        # Each robot tells its own words at the centre, one at a time and in
        # the order of their departure. The fourth robot is back first and
        # takes the waiting /dostava, because that request came before the
        # song; the first then takes the song; the second, asked for by
        # /robot, takes its own run although free robots came back before it.
        watch(lambda current: not current and not self.run_stage()["des"]["waiting"], "the deliveries did not finish", 150)
        self.assertEqual(told, sent + [(fourth, "Četvrta poruka"), (first, "Posebna dostava: Pjesma 3"), (second, "Peta poruka")])
        self.assertEqual(self.console_job("/dostava Četvrta poruka", "ok")["notice"], f"{fourth} dostavlja.")
        self.assertEqual(self.console_job(f"/robot {second} Peta poruka", "ok")["notice"], f"{second} je krenuo.")
        fired = self.fired()
        for name in fleet:
            started = fired[f"carry.{name}"] + fired[f"brings.{name}"] + fired[f"called.{name}"]
            self.assertEqual((fired[f"tells.{name}"], fired[f"leaves.{name}"], fired[f"home.{name}"]), (started, started, started), name)
        self.assertEqual(sum(fired[f"brings.{name}"] for name in fleet), 2)
        self.assertEqual(self.run_stage()["des"]["held"], [])

    def test_captions_queue_for_the_band_and_asides_follow_the_scene(self):
        self.run_stage(stateFile=str(self.state_file))
        endpoint = self.load_endpoint()

        def cue(identifier, words):
            self.state["caption"] = {"id": identifier, "text": words, "seconds": 4.5, "createdAt": int(time.time() * 1000)}
            self.state["revision"] += 1
            self.write_state()

        def scene(mode):
            self.state["scene"]["mode"] = mode
            self.state["revision"] += 1
            self.write_state()
            self.eventually(lambda: ("awake" in self.run_stage()["des"]["conditionsOff"]) == (mode == "quiet"),
                            f"the {mode} scene did not reach the controller")

        caption = lambda: self.run_stage()["captionId"]
        aside = lambda: endpoint(verb="post", arguments={"key": "aside", "data": {"aside": True}})
        # Cues from the service take the band one after another.
        cue("cue-1", "Prva najava")
        self.eventually(lambda: caption() == "cue-1", "the first cue did not take the band")
        cue("cue-2", "Druga najava")
        self.eventually(lambda: self.run_stage()["pendingCaptions"] == 1, "the second cue did not wait for the band")
        # An aside may not wait: while a cue has the band, the aside is
        # refused, and the answer says that the aside lacks the band and that
        # a caption holds it.
        refused = aside()
        self.assertEqual((refused["accepted"], refused["lacking"], refused["holders"]), (False, ["traka natpisa"], {"traka natpisa": ["natpis"]}))
        self.assertEqual(caption(), "cue-1")
        self.eventually(lambda: caption() == "cue-2", "the second cue did not follow the first", seconds=8)
        self.eventually(lambda: caption() == "", "the second cue did not end", seconds=8)
        # With the band free the aside starts at once.
        self.assertTrue(aside()["started"])
        self.assertTrue(caption().startswith("aside-"), caption())
        # A cue waits while the aside has the band; the quiet scene asks the
        # aside to finish, and the cue takes the band in the same evaluation.
        cue("cue-3", "Treća najava")
        self.eventually(lambda: self.run_stage()["pendingCaptions"] == 1, "the cue did not wait for the aside")
        scene("quiet")
        self.eventually(lambda: caption() == "cue-3", "the quiet scene did not end the aside")
        asked = lambda: sum(e["kind"] == "askedToFinish" and e["key"] == "caption" for e in self.des_model()["events"])
        self.assertEqual(asked(), 1)
        # The cue did not start under the scene's condition, so the scene
        # waking and turning quiet again does not end it.
        scene("robots")
        scene("quiet")
        self.assertEqual((caption(), asked()), ("cue-3", 1))
        # In the quiet scene an aside lacks the condition.
        quiet = aside()
        self.assertFalse(quiet["accepted"])
        self.assertIn("živa scena", quiet["lacking"])
        fired = self.fired()
        self.assertEqual((fired["caption.aside"], fired["caption.cue"]), (1, 3))
        status = self.run_stage(desModel=True)
        self.assertEqual(next(i for i in status["desModel"]["inputs"] if i["key"] == "aside")["refused"], 2)
        scene("robots")
        self.release_endpoint(endpoint)

    def test_transport_and_the_voice_take_one_request_at_a_time(self):
        admin_token_file(self.folder).write_text("private-fixture-token")
        self.state["spotify"] = {"connected": False}
        self.state["playbackState"] = {"paused": False, "buffering": False, "device": {"id": "fixture-device"}}
        self.state["nowPlaying"].update(uid="fixture-current", uri="spotify:track:current", paused=False, playing=True, clockValid=True)
        self.write_state()
        self.run_stage(stateFile=str(self.state_file))
        # While Spotify is not ready, the command is refused: its run lists the
        # missing resource, the reply gives the reason, and the stage does not
        # send a request.
        self.assertIn("spotify", self.run_stage()["des"]["outOfService"])
        self.magic("/dalje")
        refused = self.console_job("/dalje", "failed")
        self.assertIn({"kind": "missing", "text": "Spotify"}, refused["output"])
        self.assertEqual(refused["notice"], "Spotify nije povezan.")
        self.assertEqual((self.server.skip_requests, self.fired()["next.begin"]), ([], 0))
        # The command's blocked hook reports Spotify, as /pomoć shows it.
        self.magic("/pomoć dalje")
        self.assertIn({"kind": "missing", "text": "Spotify"}, self.console_job("/pomoć dalje", "ok")["output"])

        stamp = int(time.time() * 1000)
        self.state["spotify"] = {"connected": True, "observedAt": stamp}
        self.state["nowPlaying"]["observedAt"] = stamp
        self.state["revision"] += 1
        self.write_state()
        self.eventually(lambda: self.run_stage()["playbackControl"]["enabled"], "fresh playback did not become ready")
        self.assertEqual(self.run_stage()["des"]["outOfService"], ["voice"])
        # Spotify takes one command at a time: while the first command is in
        # flight, the others are refused, their runs list Spotify, the replies
        # say which job holds Spotify, and they do not send requests.
        self.server.skip_reply_gate = threading.Event()
        try:
            self.run_stage(runCommand="/dalje", sender="test")
            self.eventually(lambda: len(self.server.skip_requests) == 1 and "spotify" in self.run_stage()["des"]["held"],
                            "the first command was not dispatched")
            # A command's progress line is written once its request has been on
            # its way longer than the wait threshold (scene::Fade::Wait), and
            # the held reply keeps the request on its way that long.
            self.eventually(lambda: {"kind": "progress", "text": "Tražim sljedeću pjesmu…"}
                            in self.console_job("/dalje", "running")["output"],
                            "a request still in progress after the wait threshold did not write a progress line")
            for line in ("/next", "/pauza", "/natrag"):
                self.run_stage(runCommand=line, sender="test")
                busy = self.console_job(line, "failed")
                self.assertIn({"kind": "missing", "text": "Spotify"}, busy["output"], line)
                self.assertEqual(busy["notice"], "Spotify je u upotrebi (sljedeća pjesma).", line)
            self.assertEqual((len(self.server.skip_requests), self.server.playback_requests), (1, []))
        finally:
            self.server.skip_reply_gate.set()
        self.assertEqual(self.console_job("/dalje", "ok")["notice"], "Spotify je prešao na sljedeću pjesmu.")
        self.eventually(lambda: "spotify" not in self.run_stage()["des"]["held"], "Spotify stayed held after the confirmed command")
        fired = self.fired()
        self.assertEqual([fired[key] for key in ("next.begin", "next.end", "pause.begin", "previous.begin")], [1, 1, 0, 0])
        # The input was refused twice: /dalje while Spotify was not ready, and
        # its alias /next while a request was in flight.
        self.assertEqual(next(i for i in self.des_model()["inputs"] if i["key"] == "next")["refused"], 2)
        self.assert_one_request_per_transport_job()

        # With speech off, the voice is out of service, and a line goes on
        # screen as a caption only, with the reason.
        self.magic("/reci Bez glasa")
        quiet = self.console_job("/reci Bez glasa", "ok")
        self.assertEqual(quiet["notice"], "Tekst je na ekranu, bez izgovora: govor nije dostupan.")
        self.assertIn({"kind": "missing", "text": "govor"}, quiet["output"])
        self.assertFalse([a for a in self.server.admin_actions if a["action"] == "speak"])
        # With speech on, the voice takes one line at a time. While a line is
        # with the mixer, another line goes on screen as a caption only; its
        # run lists the voice, and the reply says which job holds the voice.
        self.state["speech"] = {"available": True, "enabled": True}
        self.state["revision"] += 1
        self.write_state()
        self.eventually(lambda: "voice" not in self.run_stage()["des"]["outOfService"], "the voice did not come into service")
        spoken = lambda: [a["body"]["text"] for a in self.server.admin_actions if a["action"] == "speak"]
        self.server.speak_reply_gate = threading.Event()
        try:
            self.run_stage(runCommand="/reci Prva rečenica", sender="test")
            self.eventually(lambda: spoken() == ["Prva rečenica"] and "voice" in self.run_stage()["des"]["held"], "the first line did not reach the mixer")
            self.run_stage(runCommand="/reci Druga rečenica", sender="test")
            second = self.console_job("/reci Druga rečenica", "ok")
            self.assertEqual(second["notice"], "Tekst je na ekranu, bez izgovora: govor je u upotrebi (izgovor).")
            self.assertIn({"kind": "missing", "text": "govor"}, second["output"])
            self.assertEqual([a["body"] for a in self.server.admin_actions if a["action"] == "cue"], [{"text": "Bez glasa"}, {"text": "Druga rečenica"}])
            self.assertEqual(spoken(), ["Prva rečenica"])
        finally:
            self.server.speak_reply_gate.set()
        self.console_job("/reci Prva rečenica", "ok")
        self.eventually(lambda: "voice" not in self.run_stage()["des"]["held"], "the voice stayed held after the line")
        fired = self.fired()
        self.assertEqual((fired["say.begin"], fired["say.end"]), (1, 1))

    def test_external_karaoke_holds_transport_and_the_stage_reports_its_panel(self):
        admin_token_file(self.folder).write_text("private-fixture-token")
        rasputin = "spotify:track:" + "r" * 22
        stamp = int(time.time() * 1000)
        self.state["spotify"] = {"connected": True, "observedAt": stamp}
        self.state["playbackState"] = {"paused": True, "buffering": False, "device": {"id": "fixture-device"}}
        self.state["nowPlaying"].update(uid="rasputin-now", uri=rasputin, title="Rasputin", paused=True, playing=False,
                                        clockValid=True, observedAt=stamp)
        self.state["queue"] = [{"uid": "rasputin-next", "uri": rasputin, "title": "Rasputin"}]
        held = {"uri": rasputin, "title": "Rasputin", "external": True, "ready": False, "missing": ["timing", "stage"]}
        self.state["externalKaraoke"] = {"next": dict(held, uid="rasputin-next"), "current": dict(held, uid="rasputin-now"),
                                         "previous": {"uri": None, "external": False, "ready": True, "missing": []},
                                         "tracks": [held], "stage": {"active": False, "trackUri": None, "fresh": False}}
        self.write_state()
        self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        self.eventually(lambda: self.run_stage()["playbackControl"]["enabled"], "fresh playback did not become ready")
        # A held next and a held resume are refused at once, the run lists the
        # missing condition, and the stage does not send a request to the
        # service.
        for line, condition in (("/dalje", "karaoke sljedeće pjesme spreman"), ("/pauza", "karaoke ove pjesme spreman")):
            self.run_stage(runCommand=line, sender="test")
            refused = self.console_job(line, "failed")
            self.assertIn({"kind": "missing", "text": condition}, refused["output"], line)
        self.assertEqual((self.server.skip_requests, self.server.playback_requests), ([], []))
        # A pause is not held back: while the song plays, /pauza pauses it.
        self.state["playbackState"]["paused"] = False
        self.state["nowPlaying"].update(paused=False, playing=True)
        self.state["revision"] += 1
        self.write_state()
        self.eventually(lambda: not self.run_stage()["playbackControl"]["paused"], "the playing state did not arrive")
        self.run_stage(runCommand="/pauza", sender="test")
        self.console_job("/pauza", "ok")
        self.assertEqual([request["paused"] for request in self.server.playback_requests], [True])
        # When the service's state does not have the field, the stage does not
        # hold a command back.
        self.state = copy.deepcopy(self.server.state_snapshot)
        self.state.pop("externalKaraoke", None)
        self.state["revision"] += 1
        self.write_state()
        self.server.state_snapshot = copy.deepcopy(self.state)
        self.eventually(lambda: "spotify" not in self.run_stage()["des"]["held"]
                        and "karaoke.next" not in self.run_stage()["des"]["conditionsOff"],
                        "the state without the external karaoke check did not reach the controller")
        self.run_stage(runCommand="/dalje", sender="test")
        self.console_job("/dalje", "ok")
        self.assertEqual(len(self.server.skip_requests), 1)
        self.assert_one_request_per_transport_job()

        # The stage reports its panel as active, with the recording, while the
        # panel shows a prepared timing file, and as inactive once the panel
        # stops.
        self.assertEqual(self.server.karaoke_reports, [])
        self.state["karaoke"] = {"enabled": True, "source": "spotify", "trackUri": rasputin, "trackUid": "",
                                 "title": "Rasputin", "durationMs": 9000,
                                 "lines": [{"text": "Ra Ra", "startMs": 1000, "endMs": 2000,
                                            "syllables": [{"text": "Ra ", "startMs": 1000, "endMs": 1500},
                                                          {"text": "Ra", "startMs": 1500, "endMs": 2000}]}]}
        self.state["revision"] += 1
        self.write_state()
        self.run_stage(lyricsMode=True)
        self.eventually(lambda: self.server.karaoke_reports[-1:] == [{"command": "stage", "active": True, "trackUri": rasputin}],
                        "the stage did not report its karaoke panel")
        self.eventually(lambda: self.run_stage()["karaokeReport"].get("answer") == "accepted", "the report's answer is not shown")
        self.run_stage(lyricsMode=False)
        self.eventually(lambda: self.server.karaoke_reports[-1:] == [{"command": "stage", "active": False}],
                        "the stage did not report that its panel stopped")
        self.assertEqual(self.run_stage()["karaokeReport"]["active"], False)

    def assert_one_request_per_transport_job(self):
        """Each transport job sends one request to the service, and each
        request comes from one job: a refused command does not send a request,
        and an uncertain one is not sent again."""
        fired = self.fired()
        self.assertEqual(fired["pause.begin"] + fired["resume.begin"], len(self.server.playback_requests), fired)
        self.assertEqual(fired["next.begin"] + fired["previous.begin"], len(self.server.skip_requests), fired)

    def test_rules_change_through_the_request_and_the_file(self):
        admin_token_file(self.folder).write_text("private-fixture-token")
        rules_file = self.folder / "des-rules.json"
        self.state["scene"]["mode"] = "quiet"
        self.write_state()
        self.run_stage(stateFile=str(self.state_file), rulesFile=str(rules_file))
        des = lambda: self.run_stage()["des"]
        lane = lambda: [(d["kind"], d["text"]) for d in self.run_stage()["deliveries"]]
        rule = lambda key: next((r for r in self.des_model()["rules"] if r["key"] == key), None)
        # In the quiet scene the first song's delivery waits for the scene.
        self.eventually(lambda: des()["waiting"] == {"news": 1}, "the song's delivery did not wait in the quiet scene")
        self.assertEqual(lane(), [])
        # The agent adds a rule through the request: MORUS brings the
        # playlist's news in the quiet scene too. It takes effect at once.
        edit = self.run_stage(rules={"brings.quiet.{R}": "news ⊗ robot.{R} → arrive.{R}"}, sets={"R": ["MORUS"]})["rulesEdit"]
        self.assertEqual(edit, {"applied": True, "errors": [], "notes": []})
        self.assertEqual(lane(), [("MORUS", "Posebna dostava: Atomic Song")])
        self.assertEqual((rule("brings.quiet.MORUS")["source"], rule("brings.quiet.MORUS")["family"]), ("agent", "brings.quiet.{R}"))
        # A bad edit through the request is refused whole, and the rules in
        # force stay as they were.
        before = [(r["key"], r["text"], r["source"]) for r in self.des_model()["rules"]]
        bad = self.run_stage(rules={"brings.quiet.MORUS": "news robot.MORUS", "also": "news ⊗ robot.VIV → arrive.VIV"})["rulesEdit"]
        self.assertFalse(bad["applied"])
        self.assertEqual(len(bad["errors"]), 1, bad)
        self.assertEqual([(r["key"], r["text"], r["source"]) for r in self.des_model()["rules"]], before)
        self.assertEqual(des()["problems"], [])

        # The file beside the commands switches the carry rules of three
        # robots off; a /dostava then waits for MORUS alone.
        rules_file.write_text(json.dumps({"rules": {f"carry.{name}": None for name in ("EagleRed", "VIV", "Navines")}}))
        self.eventually(lambda: rule("carry.VIV") is None, "the rule file was not read")
        self.assertEqual(self.run_stage()["panelNotice"], "Pravila iz des-rules.json su na snazi.")
        self.run_stage(runCommand="/dostava Samo MORUS", sender="test")
        self.assertIn({"kind": "progress", "text": "čeka: MORUS"}, self.console_job("/dostava Samo MORUS", "running")["output"])
        # A bad edit of the file is refused and reported on the desk; the rules
        # in force stay, and the controller's problem list has the file's error.
        rules_file.write_text("{ not json")
        self.eventually(lambda: self.run_stage()["panelNotice"].startswith("Pravila iz des-rules.json nisu primijenjena: datoteka pravila nije JSON objekt"),
                        "the bad edit was not reported in Croatian")
        self.assertEqual([p["code"] for p in des()["problems"]], ["fileNotJson"])
        self.assertIsNone(rule("carry.VIV"))
        self.assertEqual(len(des()["problems"]), 1)
        # /pravila counts the rules and lists the problems; with a word it
        # lists the rules that contain it.
        model = self.des_model()
        live = sum(bool(r["source"]) for r in model["rules"])
        out = sum(r["refused"] for r in model["rules"])
        self.magic("/pravila")
        listing = self.console_job("/pravila", "ok")
        self.assertEqual(listing["notice"], f"Pravila na snazi: {len(model['rules']) - out}, uživo izmijenjena: {live}, izostavljena: {out}.")
        self.assertEqual([line["kind"] for line in listing["output"] if line["text"].startswith("datoteka pravila nije JSON objekt")], ["warning"])
        self.magic("/pravila tells")
        tells = self.console_job("/pravila tells", "ok")
        self.assertEqual(tells["notice"], "Pravila koja sadrže „tells”: 4.")
        self.assertIn({"kind": "info", "text": "tells.VIV: arrive.VIV ⊗ centre → tell.VIV"}, tells["output"])
        # Once the file is mended and then emptied, its overlay goes, the carry
        # rules come back, and the waiting /dostava takes a free robot.
        rules_file.write_text(json.dumps({"rules": {}}))
        self.eventually(lambda: rule("carry.VIV") is not None and des()["problems"] == [], "the emptied file did not take its overlay away")
        self.eventually(lambda: self.console_job("/dostava Samo MORUS")["state"] == "ok", "the waiting delivery did not take a free robot", seconds=12)
        self.assertEqual(self.run_stage(rules={})["rulesEdit"]["applied"], True)
        self.assertIsNone(rule("brings.quiet.MORUS"))
        self.assertEqual(self.des_model()["overlays"], [])

    def capture_window(self, path):
        """Write the host's main window (src/main_window.cpp gives it the
        objectName "mainWindow") to an image file in the format of its suffix,
        through the core's window capture module, loaded at the first
        capture."""
        self.assertTrue(WINDOW_CAPTURE.exists(), f"build the window capture module first: {WINDOW_CAPTURE}")
        if not getattr(self, "window_capture", None):
            self.window_capture = self.client.request("snippet.load", {"path": str(WINDOW_CAPTURE)})["moduleId"]
        started = self.client.request("snippet.run", {"moduleId": self.window_capture, "executor": "gui",
                                                      "request": {"window": "mainWindow", "path": str(path)}})
        finished = self.client.wait_for_operation(started["operationId"], timeout=STALL_SECONDS)["data"]
        self.assertEqual(finished["outcome"], "completed", finished)
        return finished["result"]

    def load_endpoint(self, library=None):
        """Loads the controller's endpoint module, or a copy of it as a new
        generation; returns a function that sends it one request and returns
        its reply."""
        module = self.client.request("snippet.load", {"path": str(library or ENDPOINT)})["moduleId"]

        def call(**request):
            if "client" in request:
                request["as"] = request.pop("client")
            started = self.client.request("snippet.run", {"moduleId": module, "executor": "gui", "request": request})
            finished = self.client.wait_for_operation(started["operationId"], timeout=STALL_SECONDS)["data"]
            self.assertEqual(finished["outcome"], "completed", finished)
            return finished["result"]
        call.module = module
        return call

    def release_endpoint(self, endpoint):
        started = self.client.request("snippet.release", {"moduleId": endpoint.module, "executor": "gui"})
        self.assertEqual(self.client.wait_for_operation(started["operationId"], timeout=STALL_SECONDS)["data"]["outcome"], "completed")

    def test_endpoint_serves_a_client_and_installs_its_engine(self):
        admin_token_file(self.folder).write_text("private-fixture-token")
        self.run_stage(stateFile=str(self.state_file))
        endpoint = self.load_endpoint()
        status = endpoint()
        self.assertEqual((status["engine"], status["clients"]), (self.des_model()["engine"], []))
        self.assertTrue({"post", "complete", "declare", "rules", "overlay", "listen", "status"} <= set(status["verbs"]))
        self.assertFalse({"policy", "retire"} & set(status["verbs"]))
        self.assertIn("error", endpoint(verb="policy", arguments={"place": "delivery"}))
        listener = AgentClient(str(self.folder / "agent.sock"), timeout=STALL_SECONDS)
        listener.connect()
        self.addCleanup(listener.close)
        listener.subscribe(["des."])

        def heard(name, seconds=10):
            deadline = time.monotonic() + seconds
            while True:
                message = listener.receive(deadline=deadline)
                if message.get("event") == name:
                    return message["data"]

        band = lambda: next(r for r in self.des_model()["resources"] if r["key"] == "band")
        # A client declares a job that shares the stage's caption band, an
        # input, and the rules that take the band and give it back.
        for declaration in ({"kind": "job", "key": "wave", "label": "val", "group": "gost", "leaseMs": 1500},
                            {"kind": "input", "key": "go", "label": "kreni", "group": "gost"}):
            self.assertNotIn("error", endpoint(verb="declare", arguments=declaration, client="guest"))
        self.assertEqual(endpoint(verb="rules", arguments={"text": "wave.begin: go ⊗ band → wave\nwave.end: wave → band", "group": "gost"},
                                  client="guest")["problems"], [])
        self.assertEqual(endpoint()["clients"], ["guest"])
        # The controller starts the job as an event on the socket, and the
        # client reports the completion.
        posted = endpoint(verb="post", arguments={"key": "go", "data": {"hello": 1}})
        self.assertTrue(posted["started"])
        start = heard("des.start")
        self.assertEqual(start, {"as": "guest", "job": "wave", "part": {"id": posted["token"], "data": {"hello": 1}, "holds": ["band"]}})
        self.assertEqual(band()["holders"], ["val"])
        self.assertEqual(endpoint(verb="complete", arguments={"key": "wave", "token": start["part"]["id"]}), {"done": True})
        self.assertEqual(band()["idle"], 1)
        # A client that does not complete its job: the lease completes it.
        posted = endpoint(verb="post", arguments={"key": "go"})
        self.assertEqual(heard("des.start")["part"]["id"], posted["token"])
        timeout = heard("des.timeout", seconds=5)
        self.assertEqual((timeout["job"], timeout["part"]["id"]), ("wave", posted["token"]))
        self.assertEqual(band()["idle"], 1)
        # Several calls in one request are evaluated together; a bare batch is refused.
        self.assertIn("error", endpoint(verb="batch", arguments={"open": True}))
        answers = endpoint(calls=[{"verb": "post", "arguments": {"key": "go"}}, {"verb": "ask", "arguments": {"what": "idle", "key": "band"}}])["answers"]
        self.assertEqual((answers[0]["accepted"], answers[0]["started"], answers[1]["value"]), (True, False, True))
        self.assertEqual(heard("des.start")["part"]["id"], answers[0]["token"])
        self.assertEqual(endpoint(verb="complete", arguments={"key": "wave", "token": answers[0]["token"]}), {"done": True})
        # A new generation of the endpoint finds the client's registrations
        # under the controller's port; the client's job still runs, and its
        # completion through the new generation ends the lease.
        self.release_endpoint(endpoint)
        copy = self.folder / "party-des-next.so"
        shutil.copyfile(ENDPOINT, copy)
        endpoint = self.load_endpoint(copy)
        self.assertEqual(endpoint()["clients"], ["guest"])
        self.assertNotIn("error", endpoint(verb="declare", client="guest", arguments={"kind": "input", "key": "go", "label": "nastavi", "group": "gost"}))
        self.assertEqual(next(i for i in self.des_model()["inputs"] if i["key"] == "go")["label"], "nastavi")
        posted = endpoint(verb="post", arguments={"key": "go"})
        self.assertEqual(heard("des.start")["part"]["id"], posted["token"])
        self.assertEqual(endpoint(verb="complete", arguments={"key": "wave", "token": posted["token"]}), {"done": True})
        with self.assertRaises(TimeoutError):
            heard("des.timeout", seconds=2.5)
        self.assertEqual(band()["idle"], 1)
        # A client that leaves with a part in its job: the band returns.
        returned = self.des_model()["returnedResources"]
        self.assertTrue(endpoint(verb="post", arguments={"key": "go"})["started"])
        endpoint(verb="forget", client="guest")
        model = self.des_model()
        self.assertEqual((model["returnedResources"], band()["idle"], endpoint()["clients"]), (returned + 1, 1, []))
        self.assertFalse({"wave", "go", "wave.begin"} & {e["key"] for kind in ("jobs", "inputs", "rules") for e in model[kind]})

        # The endpoint installs its own engine while a delivery is on its way;
        # the part stays in its job, and the delivery finishes under the new
        # engine through the stage's callbacks.
        self.run_stage(runCommand="/robot VIV Na putu.", sender="test")
        self.eventually(lambda: any(d["kind"] == "VIV" for d in self.run_stage()["deliveries"]), "VIV did not set off")
        ids = lambda: {key: self.run_stage()["des"][key] for key in ("port", "engineObject")}
        before, part = ids(), next(j for j in self.des_model()["jobs"] if j["key"] == "arrive.VIV")["active"]
        engine = self.des_model()["engine"]
        installed = endpoint(install=True)
        # The endpoint contains the engine version run by the controller, so
        # it replaces that version with the same one.
        self.assertEqual((installed["installed"], installed["replaced"], installed["status"]["problems"]), (engine, engine, []))
        after = ids()
        self.assertEqual(after["port"], before["port"])
        self.assertNotEqual(after["engineObject"], before["engineObject"])
        self.assertEqual(next(j for j in self.des_model()["jobs"] if j["key"] == "arrive.VIV")["active"], part)
        self.assertIn("robot.VIV", self.run_stage()["des"]["held"])
        self.eventually(lambda: self.fired()["home.VIV"] == 1 and not self.run_stage()["deliveries"], "the delivery did not finish under the new engine", seconds=30)
        self.assert_des_consistent("after the engine was installed")
        self.release_endpoint(endpoint)

    def test_footprints_follow_the_pane_and_the_size_setting_and_not_the_motion(self):
        self.run_stage(stateFile=str(self.state_file))
        self.eventually(lambda: all(v > 0 for v in self.run_stage()["footprints"]["values"].values()), "the footprints were not measured")
        first, model = self.run_stage()["footprints"], self.des_model()
        # A delivery, the fleet's walk and turns and the robot's record do not
        # change the footprints, the attributes or the structure.
        self.magic("/robot VIV Pozdrav iz C-11!")
        self.eventually(lambda: any(d["kind"] == "VIV" for d in self.run_stage()["deliveries"]), "the delivery did not start")
        self.eventually(lambda: not any(d["kind"] == "VIV" for d in self.run_stage()["deliveries"]), "the delivery did not end", seconds=40)
        after = self.des_model()
        self.assertEqual(self.run_stage()["footprints"], first)
        self.assertEqual((after["attrs"], after["structure"]), (model["attrs"], model["structure"]))
        # The size setting changes the footprints, once.
        self.state["scene"]["graphicsScale"] = 1.5
        self.state["revision"] += 1
        self.write_state()
        self.eventually(lambda: self.run_stage()["footprints"]["values"]["VIV"] > first["values"]["VIV"], "graphicsScale did not change the footprint")
        bigger = self.run_stage()["footprints"]
        self.assertEqual(bigger["publications"], first["publications"] + len(first["values"]))
        self.assertGreater(self.des_model()["attrs"], model["attrs"])
        self.assertEqual(self.des_model()["structure"], after["structure"])

    def test_stage_refuses_and_the_controller_defers_the_render_executor(self):
        endpoint = self.client.request("snippet.load", {"path": str(ENDPOINT)})["moduleId"]

        def run(module, executor, request):
            started = self.client.request("snippet.run", {"moduleId": module, "executor": executor, "request": request})
            return self.client.wait_for_operation(started["operationId"], timeout=STALL_SECONDS)["data"]

        # The stage and the controller's endpoint declare the gui executor, so
        # the host refuses either under render at the request
        # (src/agent/declared_executor.h), and the stage is not built.
        for module in (self.module, endpoint):
            with self.assertRaises(ProtocolError) as refused:
                run(module, "render", {"stateFile": str(self.state_file)})
            self.assertIn("wrong_executor", str(refused.exception))
        self.assertNotIn("partyStage", {o.get("objectName") for o in self.client.request("object.list", {})})
        # The stage registers its guard. A call that reaches the controller
        # inside the cube's paint, as a render module's does (the drawing
        # probe's controller action under render), is served, but the engine
        # does not evaluate there: the reply says that the delivery has not
        # started and why, and the delivery starts from the event loop right
        # after.
        self.run_stage(stateFile=str(self.state_file))
        probe = self.drawing_probe()
        served = probe("render", {"action": "controller", "verb": "post",
                                  "arguments": {"key": "delivery", "data": {"text": "Iz iscrtavanja"}}})
        self.assertEqual(served["outcome"], "completed", served)
        answer = served["result"]["answer"]
        self.assertEqual((answer["accepted"], answer["started"]), (True, False), answer)
        self.assertIn("inside the cube's paint", answer["reason"])
        self.eventually(lambda: any(d["text"] == "Iz iscrtavanja" for d in self.run_stage()["deliveries"]), "the held-back delivery did not start")
        model = self.des_model()
        self.assertGreaterEqual(model["deferred"], 1)
        # By now the guard lets evaluation through, so guardReason (the reason
        # that applies now) is empty, and the refusal is kept as the last one,
        # with its time.
        self.assertIn("inside the cube's paint", model["lastRefusal"]["reason"])
        self.assertIsNone(model["held"])
        self.assertIn("partyStage", [guard["owner"] for guard in model["guards"]])
        self.assertEqual(run(endpoint, "gui", {})["outcome"], "completed")

    def drawing_probe(self):
        """Loads the drawing probe and returns a function that runs it under an
        executor and returns the finished operation's data."""
        probe = self.client.request("snippet.load", {"path": str(DRAWING_PROBE)})["moduleId"]

        def run(executor, request):
            started = self.client.request("snippet.run", {"moduleId": probe, "executor": executor, "request": request})
            return self.client.wait_for_operation(started["operationId"], timeout=STALL_SECONDS)["data"]

        return run

    def hide_the_cube_window(self, probe):
        """Hide the cube's window, so paints stop arriving and queued render
        work runs only in the frame forced by the cube through
        grabFramebuffer(); the window is shown again when the test ends."""
        self.assertEqual(probe("gui", {"action": "window", "shown": False})["outcome"], "completed")
        self.addCleanup(lambda: self.process.poll() is not None or probe("gui", {"action": "window", "shown": True}))

    def test_a_render_run_in_a_forced_frame_leaves_the_controller_and_the_stage_working(self):
        # This test covers a sequence that froze the controller: render work
        # runs in the frame forced by the cube while its window does not get
        # paints, grabFramebuffer() leaves the cube's context current with its
        # framebuffer bound, and every later call on the GUI thread then reads
        # as inside the cube's paint.
        self.run_stage(stateFile=str(self.state_file))
        probe = self.drawing_probe()
        self.hide_the_cube_window(probe)
        inside = probe("render", {})
        self.assertEqual(inside["outcome"], "completed", inside)
        reading = inside["result"]
        self.assertEqual(reading["drawingWidget"], "cubeView", reading)
        cube = next(w for w in reading["openglWidgets"] if w["name"] == "cubeView")
        self.assertFalse(cube["inPaintEvent"], "the window is hidden, so the render run ran in a forced frame")
        self.assertTrue(cube["paintingActive"], cube)

        after = probe("gui", {})
        self.assertEqual(after["outcome"], "completed", after)
        self.assertIsNone(after["result"]["drawingWidget"], after)
        self.assertEqual(after["result"]["controller"]["refusal"], "", after)
        self.assertEqual(self.des_model()["guardReason"], "")
        # A command to the stage under gui runs, and the host refuses the
        # stage under the render executor before the module runs, because the
        # stage's descriptor declares gui.
        self.run_stage()
        with self.assertRaises(ProtocolError) as refused:
            self.client.request("snippet.run", {"moduleId": self.module, "executor": "render",
                                                "request": {"stateFile": str(self.state_file)}})
        self.assertEqual(refused.exception.code, "wrong_executor")
        self.run_stage()

    def test_the_stages_own_effect_change_in_a_forced_frame_leaves_the_controller_working(self):
        # The stage puts render work on the cube by itself: a change of the
        # scene's effect triggers the Möbius module's action, and that action's
        # handler queues the install for the cube's next frame
        # (snippets/mobius_ring.cpp).
        def handover():
            # The stash returns an entry's bytes as base64, and handed_over
            # decodes them into the module's record.
            handed = handed_over(self.client, MOBIUS_NAME)
            return (handed or {}).get("record") or {}

        self.run_stage(stateFile=str(self.state_file))
        probe = self.drawing_probe()
        self.hide_the_cube_window(probe)
        # The handler uses the queue only while the cube's context is not
        # current on the GUI thread; while the context is current, the handler
        # installs at once.
        released = probe("gui", {"action": "releaseCurrentContext"})
        self.assertEqual(released["outcome"], "completed", released)
        before = probe("gui", {})["result"]
        self.assertFalse(next(w for w in before["openglWidgets"] if w["name"] == "cubeView")["contextCurrent"], before)
        self.assertFalse(handover().get("installed", False), "the ring is off before the effect changes")

        self.state["revision"] += 1
        self.state["scene"]["effect"] = 2
        self.write_state()
        # Only the queued callback installs the ring, and with the window
        # hidden the callback runs in the frame forced by the cube.
        self.eventually(lambda: handover().get("installed") is True, "the ring's queued install did not run")

        after = probe("gui", {})
        self.assertEqual(after["outcome"], "completed", after)
        self.assertIsNone(after["result"]["drawingWidget"], after)
        self.assertEqual(after["result"]["controller"]["refusal"], "", after)
        self.run_stage()

    def test_the_scene_effects_include_the_song_orbits(self):
        """The party state's scene.effect switches the cube's effects through
        their menu entries, and the song orbits read their own bit from the
        state. /efekt and a user's activation of an effect's menu entry ask the
        service for a set of effects by one path; a cube's effect asks for the
        ring style with it, and the orbits alone do not."""
        admin_token_file(self.folder).write_text("private-fixture-token")
        effects = json.loads((ROOT / "booth/plugins/scene-effects.json").read_text(encoding="utf-8"))["effects"]
        bits = {effect["action"]: 1 << index for index, effect in enumerate(effects)}
        sphere, ring, wireframe, orbits = (bits[name] for name in
                                           ("actionOrbitSphere", "actionMobiusRing", "actionWireframe", "actionSongOrbits"))
        self.assertEqual([effect["word"] for effect in effects], ["sfera", "möbius", "mreža", "orbite"])

        def checked(name):
            return self.client.request("object.get", {"objectName": name, "property": "checked"})

        def scene_effect(value):
            self.state["revision"] += 1
            self.state["scene"]["effect"] = value
            self.write_state()

        def posted(count):
            self.eventually(lambda: sum(a["action"] == "scene" for a in self.server.admin_actions) >= count,
                            "the effects did not reach the service")
            return [a["body"] for a in self.server.admin_actions if a["action"] == "scene"][count - 1]

        self.run_stage(stateFile=str(self.state_file))
        # The orbits' bit without their module: the stage applies the other
        # bits and reports the missing module where it reports the others.
        scene_effect(sphere | orbits)
        self.eventually(lambda: self.run_stage()["effect"] == sphere | orbits and checked("actionOrbitSphere"),
                        "the stage did not apply the sphere's bit beside the orbits'")
        self.assertEqual(self.run_stage()["effectError"], "Load scene modules for: actionSongOrbits")
        # With the module loaded, the orbits read their bit from the state, and
        # the module's menu entry shows it.
        module = self.client.request("snippet.load", {"path": str(BUILD / "agent_snippet_song_orbits.so")})["moduleId"]

        def run_orbits(**request):
            started = self.client.request("snippet.run", {"moduleId": module, "executor": "render", "request": request})
            finished = self.client.wait_for_operation(started["operationId"], timeout=STALL_SECONDS)["data"]
            self.assertEqual(finished["outcome"], "completed", finished)
            return finished["result"]

        self.assertTrue(run_orbits(stateFile=str(self.state_file))["on"])
        self.eventually(lambda: checked("actionSongOrbits") and self.run_stage()["effectError"] == "",
                        "the orbits' menu entry did not show the party state")
        scene_effect(ring | wireframe)
        self.eventually(lambda: not checked("actionOrbitSphere") and checked("actionMobiusRing") and checked("actionWireframe")
                        and not checked("actionSongOrbits") and not run_orbits(status=True)["on"],
                        "the effects did not follow the party state")

        # /efekt takes the whole set in words; a set of only the orbits keeps
        # the audio style.
        self.magic("/efekt orbite"); self.assertEqual(posted(1), {"effect": orbits})
        self.magic("/efekt sfera orbite"); self.assertEqual(posted(2), {"effect": sphere | orbits, "audioStyle": "ring"})
        self.magic("/efekt orbits, mreža"); self.assertEqual(posted(3), {"effect": orbits | wireframe, "audioStyle": "ring"})
        self.magic("/efekt sfera möbius mreža orbite")
        self.assertEqual(posted(4), {"effect": sphere | ring | wireframe | orbits, "audioStyle": "ring"})
        self.magic("/efekt ništa"); self.assertEqual(posted(5), {"effect": 0})
        self.magic("/efekt orbite zvijezde")
        self.assertIn("orbite", self.console_job("/efekt orbite zvijezde", "failed")["notice"])
        self.assertEqual(sum(a["action"] == "scene" for a in self.server.admin_actions), 5, "a refused set reached the service")

        # A menu entry's activation asks for the party state's set with that
        # effect switched over. While the service has not answered, the
        # entries show the asked set; afterwards they show the state, which
        # the fixture does not change.
        self.server.scene_reply_gate = gate = threading.Event()
        self.addCleanup(gate.set)
        self.client.request("action.trigger", {"objectName": "actionSongOrbits"})
        self.assertEqual(posted(6), {"effect": ring | wireframe | orbits, "audioStyle": "ring"})
        gate.set()
        self.eventually(lambda: self.run_stage()["effectAsked"] == -1, "the stage did not take the service's answer")
        gate.clear()
        self.client.request("action.trigger", {"objectName": "actionMobiusRing"})
        self.assertEqual(posted(7), {"effect": wireframe, "audioStyle": "ring"})
        self.assertEqual(self.run_stage()["effectAsked"], wireframe)
        # The stage applies the effects at each state it reads; the asked set
        # holds over a new state until the answer.
        scene_effect(ring | wireframe)
        self.eventually(lambda: self.run_stage()["revision"] == self.state["revision"], "the stage did not read the new state")
        self.assertFalse(checked("actionMobiusRing"), "the stage put the ring back before the service answered")
        gate.set()
        self.eventually(lambda: self.run_stage()["effectAsked"] == -1 and checked("actionMobiusRing"),
                        "the ring's entry did not show the party state after the answer")
        self.assertEqual(self.run_stage()["effect"], ring | wireframe)

    def magic(self, words, enter=True):
        """Types into the Magic box and, by default, presses Enter and waits for
        the command's reply (or, for "//" text, the sent message)."""
        runs = self.run_stage().get("commands", {}).get("runs", 0)
        self.set_text("partyMessage", words)
        if not enter:
            return self.run_stage()
        self.key("Return")
        if words.startswith("//"):
            self.eventually(lambda: self.composer_text() == "", "the message was not sent")
        else:
            self.eventually(lambda: self.run_stage()["commands"]["runs"] > runs, f"{words} did not finish")
        return self.run_stage()

    def console_job(self, line, state=None):
        """Return the latest console run of a command line once it reaches
        `state`."""
        def find():
            jobs = [j for j in self.run_stage()["console"]["jobs"] if j["line"] == line]
            return jobs[-1] if jobs and (state is None or jobs[-1]["state"] == state) else None
        self.eventually(lambda: find() is not None, f"{line} did not reach the console as {state or 'a run'}")
        return find()

    def test_postavi_lists_completes_and_sets_the_modules_settings(self):
        """/postavi lists every module's settings with their values, and
        key=value sets one through the same function as the command that
        changes it. Completion offers the keys, then the typed key's values,
        each row with a description of its effect, and /pomoć completes the
        name of the described command, with that command's help."""
        admin_token_file(self.folder).write_text("private-fixture-token")
        self.run_stage(stateFile=str(self.state_file))

        def settings():
            return {setting["key"]: setting for setting in self.run_stage()["commands"]["settings"]}

        def configured(count):
            self.eventually(lambda: sum(a["action"] == "configure" for a in self.server.admin_actions) >= count,
                            "the setting did not reach the service")
            return [a["body"] for a in self.server.admin_actions if a["action"] == "configure"][count - 1]

        keys = sorted(settings())
        self.assertEqual(keys, ["govor", "slike", "stihovi", "vicevi"])
        # The fixture's state has autoJokes off and leaves bookEnabled at its default.
        self.assertEqual((settings()["vicevi"]["value"], settings()["slike"]["value"]), ("isključeno", "uključeno"))
        listing = self.magic("/postavi ", enter=False)["commands"]
        self.assertEqual(listing["suggestions"], [f"/postavi {key}=" for key in keys])
        # Each key's row describes its setting and gives the setting's current
        # value.
        for key in keys:
            setting = settings()[key]
            self.assertEqual(listing["details"][f"/postavi {key}="], f"{setting['help']}. Sada {setting['value']}.")
        self.assertEqual(self.magic("/postavi vic", enter=False)["commands"]["suggestions"], ["/postavi vicevi="])
        self.key("Tab")
        self.eventually(lambda: self.composer_text() == "/postavi vicevi=", "Tab did not complete the key")
        values = self.run_stage()["commands"]
        self.assertEqual(values["suggestions"], ["/postavi vicevi=uključeno", "/postavi vicevi=isključeno"])
        # A value row describes the setting, and the row of the current value
        # also says that the setting already has it.
        jokes = settings()["vicevi"]["help"]
        self.assertEqual(values["details"], {"/postavi vicevi=uključeno": jokes,
                                             "/postavi vicevi=isključeno": f"{jokes}. Već je isključeno."})
        self.assertEqual(self.magic("/postavi vicevi=u", enter=False)["commands"]["suggestions"], ["/postavi vicevi=uključeno"])

        self.magic("/postavi vicevi=uključeno")
        self.assertEqual(configured(1), {"autoJokes": True})
        self.assertEqual(self.console_job("/postavi vicevi=uključeno", "ok")["notice"], "Pozornica opet sama ubaci vic kad je tiho.")
        # An alias and a space work as well as the key and "=".
        self.magic("/postavi jokes off")
        self.assertEqual(configured(2), {"autoJokes": False})
        self.magic("/postavi slike=isključeno")
        self.assertEqual(configured(3), {"bookEnabled": False})
        self.assertEqual(self.console_job("/postavi slike=isključeno", "ok")["notice"], "Fotografije su isključene.")
        # /govor and /postavi govor change speech through the same function.
        self.magic("/postavi govor=uključeno")
        self.assertEqual(configured(4), {"speechEnabled": True})
        self.assertEqual(self.console_job("/postavi govor=uključeno", "ok")["notice"], "Govor je uključen.")
        # The lyrics switch is the stage's own and changes without the service.
        self.magic("/postavi stihovi=uključeno")
        self.eventually(lambda: settings()["stihovi"]["value"] == "uključeno", "/postavi stihovi did not open the lyrics")
        self.magic("/postavi stihovi=isključeno")
        self.eventually(lambda: settings()["stihovi"]["value"] == "isključeno", "/postavi stihovi did not close the lyrics")

        # A value outside the switch and an unknown key are refused, and the
        # refusals give the reason.
        self.magic("/postavi vicevi=možda")
        self.assertEqual(self.console_job("/postavi vicevi=možda", "failed")["notice"], "vicevi: upiši uključeno ili isključeno.")
        self.magic("/postavi boja=plava")
        self.assertEqual(self.console_job("/postavi boja=plava", "failed")["notice"],
                         "Nema postavke boja. Postavke: " + ", ".join(keys) + ".")
        self.assertEqual(len([a for a in self.server.admin_actions if a["action"] == "configure"]), 4, "a refused setting reached the service")
        # Without arguments, /postavi lists every setting with its current
        # value and its possible values.
        self.magic("/postavi")
        listed = self.console_job("/postavi", "ok")
        self.assertEqual([o["text"].split(" = ")[0] for o in listed["output"] if o["kind"] == "info"], keys)
        self.assertIn("stihovi = isključeno   (uključeno|isključeno)   Stihovi trenutne pjesme", [o["text"] for o in listed["output"]])

        words = self.run_stage()["commands"]["words"]
        described = self.magic("/pomoć pos", enter=False)["commands"]
        self.assertEqual(sorted(described["suggestions"]), sorted(f"/pomoć {word}" for word in words if word.startswith("pos")))
        # Each word offered by /pomoć shows its own command's help, and not
        # the help of /pomoć.
        self.assertTrue(described["details"]["/pomoć postavi"].startswith("Postavke modula"), described["details"])
        self.assertIn("/pomoć postavi", self.magic("/pomoć pos", enter=False)["commands"]["suggestions"])

    def test_magic_box_commands_list_complete_and_run(self):
        admin_token_file(self.folder).write_text("private-fixture-token")
        self.state["nowPlaying"]["uid"] = "fixture-occurrence"
        self.write_state()
        self.run_stage(stateFile=str(self.state_file))
        listed = self.magic("/", enter=False)["commands"]
        self.assertTrue(listed["mode"])
        for name in ("/posveta ", "/reci ", "/govor ", "/natpis ", "/robot ", "/odbrojavanje ", "/scena ", "/motiv ", "/pomoć "):
            self.assertIn(name, listed["suggestions"])
        # /postavi takes an argument, so it completes with a space; its alias
        # /postavke completes to itself.
        self.assertEqual(self.magic("/pos", enter=False)["commands"]["suggestions"],
                         ["/posveta ", "/postavi ", "/postavke"])
        # Diacritics are optional, and an alias completes to itself.
        # /pomoć takes an optional command name, so it completes with a space.
        self.assertEqual(self.magic("/pomoc", enter=False)["commands"]["suggestions"], ["/pomoć "])
        self.assertEqual(self.magic("/say", enter=False)["commands"]["suggestions"], ["/say"])
        # The Spotify switch is live on Ctrl+Tab, so plain Tab stays with completion.
        # A stub helper only records that the stage asked for the switch.
        switch, marker = self.folder / "record-switch.py", self.folder / "switch-requested"
        switch.write_text("import pathlib, sys\n"
                          "pathlib.Path(sys.argv[sys.argv.index('--data') + 1], 'switch-requested').write_text(sys.argv[1])\n")
        self.run_stage(windowToggle={"program": sys.executable, "script": str(switch),
                                     "socket": str(self.folder / "unused.sock"), "data": str(self.folder)})
        self.magic("/pos", enter=False); self.key("Tab")
        self.eventually(lambda: self.composer_text() == "/posveta ", "Tab did not complete the command")
        self.assertFalse(marker.exists(), "plain Tab switched to Spotify")
        self.key("ctrl+Tab")
        self.eventually(marker.exists, "Ctrl+Tab did not request the Spotify switch")
        self.assertEqual(marker.read_text(), "spotify")
        self.assertEqual(self.composer_text(), "/posveta ", "Ctrl+Tab changed the draft")

        def acted(action, count=1):
            self.eventually(lambda: sum(a["action"] == action for a in self.server.admin_actions) >= count,
                            f"/{action} did not reach the service")
            return [a for a in self.server.admin_actions if a["action"] == action][count - 1]

        self.magic("/natpis Bok, laboratorij!")
        cue = acted("cue")
        self.assertEqual(cue["body"]["text"], "Bok, laboratorij!")
        self.assertEqual(cue["operator"], "qtra-native")
        # A success is reported in the console, not in a bubble over it.
        self.assertEqual(self.console_job("/natpis Bok, laboratorij!", "ok")["notice"], "Natpis je na ekranu.")
        self.assertNotEqual(self.run_stage()["panelNotice"], "Natpis je na ekranu.")
        self.assertEqual(self.composer_text(), "", "a completed command stayed in the box")

        status = self.magic("/posveta Ova je za C-11")
        # Speech is off, so the voice is out of service: the controller refuses
        # the speech job, the mixer does not get a request, and the words go on
        # screen.
        self.assertEqual(acted("cue", 2)["body"], {"text": "Posveta: Ova je za C-11"})
        self.assertFalse([a for a in self.server.admin_actions if a["action"] == "speak"], "a line reached the mixer while speech is off")
        self.assertIn("voice", status["des"]["outOfService"])
        # EagleRed is free and brings the dedication.
        self.assertEqual(status["delivery"], {**status["delivery"], "kind": "EagleRed", "text": "Ova je za C-11"})
        dedication = self.console_job("/posveta Ova je za C-11", "ok")
        self.assertEqual(dedication["notice"], "Tekst je na ekranu, bez izgovora: govor nije dostupan.")
        # The run lists the missing resource.
        self.assertIn({"kind": "missing", "text": "govor"}, dedication["output"])

        self.magic("/scena laseri"); self.assertEqual(acted("scene")["body"], {"mode": "laser"})
        self.magic("/efekt sfera möbius"); self.assertEqual(acted("scene", 2)["body"], {"effect": 3, "audioStyle": "ring"})
        self.magic("/motiv koktel")
        self.assertEqual(acted("scene", 3)["body"], {"songVisual": {"trackUid": "fixture-occurrence", "theme": "cocktail"}})
        self.magic("/govor uključi"); self.assertEqual(acted("configure")["body"], {"speechEnabled": True})
        self.assertEqual(self.console_job("/govor uključi", "ok")["notice"], "Govor je uključen.")
        # Once the service's state says speech is on, the voice is in service
        # and a line is a job: one request to the mixer, with its caption.
        self.state["speech"] = {"available": True, "enabled": True}
        self.write_state()
        self.eventually(lambda: "voice" not in self.run_stage()["des"]["outOfService"], "the voice did not come into service")
        self.magic("/reci Dobro došli")
        spoken = acted("speak")
        self.assertEqual((spoken["body"]["text"], spoken["body"]["caption"]), ("Dobro došli", True))
        said = self.console_job("/reci Dobro došli", "ok")
        self.assertTrue(said["notice"].startswith("Tekst je na ekranu, bez izgovora: Croatian speech"), said)
        self.assertIn({"kind": "missing", "text": "govor"}, said["output"])
        del self.state["speech"]
        self.write_state()
        self.eventually(lambda: "voice" in self.run_stage()["des"]["outOfService"], "the voice stayed in service")

        before = len(self.server.admin_actions)
        status = self.magic("/xyz")
        self.assertEqual(status["panelNotice"], "Nepoznata naredba /xyz. Upiši / za popis.")
        self.assertEqual(self.composer_text(), "/xyz", "an unknown command cleared the draft")
        status = self.magic("/energija 400")
        self.assertEqual(status["panelNotice"], "Energija je broj od 0 do 100.")
        self.assertEqual(len(self.server.admin_actions), before, "a rejected command reached the service")

        # A number in a range is the number itself or a step from the current
        # value. The box offers a step each way and the range's two ends, each
        # with its resulting value, but it does not offer a list of sample
        # values. The fixture's scene has an energy of .7 and does not set a
        # size, so the robots are at a scale of 1, and that is 25 % of the
        # largest.
        sizes = self.magic("/veličina ", enter=False)["commands"]
        self.assertEqual(sizes["suggestions"], ["/veličina +5", "/veličina -5", "/veličina 100", "/veličina 10"])
        self.assertEqual(sizes["details"], {"/veličina +5": "Veći roboti: 30 %", "/veličina -5": "Manji roboti: 20 %",
                                            "/veličina 100": "Najveći: 100 %", "/veličina 10": "Najmanji: 10 %"})
        self.assertEqual(self.magic("/veličina +", enter=False)["commands"]["suggestions"], ["/veličina +5"])
        # The status lists each number command's range with its current value,
        # before anything is typed into the box.
        ranges = self.run_stage()["commands"]["ranges"]
        self.assertEqual(ranges["veličina"], {"smallest": 10, "largest": 100, "step": 5, "now": "25 %"})
        self.assertEqual(ranges["energija"], {"smallest": 0, "largest": 100, "step": 10, "now": "70"})
        self.assertEqual(self.magic("/energija ", enter=False)["commands"]["suggestions"],
                         ["/energija +10", "/energija -10", "/energija 100", "/energija 0"])
        # scenes() lists the scene actions sent by the size and energy
        # commands. The earlier scene actions in this test (/scena, /motiv)
        # contain words, and scenes() leaves them out.
        scenes = lambda: [{key: round(value, 6) for key, value in a["body"].items()}
                          for a in self.server.admin_actions if a["action"] == "scene"
                          and all(isinstance(value, (int, float)) for value in a["body"].values())]
        sent = len(scenes())
        # The fixture's service does not change the state file, so every step
        # starts from 25 % and from an energy of 70.
        for line in ("/veličina 100", "/veličina 50 %", "/veličina +", "/veličina \u22127", "/veličina -100", "/veličina +1000",
                     "/energija -", "/energija +100"):
            self.magic(line)
        self.assertEqual(scenes()[sent:], [{"graphicsScale": 4}, {"graphicsScale": 2}, {"graphicsScale": 1.2}, {"graphicsScale": .72},
                                           {"graphicsScale": .4}, {"graphicsScale": 4}, {"energy": .6}, {"energy": 1}])
        self.assertEqual(self.console_job("/veličina 100", "ok")["notice"], "Roboti su na 100 %.")
        before = len(self.server.admin_actions)
        for refused in ("/veličina 101", "/veličina 9", "/veličina veliki", "/veličina +x"):
            self.assertEqual(self.magic(refused)["panelNotice"], "Veličina je postotak od 10 do 100.", refused)
        self.assertEqual(len(self.server.admin_actions), before, "a refused size reached the service")

        status = self.magic("/robot VIV Pozdrav iz C-11!")
        self.assertEqual(status["delivery"], {**status["delivery"], "kind": "VIV", "text": "Pozdrav iz C-11!"})
        self.assertEqual(self.console_job("/robot VIV Pozdrav iz C-11!", "ok")["notice"], "VIV je krenuo.")
        # VIV is on the lane now, so a second message for VIV waits for VIV:
        # the run stays open, and its progress line reports the wait.
        self.set_text("partyMessage", "/robot VIV Opet ja"); self.key("Return")
        self.eventually(lambda: {"kind": "progress", "text": "čeka: VIV"} in self.console_job("/robot VIV Opet ja")["output"],
                        "a message for a busy robot did not give the reason for its wait")
        waiting = self.run_stage()
        self.assertEqual(self.console_job("/robot VIV Opet ja")["state"], "running")
        self.assertEqual(waiting["des"]["waiting"], {"call.VIV": 1})
        self.assertIn("robot.VIV", waiting["des"]["held"])
        self.assertEqual(waiting["delivery"]["text"], "Pozdrav iz C-11!", "a waiting delivery showed as started")
        status = self.magic("/odbrojavanje 3 REFREN!")
        self.assertEqual(status["countdown"], {"active": True, "seconds": 3, "finale": "REFREN!"})
        short = status["countdownCard"]["pixels"]
        # Long finale words shrink and wrap so that they stay inside their card,
        # and the card stays inside the repainted countdown area, so the words
        # are not cut off.
        status = self.magic("/odbrojavanje 1 SRETAN ROĐENDAN, STJEPANE!")
        card = status["countdownCard"]

        def inside(inner, outer):
            return (inner[0] >= outer[0] - .5 and inner[1] >= outer[1] - .5
                    and inner[0] + inner[2] <= outer[0] + outer[2] + .5 and inner[1] + inner[3] <= outer[1] + outer[3] + .5)

        self.assertTrue(inside(card["words"], card["band"]), card)
        self.assertTrue(inside(card["band"], card["area"]), card)
        self.assertLess(card["pixels"], short, "the long finale kept the short one's size")

        # "//" sends text that starts with a slash to the DJ as a message.
        self.magic("//shrug")
        self.eventually(lambda: any(m.get("text") == "/shrug" for m in self.server.messages), "the escaped message was not sent")

        # Declared commands come from a watched file; saving it replaces them.
        declared = self.folder / "magic-commands.json"
        declared.write_text(json.dumps({"commands": [{"name": "proba", "help": "Probna naredba", "usage": "[ime]",
            "steps": [{"run": "/natpis Iz datoteke {args}"}, {"caption": "Pozdrav, {sender}", "seconds": 4}]}]}))
        self.run_stage(commandsFile=str(declared))
        self.assertIn("/proba ", self.magic("/pro", enter=False)["commands"]["suggestions"])
        self.magic("/proba Ana")
        texts = lambda: [a["body"].get("text") for a in self.server.admin_actions if a["action"] == "cue"]
        self.eventually(lambda: {"Iz datoteke Ana", "Pozdrav, Laptop"} <= set(texts()), "declared steps did not run")
        declared.write_text(json.dumps({"commands": [{"name": "proba2", "steps": [{"caption": "Druga"}]}]}))
        self.eventually(lambda: {"proba2"} == {c["name"] for c in self.run_stage()["magicCommands"]["commands"]
                                               if c["owner"] == "partyCommandsFile"}, "the edited file did not replace its commands")
        declared.write_text(json.dumps({"commands": [{"name": "loše ime", "steps": []}]}))
        self.eventually(lambda: "ime bez razmaka" in self.run_stage()["magicCommands"]["error"], "an invalid declaration was accepted")
        # The agent can declare commands through the run request too.
        result = self.run_stage(commands=[{"name": "agent", "steps": [{"caption": "Od agenta"}]}])
        self.assertNotIn("commandsError", result)
        self.assertIn({"name": "agent", "names": ["agent"], "words": ["agent"], "group": "Agent", "owner": "partyCommandsAgent"},
                      result["magicCommands"]["commands"])
        self.assertIn("admin smije", self.run_stage(commands=[{"name": "x", "steps": [{"admin": "skip"}]}])["commandsError"])

    def test_a_double_click_runs_a_row_that_leaves_a_whole_command(self):
        # A row is whole when choosing it completes the command: a command
        # without an argument, a choice without further choices, or a command
        # typed with its argument. A double click on a whole row runs it; on
        # any other row a double click acts as two clicks. The steps show
        # captions, and captions go through the private local DJ connection.
        admin_token_file(self.folder).write_text("private-fixture-token")
        declared = self.folder / "magic-commands.json"
        declared.write_text(json.dumps({"commands": [
            {"name": "cijela", "help": "Bez argumenta", "steps": [{"caption": "Cijela"}]},
            {"name": "biraj", "help": "S izborom", "choices": ["prvi", "drugi"], "steps": [{"caption": "Izbor {args}"}]},
            {"name": "upiši", "help": "S tekstom", "usage": "<tekst>", "steps": [{"caption": "Tekst {args}"}]}]}))
        windows = subprocess.check_output(["xdotool", "search", "--onlyvisible", "--pid", str(self.process.pid)],
                                          env=self.environment, text=True).splitlines()
        window = windows[-1]
        subprocess.run(["xdotool", "windowsize", "--sync", window, "2200", "1400"], env=self.environment, check=True)
        self.run_stage(stateFile=str(self.state_file), commandsFile=str(declared), fullscreen=False)
        subprocess.run(["xdotool", "windowfocus", window], env=self.environment, check=True)
        commands = lambda words: self.magic(words, enter=False)["commands"]
        self.assertEqual(commands("/cij")["whole"], ["/cijela"])
        self.assertEqual(commands("/bir")["whole"], [], "a command that takes a choice was whole by its name alone")
        self.assertEqual(commands("/upi")["whole"], [], "a command that takes a text was whole by its name alone")
        self.assertEqual(commands("/biraj ")["whole"], ["/biraj prvi", "/biraj drugi"])
        self.assertEqual(commands("/upiši ")["whole"], [], "a command was whole without the text it takes")
        self.assertEqual(commands("/upiši bok")["whole"], ["/upiši bok"])
        # /postavi offers a key and then its values: the key leads on, a value does not.
        setting = next(entry for entry in self.run_stage()["commands"]["settings"] if entry["values"])
        self.assertNotIn(f"/postavi {setting['key']}=", commands("/postavi ")["whole"], "a setting's key was whole before its value")
        values = commands(f"/postavi {setting['key']}=")
        self.assertTrue(values["suggestions"])
        self.assertEqual(values["whole"], values["suggestions"])

        runs = lambda: self.run_stage()["commands"]["runs"]
        def double_click_first_row(between=60):
            x, y = self.popup_point()
            subprocess.run(["xdotool", "mousemove", "--sync", "--window", window, str(x), str(y)], env=self.environment, check=True)
            subprocess.run(["xdotool", "click", "--repeat", "2", "--delay", str(between), "1"], env=self.environment, check=True)

        # Double-click a choice. The first click puts the choice into the box,
        # the box then lists the one row left, and the popup shrinks down
        # towards the box, out from under the pointer. The second press, 250 ms
        # later and within Qt's 400 ms double-click interval, lands on the
        # transcript above the popup, and the double click runs the row under
        # the first press.
        before = runs()
        self.assertEqual(commands("/biraj ")["suggestions"][0], "/biraj prvi")
        double_click_first_row(between=250)
        self.eventually(lambda: runs() == before + 1, "a double click on a choice did not run it")
        self.assertEqual(self.run_stage()["commands"]["last"]["line"], "/biraj prvi")
        self.eventually(lambda: self.composer_text() == "", "the box kept a command that ran")

        # Double-click a command that takes no argument, typed as part of its
        # name.
        before = runs()
        self.assertEqual(commands("/cij")["suggestions"], ["/cijela"])
        double_click_first_row()
        self.eventually(lambda: runs() == before + 1, "a double click on a command without an argument did not run it")
        self.assertEqual(self.run_stage()["commands"]["last"]["line"], "/cijela")

        # A double click on a name that still takes a text completes the name
        # and does not run the command.
        before = runs()
        self.assertEqual(commands("/upi")["suggestions"], ["/upiši "])
        double_click_first_row()
        time.sleep(1)
        self.assertEqual(runs(), before, "a double click ran a command without the text it takes")
        self.assertTrue(self.composer_text().startswith("/upiši"), "the double click did not complete the name")

    def test_magic_box_rows_open_once_under_a_still_pointer(self):
        # The test declares two commands whose help takes several lines.
        # Opening one moves the rows under the pointer, and that movement must
        # not count as pointing at the other row. The popup opens the row under
        # the pointer once, eases to it and stays. The pointer goes to the
        # second row: the keyboard selection rests on the first, and a pointer
        # resting on the selection's row leaves the selection's rest in charge
        # (MagicList::rest), so only the second row opens by the pointer.
        long_help = ("Ova naredba ima dugačak opis koji se ne može smjestiti u jedan redak, pa se otvara na više "
                     "redaka kad se na nju zastane, i ostaje otvorena dok se pokazivač ne pomakne.")
        declared = self.folder / "magic-commands.json"
        declared.write_text(json.dumps({"commands": [
            {"name": "dugaprva", "help": long_help, "steps": [{"caption": "Prva"}]},
            {"name": "dugadruga", "help": long_help + " Druga ima još jednu rečenicu.", "steps": [{"caption": "Druga"}]}]}))
        windows = subprocess.check_output(["xdotool", "search", "--onlyvisible", "--pid", str(self.process.pid)],
                                          env=self.environment, text=True).splitlines()
        window = windows[-1]
        subprocess.run(["xdotool", "windowsize", "--sync", window, "2200", "1400"], env=self.environment, check=True)
        self.run_stage(stateFile=str(self.state_file), commandsFile=str(declared), fullscreen=False)
        subprocess.run(["xdotool", "windowfocus", window], env=self.environment, check=True)
        suggestions = self.magic("/duga", enter=False)["commands"]["suggestions"]
        self.assertEqual(len(suggestions), 2)
        expanded = lambda: self.run_stage()["commands"].get("expanded") or {}
        # The selection's rest opens the first row and the panel unfolds
        # upwards with it; the rows can be pointed at once they stop moving.
        self.eventually(lambda: expanded().get("row") == suggestions[0] and expanded().get("by") == "selection"
                        and not expanded().get("opening"), "the selected row did not open")

        # Move the pointer to the second row and hold it still.
        box = self.run_stage()["text"]["boxes"]["popup.2.name"]["box"]
        x, y = self.popup_point(int(box[1] + box[3] / 2))
        subprocess.run(["xdotool", "mousemove", "--sync", "--window", window, str(x), str(y)], env=self.environment, check=True)
        subprocess.run(["xdotool", "mousemove", "--sync", "--window", window, str(x + 2), str(y)], env=self.environment, check=True)
        self.eventually(lambda: expanded().get("by") == "pointer" and expanded().get("level") == 1 and not expanded().get("opening"),
                        "the pointed row did not open")
        first = expanded()["row"]
        self.assertEqual(first, suggestions[1], "the pointer opened another row than the one it points at")
        # While the pointer is held still for longer than two rests and two
        # eases, the open row stays.
        seen = set()
        deadline = time.monotonic() + 4
        while time.monotonic() < deadline:
            seen.add(expanded().get("row")); time.sleep(.1)
        self.assertEqual(seen, {first}, "the open row changed under a still pointer")

        # The pointer leaves, and the selection's row opens again after its
        # rest. The keyboard then moves the selection: after its rest the other
        # row opens while the first closes, in one motion, and the selection's
        # row stays.
        subprocess.run(["xdotool", "mousemove", "--sync", "--window", window, "40", "40"], env=self.environment, check=True)
        self.eventually(lambda: expanded().get("row") == suggestions[0] and not expanded().get("opening"),
                        "the selection's row did not open again after the pointer left")
        self.key("Down")
        rows = []
        deadline = time.monotonic() + 4
        while time.monotonic() < deadline:
            rows.append(expanded().get("row")); time.sleep(.05)
        changes = [b for a, b in zip(rows, rows[1:]) if a != b]
        self.assertLessEqual(len(changes), 1, f"the open row changed more than once: {rows}")
        self.assertFalse(expanded().get("opening"), "the rows were still moving")

    def test_console_multiplexes_runs_with_the_conversation(self):
        admin_token_file(self.folder).write_text("private-fixture-token")
        declared = self.folder / "magic-commands.json"
        declared.write_text(json.dumps({"commands": [
            {"name": "proba", "steps": [{"run": "/ispiši prvi {args}"}, {"caption": "Drugi", "seconds": 3}]},
            {"name": "petlja", "steps": [{"run": "/petlja"}]}]}))
        self.run_stage(stateFile=str(self.state_file), commandsFile=str(declared))
        console = lambda: self.run_stage()["console"]
        transcript = lambda: self.client.request("object.get", {"objectName": "partyChat", "property": "plainText"})
        self.assertTrue(console()["attached"])

        # Runs and messages share one transcript, in chronological order.
        self.magic("/natpis Bok")
        self.console_job("/natpis Bok", "ok")
        self.set_text("partyMessage", "Pozdrav, DJ!"); self.key("Return")
        self.eventually(lambda: any(m.get("text") == "Pozdrav, DJ!" for m in self.server.messages), "the message was not sent")
        self.server.messages.append({"id": 77, "role": "assistant", "name": "DJ", "text": "Evo konfeta.", "createdAt": int(time.time() * 1000)})
        self.eventually(lambda: "Evo konfeta." in transcript(), "the DJ reply did not reach the transcript")
        words = transcript()
        self.assertLess(words.index("/natpis Bok"), words.index("Pozdrav, DJ!"))
        self.assertLess(words.index("Pozdrav, DJ!"), words.index("Evo konfeta."))
        self.assertIn("Natpis je na ekranu.", words)

        # A declared command reports each step; the command run by a step is
        # nested under the step, and the declared run answers after its last
        # step.
        self.magic("/proba Ana")
        parent = self.console_job("/proba Ana", "ok")
        self.assertEqual(parent["notice"], "Svi koraci su gotovi (2).")
        steps = [line["text"] for line in parent["output"]]
        self.assertIn("korak 1/2: /ispiši prvi Ana", steps)
        self.assertIn("korak 2/2: natpis „Drugi”", steps)
        child = next(j for j in console()["jobs"] if j["parent"] == parent["id"])
        self.assertEqual((child["line"], child["depth"], child["output"]), ("/ispiši prvi Ana", 1, [{"kind": "info", "text": "prvi Ana"}]))

        # A command that runs itself stops at the depth limit.
        self.magic("/petlja")
        self.eventually(lambda: any("dublje od 6" in j["notice"] for j in console()["jobs"]), "the loop did not stop at the depth limit")
        loop = [j for j in console()["jobs"] if j["line"] == "/petlja"]
        self.assertEqual(sorted(j["depth"] for j in loop), list(range(8)))
        self.assertEqual(next(j for j in loop if j["parent"] == 0)["state"], "failed")
        self.assertEqual(self.client.request("hello", {})["pid"], self.process.pid)

        # /ponovi runs the last command again, nested under its own run.
        self.magic("/ispiši zadnje")
        self.magic("/ponovi")
        again = self.console_job("/ponovi", "ok")
        self.assertTrue(any(j["parent"] == again["id"] and j["line"] == "/ispiši zadnje" for j in console()["jobs"]))

        # Up in the empty box walks back through typed commands; Down returns.
        self.assertEqual(self.composer_text(), "")
        self.key("Up"); self.eventually(lambda: self.composer_text() == "/ponovi", "Up did not recall the last command")
        self.key("Up"); self.eventually(lambda: self.composer_text() == "/ispiši zadnje", "Up did not reach the older command")
        self.key("Down"); self.eventually(lambda: self.composer_text() == "/ponovi", "Down did not return")
        self.key("Down"); self.eventually(lambda: self.composer_text() == "", "Down did not restore the empty draft")

        # The console view hides the conversation and counts the hidden
        # messages.
        self.magic("/prikaz konzola")
        self.server.messages.append({"id": 78, "role": "assistant", "name": "DJ", "text": "Skrivena poruka", "createdAt": int(time.time() * 1000)})
        self.eventually(lambda: console()["unseenMessages"] == 1, "a hidden message was not counted")
        self.assertIn("(samo konzola, skrivenih poruka: 1)", console()["presence"])
        self.assertNotIn("Skrivena poruka", transcript())
        self.magic("/prikaz sve")
        self.eventually(lambda: "Skrivena poruka" in transcript(), "the conversation did not come back")

        # /očisti clears the console rows and keeps the conversation.
        self.magic("/očisti")
        self.assertEqual([j["line"] for j in console()["jobs"]], ["/očisti"])
        self.assertIn("Pozdrav, DJ!", transcript())
        self.assertNotIn("/natpis Bok", transcript())

        # The DJ agent runs commands through the stage under its own name.
        job = self.run_stage(runCommand="/ispiši od agenta", sender="DJ")["commandJob"]
        run = next(j for j in console()["jobs"] if j["id"] == job)
        self.assertEqual((run["sender"], run["state"], run["output"]), ("DJ", "ok", [{"kind": "info", "text": "od agenta"}]))

        # Editing the commands file notes what came and what went.
        declared.write_text(json.dumps({"commands": [{"name": "nova", "steps": [{"caption": "Nova"}]}]}))
        self.eventually(lambda: any(n.startswith("⊕ datoteka: /nova (") for n in console()["notes"]), "a new command was not noted")
        self.assertTrue(any(n.startswith("⊖ datoteka: /petlja, /proba (") for n in console()["notes"]), console()["notes"])

        # The console outlives a reload of the stage module.
        before = [j["id"] for j in console()["jobs"]]
        self.run_stage(restore=True)
        self.run_stage(stateFile=str(self.state_file))
        self.assertEqual([j["id"] for j in console()["jobs"]], before)

    def test_cursor_scope_covers_tooltips_dynamic_roles_and_release(self):
        # All pointer input stays on the fixture's Xvfb and host process;
        # observe the native bitmap rather than a QCursor cache. A widget's
        # tooltip opens inside the stage window (StageToolTip), next to the
        # pointer, and Qt does not open a tooltip window of its own.
        windows = subprocess.check_output(["xdotool", "search", "--onlyvisible", "--pid", str(self.process.pid)],
                                          env=self.environment, text=True).splitlines()
        self.assertTrue(windows)
        window = windows[-1]
        subprocess.run(["xdotool", "windowsize", "--sync", window, "2200", "1400"],
                       env=self.environment, check=True)
        subprocess.run(["xdotool", "mousemove", "--sync", "--window", window, "400", "400"],
                       env=self.environment, check=True)
        baseline = self.cursor_image()
        self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        subprocess.run(["xdotool", "windowfocus", window], env=self.environment, check=True)
        self.eventually(lambda: self.client.request("object.get", {"objectName": "mainWindow", "property": "isActiveWindow"}),
                        "the private tooltip owner never became active")
        self.run_stage(composerDraft={"text": "Sačuvaj pokazivač i ovu skicu.", "cursor": 12, "anchor": 4})
        original = self.editor_draft()
        self.eventually(lambda: self.run_stage()["playbackControl"]["bounds"][2] > 0, "private header never painted")

        def move_widget(name):
            objects = self.client.request("object.list", {})
            by_id = {item["id"]: item for item in objects}
            item = next(item for item in objects if item.get("objectName") == name)
            width = self.client.request("object.get", {"id": item["id"], "property": "width"})
            height = self.client.request("object.get", {"id": item["id"], "property": "height"})
            x, y = width // 2, height // 2
            while item.get("objectName") != "mainWindow":
                x += self.client.request("object.get", {"id": item["id"], "property": "x"}) or 0
                y += self.client.request("object.get", {"id": item["id"], "property": "y"}) or 0
                item = by_id[item["parentId"]]
            subprocess.run(["xdotool", "mousemove", "--sync", "--window", window, str(x), str(y)],
                           env=self.environment, check=True)
            return x, y

        def large():
            image = self.cursor_image()
            return image["width"] == 48 and image["height"] == 48 and image["opaque"] > 100

        # A field whose role changes at run time must keep its text cursor's
        # shape and size.
        move_widget("partyMessage")
        self.eventually(lambda: large() and self.cursor_image()["hotspot"] == [24, 24],
                        "the editor's actual text cursor was not applied after the hover event")
        visible = lambda: set(subprocess.check_output(["xdotool", "search", "--onlyvisible", "--pid", str(self.process.pid)],
                                                      env=self.environment, text=True).splitlines())
        before = visible()
        shows = self.run_stage()["tooltip"]["shows"]
        px, py = move_widget("partyDjOnlineBadge")
        self.eventually(lambda: self.run_stage()["tooltip"]["shown"], "the stage window's tooltip never opened")
        tip = self.run_stage()["tooltip"]
        # The tooltip shows the badge's toolTip property, and the stage keeps
        # that property current.
        expected = self.client.request("object.get", {"objectName": "partyDjOnlineBadge", "property": "toolTip"})
        self.assertEqual((tip["text"], tip["owner"], tip["shows"], tip["qtWindows"]),
                         (expected, "partyDjOnlineBadge", shows + 1, 0), tip)
        x, y, w, h = tip["box"]
        width, height = tip["window"]
        self.assertTrue(0 <= x and 0 <= y and x + w <= width and y + h <= height, f"the tooltip left the window: {tip}")
        # The tooltip opens next to the pointer: below the drawn cursor, or
        # above it at the window's bottom.
        self.assertTrue(x <= px <= x + w or abs(x - px) < 80, tip)
        self.assertTrue(py < y < py + 80 or py - h - 40 < y < py, f"the tooltip is not next to the pointer at {px},{py}: {tip}")
        self.assertTrue(tip["fit"]["fits"], tip)
        self.assertEqual(visible() - before, set(), "Qt opened a tooltip window")
        self.eventually(large, "tooltip hover reverted the native cursor")
        # The tooltip does not take pointer input, so over it the pointer keeps
        # the cursor of what lies below.
        subprocess.run(["xdotool", "mousemove", "--sync", "--window", window, str(x + w // 2), str(y + h // 2)],
                       env=self.environment, check=True)
        self.eventually(large, "the pointer over the tooltip used a small cursor")
        # Leaving the stage's window closes the tooltip and leaves the private
        # desktop's cursor alone.
        subprocess.run(["xdotool", "mousemove", "--sync", "2500", "1550"], env=self.environment, check=True)
        self.eventually(lambda: self.cursor_image()["width"] != 48, "the DJ cursor escaped its window")
        self.eventually(lambda: not self.run_stage()["tooltip"]["shown"], "the tooltip stayed open after the pointer left")
        self.assertEqual(self.run_stage()["tooltip"]["qtWindows"], 0)
        move_widget("partyMessage")
        self.eventually(lambda: large() and self.cursor_image()["hotspot"] == [24, 24],
                        "returning to the editor lost the actual text cursor")
        self.assertEqual(self.editor_draft(), original)
        self.assertFalse(self.server.playback_requests or self.server.skip_requests or self.server.requests or self.server.message_attempts)

        # The fixture module supplies actual custom cursors and a child that
        # acquires a native surface later, then leaves and re-enters the DJ
        # tree.
        probe_source = self.folder / "cursor_probe.cpp"
        probe_source.write_text(r"""#include "agent/agent_abi.h"
#include <QCursor>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QPixmap>
#include <QWidget>
#include <QWindow>
namespace {
QPointer<QWidget> custom, square;
QImage original, squareOriginal;
void run(const RuntimeAgentHost* host) {
    const auto request = QJsonDocument::fromJson(QByteArray(host->request_json(host->invocation_context))).object();
    auto* cube = static_cast<QWidget*>(host->find_qobject(host->agent_context, "cubeView"));
    const QString action = request.value("action").toString();
    if (action == "create") {
        custom = new QWidget(cube); custom->setObjectName("privateCursorChild"); custom->setGeometry(40, 320, 160, 80);
        QPixmap image(16, 32); image.fill(Qt::red); original = image.toImage();
        custom->setCursor(QCursor(image, 3, 4)); custom->show();
        square = new QWidget(cube); square->setObjectName("privateCursorSquare"); square->setGeometry(240, 320, 160, 80);
        QPixmap other(48, 48); other.fill(Qt::green); squareOriginal = other.toImage();
        square->setCursor(QCursor(other, 2, 3)); square->show();
    } else if (action == "native") { custom->winId(); }
    else if (action == "detach") { custom->setParent(nullptr, Qt::Window); custom->show(); }
    else if (action == "attach") { custom->setParent(cube); custom->show(); }
    else if (action == "link") { custom->setCursor(Qt::PointingHandCursor); }
    else if (action == "remove") { delete custom.data(); delete square.data(); }
    QJsonObject result;
    if (custom) {
        const auto cursor = custom->cursor(); const auto size = cursor.pixmap().size();
        result.insert("customSize", QJsonArray{size.width(), size.height()});
        result.insert("customOriginal", cursor.pixmap().toImage() == original);
        result.insert("customShape", int(cursor.shape()));
        result.insert("customHotspot", QJsonArray{cursor.hotSpot().x(), cursor.hotSpot().y()});
        if (custom->windowHandle()) {
            const auto native = custom->windowHandle()->cursor();
            result.insert("nativeOriginal", native.pixmap().toImage() == original);
            result.insert("nativeShape", int(native.shape()));
        }
    }
    if (square) result.insert("squareOriginal", square->cursor().pixmap().toImage() == squareOriginal);
    host->complete_json(host->invocation_context, QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
}
const RuntimeAgentSnippet descriptor{RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), "private cursor lifecycle fixture", &run};
}
extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init() { return &descriptor; }
""")
        probe_library = self.folder / "cursor_probe.so"
        compiled = subprocess.run([sys.executable, str(ROOT / "tools" / "agentctl.py"), "--compact", "compile",
            "--compile-db", str(BUILD / "compile_commands.json"), "--context", STAGE_CONTEXT,
            str(probe_source), "--output", str(probe_library)],
            capture_output=True, text=True)
        self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
        probe_module = self.client.request("snippet.load", {"path": str(probe_library)})["moduleId"]
        def probe(action="status"):
            operation = self.client.request("snippet.run", {"moduleId": probe_module, "executor": "gui", "request": {"action": action}})
            result = self.client.wait_for_operation(operation["operationId"], timeout=STALL_SECONDS)["data"]
            self.assertEqual(result["outcome"], "completed", result)
            return result["result"]

        probe("create")
        self.eventually(lambda: probe()["customSize"] == [24, 48], "a non-square cursor was not enlarged proportionally")
        self.assertTrue(probe()["squareOriginal"], "an unrelated 48px cursor lost its artwork")
        probe("native"); time.sleep(.15)
        for _ in range(3):
            self.assertEqual(probe()["customSize"], [24, 48], "the installed non-square bitmap was treated as new intent")
        probe("detach")
        self.eventually(lambda: probe()["customOriginal"], "reparenting retained the enlarged custom bitmap")
        self.assertTrue(probe()["nativeOriginal"], "a late native surface did not restore its unscoped cursor")
        probe("attach")
        self.eventually(lambda: probe()["customSize"] == [24, 48], "returning to the DJ tree did not reapply its scale")
        probe("link")
        self.eventually(lambda: probe()["customSize"] == [48, 48] and probe()["customHotspot"] == [18, 5],
                        "a Qt-selected link role did not retain its large hand shape")
        self.run_stage(restore=True)
        self.assertEqual(probe()["customShape"], 13, "release did not restore Qt's latest pointing-hand intent")
        self.assertEqual(probe()["nativeShape"], 13, "the late native surface lost Qt's latest cursor intent")
        self.assertTrue(probe()["squareOriginal"], "release changed an unrelated 48px bitmap")
        probe("remove")
        subprocess.run(["xdotool", "mousemove", "--sync", "--window", window, "400", "400"],
                       env=self.environment, check=True)
        self.eventually(lambda: self.cursor_image()["width"] == baseline["width"]
                        and self.cursor_image()["height"] == baseline["height"],
                        "release did not restore the original native cursor")

    def test_a_command_confirmed_within_the_wait_shows_nothing(self):
        """A wait shorter than scene::Fade::waitSeconds, such as a pause
        confirmed by the service at once, does not show text or grey a
        control: the button and the shortcut buttons keep their look, and the
        line under the button stays empty, from the press to the confirmed
        state."""
        admin_token_file(self.folder).write_text("private-fixture-token")
        stamp = int(time.time() * 1000)
        self.state["spotify"] = {"connected": True, "observedAt": stamp}
        self.state["playbackState"] = {"paused": False, "buffering": False, "device": {"id": "fixture-device"}}
        self.state["nowPlaying"].update(uid="short-wait", paused=False, playing=True, clockValid=True)
        self.write_state(); self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        control = lambda: self.run_stage()["playbackControl"]
        self.eventually(lambda: control()["enabled"], "private playback control never became ready")
        # Record the shortcut buttons' look before the press; the Spotify
        # button is disabled here, because this fixture does not run a window
        # switcher.
        before = {item["action"]: item["looksEnabled"] for item in self.run_stage()["shortcutControls"]}
        self.client.request("widget.click", {"objectName": "partyPlaybackButton"})
        samples, deadline = [], time.time() + 3
        while time.time() < deadline:
            stage = self.run_stage()
            samples.append((stage["playbackControl"], {item["action"]: item["looksEnabled"] for item in stage["shortcutControls"]}))
            if stage["playbackControl"]["enabled"] and stage["playbackControl"]["paused"]:
                break
        self.assertTrue(samples[-1][0]["paused"], "the pause was not confirmed")
        self.assertTrue(any(sample["busy"] for sample, unused in samples), "the samples did not see the command in progress")
        for sample, shortcuts in samples:
            if sample["wait"]["lastedSeconds"] >= sample["wait"]["thresholdSeconds"]:
                continue  # the fixture took longer than a short wait, so this reading does not test a short wait
            self.assertEqual(sample["verification"], "", sample)
            self.assertTrue(sample["looksEnabled"], sample)
            self.assertEqual(shortcuts, before)
        self.assertEqual(self.server.playback_commands, [True])
        # The quick pause did not write a progress line to the console either:
        # a request's line comes only once it has lasted (WaitWords).
        console = self.run_stage().get("console", {})
        self.assertNotIn("Šaljem Spotifyju…", json.dumps(console, ensure_ascii=False), "a quick pause wrote its wait to the console")

    def test_every_wait_text_shows_only_through_its_wait(self):
        """The stage reports its table of wait texts (waits.words), the one in
        its source, and a wait text is on the screen only while its wait
        shows: the playback status line shows a wait's words only at a
        strength above zero, and the notice and the lyrics card report the
        same for theirs."""
        sys.path.insert(0, str(Path(__file__).parent))
        from test_wait_words import STAGE, wait_table  # noqa: E402
        unused, unused_end, table = wait_table(STAGE.read_text(encoding="utf-8"))
        self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        waits = self.run_stage()["waits"]
        self.assertEqual(waits["words"], table)
        deadline = time.time() + 3
        while time.time() < deadline:
            stage = self.run_stage()
            words = stage["playbackControl"]["verification"]
            if words:
                self.assertIn(words, table, "the playback status line says a text that is not a wait text")
                self.assertGreater(stage["playbackControl"]["wait"]["strength"], 0, "a wait text showed without its wait")
            for name in ("playback", "notice", "lyrics"):
                wait = stage["waits"].get(name) or {}
                if wait.get("words"):
                    self.assertIn(wait["words"], table, (name, wait))
                    self.assertGreater(wait["strength"], 0, (name, wait))
            time.sleep(.1)

    def test_playback_feedback_cursor_and_shortcuts_preserve_editor_intent(self):
        admin_token_file(self.folder).write_text("private-fixture-token")
        stamp = int(time.time() * 1000)
        self.state["spotify"] = {"connected": True, "observedAt": stamp}
        self.state["playbackState"] = {"paused": False, "buffering": False, "device": {"id": "fixture-device"}}
        self.state["nowPlaying"].update(uid="feedback-fixture", paused=False, playing=True, clockValid=True)
        self.write_state(); self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        windows = subprocess.check_output(["xdotool", "search", "--pid", str(self.process.pid), "--name", "LARICS"],
                                          env=self.environment, text=True).splitlines()
        self.assertTrue(windows)
        subprocess.run(["xdotool", "windowsize", windows[-1], "2560", "1600"], env=self.environment, check=True)
        control = lambda: self.run_stage()["playbackControl"]
        def handled_ctrl_p():
            # X delivers one client's key events in order, so once the Ctrl+K
            # sent after Ctrl+P has moved focus back to the Magic box, the stage
            # has handled the Ctrl+P too, whether it started a command or not.
            self.client.request("object.invoke", {"objectName": "partyName", "method": "setFocus"})
            self.assertFalse(self.client.request("object.get", {"objectName": "partyMessage", "property": "focus"}))
            subprocess.run(["xdotool", "windowfocus", windows[-1]], env=self.environment, check=True)
            subprocess.run(["xdotool", "key", "--clearmodifiers", "ctrl+p", "ctrl+k"], env=self.environment, check=True)
            self.eventually(lambda: self.client.request("object.get", {"objectName": "partyMessage", "property": "focus"}),
                            "the stage did not handle the keys sent after Ctrl+P")
        self.eventually(lambda: control()["enabled"], "private playback control never became ready")
        self.run_stage(composerDraft={"text": "Keep this exact draft and selection.", "cursor": 20, "anchor": 5})
        draft, bounds = self.editor_draft(), self.magic_bounds()
        button = control()["bounds"]
        subprocess.run(["xdotool", "mousemove", "--sync", "--window", windows[-1],
                        str(button[0] + button[2] // 2), str(button[1] + button[3] // 2)], env=self.environment, check=True)
        self.eventually(lambda: self.cursor_image()["width"] == 48 and self.cursor_image()["opaque"] > 100,
                        "the actual large DJ pointer was not visible over the button")
        label = control()["label"]
        self.server.playback_reply_gate = threading.Event()
        subprocess.run(["xdotool", "click", "1"], env=self.environment, check=True)
        try:
            self.eventually(lambda: control()["busy"] and len(self.server.playback_requests) == 1, "pointer click did not start one command")
            self.assertEqual(control()["label"], label, "verification replaced the observed play/pause label")
            # A wait stays invisible until it has lasted (scene::Fade::Wait);
            # this one lasts, because the service holds its reply.
            early = control()
            if early["wait"]["lastedSeconds"] < early["wait"]["thresholdSeconds"]:
                self.assertEqual(early["verification"], "", "a short wait showed its text")
                self.assertTrue(early["looksEnabled"], "a short wait greyed the button")
            self.eventually(lambda: "Provjeravam" in control()["verification"] and not control()["looksEnabled"],
                            "a lasting wait was not shown", seconds=3)
            self.eventually(lambda: self.cursor_image()["width"] == 48 and self.cursor_image()["opaque"] > 100,
                            "the stationary cursor was not restored after the disabled transition", seconds=2)
            handled_ctrl_p()
            self.assertEqual(len(self.server.playback_requests), 1, "Ctrl+P duplicated an in-flight click")
        finally:
            self.server.playback_reply_gate.set()
        self.eventually(lambda: control()["enabled"] and control()["paused"], "the confirmed pause did not arrive")
        self.eventually(lambda: control()["verification"] == "" and control()["wait"]["strength"] == 0,
                        "the wait's text did not leave after the confirmation")
        self.assertTrue(control()["looksEnabled"])
        self.assertGreater(self.cursor_image()["opaque"], 100, "the stationary cursor stayed hidden after confirmation")
        self.assertEqual(self.editor_draft(), draft)
        self.client.request("object.invoke", {"objectName": "partyName", "method": "setFocus"})
        subprocess.run(["xdotool", "key", "--clearmodifiers", "ctrl+k"], env=self.environment, check=True)
        self.eventually(lambda: self.client.request("object.get", {"objectName": "partyMessage", "property": "focus"}), "Ctrl+K did not focus the Magic box")
        handled_ctrl_p()
        self.assertEqual(len(self.server.playback_requests), 2, "one Ctrl+P did not start exactly one resume")
        self.eventually(lambda: control()["enabled"] and not control()["paused"], "Ctrl+P did not use the guarded explicit resume action")
        self.assertEqual(self.server.playback_commands, [True, False])
        self.assertEqual(self.editor_draft(), draft)
        self.assertEqual(self.magic_bounds(), bounds)
        self.state = copy.deepcopy(self.server.state_snapshot); self.state["revision"] += 1
        self.state["spotify"]["observedAt"] -= 11000; self.write_state()
        self.eventually(lambda: not control()["enabled"], "stale playback remained actionable")
        handled_ctrl_p(); self.assertEqual(len(self.server.playback_requests), 2, "stale Ctrl+P reached transport")
        self.assertGreater(self.cursor_image()["opaque"], 100, "the cursor disappeared over unavailable playback")

    def test_header_shortcuts_share_bindings_and_navigation_preserves_editor(self):
        admin_token_file(self.folder).write_text("private-fixture-token")
        stamp = int(time.time() * 1000)
        self.state["spotify"] = {"connected": True, "observedAt": stamp}
        self.state["playbackState"] = {"paused": False, "buffering": False, "device": {"id": "fixture-device"}}
        self.state["nowPlaying"].update(uid="fixture-current", uri="spotify:track:current", paused=False, playing=True, clockValid=True)
        self.write_state(); self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        windows = subprocess.check_output(["xdotool", "search", "--pid", str(self.process.pid), "--name", "LARICS"],
                                          env=self.environment, text=True).splitlines()
        subprocess.run(["xdotool", "windowsize", windows[-1], "2560", "1600"], env=self.environment, check=True)
        self.run_stage(composerDraft={"text": "Poruka DJ-u: sačuvaj ovu skicu.", "cursor": 20, "anchor": 5})
        draft, bounds = self.editor_draft(), self.magic_bounds()
        self.eventually(lambda: self.run_stage()["requestCardBounds"][2] > 0, "private header geometry was not painted")
        rendered = self.run_stage(); controls = rendered["shortcutControls"]
        self.assertEqual([item["key"] for item in controls], ["Ctrl+Tab", "Ctrl+P", "Ctrl+K", "Ctrl+B", "Ctrl+N", "Ctrl+L"])
        self.assertTrue(all(item["key"] in item["label"] and not item["autoRepeat"] for item in controls))
        playback, request = rendered["playbackControl"]["bounds"], rendered["requestCardBounds"]
        for index, item in enumerate(controls):
            x, y, width, height = item["bounds"]
            self.assertGreater(x, playback[0] + playback[2], "a shortcut overlaps observed playback")
            self.assertEqual(y, playback[1], "shortcut controls are not at playback header height")
            self.assertEqual(height, playback[3], "neighboring controls use different shapes/heights")
            self.assertGreaterEqual(width, 100, "the laptop shortcut control is too narrow")
            self.assertLess(y + height, request[1], "shortcuts overlap the request/QR card")
            if index:
                previous = controls[index - 1]["bounds"]
                self.assertGreater(x, previous[0] + previous[2], "shortcut controls overlap")
        self.assertLessEqual(controls[0]["bounds"][0], request[0], "the wider shared shortcut row lost its right-hand placement")
        self.assertAlmostEqual(controls[-1]["bounds"][0] + controls[-1]["bounds"][2], request[0] + request[2], delta=1)
        self.assertNotIn("partyDeskHeading", {item.get("objectName") for item in self.client.request("object.list", {})})
        capture = os.environ.get("PARTY_SHORTCUT_CAPTURE")
        if capture:
            self.capture_window(capture)
        control = lambda: self.run_stage()["playbackControl"]
        self.server.skip_reply_gate = threading.Event(); self.key("ctrl+n")
        try:
            self.eventually(lambda: len(self.server.skip_requests) == 1 and control()["busy"], "Ctrl+N did not dispatch one guarded next")
            self.assertEqual(self.server.skip_requests[0], {"direction": "next", "expectedCurrentUid": "fixture-current",
                             "expectedDeviceId": "fixture-device", "source": "native"})
            self.assertEqual(self.server.skip_operators, ["qtra-native"])
            self.assertEqual(self.run_stage()["trackTitle"], "Atomic Song", "next optimistically replaced the service's current metadata")
            self.key("ctrl+b"); self.key("ctrl+p")
            self.client.request("widget.click", {"objectName": "partyNextShortcutButton"})
            self.assertEqual(len(self.server.skip_requests), 1, "pending navigation admitted another next/previous")
            self.assertFalse(self.server.playback_requests, "pending navigation admitted a pause command")
            locked = {item["action"]: item["enabled"] for item in self.run_stage()["shortcutControls"]}
            for action in ("partyPlaybackAction", "partyPreviousAction", "partyNextAction"):
                self.assertFalse(locked[action])
        finally:
            self.server.skip_reply_gate.set()
        self.eventually(lambda: control()["enabled"] and self.server.state_reads == 1 and self.run_stage()["trackTitle"] == "Original next recording",
                        "next did not refresh the verified state from the service")
        self.assertIn("sljedeću", self.run_stage()["panelNotice"])
        self.key("ctrl+b")
        self.eventually(lambda: control()["enabled"] and self.server.state_reads == 2 and self.run_stage()["trackTitle"] == "Original previous recording",
                        "Ctrl+B did not preserve native previous-track behavior near the start")
        self.assertIn("prethodnu", self.run_stage()["panelNotice"])
        self.state = copy.deepcopy(self.server.state_snapshot)
        self.state["revision"] += 1; self.state["spotify"]["observedAt"] = int(time.time() * 1000)
        self.state["nowPlaying"].update(progressMs=30000, observedAt=self.state["spotify"]["observedAt"])
        self.write_state(); self.eventually(lambda: self.run_stage()["revision"] == self.state["revision"], "restart fixture observation did not arrive")
        self.client.request("widget.click", {"objectName": "partyPreviousShortcutButton"})
        self.eventually(lambda: control()["enabled"] and self.server.state_reads == 3 and "početak" in self.run_stage()["panelNotice"],
                        "the clickable previous control did not report the verified same-occurrence restart")
        self.assertEqual(self.server.skip_commands, ["next", "previous", "previous"])
        self.assertEqual(self.editor_draft(), draft); self.assertEqual(self.magic_bounds(), bounds)

    def test_navigation_uncertainty_does_not_retry_or_claim_an_unproved_restart(self):
        admin_token_file(self.folder).write_text("private-fixture-token")
        stamp = int(time.time() * 1000)
        self.state["spotify"] = {"connected": True, "observedAt": stamp}
        self.state["playbackState"] = {"paused": False, "buffering": False, "device": {"id": "fixture-device"}}
        self.state["nowPlaying"].update(uid="fixture-current", uri="spotify:track:current", paused=False, playing=True, clockValid=True)
        self.write_state(); self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        control = lambda: self.run_stage()["playbackControl"]
        self.server.skip_reply_mutator = lambda result: result["before"].update(positionMs=result["status"]["nowPlaying"]["progressMs"])
        self.key("ctrl+b")
        self.eventually(lambda: control()["enabled"] and self.server.state_reads == 1, "unproved restart did not finish the state refresh")
        self.assertIn("Ishod provjeravam", self.run_stage()["panelNotice"])
        self.assertNotIn("početak", self.run_stage()["panelNotice"], "ok:true alone claimed a restart without a clock rewind")
        self.assertEqual(len(self.server.skip_requests), 1)
        self.server.skip_reply_mutator = None
        self.server.skip_error = {"error": "Reply lost after dispatch", "dispatched": True}
        self.key("ctrl+n")
        self.eventually(lambda: control()["enabled"] and self.server.state_reads == 2 and self.run_stage()["trackTitle"] == "Original next recording",
                        "uncertain next did not refresh the actual resulting occurrence")
        self.assertIn("Ishod provjeravam", self.run_stage()["panelNotice"])
        self.assertEqual(len(self.server.skip_requests), 2, "uncertain navigation was retried")
        # A long service error stays complete: the bubble grows to its wrapped text.
        refusal = "Spotify does not have a targeted, occurrence-checked skip connection on this player right now."
        self.server.skip_error = {"error": refusal, "dispatched": False}
        self.key("ctrl+b")
        self.eventually(lambda: control()["enabled"] and self.server.state_reads == 3, "undispatched restriction did not finish refresh")
        self.assertEqual(self.run_stage()["panelNotice"], "Nije promijenjeno: " + refusal)
        self.assertEqual(len(self.server.skip_requests), 3)
        self.assertEqual(self.server.skip_commands, ["previous", "next"])
        self.assertFalse(self.server.playback_requests)

    def test_llm_presence_expires_without_relying_on_watcher_or_new_json(self):
        self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        presence = lambda: self.run_stage()["djPresence"]
        self.eventually(lambda: self.run_stage()["chatCount"] == 1, "fixture chat did not arrive")
        self.assertEqual(presence()["status"], "unavailable", "legacy watcher listening was treated as LLM availability")
        bounds = self.magic_bounds()
        stamp = int(time.time() * 1000)
        self.server.llm = {"status": "online", "lastSeen": stamp, "expiresAt": stamp + 30000, "remainingMs": 2600, "activeCount": 1}
        self.eventually(lambda: presence()["status"] == "online", "valid explicit LLM lease was not shown")
        # The badge shows the presence brought by the chat's reply with the
        # desk's next frame.
        self.eventually(lambda: "online" in self.client.request("object.get", {"objectName": "partyDjOnlineBadge", "property": "text"}),
                        "the badge did not show the lease", seconds=1)
        self.eventually(lambda: presence()["status"] == "offline", "unchanged lease did not expire locally", seconds=4)
        time.sleep(1.6)
        self.assertEqual(presence()["status"], "offline", "repeated identical JSON renewed an expired lease")
        self.server.llm = {"status": "online", "lastSeen": stamp, "expiresAt": "later", "remainingMs": 10000, "activeCount": 1}
        self.eventually(lambda: presence()["status"] == "unavailable", "invalid lease remained online")
        stamp = int(time.time() * 1000)
        self.server.llm = {"status": "online", "lastSeen": stamp, "expiresAt": stamp + 120000, "remainingMs": 120000, "activeCount": 256}
        self.eventually(lambda: presence()["activeCount"] == 256, "the agreed maximum agent count was rejected")
        self.server.llm = {"status": "online", "lastSeen": stamp, "expiresAt": stamp + 120001, "remainingMs": 10000, "activeCount": 1}
        self.eventually(lambda: presence()["status"] == "unavailable", "an excessive lease horizon was accepted")
        self.server.llm = {"status": "online", "lastSeen": stamp, "expiresAt": stamp + 120000, "remainingMs": 120000, "activeCount": 256}
        self.eventually(lambda: presence()["activeCount"] == 256, "the agreed maximum agent count was rejected")
        self.server.llm = {**self.server.llm, "activeCount": 257}
        self.eventually(lambda: presence()["status"] == "unavailable", "an out-of-contract agent count was accepted")
        self.server.llm = {"status": "offline", "lastSeen": int(time.time() * 1000), "expiresAt": 0, "remainingMs": 0, "activeCount": 0}
        self.eventually(lambda: presence()["status"] == "offline", "explicit offline state was not rendered")
        self.assertEqual(self.magic_bounds(), bounds, "presence changed the composer geometry")
        self.assertFalse(self.server.playback_requests)

    def test_presence_same_expiry_metadata_and_offline_replay_cannot_renew_the_monotonic_lease(self):
        stamp = int(time.time() * 1000)
        lease = {"status": "online", "lastSeen": stamp, "expiresAt": stamp + 60000, "remainingMs": 2400, "activeCount": 2}
        self.server.llm = lease
        self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        presence = lambda: self.run_stage()["djPresence"]
        self.eventually(lambda: presence()["status"] == "online", "short original lease was not accepted")
        original_deadline = time.monotonic() + presence()["remainingMs"] / 1000
        self.server.llm = {**lease, "activeCount": 1, "remainingMs": 50000}
        self.eventually(lambda: presence()["activeCount"] == 1, "same-expiry metadata update was not read")
        self.assertLessEqual(time.monotonic() + presence()["remainingMs"] / 1000, original_deadline + .15,
                             "same-expiry metadata extended the earlier monotonic deadline")
        offline = {"status": "offline", "lastSeen": stamp, "expiresAt": 0, "remainingMs": 0, "activeCount": 0}
        self.server.llm = offline
        self.eventually(lambda: getattr(self.server, "chat_last_llm_reply", None) == offline and presence()["status"] == "offline",
                        "intervening explicit offline state was not observed")
        replay = {**lease, "activeCount": 3, "remainingMs": 50000}
        self.server.llm = replay
        self.eventually(lambda: getattr(self.server, "chat_last_llm_reply", None) == replay, "same-expiry replay was not delivered")
        time.sleep(.15)
        self.assertEqual(presence()["status"], "offline", "offline reset the monotonic watermark and revived an expired lease")
        self.assertFalse(self.server.playback_requests)

    def test_search_artwork_is_bounded_cached_and_cancelled_with_stale_queries(self):
        base = f"http://127.0.0.1:{self.server.server_port}"
        def track(title, cover):
            return {"uri": "spotify:track:" + title, "title": title, "artist": "Original private fixture band", "artUrl": base + cover}
        self.server.search_tracks = {
            "cover slow": [track("Old result", "/cover/slow.png")],
            "cover current": [track("Current result", "/cover/current.png")],
            "cover large": [track("Oversized result", "/cover/large.png")],
            "cover preview": [track("Original first recording", "/cover/red.png"), track("Original second recording", "/cover/blue.png"),
                              {**track("Explained recording", "/cover/green.png"), "match": {"basis": "semantic", "rationale": "Original fixture explanation", "sources": []}}],
        }
        self.server.covers.update({"/cover/red.png": cover_png((185, 65, 80)), "/cover/blue.png": cover_png((50, 115, 180)),
                                  "/cover/green.png": cover_png((40, 155, 130)), "/cover/large.png": b"x" * (2 * 1024 * 1024 + 1)})
        self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        windows = subprocess.check_output(["xdotool", "search", "--pid", str(self.process.pid), "--name", "LARICS"],
                                          env=self.environment, text=True).splitlines()
        subprocess.run(["xdotool", "windowsize", windows[-1], "2560", "1600"], env=self.environment, check=True)
        bounds = self.magic_bounds()
        self.server.cover_reply_gate = threading.Event(); self.set_text("partyMessage", "cover slow")
        self.eventually(lambda: any(path == "/cover/slow.png" for path, unused in self.server.cover_requests), "old artwork did not begin")
        try:
            self.set_text("partyMessage", "cover current")
            self.eventually(lambda: self.run_stage()["searchArtwork"]["loaded"] == 1, "current result artwork did not load")
        finally:
            self.server.cover_reply_gate.set()
        self.set_text("partyMessage", "Povećaj font u panelu.")
        self.eventually(lambda: self.run_stage()["searchArtwork"]["active"] == 0, "chat intent retained stale image work")
        self.set_text("partyMessage", "cover current")
        self.eventually(lambda: self.run_stage()["searchArtwork"]["loaded"] == 1, "cached result artwork did not return")
        self.assertEqual(sum(path == "/cover/current.png" for path, unused in self.server.cover_requests), 1)
        self.set_text("partyMessage", "cover large")
        self.eventually(lambda: any(path == "/cover/large.png" for path, unused in self.server.cover_requests), "oversized fixture was not requested")
        self.eventually(lambda: self.run_stage()["searchArtwork"]["active"] == 0, "oversized image did not finish rejection")
        self.assertEqual(self.run_stage()["searchArtwork"]["loaded"], 0)
        self.set_text("partyMessage", "cover preview")
        self.eventually(lambda: self.run_stage()["searchArtwork"]["loaded"] == 3, "the preview thumbnails did not load")
        self.assertTrue(all(auth is None for unused, auth in self.server.cover_requests))
        self.assertLessEqual(self.run_stage()["searchArtwork"]["active"], 2)
        self.assertLessEqual(self.run_stage()["searchArtwork"]["cached"], 24)
        self.assertEqual(self.magic_bounds(), bounds)
        self.assertFalse(self.server.requests); self.assertFalse(self.server.posts); self.assertFalse(self.server.playback_requests)
        capture = os.environ.get("PARTY_STAGE_CAPTURE")
        if capture:
            self.capture_window(str(Path(capture).with_name("native269-search.png")))

    def test_initial_invalid_state_uses_only_the_explicit_private_service(self):
        self.state_file.write_text("")
        status = self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        self.assertEqual(status["requestUrl"], f"http://127.0.0.1:{self.server.server_port}")
        self.assertTrue(status["fileError"], "an empty initial file was accepted as valid state")
        self.eventually(lambda: self.run_stage()["chatCount"] == 1, "initial visibility did not use the explicit fixture service")
        self.assertFalse(self.server.posts)
        self.assertFalse(self.server.requests)
        self.write_state()
        self.eventually(lambda: self.run_stage().get("revision") == 1 and not self.run_stage()["fileError"],
                        "the private state did not recover")

    def test_search_intent_is_local_exact_and_invalidated_by_editor_transitions(self):
        self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        phrase = "Molim povećaj font ovog gumba u panelu."
        # The popup leaves by its fade (scene::Fade::responseSeconds) and is
        # hidden at the fade's end, so the test waits for it to be hidden.
        suggestions_hidden = lambda: not self.client.request("object.get", {"objectName": "partySuggestions", "property": "visible"})
        self.set_text("partyMessage", phrase)
        time.sleep(.45)
        self.assertEqual(self.run_stage()["searchIntent"], "chat")
        self.assertFalse(self.server.searches, "ordinary UI prose reached the catalogue")
        self.eventually(suggestions_hidden, "the popup stayed for ordinary prose")
        def cue(intent="music"):
            draft = self.run_stage(getComposerDraft=True)["composerDraft"]
            return {**{key: draft[key] for key in ("guestId", "composerId", "draftRevision", "text", "editorMode")}, "intent": intent}
        current = cue()
        for key, value in (("guestId", "another-guest"), ("composerId", "another-editor"),
                           ("draftRevision", current["draftRevision"] + 1), ("text", phrase + " "), ("editorMode", "dedication")):
            result = self.run_stage(setSearchIntent={**current, key: value})
            self.assertFalse(result["searchIntentResult"]["applied"], f"mismatched {key} was accepted")
        self.assertFalse(self.server.searches)
        self.assertTrue(self.run_stage(setSearchIntent=current)["searchIntentResult"]["applied"])
        self.eventually(lambda: phrase in self.server.searches and self.run_stage()["searchCount"] == 1,
                        "exact music intent did not issue the current query")
        self.assertFalse(self.server.requests); self.assertEqual(self.run_stage()["composerMode"], "message")
        self.assertTrue(self.run_stage(setSearchIntent=cue("chat"))["searchIntentResult"]["applied"])
        self.assertEqual(self.run_stage()["searchCount"], 0)
        self.eventually(suggestions_hidden, "the popup stayed after the chat intent cleared its results")
        self.set_text("partyMessage", "slow")
        self.eventually(lambda: "slow" in self.server.searches, "concise catalogue lookup was delayed by intent reasoning")
        self.set_text("partyMessage", phrase)
        time.sleep(.8)
        self.assertEqual(self.run_stage()["searchCount"], 0, "late music results replaced a chat decision")
        self.assertFalse(self.run_stage(setSearchIntent=current)["searchIntentResult"]["applied"], "A-B-A editing reused an old revision")
        restored = cue()
        self.run_stage(composerDraft={"text": phrase, "cursor": 8, "anchor": 2})
        self.assertFalse(self.run_stage(setSearchIntent=restored)["searchIntentResult"]["applied"], "restore retained an old intent binding")
        self.key("ctrl+k")
        self.eventually(lambda: self.run_stage()["searchCount"] == 1, "explicit Ctrl+K could not search conversational-looking text")
        selected_binding = cue()
        self.client.request("object.set", {"objectName": "partyResults", "property": "currentRow", "value": 0})
        self.assertEqual(self.run_stage()["composerMode"], "dedication")
        self.assertFalse(self.run_stage(setSearchIntent=selected_binding)["searchIntentResult"]["applied"], "song selection retained a message-mode binding")
        self.set_text("partyMessage", "For the fixture only.")
        before = len(self.server.searches)
        result = self.run_stage(setSearchIntent=cue())
        self.assertEqual(result["searchIntentResult"]["effectiveIntent"], "chat")
        time.sleep(.4); self.assertEqual(len(self.server.searches), before, "dedication text became a catalogue query")
        self.client.request("widget.click", {"objectName": "partyCancelSong"})
        self.assertTrue(self.run_stage(setSearchIntent=cue())["searchIntentResult"]["applied"])
        self.eventually(lambda: self.run_stage()["searchCount"] == 1, "send fixture did not have visible catalogue rows")
        send_binding = cue("chat")
        self.server.message_reply_gate = threading.Event()
        self.key("Return")
        try:
            self.eventually(lambda: bool(self.server.posts), "private chat send did not begin")
            self.assertEqual(self.run_stage()["searchCount"], 0, "sending left obsolete selectable rows above the draft")
            self.assertFalse(self.run_stage(setSearchIntent=send_binding)["searchIntentResult"]["applied"], "send retained an old intent binding")
        finally:
            self.server.message_reply_gate.set()
        self.eventually(lambda: not self.composer_text(), "private chat acknowledgement did not clear its sent text")
        self.set_text("partyMessage", phrase)
        service_binding = cue()
        changed = self.run_stage(requestBaseUrl=f"http://127.0.0.1:{self.server.server_port}/another-base", setSearchIntent=service_binding)
        self.assertFalse(changed["searchIntentResult"]["applied"], "service change retained a prior intent binding")

    def test_search_cancellation_is_exact_and_old_callbacks_cannot_replace_new_work(self):
        self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        old_gate, new_gate, cancel_gate = threading.Event(), threading.Event(), threading.Event()
        self.server.search_gates.update({"old catalogue": old_gate, "new catalogue": new_gate})
        self.server.search_cancel_reply_gate = cancel_gate
        try:
            self.set_text("partyMessage", "old catalogue")
            self.eventually(lambda: bool(self.server.search_attempts), "old catalogue call did not dispatch")
            old_id = self.server.search_attempts[-1][1]
            self.assertRegex(old_id, r"^[a-f0-9-]{36}$")
            self.set_text("partyMessage", "new catalogue")
            self.eventually(lambda: old_id in self.server.search_cancelled and len(self.server.search_attempts) == 2,
                            "editing did not cancel just the dispatched old request")
            new_id = self.server.search_attempts[-1][1]
            self.assertNotEqual(old_id, new_id)
            self.assertEqual(self.server.search_cancels, [{"searchId": old_id}], "cancellation published more than an opaque ID")
            old_gate.set(); time.sleep(.15)
            self.assertEqual(self.run_stage()["suggestionState"], "loading")
            self.assertEqual(self.client.request("object.get", {"objectName": "partySearchActivity", "property": "maximum"}), 0)
            cancel_gate.set(); time.sleep(.15)
            self.assertEqual(self.run_stage()["suggestionState"], "loading", "old cancellation changed the newer spinner")
            new_gate.set()
            self.eventually(lambda: self.run_stage()["searchCount"] == 1, "current search results did not arrive")
            self.assertNotIn(("old catalogue", old_id), self.server.search_admitted, "cancel-before-admission still ran provider work")
            self.assertIn(("new catalogue", new_id), self.server.search_admitted)
            self.assertNotIn(new_id, self.server.search_cancelled)
            self.server.search_reply_ids["mismatched result"] = "another-request-id"
            self.set_text("partyMessage", "mismatched result")
            self.eventually(lambda: self.run_stage()["suggestionState"] == "error", "mismatched response ID was accepted")
            self.assertEqual(self.run_stage()["searchCount"], 0)
            cancelled_gate = threading.Event(); self.server.search_gates["cancelled result"] = cancelled_gate
            self.set_text("partyMessage", "cancelled result")
            self.eventually(lambda: self.server.search_attempts[-1][0] == "cancelled result", "cancelled fixture did not dispatch")
            self.server.search_cancelled.add(self.server.search_attempts[-1][1]); cancelled_gate.set()
            self.eventually(lambda: self.run_stage()["suggestionState"] == "empty", "cancelled response was not quietly discarded")
            release_gate = threading.Event(); self.server.search_gates["release catalogue"] = release_gate
            self.set_text("partyMessage", "release catalogue")
            self.eventually(lambda: self.server.search_attempts[-1][0] == "release catalogue", "release fixture did not dispatch")
            release_id = self.server.search_attempts[-1][1]
            self.run_stage(restore=True)
            self.eventually(lambda: release_id in self.server.search_cancelled, "stage release lost its dispatched cancellation")
            release_gate.set()
        finally:
            for gate in self.server.search_gates.values(): gate.set()
            cancel_gate.set()

    def test_a_superseded_search_is_let_go_without_reading_its_closed_reply(self):
        """A search superseded by the next one is let go through dropReply,
        and dropReply cuts the reply's handler before it aborts the reply, so
        the closed reply is not read: the host's output does not contain
        "device not open", and the newer search's results show."""
        self.run_stage(stateFile=str(self.state_file), fullscreen=False, panel=True)
        self.eventually(lambda: self.run_stage()["panelVisible"], "the desk did not show")
        gate = threading.Event(); self.server.search_gates["first held search"] = gate
        try:
            self.set_text("partyMessage", "first held search")
            self.eventually(lambda: self.server.search_attempts and self.server.search_attempts[-1][0] == "first held search",
                            "the first search was not sent")
            self.set_text("partyMessage", "robot")
            self.eventually(lambda: self.server.search_attempts[-1][0] == "robot", "the second search was not sent")
            self.eventually(lambda: self.run_stage()["searchCount"] > 0, "the second search's results did not show")
        finally:
            gate.set()
        time.sleep(.5)
        self.assertNotIn("device not open", Path(self.log.name).read_text(errors="replace"),
                         "a handler read a reply its owner had let go")

    def test_the_desks_own_work_paints_with_the_frame(self):
        """The desk's work every 250 ms (its badges, the DJ's presence, the
        console's running rows) and the presence brought by the chat's reply
        step on the scene's frame clock through the stage, and a widget is
        restyled only when its sheet changes. A pass of the window without a
        cube frame therefore does not paint a widget of the desk or follow a
        restyle (sceneDepth.window.offFrame lists the widgets painted by each
        such pass and the events before it)."""
        self.run_stage(stateFile=str(self.state_file), fullscreen=False, panel=True)
        self.eventually(lambda: self.run_stage()["panelVisible"], "the desk did not show")
        time.sleep(1)
        first = self.run_stage()["sceneDepth"]
        time.sleep(3)
        second = self.run_stage()["sceneDepth"]
        before, after = first["window"], second["window"]
        self.assertGreater(after["passes"] - before["passes"], 30, "the scene did not see passes of the window")
        # Each update request is one pass, counted once: the passes keep pace
        # with the frames and do not double them.
        self.assertLessEqual(after["passes"] - before["passes"], 1.3 * (second["frameSteps"] - first["frameSteps"]) + 5,
                             "the scene counted a pass of the window more than once")
        self.assertEqual(after["offFrame"]["records"], 16)
        new = after["passesWithoutCubeFrame"] - before["passesWithoutCubeFrame"]
        for record in after["offFrame"]["last"][-new:] if new else []:
            self.assertFalse([name for name in record["painted"] if "partyRequestPanel" in name or name.startswith("party")],
                             f"a pass without a cube frame painted the desk: {record}")
            # A restyle of a desk widget, and the layout of the main window
            # that runs after a restyle, each make such a pass, so a restyle
            # must go through showLook.
            self.assertFalse([event for event in record["before"] if event.startswith("style: party") or event == "layout: mainWindow"],
                             f"a restyle or a layout of the main window came before a pass without a cube frame: {record}")

    def test_a_state_change_updates_the_controls_with_the_frame(self):
        """A state read that finds a changed state applies it, and the
        playback controls follow with the next frame (controlsDue_); they are
        raised only when their stacking order is wrong (raiseInOrder).
        Raising the eight controls one by one moves every one of them and
        repaints the overlay under them, and outside a frame step that makes
        a pass of the window without a cube frame."""
        self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        time.sleep(1)
        first = self.run_stage()["sceneDepth"]["window"]
        for _ in range(6):
            self.state["revision"] = int(self.state.get("revision", 0)) + 1
            self.write_state()
            time.sleep(.6)
        after = self.run_stage()["sceneDepth"]["window"]
        new = after["passesWithoutCubeFrame"] - first["passesWithoutCubeFrame"]
        for record in after["offFrame"]["last"][-new:] if new else []:
            self.assertFalse([event for event in record["before"] if event.startswith("raise: party")],
                             f"a raise of a stage control came before a pass without a cube frame: {record}")
            self.assertFalse([name for name in record["painted"] if name.startswith("partyPlayback") or name.endswith("ShortcutButton")],
                             f"a pass without a cube frame painted the playback controls: {record}")

    def test_the_transcript_is_written_only_when_its_html_changes(self):
        """When a message's fields change but the transcript's text stays the
        same, the transcript is rendered again with the same HTML, and
        showLook does not write it (the desk's status: transcript.renders,
        sameHtml, writes)."""
        self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        self.eventually(lambda: self.run_stage()["chatCount"] >= 1, "fixture chat did not arrive")
        time.sleep(1)
        before = self.run_stage()["transcript"]
        self.server.messages[0]["unshown"] = 1   # a field not shown in the transcript
        self.eventually(lambda: self.run_stage()["transcript"]["sameHtml"] > before["sameHtml"],
                        "a change the transcript does not show did not render it again")
        after = self.run_stage()["transcript"]
        self.assertEqual(after["renders"] - before["renders"],
                         (after["writes"] - before["writes"]) + (after["sameHtml"] - before["sameHtml"]), after)
        self.assertEqual(after["writes"], before["writes"], "the transcript was written again with the HTML it already held")

    def test_the_stage_changes_its_widgets_outside_its_scene_provider(self):
        """The scene runs the stage's provider inside the cube's paint; the
        stage shows, moves and restyles its widgets in its frame step, so the
        scene's record of widget changes made by providers keeps its count
        while the stage runs and lays out (sceneDepth.providerWidgetChanges)."""
        self.run_stage(stateFile=str(self.state_file), fullscreen=False, panel=True)
        self.eventually(lambda: self.run_stage()["panelVisible"], "the desk did not show")
        record = self.run_stage()["sceneDepth"]["providerWidgetChanges"]
        self.assertEqual(record["records"], 16)
        for _ in range(4):
            self.state["revision"] = int(self.state.get("revision", 0)) + 1
            self.write_state()
            time.sleep(.6)
        after = self.run_stage()["sceneDepth"]["providerWidgetChanges"]
        self.assertEqual(after["count"], record["count"], f"a scene provider changed a widget inside the cube's paint: {after['last']}")

    def test_a_pass_without_a_cube_frame_names_the_events_before_it(self):
        """A repaint asked for between two of the cube's frames, here the main
        window's update() invoked through the agent's endpoint, makes a pass
        without a cube frame. Its record lists the widgets painted by the pass
        and the events delivered since the window's previous update request
        (the endpoint's socket among them), bounded per record
        (eventsPerRecord) and counted per event (offFrame.causes)."""
        self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        window = lambda: self.run_stage()["sceneDepth"]["window"]
        first = window()
        self.assertEqual(first["offFrame"]["eventsPerRecord"], 24)
        offFrame = first["offFrame"]

        def repainted_alone():
            nonlocal offFrame
            self.client.request("object.invoke", {"objectName": "mainWindow", "method": "update"})
            time.sleep(.05)
            after = window()
            offFrame = after["offFrame"]
            new = after["passesWithoutCubeFrame"] - first["passesWithoutCubeFrame"]
            return new > 0 and any("mainWindow" in record["painted"] and
                                   any(event.startswith("socket: ") for event in record["before"])
                                   for record in offFrame["last"][-new:])
        self.eventually(repainted_alone, "the window update did not record a new off-frame pass preceded by socket activity")
        for record in offFrame["last"]:
            self.assertLessEqual(len(record["before"]), offFrame["eventsPerRecord"], record)
            self.assertGreaterEqual(record["moreEvents"], 0, record)
            for event in record["before"]:
                # The first layout sets fonts, and Qt polishes a label's palette
                # when it first shows the label. These events have the same
                # kind and receiver format as the socket event.
                self.assertRegex(event, r"^[^:\n]+: \S.*$", record)
                self.assertGreater(offFrame["causes"].get(event, offFrame["causes"].get("other", 0)), 0, (event, offFrame["causes"]))
        self.assertLessEqual(len(offFrame["causes"]), 65, "the event counts keep at most 64 names and other")

    def test_released_generation_composer_rpcs_fail_without_recreating_the_stage(self):
        self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        self.set_text("partyMessage", "Original private draft")
        draft = self.run_stage(getComposerDraft=True)["composerDraft"]
        cue = {**{key: draft[key] for key in ("guestId", "composerId", "draftRevision", "text", "editorMode")}, "intent": "chat"}
        self.run_stage(restore=True)
        for request in ({"getComposerDraft": True}, {"setSearchIntent": cue}):
            operation = self.client.request("snippet.run", {"moduleId": self.module, "executor": "gui", "request": request})
            finished = self.client.wait_for_operation(operation["operationId"], timeout=STALL_SECONDS)["data"]
            self.assertEqual(finished["outcome"], "failed", finished)
            self.assertIn("inactive", str(finished))
            names = {item.get("objectName") for item in self.client.request("object.list", {})}
            self.assertNotIn("partyStage", names, "a composer RPC recreated the resident released stage")
            self.assertNotIn("partyRequestPanel", names, "a composer RPC recreated its request panel")
        self.assertFalse(self.server.posts); self.assertFalse(self.server.requests); self.assertFalse(self.server.playback_requests)
        # Installed again, the stage comes up from the draft handed over at its
        # release, with that draft's identity and revision, as a new
        # generation does after a reload (booth/docs/stage.md): a cue bound
        # before the release applies after it.
        self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        restored = self.run_stage(getComposerDraft=True)["composerDraft"]
        self.assertEqual((restored["composerId"], restored["draftRevision"], restored["text"]),
                         (draft["composerId"], draft["draftRevision"], draft["text"]))
        self.assertEqual(self.run_stage(setSearchIntent=cue)["searchIntentResult"], {"applied": True, "effectiveIntent": "chat"})

    def test_http_search_failure_cancels_the_abandoned_id_without_retry(self):
        self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        self.set_text("partyMessage", "http failure")
        self.eventually(lambda: self.run_stage()["suggestionState"] == "error" and bool(self.server.search_cancels),
                        "HTTP failure discarded the request without cancelling provider work")
        self.assertEqual(len(self.server.search_attempts), 1, "the failed GET was retried")
        identifier = self.server.search_attempts[0][1]
        self.assertEqual(self.server.search_cancels, [{"searchId": identifier}])
        self.assertEqual(self.composer_text(), "http failure")
        self.assertEqual(self.run_stage()["searchCount"], 0)
        self.assertTrue(self.run_stage()["panelNotice"], "the request error presentation was lost")
        self.assertFalse(self.server.posts); self.assertFalse(self.server.requests); self.assertFalse(self.server.playback_requests)

    def test_service_change_ignores_old_chat_presence_and_cancels_at_the_old_base(self):
        old_chat_gate, old_search_gate = threading.Event(), threading.Event()
        self.server.chat_reply_gate = old_chat_gate
        self.server.search_gates["old service catalogue"] = old_search_gate
        stamp = int(time.time() * 1000)
        self.server.llm = {"status": "online", "lastSeen": stamp, "expiresAt": stamp + 120000, "remainingMs": 120000, "activeCount": 1}
        self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        self.eventually(lambda: self.server.chat_requests == 1, "old chat call did not start")
        self.set_text("partyMessage", "old service catalogue")
        self.eventually(lambda: bool(self.server.search_attempts), "old service search did not dispatch")
        old_id = self.server.search_attempts[-1][1]
        other = ThreadingHTTPServer(("127.0.0.1", 0), Service)
        self.assertNotEqual(other.server_port, 8787)
        other.messages = [{"id": 901, "role": "assistant", "name": "DJ", "text": "New private service conversation", "createdAt": stamp}]
        other.withdrawn_ids, other.message_work = [], {}
        other.llm = {"status": "offline", "lastSeen": stamp, "expiresAt": 0, "remainingMs": 0, "activeCount": 0}
        other.chat_requests = other.chat_finished = 0; other.chat_reply_gate = None
        other.search_cancels, other.search_cancelled, other.search_cancel_reply_gate = [], set(), None
        thread = threading.Thread(target=other.serve_forever, daemon=True); thread.start()
        new_chat_gate = threading.Event()
        try:
            self.request_base_url = f"http://127.0.0.1:{other.server_port}"
            self.run_stage()
            self.eventually(lambda: self.run_stage()["chatCount"] == 1 and self.run_stage()["djPresence"]["status"] == "offline",
                            "a busy old chat prevented the new service response")
            self.assertIn("New private service conversation", self.client.request("object.get", {"objectName": "partyChat", "property": "plainText"}))
            self.assertEqual(self.composer_text(), "old service catalogue")
            self.assertEqual(self.run_stage()["searchCount"], 0)
            self.eventually(lambda: old_id in self.server.search_cancelled, "service change did not cancel at the original base")
            self.assertFalse(other.search_cancels, "old request cancellation was sent to the new service")
            other.chat_reply_gate = new_chat_gate
            self.eventually(lambda: other.chat_requests == 2, "new service incremental poll did not begin")
            old_chat_gate.set(); old_search_gate.set()
            self.eventually(lambda: self.server.chat_finished == 1, "delayed old chat response did not finish")
            time.sleep(1.65)
            self.assertEqual(other.chat_requests, 2, "old callback cleared the newer service's busy flag")
            self.assertEqual(self.run_stage()["chatCount"], 1, "old service messages repopulated the new conversation")
            self.assertEqual(self.run_stage()["djPresence"]["status"], "offline", "old service presence overrode the new lease")
        finally:
            old_chat_gate.set(); old_search_gate.set(); new_chat_gate.set()
            other.shutdown(); other.server_close(); thread.join(3)

    def test_live_state_caption_dwell_requests_chat_and_release(self):
        first = self.run_stage(stateFile=str(self.state_file), fullscreen=True)
        self.assertEqual(first["revision"], 1)
        self.assertEqual(first["trackTitle"], "Atomic Song")
        self.assertTrue(first["panelVisible"], "the guest desk did not open with the stage")
        self.assertEqual(first["djCursorPixels"], 48)
        self.assertEqual(first["composerCursorPixels"], 48)
        self.key("Escape")
        self.assertTrue(self.run_stage()["panelVisible"], "Escape hid the permanent guest desk")
        self.state["caption"] = {"id": "one", "text": "Prvi refren.", "seconds": .1,
                                 "createdAt": int(time.time() * 1000)}
        self.state["revision"] = 2
        self.write_state()
        self.eventually(lambda: self.run_stage()["captionId"] == "one", "new caption was not shown")
        # A sender asking for less than the shortest caption gets the shortest.
        shortest = json.loads((ROOT / "booth/plugins/scene-defaults.json").read_text(encoding="utf-8"))["caption"]["shortestSeconds"]
        self.assertEqual(self.run_stage()["captionSeconds"], shortest)
        self.state["caption"]["id"] = "two"
        self.state["caption"]["text"] = "Drugi refren."
        self.state["revision"] = 3
        self.write_state()
        self.eventually(lambda: self.run_stage()["pendingCaptions"] == 1, "second caption did not queue")
        self.assertEqual(self.run_stage()["captionId"], "one", "new state interrupted the readable first caption")
        self.state["revision"] = 4
        self.write_state()
        self.eventually(lambda: self.run_stage()["revision"] == 4, "atomic replacement was not read")
        self.assertEqual(self.run_stage()["pendingCaptions"], 1, "repeated caption ID was queued twice")
        self.state_file.write_text("{broken")
        self.eventually(lambda: bool(self.run_stage()["fileError"]), "malformed JSON was not reported")
        self.assertEqual(self.run_stage()["revision"], 4)
        self.state["revision"] = 5
        self.state["scene"]["mode"] = "laser"
        self.write_state()
        self.eventually(lambda: self.run_stage()["revision"] == 5, "valid state did not recover")
        self.assertEqual(self.run_stage()["scene"], "laser")

        def checked(name):
            return self.client.request("object.get", {"objectName": name, "property": "checked"})

        self.state["revision"] = 6
        self.state["scene"]["effect"] = 3
        self.write_state()
        self.eventually(lambda: checked("actionOrbitSphere") and checked("actionMobiusRing"), "scene effect did not enable both existing GL modules")
        self.assertFalse(checked("actionWireframe"))
        self.state["revision"] = 7
        self.state["scene"]["effect"] = 6
        self.write_state()
        self.eventually(lambda: not checked("actionOrbitSphere") and checked("actionMobiusRing") and checked("actionWireframe"), "scene handover did not change the real actions")
        self.assertEqual(self.run_stage()["effectError"], "")
        self.eventually(lambda: self.run_stage()["captionId"] == "two", "the second caption never got its full turn")

        self.run_stage(panel=True)
        self.eventually(lambda: self.run_stage()["chatCount"] == 1, "actual DJ chat was not fetched")
        bounds = self.magic_bounds()
        self.assertFalse(self.client.request("object.get", {"objectName": "partySuggestions", "property": "visible"}),
                         "empty suggestions covered the conversation")
        self.set_text("partyName", "Guest test")
        self.set_text("partyMessage", "slow")
        self.eventually(lambda: "slow" in self.server.searches, "slow search did not start")
        self.set_text("partyMessage", "long")
        self.eventually(lambda: self.run_stage()["suggestionState"] == "results", "replacement search did not complete")
        time.sleep(.75)
        self.assertEqual(self.magic_bounds(), bounds, "search results changed the Magic box bounds")
        self.assertTrue(self.client.request("object.get", {"objectName": "partySuggestions", "property": "visible"}),
                        "search results did not appear above the composer")
        popup, chat, composer = (bounds[name] for name in ("partySuggestions", "partyChat", "partyMessage"))
        self.assertGreaterEqual(popup["y"], chat["y"])
        self.assertLess(popup["y"], chat["y"] + chat["height"], "suggestions did not overlay the conversation")
        self.assertLessEqual(popup["y"] + popup["height"], composer["y"], "suggestions covered the composer")
        self.client.request("object.set", {"objectName": "partyResults", "property": "currentRow", "value": 0})
        self.assertTrue(self.run_stage()["selectedTrack"].startswith("A very long song title"), "a stale search replaced current results")
        self.assertEqual(self.run_stage()["composerMode"], "dedication")
        self.assertEqual(self.composer_text(), "")
        self.assertTrue(self.run_stage()["selectedCancelFits"], "the compact song popup clipped Cancel")
        self.assertFalse(self.server.requests, "selecting a song submitted it without consent")
        self.assertEqual(self.magic_bounds(), bounds, "song selection changed the Magic box bounds")
        self.client.request("widget.click", {"objectName": "partyCancelSong"})
        self.assertEqual(self.composer_text(), "long", "cancel did not restore the search draft")
        self.assertEqual(self.run_stage()["composerMode"], "message")

        pages_before = self.client.request("object.get", {"objectName": "partySuggestionPages", "property": "currentIndex"})
        robot_reply = threading.Event()
        self.server.search_gates["robot"] = robot_reply
        try:
            self.set_text("partyMessage", "robot")
            self.eventually(lambda: "robot" in self.server.searches, "replacement search did not start")
            self.assertEqual(self.client.request("object.get", {"objectName": "partySuggestionPages", "property": "currentIndex"}), pages_before,
                             "typing replaced the suggestions page with a loading view")
            self.assertFalse(self.client.request("object.get", {"objectName": "partyResults", "property": "enabled"}),
                             "stale results remained selectable while the replacement search was pending")
        finally:
            robot_reply.set()
        self.eventually(lambda: self.run_stage()["suggestionState"] == "results", "search response was not displayed")
        self.client.request("object.set", {"objectName": "partyResults", "property": "currentRow", "value": 0})
        self.assertEqual(self.run_stage()["composerMode"], "dedication")
        dedication = "Za cijelu ekipu.\nI robote koji još plešu."
        self.set_text("partyMessage", dedication)
        self.server.reject_requests = 1
        self.client.request("widget.click", {"objectName": "partySendButton"})
        self.eventually(lambda: "interrupted" in self.run_stage()["panelNotice"], "failed song request was not reported")
        self.assertEqual(self.composer_text(), dedication, "failed request lost its dedication")
        self.assertEqual(self.run_stage()["composerMode"], "dedication")
        self.assertEqual(self.magic_bounds(), bounds, "request failure changed the Magic box bounds")
        self.client.request("widget.click", {"objectName": "partySendButton"})
        self.eventually(lambda: len(self.server.requests) == 1, "request button did not send a song")
        self.assertEqual(self.server.requests[0]["uri"], "spotify:track:test")
        self.assertEqual(self.server.requests[0]["requestedBy"], "Guest test")
        self.assertEqual(self.server.requests[0]["dedication"], dedication)
        self.assertEqual(self.server.request_attempts[0]["requestId"], self.server.request_attempts[1]["requestId"])
        self.eventually(lambda: self.composer_text() == "" and self.run_stage()["composerMode"] == "message", "successful song send did not reset the composer")

        self.set_text("partyMessage", "offline")
        self.eventually(lambda: self.run_stage()["suggestionState"] == "error", "search failure was not shown")
        self.assertFalse(self.client.request("object.get", {"objectName": "partySuggestions", "property": "visible"}),
                         "failed search left an empty popup covering the conversation")
        self.assertEqual(self.magic_bounds(), bounds, "search failure changed the Magic box bounds")
        prefix = "More groove, please <3"
        self.run_stage(composerDraft={"text": prefix, "cursor": len(prefix), "anchor": len(prefix)})
        self.key("shift+Return")
        self.eventually(lambda: self.composer_text() == prefix + "\n", "Shift+Enter did not insert a newline")
        self.assertFalse(self.server.posts, "Shift+Enter sent a message")
        message = prefix + "\nAnd something Croatian."
        self.run_stage(composerDraft={"text": message, "cursor": len(message), "anchor": len(message)})
        self.server.reject_messages = 1
        self.key("Return")
        self.eventually(lambda: "Message interrupted" in self.run_stage()["panelNotice"], "Enter did not attempt chat submission")
        self.assertEqual(self.composer_text(), message, "failed chat submission lost the multiline draft")
        self.key("Return")
        self.eventually(lambda: len(self.server.posts) == 1, "composer did not send the guest message")
        self.assertEqual(self.server.posts[0]["text"], message, "multiline text was changed during submission")
        self.assertEqual(self.server.posts[0]["source"], "native", "the native chat source was not declared")
        self.assertEqual(self.server.message_attempts[0]["requestId"], self.server.message_attempts[1]["requestId"])
        self.eventually(lambda: self.composer_text() == "", "successful message did not clear the composer")
        self.assertEqual(self.run_stage()["panelNotice"], "", "successful send left a verbose status message")
        self.assertEqual(self.magic_bounds(), bounds, "chat submission changed the Magic box bounds")
        self.server.messages.append({"id": 3, "role": "assistant", "name": "DJ", "text": "Groove is on its way.", "createdAt": int(time.time() * 1000)})
        self.eventually(lambda: self.run_stage()["chatCount"] == 3, "the real reply did not appear or a message was duplicated")
        self.server.messages[1]["status"] = "read"
        self.eventually(lambda: "✓" in self.client.request("object.get", {"objectName": "partyChat", "property": "plainText"}),
                        "an existing message did not receive its seen check")
        self.assertEqual(self.run_stage()["chatCount"], 3, "receipt refresh duplicated a message")
        capture = os.environ.get("PARTY_STAGE_CAPTURE")
        if capture:
            self.capture_window(capture)
        self.run_stage(panel=False)
        self.assertTrue(self.run_stage()["panelVisible"], "a legacy panel=false request hid the permanent desk")
        self.run_stage(restore=True)
        objects = self.client.request("object.list", {})
        names = {o.get("objectName") for o in objects}
        self.assertNotIn("partyStage", names)
        self.assertNotIn("partyRequestPanel", names)
        self.assertNotIn("partyRequestAction", names)
        self.assertNotIn("partySpotifyAction", names)
        self.assertNotIn("partyReturnAction", names)
        self.assertNotIn("partyPlaybackButton", names)
        self.eventually(lambda: not checked("actionOrbitSphere") and not checked("actionMobiusRing") and not checked("actionWireframe"), "release did not restore the prior scene actions")
        self.assertIn("pid", self.client.request("hello", {}))

    def test_recall_preserves_drafts_and_rejects_accepted_messages(self):
        self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        self.eventually(lambda: self.run_stage()["chatCount"] == 1, "initial chat did not arrive")
        bounds = self.magic_bounds()
        fullscreen = self.client.request("object.get", {"objectName": "mainWindow", "property": "fullScreen"})

        def send(words, count):
            self.run_stage(composerDraft={"text": words, "cursor": len(words), "anchor": len(words)})
            self.key("Return")
            self.eventually(lambda: len(self.server.posts) == count and self.composer_text() == "", "chat send did not complete")
            return self.server.messages[-1]["id"]

        def html():
            return self.client.request("object.get", {"objectName": "partyChat", "property": "html"})

        original = "An original pending message."
        first_id = send(original, 1)
        self.assertIn(f"recall:{first_id}", html(), "the pending own message does not have a clickable recall link")
        self.server.messages[-1]["status"] = "read"
        self.server.messages[-1]["readAt"] = int(time.time() * 1000)
        self.eventually(lambda: "✓" in self.client.request("object.get", {"objectName": "partyChat", "property": "plainText"}),
                        "the read-only receipt did not arrive")
        self.assertIn(f"recall:{first_id}", html(), "a read receipt alone removed recall before acceptance")
        saved = {"text": "Keep this dedication.\nAnd its selection.", "cursor": 12, "anchor": 5,
                 "query": "original song", "queryCursor": 9, "queryAnchor": 4,
                 "selectedTrack": {"uri": "spotify:track:saved", "title": "Saved candidate", "artist": "Fixture band"}}
        self.run_stage(composerDraft=saved)
        saved = self.editor_draft()
        self.key("Escape")
        self.eventually(lambda: self.composer_text() == original and first_id in self.server.withdrawn_ids, "Escape did not recall the pending message")
        self.assertEqual(self.run_stage()["composerMode"], "message")
        self.eventually(lambda: self.run_stage()["chatCount"] == 1, "the recalled transcript row remained")
        self.client.request("widget.click", {"objectName": "partyDraftButton"})
        self.assertEqual(self.editor_draft(), saved, "recall lost the prior song/dedication draft or cursor")
        self.assertEqual(self.run_stage()["composerMode"], "dedication")
        self.assertFalse(self.server.requests, "draft restoration enqueued a song")

        second = "The next pending original message."
        second_id = send(second, 2)
        self.run_stage(composerDraft={"text": "Retain the current draft.", "cursor": 10, "anchor": 3})
        before = self.editor_draft()
        self.server.reject_recalls = 1
        self.key("Escape")
        self.eventually(lambda: "interrupted" in self.run_stage()["panelNotice"], "recall failure was not shown")
        self.assertEqual(self.editor_draft(), before, "failed recall overwrote the draft")
        self.server.recall_reply_gate = threading.Event()
        self.key("Escape")
        try:
            self.eventually(lambda: second_id in self.server.withdrawn_ids, "recall was not accepted by the fixture")
            self.run_stage(composerDraft={"text": "Typing while the reply is in flight.", "cursor": 16, "anchor": 6})
            racing = self.editor_draft()
        finally:
            self.server.recall_reply_gate.set()
        self.eventually(lambda: self.client.request("object.get", {"objectName": "partyDraftButton", "property": "text"}) == "Uredi povučenu",
                        "racing recall did not offer the recovered text separately")
        self.assertEqual(self.editor_draft(), racing, "a late recall reply overwrote new typing")
        self.client.request("widget.click", {"objectName": "partyDraftButton"})
        self.assertEqual(self.composer_text(), second)
        self.client.request("widget.click", {"objectName": "partyDraftButton"})
        self.assertEqual(self.editor_draft(), racing)
        self.assertEqual(self.server.recall_attempts[-1], self.server.recall_attempts[-2], "recall retry changed its target")

        third = "The reply is lost after withdrawal."
        third_id = send(third, 3)
        self.run_stage(composerDraft={"text": "Keep this retry draft.", "cursor": 8, "anchor": 3})
        before = self.editor_draft()
        self.server.lose_recall_replies = 1
        self.key("Escape")
        self.eventually(lambda: "reply lost" in self.run_stage()["panelNotice"], "post-withdrawal reply failure was not shown")
        self.eventually(lambda: self.run_stage()["chatCount"] == 1, "withdrawal was not learned through the chat poll")
        self.assertEqual(self.editor_draft(), before)
        self.assertEqual(self.run_stage()["lastSentMessageId"], third_id, "a withdrawal poll discarded the idempotent retry target")
        self.key("Escape")
        self.eventually(lambda: self.composer_text() == third, "retry did not recover the already-withdrawn text")
        self.assertEqual(self.server.recall_attempts[-1], self.server.recall_attempts[-2])

        fourth_id = send("Already accepted by the DJ.", 4)
        self.server.messages[-1]["acceptedAt"] = int(time.time() * 1000)
        self.eventually(lambda: f"recall:{fourth_id}" not in html(), "permanent acceptance left the pending × visible")
        self.run_stage(composerDraft={"text": "This draft stays.", "cursor": 9, "anchor": 2})
        before = self.editor_draft()
        attempts = len(self.server.recall_attempts)
        self.key("Escape")
        self.assertEqual(self.editor_draft(), before)
        self.assertEqual(len(self.server.recall_attempts), attempts, "known accepted message was offered for recall")
        self.assertTrue(self.run_stage()["panelVisible"])
        self.assertEqual(self.client.request("object.get", {"objectName": "mainWindow", "property": "fullScreen"}), fullscreen)
        self.assertEqual(self.magic_bounds(), bounds, "recall state changed panel/composer geometry")
        self.assertLessEqual(bounds["partySendButton"]["y"] + bounds["partySendButton"]["height"], bounds["partyMagicHelp"]["y"],
                             "the key legend is not below the send button")
        self.assertLessEqual(self.run_stage()["panelBottomGap"], 12, "an empty status footer still separates the key legend from the panel bottom")

    def test_description_search_is_explicit_and_stale_results_are_ignored(self):
        self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        windows = subprocess.check_output(["xdotool", "search", "--pid", str(self.process.pid), "--name", "LARICS"],
                                          env=self.environment, text=True).splitlines()
        subprocess.run(["xdotool", "windowsize", windows[-1], "2560", "1600"], env=self.environment, check=True)
        self.eventually(lambda: self.magic_bounds()["partySuggestions"]["height"] == 340, "enlarged suggestions did not fit the native pane")
        bounds = self.magic_bounds()
        description = "ona originalna pjesma o robotu i kiši"
        self.set_text("partyMessage", "ab")
        self.eventually(lambda: "ab" in self.server.searches, "a short exact query did not use direct search")
        self.assertFalse(self.client.request("object.get", {"objectName": "partyDescribeButton", "property": "enabled"}))
        self.set_text("partyMessage", description)
        self.eventually(lambda: description in self.server.searches, "ordinary catalogue search did not run immediately")
        self.assertFalse(self.server.description_posts, "typing started reasoning without the explicit action")
        self.client.request("widget.click", {"objectName": "partyDescribeButton"})
        self.eventually(lambda: len(self.server.description_posts) == 1 and self.run_stage()["descriptionStatus"] == "pending",
                        "explicit descriptive search was not submitted")
        identifier = self.server.description_posts[-1]["requestId"]
        self.assertTrue(self.server.description_posts[-1]["guestId"])
        self.assertIn("DJ", self.client.request("object.get", {"objectName": "partySuggestionHint", "property": "text"}))
        self.assertEqual(self.magic_bounds(), bounds)
        self.server.descriptions[identifier].update(status="resolved", tracks=[
            {"uri": "spotify:track:stale", "title": "Stale resolved candidate", "artist": "Fixture band"}])
        self.server.description_reply_gate = threading.Event()
        try:
            self.eventually(lambda: identifier in self.server.description_polls, "description result was not polled")
            self.set_text("partyMessage", "exact replacement")
            self.eventually(lambda: "exact replacement" in self.server.searches and self.run_stage()["suggestionState"] == "results",
                            "an active reasoning request delayed direct search")
        finally:
            self.server.description_reply_gate.set()
        time.sleep(.25)
        self.client.request("object.set", {"objectName": "partyResults", "property": "currentRow", "value": 0})
        self.assertEqual(self.run_stage()["selectedTrack"], "Song exact replacement", "a stale semantic reply replaced the current query")
        self.assertEqual(self.client.request("object.get", {"objectName": "partySelectedMatch", "property": "text"}), "",
                         "a plain catalogue result acquired an invented explanation")
        self.client.request("widget.click", {"objectName": "partyCancelSong"})
        self.set_text("partyMessage", description)
        self.client.request("widget.click", {"objectName": "partyDescribeButton"})
        self.eventually(lambda: len(self.server.description_posts) == 2, "second explicit query was not submitted")
        identifier = self.server.description_posts[-1]["requestId"]
        match = {"basis": "semantic", "rationale": "A remembered metaphor <not markup> & original wording.", "confidence": .73,
                 "sources": [{"url": "https://example.invalid/reference?x=1&y=2", "label": "Fixture & source"},
                             {"url": "javascript:untrusted()", "label": "Do not show this URL"}]}
        resolved = {"uri": "spotify:track:resolved", "title": "Roboti pod kišobranom", "artist": "Fixture band",
                    "match": match}
        self.server.descriptions[identifier].update(status="resolved", note="Original fixture match.", tracks=[
            resolved])
        self.eventually(lambda: self.run_stage()["descriptionStatus"] == "resolved" and self.run_stage()["searchCount"] == 1,
                        "resolved candidates were not displayed")
        capture = os.environ.get("PARTY_STAGE_CAPTURE")
        if capture:
            self.capture_window(str(Path(capture).with_name("native-ux-search.png")))
        self.assertFalse(self.server.requests)
        self.assertFalse(self.server.posts)
        self.client.request("object.set", {"objectName": "partyResults", "property": "currentRow", "value": 0})
        self.assertEqual(self.run_stage()["selectedTrack"], "Roboti pod kišobranom")
        self.assertEqual(self.run_stage()["composerMode"], "dedication")
        self.assertEqual(self.editor_draft()["selectedTrack"], resolved, "selection dropped the resolver explanation")
        # The selected song's page shows how the description matched it, as
        # plain text: supplied words appear as written and are not read as
        # markup.
        explanation = self.client.request("object.get", {"objectName": "partySelectedMatch", "property": "text"})
        for expected in ("Po značenju", "<not markup>", "73%", "Fixture & source", "https://example.invalid/reference?x=1&y=2"):
            self.assertIn(expected, explanation)
        self.assertNotIn("javascript:", explanation)
        flat = {key: resolved[key] for key in ("uri", "title", "artist")}
        flat.update(matchBasis=match["basis"], **{key: match[key] for key in ("rationale", "confidence", "sources")})
        selected = self.editor_draft()
        self.run_stage(composerDraft={**selected, "selectedTrack": flat})
        self.assertEqual(self.client.request("object.get", {"objectName": "partySelectedMatch", "property": "text"}), explanation,
                         "explicit flat match details did not retain the same explanation")
        self.assertFalse(self.server.requests, "a resolved candidate was enqueued without selection and send")
        self.client.request("widget.click", {"objectName": "partyCancelSong"})
        self.assertEqual(self.composer_text(), description)
        self.assertEqual(self.magic_bounds(), bounds)
        if capture:
            self.set_text("partyMessage", "")
            self.eventually(lambda: not self.run_stage()["panelNoticeVisible"], "the transient notice did not dismiss", seconds=7)
            self.assertEqual(self.magic_bounds(), bounds, "dismissing the notice changed panel geometry")
            self.capture_window(str(Path(capture).with_name("native-ux-empty.png")))

    def test_chat_processing_and_smooth_idle_return(self):
        stamp = int(time.time() * 1000)
        self.server.messages = [{"id": i, "role": "user" if i == 30 else "assistant", "name": "Laptop", "status": "read",
                                 "text": f"Original test message {i}.\nThe conversation keeps its place.", "createdAt": stamp + i}
                                for i in range(1, 31)]
        def work(state):
            self.server.message_work = {"30": {"state": state, "effectiveState": state, "summary": "Private fixture work.",
                                               "outcome": "", "evidence": [], "updatedAt": int(time.time() * 1000),
                                               "activeUntil": int(time.time() * 1000) + 600000 if state == "active" else None}}
        work("active")
        self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        windows = subprocess.check_output(["xdotool", "search", "--pid", str(self.process.pid), "--name", "LARICS"],
                                          env=self.environment, text=True).splitlines()
        subprocess.run(["xdotool", "windowsize", windows[-1], "2560", "1600"], env=self.environment, check=True)

        def scroll(prop):
            return self.client.request("object.get", {"objectName": "partyChatScroll", "property": prop})

        def chat_key(combination):
            subprocess.run(["xdotool", "windowfocus", windows[-1]], env=self.environment, check=True)
            self.client.request("object.invoke", {"objectName": "partyChat", "method": "setFocus"})
            subprocess.run(["xdotool", "key", "--clearmodifiers", combination], env=self.environment, check=True)

        # The desk reports each smooth scroll of the transcript: its reason,
        # its start and end values, and how it ended. The checks read those
        # facts, so a slow machine does not make them miss an animation.
        def scrolls(after=0):
            return [run for run in self.run_stage()["chatScrolls"] if run["id"] > after]

        def last_scroll():
            runs = self.run_stage()["chatScrolls"]
            return runs[-1]["id"] if runs else 0

        def at_rest():
            runs = self.run_stage()["chatScrolls"]
            return (not runs or runs[-1]["outcome"] != "running") and scroll("value") == scroll("maximum")

        def settled_at_bottom(after):
            runs = scrolls(after)
            return bool(runs) and runs[-1]["outcome"] == "finished" and runs[-1]["reached"] == scroll("maximum") == scroll("value")

        self.eventually(lambda: self.run_stage()["chatCount"] == 30 and scroll("maximum") > 0 and scroll("value") == scroll("maximum"),
                        "initial history did not smoothly reach the bottom")
        self.assertEqual(self.run_stage()["processingCount"], 1)
        self.assertIn("●", self.client.request("object.get", {"objectName": "partyChat", "property": "plainText"}))
        # The line above the transcript shows the text set by the desk with its
        # next frame.
        self.eventually(lambda: "radi" in self.client.request("object.get", {"objectName": "partyDjPresence", "property": "text"}),
                        "the presence line did not say the DJ works on a message", seconds=1)
        bounds = self.magic_bounds()
        height = scroll("maximum")
        capture = os.environ.get("PARTY_CHAT_CAPTURE")
        if capture:
            self.capture_window(capture)
        work("waiting")
        self.eventually(lambda: self.run_stage()["processingCount"] == 0, "waiting work did not clear the active dot")
        self.assertNotIn("●", self.client.request("object.get", {"objectName": "partyChat", "property": "plainText"}))
        self.assertEqual(scroll("maximum"), height, "the processing badge changed transcript height")
        self.assertEqual(self.magic_bounds(), bounds)

        self.eventually(at_rest, "the transcript did not come to rest at the bottom")
        old_bottom, before = scroll("value"), last_scroll()
        self.server.messages.append({"id": 31, "role": "assistant", "text": "A new reply.\n" * 5, "createdAt": stamp + 31})
        self.eventually(lambda: scrolls(before), "incoming chat did not start a smooth scroll")
        first = scrolls(before)[0]
        self.assertEqual((first["reason"], first["from"]), ("follow", old_bottom), "incoming chat moved the transcript before animating")
        self.assertGreater(first["to"], first["from"], "incoming chat did not scroll down")
        self.assertGreater(first["durationMs"], 0, "incoming chat jumped instead of animating")
        self.eventually(lambda: settled_at_bottom(before), "incoming chat did not scroll smoothly to the bottom")
        chat_key("Home")
        self.eventually(lambda: scroll("value") == 0, "user scrolling did not interrupt following")
        settled = last_scroll()
        time.sleep(.65)
        self.assertEqual(scroll("value"), 0, "the canceled animation pulled the reader back down")
        self.assertEqual(last_scroll(), settled, "following started again after the reader scrolled up")
        self.assertEqual(self.run_stage()["chatQuietCause"], "input", "scrolling up did not restart the quiet timer")
        restarts = self.run_stage()["chatQuietRestarts"]
        self.server.messages.append({"id": 32, "role": "assistant", "text": "This reply waits while you read.", "createdAt": stamp + 32})
        self.eventually(lambda: self.run_stage()["chatCount"] == 32, "the new reply did not arrive")
        status = self.run_stage()
        self.assertEqual(status["chatIdleReturnMs"], 120000)
        self.assertEqual(status["chatQuietCause"], "conversation", "the agent reply did not restart the quiet timer")
        self.assertGreater(status["chatQuietRestarts"], restarts, "the agent reply did not restart the quiet timer")
        quiet = status["chatQuietRestarts"]
        self.assertEqual(scroll("value"), 0, "an incoming reply moved the reader away from older messages")
        before = last_scroll()
        self.assertEqual(scrolls(settled), [], "an incoming reply scrolled the reader")
        # The idle return starts on the stage's own quiet clock, two minutes
        # after the reply restarted it, and animates from the top.
        self.eventually(lambda: any(run["reason"] == "idle" for run in scrolls(before)), "idle chat did not return to the bottom",
                        seconds=130)
        idle = next(run for run in scrolls(before) if run["reason"] == "idle")
        self.assertEqual(idle["quietRestarts"], quiet, "something other than the reply restarted the quiet timer")
        self.assertGreaterEqual(idle["quietMs"], 120000, "idle return started before two quiet minutes")
        self.assertEqual(idle["from"], 0, "idle return did not start where the reader was")
        self.assertGreater(idle["to"], 0)
        self.assertGreater(idle["durationMs"], 0, "idle return jumped instead of animating")
        self.eventually(lambda: settled_at_bottom(before), "idle animation did not finish")
        self.assertEqual(self.magic_bounds(), bounds)

        old_bottom, before = scroll("value"), last_scroll()
        message = "The guest sends a message.\nKeep this reply at the bottom."
        self.run_stage(composerDraft={"text": message, "cursor": len(message), "anchor": len(message)})
        self.key("Return")
        self.eventually(lambda: len(self.server.posts) == 1, "the guest message was not sent")
        deadline = time.monotonic() + .8
        while time.monotonic() < deadline:
            self.assertGreaterEqual(scroll("value"), old_bottom, "sending a message jumped the transcript upward")
            time.sleep(.04)
        self.eventually(lambda: settled_at_bottom(before), "the sent message was not followed to the bottom")
        for run in scrolls(before):
            self.assertGreaterEqual(run["from"], old_bottom, f"sending a message scrolled the transcript upward: {run}")
        self.assertEqual(self.composer_text(), "")
        chat_key("Home")
        self.eventually(lambda: scroll("value") == 0, "the reader could not revisit the history")
        self.server.message_reply_gate = threading.Event()
        self.run_stage(composerDraft={"text": "Reply from earlier in the history.", "cursor": 33, "anchor": 33})
        self.key("Return")
        try:
            self.eventually(lambda: self.run_stage()["chatCount"] == 34, "chat polling did not deliver the held POST message")
            self.assertEqual(scroll("value"), 0, "polling moved the reader before their held send completed")
        finally:
            self.server.message_reply_gate.set()
        self.eventually(lambda: len(self.server.posts) == 2 and scroll("value") == scroll("maximum"),
                        "an already-polled successful send did not follow the guest message")
        self.assertEqual(self.magic_bounds(), bounds)

    def test_stage_release_cuts_only_the_connections_into_its_objects(self):
        # The desk and its lists cut the connections into themselves as they
        # are destroyed (cutConnectionsInto), and they leave other objects'
        # connections to their destroyed() signal; through that signal the
        # command registry and the index of shared objects learn that the desk
        # and its lists are gone. A wildcard disconnect() would cut those
        # connections too, and Qt reports that on the host's output at every
        # release.
        self.run_stage(stateFile=str(self.state_file), fullscreen=False, panel=True)
        self.eventually(lambda: self.run_stage()["panelVisible"], "the desk did not show")
        self.run_stage(restore=True)
        self.assertNotIn("wildcard call disconnects", Path(self.log.name).read_text(errors="replace"))
        self.assertEqual(self.client.request("hello", {})["pid"], self.process.pid)

    def test_stage_release_during_a_chat_scroll_keeps_the_host_alive(self):
        # Releasing the stage while the chat still scrolls tears the desk down
        # with its scroll animation running. The host survives that, and the
        # next generation takes the transcript over. The fixture poisons freed
        # memory, so a handler that touches the destroyed desk crashes the host.
        stamp = int(time.time() * 1000)
        self.server.messages = [{"id": i, "role": "assistant", "name": "DJ", "status": "read",
                                 "text": f"Message {i}.\nThe conversation keeps its place.", "createdAt": stamp + i}
                                for i in range(1, 41)]
        self.run_stage(stateFile=str(self.state_file), fullscreen=False)

        def scroll(prop):
            return self.client.request("object.get", {"objectName": "partyChatScroll", "property": prop})

        def last_run():
            runs = self.run_stage()["chatScrolls"]
            return runs[-1] if runs else {"id": 0, "outcome": "none"}

        def hold():
            # A running scroll is stretched to ten minutes, so it is still
            # running when the stage is released. A later layout of the new
            # reply can replace it with a fresh scroll, and that scroll is
            # stretched too.
            for _ in range(10):
                if last_run()["outcome"] != "running":
                    return False
                self.client.request("object.set", {"objectName": "partyChatScrollAnimation", "property": "duration", "value": 600000})
                time.sleep(.1)
            return last_run()["outcome"] == "running"

        self.eventually(lambda: self.run_stage()["chatCount"] == 40 and scroll("maximum") > 0
                        and scroll("value") == scroll("maximum") and last_run()["outcome"] != "running",
                        "the history did not settle at the bottom")
        held, sent = False, 40
        for _ in range(6):
            before = last_run()["id"]
            sent += 1
            self.server.messages.append({"id": sent, "role": "assistant", "text": "A new reply.\n" * 4, "createdAt": stamp + sent})
            self.eventually(lambda: last_run()["id"] > before, "a new reply did not start a follow scroll")
            held = hold()
            if held:
                break
            self.eventually(lambda: last_run()["outcome"] != "running", "a follow scroll did not end")
        self.assertTrue(held, "a follow scroll was never caught running")
        self.run_stage(restore=True)
        time.sleep(1)
        self.assertIsNone(self.process.poll(), "releasing the stage during a chat scroll ended the host")
        self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        self.eventually(lambda: self.run_stage()["chatCount"] == sent, "the next stage did not take the chat over")
        time.sleep(1)
        self.assertIsNone(self.process.poll(), "the host ended after the stage came back")

    def test_durable_work_updates_old_rows_without_completing_read_receipts(self):
        self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        self.run_stage(composerDraft={"text": "Private work-state fixture.", "cursor": 27, "anchor": 27})
        self.key("Return")
        self.eventually(lambda: len(self.server.posts) == 1 and self.composer_text() == "", "the private work fixture was not sent")
        identifier = self.server.messages[-1]["id"]
        self.server.messages[-1].update(status="read", readAt=int(time.time() * 1000))
        plain = lambda: self.client.request("object.get", {"objectName": "partyChat", "property": "plainText"})
        html = lambda: self.client.request("object.get", {"objectName": "partyChat", "property": "html"})
        updated = int(time.time() * 1000)
        def work(state, **fields):
            nonlocal updated
            updated += 1
            record = {"state": state, "effectiveState": state, "summary": "Original private fixture work.",
                      "outcome": "", "evidence": [], "updatedAt": updated, "activeUntil": None}
            record.update(fields)
            self.server.message_work[str(identifier)] = record
            self.eventually(lambda: self.run_stage()["workStates"].get(str(identifier)) == state, f"work did not become {state}")
        work("active", activeUntil=int(time.time() * 1000) + 600000)
        self.eventually(lambda: "●" in plain() and "✓" in plain(), "the read receipt and active work were not separate marks")
        bounds = self.magic_bounds()
        work("waiting")
        self.eventually(lambda: "◷" in plain() and "●" not in plain(), "waiting kept the active dot")
        self.assertIn("✓", plain(), "waiting removed the independent read receipt")
        self.assertNotIn(f"recall:{identifier}", html(), "work without acceptedAt left the message recallable")
        before_attempts = len(self.server.recall_attempts)
        self.run_stage(composerDraft={"text": "Keep this work draft.", "cursor": 8, "anchor": 3})
        draft = self.editor_draft(); self.key("Escape")
        self.assertEqual(self.editor_draft(), draft)
        self.assertEqual(len(self.server.recall_attempts), before_attempts)
        work("blocked", outcome="The private dependency is unavailable.")
        self.eventually(lambda: "◇" in plain() and "◆" not in plain(), "blocked work looked complete")
        work("completed", outcome="The private fixture was checked.", evidence=["original fixture assertion passed"])
        self.eventually(lambda: "◆" in plain() and "✓" in plain(), "completion and read receipt were not distinct")
        work("cancelled", outcome="The private request was withdrawn.")
        self.eventually(lambda: "–" in plain() and "◆" not in plain(), "cancelled work retained completion")
        work("active", activeUntil=int(time.time() * 1000) + 2400)
        self.eventually(lambda: "●" in plain(), "active work did not show its actual processing mark")
        self.eventually(lambda: self.run_stage()["workStates"].get(str(identifier)) == "unconfirmed" and "?" in plain()
                        and "●" not in plain(), "expired work was not shown as unconfirmed", seconds=5)
        self.assertEqual(self.run_stage()["processingCount"], 0, "an expired work record still counted as active")
        self.assertEqual(self.run_stage()["chatCount"], 2, "work updates duplicated an old message")
        self.assertEqual(self.magic_bounds(), bounds)

    def test_covers_of_the_songs_that_can_start_next_are_read_ahead(self):
        """The song card shows a song's cover with its title. The next skips
        reach the songs on the queue strip, and their covers are read while
        the song before them plays, so a song that starts after a skip or two
        has its cover at once. A song past the strip is read when the strip
        reaches it."""
        base = f"http://127.0.0.1:{self.server.server_port}"
        colours = [(185, 65, 80), (50, 115, 180), (40, 155, 130), (200, 150, 40), (120, 60, 160), (90, 90, 90)]
        self.server.covers.update({f"/cover/{i}.png": cover_png(rgb) for i, rgb in enumerate(colours)})
        self.state["nowPlaying"].update(uid="cover-0", artUrl=base + "/cover/0.png")
        self.state["queue"] = [{"uid": f"cover-{i}", "title": f"Original queued song {i}", "artist": "Private fixture band",
                                "status": "queued", "artUrl": base + f"/cover/{i}.png"} for i in range(1, 6)]
        # The service publishes the songs ahead (server.py SONGS_AHEAD), and
        # the stage reads exactly their covers, so the stage's covers are those
        # of the service's songs ahead.
        def name_ahead():
            self.state["ahead"] = [{"uid": track["uid"], "artUrl": track["artUrl"]} for track in self.state["queue"][:4]]
        name_ahead()
        self.write_state(); self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        ahead = self.run_stage()["artwork"]["ahead"]
        self.assertEqual(ahead, len(self.state["ahead"]))
        self.assertEqual(self.run_stage()["artwork"]["cacheLimit"], ahead + 2)
        read = lambda: {path for path, unused in self.server.cover_requests}
        self.eventually(lambda: {f"/cover/{i}.png" for i in range(0, ahead + 1)} <= read(),
                        "the covers of the songs ahead were not read")
        self.eventually(lambda: not self.run_stage()["artwork"]["reading"], "the cover reads did not finish")
        self.assertNotIn(f"/cover/{ahead + 1}.png", read(), "a cover of a song the service did not name was read")
        requests = len(self.server.cover_requests)
        # After two skips, the song that starts was not the next one.
        self.state["revision"] += 1
        self.state["nowPlaying"].update(uid="cover-2", title="Original queued song 2", artUrl=base + "/cover/2.png")
        self.state["queue"] = self.state["queue"][2:]
        name_ahead()
        self.write_state()
        self.eventually(lambda: self.run_stage()["artwork"]["url"] == base + "/cover/2.png", "the song did not start")
        artwork = self.run_stage()["artwork"]
        self.assertTrue(artwork["loaded"], "the card waited for a cover it had read")
        self.assertEqual(artwork["shown"], 1, "a cover read before its song came in late")
        self.assertNotIn("/cover/2.png", [path for path, unused in self.server.cover_requests[requests:]], "the started song's cover was read again")
        # The song newly published as ahead by the service is read ahead in
        # turn.
        self.eventually(lambda: "/cover/5.png" in read(), "the cover of the newly listed song was not read ahead")

    def test_artwork_cache_stale_reply_and_four_upcoming_cards(self):
        base = f"http://127.0.0.1:{self.server.server_port}"
        stamp = int(time.time() * 1000)
        admin_token_file(self.folder).write_text("private-fixture-token")
        self.state["spotify"] = {"connected": True, "observedAt": stamp}
        self.state["playbackState"] = {"paused": True, "buffering": False, "device": {"id": "fixture-device"}}
        self.state["nowPlaying"].update(uid="fixture-current", paused=True, playing=False, clockValid=True, artUrl=base + "/cover/slow.png")
        self.state["queue"] = [{"uid": f"next-{i}", "title": f"Original upcoming song {i}", "artist": "Private fixture band", "status": "queued"}
                               for i in range(1, 6)]
        self.server.cover_reply_gate = threading.Event()
        self.write_state(); self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        windows = subprocess.check_output(["xdotool", "search", "--pid", str(self.process.pid), "--name", "LARICS"],
                                          env=self.environment, text=True).splitlines()
        subprocess.run(["xdotool", "windowsize", windows[-1], "2560", "1600"], env=self.environment, check=True)
        self.eventually(lambda: any(path == "/cover/slow.png" for path, unused in self.server.cover_requests), "slow cover was not requested")
        def cover(path):
            self.state["revision"] += 1; self.state["nowPlaying"]["artUrl"] = base + path
            self.write_state()
            self.eventually(lambda: self.run_stage()["artwork"]["url"] == base + path, "new cover identity did not arrive")
        try:
            cover("/cover/current.png")
            self.eventually(lambda: self.run_stage()["artwork"]["loaded"], "current cover did not decode")
        finally:
            self.server.cover_reply_gate.set()
        time.sleep(.2)
        self.assertEqual(self.run_stage()["artwork"]["url"], base + "/cover/current.png", "a late old cover replaced the new one")
        self.eventually(lambda: len(self.run_stage()["queuePreview"]) == 4, "the larger upcoming preview was not painted")
        self.assertEqual([track["uid"] for track in self.run_stage()["queuePreview"]], [f"next-{i}" for i in range(1, 5)])
        rendered = self.run_stage()
        self.assertTrue(all(track["detailFontPixels"] >= 24 and track["bounds"][3] >= 80 for track in rendered["queuePreview"]),
                        "upcoming metadata fell below the shared readable native scale")
        self.assertGreaterEqual(rendered["qrBounds"][2], 220, "the QR remained undersized at the laptop viewport")
        self.assertEqual(rendered["requestCardBounds"][1], rendered["playingCardBounds"][1], "the two request/current headers are vertically misaligned")
        self.assertGreater(rendered["requestCardBounds"][0], rendered["playingCardBounds"][0] + rendered["playingCardBounds"][2],
                           "the enlarged QR card overlaps current-track metadata")
        bounds = self.magic_bounds()
        cover("/cover/other.png"); self.eventually(lambda: self.run_stage()["artwork"]["loaded"], "second cover did not arrive")
        cover("/cover/current.png"); self.eventually(lambda: self.run_stage()["artwork"]["loaded"], "cached cover did not return")
        self.assertEqual(sum(path == "/cover/current.png" for path, unused in self.server.cover_requests), 1, "cache return fetched again")
        for i in range(9):
            cover(f"/cover/cache-{i}.png")
            self.eventually(lambda: self.run_stage()["artwork"]["loaded"], "bounded-cache fixture cover did not load")
        artwork = self.run_stage()["artwork"]
        # The cache holds the covers of the songs ahead (this fixture does not
        # publish any) together with the song playing's cover and the
        # previous one.
        self.assertEqual(artwork["cacheLimit"], artwork["ahead"] + 2)
        self.assertEqual(artwork["cacheSize"], artwork["cacheLimit"])
        self.server.covers["/cover/large.png"] = b"x" * (2 * 1024 * 1024 + 1)
        cover("/cover/large.png")
        self.eventually(lambda: bool(self.run_stage()["artwork"]["error"]), "oversized cover was not rejected")
        self.assertFalse(self.run_stage()["artwork"]["loaded"])
        cover("/cover/current.png"); self.eventually(lambda: self.run_stage()["artwork"]["loaded"], "valid cover did not recover")
        self.assertTrue(all(auth is None for unused, auth in self.server.cover_requests), "private admin authentication reached a cover request")
        self.assertFalse(self.server.playback_requests, "loading the UI issued a playback request")
        self.assertEqual(self.magic_bounds(), bounds)
        capture = os.environ.get("PARTY_STAGE_CAPTURE")
        if capture:
            self.capture_window(str(Path(capture).with_name("native-artwork-queue.png")))

    def test_the_overlay_steps_on_the_scenes_frame_clock(self):
        """The stage's overlay steps on the scene's frame clock
        (scene::Scene::onFrame), on the cube's animation timer, so what changes
        on it is painted in the same pass as the cube's frame. Over an
        interval its frame ticks match the scene's steps, and its own timer
        does not add ticks while steps come."""
        self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        self.eventually(lambda: self.run_stage()["sceneDepth"].get("frameStepOwners", 0) >= 1, "the stage did not step on the scene's clock")
        before = self.run_stage(); time.sleep(1.5); after = self.run_stage()
        steps = after["sceneDepth"]["frameSteps"] - before["sceneDepth"]["frameSteps"]
        ticks = int(after["frameTickCount"]) - int(before["frameTickCount"])
        every = int(after["tickCount"]) - int(before["tickCount"])
        self.assertGreater(steps, 10, "the scene's frame clock did not step")
        self.assertLessEqual(abs(ticks - steps), 2, (ticks, steps))
        self.assertLessEqual(every - ticks, 2, "the stage's timer ticked while the scene's clock stepped")

    def movers(self):
        return {mover["name"]: mover for mover in self.run_stage()["movers"]}

    def test_every_moving_element_is_drawn_by_the_frame_while_the_layer_leaves_it_out(self):
        """The queue's passage, a cover that comes in after its song and the
        photograph's fade go through one list of moving elements (movers):
        while an element moves the cached layer is drawn without it and the
        frame draws it from images, and at rest the layer takes it back."""
        base = f"http://127.0.0.1:{self.server.server_port}"
        self.state["queue"] = [{"uid": f"mover-{i}", "title": f"Mover song {i}", "artist": "Fixture band", "status": "queued"} for i in range(4)]
        self.write_state()
        self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        self.eventually(lambda: {"queue", "cover", "book"} <= set(self.movers()), "the stage does not report the moving elements")
        time.sleep(1)

        def watch(name, start):
            start()
            moved, framed = False, 0
            deadline = time.time() + 6
            while time.time() < deadline:
                mover = self.movers()[name]
                if mover["moving"] or mover["drawnBy"] == "frame":
                    moved = True
                    if mover["drawnBy"] == "frame":
                        framed = max(framed, mover["framePaints"])
                elif moved:
                    break
            self.assertTrue(moved, f"{name} did not move")
            self.assertGreater(framed, 0, f"the frame did not draw {name} while the layer left it out")
            self.eventually(lambda: not self.movers()[name]["moving"] and self.movers()[name]["drawnBy"] == "layer",
                            f"the layer did not take {name} back at rest")

        def pass_the_queue():
            self.state["revision"] += 1
            self.state["queue"] = self.state["queue"][1:]
            self.write_state()
        watch("queue", pass_the_queue)

        gate = threading.Event()
        def a_late_cover():
            self.server.cover_reply_gate = gate
            self.state["revision"] += 1
            self.state["nowPlaying"].update(uid="late-cover", title="Late cover", artUrl=base + "/cover/slow.png")
            self.write_state()
            self.eventually(lambda: any(path == "/cover/slow.png" for path, unused in self.server.cover_requests), "the cover was not read")
            time.sleep(.3)
            gate.set()
        watch("cover", a_late_cover)

        photo = self.folder / "mover-photo.ppm"
        photo.write_bytes(b"P6\n40 30\n255\n" + bytes((60, 80, 120) * 40 * 30))
        def a_photograph():
            self.state["revision"] += 1
            self.state["bookMoment"] = {"imagePath": str(photo), "title": "Fotografija", "page": 1, "expiresAt": int(time.time() * 1000) + 60000}
            self.write_state()
        watch("book", a_photograph)

    def test_state_reads_repaint_with_the_frame(self):
        """A repaint requested by the stage between two frames, as when a
        state read changes the stage's content and its controls follow, waits
        for the next step of the scene's frame clock, so Qt paints it in the
        frame's pass (requestRepaint). The scene counts the window's passes
        without a cube paint, and a run of state changes does not add to that
        count while the window's passes go on."""
        self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        self.eventually(lambda: self.run_stage()["sceneDepth"].get("frameStepOwners", 0) >= 1, "the stage did not step on the scene's clock")
        time.sleep(1)
        before = self.run_stage()["sceneDepth"]["window"]
        for i in range(8):
            self.state["revision"] += 1
            self.state["nowPlaying"]["title"] = f"Original changed title {i}"
            self.state["queue"] = [{"uid": f"read-{i}-{k}", "title": f"Queued {i}.{k}", "artist": "Fixture band", "status": "queued"}
                                   for k in range(3)]
            self.write_state()
            self.eventually(lambda: self.run_stage()["revision"] == self.state["revision"], "the state change did not arrive")
        window = lambda: self.run_stage()["sceneDepth"]["window"]
        self.eventually(lambda: window()["passes"] - before["passes"] > 10, "the scene did not see passes of the window")
        after = window()
        self.assertEqual(after["passesWithoutCubeFrame"] - before["passesWithoutCubeFrame"], 0,
                         "a state read made the window composite outside a frame")

    def test_a_focused_fields_caret_blinks_with_the_frame(self):
        """A focused text field's caret blinks on the scene's frame clock
        (FrameCarets, booth/stage/widget_looks.h): Qt's blink timer of the
        field's input control is held, and the desk's frame step hands each
        blink to the control, so Qt toggles its caret and repaints the caret's
        rectangle inside the cube's frame. With the composer and then the name
        field focused for some seconds, without typing, the window does not
        composite a pass outside a frame while its passes go on, and the caret
        goes on blinking: the blinks are handed over at the pace of the flash
        time, and the field as drawn differs between two blinks and is the
        same again two blinks apart."""
        self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        self.eventually(lambda: self.run_stage()["sceneDepth"].get("frameStepOwners", 0) >= 1, "the stage did not step on the scene's clock")
        windows = subprocess.check_output(["xdotool", "search", "--pid", str(self.process.pid), "--name", "LARICS"],
                                          env=self.environment, text=True).splitlines()
        subprocess.run(["xdotool", "windowfocus", windows[-1]], env=self.environment, check=True)

        def field(name):
            return next(f for f in self.run_stage()["carets"]["fields"] if f["name"] == name)

        def drawn(name, box):
            """Return the count of blinks handed over and the field as the
            window draws it now, or None when a blink was handed over while the
            capture ran."""
            blinks = field(name)["blinks"]
            image = self.folder / f"caret-{name}.ppm"
            self.capture_window(str(image))
            if field(name)["blinks"] != blinks:
                return None
            data = image.read_bytes()
            tokens, offset = [], 0
            while len(tokens) < 4:   # P6, width, height, the largest value
                while data[offset:offset + 1].isspace():
                    offset += 1
                end = offset
                while not data[end:end + 1].isspace():
                    end += 1
                tokens.append(data[offset:end]); offset = end
            width = int(tokens[1]); offset += 1
            x, y, w, h = box
            rows = [data[offset + 3 * ((y + r) * width + x):offset + 3 * ((y + r) * width + x + w)] for r in range(h)]
            return blinks, b"".join(rows)

        for name in ("partyMessage", "partyName"):
            with self.subTest(field=name):
                self.client.request("object.invoke", {"objectName": name, "method": "setFocus"})
                self.eventually(lambda: field(name)["focus"], f"{name} did not take the focus")
                time.sleep(1)
                window, caret = self.run_stage()["sceneDepth"]["window"], field(name)
                seconds = 4
                time.sleep(seconds)
                after, later = self.run_stage()["sceneDepth"]["window"], field(name)
                self.assertGreater(after["passes"] - window["passes"], 10, "the scene did not see passes of the window")
                self.assertEqual(after["passesWithoutCubeFrame"] - window["passesWithoutCubeFrame"], 0,
                                 f"the focused {name} made the window composite outside a frame: "
                                 + json.dumps(after["offFrame"]["last"][-3:], ensure_ascii=False))
                half = self.run_stage()["carets"]["flashMs"] / 2000
                self.assertGreaterEqual(later["blinks"] - caret["blinks"], int(seconds / half) - 2, f"{name}'s caret stopped blinking")
                self.assertEqual(later["unheld"], caret["unheld"], f"{name} blinked on Qt's own timer")
                # Collect the field as drawn after an even and after an odd
                # number of blinks, and two images of one of the parities.
                seen = {}
                deadline = time.monotonic() + 20
                while time.monotonic() < deadline and not (len(seen) == 2 and max(len(v) for v in seen.values()) >= 2):
                    sample = drawn(name, later["box"])
                    if sample:
                        seen.setdefault(sample[0] % 2, []).append(sample[1])
                self.assertEqual(len(seen), 2, f"{name} was not drawn after blinks of both parities")
                self.assertNotEqual(seen[0][0], seen[1][0], f"{name}'s caret looks the same after one blink")
                for images in seen.values():
                    self.assertTrue(all(image == images[0] for image in images), f"{name}'s caret looks different two blinks apart")

    def test_qts_animations_step_on_the_frame_clock(self):
        """Qt's animations, such as the Magic box popup's slide and
        highlight, advance on the scene's animation driver, and only the frame
        clock steps that driver; the rows' opening steps on the same clock.
        The text typed into the composer repaints at once, as the answer to
        the input. The changes that follow the input while the popup opens and
        closes (the animations, the rows, the layouts changed by them, and
        Qt's start of each animation) are composited in the cube's frames, so
        the window does not composite a pass of its own for them, and the
        driver runs meanwhile."""
        self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        self.eventually(lambda: self.run_stage()["sceneDepth"]["animationDriver"]["present"], "the scene did not install an animation driver")
        time.sleep(1)

        def window():
            return self.run_stage()["sceneDepth"]["window"]

        def passes_while(what, follow):
            # magic() has read the stage once after the input, so the input's
            # own pass lies before `before`.
            before = window()
            follow()
            after = window()
            self.assertEqual(after["passesWithoutCubeFrame"] - before["passesWithoutCubeFrame"], 0,
                             f"the popup made the window composite outside a frame while it {what}: "
                             + json.dumps(after.get("offFrame"), ensure_ascii=False))

        # The driver counts the frame steps that advanced Qt's animations, so
        # a reading taken after the popup's animations ended still shows that
        # they ran on the driver.
        steps = lambda: self.run_stage()["sceneDepth"]["animationDriver"]["steps"]
        before_steps = steps()
        self.assertTrue(self.magic("/", enter=False)["commands"]["suggestions"], "the Magic box popup did not offer suggestions")
        passes_while("opened", lambda: time.sleep(1))
        self.assertGreater(steps(), before_steps, "an animation did not run on the scene's driver while the popup opened")
        self.magic("", enter=False)
        passes_while("closed", lambda: time.sleep(1))

    def test_queue_cards_pass_to_their_next_places(self):
        # When the next song starts, each queue card goes to its next place by
        # the scene's passage (scene::Fade::pass): one continuous move, eased
        # at both ends, that dims to passStrength at its middle, its old
        # number crossfading into its new one. The song that started goes
        # towards the place to its left fading out, and a card new on the
        # strip comes from the place to its right fading in. For the first
        # queue read by the stage, the stage only places the cards.
        self.state["queue"] = [{"uid": f"next-{i}", "title": f"Upcoming song {i}", "artist": "Fixture band", "status": "queued"}
                               for i in range(1, 7)]
        self.write_state(); self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        self.eventually(lambda: self.run_stage()["queuePreview"], "the queue was not painted")
        first = self.run_stage()
        shown = len(first["queuePreview"])
        self.assertGreaterEqual(shown, 2, first["queuePreview"])
        self.assertEqual(first["queuePassage"]["cards"], [], "the first queue the stage read moved its cards")
        self.assertEqual(first["queuePassage"]["progress"], 1)
        stride = first["queuePreview"][1]["bounds"][0] - first["queuePreview"][0]["bounds"][0]

        def smoothstep(x):
            x = min(1.0, max(0.0, x))
            return x * x * (3 - 2 * x)

        def check(passage):
            # Every reading, mid-way or after the end, places each card on its
            # one path by the passage's rule at the reported progress.
            floor, eased = passage["passStrength"], smoothstep(passage["progress"])
            for card in passage["cards"]:
                origin, destination = card["origin"], card["destination"]
                for axis in (0, 1):
                    self.assertAlmostEqual(card["at"][axis], origin[axis] + (destination[axis] - origin[axis]) * eased, places=3, msg=card)
                way = card["way"]
                self.assertEqual(way, "arrives" if card["fromBounds"] is None else "leaves" if card["toBounds"] is None else "moves", card)
                strength = eased if way == "arrives" else 1 - eased if way == "leaves" else 1 - (1 - floor) * math.sin(math.pi * eased)
                self.assertAlmostEqual(card["strength"], strength, places=6, msg=card)
                self.assertGreaterEqual(card["strength"], 0 if way != "moves" else floor - 1e-9, card)
                leaving = strength if way == "leaves" else 0 if way == "arrives" else strength * (1 - eased)
                arriving = strength if way == "arrives" else 0 if way == "leaves" else strength * eased
                self.assertAlmostEqual(card["leaving"], leaving, places=6, msg=card)
                self.assertAlmostEqual(card["arriving"], arriving, places=6, msg=card)

        self.state["revision"] += 1
        self.state["nowPlaying"].update(uid="next-1", title="Upcoming song 1", artist="Fixture band")
        self.state["queue"] = self.state["queue"][1:]
        self.write_state()
        self.eventually(lambda: [track["uid"] for track in self.run_stage()["queuePreview"]] == [f"next-{i}" for i in range(2, shown + 2)],
                        "the queue's cards did not take their next places")
        during = self.run_stage()
        check(during["queuePassage"])
        # While the cached layer is drawn without the queue's cards, every
        # frame draws them, also after the passage's clock ends and before the
        # layer takes them over again: a frame must not show the strip empty.
        deadline = time.time() + 3
        while time.time() < deadline:
            passage = self.run_stage()["queuePassage"]
            if passage["layerLeftOut"]:
                self.assertGreater(passage["spritesLastFrame"], 0, "a frame drew the strip without its cards")
            elif passage["progress"] == 1:
                break
        # During the passage, the frames draw the cards from images rendered
        # once; the cached layer is drawn when the passage starts and when it
        # ends, and not on every frame of it.
        self.eventually(lambda: self.run_stage()["queuePassage"]["progress"] == 1, "the queue's passage did not end")
        after = self.run_stage()
        if during["queuePassage"]["progress"] < .5:
            self.assertGreater(int(after["paintCount"]) - int(during["paintCount"]), 3, "the passage was not painted frame by frame")
            self.assertLessEqual(after["overlayLayerPaints"] - during["overlayLayerPaints"], 2,
                                 "the cached layer was drawn again on the passage's frames")
        rendered = self.run_stage()
        passage = rendered["queuePassage"]
        check(passage)
        self.assertEqual((passage["passStrength"], passage["seconds"]), (.35, .8))
        cards = {card["uid"]: card for card in passage["cards"]}
        self.assertEqual(set(cards), {f"next-{i}" for i in range(1, shown + 2)})
        started = cards["next-1"]
        self.assertEqual((started["from"], started["to"], started["left"]), (1, 0, True))
        self.assertAlmostEqual(started["destination"][0], started["origin"][0] - stride, delta=1)
        bounds = {track["uid"]: track["bounds"] for track in rendered["queuePreview"]}
        for i in range(2, shown + 1):
            card = cards[f"next-{i}"]
            self.assertEqual((card["from"], card["to"], card["left"]), (i, i - 1, False))
            self.assertAlmostEqual(card["origin"][0] - card["destination"][0], stride, delta=1)
            self.assertEqual(card["toBounds"], bounds[f"next-{i}"])
        new = cards[f"next-{shown + 1}"]
        self.assertEqual((new["from"], new["to"], new["left"]), (0, shown, False))
        self.assertAlmostEqual(new["origin"][0] - new["destination"][0], stride, delta=1)
        self.assertEqual(new["toBounds"], bounds[f"next-{shown + 1}"])

    def test_playback_is_explicit_attributed_and_uses_monotonic_canonical_state(self):
        admin_token_file(self.folder).write_text("private-fixture-token")
        stamp = int(time.time() * 1000)
        self.state["spotify"] = {"connected": True, "observedAt": stamp}
        self.state["playbackState"] = {"paused": True, "buffering": False, "device": {"id": "fixture-device"}}
        self.state["nowPlaying"].update(uid="fixture-current", paused=True, playing=False, clockValid=True,
                                        requestedBy="Private guest", dedication="Keep canonical metadata.")
        self.write_state(); self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        control = lambda: self.run_stage()["playbackControl"]
        click = lambda: self.client.request("widget.click", {"objectName": "partyPlaybackButton"})
        self.eventually(lambda: control()["enabled"] and control()["paused"], "fresh paused playback was not available")
        self.assertFalse(self.server.playback_requests)
        self.run_stage(composerDraft={"text": "Keep the exact live intent private.", "cursor": 16, "anchor": 5})
        draft, bounds = self.editor_draft(), self.magic_bounds()
        self.server.playback_reply_gate = threading.Event(); click()
        try:
            self.eventually(lambda: len(self.server.playback_requests) == 1 and control()["busy"], "explicit click did not issue the guarded request")
            self.assertTrue(control()["paused"], "the native view optimistically changed before confirmation")
            self.assertEqual(self.server.playback_requests[0], {"paused": False, "expectedCurrentUid": "fixture-current",
                             "expectedDeviceId": "fixture-device", "source": "native"})
            self.assertEqual(self.server.playback_operators, ["qtra-native"])
            click(); self.assertEqual(len(self.server.playback_requests), 1, "an in-flight click dispatched twice")
        finally:
            self.server.playback_reply_gate.set()
        self.eventually(lambda: control()["enabled"] and not control()["paused"] and self.server.state_reads == 1,
                        "confirmed playback did not refresh the service's state")
        self.assertEqual(self.editor_draft(), draft)
        self.assertNotIn("private-fixture-token", json.dumps(self.run_stage()), "private authentication leaked in native status")

        self.server.playback_error = {"error": "Reply lost after dispatch", "dispatched": True}
        click()
        self.eventually(lambda: control()["enabled"] and control()["paused"] and self.server.state_reads == 2,
                        "uncertain playback did not refresh its actual result")
        self.assertEqual(len(self.server.playback_requests), 2, "uncertain transport was retried automatically")
        self.assertEqual(self.server.playback_commands, [False, True])

        self.server.playback_error = None
        self.server.state_reply_gate = threading.Event(); click()
        try:
            self.eventually(lambda: self.server.state_reads == 3, "the state refresh did not start")
            self.state = copy.deepcopy(self.server.state_snapshot)
            self.state["revision"] += 1
            self.state["spotify"]["observedAt"] = int(time.time() * 1000) + 1
            self.state["nowPlaying"].update(uid="newer-occurrence", title="Newer canonical observation", requestedBy="New guest")
            self.state["queue"] = [{"uid": "canonical-next", "title": "Canonical queue metadata", "artist": "Fixture band"}]
            self.write_state()
            self.eventually(lambda: self.run_stage()["trackTitle"] == "Newer canonical observation", "newer file observation did not arrive")
        finally:
            self.server.state_reply_gate.set()
        self.eventually(lambda: not control()["busy"], "the HTTP state refresh did not finish")
        self.assertEqual(self.run_stage()["trackTitle"], "Newer canonical observation", "older HTTP data overwrote a newer file observation")
        self.eventually(lambda: self.run_stage()["queuePreview"] and self.run_stage()["queuePreview"][0]["uid"] == "canonical-next",
                        "the raw command queue replaced the request metadata from the service")
        self.assertEqual(self.editor_draft(), draft)
        self.assertEqual(self.magic_bounds(), bounds)

        attempts = len(self.server.playback_requests)
        valid = copy.deepcopy(self.state)
        for index, mode in enumerate(("stale", "disconnected", "buffering", "invalid", "uid", "device"), 1):
            self.state = copy.deepcopy(valid); self.state["revision"] += index
            self.state["spotify"]["observedAt"] = int(time.time() * 1000)
            if mode == "stale": self.state["spotify"]["observedAt"] -= 11000
            elif mode == "disconnected": self.state["spotify"]["connected"] = False
            elif mode == "buffering": self.state["nowPlaying"]["buffering"] = True
            elif mode == "invalid": self.state["nowPlaying"]["clockValid"] = False
            elif mode == "uid": self.state["nowPlaying"]["uid"] = ""
            else: self.state["playbackState"]["device"] = {}
            self.write_state()
            self.eventually(lambda: self.run_stage()["revision"] == self.state["revision"] and not control()["enabled"], f"{mode} control stayed enabled")
            click(); self.assertEqual(len(self.server.playback_requests), attempts, f"{mode} click reached transport")
            self.key("ctrl+n"); self.key("ctrl+b")
            self.assertFalse(self.server.skip_requests, f"{mode} next/previous reached transport")

    def test_track_progress_holds_invalid_future_and_stale_actual_clocks(self):
        stamp = int(time.time() * 1000)
        self.state["spotify"] = {"connected": True, "observedAt": stamp}
        self.state["nowPlaying"].update(uid="progress-fixture", clockValid=True, playing=True, paused=False,
                                        buffering=False, progressMs=1000, observedAt=stamp)
        self.write_state(); self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        self.eventually(lambda: self.run_stage()["trackProgressMs"] > 1050, "the valid progress clock did not advance")
        before = self.run_stage()["trackProgressMs"]
        def observe(**fields):
            self.state["nowPlaying"].update(fields); self.state["revision"] += 1
            self.write_state()
            self.eventually(lambda: self.run_stage()["revision"] == self.state["revision"], "the progress observation did not arrive")
        observe(clockValid=False, progressMs=0, observedAt=int(time.time() * 1000) + 60000)
        held = self.run_stage()["trackProgressMs"]
        self.assertGreaterEqual(held, before, "an invalid numeric compatibility field replaced the last accepted position")
        self.assertFalse(self.run_stage()["trackClockValid"])
        time.sleep(.2); self.assertEqual(self.run_stage()["trackProgressMs"], held)
        observe(clockValid=True, progressMs=2000, observedAt=int(time.time() * 1000) - 9800)
        self.eventually(lambda: self.run_stage()["trackProgressMs"] == 12000, "the bar did not stop at the 10-second observation deadline")
        time.sleep(.2); self.assertEqual(self.run_stage()["trackProgressMs"], 12000)
        observe(progressMs=0, observedAt=int(time.time() * 1000) + 60000)
        self.assertEqual(self.run_stage()["trackProgressMs"], 12000, "a future source timestamp moved the held bar")
        observe(playing=False, paused=True, progressMs=0, observedAt=None)
        self.assertEqual(self.run_stage()["trackProgressMs"], 0, "a valid paused zero position was discarded")
        time.sleep(.2); self.assertEqual(self.run_stage()["trackProgressMs"], 0)

    def configure_source_lyrics(self, uid="source-1", uri="spotify:track:0000000000000000000001"):
        admin_token_file(self.folder).write_text("private-fixture-token")
        stamp = int(time.time() * 1000)
        self.state["spotify"] = {"connected": True, "observedAt": stamp}
        self.state["playbackState"] = {"paused": True, "buffering": False, "clockValid": True,
                                       "device": {"id": "fixture-device"}}
        self.state["nowPlaying"].update(uid=uid, uri=uri, paused=True, playing=False, buffering=False,
                                        clockValid=True, progressMs=1500, durationMs=20000, observedAt=stamp)
        self.write_state()
        self.run_stage(stateFile=str(self.state_file), fullscreen=False, lyricsMode=False)

    def source_lyric_result(self, timing="line", words=None):
        words = words or ["Roboti čuvaju ritam.", "Sad je red na prijatelje.", "Jutro nosi novi refren."]
        return {"availability": "ready", "timing": timing,
                "provider": {"name": "Privatni izvor", "attribution": "Originalni tekst privatne probe",
                             "sourceUrl": "https://example.test/original"},
                "lines": [{"text": word, "startMs": (1000 + i * 2000 if timing == "line" else None)}
                          for i, word in enumerate(words)]}

    def publish_source_lyrics(self, **track):
        stamp = int(time.time() * 1000)
        self.state["spotify"]["observedAt"] = stamp
        self.state["nowPlaying"]["observedAt"] = stamp
        self.state["nowPlaying"].update(track)
        self.state["revision"] += 1; self.write_state()
        self.eventually(lambda: self.run_stage()["revision"] == self.state["revision"], "source lyric state did not arrive")
        return self.run_stage()["sourceLyrics"]

    def test_source_lyrics_line_static_clock_and_editor(self):
        self.server.lyrics_results["source-1"] = self.source_lyric_result()
        self.configure_source_lyrics()
        windows = subprocess.check_output(["xdotool", "search", "--pid", str(self.process.pid), "--name", "LARICS"],
                                          env=self.environment, text=True).splitlines()
        subprocess.run(["xdotool", "windowsize", windows[-1], "2560", "1600"], env=self.environment, check=True)
        subprocess.run(["xdotool", "windowfocus", windows[-1]], env=self.environment, check=True)
        self.run_stage(stateFile=str(self.state_file), composerDraft={"text": "Sačuvaj ovu skicu.", "cursor": 13, "anchor": 4,
                                     "query": "Sačuvaj ovu skicu.", "queryCursor": 13, "queryAnchor": 4})
        self.client.request("object.invoke", {"objectName": "partyMessage", "method": "setFocus"})
        self.eventually(lambda: self.client.request("object.get", {"objectName": "partyMessage", "property": "focus"}),
                        "the private composer did not gain focus before opening lyrics")
        draft, bounds = self.editor_draft(), self.magic_bounds()
        # The lines are read in the background, with the screen closed, so
        # opening it shows them at once and does not read them again.
        self.eventually(lambda: self.run_stage()["sourceLyrics"]["state"] == "ready", "the lines were not read in the background")
        closed = self.run_stage()["sourceLyrics"]
        self.assertFalse(closed["open"]); self.assertTrue(closed["needed"])
        self.assertEqual(len(self.server.lyrics_requests), 1)
        self.run_stage(lyricsMode=True)
        frame = self.run_stage()["sourceLyrics"]
        self.assertEqual(frame["state"], "ready", "opening the screen did not show the lines read before")
        self.assertFalse(self.run_stage()["karaoke"]["waiting"], "opening on ready lines went through a wait")
        self.assertEqual(len(self.server.lyrics_requests), 1, "opening the screen read the lines again")
        self.assertEqual((frame["text"], frame["nextText"], frame["lineIndex"]),
                         ("Roboti čuvaju ritam.", "Sad je red na prijatelje.", 0))
        self.assertEqual((frame["timing"], frame["clockState"], frame["positionMs"]), ("line", "paused", 1500))
        self.assertTrue(self.client.request("object.get", {"objectName": "partyMessage", "property": "focus"}),
                        "opening source lines changed the established editor focus")
        self.eventually(lambda: "note" in self.run_stage()["karaoke"], "source lyrics were not painted")
        self.assertEqual(self.run_stage()["karaoke"]["note"], [], "line timing invented a syllable-following note")
        lyric_bounds = self.run_stage()["karaoke"]["bounds"]
        request = self.server.lyrics_requests[0]
        self.assertEqual(set(request["query"]), {"requestId", "expectedCurrentUid", "expectedUri", "expectedDeviceId"})
        self.assertTrue(all(len(value) == 1 for value in request["query"].values()))
        self.assertEqual(request["query"]["expectedCurrentUid"], ["source-1"])
        self.assertEqual(request["query"]["expectedUri"], [self.state["nowPlaying"]["uri"]])
        self.assertEqual(request["query"]["expectedDeviceId"], ["fixture-device"])
        self.assertEqual((request["authorization"], request["operator"]), ("Bearer private-fixture-token", "qtra-native"))
        self.assertNotIn("private-fixture-token", json.dumps(self.run_stage()))
        capture = os.environ.get("PARTY_SOURCE_LYRICS_CAPTURE")
        if capture:
            self.capture_window(str(Path(capture).with_name("native-source-lyrics-line.png")))
        time.sleep(.15)
        self.assertEqual(self.run_stage()["sourceLyrics"]["positionMs"], 1500)
        frame = self.publish_source_lyrics(progressMs=3500)
        self.assertEqual(frame["lineIndex"], 1)
        frame = self.publish_source_lyrics(progressMs=0, clockValid=False)
        self.assertEqual((frame["positionMs"], frame["clockState"]), (3500, "held"))
        self.state["playbackState"]["paused"] = False
        frame = self.publish_source_lyrics(progressMs=4000, clockValid=True, paused=False, playing=True,
                                          observedAt=int(time.time() * 1000) - 11000)
        self.assertEqual((frame["positionMs"], frame["clockState"]), (14000, "held"))
        self.state["playbackState"]["paused"] = True
        self.publish_source_lyrics(progressMs=1200, paused=True, playing=False)
        self.assertEqual(len(self.server.lyrics_requests), 1, "clock-only updates refetched source lyrics")
        words = ["<b>Ovo je običan tekst.</b>"] + [f"Privatni redak broj {i}: prijatelji ostaju zajedno." for i in range(1, 22)]
        self.server.lyrics_results["source-2"] = self.source_lyric_result("none", words)
        self.publish_source_lyrics(uid="source-2", uri="spotify:track:0000000000000000000002")
        self.eventually(lambda: self.run_stage()["sourceLyrics"]["staticTextVisible"], "untimed source text was not displayed")
        static = self.run_stage()["sourceLyrics"]
        self.assertEqual((static["timing"], static["clockState"]), ("none", "untimed"))
        self.assertEqual(self.client.request("object.get", {"objectName": "partySourceLyricsText", "property": "plainText"}), "\n".join(words))
        self.assertGreater(static["scrollMaximum"], 0, "untimed lyrics were truncated rather than scrollable")
        self.client.request("object.set", {"objectName": "partySourceLyricsScroll", "property": "value", "value": 70})
        self.publish_source_lyrics(progressMs=2000)
        self.assertEqual(self.run_stage()["sourceLyrics"]["scrollValue"], 70, "clock poll reset the static text scroll")
        self.assertEqual(self.run_stage()["karaoke"]["bounds"], lyric_bounds)
        self.assertEqual(self.editor_draft(), draft); self.assertEqual(self.magic_bounds(), bounds)
        self.assertTrue(self.client.request("object.get", {"objectName": "partyMessage", "property": "focus"}))
        if capture:
            self.capture_window(str(Path(capture).with_name("native-source-lyrics-static.png")))
        self.state["karaoke"] = {"enabled": True, "source": "manual", "title": "Ručna originalna proba", "status": "paused",
                                 "positionMs": 1500, "sampledAt": int(time.time() * 1000), "durationMs": 8000,
                                 "lines": [{"text": "Ručno zadani redak.", "startMs": 1000, "endMs": 6000,
                                            "syllables": [{"text": "Ručno zadani redak.", "startMs": 1000, "endMs": 6000}]}]}
        self.publish_source_lyrics()
        self.assertTrue(self.run_stage()["karaoke"]["manual"], "provider text replaced an explicit manual rehearsal")
        self.assertFalse(self.run_stage()["sourceLyrics"]["open"])
        self.assertFalse(self.run_stage()["sourceLyrics"]["staticTextVisible"])
        self.assertEqual(len(self.server.lyrics_requests), 2)
        self.assertFalse(self.server.playback_requests or self.server.skip_requests or self.server.requests or self.server.message_attempts)

    def test_the_lyrics_card_comes_goes_and_changes_by_the_fade(self):
        """The lyrics card comes onto the screen and leaves it by
        scene::Fade: opening fades it in, closing fades it out. When the song
        changes, the old lines fade out over the new; the untimed text fades
        in with its content."""
        self.server.lyrics_results["source-1"] = self.source_lyric_result(words=["Prva pjesma.", "Prvi drugi redak."])
        self.configure_source_lyrics()
        self.eventually(lambda: self.run_stage()["sourceLyrics"]["state"] == "ready", "the lines were not read in the background")

        def samples(field, until, seconds=3, where=lambda stage: stage["karaoke"]):
            seen, deadline = [], time.time() + seconds
            while time.time() < deadline:
                value = where(self.run_stage())[field]
                seen.append(value)
                if until(value):
                    break
            return seen

        self.run_stage(lyricsMode=True)
        rising = samples("cardShown", lambda value: value >= 1)
        self.assertEqual(rising[-1], 1, rising)
        self.assertTrue(any(0 < value < 1 for value in rising), f"the card did not fade in: {rising}")
        self.assertEqual(self.run_stage()["karaoke"]["text"], "Prva pjesma.")

        self.server.lyrics_results["source-2"] = self.source_lyric_result(words=["Druga pjesma.", "Drugi drugi redak."])
        self.publish_source_lyrics(uid="source-2", uri="spotify:track:0000000000000000000002")
        self.assertGreater(self.run_stage()["karaoke"]["leaving"], 0, "the old lines vanished at once")
        falling = samples("leaving", lambda value: value == 0)
        self.assertEqual(falling[-1], 0, falling)
        self.eventually(lambda: self.run_stage()["karaoke"]["text"] == "Druga pjesma.", "the new lines did not arrive")

        words = [f"Privatni redak broj {i}: prijatelji ostaju zajedno." for i in range(1, 12)]
        self.server.lyrics_results["source-3"] = self.source_lyric_result("none", words)
        self.publish_source_lyrics(uid="source-3", uri="spotify:track:0000000000000000000003")
        coming = samples("staticTextOpacity", lambda value: value >= 1, where=lambda stage: stage["sourceLyrics"])
        self.assertEqual(coming[-1], 1, coming)
        self.assertTrue(any(0 < value < 1 for value in coming), f"the untimed text did not fade in: {coming}")

        self.run_stage(lyricsMode=False)
        closing = samples("cardShown", lambda value: value <= 0)
        self.assertEqual(closing[-1], 0, closing)
        self.assertTrue(any(0 < value < 1 for value in closing), f"the card did not fade out: {closing}")
        self.eventually(lambda: not self.run_stage()["sourceLyrics"]["staticTextVisible"], "the untimed text stayed after the card left")
        self.assertFalse(self.server.playback_requests or self.server.skip_requests or self.server.requests or self.server.message_attempts)

    def test_source_lyrics_old_target_close_base_and_release(self):
        old_gate = threading.Event(); self.addCleanup(old_gate.set)
        self.server.lyrics_gates["source-1"] = old_gate
        self.server.lyrics_results["source-1"] = self.source_lyric_result(words=["Stari redak."])
        self.configure_source_lyrics()
        self.run_stage(stateFile=str(self.state_file), lyricsMode=True)
        self.eventually(lambda: len(self.server.lyrics_requests) == 1, "initial read was not admitted")
        self.server.lyrics_results["source-repeat"] = self.source_lyric_result(words=["Nova pojava iste pjesme."])
        self.publish_source_lyrics(uid="source-repeat")
        self.eventually(lambda: self.run_stage()["sourceLyrics"]["text"] == "Nova pojava iste pjesme.", "new occurrence did not replace old lookup")
        old_gate.set(); time.sleep(.15)
        self.assertEqual(self.run_stage()["sourceLyrics"]["text"], "Nova pojava iste pjesme.")
        close_gate = threading.Event(); self.addCleanup(close_gate.set)
        self.server.lyrics_gates["source-close"] = close_gate
        self.server.lyrics_results["source-close"] = self.source_lyric_result(words=["Kasni zatvoreni odgovor."])
        self.publish_source_lyrics(uid="source-close")
        self.eventually(lambda: len(self.server.lyrics_requests) == 3, "close-race read was not admitted")
        # Closing the screen keeps the read: the lines are read for the song
        # playing whether the screen is open or not.
        self.run_stage(lyricsMode=False); close_gate.set()
        self.eventually(lambda: self.run_stage()["sourceLyrics"]["state"] == "ready", "a read finishing while closed was dropped")
        self.assertFalse(self.run_stage()["sourceLyrics"]["open"] or self.run_stage()["karaoke"]["available"])
        self.run_stage(lyricsMode=True)
        self.assertEqual(self.run_stage()["sourceLyrics"]["text"], "Kasni zatvoreni odgovor.", "reopening did not show the kept lines")
        self.assertEqual(len(self.server.lyrics_requests), 3, "reopening read the kept lines again")
        ids = [request["query"]["requestId"][0] for request in self.server.lyrics_requests]
        self.assertEqual(len(ids), len(set(ids)), "a read reused an old generation ID")

        base_gate = threading.Event(); self.addCleanup(base_gate.set)
        self.server.lyrics_gates["source-base"] = base_gate
        self.server.lyrics_results["source-base"] = self.source_lyric_result(words=["Stari servis."])
        self.publish_source_lyrics(uid="source-base")
        self.eventually(lambda: len(self.server.lyrics_requests) == 4, "old-base read was not admitted")
        other = ThreadingHTTPServer(("127.0.0.1", 0), Service)
        self.assertNotEqual(other.server_port, 8787)
        for name in ("state_reads", "state_snapshot", "state_reply_gate", "chat_requests", "chat_finished", "chat_reply_gate",
                     "messages", "withdrawn_ids", "llm", "message_work"):
            setattr(other, name, getattr(self.server, name))
        other.lyrics_requests = []; other.lyrics_gates = {}; other.lyrics_statuses = {}; other.lyrics_mutators = {}
        other.lyrics_results = {"source-base": self.source_lyric_result(words=["Drugi privatni izvor."])}
        thread = threading.Thread(target=other.serve_forever, daemon=True); thread.start()
        self.addCleanup(lambda: (other.shutdown(), other.server_close(), thread.join(3)))
        self.request_base_url = f"http://127.0.0.1:{other.server_port}"
        self.run_stage(requestBaseUrl=self.request_base_url)
        self.eventually(lambda: self.run_stage()["sourceLyrics"]["text"] == "Drugi privatni izvor.", "new base did not supply its own source")
        base_gate.set(); time.sleep(.15)
        self.assertEqual(self.run_stage()["sourceLyrics"]["text"], "Drugi privatni izvor.")
        self.assertEqual(len(other.lyrics_requests), 1)
        self.assertNotEqual(other.lyrics_requests[0]["query"]["requestId"], self.server.lyrics_requests[-1]["query"]["requestId"])

        release_gate = threading.Event(); self.addCleanup(release_gate.set)
        other.lyrics_gates["source-release"] = release_gate
        other.lyrics_results["source-release"] = self.source_lyric_result(words=["Odgovor starog modula."])
        self.publish_source_lyrics(uid="source-release")
        self.eventually(lambda: len(other.lyrics_requests) == 2, "release-race read was not admitted")
        self.run_stage(restore=True); release_gate.set()
        other.lyrics_results["source-release"] = self.source_lyric_result(words=["Nova generacija prikaza."])
        self.run_stage(stateFile=str(self.state_file))
        self.eventually(lambda: self.run_stage()["sourceLyrics"]["text"] == "Nova generacija prikaza.", "released reply reached the new stage")
        self.assertIsNone(self.process.poll())
        self.assertFalse(self.server.playback_requests or self.server.skip_requests or self.server.requests or self.server.message_attempts)

    def test_the_desk_bounds_what_it_sends_by_what_the_service_publishes(self):
        """The service states the bounds on guest input and publishes them in
        its state (limits.guestInput), and the desk does not keep bounds of its
        own."""
        self.run_stage(stateFile=str(self.state_file))
        self.run_stage(panel=True)
        self.eventually(lambda: self.run_stage()["guestInput"] == GUEST_INPUT, "the desk did not take the published bounds")
        self.assertEqual(self.client.request("object.get", {"objectName": "partyName", "property": "maxLength"}),
                         GUEST_INPUT["name"]["longest"])
        # A smaller published bound reaches the desk with the next state.
        self.state["limits"] = {"guestInput": {**copy.deepcopy(GUEST_INPUT), "message": {"longest": 12}}}
        self.state["revision"] += 1; self.write_state()
        self.eventually(lambda: self.run_stage()["guestInput"]["message"] == {"longest": 12}, "the new bound did not reach the desk")
        sent = len(self.server.messages)
        self.set_text("partyMessage", "Pozdrav, DJ! Kako si?"); self.key("Return")
        self.eventually(lambda: "do 12 znakova" in self.run_stage()["panelNotice"], "a message over the published bound was not refused")
        self.assertEqual(len(self.server.messages), sent)
        # Without published bounds, the desk refuses to send a bounded field,
        # such as a message.
        del self.state["limits"]
        self.state["revision"] += 1; self.write_state()
        self.eventually(lambda: self.run_stage()["guestInput"] == {}, "the desk kept bounds removed from the state")
        self.set_text("partyMessage", "Pozdrav, DJ!"); self.key("Return")
        self.eventually(lambda: "nije javio" in self.run_stage()["panelNotice"], "the desk sent without the service's bounds")
        self.assertEqual(len(self.server.messages), sent)

    def test_source_lyrics_unavailable_errors_and_response_bounds(self):
        self.configure_source_lyrics()
        self.run_stage(stateFile=str(self.state_file), lyricsMode=True)
        self.eventually(lambda: self.run_stage()["sourceLyrics"]["state"] == "unavailable", "missing source was not reported")
        self.assertFalse(self.run_stage()["karaoke"]["available"])
        self.server.lyrics_results["instrumental"] = {"availability": "instrumental", "timing": "none", "lines": [],
            "provider": {"name": "Privatni izvor", "attribution": "Instrumentalna proba", "sourceUrl": None}}
        self.publish_source_lyrics(uid="instrumental")
        self.eventually(lambda: self.run_stage()["sourceLyrics"]["state"] == "instrumental", "explicit instrumental result was lost")
        self.assertIn("instrumental", self.run_stage()["sourceLyrics"]["reason"])
        self.assertEqual(self.run_stage()["sourceLyrics"]["provider"], "Instrumentalna proba")
        # The stage accepts an answer to its own request within its byte
        # limit. The service sets the rules for a payload's contents and checks
        # every answer before serving it (booth/service/lyrics.py,
        # validate_result, tested in booth/service/test_lyrics.py).
        mutations = {
            "wrong-id": lambda payload: payload.update(requestId="other-generation"),
            "wrong-target": lambda payload: payload["target"].update(uid="another-occurrence"),
            "oversized": lambda payload: payload["lines"][0].update(text="x" * (2 * 1024 * 1024 + 1)),
        }
        for uid, mutate in mutations.items():
            with self.subTest(uid=uid):
                self.server.lyrics_results[uid] = self.source_lyric_result()
                self.server.lyrics_mutators[uid] = mutate
                self.publish_source_lyrics(uid=uid)
                self.eventually(lambda: self.run_stage()["sourceLyrics"]["state"] == "error", "invalid source response was accepted")
                frame = self.run_stage()["karaoke"]
                self.assertFalse(frame["available"]); self.assertEqual((frame["text"], frame["nextText"]), ("", ""))
        for uid, code in (("stale", 409), ("failed", 503)):
            self.server.lyrics_results[uid] = {"error": "Private fixture failure", "code": "stale_target" if code == 409 else "lyrics_read_failed"}
            self.server.lyrics_statuses[uid] = code
            self.publish_source_lyrics(uid=uid)
            self.eventually(lambda: self.run_stage()["sourceLyrics"]["state"] == "error", "HTTP source failure did not settle")
        count = len(self.server.lyrics_requests)
        self.publish_source_lyrics(progressMs=1600)
        time.sleep(.15)
        self.assertEqual(len(self.server.lyrics_requests), count, "failed source read retried automatically")
        # Opening the screen after a failed read tries it once more.
        self.run_stage(lyricsMode=False); self.run_stage(lyricsMode=True)
        self.eventually(lambda: len(self.server.lyrics_requests) == count + 1, "opening after a failure did not read again")
        self.assertFalse(self.server.playback_requests or self.server.skip_requests or self.server.requests or self.server.message_attempts)

    def test_lyrics_toggle_matches_occurrence_and_preserves_editor(self):
        self.state["nowPlaying"].update(uid="lyrics-first", uri="spotify:track:first", paused=True, playing=False, clockValid=True)
        self.state["spotify"] = {"connected": True}
        self.write_state(); self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        windows = subprocess.check_output(["xdotool", "search", "--pid", str(self.process.pid), "--name", "LARICS"],
                                          env=self.environment, text=True).splitlines()
        subprocess.run(["xdotool", "windowsize", windows[-1], "2560", "1600"], env=self.environment, check=True)
        self.run_stage(composerDraft={"text": "Za prijatelje: sačuvaj ovaj tekst.", "cursor": 25, "anchor": 4,
                                     "query": "Atomic Song", "queryCursor": 7, "queryAnchor": 2,
                                     "selectedTrack": {"id": "selected", "uri": "spotify:track:selected", "title": "Another requested song"}})
        self.set_text("partyName", "Private listener")
        draft, bounds = self.editor_draft(), self.magic_bounds()
        window = {key: self.client.request("object.get", {"objectName": "mainWindow", "property": key})
                  for key in ("visible", "fullScreen")}
        self.assertFalse(self.run_stage()["karaoke"]["mode"])
        self.key("ctrl+l")
        self.eventually(lambda: self.run_stage()["karaoke"].get("bounds"), "Ctrl+L did not open the fixed lyric panel")
        frame = self.run_stage()["karaoke"]
        self.assertTrue(frame["mode"] and frame["panelVisible"])
        self.assertFalse(frame["available"] or frame["active"])
        self.assertEqual(frame["title"], "Atomic Song")
        self.assertEqual(frame["text"], "")
        self.assertIn("Čekam potvrđenu pjesmu", frame["reason"])
        lyric_bounds = frame["bounds"]
        action = next(item for item in self.run_stage()["shortcutControls"] if item["key"] == "Ctrl+L")
        self.assertTrue(action["checked"] and action["enabled"])
        self.assertFalse(action["autoRepeat"])
        self.assertTrue(self.client.request("object.get", {"objectName": "partyMessage", "property": "focus"}))
        capture = os.environ.get("PARTY_LYRICS_CAPTURE")
        if capture:
            self.capture_window(str(Path(capture).with_name("native307-lyrics-unavailable.png")))
        self.state["karaoke"] = {"enabled": True, "title": "The prepared cue title", "source": "spotify", "status": "paused",
                                 "trackUid": "lyrics-first", "trackUri": "spotify:track:first", "durationMs": 9000,
                                 "positionMs": 1500, "sampledAt": int(time.time() * 1000), "clockState": "paused",
                                 "lines": [{"text": "Roboti pjevaju.", "startMs": 1000, "endMs": 3800,
                                            "syllables": [{"text": "Roboti ", "startMs": 1000, "endMs": 2200},
                                                          {"text": "pjevaju.", "startMs": 2400, "endMs": 3800}]},
                                           {"text": "Sad je red na vas.", "startMs": 5000, "endMs": 8000,
                                            "syllables": [{"text": "Sad je red na vas.", "startMs": 5000, "endMs": 8000}]}]}

        def publish():
            self.state["revision"] += 1; self.write_state()
            self.eventually(lambda: self.run_stage()["revision"] == self.state["revision"], "lyric identity change did not arrive")
            return self.run_stage()["karaoke"]

        frame = publish()
        self.assertTrue(frame["available"] and frame["active"])
        self.assertEqual(frame["text"], "Roboti pjevaju.")
        self.assertEqual(frame["title"], "Atomic Song", "the prepared sheet title replaced actual current-song metadata")
        self.eventually(lambda: "note" in self.run_stage()["karaoke"], "the matched lyric was not rendered")
        self.assertEqual(self.run_stage()["karaoke"]["bounds"], lyric_bounds)
        if capture:
            self.capture_window(capture)
        self.state["nowPlaying"]["uri"] = "spotify:track:relinked"
        self.assertTrue(publish()["available"], "a relinked URI broke the authoritative occurrence binding")
        self.state["nowPlaying"]["uid"] = "lyrics-second"
        frame = publish()
        self.assertFalse(frame["available"], "old-occurrence lyrics appeared for a repeat of the same song")
        self.assertEqual((frame["text"], frame["nextText"]), ("", ""))
        self.state["karaoke"]["trackUid"] = ""
        self.assertFalse(publish()["available"], "a preloaded URI sheet appeared before occurrence binding")
        self.state["karaoke"]["trackUid"] = "lyrics-second"
        self.assertTrue(publish()["available"])
        self.state["karaoke"]["clockState"] = "unmatched"
        self.assertFalse(publish()["available"])
        self.state["karaoke"]["clockState"] = "disconnected"
        self.state["spotify"]["connected"] = False
        frame = publish()
        self.assertEqual(frame["status"], "waiting")
        self.assertEqual(frame["text"], "")
        self.assertIn("Spotify vezu", frame["reason"])
        self.state["karaoke"].update(source="manual", title="Originalna ručna proba", clockState="paused")
        frame = publish()
        self.assertTrue(frame["available"] and frame["manual"])
        self.assertEqual(frame["title"], "Originalna ručna proba")
        self.client.request("widget.click", {"objectName": "partyLyricsShortcutButton"})
        self.assertFalse(self.run_stage()["karaoke"]["mode"])
        self.assertNotIn("bounds", self.run_stage()["karaoke"])
        self.assertEqual(self.editor_draft(), draft); self.assertEqual(self.magic_bounds(), bounds)
        self.assertTrue(self.client.request("object.get", {"objectName": "partyMessage", "property": "focus"}))
        self.assertEqual(self.client.request("object.get", {"objectName": "partyName", "property": "text"}), "Private listener")
        for key, value in window.items():
            self.assertEqual(self.client.request("object.get", {"objectName": "mainWindow", "property": key}), value)
        self.assertFalse(self.server.playback_requests or self.server.skip_requests or self.server.requests or self.server.message_attempts,
                         "the local lyrics toggle issued a transport or guest submission")
        self.key("ctrl+l")
        saved = self.run_stage(getComposerDraft=True)["composerDraft"]
        self.run_stage(restore=True)
        self.run_stage(stateFile=str(self.state_file), composerDraft=saved)
        self.assertTrue(self.run_stage()["karaoke"]["mode"], "a stage reload lost the local lyric-mode choice")
        self.assertEqual(self.editor_draft(), draft)
        self.assertTrue(next(item for item in self.run_stage()["shortcutControls"] if item["key"] == "Ctrl+L")["checked"])

    def check_text_report(self, report):
        self.assertEqual(report["overflow"], [], "text left its box")
        for name, fit in report["boxes"].items():
            box, bounds = fit["box"], fit["bounds"]
            inside = (bounds[0] >= box[0] - 1 and bounds[1] >= box[1] - 1
                      and bounds[0] + bounds[2] <= box[0] + box[2] + 1 and bounds[1] + bounds[3] <= box[1] + box[3] + 1)
            self.assertTrue(inside, f"{name} left its box: {fit}")

    def sample_text(self, required, cut, seconds):
        # Text shows at different times, so the stage's text report is sampled
        # until every box has been seen, and every sample is checked.
        seen, shortened = set(), set()
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline and not (required <= seen and set(cut) <= shortened):
            report = self.run_stage()["text"]
            self.check_text_report(report)
            seen |= report["boxes"].keys(); shortened |= set(report["shortened"])
            time.sleep(.15)
        self.assertLessEqual(required, seen, f"never drawn: {sorted(required - seen)}")
        for name in cut:
            self.assertIn(name, shortened, f"{name} was not cut although its text is far too long")

    def test_every_text_box_keeps_long_text_inside(self):
        # Every text box on the stage gets a text far too long for it. Each one
        # shrinks, wraps and is cut at a whole word with "…" by the shared
        # fitting rule (include/demo/text_fit.h), so its lines stay in its box.
        long_text = " ".join(["Ovo", "je", "namjerno", "predugačak", "tekst", "za", "svaku", "kutiju", "na", "pozornici"] * 12)
        long_word = "Riječbezikakvograzmakaodpočetkadokrajakojasenemožeprelomiti" * 3
        photo = self.folder / "long-caption.ppm"
        photo.write_bytes(b"P6\n16 9\n255\n" + bytes(200 for _ in range(16 * 9 * 3)))
        now = int(time.time() * 1000)
        self.state["nowPlaying"] = {"title": long_text, "artist": long_word, "playing": True, "durationMs": 180000,
                                    "progressMs": 30000, "observedAt": now}
        self.state["requestUrl"] = "http://" + long_word + ".example:8787/zahtjev"
        self.state["queue"] = ([{"title": long_text, "artist": long_word, "uid": f"long-{i}"} for i in range(3)]
                               + [{"title": long_word, "status": "pending", "uid": "long-pending"}])
        self.state["caption"] = {"id": "long-caption", "text": long_text, "seconds": 60, "createdAt": now}
        self.state["bookMoment"] = {"imagePath": str(photo), "title": long_text, "page": 307, "expiresAt": now + 600000}
        self.state["karaoke"] = {"enabled": True, "title": long_text, "source": "manual", "status": "paused",
                                 "durationMs": 90000, "positionMs": 1500, "sampledAt": now, "offsetMs": 0,
                                 "lines": [{"text": long_text, "startMs": 1000, "endMs": 60000,
                                            "syllables": [{"text": long_text, "startMs": 1000, "endMs": 60000}]},
                                           {"text": long_text, "startMs": 61000, "endMs": 80000,
                                            "syllables": [{"text": long_text, "startMs": 61000, "endMs": 80000}]}]}
        self.state["revision"] += 1
        self.write_state()
        self.run_stage(stateFile=str(self.state_file), fullscreen=False, lyricsMode=True)
        windows = subprocess.check_output(["xdotool", "search", "--pid", str(self.process.pid), "--name", "LARICS"],
                                          env=self.environment, text=True).splitlines()
        subprocess.run(["xdotool", "windowsize", "--sync", windows[-1], "2560", "1600"], env=self.environment, check=True)
        self.eventually(lambda: self.run_stage()["revision"] == self.state["revision"], "the long state did not arrive")

        sample = self.sample_text

        # Commands put long text into the notice and the countdown finale. The
        # countdown command keeps 40 characters of its finale, and the chat area
        # holds this notice, so both only have to fit.
        self.magic("/" + long_word)
        self.set_text("partyMessage", "/odbrojavanje 1 " + long_text)
        self.key("Return")
        sample({"header.title", "header.subtitle", "playing.state", "playing.title", "playing.artist", "request.heading",
                "request.body", "request.shortcut", "request.url", "queue.1.title", "queue.1.detail", "queue.4.detail",
                "caption", "book.title", "book.source", "countdown.finale", "notice", "lyrics.title", "lyrics.line",
                "lyrics.next", "fleet-VIV-tag"},
               ("playing.title", "playing.artist", "request.url", "queue.1.title", "caption", "book.title",
                "lyrics.title", "lyrics.line"), 14)

        # The delivery bubble is hidden under a photograph, and the bottom strip
        # shows the next request and the mood only without a queue.
        self.state["bookMoment"] = None
        self.state["queue"] = []
        self.state["mood"] = {"label": long_text}
        self.state["revision"] += 1
        self.write_state()
        self.eventually(lambda: self.run_stage()["revision"] == self.state["revision"], "the second state did not arrive")
        self.magic("/robot VIV " + long_text)
        sample({"bubble", "mood.next", "mood.label"}, ("bubble", "mood.label"), 14)

    def test_every_desk_text_keeps_long_text_inside(self):
        # The desk's labels, its Magic box keys, its notice and the Magic box
        # rows get texts far too long for them. Each stays in its box by the
        # shared fitting rule, and the long ones are cut at a whole word.
        long_text = " ".join(["Ovo", "je", "namjerno", "predugačak", "tekst", "za", "svaku", "kutiju", "na", "pultu"] * 12)
        long_word = "Riječbezikakvograzmakaodpočetkadokrajakojasenemožeprelomiti" * 3
        self.server.search_tracks["dugi naslov"] = [
            {"uri": f"spotify:track:long{i}", "title": long_text, "artist": long_word, "durationMs": 200000} for i in range(3)]
        self.run_stage(stateFile=str(self.state_file), fullscreen=False)
        windows = subprocess.check_output(["xdotool", "search", "--pid", str(self.process.pid), "--name", "LARICS"],
                                          env=self.environment, text=True).splitlines()
        subprocess.run(["xdotool", "windowsize", "--sync", windows[-1], "2560", "1600"], env=self.environment, check=True)
        self.eventually(lambda: self.magic_bounds()["partySuggestions"]["height"] == 340, "the desk did not take its size")
        # A failing chat service reports its error in the line above the chat.
        self.server.chat_error = long_text
        keys = {f"desk.keys.{i}" for i in range(1, 5)}
        self.sample_text({"desk.title", "desk.online", "desk.presence"} | keys, ("desk.presence",), 10)
        self.assertNotIn("·", "".join(self.client.request("object.get", {"objectName": f"partyMagicKey{i}", "property": "text"})
                                      for i in range(1, 5)))
        self.server.chat_error = ""

        # Songs with long titles and artists fill the Magic box rows.
        self.set_text("partyMessage", "dugi naslov")
        self.eventually(lambda: self.run_stage()["searchCount"] == 3, "the long songs did not arrive")
        self.sample_text({"popup.1.title", "popup.1.artist", "popup.3.title"}, ("popup.1.title", "popup.1.artist"), 10)
        # The chosen song shows its title and artist above the composer.
        self.client.request("object.set", {"objectName": "partyResults", "property": "currentRow", "value": 0})
        self.eventually(lambda: self.run_stage()["suggestionState"] == "selected", "the long song was not chosen")
        self.sample_text({"desk.song.title", "desk.song.artist"}, ("desk.song.title", "desk.song.artist"), 10)
        self.client.request("widget.click", {"objectName": "partyCancelSong"})

        # Fill the command rows, the hint for an unknown command and the
        # notice.
        self.set_text("partyMessage", "/")
        self.eventually(lambda: self.run_stage()["suggestionState"] == "commands", "the command list did not open")
        self.sample_text({"popup.1.name", "popup.1.help"}, (), 10)
        self.set_text("partyMessage", "/" + long_word)
        self.sample_text({"desk.hint"}, ("desk.hint",), 10)
        self.magic("/" + long_word)
        self.sample_text({"notice"}, (), 10)

    def test_karaoke_clock_note_and_stable_lyric_area(self):
        self.run_stage(stateFile=str(self.state_file), fullscreen=False, lyricsMode=True)
        windows = subprocess.check_output(["xdotool", "search", "--pid", str(self.process.pid), "--name", "LARICS"],
                                          env=self.environment, text=True).splitlines()
        subprocess.run(["xdotool", "windowsize", windows[-1], "2560", "1600"], env=self.environment, check=True)
        first = [{"text": word, "startMs": start, "endMs": end} for word, start, end in (
            ("Ro", 1000, 1400), ("bo", 1400, 1800), ("ti ", 1800, 2200),
            ("pje", 2400, 2800), ("va", 2800, 3200), ("ju.", 3200, 3800))]
        second = [{"text": "Sad je red na vas.", "startMs": 5000, "endMs": 8000}]
        self.state["karaoke"] = {"enabled": True, "title": "Roboti pjevaju", "source": "manual", "status": "paused",
                                 "durationMs": 9000, "positionMs": 1500, "sampledAt": int(time.time() * 1000), "offsetMs": 1234,
                                 "lines": [{"text": "Roboti pjevaju.", "startMs": 1000, "endMs": 3800, "syllables": first},
                                           {"text": "Sad je red na vas.", "startMs": 5000, "endMs": 8000, "syllables": second}]}

        def change(**fields):
            self.state["karaoke"].update(fields)
            self.state["revision"] += 1
            self.write_state()
            self.eventually(lambda: self.run_stage()["revision"] == self.state["revision"], "karaoke state did not arrive")
            self.eventually(lambda: bool(self.run_stage()["karaoke"].get("bounds")), "karaoke was not painted")
            return self.run_stage()["karaoke"]

        frame = change()
        self.assertEqual(frame["text"], "Roboti pjevaju.")
        self.assertEqual(frame["nextText"], "Sad je red na vas.")
        self.assertEqual(frame["syllableIndex"], 1)
        self.assertEqual(frame["positionMs"], 1500, "the native renderer applied offset twice")
        bounds, line_bounds = frame["bounds"], frame["lineBounds"]
        self.assertGreater(bounds[2], 1500, "the karaoke panel did not use the full native stage width")
        first_note = frame["note"]
        time.sleep(.2)
        self.assertEqual(self.run_stage()["karaoke"]["positionMs"], 1500, "paused lyrics continued advancing")
        frame = change(positionMs=2000)
        self.eventually(lambda: self.run_stage()["karaoke"]["note"][0] > first_note[0], "the note did not follow the next syllable")
        self.assertEqual(frame["bounds"], bounds)
        self.assertEqual(frame["lineBounds"], line_bounds, "highlighting moved the lyric area")
        capture = os.environ.get("PARTY_KARAOKE_CAPTURE")
        if capture:
            self.capture_window(capture)
        photo = self.folder / "original-test-photo.ppm"
        photo.write_bytes(b"P6\n16 9\n255\n" + bytes(component for y in range(9) for x in range(16)
                                                    for component in (30 + x * 8, 55 + y * 14, 100)))
        self.state["bookMoment"] = {"imagePath": str(photo), "title": "Originalna probna fotografija", "page": 1}
        self.state["caption"] = {"id": "karaoke-photo", "text": "Fotografija i titl zadržavaju svoja mjesta.",
                                 "seconds": 20, "createdAt": int(time.time() * 1000)}
        frame = change()
        self.assertEqual(frame["bounds"], bounds, "a photo moved the lyric area")
        self.eventually(lambda: self.run_stage()["captionId"] == "karaoke-photo", "the photo caption was not shown")
        self.assertTrue(self.run_stage()["bookLoaded"])
        if capture:
            self.capture_window(str(Path(capture).with_name("karaoke-photo-test.png")))
        frame = change(positionMs=-4000, status="paused")
        self.assertEqual(frame["countInMs"], 5000, "count-in ignored the negative pre-roll")
        # Measure the clock interval instead of assuming the private GUI round
        # trip completes within 500ms on a busy software-rendered display.
        before_clock = int(time.time() * 1000)
        sample = before_clock - 1000
        frame = change(positionMs=-10000, status="playing", sampledAt=sample)
        after_clock = int(time.time() * 1000)
        self.assertEqual(frame["positionMs"], 0)
        self.assertGreaterEqual(frame["countInMs"], max(0, 11000 - (after_clock - sample)) - 5)
        self.assertLessEqual(frame["countInMs"], 11000 - (before_clock - sample) + 5,
                             "count-in did not advance through signed pre-roll")
        time.sleep(.25)
        self.assertEqual(self.run_stage()["karaoke"]["positionMs"], 0, "a negative anchor was clamped before interpolation")
        frame = change(positionMs=1400, status="playing", sampledAt=int(time.time() * 1000))
        # The position runs on from the sample, so the third syllable is
        # current from 1800 to 3800 ms only; a busy host can take longer than
        # that to confirm the state, so the interpolation is checked by the
        # position it reaches.
        self.eventually(lambda: self.run_stage()["karaoke"]["positionMs"] >= 1800, "playing lyrics did not interpolate between state polls")
        frame = change(positionMs=2300, status="paused")
        self.assertEqual(frame["phase"], "gap")
        self.assertEqual(frame["syllableIndex"], 2, "the note did not hold through the syllable gap")
        frame = change(positionMs=5200)
        self.assertEqual(frame["lineIndex"], 1, "seeking did not choose the right lyric line")
        self.assertEqual(frame["bounds"], bounds, "the next lyric changed the panel bounds")
        stamp = int(time.time() * 1000)
        self.state["nowPlaying"].update(uid="karaoke-current", uri="spotify:track:karaoke", clockValid=True, paused=False, buffering=False, playing=True)
        frame = change(source="spotify", positionMs=1000, status="playing", sampledAt=stamp,
                       clockValidUntil=stamp + 350, clockState="running", trackUid="karaoke-current", trackUri="spotify:track:karaoke")
        self.eventually(lambda: self.run_stage()["karaoke"]["status"] == "held", "lyrics did not hold at the source deadline")
        held = self.run_stage()["karaoke"]
        self.assertEqual(held["positionMs"], 1350, "deadline capping changed the signed song clock")
        self.assertEqual(held["clockState"], "stale")
        time.sleep(.2)
        self.assertEqual(self.run_stage()["karaoke"]["positionMs"], 1350, "stale lyrics kept advancing")
        self.state["nowPlaying"]["clockValid"] = False
        frame = change(positionMs=1800, status="playing", sampledAt=int(time.time() * 1000) - 1000,
                       clockValidUntil=int(time.time() * 1000) + 9000, clockState="running")
        self.assertEqual(frame["positionMs"], 1800, "invalid raw clock was interpolated")
        self.assertEqual(frame["status"], "held")
        self.state["nowPlaying"].update(clockValid=True, paused=True)
        frame = change()
        self.assertEqual(frame["positionMs"], 1800, "explicit player pause was ignored")
        self.state["nowPlaying"].update(paused=False, buffering=True)
        frame = change()
        self.assertEqual(frame["positionMs"], 1800, "buffering advanced lyrics")
        self.state["nowPlaying"]["buffering"] = False
        for anchor in (True, None, int(time.time() * 1000) + 20000):
            frame = change(sampledAt=anchor)
            self.assertEqual(frame["positionMs"], 1800, "invalid/future anchor was used")
            self.assertEqual(frame["status"], "held")
        frame = change(positionMs=0, status="paused", sampledAt=int(time.time() * 1000))
        self.assertEqual(frame["positionMs"], 0, "valid zero was replaced by an old position")
        frame = change(source="manual", positionMs=0, status="finished")
        self.assertEqual(frame["positionMs"], 9000)
        self.assertEqual(frame["phase"], "finished")
        frame = change(positionMs=0, status="waiting")
        self.assertEqual(frame["phase"], "waiting")
        self.state["karaoke"] = None
        self.state["revision"] += 1
        self.write_state()
        self.eventually(lambda: not self.run_stage()["karaoke"]["active"], "stopped karaoke remained active")
        self.assertTrue(self.run_stage()["panelVisible"], "karaoke changed the guest panel")




@unittest.skipUnless(can_draw(), "a private display is required")
class SceneTags(unittest.TestCase):
    def test_tags_follow_robots_to_the_frame_edge_and_report_only_what_is_drawn(self):
        # A probe tags four robots in the shared scene: one partly past the
        # right edge, one as tall as the frame (its tag does not fit beside it
        # on either side), one entirely past the left edge, and one inside. The
        # edge robot's tag stays in the frame at that edge. The scene reports
        # only the tags drawn by it, with their sprites and text, and it does
        # not report a placement outside the frame.
        stage = PartyStage()
        self.addCleanup(stage.doCleanups)
        stage.setUp()
        client = stage.client
        source, library = stage.folder / "tag_probe.cpp", stage.folder / "tag_probe.so"
        source.write_text(r"""#include "agent/agent_abi.h"
#include "cube_widget.h"
#include "demo/scene.h"
#include <QJsonDocument>
#include <QPointer>
namespace {
QPointer<CubeWidget> cube;
QPointer<scene::Scene> scene;
QPointer<QObject> owner;
void robot(scene::Frame& frame, const QString& id, const QRectF& body) {
 frame.add(id, 6.F, [&](QPainter& p) { p.fillRect(body, QColor(90, 160, 220)); });
 QFont font(QStringLiteral("DejaVu Sans")); font.setPixelSize(24); font.setBold(true);
 const QString name = id.section(QLatin1Char('.'), 1);
 const auto placed = scene::placeTag(frame, id + QStringLiteral("-tag"), id, body.center().x(),
  scene::tagSize(font, name, 300), scene::TagSide::Above, 4, QRectF(QPointF(), QSizeF(frame.size())));
 if (placed.box.isEmpty()) return;
 scene::addTag(frame, placed.name, 5.F, QPointF(placed.box.center().x(), placed.box.top()), name, font,
  QColor(234, 246, 255), QColor(125, 228, 237), 300);
}
void paint(scene::Frame& frame) {
 const double w = frame.size().width(), h = frame.size().height();
 robot(frame, QStringLiteral("probe.edge"), QRectF(w - 40, h * .45, 160, 120));
 robot(frame, QStringLiteral("probe.tall"), QRectF(w * .3, 2, 120, h - 4));
 robot(frame, QStringLiteral("probe.gone"), QRectF(-400, h * .45, 160, 120));
 robot(frame, QStringLiteral("probe.inside"), QRectF(w * .6, h * .45, 160, 120));
}
void release(const RuntimeAgentHost* host) {
 if (scene) scene->removeOwner(owner);
 delete owner.data(); owner.clear(); scene.clear(); cube.clear();
 host->complete_json(host->invocation_context, "{\"removed\":true}");
}
void run(const RuntimeAgentHost* host) {
 const auto q = QJsonDocument::fromJson(QByteArray(host->request_json(host->invocation_context))).object();
 if (q.value("restore").toBool()) { release(host); return; }
 if (!cube) {
  cube = static_cast<CubeWidget*>(host->find_qobject(host->agent_context, "cubeView"));
  owner = new QObject(cube); scene = scene::Scene::acquire(cube, owner);
  scene->addOwner(owner, paint);
 }
 QJsonObject result{{"scene", scene ? scene->status() : QJsonObject{}}, {"paneSize", QJsonArray{cube->width(), cube->height()}}};
 host->complete_json(host->invocation_context, QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
}
const RuntimeAgentSnippet descriptor{RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), "private scene tag fixture", &run, &release};
}
extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init() { return &descriptor; }
""")
        compiled = subprocess.run([sys.executable, str(ROOT / "tools" / "agentctl.py"), "--compact", "compile",
            "--compile-db", str(BUILD / "compile_commands.json"), "--context", STAGE_CONTEXT,
            str(source), "--output", str(library)], capture_output=True, text=True)
        self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
        module = client.request("snippet.load", {"path": str(library)})["moduleId"]

        def probe(**request):
            started = client.request("snippet.run", {"moduleId": module, "executor": "gui", "request": request})
            result = client.wait_for_operation(started["operationId"], timeout=STALL_SECONDS)["data"]
            self.assertEqual(result["outcome"], "completed", result)
            return result["result"]

        stage.eventually(lambda: any(a["name"] == "probe.inside-tag" for a in probe()["scene"]["actors"]),
                         "the probe's tags did not render")
        for _ in range(3):
            result = probe()
            scene, width = result["scene"], result["paneSize"][0]
            self.assertEqual(scene["error"], "")
            actors = {a["name"] for a in scene["actors"]}
            tags = {t["name"]: t for t in scene["tags"]}
            self.assertEqual(set(tags), {"probe.edge-tag", "probe.inside-tag"}, scene["tags"])
            self.assertLessEqual(set(tags), actors)
            self.assertNotIn("probe.gone", actors)
            self.assertIn("probe.tall", actors)
            self.assertNotIn("probe.tall-tag", actors)
            edge = tags["probe.edge-tag"]
            self.assertGreaterEqual(edge["box"][0], 0, edge)
            self.assertLessEqual(edge["box"][0] + edge["box"][2], width + .5, edge)
            self.assertEqual(edge["side"], "above", edge)
            self.assertGreaterEqual(edge["gap"], 0, edge)
            self.assertLessEqual(edge["gap"], 12, edge)
            probe_text = {name for name in scene["text"] if name.startswith("probe.")}
            self.assertEqual(probe_text, {"probe.edge-tag", "probe.inside-tag"}, scene["text"])
            time.sleep(.2)
        probe(restore=True)


@unittest.skipUnless(can_draw(), "a private display is required")
class FleetKeepClear(unittest.TestCase):
    def test_fleet_robots_move_out_of_an_acts_text(self):
        # A probe act publishes marks for the fleet and puts its text across
        # each robot: across both walkers, and across the flyer's carried
        # record, announced first and shown a second later. Every robot moves
        # out vertically, the walkers along the floor, and in every sampled
        # frame the robots, tags and shadows stay clear of a shown text.
        stage = PartyStage()
        self.addCleanup(stage.doCleanups)
        stage.setUp()
        client = stage.client
        source, library = stage.folder / "act_probe.cpp", stage.folder / "act_probe.so"
        source.write_text(r"""#include "agent/agent_abi.h"
#include "cube_widget.h"
#include "formation.h"
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
namespace {
QPointer<CubeWidget> cube;
QPointer<QObject> owner;
QPointer<party::Formations> formations;
QElapsedTimer clock;
party::Formation formation() {
 party::Formation f;
 const double w = cube->width(), h = cube->height(), t = clock.elapsed() / 1000.0;
 f.walkers = {{QPointF(w * .3, h * .72), 0, 1, false}, {QPointF(w * .7, h * .72), 0, -1, false}};
 f.flyers = {{QPointF(w * .5, h * .72), h * .32, 1, true}};
 f.keepClear.push_back({QStringLiteral("probe.left"), QRectF(w * .3 - 70, h * .72 - 60, 140, 26), true});
 f.keepClear.push_back({QStringLiteral("probe.right"), QRectF(w * .7 - 70, h * .72 - 60, 140, 26), true});
 f.keepClear.push_back({QStringLiteral("probe.flyer"), QRectF(w * .5 - 160, h * .40 + 30, 320, 30), t >= 1.0});
 return f;
}
void release(const RuntimeAgentHost* host) {
 if (formations && owner) formations->clear(owner);
 delete owner.data(); owner.clear(); formations.clear(); cube.clear();
 host->complete_json(host->invocation_context, "{\"removed\":true}");
}
void run(const RuntimeAgentHost* host) {
 const auto q = QJsonDocument::fromJson(QByteArray(host->request_json(host->invocation_context))).object();
 if (q.value("restore").toBool()) { release(host); return; }
 if (!cube) {
  cube = static_cast<CubeWidget*>(host->find_qobject(host->agent_context, "cubeView"));
  owner = new QObject(cube); formations = party::Formations::acquire(cube, owner); clock.start();
  formations->setProvider(owner, formation);
 }
 host->complete_json(host->invocation_context, "{\"active\":true}");
}
const RuntimeAgentSnippet descriptor{RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), "private keep-clear act fixture", &run, &release};
}
extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init() { return &descriptor; }
""")
        compiled = subprocess.run([sys.executable, str(ROOT / "tools" / "agentctl.py"), "--compact", "compile",
            "--compile-db", str(BUILD / "compile_commands.json"), "--context", STAGE_CONTEXT,
            str(source), "--output", str(library)], capture_output=True, text=True)
        self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
        stage.run_stage(stateFile=str(stage.state_file), fullscreen=False)
        module = client.request("snippet.load", {"path": str(library)})["moduleId"]

        def probe(**request):
            started = client.request("snippet.run", {"moduleId": module, "executor": "gui", "request": request})
            result = client.wait_for_operation(started["operationId"], timeout=STALL_SECONDS)["data"]
            self.assertEqual(result["outcome"], "completed", result)

        def overlaps(a, b):
            return a[0] < b[0] + b[2] and b[0] < a[0] + a[2] and a[1] < b[1] + b[3] and b[1] < a[1] + a[3]

        probe()
        # The stage reads the probe's marks from the registry of its identity.
        stage.eventually(lambda: stage.run_stage()["marks"]["active"], "the stage did not read the probe's marks")
        marks = stage.run_stage()["marks"]
        self.assertEqual((len(marks["walkers"]), len(marks["flyers"])), (2, 1), marks)
        robots = ("fleet-EagleRed", "fleet-VIV", "fleet-Navines")
        moved, shown_names, deadline = {}, set(), time.monotonic() + 4
        while time.monotonic() < deadline:
            status = stage.run_stage()
            regions = [r for r in status["keepClear"]["regions"] if r["shown"]]
            shown_names |= {r["name"] for r in regions}
            for actor in status["sceneDepth"]["actors"]:
                if not actor["name"].startswith("fleet-") or actor["name"] == "fleet-ambience":
                    continue
                for region in regions:
                    self.assertFalse(overlaps(actor["bounds"], region["box"]), f"{actor['name']} covers {region}")
            for name in robots:
                shift = status["keepClear"]["shifts"].get(name)
                if shift and abs(shift[1]) > 1:
                    moved[name] = shift
            time.sleep(.08)
        self.assertEqual(shown_names, {"probe.left", "probe.right", "probe.flyer"})
        self.assertEqual(set(moved), set(robots), moved)
        for name, (dx, dy) in moved.items():
            self.assertAlmostEqual(dx, 0, places=6, msg=f"{name} moved sideways")
        probe(restore=True)


@unittest.skipUnless(can_draw(), "a private display is required")
class SceneTransparency(unittest.TestCase):
    def test_shared_scene_transparency_ground_and_provider_order(self):
        stage = PartyStage()
        self.addCleanup(stage.doCleanups)
        stage.setUp(audio_stub=True)
        client = stage.client
        self.assertEqual(stage.environment["PULSE_SERVER"], "unix:" + str(stage.folder / "no-pulse-server"))
        self.assertEqual(stage.environment["DISPLAY"], stage.display.number)
        self.assertEqual(client.request("hello", {})["pid"], stage.process.pid)
        source, library = stage.folder / "transparent_probe.cpp", stage.folder / "transparent_probe.so"
        source.write_text(r"""#include "agent/agent_abi.h"
#include "cube_widget.h"
#include "demo/scene.h"
#include <QJsonDocument>
#include <QMap>
#include <QPointer>
namespace {
QPointer<CubeWidget> cube;
QPointer<scene::Scene> scene;
QPointer<QObject> actorOwner, stateOwner;
QMetaObject::Connection before, after;
QString mode="none";
QMap<QString,QImage> shots;
float oldScale=1, oldSeconds=0;
bool oldRunning=true, stateRestored=true;
quint64 prepared=0, checked=0;
GLint viewport[4]; GLdouble range[2];
GLuint texture=0;
void seed() {
 auto* gl=QOpenGLVersionFunctionsFactory::get<QOpenGLFunctions_3_3_Core>(QOpenGLContext::currentContext());
 gl->initializeOpenGLFunctions();
 gl->glGetIntegerv(GL_VIEWPORT,viewport); gl->glGetDoublev(GL_DEPTH_RANGE,range);
 gl->glViewport(viewport[0]+17,viewport[1]+19,viewport[2]-34,viewport[3]-38);
 gl->glDepthRange(.17,.87); gl->glDisable(GL_PROGRAM_POINT_SIZE);
 if(!texture)gl->glGenTextures(1,&texture);
 gl->glActiveTexture(GL_TEXTURE0);gl->glBindTexture(GL_TEXTURE_2D,texture);
 gl->glActiveTexture(GL_TEXTURE2);gl->glBindTexture(GL_TEXTURE_2D,0);
 gl->glActiveTexture(GL_TEXTURE3);
}
void check() {
 auto* gl=QOpenGLVersionFunctionsFactory::get<QOpenGLFunctions_3_3_Core>(QOpenGLContext::currentContext());
 GLint active,bound0,bound2,vp[4];GLdouble currentRange[2];
 gl->glGetIntegerv(GL_ACTIVE_TEXTURE,&active);gl->glGetIntegerv(GL_VIEWPORT,vp);
 gl->glGetDoublev(GL_DEPTH_RANGE,currentRange);
 gl->glActiveTexture(GL_TEXTURE0);gl->glGetIntegerv(GL_TEXTURE_BINDING_2D,&bound0);
 gl->glActiveTexture(GL_TEXTURE2);gl->glGetIntegerv(GL_TEXTURE_BINDING_2D,&bound2);
 stateRestored=stateRestored && active==GL_TEXTURE3 && GLuint(bound0)==texture && bound2==0
  && !gl->glIsEnabled(GL_PROGRAM_POINT_SIZE) && std::abs(currentRange[0]-.17)<1e-6
  && std::abs(currentRange[1]-.87)<1e-6 && vp[0]==viewport[0]+17 && vp[1]==viewport[1]+19;
 ++checked;gl->glActiveTexture(GL_TEXTURE0);gl->glBindTexture(GL_TEXTURE_2D,0);
 gl->glDepthRange(range[0],range[1]);gl->glViewport(viewport[0],viewport[1],viewport[2],viewport[3]);
}
void paint(scene::Frame& frame) {
 if(mode=="none")return;
 const QSizeF size=cube->size();const float depth=mode=="near"?2.F:18.F;
 const auto submit=[&](const QString& name,const QRectF& rect,const QColor& color) {
  const auto draw=[&](QPainter& p){p.fillRect(rect,color);};
  if(mode=="ground")frame.ground(name,draw);else frame.add(name,depth,draw);
 };
 submit("private.partial-alpha",QRectF(.1*size.width(),.1*size.height(),.8*size.width(),.8*size.height()),QColor(250,70,30,128));
 submit("private.equal-depth-peer",QRectF(.5*size.width(),.1*size.height(),.4*size.width(),.8*size.height()),QColor(40,80,190,64));
 // Two off-sample flat actors split the ground across more than one interval.
 // Their pixels do not overlap the measured ring or its partial-alpha actors.
 for(float d:{4.5F,6.F}) frame.add("private.interval-boundary",d,[](QPainter& p){p.fillRect(QRect(2,2,6,6),QColor(255,255,255,128));});
}
int distance(const QColor& a,const QColor& b) {
 return std::max({std::abs(a.red()-b.red()),std::abs(a.green()-b.green()),std::abs(a.blue()-b.blue())});
}
QJsonObject metrics() {
 QJsonObject out;
 if(!shots.contains("ground")||!shots.contains("base"))return out;
 const auto& base=shots["base"];const auto& ring=shots["ring"];
 const auto& front=shots["front"];const auto& far=shots["far"];const auto& ground=shots["ground"];
 int samples=0,correct=0,orbital=0,orbitalCorrect=0,top=0,topFar=0,bottom=0,bottomNear=0,changed=0;
 for(int y=int(base.height()*.12);y<base.height()*.88;y+=2)for(int x=int(base.width()*.12);x<base.width()*.88;x+=2) {
  const QColor b=base.pixelColor(x,y),r=ring.pixelColor(x,y),f=front.pixelColor(x,y),e=far.pixelColor(x,y),g=ground.pixelColor(x,y);
  const double a=128./255.,a2=x>=base.width()*.5?64./255.:0;
  const auto channel=[&](int raw,int first,int second){return int(std::lround((first*a+raw*(1-a))*(1-a2)+second*a2));};
  const QColor expected(channel(r.red(),250,40),channel(r.green(),70,80),channel(r.blue(),30,190));
  if(r.blue()-b.blue()>14 && r.red()-b.red()>5){++samples;if(distance(f,expected)<=4)++correct;}
  if(b.red()>40 && b.red()>b.blue()+30){++orbital;if(distance(f,expected)<=4)++orbitalCorrect;}
  if(distance(f,e)<10)continue;
  ++changed;
  if(y<base.height()*.29){++top;if(distance(g,e)<=4)++topFar;}
  if(y>base.height()*.68){++bottom;if(distance(g,f)<=4)++bottomNear;}
 }
 out.insert("ringSamples",samples);out.insert("frontCorrect",correct);
 out.insert("orbitSamples",orbital);out.insert("orbitFrontCorrect",orbitalCorrect);
 out.insert("topSamples",top);out.insert("topFarCorrect",topFar);
 out.insert("bottomSamples",bottom);out.insert("bottomNearCorrect",bottomNear);out.insert("changedPixels",changed);
 if(shots.contains("repeat")){
  int changedOrder=0;
  const auto& repeated=shots["repeat"];
  for(int y=0;y<base.height();y+=2)for(int x=0;x<base.width();x+=2)
   if(distance(ground.pixelColor(x,y),repeated.pixelColor(x,y))>1)++changedOrder;
  out.insert("orderChangedPixels",changedOrder);
 }
 return out;
}
void release(const RuntimeAgentHost* host) {
 QObject::disconnect(before);QObject::disconnect(after);
 if(scene){scene->removeOwner(actorOwner,false);scene->removeOwner(stateOwner);}
 delete actorOwner.data();delete stateOwner.data();actorOwner.clear();stateOwner.clear();
 if(cube){
  cube->makeCurrent();
  auto* gl=QOpenGLVersionFunctionsFactory::get<QOpenGLFunctions_3_3_Core>(QOpenGLContext::currentContext());
  if(texture)gl->glDeleteTextures(1,&texture);texture=0;cube->doneCurrent();
  cube->m_scale=oldScale;cube->m_elapsedSeconds=oldSeconds;cube->setRunning(oldRunning);
 }
 shots.clear();cube.clear();scene.clear();host->complete_json(host->invocation_context,"{\"removed\":true}");
}
void run(const RuntimeAgentHost* host) {
 const auto q=QJsonDocument::fromJson(QByteArray(host->request_json(host->invocation_context))).object();
 if(q.value("restore").toBool()){release(host);return;}
 if(!cube) {
  cube=static_cast<CubeWidget*>(host->find_qobject(host->agent_context,"cubeView"));
  oldScale=cube->m_scale;oldSeconds=cube->m_elapsedSeconds;oldRunning=cube->isRunning();
  cube->setRunning(false);cube->m_scale=0;cube->m_elapsedSeconds=0;
  before=QObject::connect(cube,&CubeWidget::frameRendered,cube,[](qulonglong,float){seed();},Qt::DirectConnection);
  actorOwner=new QObject(cube);stateOwner=new QObject(cube);scene=scene::Scene::acquire(cube,actorOwner);
  scene->addOwner(actorOwner,paint);
  scene::GeometryPasses passes;passes.prepare=[] {
   ++prepared;
   auto* gl=QOpenGLVersionFunctionsFactory::get<QOpenGLFunctions_3_3_Core>(QOpenGLContext::currentContext());
   gl->glActiveTexture(GL_TEXTURE2);
  };
  scene->addGeometryOwner(stateOwner,std::move(passes));
  after=QObject::connect(cube,&CubeWidget::frameRendered,cube,[](qulonglong,float){check();},Qt::DirectConnection);
 }
 if(q.contains("mode")){mode=q.value("mode").toString();scene->addOwner(actorOwner,paint);}
 if(q.contains("sample")){
  const auto key=q.value("sample").toString();shots[key]=cube->grabFramebuffer();
  if(q.contains("capture"))shots[key].save(q.value("capture").toString());
 }
 QJsonObject result=metrics();result.insert("scene",scene->status());result.insert("stateRestored",stateRestored);
 result.insert("windowId",qint64(cube->window()->winId()));result.insert("paneSize",QJsonArray{cube->width(),cube->height()});
 result.insert("prepared",qint64(prepared));result.insert("checked",qint64(checked));
 host->complete_json(host->invocation_context,QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
}
const RuntimeAgentSnippet descriptor{RUNTIME_AGENT_ABI,sizeof(RuntimeAgentSnippet),"private transparent depth fixture",&run,&release};
}
extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init(){return &descriptor;}
""")
        compiled = subprocess.run([sys.executable, str(ROOT / "tools" / "agentctl.py"), "--compact", "compile",
            "--compile-db", str(BUILD / "compile_commands.json"), "--context", STAGE_CONTEXT,
            str(source), "--output", str(library)], capture_output=True, text=True)
        self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
        probe_module = client.request("snippet.load", {"path": str(library)})["moduleId"]

        def invoke(module, executor="render", **request):
            started = client.request("snippet.run", {"moduleId": module, "executor": executor, "request": request})
            result = client.wait_for_operation(started["operationId"], timeout=STALL_SECONDS)["data"]
            self.assertEqual(result["outcome"], "completed", result)
            return result["result"]

        def probe(**request):
            return invoke(probe_module, "gui", **request)

        window = str(probe(mode="none")["windowId"])
        subprocess.run(["xdotool", "windowsize", "--sync", window, "2560", "1600"],
                       env=stage.environment, check=True)
        stage.eventually(lambda: probe()["paneSize"][0] >= 2500, "the exact private main window did not resize")
        orbit, mobius = stage.geometry_modules["orbit_sphere"], stage.geometry_modules["mobius_ring"]
        parameters = {"radius": 1.5, "width": .28, "tilt": 35, "spin": 0, "edgeInset": .02}
        invoke(mobius, **parameters, alpha=0)
        invoke(orbit)
        probe(sample="base")
        invoke(mobius, alpha=.6)
        probe(sample="ring")
        capture = os.environ.get("PARTY_DEPTH_CAPTURE")
        front = {"capture": str(Path(capture).with_suffix(".transparent-front.png"))} if capture else {}
        ground = {"capture": str(Path(capture).with_suffix(".transparent-ground.png"))} if capture else {}
        probe(mode="near", sample="front", **front)
        probe(mode="far", sample="far")
        measured = probe(mode="ground", sample="ground", **ground)
        self.assertEqual(measured["scene"]["error"], "")
        self.assertGreater(measured["ringSamples"], 300, measured)
        self.assertGreater(measured["frontCorrect"], measured["ringSamples"] * .97, measured)
        self.assertGreater(measured["orbitSamples"], 100, measured)
        self.assertGreater(measured["orbitFrontCorrect"], measured["orbitSamples"] * .97, measured)
        self.assertGreater(measured["changedPixels"], 500, measured)
        self.assertGreater(measured["topSamples"], 100, measured)
        self.assertGreater(measured["bottomSamples"], 100, measured)
        self.assertGreater(measured["topFarCorrect"], measured["topSamples"] * .97, measured)
        self.assertGreater(measured["bottomNearCorrect"], measured["bottomSamples"] * .97, measured)
        self.assertTrue(measured["stateRestored"], measured)

        # Replace the orbit and Möbius providers with distinct loaded
        # generations, in the opposite registration order, while the actor
        # registry stays.
        import shutil
        invoke(mobius, restore=True)
        invoke(orbit, restore=True)
        replacements = {}
        for name in ("orbit_sphere", "mobius_ring"):
            copied = stage.folder / f"{name}-next.so"
            shutil.copyfile(BUILD / f"agent_snippet_{name}.so", copied)
            replacements[name] = client.request("snippet.load", {"path": str(copied)})["moduleId"]
        orbit, mobius = replacements["orbit_sphere"], replacements["mobius_ring"]
        # The generations removed above handed over "installed": false, and a
        # new generation's first run takes that as its default, as a reload of
        # a visual that is off keeps it off (module_handover in
        # snippets/orbit_sphere.cpp and mobius_ring.cpp), so each new one is
        # asked to install with "restore": false.
        invoke(orbit, restore=False)
        invoke(mobius, **parameters, alpha=.6, restore=False)
        repeated = probe(sample="repeat")
        self.assertEqual(repeated["orderChangedPixels"], 0, repeated)

        stage.state["nowPlaying"] = None
        stage.state["scene"]["mode"] = "quiet"
        stage.write_state()
        stage.run_stage(stateFile=str(stage.state_file),
                        composerDraft={"text": "Isti nacrt, zajednička dubina.", "cursor": 15, "anchor": 4})
        draft, bounds = stage.editor_draft(), stage.magic_bounds()
        audio = client.request("snippet.load", {"path": str(BUILD / "agent_snippet_audio_pulse.so")})["moduleId"]
        invoke(audio, device=stage.audio_device, style="city", stateFile="", events=False)
        stage.eventually(lambda: invoke(audio)["captureHops"] >= 5 and invoke(audio)["framesPrepared"] >= 3,
                         "the private synthetic capture did not prepare frames")
        city = invoke(audio)
        self.assertTrue(city["capturing"])
        self.assertEqual(city["configuredDevice"], stage.audio_device)
        self.assertEqual(city["backgroundDraws"], city["framesPrepared"])
        self.assertEqual(city["sliceDraws"], 0)
        invoke(audio, style="ring")
        before, after = stage.rise(lambda: invoke(audio), "framesPrepared", 2,
                                   "the ring style did not prepare frames")
        after_probe = probe()
        prepared = after["framesPrepared"] - before["framesPrepared"]
        # These counters share one native status read. Separate socket calls
        # can span arbitrary real paints while the host is busy.
        self.assertEqual(after_probe["prepared"], after_probe["scene"]["frames"])
        self.assertGreaterEqual(after["sliceDraws"] - before["sliceDraws"], prepared * 3)
        self.assertGreater(after["vertices"], 0)
        self.assertTrue(after_probe["stateRestored"], after_probe)
        self.assertEqual(stage.editor_draft(), draft)
        self.assertEqual(stage.magic_bounds(), bounds)
        self.assertFalse(stage.run_stage()["karaoke"]["mode"])
        self.assertFalse(stage.server.playback_requests or stage.server.skip_requests
                         or stage.server.requests or stage.server.message_attempts)
        invoke(audio, restore=True)
        # Stage release restores the geometry actions it observed on entry.
        # Let that restoration finish before removing the fixture's providers.
        stage.run_stage(restore=True)
        invoke(mobius, restore=True)
        invoke(orbit, restore=True)
        probe(restore=True)
        self.assertFalse(any(o.get("objectName") == "sceneDepth" for o in client.request("object.list", {})))


if __name__ == "__main__":
    unittest.main()
