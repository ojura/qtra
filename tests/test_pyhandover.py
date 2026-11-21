"""Reloading a Python HTTP service in place, on a minimal service that knows
nothing but tools/pyhandover.py."""
from __future__ import annotations

import collections
import json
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
        # Every request before and during the reload left its hit in the
        # carried deque: the start-up probe, five, the slow one, the guests',
        # the polls and this one.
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
                with self.assertRaisesRegex(ValueError, "cannot carry"):
                    pyhandover.encode({"value": value})


if __name__ == "__main__":
    unittest.main()
