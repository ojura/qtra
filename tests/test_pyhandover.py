"""These tests reload a Python HTTP service in place, on a minimal service that
uses only tools/pyhandover.py."""
from __future__ import annotations

import collections
import errno
from http.server import BaseHTTPRequestHandler
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest
import urllib.error
import urllib.request
from unittest import mock

TOOLS = Path(__file__).resolve().parents[1] / "tools"
sys.path.insert(0, str(TOOLS))
import pyhandover

SERVICE = r"""
import argparse, collections, json, sys, time
from http.server import BaseHTTPRequestHandler
sys.path.insert(0, TOOLS)
import pyhandover

VERSION = 'one'


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def reply(self, body, status=200):
        data = json.dumps(body).encode()
        self.send_response(status)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        app = self.server.app
        if self.path == '/slow':
            time.sleep(1.5)
        app['hits'].append(time.monotonic())
        self.reply({'version': VERSION, 'hits': len(app['hits']), 'status': self.server.status()})

    def do_POST(self):
        server = self.server
        if self.path == '/busy':
            server.app['busy'] = ['a job is running']
            return self.reply({})
        result, status = server.request_reload(__file__, busy=lambda: server.app['busy'],
                                               state=lambda: {'app': server.app}, folder=FOLDER)
        self.reply(result, status)
        if status == 202:
            server.shutdown()


parser = argparse.ArgumentParser()
parser.add_argument('--port', type=int)
parser.add_argument('--listen-fd', type=int)
parser.add_argument('--handover')
parser.add_argument('--check-handover')
args = parser.parse_args()
if args.check_handover:
    state = pyhandover.decode(open(args.check_handover, 'rb').read())
    assert isinstance(state['app']['hits'], collections.deque)
    print(json.dumps({'hits': len(state['app']['hits'])}))
    sys.exit(0)
state = pyhandover.read_once(args.handover) if args.handover else None
server = pyhandover.Server(('127.0.0.1', args.port), Handler, listen_fd=args.listen_fd, state=state)
server.app = state['app'] if state else {'hits': collections.deque(), 'busy': []}
try:
    server.run(quiesce=lambda: None, resume=lambda: None, release=lambda: None, folder=FOLDER,
               busy=lambda: server.app['busy'], state=lambda: {'app': server.app},
               rebuild=lambda state: setattr(server, 'app', state['app']),
               argv=lambda handover, fd: ['--port', str(args.port), '--listen-fd', str(fd), '--handover', str(handover)])
except KeyboardInterrupt:
    pass
"""


def free_port():
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


class ReloadInPlace(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory(prefix="pyhandover-test-")
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.script = self.root / "service.py"
        self.write("one")
        self.port = free_port()
        self.log = (self.root / "service.log").open("w+")
        self.addCleanup(self.log.close)
        self.process = subprocess.Popen([sys.executable, "-u", str(self.script), "--port", str(self.port)],
                                        stdout=self.log, stderr=subprocess.STDOUT)
        self.addCleanup(self.stop)
        deadline = time.monotonic() + 10
        while True:
            try:
                self.call("/count")
                break
            except OSError:
                self.assertIsNone(self.process.poll(), self.output())
                self.assertLess(time.monotonic(), deadline)
                time.sleep(.05)

    def write(self, version, broken=False):
        text = SERVICE.replace("VERSION = 'one'", f"VERSION = {version!r}")
        text = f"TOOLS = {str(TOOLS)!r}\nFOLDER = {str(self.root)!r}\n" + text
        self.script.write_text(text + ("\ndef (\n" if broken else ""))

    def output(self):
        self.log.flush()
        self.log.seek(0)
        return self.log.read()

    def stop(self):
        if self.process.poll() is None:
            self.process.send_signal(2)
            try:
                self.process.wait(10)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait()

    def call(self, path, post=False, timeout=30):
        request = urllib.request.Request(f"http://127.0.0.1:{self.port}{path}", data=b"{}" if post else None)
        try:
            with urllib.request.urlopen(request, timeout=timeout) as response:
                return response.status, json.load(response)
        except urllib.error.HTTPError as error:
            return error.code, json.load(error)

    def test_the_new_code_runs_in_the_same_process_with_the_state_and_no_request_lost(self):
        for _ in range(5):
            self.call("/count")
        slow = {}
        waiting = threading.Thread(target=lambda: slow.update(zip(("status", "body"), self.call("/slow"))))
        waiting.start()
        failures, answered, stop = [], [], threading.Event()
        def guests():
            while not stop.is_set():
                try:
                    status, body = self.call("/count")
                    (answered if status == 200 else failures).append(body)
                except Exception as error:
                    failures.append(repr(error))
        guest = threading.Thread(target=guests)
        guest.start()
        time.sleep(.2)
        self.write("two")
        status, accepted = self.call("/reload", post=True)
        self.assertEqual(status, 202, accepted)
        self.assertEqual(accepted["check"]["hits"] > 5, True)
        deadline, polls = time.monotonic() + 20, 1
        while self.call("/count")[1]["version"] != "two":
            self.assertLess(time.monotonic(), deadline, self.output())
            polls += 1
            time.sleep(.05)
        stop.set()
        guest.join()
        waiting.join()
        self.assertEqual(failures, [])
        self.assertEqual(slow["status"], 200, "the running request was not let finish")
        status, body = self.call("/count")
        self.assertEqual(body["status"]["pid"], self.process.pid)
        self.assertEqual(body["status"]["generation"], 2)
        # Every request before and during the reload left its hit in the deque
        # passed to the new generation by the handover: the start-up probe,
        # five requests, the slow one, the guests' requests, the polls and this
        # one.
        self.assertEqual(body["hits"], 1 + 5 + 1 + len(answered) + polls + 1)
        self.assertFalse((self.root / "service-handover.pickle").exists())

    def test_code_that_cannot_take_over_or_a_busy_service_keeps_the_current_code(self):
        self.write("broken", broken=True)
        status, refused = self.call("/reload", post=True)
        self.assertEqual(status, 409)
        self.assertIn("cannot take over", refused["error"])
        self.write("two")
        self.call("/busy", post=True)
        status, refused = self.call("/reload", post=True)
        self.assertEqual(status, 409)
        self.assertEqual(refused["busy"], ["a job is running"])
        status, body = self.call("/count")
        self.assertEqual((body["version"], body["status"]["generation"]), ("one", 1))
        self.assertFalse((self.root / "service-handover.check").exists())


class StatusHandler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_GET(self):
        data = json.dumps(self.server.status()).encode()
        self.send_response(200)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)


