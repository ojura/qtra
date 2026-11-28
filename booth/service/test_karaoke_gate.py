"""Tests of the checks for external karaoke tracks, with a stub Spotify. A
track sung from a timing file prepared by an agent stays out of the queue, and
next, skip and resume do not start it, until that timing file for the exact
recording is loaded and the stage reports showing it. The tests do not reach a
real Spotify."""
from __future__ import annotations

import io
import json
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import server
from test_karaoke import sheet as karaoke_sheet
from test_server import track, TRACK_A
from test_service_workflows import WorkflowSpotify

RASPUTIN = 'spotify:track:' + 'r' * 22


class KaraokeGate(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory(prefix='booth-karaoke-gate-')
        self.addCleanup(directory.cleanup)
        self.stamp = 1800000000000
        for clock in (patch.object(server, 'now_ms', side_effect=lambda: self.stamp),
                      patch.object(server, 'monotonic_ms', side_effect=lambda: self.stamp),
                      patch.object(server.Party, '_lan_url', return_value='http://fixture.invalid:8787'),
                      patch.object(server.Party, '_write_qr', return_value=None)):
            clock.start()
            self.addCleanup(clock.stop)
        self.client = WorkflowSpotify()
        self.party = server.Party(Path(directory.name), client=self.client)
        self.addCleanup(self.party.db.close)

    def declare(self):
        self.party.admin('karaoke', {'command': 'external', 'trackUri': RASPUTIN, 'title': 'Rasputin'})

    def load_sheet(self, uid=None):
        body = {**karaoke_sheet(), 'trackUri': RASPUTIN, 'title': 'Rasputin'}
        if uid:
            body['trackUid'] = uid
        self.party.admin('karaoke', body)

    def stage_reports(self, active=True):
        self.party.admin('karaoke', {'command': 'stage', 'active': active,
                                     **({'trackUri': RASPUTIN} if active else {})})

    def gate(self):
        """Return the externalKaraoke field as the published state file holds
        it."""
        with self.party.lock:
            self.party._publish()
        return json.loads((self.party.data / 'state.json').read_text())['externalKaraoke']

    def commands(self, phase):
        records = [json.loads(row[0]) for row in self.party.db.execute(
            "SELECT payload FROM events WHERE kind='command' ORDER BY id")]
        return [record for record in records if record['phase'] == phase]

    def http(self, path, body):
        class Quiet(server.Handler):
            def log_message(self, *args):
                pass
        handler = object.__new__(Quiet)
        handler.server = SimpleNamespace(party=self.party, status=lambda: {})
        handler.client_address = ('127.0.0.1', 41001)
        data = json.dumps(body).encode()
        head = [f'POST {path} HTTP/1.1', 'Host: fixture.invalid', 'Connection: close',
                f'Content-Length: {len(data)}', 'Content-Type: application/json',
                'Authorization: Bearer ' + self.party.admin_token]
        handler.rfile = io.BytesIO(('\r\n'.join(head) + '\r\n\r\n').encode() + data)
        handler.wfile = io.BytesIO()
        handler.close_connection = True
        handler.handle_one_request()
        status, payload = handler.wfile.getvalue().split(b'\r\n\r\n', 1)
        return int(status.split(b' ', 2)[1]), json.loads(payload)

    def test_a_declared_external_karaoke_request_waits_out_of_the_queue_until_it_is_ready(self):
        self.declare()
        self.party.request({'requestId': 'rasputin-arijan', 'uri': RASPUTIN, 'requestedBy': 'Arijan'})
        self.stamp += 1
        self.party.request({'requestId': 'later-song', 'uri': TRACK_A, 'requestedBy': 'Ivana'})
        self.party._refresh()
        for _ in range(3):
            self.party._dispatch()
        self.assertEqual([uri for uri, _ in self.client.enqueue_calls], [TRACK_A])
        self.party._publish()
        held, = self.gate()['tracks']
        self.assertEqual((held['uri'], held['title'], held['ready'], held['missing'], held['heldRequests']),
                         (RASPUTIN, 'Rasputin', False, ['timing', 'stage'], ['rasputin-arijan']))
        self.load_sheet()
        self.party._dispatch()
        self.assertEqual(self.gate()['tracks'][0]['missing'], ['stage'])
        self.assertEqual(len(self.client.enqueue_calls), 1)
        self.stage_reports()
        self.party._dispatch()
        self.assertEqual(self.client.enqueue_calls[-1], (RASPUTIN, 'rasputin-arijan'))
        self.assertTrue(self.gate()['tracks'][0]['ready'])

    def test_next_and_skip_refuse_an_unready_external_karaoke_track_at_the_head_of_the_queue(self):
        self.client.queue.insert(0, {**track(RASPUTIN), 'uid': 'rasputin-occurrence', 'source': 'queue'})
        self.declare()
        self.party._refresh()
        self.assertEqual(self.gate()['next'], {'uri': RASPUTIN, 'uid': 'rasputin-occurrence', 'title': 'Rasputin',
                                               'external': True, 'ready': False, 'missing': ['timing', 'stage']})
        with self.assertRaises(server.ExternalKaraokeNotReady) as refused:
            self.party.admin('next', {})
        self.assertEqual(refused.exception.entry['missing'], ['timing', 'stage'])
        skip = {'direction': 'next', 'expectedCurrentUid': self.client.current['uid'],
                'expectedDeviceId': 'fixture-device', 'source': 'native'}
        status, body = self.http('/api/admin/skip', skip)
        self.assertEqual(status, 409)
        self.assertFalse(body['dispatched'])
        self.assertEqual(body['karaoke']['missing'], ['timing', 'stage'])
        self.assertIn('Rasputin is an external karaoke track', body['error'])
        self.assertEqual(self.client.control_calls, [])
        rejected = self.commands('rejected')
        self.assertEqual([(record['errorType'], record['dispatched']) for record in rejected],
                         [('ExternalKaraokeNotReady', False)] * 2)
        self.load_sheet()
        self.stage_reports()
        self.assertTrue(self.gate()['next']['ready'])
        self.party.admin('next', {})
        self.assertEqual(self.client.control_calls, ['next'])

    def test_resume_is_held_for_an_unready_current_external_karaoke_track_and_pause_never_is(self):
        self.client.current = {**track(RASPUTIN), 'uid': 'rasputin-now', 'playing': False, 'paused': True,
                               'buffering': False, 'progressMs': 0, 'observedAt': self.stamp}
        self.load_sheet()
        self.party._refresh()
        self.assertEqual(self.gate()['current']['missing'], ['stage'])
        resume = {'paused': False, 'expectedCurrentUid': 'rasputin-now', 'expectedDeviceId': 'fixture-device',
                  'source': 'api'}
        for action, body in (('playback', resume), ('resume', {})):
            with self.subTest(action=action), self.assertRaises(server.ExternalKaraokeNotReady):
                self.party.admin(action, body)
        self.assertEqual(self.client.set_paused_calls, [])
        self.assertEqual(self.client.control_calls, [])
        self.party.admin('playback', dict(resume, paused=True))
        self.assertEqual(self.client.set_paused_calls, [(True, 'rasputin-now', 'fixture-device')])
        self.stage_reports()
        self.party.admin('playback', resume)
        self.assertEqual(self.client.set_paused_calls[-1], (False, 'rasputin-now', 'fixture-device'))

    def test_previous_is_held_when_it_could_start_an_unready_external_karaoke_track(self):
        self.client.current = {**track(RASPUTIN), 'uid': 'rasputin-now', 'playing': True, 'paused': False,
                               'buffering': False, 'progressMs': 5000, 'observedAt': self.stamp}
        self.party._refresh()
        self.client.current = {**track(TRACK_A), 'uid': 'after-rasputin', 'playing': True, 'paused': False,
                               'buffering': False, 'progressMs': 1000, 'observedAt': self.stamp}
        self.load_sheet()
        self.party._refresh()
        self.assertEqual(self.gate()['previous']['uri'], RASPUTIN)
        back = {'direction': 'previous', 'expectedCurrentUid': 'after-rasputin', 'expectedDeviceId': 'fixture-device',
                'source': 'native'}
        status, body = self.http('/api/admin/skip', back)
        self.assertEqual((status, body['karaoke']['uri'], body['karaoke']['missing']), (409, RASPUTIN, ['stage']))

    def test_a_stage_report_counts_for_thirty_seconds(self):
        self.client.queue.insert(0, {**track(RASPUTIN), 'uid': 'rasputin-occurrence', 'source': 'queue'})
        self.load_sheet()
        self.stage_reports()
        self.party._refresh()
        self.assertTrue(self.gate()['next']['ready'])
        self.stamp += server.KARAOKE_STAGE_REPORT_MS + 1
        self.party._publish()
        self.assertEqual(self.gate()['next']['missing'], ['stage'])
        self.assertFalse(self.gate()['stage']['fresh'])
        self.stage_reports()
        self.assertTrue(self.gate()['next']['ready'])
        self.stage_reports(active=False)
        self.assertEqual(self.gate()['next']['missing'], ['stage'])

    def test_a_timing_file_bound_to_another_occurrence_does_not_make_this_one_ready(self):
        self.client.queue.insert(0, {**track(RASPUTIN), 'uid': 'second-rasputin', 'source': 'queue'})
        self.load_sheet(uid='first-rasputin')
        self.stage_reports()
        self.party._refresh()
        self.assertEqual(self.gate()['next']['missing'], ['timing'])

    def test_a_declared_track_is_released_once_it_has_played(self):
        self.declare()
        self.client.current = {**track(RASPUTIN), 'uid': 'rasputin-now', 'playing': True, 'paused': False,
                               'buffering': False, 'progressMs': 1000, 'observedAt': self.stamp}
        self.party._refresh()
        self.assertEqual([entry['uri'] for entry in self.gate()['tracks']], [RASPUTIN])
        self.client.current = {**track(TRACK_A), 'uid': 'next-song', 'playing': True, 'paused': False,
                               'buffering': False, 'progressMs': 0, 'observedAt': self.stamp}
        self.party._refresh()
        self.assertEqual(self.gate()['tracks'], [])
        self.assertEqual(self.party.setting('externalKaraoke', None), {})
        released = [json.loads(row[0]) for row in self.party.db.execute(
            "SELECT payload FROM events WHERE kind='karaoke' ORDER BY id")]
        self.assertEqual(released[-1], {'command': 'played', 'trackUri': RASPUTIN})

    def test_tracks_with_only_source_lyrics_pass_and_the_commands_are_validated(self):
        self.party._refresh()
        self.assertEqual({key: self.gate()[key]['ready'] for key in ('next', 'current')}, {'next': True, 'current': True})
        self.assertFalse(self.gate()['next']['external'])
        self.party.admin('next', {})
        self.assertEqual(self.client.control_calls, ['next'])
        for bad in ({'command': 'external', 'trackUri': 'not-a-track'},
                    {'command': 'external', 'trackUri': RASPUTIN, 'extra': 1},
                    {'command': 'stage', 'active': 'yes'},
                    {'command': 'stage', 'active': True}):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                self.party.admin('karaoke', bad)
        self.declare()
        self.party.admin('karaoke', {'command': 'release', 'trackUri': RASPUTIN})
        self.assertEqual(self.gate()['tracks'], [])


if __name__ == '__main__':
    unittest.main()
