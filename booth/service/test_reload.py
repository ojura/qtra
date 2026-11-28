"""Tests of the service's reload: the same process and listening socket go on
with the new code and the in-memory state, or with the old code when the new
code cannot take over. The service here is private: it has its own copy of the
code, its own state directory and port, and its Spotify endpoints point at free
ports, so every Spotify connection is refused."""
from __future__ import annotations

import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
from types import SimpleNamespace
import unittest
import urllib.error
import urllib.request
from unittest.mock import patch

import deps
from state_dir import admin_token_file
import server
from spotify_native import SpotifyClient
from test_server import FakeSpotify

HERE = Path(__file__).resolve().parent


def free_port():
    with socket.socket() as probe:
        probe.bind(('127.0.0.1', 0))
        return probe.getsockname()[1]


class PrivateService:
    def __init__(self, root):
        self.code = root / 'booth' / 'service'
        shutil.copytree(HERE, self.code, ignore=shutil.ignore_patterns('__pycache__', 'test_*.py'))
        # The service and its launcher import qtra's tools (pyhandover, file_lock),
        # so the copy includes every module in tools/, and the test does not
        # have to follow the service's imports.
        (root / 'tools').mkdir()
        for tool in (HERE.parents[1] / 'tools').glob('*.py'):
            shutil.copy(tool, root / 'tools')
        # The service reads the song props from the booth's plugins, beside its own folder.
        shutil.copytree(HERE.parent / 'plugins', root / 'booth' / 'plugins')
        self.data = root / 'data'
        self.port = free_port()
        self.log = (root / 'server.log').open('w+')
        self.process = subprocess.Popen(
            [sys.executable, '-u', str(self.code / 'server.py'), '--data', str(self.data), '--port', str(self.port),
             '--bind', '127.0.0.1', '--spotify-debug-port', str(free_port()),
             '--spotify-controller', f'http://127.0.0.1:{free_port()}'],
            stdout=self.log, stderr=subprocess.STDOUT, env=deps.environment())
        deadline = time.monotonic() + 30
        while self.health() is None:
            if self.process.poll() is not None or time.monotonic() > deadline:
                raise AssertionError('The private service did not start:\n' + self.output())
            time.sleep(.05)
        self.token = admin_token_file(self.data).read_text().strip()
        (self.data / 'server.pid').write_text(str(self.process.pid))

    def output(self):
        self.log.flush()
        self.log.seek(0)
        return self.log.read()

    def stop(self):
        if self.process.poll() is None:
            self.process.send_signal(2)
            try:
                self.process.wait(20)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait()
        self.log.close()

    def call(self, path, body=None, *, admin=False, timeout=10):
        headers = {'Content-Type': 'application/json'}
        if admin:
            headers['Authorization'] = 'Bearer ' + self.token
        data = None if body is None else json.dumps(body).encode()
        request = urllib.request.Request(f'http://127.0.0.1:{self.port}{path}', data=data, headers=headers)
        try:
            with urllib.request.urlopen(request, timeout=timeout) as response:
                return response.status, self.decode(response), response.headers
        except urllib.error.HTTPError as error:
            return error.code, self.decode(error), error.headers

    @staticmethod
    def decode(response):
        body = response.read()
        return json.loads(body) if response.headers.get_content_type() == 'application/json' else body

    def health(self):
        try:
            return self.call('/health', timeout=2)[1]
        except OSError:
            return None