class ExecReached(Exception):
    """The exception raised by the tests' os.execv, so a handover that gets
    that far does not replace the test process."""


class FailuresAfterThePreflight(unittest.TestCase):
    """Every failure between the preflight and the exec leaves the old
    generation serving and reports the failure. A failure before release()
    resumes the old generation and removes the snapshot's files, and a failure
    in release() or after it rebuilds the old generation from its state. The
    service is a Server in this process, with its handover running in a thread
    as Server.run does in a service, and the real os.execv is not called."""

    STATE = {"app": {"hits": 3}}

    def setUp(self):
        folder = tempfile.TemporaryDirectory(prefix="pyhandover-failure-")
        self.addCleanup(folder.cleanup)
        self.folder = Path(folder.name)
        self.script = self.folder / "next.py"
        self.script.write_text("import json\nprint(json.dumps({'checked': True}))\n")
        self.snapshot = self.folder / "service-handover.pickle"
        self.calls = []
        self.fail = {}
        self.state_calls = 0
        execv = mock.patch.object(pyhandover.os, "execv", side_effect=ExecReached("exec reached"))
        execv.start()
        self.addCleanup(execv.stop)
        self.server = pyhandover.Server(("127.0.0.1", 0), StatusHandler)
        self.addCleanup(self.server.server_close)
        self.thread = threading.Thread(target=self.server.run, daemon=True, kwargs=dict(
            quiesce=lambda: self.step("quiesce"), resume=lambda: self.step("resume"), busy=list,
            state=self.state, release=lambda: self.step("release"), folder=self.folder,
            argv=lambda handover, fd: ["--handover", str(handover), "--listen-fd", str(fd)],
            rebuild=lambda state: self.calls.append(("rebuild", state["app"]))))
        self.thread.start()
        self.addCleanup(self.stop)

    def step(self, name):
        self.calls.append(name)
        if name in self.fail:
            raise self.fail[name]

    def state(self):
        # The preflight takes the state first, the handover second.
        self.state_calls += 1
        if self.state_calls > 1 and "state" in self.fail:
            raise self.fail["state"]
        return self.STATE

    def stop(self):
        if self.thread.is_alive():
            self.server.reload = None
            self.server.shutdown()
            self.thread.join(10)

    def hand_over(self):
        self.state_calls = 0
        body, status = self.server.request_reload(self.script, busy=list, state=self.state, folder=self.folder)
        self.assertEqual(status, 202, body)
        self.server.shutdown()
        deadline = time.monotonic() + 20
        while (self.server.reload_error or {}).get("attempt") != self.server.reload_attempt:
            self.assertTrue(self.thread.is_alive(), "Server.run ended, so the service stopped")
            self.assertLess(time.monotonic(), deadline)
            time.sleep(.02)
        error = self.server.reload_error["error"]
        with urllib.request.urlopen(f"http://127.0.0.1:{self.server.server_port}/", timeout=10) as response:
            self.assertEqual(json.load(response)["reloadError"]["error"], error)
        return error

    def failing_write(self, step):
        """Return patches that make the write of the final snapshot fail with
        ENOSPC at `step`: creating the temporary file, writing it, syncing it
        or renaming it over the snapshot. The write goes to /dev/full, and
        /dev/full answers every write with ENOSPC. The preflight's file is
        written as usual."""
        temporary = str(self.snapshot) + ".tmp"
        full = OSError(errno.ENOSPC, os.strerror(errno.ENOSPC))
        real_open, real_fsync, real_replace = os.open, os.fsync, os.replace
        ours = set()

        def open_(path, flags, mode=0o777, *args, **kwargs):
            if str(path) != temporary:
                return real_open(path, flags, mode, *args, **kwargs)
            if step == "open":
                raise full
            descriptor = real_open("/dev/full" if step == "write" else path, flags, mode, *args, **kwargs)
            ours.add(descriptor)
            return descriptor

        def fsync(descriptor):
            if step == "fsync" and descriptor in ours:
                raise full
            return real_fsync(descriptor)

        def replace(source, target, *args, **kwargs):
            if step == "replace" and str(target) == str(self.snapshot):
                raise full
            return real_replace(source, target, *args, **kwargs)

        return [mock.patch.object(pyhandover.os, "open", open_), mock.patch.object(pyhandover.os, "fsync", fsync),
                mock.patch.object(pyhandover.os, "replace", replace)]

    def test_a_write_of_the_snapshot_that_fails_resumes_the_old_generation(self):
        for step in ("open", "write", "fsync", "replace"):
            with self.subTest(step=step):
                self.calls.clear()
                patches = self.failing_write(step)
                for patch in patches:
                    patch.start()
                try:
                    error = self.hand_over()
                finally:
                    for patch in patches:
                        patch.stop()
                self.assertEqual(self.calls, ["quiesce", "resume"])
                self.assertIn(f"Writing the state to {self.snapshot} failed", error)
                self.assertIn("No space left on device", error)
                self.assertEqual(sorted(p.name for p in self.folder.iterdir()), ["next.py"])

    def test_a_failure_before_the_write_resumes_the_old_generation(self):
        for step, failure in (("quiesce", RuntimeError("the workers did not stop")),
                              ("state", KeyError("lyrics"))):
            with self.subTest(step=step):
                self.calls.clear()
                self.fail = {step: failure}
                error = self.hand_over()
                self.assertEqual(self.calls, ["quiesce", "resume"])
                self.assertIn(type(failure).__name__, error)

    def test_a_failure_from_release_on_rebuilds_from_the_state(self):
        announce = print

        def broken_stdout(*args, **kwargs):
            if args and str(args[0]).startswith("Generation"):
                raise BrokenPipeError(errno.EPIPE, os.strerror(errno.EPIPE))
            announce(*args, **kwargs)

        cases = (("release", {"release": OSError(errno.EIO, os.strerror(errno.EIO))}, None, "Input/output error"),
                 ("announcement", {}, mock.patch.object(pyhandover, "print", broken_stdout, create=True),
                  "Broken pipe"),
                 ("exec", {}, mock.patch.object(pyhandover.os, "execv",
                                                side_effect=OSError(errno.ENOENT, os.strerror(errno.ENOENT))),
                  "No such file or directory"))
        for name, fail, patch, reported in cases:
            with self.subTest(step=name):
                self.calls.clear()
                self.fail = fail
                if patch is not None:
                    patch.start()
                try:
                    error = self.hand_over()
                finally:
                    if patch is not None:
                        patch.stop()
                self.assertEqual(self.calls, ["quiesce", "release", ("rebuild", self.STATE["app"])])
                self.assertIn("rebuilt from its state", error)
                self.assertIn(reported, error)
                self.assertFalse(self.snapshot.exists())

    def test_execute_keeps_the_generation_when_the_write_fails(self):
        # A process that is not an HTTP server calls execute itself and
        # catches ValueError, as the window switcher does.
        patches = self.failing_write("write")
        for patch in patches:
            patch.start()
        try:
            with self.assertRaises(pyhandover.Kept) as kept:
                pyhandover.execute(self.script, self.STATE, argv=lambda path: [], keep=[],
                                   release=lambda: self.step("release"), folder=self.folder)
        finally:
            for patch in patches:
                patch.stop()
        self.assertIsInstance(kept.exception, ValueError)
        self.assertIn("No space left on device", str(kept.exception))
        self.assertNotIn("release", self.calls)
        self.assertEqual(sorted(p.name for p in self.folder.iterdir()), ["next.py"])


class HandoverEncoding(unittest.TestCase):
    def test_plain_values_keep_their_types(self):
        state = {"queue": collections.deque([1, 2]), "buckets": collections.defaultdict(collections.deque),
                 "pair": ("a", 1), "seen": {1, 2}}
        state["buckets"][("ip", "act")].append(1.5)
        back = pyhandover.decode(pyhandover.encode(state))
        for name in state:
            self.assertEqual(back[name], state[name])
            self.assertIs(type(back[name]), type(state[name]))

    def test_a_value_the_next_generation_cannot_read_is_refused(self):
        for value in (threading.Event(), Path("/tmp"), object()):
            with self.subTest(value=type(value).__name__):
                with self.assertRaisesRegex(ValueError, "is not plain data"):
                    pyhandover.encode({"value": value})


if __name__ == "__main__":
    unittest.main()