class ServiceReload(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory(prefix='booth-reload-test-')
        self.addCleanup(directory.cleanup)
        self.service = PrivateService(Path(directory.name))
        self.addCleanup(self.service.stop)

    def edit_code(self, old, new):
        script = self.service.code / 'server.py'
        text = script.read_text()
        self.assertIn(old, text)
        script.write_text(text.replace(old, new, 1))

    def test_a_reload_keeps_the_process_socket_and_state_and_runs_the_new_code(self):
        service = self.service
        self.assertEqual(service.call('/api/state?guestId=guest-1')[0], 200)
        for _ in range(20):
            self.assertEqual(service.call('/api/mood', {'guestId': 'guest-1', 'mood': 'dance'})[0], 200)
        for text in ('Prvi natpis', 'Drugi natpis', 'Treći natpis'):
            self.assertEqual(service.call('/api/admin/cue', {'text': text, 'seconds': 40}, admin=True)[0], 200)
        presence = {'agentSessionId': 'reload-agent', 'sequence': 3, 'state': 'online', 'leaseSeconds': 120}
        self.assertEqual(service.call('/api/admin/presence', presence, admin=True)[0], 200)
        self.assertEqual(service.call('/api/search/cancel', {'searchId': 'tombstone-1'})[0], 200)
        # The service shows a caption on its next turn, and the cues wait in
        # its queue behind it.
        deadline = time.monotonic() + 10
        while (before := service.call('/api/state')[1])['caption'] is None:
            self.assertLess(time.monotonic(), deadline, 'a caption did not show')
            time.sleep(.1)
        events_after = service.call('/api/admin/events?after=-1', admin=True)[1]['lastId']
        self.assertTrue(service.call('/')[2]['Server'].startswith('LaricsDJ/1.0 '))
        self.edit_code("server_version = 'LaricsDJ/1.0'", "server_version = 'LaricsDJ/1.0-next'")

        # Guests keep loading the page and the DJ keeps waiting for events
        # while the service changes code.
        failures, served, stop = [], [], threading.Event()
        def guests():
            while not stop.is_set():
                for path in ('/', '/api/state'):
                    try:
                        status = service.call(path, timeout=30)[0]
                        (served if status == 200 else failures).append((path, status))
                    except Exception as error:
                        failures.append((path, repr(error)))
                time.sleep(.01)
        guest = threading.Thread(target=guests)
        guest.start()
        waited = {}
        def wait_for_events():
            started = time.monotonic()
            waited['status'] = service.call(f'/api/admin/events?after={events_after}&wait=40', admin=True, timeout=60)[0]
            waited['seconds'] = time.monotonic() - started
        poll = threading.Thread(target=wait_for_events)
        poll.start()
        time.sleep(.5)

        status, accepted, _ = service.call('/api/admin/reload', {}, admin=True, timeout=150)
        self.assertEqual(status, 202, accepted)
        self.assertEqual(accepted['generation'], 1)
        deadline = time.monotonic() + 60
        while (service.health() or {}).get('service', {}).get('generation') != 2:
            self.assertLess(time.monotonic(), deadline, 'the second generation did not start:\n' + service.output())
            time.sleep(.05)
        time.sleep(.5)
        stop.set()
        guest.join()
        poll.join(60)

        health = service.health()['service']
        self.assertEqual(health['pid'], service.process.pid)
        self.assertIsNone(service.process.poll())
        self.assertEqual(health['handover'], {'dropped': [], 'notCarried': []})
        self.assertEqual(failures, [])
        self.assertGreater(len(served), 10)
        self.assertEqual(waited['status'], 200)
        self.assertLess(waited['seconds'], 30, 'the waiting DJ was held until its timeout')
        self.assertTrue(service.call('/')[2]['Server'].startswith('LaricsDJ/1.0-next '))
        self.assertFalse((service.data / 'service-handover.pickle').exists())

        after = service.call('/api/state')[1]
        self.assertGreater(after['revision'], before['revision'])
        # If the caption were not handed over, the new generation would show
        # the next queued caption, and if the queue were not handed over
        # either, it would not show a caption.
        self.assertEqual(after['caption'], before['caption'])
        self.assertEqual(after['dj']['llm']['activeCount'], 1)
        # The rate limit, the presence watermark and the cancelled search
        # are in memory only, and all three hold in the new generation.
        status, refused, _ = service.call('/api/mood', {'guestId': 'guest-1', 'mood': 'dance'})
        self.assertEqual(status, 400)
        self.assertIn('breathing room', refused['error'])
        older = dict(presence, sequence=2)
        status, refused, _ = service.call('/api/admin/presence', older, admin=True)
        self.assertEqual(status, 400)
        self.assertIn('older', refused['error'])
        self.assertEqual(service.call('/api/search?q=abc&searchId=tombstone-1')[1],
                         {'tracks': [], 'cancelled': True, 'searchId': 'tombstone-1'})
        # The next generation can be reloaded in turn.
        self.assertEqual(service.call('/api/admin/reload', {}, admin=True, timeout=150)[0], 202)
        deadline = time.monotonic() + 60
        while (service.health() or {}).get('service', {}).get('generation') != 3:
            self.assertLess(time.monotonic(), deadline, 'the third generation did not start:\n' + service.output())
            time.sleep(.05)
        self.assertEqual(service.health()['service']['pid'], service.process.pid)

    def test_code_that_cannot_take_over_leaves_the_service_on_its_current_code(self):
        service = self.service
        self.assertEqual(service.call('/api/admin/cue', {'text': 'Ostajem', 'seconds': 40}, admin=True)[0], 200)
        for broken, reason in (("    main()\n", "    main(\n"),
                               ("        carried = state.get('party') or {}\n",
                                "        raise RuntimeError('restore refuses on purpose')\n")):
            with self.subTest(reason=reason.strip()):
                original = (service.code / 'server.py').read_text()
                self.edit_code(broken, reason)
                status, refused, _ = service.call('/api/admin/reload', {}, admin=True, timeout=150)
                (service.code / 'server.py').write_text(original)
                self.assertEqual(status, 409)
                self.assertIn('cannot take over', refused['error'])
                self.assertIn('SyntaxError' if 'main(' in reason else 'restore refuses on purpose', refused['error'])
                health = service.health()['service']
                self.assertEqual((health['pid'], health['generation']), (service.process.pid, 1))
                self.assertEqual(service.call('/api/state')[1]['caption']['text'], 'Ostajem')
                self.assertFalse((service.data / 'service-handover.check').exists())

    def test_the_operator_command_reports_the_new_generation(self):
        service = self.service
        command = [sys.executable, str(service.code / 'launch.py'), 'reload', '--data', str(service.data),
                   '--port', str(service.port)]
        reloaded = subprocess.run(command, capture_output=True, text=True, timeout=200, env=deps.environment())
        self.assertEqual(reloaded.returncode, 0, reloaded.stderr)
        result = json.loads(reloaded.stdout)
        self.assertEqual((result['pid'], result['previousGeneration'], result['generation']),
                         (service.process.pid, 1, 2))
        self.edit_code("    main()\n", "    main(\n")
        refused = subprocess.run(command, capture_output=True, text=True, timeout=200, env=deps.environment())
        self.assertEqual(refused.returncode, 1)
        self.assertIn('cannot take over', refused.stderr)


class HandoverState(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory(prefix='booth-handover-test-')
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)

    def party(self, folder, handover=None):
        party = server.Party(self.root / folder, client=FakeSpotify(), handover=handover)
        self.addCleanup(party.db.close)
        return party

    def test_every_attribute_is_carried_or_rebuilt_and_comes_back_equal(self):
        old = self.party('old')
        old.visit('guest-1')
        old.mood({'guestId': 'guest-1', 'mood': 'chaos'})
        old.limit('203.0.113.9', 'mood', 20, 60)
        old.cue('Natpis koji čeka', 30)
        old.cancel_search({'searchId': 'tombstone-2'})
        old.admin('presence', {'agentSessionId': 'agent-2', 'sequence': 4, 'state': 'online'})
        old._queue_signature = ('uid-a', 'uid-b')
        state = server.pyhandover.decode(server.pyhandover.encode({'generation': 1, **old.handover_state()}))
        carried = set(vars(old)) - old.HANDOVER_REBUILT
        self.assertEqual(set(state['party']), carried)
        new = self.party('new', state)
        self.assertEqual(new.handover_report, {'dropped': [], 'notCarried': []})
        for name in carried - {'revision'}:
            self.assertEqual(getattr(new, name), getattr(old, name), name)
            self.assertIs(type(getattr(new, name)), type(getattr(old, name)), name)
        self.assertEqual(new.revision, old.revision + 1)

    def test_a_value_the_next_generation_cannot_read_stops_the_handover(self):
        old = self.party('old')
        for value in (threading.Event(), Path('/tmp'), SimpleNamespace()):
            with self.subTest(value=type(value).__name__):
                old.mood_votes = {'guest': value}
                with self.assertRaisesRegex(ValueError, 'is not plain data'):
                    server.pyhandover.encode(old.handover_state())

    def test_attributes_on_one_side_only_are_reported(self):
        old = self.party('old')
        state = old.handover_state()
        state['party']['retired_attribute'] = 1
        del state['party']['mood_votes']
        new = self.party('new', state)
        self.assertEqual(new.handover_report, {'dropped': ['retired_attribute'], 'notCarried': ['mood_votes']})

    def test_speech_work_in_progress_refuses_the_reload(self):
        host = server.Server(('127.0.0.1', 0), server.Handler)
        self.addCleanup(host.server_close)
        host.party = SimpleNamespace(audio=SimpleNamespace(pending_work=lambda: ['a dedication is being spoken']),
                                     handover_state=lambda: {}, data=self.root)
        result, status = server.request_reload(host, {})
        self.assertEqual(status, 409)
        self.assertIn('a dedication is being spoken', result['error'])
        self.assertIsNone(host.reload)

    def test_the_browser_session_stays_attached_across_a_reload(self):
        client = SpotifyClient(daemon='http://127.0.0.1:9')
        client.mode, client.target, client.session = 'native-via-web-controller', 'tab-1', 'session-1'
        with patch.object(client, '_http') as http:
            client.detach_for_handover()
        http.assert_not_called()
        successor = SpotifyClient(daemon='http://127.0.0.1:9')
        successor.restore_handover(client.handover_state())
        self.assertEqual((successor.mode, successor.target, successor.session),
                         ('native-via-web-controller', 'tab-1', 'session-1'))


if __name__ == '__main__':
    unittest.main()
