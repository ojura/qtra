"""Regression tests of requests and conversations, with isolated state and
without a Spotify session."""
from __future__ import annotations

import concurrent.futures
import copy
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import unittest
from unittest.mock import patch
import urllib.error
import urllib.request

import djctl
import server
from test_karaoke import sheet as karaoke_sheet
from spotify_native import SpotifyError


TRACK_A = 'spotify:track:' + 'a' * 22
TRACK_B = 'spotify:track:' + 'b' * 22
TRACK_RELINKED = 'spotify:track:' + 'c' * 22


def track(uri):
    return {'id': uri.rsplit(':', 1)[-1], 'uri': uri, 'title': uri[-1].upper(),
            'artist': 'Test artist', 'durationMs': 180000, 'source': 'queue'}


def observation(stamp, *, uri=TRACK_B, uid='current-occurrence', paused=False, buffering=False):
    return {'nowPlaying': {**track(uri), 'uid': uid, 'playing': not paused and not buffering,
                           'paused': paused, 'buffering': buffering, 'progressMs': 12000,
                           'observedAt': stamp},
            'queue': [], 'explicitQueueComplete': True, 'observedAt': stamp,
            'playbackState': {'source': 'harmony', 'paused': paused, 'buffering': buffering,
                              'positionMs': 12000, 'sourceTimestamp': stamp,
                              'device': {'id': 'fixture-device', 'name': 'Test player'}}}


class FakeSpotify:
    mode = 'fixture'

    def __init__(self):
        self.queue = []
        self.current = {**track(TRACK_B), 'playing': True}
        self.explicit_queue_complete = True
        self.enqueue_calls = []
        self.enqueue_error = None
        self.metadata_barrier = None
        self.control_calls = []
        self.control_result = None
        self.move_calls = []
        self.move_result = None
        self.move_error = None

    def track(self, uri):
        if self.metadata_barrier is not None:
            self.metadata_barrier.wait(timeout=5)
        return track(uri)

    def status(self):
        return copy.deepcopy({'nowPlaying': self.current, 'queue': self.queue,
                              'explicitQueueComplete': self.explicit_queue_complete})

    def control(self, action):
        self.control_calls.append(action)
        return copy.deepcopy(self.control_result if self.control_result is not None
                             else {'ok': True, 'action': action})

    def move_queue(self, uid, before_uid, expected):
        self.move_calls.append((uid, before_uid, list(expected)))
        if self.move_error is not None:
            raise self.move_error
        return copy.deepcopy(self.move_result)

    def enqueue(self, uri, request_id):
        self.enqueue_calls.append((uri, request_id))
        if self.enqueue_error is not None:
            raise self.enqueue_error
        queued = {**track(uri), 'uid': f'fixture-queue-{len(self.enqueue_calls)}'}
        self.queue.append(queued)
        return {'queued': True, 'uri': uri, 'requestId': request_id, 'uid': queued['uid']}


class PartyTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix='larics-dj-test-')
        self.addCleanup(self.directory.cleanup)
        self.stamp = 1800000000000
        self.clock = patch.object(server, 'now_ms', side_effect=lambda: self.stamp)
        self.clock.start()
        self.addCleanup(self.clock.stop)
        self.client = FakeSpotify()
        self.party = server.Party(Path(self.directory.name), client=self.client)
        self.addCleanup(self.party.db.close)

    def request(self, request_id='request-a', uri=TRACK_A):
        return self.party.request({'requestId': request_id, 'uri': uri,
                                   'requestedBy': 'Test guest'})

    def row(self, request_id='request-a'):
        return self.party.db.execute('SELECT * FROM requests WHERE id=?',
                                     (request_id,)).fetchone()

    def queued_request(self):
        self.request()
        self.party._refresh()
        self.party._dispatch()
        self.party._refresh()
        self.assertEqual(self.row()['status'], 'queued')

    def queue_events(self):
        return [json.loads(row['payload']) for row in self.party.db.execute(
            "SELECT payload FROM events WHERE kind='queue_changed' ORDER BY id")]

    def test_initial_queue_observation_establishes_baseline_without_change_event(self):
        for queue in ([], [{**track(TRACK_A), 'uid': 'first-occurrence'}]):
            with self.subTest(queue=queue):
                client = FakeSpotify()
                client.queue = queue
                party = server.Party(self.party.data / f'initial-{len(queue)}', client=client)
                self.addCleanup(party.db.close)
                party._refresh()
                initial = party.events()
                self.assertEqual([event['kind'] for event in initial['events']], ['track', 'spotify'])
                self.assertEqual(initial['state']['queue'], [{**item, 'status': 'queued'} for item in queue])
                party._refresh()
                self.assertEqual(party.events(after=initial['lastId'])['events'], [])

    def test_queue_changes_emit_ordered_actual_occurrences_for_reorder_add_and_remove(self):
        first = {'uid': 'first', 'uri': TRACK_A, 'source': 'queue'}
        second = {'uid': 'second', 'uri': TRACK_B, 'source': 'queue'}
        third = {'uid': 'third', 'uri': TRACK_RELINKED, 'source': 'context'}
        self.client.queue = [first, second]
        self.party._refresh()
        expected = []
        for queue in ([second, first], [second, first, third], [first, third], []):
            with self.subTest(queue=queue):
                self.client.queue = copy.deepcopy(queue)
                self.party._refresh()
                expected.append({'queue': queue})
                self.assertEqual(self.queue_events(), expected)
                self.party._refresh()
                self.assertEqual(self.queue_events(), expected)
        self.assertEqual(self.client.control_calls, [])
        self.assertEqual(self.client.enqueue_calls, [])

    def test_queue_changes_distinguish_duplicate_uids_and_no_uid_multiplicity(self):
        first = {'uid': 'repeat-1', 'uri': TRACK_A, 'source': 'queue'}
        second = {'uid': 'repeat-2', 'uri': TRACK_A, 'source': 'queue'}
        replacement = {'uid': 'repeat-3', 'uri': TRACK_A, 'source': 'queue'}
        unidentified = {'uid': None, 'uri': TRACK_A, 'source': 'queue'}
        self.client.queue = [first, second]
        self.party._refresh()
        expected = []
        cases = [([second, first], [second, first]),
                 ([second, replacement], [second, replacement]),
                 ([replacement], [replacement]),
                 ([track(TRACK_A)], [unidentified]),
                 ([track(TRACK_A), track(TRACK_A)], [unidentified, unidentified]),
                 ([track(TRACK_A)], [unidentified])]
        for queue, occurrences in cases:
            with self.subTest(queue=queue):
                self.client.queue = queue
                self.party._refresh()
                expected.append({'queue': occurrences})
                self.assertEqual(self.queue_events(), expected)

    def test_queue_changes_include_uri_and_source_but_ignore_observation_metadata(self):
        observed = observation(self.stamp)
        observed['queue'] = [{**track(TRACK_A), 'uid': 'same-occurrence'}]
        with patch.object(self.client, 'status', return_value=observed):
            self.party._refresh()
            last_id = self.party.events()['lastId']
            self.stamp += 2500
            observed['observedAt'] = self.stamp
            observed['nowPlaying'].update(progressMs=14500, observedAt=self.stamp, title='Updated title')
            observed['playbackState'].update(positionMs=14500, sourceTimestamp=self.stamp)
            observed['queue'][0].update(title='New metadata', artist='New artist',
                                        albumArt='fixture-art', requestedBy='Guest')
            self.party._refresh()
            self.assertEqual(self.party.events(after=last_id)['events'], [])
            self.assertEqual(self.party.snapshot()['nowPlaying']['progressMs'], 14500)
            expected = []
            for uri, source in [(TRACK_RELINKED, 'queue'), (TRACK_RELINKED, 'context'),
                                (TRACK_RELINKED, None)]:
                observed['queue'][0]['uri'] = uri
                if source is None:
                    observed['queue'][0].pop('source')
                else:
                    observed['queue'][0]['source'] = source
                self.party._refresh()
                expected.append({'queue': [{'uid': 'same-occurrence', 'uri': uri, 'source': source}]})
                self.assertEqual(self.queue_events(), expected)

    def test_pending_request_overlays_do_not_emit_actual_queue_changes(self):
        self.party._refresh()
        self.request()
        self.assertEqual(self.party.snapshot()['queue'][0]['id'], 'request-a')
        last_id = self.party.events()['lastId']
        self.party._refresh()
        self.assertEqual(self.party.events(after=last_id)['events'], [])
        self.assertEqual(self.queue_events(), [])
        self.assertEqual(self.client.queue, [])
        self.assertEqual(self.client.enqueue_calls, [])

    def test_disconnect_retains_queue_baseline_for_same_and_changed_reconnect(self):
        first = {'uid': 'first', 'uri': TRACK_A, 'source': 'queue'}
        second = {'uid': 'second', 'uri': TRACK_B, 'source': 'queue'}
        self.client.queue = [first]
        self.party._refresh()
        last_id = self.party.events()['lastId']
        for queue, changed in [([first], False), ([second], True)]:
            with self.subTest(queue=queue):
                with patch.object(self.client, 'status', side_effect=SpotifyError('Disconnected')):
                    self.party._refresh()
                    self.party._refresh()
                disconnected = self.party.events(after=last_id)
                self.assertEqual([event['kind'] for event in disconnected['events']], ['spotify'])
                self.assertFalse(disconnected['state']['spotify']['connected'])
                self.assertEqual(disconnected['state']['queue'], [])
                self.client.queue = queue
                self.party._refresh()
                reconnected = self.party.events(after=disconnected['lastId'])
                self.assertEqual([event['kind'] for event in reconnected['events']],
                                 ['spotify', 'queue_changed'] if changed else ['spotify'])
                self.assertEqual(reconnected['state']['queue'], [{**item, 'status': 'queued'} for item in queue])
                if changed:
                    self.assertEqual(reconnected['events'][-1]['payload'], {'queue': queue})
                last_id = reconnected['lastId']
        self.assertEqual(self.queue_events(), [{'queue': [second]}])

    def test_queue_change_wakes_existing_event_wait_with_updated_state(self):
        first = {'uid': 'first', 'uri': TRACK_A, 'source': 'queue'}
        second = {'uid': 'second', 'uri': TRACK_B, 'source': 'queue'}
        self.client.queue = [first, second]
        self.party._refresh()
        last_id = self.party.events()['lastId']
        waiting = threading.Event()
        condition_wait = self.party.changed.wait

        def signal_wait(timeout=None):
            waiting.set()
            return condition_wait(timeout)

        with patch.object(self.party.changed, 'wait', side_effect=signal_wait):
            with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
                pending = pool.submit(self.party.events, after=last_id, wait=45)
                try:
                    self.assertTrue(waiting.wait(timeout=5))
                    self.stamp += 2500
                    self.client.current.update(progressMs=2500, observedAt=self.stamp)
                    self.party._refresh()
                    self.assertEqual(self.party.events(after=last_id)['events'], [])
                    self.assertFalse(pending.done())
                    self.client.queue = [second, first]
                    self.party._refresh()
                    result = pending.result(timeout=5)
                    self.assertEqual([event['kind'] for event in result['events']], ['queue_changed'])
                    self.assertEqual(result['events'][0]['payload'], {'queue': [second, first]})
                    self.assertEqual(result['state']['queue'],
                                     [{**item, 'status': 'queued'} for item in [second, first]])
                finally:
                    with self.party.changed:
                        self.party.stop.set()
                        self.party.changed.notify_all()
                    pending.result(timeout=5)

    def test_queue_move_publishes_confirmed_order_and_keeps_request_metadata(self):
        self.queued_request()
        requested = self.client.queue[0]
        duplicate = {**track(TRACK_A), 'uid': 'another-occurrence'}
        self.client.queue.append(duplicate)
        self.party._refresh()
        fresh = self.client.status()
        fresh['queue'] = [duplicate, requested]
        self.client.move_result = {'ok': True, 'moved': True, 'status': fresh}
        expected = [requested['uid'], duplicate['uid']]
        with patch.object(self.client, 'status', wraps=self.client.status) as status:
            result = self.party.admin('move', {'uid': duplicate['uid'], 'beforeUid': requested['uid'],
                                               'expectedQueuedUids': expected})
        status.assert_not_called()
        self.assertEqual(self.client.move_calls, [(duplicate['uid'], requested['uid'], expected)])
        self.assertEqual(result, self.client.move_result)
        snapshot = self.party.snapshot()
        self.assertEqual([item['uid'] for item in snapshot['queue']], list(reversed(expected)))
        self.assertNotEqual(snapshot['queue'][0]['id'], 'request-a')
        self.assertEqual(snapshot['queue'][1]['id'], 'request-a')
        self.assertEqual(snapshot['queue'][1]['requestedBy'], 'Test guest')
        self.assertEqual(snapshot['nowPlaying'], fresh['nowPlaying'])
        self.assertEqual(json.loads((self.party.data / 'state.json').read_text())['queue'], snapshot['queue'])
        self.assertEqual(self.client.control_calls, [])
        self.assertEqual(len(self.client.enqueue_calls), 1)

    def test_queue_move_validates_before_read_receipts_or_dispatch(self):
        message = self.party.message({'requestId': 'move-validation', 'text': 'Keep the front lively.'})['message']
        valid = {'uid': 'second', 'beforeUid': 'first', 'expectedQueuedUids': ['first', 'second'],
                 'readThrough': message['id']}
        before = (self.party.revision, self.party._control_generation, self.party.last_seen)
        for change in ({'uid': None}, {'beforeUid': ''}, {'uid': 'first'},
                       {'expectedQueuedUids': 'first,second'}, {'expectedQueuedUids': ['first']},
                       {'expectedQueuedUids': ['first', 'second', 'second']},
                       {'expectedQueuedUids': ['first', None]}, {'uid': 'missing'}):
            with self.subTest(change=change), self.assertRaises(ValueError):
                self.party.admin('move', {**valid, **change})
            self.assertEqual((self.party.revision, self.party._control_generation, self.party.last_seen), before)
        self.assertIsNone(self.party.db.execute('SELECT read_at FROM chat WHERE id=?', (message['id'],)).fetchone()[0])
        self.assertEqual(self.client.move_calls, [])
        self.assertEqual(self.client.control_calls, [])

    def test_queue_move_failure_is_not_retried_or_published_as_success(self):
        self.party._refresh()
        with self.party.lock:
            self.party._publish()
        before = (self.party.revision, copy.deepcopy(self.party.playback),
                  (self.party.data / 'state.json').read_bytes())
        for failure in (SpotifyError('Stale order', dispatched=False),
                        SpotifyError('Confirmation lost', dispatched=True), None):
            with self.subTest(failure=failure):
                self.client.move_error = failure
                self.client.move_result = {'ok': True}  # A result without a verified status must also fail.
                calls = len(self.client.move_calls)
                with self.assertRaises(SpotifyError) as raised:
                    self.party.admin('move', {'uid': 'second', 'beforeUid': 'first',
                                              'expectedQueuedUids': ['first', 'second']})
                self.assertEqual(raised.exception.dispatched, failure.dispatched if failure else True)
                self.assertEqual(len(self.client.move_calls), calls + 1)
                self.assertEqual((self.party.revision, self.party.playback,
                                  (self.party.data / 'state.json').read_bytes()), before)
        self.assertEqual(self.client.control_calls, [])

    def test_late_poll_cannot_replace_a_verified_queue_move(self):
        old = observation(self.stamp)
        old['queue'] = [{**track(TRACK_A), 'uid': 'first'}, {**track(TRACK_B), 'uid': 'second'}]
        self.client.current, self.client.queue = old['nowPlaying'], old['queue']
        self.party._refresh()
        fresh = copy.deepcopy(old)
        fresh['queue'].reverse()
        self.client.move_result = {'ok': True, 'moved': True, 'status': fresh}
        last_id = self.party.events()['lastId']
        observed, release = threading.Event(), threading.Event()

        def delayed_status():
            observed.set()
            if not release.wait(timeout=5):
                raise AssertionError('The test did not release the old queue observation.')
            return old

        with patch.object(self.client, 'status', side_effect=delayed_status):
            with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
                pending = pool.submit(self.party._refresh)
                try:
                    self.assertTrue(observed.wait(timeout=5))
                    with self.party.lock:
                        release.set()
                        self.party.admin('move', {'uid': 'second', 'beforeUid': 'first',
                                                  'expectedQueuedUids': ['first', 'second']})
                finally:
                    release.set()
                pending.result(timeout=5)
        self.assertEqual(self.party.playback, fresh)
        self.assertEqual(self.client.move_calls, [('second', 'first', ['first', 'second'])])
        changes = [event for event in self.party.events(after=last_id)['events'] if event['kind'] == 'queue_changed']
        self.assertEqual(len(changes), 1)
        self.assertEqual([item['uid'] for item in changes[0]['payload']['queue']], ['second', 'first'])

    def test_transport_publishes_verified_pause_and_resume_before_returning(self):
        for action, paused in [('pause', True), ('resume', False)]:
            with self.subTest(action=action):
                old = observation(self.stamp, paused=not paused)
                self.client.current = old['nowPlaying']
                self.party._refresh()
                with self.party.lock:
                    self.party._publish()
                fresh = observation(self.stamp + 1000, paused=paused)
                self.client.control_result = {'ok': True, 'action': action, 'status': fresh}
                calls_before = len(self.client.control_calls)
                with patch.object(self.client, 'status', wraps=self.client.status) as status:
                    result = self.party.admin(action, {})
                status.assert_not_called()
                self.assertEqual(self.client.control_calls[calls_before:], [action])
                self.assertEqual(result, self.client.control_result)
                self.assertEqual(self.party.playback, fresh)
                self.assertEqual(self.party.snapshot()['nowPlaying'], fresh['nowPlaying'])
                published = json.loads((self.party.data / 'state.json').read_text())
                self.assertEqual(published['nowPlaying'], fresh['nowPlaying'])
                self.assertTrue(published['spotify']['connected'])

    def test_verified_transport_reconciles_relinked_uid_and_request_metadata(self):
        self.party.request({'requestId': 'request-a', 'uri': TRACK_A,
                            'requestedBy': 'Test guest', 'dedication': 'For the dancers'})
        self.party._refresh()
        self.party._dispatch()
        self.party._refresh()
        uid = self.client.queue[0]['uid']
        fresh = observation(self.stamp + 1000, uri=TRACK_RELINKED, uid=uid, paused=True)
        fresh['queue'] = [{**track(TRACK_A), 'uid': 'another-occurrence'}]
        self.client.control_result = {'ok': True, 'action': 'pause', 'status': fresh}
        self.party.admin('pause', {})
        self.assertEqual(self.row()['status'], 'playing')
        state = self.party.snapshot()
        current = state['nowPlaying']
        self.assertEqual(current['uri'], TRACK_RELINKED)
        self.assertEqual(current['uid'], uid)
        self.assertEqual(current['requestedUri'], TRACK_A)
        self.assertEqual(current['requestId'], 'request-a')
        self.assertEqual(current['requestedBy'], 'Test guest')
        self.assertEqual(current['dedication'], 'For the dancers')
        self.assertEqual(state['queue'][0]['uid'], 'another-occurrence')
        self.assertNotEqual(state['queue'][0]['id'], 'request-a')
        self.assertEqual(json.loads((self.party.data / 'state.json').read_text())['nowPlaying'], current)
        self.assertEqual(self.client.control_calls, ['pause'])
        self.assertEqual(len(self.client.enqueue_calls), 1)

    def test_next_observes_buffering_without_claiming_a_confirmed_skip(self):
        old = observation(self.stamp)
        self.client.current = old['nowPlaying']
        self.party._refresh()
        fresh = observation(self.stamp + 1000, buffering=True)
        with patch.object(self.client, 'status', return_value=fresh) as status:
            result = self.party.admin('next', {})
        status.assert_called_once_with()
        self.assertEqual(result, {'ok': True, 'action': 'next'})
        self.assertEqual(self.client.control_calls, ['next'])
        self.assertEqual(fresh['nowPlaying']['uid'], old['nowPlaying']['uid'])
        self.assertEqual(self.party.snapshot()['nowPlaying'], fresh['nowPlaying'])
        self.assertEqual(self.party.playback['playbackState'], fresh['playbackState'])
        published = json.loads((self.party.data / 'state.json').read_text())
        self.assertEqual(published['nowPlaying'], fresh['nowPlaying'])

    def test_failed_post_transport_observation_does_not_repeat_transport(self):
        self.party._refresh()
        with patch.object(self.client, 'status', side_effect=SpotifyError('Observation lost')) as status:
            result = self.party.admin('next', {})
        status.assert_called_once_with()
        self.assertEqual(result, {'ok': True, 'action': 'next'})
        self.assertEqual(self.client.control_calls, ['next'])
        published = json.loads((self.party.data / 'state.json').read_text())
        self.assertFalse(published['spotify']['connected'])
        self.assertEqual(published['spotify']['error'], 'Observation lost')
        self.assertIsNone(published['nowPlaying'])
        self.assertEqual(published['queue'], [])

    def test_late_poll_result_or_error_cannot_replace_verified_transport_state(self):
        for error in (None, SpotifyError('Old poll failed')):
            with self.subTest(error=error):
                old = observation(self.stamp)
                old['queue'] = [{'uid': 'old-occurrence', 'uri': TRACK_A, 'source': 'queue'}]
                self.client.current = old['nowPlaying']
                self.client.queue = old['queue']
                self.party._refresh()
                fresh = observation(self.stamp + 1000, paused=True)
                fresh['queue'] = [{'uid': 'new-occurrence', 'uri': TRACK_B, 'source': 'queue'}]
                self.client.control_result = {'ok': True, 'action': 'pause', 'status': fresh}
                last_id = self.party.events()['lastId']
                observed = threading.Event()
                release = threading.Event()

                def delayed_status():
                    observed.set()
                    if not release.wait(timeout=5):
                        raise AssertionError('The test did not release the old observation.')
                    if error is not None:
                        raise error
                    return old

                with patch.object(self.client, 'status', side_effect=delayed_status) as status:
                    with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
                        pending = pool.submit(self.party._refresh)
                        try:
                            self.assertTrue(observed.wait(timeout=5))
                            with self.party.lock:
                                release.set()
                                self.party.admin('pause', {})
                        finally:
                            release.set()
                        pending.result(timeout=5)
                status.assert_called_once_with()
                self.assertEqual(self.party.snapshot()['nowPlaying'], fresh['nowPlaying'])
                self.assertEqual(self.party.snapshot()['queue'],
                                 [{**item, 'status': 'queued'} for item in fresh['queue']])
                queue_events = [event for event in self.party.events(after=last_id)['events']
                                if event['kind'] == 'queue_changed']
                self.assertEqual([event['payload'] for event in queue_events], [{'queue': fresh['queue']}])
                last_id = self.party.events()['lastId']
                with patch.object(self.client, 'status', return_value=fresh):
                    self.party._refresh()
                self.assertEqual(self.party.events(after=last_id)['events'], [])
                self.assertTrue(self.party.spotify['connected'])
                self.assertIsNone(self.party.spotify['error'])
                with self.party.lock:
                    self.party._publish()
                published = json.loads((self.party.data / 'state.json').read_text())
                self.assertEqual(published['nowPlaying'], fresh['nowPlaying'])
                self.assertTrue(published['spotify']['connected'])

    def test_request_id_reuse_during_metadata_fetch_rejects_a_different_uri(self):
        self.client.metadata_barrier = threading.Barrier(2)

        def send(uri):
            try:
                return uri, self.request('shared-request-id', uri), None
            except ValueError as error:
                return uri, None, error

        with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
            results = list(pool.map(send, [TRACK_A, TRACK_B]))
        successes = [item for item in results if item[2] is None]
        failures = [item for item in results if item[2] is not None]
        self.assertEqual(len(successes), 1, results)
        self.assertEqual(len(failures), 1, results)
        requested, response, _ = successes[0]
        self.assertEqual(response['request']['uri'], requested)
        self.assertEqual(self.party.db.execute('SELECT COUNT(*) FROM requests').fetchone()[0], 1)

    def test_retrying_one_request_does_not_enqueue_it_twice(self):
        first = self.request()
        second = self.request()
        self.assertEqual(first['request']['id'], second['request']['id'])
        event = self.party.db.execute("SELECT payload FROM events WHERE kind='request'").fetchone()
        self.assertEqual(json.loads(event['payload'])['id'], first['request']['id'])
        self.party._refresh()
        self.party._dispatch()
        self.party._dispatch()
        self.assertEqual(self.client.enqueue_calls, [(TRACK_A, 'request-a')])

    def test_removed_song_needs_grace_and_two_complete_observations(self):
        self.queued_request()
        self.client.queue = []
        self.party._refresh()
        self.assertEqual(self.row()['status'], 'queued')
        self.stamp += 60000
        self.party._refresh()
        self.assertEqual(self.row()['status'], 'removed')
        self.assertFalse(any(item['uri'] == TRACK_A for item in self.party.snapshot()['queue']))
        response = self.request('request-after-removal')
        self.assertEqual(response['status'], 'pending')
        self.assertEqual(response['request']['id'], 'request-after-removal')

    def test_one_complete_missing_observation_does_not_remove_an_old_request(self):
        self.queued_request()
        self.stamp += 60000
        self.client.queue = []
        self.party._refresh()
        self.assertEqual(self.row()['status'], 'queued')

    def removed_request(self):
        self.queued_request()
        occurrence = self.client.queue[0].copy()
        self.client.queue = []
        self.party._refresh()
        self.stamp += 60000
        self.party._refresh()
        self.assertEqual(self.row()['status'], 'removed')
        return occurrence

    def test_exact_queue_occurrence_restores_a_removed_request_without_resending(self):
        occurrence = self.removed_request()
        self.client.queue = [occurrence]
        self.party._refresh()
        self.assertEqual(self.row()['status'], 'queued')
        queued = next(item for item in self.party.snapshot()['queue'] if item.get('uid') == occurrence['uid'])
        self.assertEqual(queued['id'], 'request-a')
        self.assertEqual(queued['requestedBy'], 'Test guest')
        self.party._refresh()
        self.party._dispatch()
        self.assertEqual(len(self.client.enqueue_calls), 1)
        restored = self.party.db.execute("SELECT payload FROM events WHERE kind='queue_restored'").fetchall()
        self.assertEqual(len(restored), 1)
        self.assertEqual(json.loads(restored[0][0])['uid'], occurrence['uid'])

    def test_removed_request_recovers_when_its_relinked_occurrence_is_now_playing(self):
        occurrence = self.removed_request()
        self.finish_relinked_request(occurrence['uid'])
        self.assertEqual(len(self.client.enqueue_calls), 1)

    def test_removed_request_is_not_restored_by_uri_without_its_exact_uid(self):
        self.removed_request()
        for candidate in ({**track(TRACK_A), 'uid': 'new-occurrence'}, track(TRACK_A)):
            self.client.queue = [candidate]
            self.party._refresh()
            self.assertEqual(self.row()['status'], 'removed')
            self.assertNotEqual(self.party.snapshot()['queue'][0]['id'], 'request-a')
        self.assertEqual(self.party.db.execute("SELECT COUNT(*) FROM events WHERE kind='queue_restored'").fetchone()[0], 0)

    def test_restored_queue_uid_does_not_claim_an_untagged_current_repeat(self):
        occurrence = self.removed_request()
        self.client.queue = [occurrence]
        self.client.current = {**track(TRACK_A), 'playing': True}
        for unused in range(2):
            self.party._refresh()
            self.assertEqual(self.row()['status'], 'queued')
            self.assertNotIn('requestId', self.party.snapshot()['nowPlaying'])
            self.assertEqual(self.party.snapshot()['queue'][0]['id'], 'request-a')

    def test_restored_and_rerequested_occurrences_keep_separate_queue_metadata(self):
        first = self.removed_request()
        self.request('request-repeat')
        self.party._dispatch()
        self.party._refresh()
        second = self.client.queue[0].copy()
        self.assertNotEqual(first['uid'], second['uid'])
        self.client.queue = [first, second]
        self.party._refresh()
        queue = self.party.snapshot()['queue']
        self.assertEqual([(item['uid'], item['id']) for item in queue],
                         [(first['uid'], 'request-a'), (second['uid'], 'request-repeat')])
        self.assertTrue(all(item['requestedBy'] == 'Test guest' for item in queue))
        self.party._dispatch()
        self.assertEqual(len(self.client.enqueue_calls), 2)

    def test_incomplete_queue_observations_do_not_remove_a_request(self):
        self.queued_request()
        self.client.queue = []
        self.client.explicit_queue_complete = False
        self.stamp += 60000
        self.party._refresh()
        self.stamp += 60000
        self.party._refresh()
        self.assertEqual(self.row()['status'], 'queued')

    def test_known_request_uid_falls_back_when_queue_entry_has_no_uid(self):
        self.queued_request()
        self.client.queue = [track(TRACK_A)]
        for _ in range(2):
            self.stamp += 60000
            self.party._refresh()
        self.assertEqual(self.row()['status'], 'queued')

    def test_different_queue_uid_does_not_claim_the_original_request(self):
        self.queued_request()
        self.client.queue = [{**track(TRACK_A), 'uid': 'another-occurrence'}]
        for _ in range(2):
            self.stamp += 60000
            self.party._refresh()
        self.assertEqual(self.row()['status'], 'removed')

    def test_confirmed_pre_dispatch_failure_retries_after_recovery(self):
        self.request()
        self.party._refresh()
        self.client.enqueue_error = SpotifyError('Connection failed before dispatch', dispatched=False)
        self.party._dispatch()
        self.assertEqual(len(self.client.enqueue_calls), 1)
        self.client.enqueue_error = None
        self.stamp += 60000
        self.party._refresh()
        self.party._dispatch()
        self.assertEqual(len(self.client.enqueue_calls), 2)
        self.assertEqual(self.row()['status'], 'queued')

    def test_ambiguous_dispatch_is_not_retried_when_queue_is_empty(self):
        self.request()
        self.party._refresh()
        self.client.enqueue_error = SpotifyError('Reply lost after dispatch', dispatched=True)
        self.party._dispatch()
        self.client.enqueue_error = None
        for _ in range(3):
            self.stamp += 60000
            self.party._refresh()
            self.party._dispatch()
        self.assertEqual(len(self.client.enqueue_calls), 1)
        self.assertEqual(self.row()['status'], 'uncertain')

    def test_ambiguous_dispatch_is_resolved_when_the_song_appears(self):
        self.request()
        self.party._refresh()
        self.client.enqueue_error = SpotifyError('Reply lost after dispatch', dispatched=True)
        self.party._dispatch()
        self.client.enqueue_error = None
        self.client.queue = [track(TRACK_A)]
        self.party._refresh()
        self.party._dispatch()
        self.assertEqual(self.row()['status'], 'queued')
        self.assertEqual(len(self.client.enqueue_calls), 1)

    def finish_relinked_request(self, uid):
        self.client.queue = []
        self.client.current = {**track(TRACK_RELINKED), 'uid': uid, 'playing': True}
        self.party._refresh()
        self.assertEqual(self.row()['status'], 'playing')
        state = self.party.snapshot()
        self.assertFalse(any(item.get('id') == 'request-a' for item in state['queue']))
        self.assertEqual(state['nowPlaying']['uri'], TRACK_RELINKED)
        self.assertEqual(state['nowPlaying']['requestedUri'], TRACK_A)
        self.assertEqual(state['nowPlaying']['requestId'], 'request-a')
        self.assertEqual(state['nowPlaying']['requestedBy'], 'Test guest')
        self.stamp += 60000
        self.party._refresh()
        self.assertEqual(self.row()['status'], 'playing')
        self.client.current = {**track(TRACK_B), 'uid': 'next-track', 'playing': True}
        self.party._refresh()
        self.assertEqual(self.row()['status'], 'played')
        self.assertNotIn('requestedUri', self.party.snapshot()['nowPlaying'])

    def test_enqueue_uid_tracks_relinked_playback_through_completion(self):
        self.queued_request()
        uid = self.client.queue[0]['uid']
        self.assertEqual(json.loads(self.row()['track']).get('uid'), uid)
        self.finish_relinked_request(uid)
        self.assertEqual(len(self.client.enqueue_calls), 1)

    def test_ambiguous_reconciliation_keeps_uid_for_later_relinked_playback(self):
        self.request()
        self.party._refresh()
        self.client.enqueue_error = SpotifyError('Reply lost after dispatch', dispatched=True)
        self.party._dispatch()
        self.assertEqual(self.row()['status'], 'uncertain')
        self.client.enqueue_error = None
        self.client.queue = [{**track(TRACK_A), 'uid': 'observed-ambiguous-queue-item'}]
        self.party._refresh()
        self.assertEqual(self.row()['status'], 'queued')
        self.assertEqual(json.loads(self.row()['track']).get('uid'), 'observed-ambiguous-queue-item')
        self.finish_relinked_request('observed-ambiguous-queue-item')
        self.assertEqual(len(self.client.enqueue_calls), 1)

    def test_concurrent_message_retries_create_one_message_and_one_event(self):
        body = {'requestId': 'one-message-id', 'name': 'Guest', 'text': 'Play something joyful.'}
        with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
            messages = list(pool.map(lambda _: self.party.message(body), range(2)))
        self.assertEqual(messages[0]['message']['id'], messages[1]['message']['id'])
        self.assertEqual(len(self.party.chat()['messages']), 1)
        self.assertEqual(self.party.db.execute("SELECT COUNT(*) FROM events WHERE kind='chat'").fetchone()[0], 1)

    def test_message_id_cannot_change_text_or_impersonate_a_reply(self):
        self.party.message({'requestId': 'one-message-id', 'text': 'Hello DJ'})
        with self.assertRaises(ValueError):
            self.party.message({'requestId': 'one-message-id', 'text': 'A different message'})
        with self.assertRaises(ValueError):
            self.party.message({'requestId': 'one-message-id', 'text': 'Hello DJ'}, role='assistant')

    def test_the_state_publishes_the_bounds_the_service_enforces(self):
        """The stage's desk and the guest page read the bounds on guest input
        from the service's state, and the service enforces these same bounds."""
        bounds = server.GUEST_INPUT
        published = self.party.snapshot()
        self.assertEqual(published['limits'], {'guestInput': bounds})
        self.assertEqual(json.loads((self.party.data / 'state.json').read_text())['limits']['guestInput'], bounds)
        longest = bounds['message']['longest']
        self.party.message({'requestId': 'longest-message', 'text': 'x' * longest})
        with self.assertRaisesRegex(ValueError, f'at most {longest} characters'):
            self.party.message({'requestId': 'too-long-message', 'text': 'x' * (longest + 1)})
        name = self.party.message({'requestId': 'long-name', 'text': 'Hi',
                                   'name': 'n' * (bounds['name']['longest'] + 5)})['message']['name']
        self.assertEqual(len(name), bounds['name']['longest'])
        description = bounds['description']
        for text in ('x' * (description['shortest'] - 1), 'x' * (description['longest'] + 1)):
            with self.assertRaisesRegex(ValueError, f"{description['shortest']} to {description['longest']} characters"):
                self.party.describe_search({'requestId': 'describe-1', 'guestId': 'guest-123', 'text': text})
        self.party.request({'requestId': 'dedicated', 'uri': TRACK_A, 'requestedBy': 'Test guest',
                            'dedication': 'd' * (bounds['dedication']['longest'] + 5)})
        self.assertEqual(len(self.row('dedicated')['dedication']), bounds['dedication']['longest'])

    def test_the_state_names_the_admin_token_file(self):
        """The stage reads the admin token from the file whose path is in the
        service's state file, and that file holds the token written by the
        service."""
        named = Path(self.party.snapshot()['adminTokenFile'])
        self.assertEqual(named, server.admin_token_file(self.party.data))
        self.assertEqual(named.read_text().strip(), self.party.admin_token)

    def test_visual_act_rotates_after_10_minutes_without_restoring_legacy_geometry(self):
        self.assertEqual(server.AUDIO_ACT_MS, 600000)
        self.party.admin('scene', {'audioStyle': 'city', 'mode': 'auto', 'effect': 7})
        started = self.stamp
        self.assertEqual(self.party.scene['effect'], 0)
        self.stamp += server.AUDIO_ACT_MS - 1
        self.party.admin('scene', {'palette': 'ice', 'effect': 6})
        with self.party.lock:
            self.party._advance_show()
        self.assertEqual(self.party.scene['audioStyle'], 'city')
        self.assertEqual(self.party.scene['effect'], 0)
        self.assertEqual(self.party.scene['audioActStartedAt'], started)
        self.stamp += 1
        with self.party.lock:
            self.party._advance_show()
        self.assertEqual(self.party.scene['audioStyle'], 'waterfall')
        self.assertEqual(self.party.scene['palette'], 'ice')
        self.assertEqual(self.party.scene['audioActStartedAt'], self.stamp)
        event = self.party.db.execute("SELECT payload FROM events WHERE kind='audio_act'").fetchone()
        self.assertEqual(json.loads(event[0])['style'], 'waterfall')

    def test_the_audio_acts_switch_off_only_the_effects_around_the_cube(self):
        """scene.effect holds one bit for each effect in
        plugins/scene-effects.json. The city and waterfall styles keep the cube
        clear, so they switch off the cube's effects, and the
        song orbits stay as the DJ set them: across a style change, the
        10-minute turns, a restart and the automatic scene's turns."""
        orbits = 1 << [effect['action'] for effect in server.SCENE_EFFECTS].index('actionSongOrbits')
        self.assertEqual((server.ALL_EFFECTS, server.CUBE_EFFECTS, orbits), (15, 7, 8))
        self.party.admin('scene', {'audioStyle': 'city', 'mode': 'auto', 'effect': server.ALL_EFFECTS})
        self.assertEqual(self.party.scene['effect'], orbits)
        self.party.admin('scene', {'effect': orbits | 6})
        self.assertEqual(self.party.scene['effect'], orbits)
        for style in ('waterfall', 'city'):
            self.stamp += server.AUDIO_ACT_MS
            with self.party.lock:
                self.party._advance_show()
            self.assertEqual((self.party.scene['audioStyle'], self.party.scene['effect']), (style, orbits))
        # A service that starts in a city act with the cube's effects
        # saved switches them off and keeps the orbits.
        self.party.set_setting('scene', {**self.party.scene, 'effect': server.ALL_EFFECTS})
        reopened = server.Party(Path(self.directory.name), client=self.client)
        self.addCleanup(reopened.db.close)
        self.assertEqual(reopened.scene['effect'], orbits)
        # With the ring, the automatic scene turns through every combination of
        # the cube's effects and keeps the orbits.
        self.party.admin('scene', {'audioStyle': 'ring', 'mode': 'auto', 'effect': orbits, 'holdSeconds': 0})
        turns = set()
        for _ in range(8):
            self.stamp += 75001
            with self.party.lock:
                self.party._advance_show()
            self.assertEqual(self.party.scene['effect'] & ~server.CUBE_EFFECTS, orbits)
            turns.add(self.party.scene['effect'] & server.CUBE_EFFECTS)
        self.assertEqual(turns, set(range(server.CUBE_EFFECTS + 1)))
        # Only the orbits: the style stays the ring until the DJ changes it.
        self.party.admin('scene', {'effect': orbits})
        self.assertEqual((self.party.scene['audioStyle'], self.party.scene['effect']), ('ring', orbits))

    def test_an_effect_outside_the_known_bits_leaves_the_scene_intact(self):
        self.party.admin('scene', {'effect': 5})
        before = self.party.scene.copy()
        for invalid in (server.ALL_EFFECTS + 1, -1, 2.0, '3', True, None):
            with self.subTest(effect=invalid):
                with self.assertRaisesRegex(ValueError, f'effect is a whole number from 0 to {server.ALL_EFFECTS}'):
                    self.party.admin('scene', {'effect': invalid, 'palette': 'ice'})
                self.assertEqual(self.party.scene, before)

    def test_visual_act_schedule_survives_restart_and_changes_only_once_when_overdue(self):
        self.party.admin('scene', {'audioStyle': 'waterfall'})
        started = self.stamp
        self.stamp += 3 * server.AUDIO_ACT_MS
        reopened = server.Party(Path(self.directory.name), client=self.client)
        self.addCleanup(reopened.db.close)
        self.assertEqual(reopened.scene['audioActStartedAt'], started)
        with reopened.lock:
            reopened._advance_show()
            reopened._advance_show()
        self.assertEqual(reopened.scene['audioStyle'], 'city')
        self.assertEqual(reopened.scene['audioActStartedAt'], self.stamp)
        self.assertEqual(reopened.db.execute("SELECT COUNT(*) FROM events WHERE kind='audio_act'").fetchone()[0], 1)

    def book_fixture(self):
        directory = self.party.data / 'book'
        directory.mkdir()
        filename = 'fixture-photo.jpg'
        # The server only checks that the image file exists, and these tests do
        # not decode or render images.
        (directory / filename).write_bytes(b'fixture-image')
        (directory / 'cards.json').write_text(json.dumps([
            {'path': filename, 'kind': 'photo', 'caption': 'Fixture photo'}]))
        return filename

    def test_book_enabled_defaults_true_and_disable_clears_and_persists(self):
        filename = self.book_fixture()
        self.assertTrue(self.party.snapshot()['bookEnabled'])
        self.assertTrue(self.party.admin('configure', {})['bookEnabled'])
        self.party.admin('book', {'filename': filename})
        self.assertIsNotNone(self.party.snapshot()['bookMoment'])
        result = self.party.admin('configure', {'bookEnabled': False})
        self.assertFalse(result['bookEnabled'])
        self.assertFalse(self.party.setting('bookEnabled'))
        self.assertFalse(self.party.snapshot()['bookEnabled'])
        self.assertIsNone(self.party.book_moment)
        published = json.loads((self.party.data / 'state.json').read_text())
        self.assertFalse(published['bookEnabled'])
        self.assertIsNone(published['bookMoment'])
        reopened = server.Party(self.party.data, client=self.client)
        self.addCleanup(reopened.db.close)
        self.assertFalse(reopened.snapshot()['bookEnabled'])
        self.assertFalse(reopened.admin('configure', {})['bookEnabled'])
        self.assertIsNone(reopened.snapshot()['bookMoment'])

    def test_auto_jokes_defaults_true_and_switches_and_persists(self):
        # The service's autoJokes setting turns the stage's own jokes after a
        # quiet spell on and off (/vic uključeno, /vic isključeno).
        self.assertTrue(self.party.snapshot()['autoJokes'])
        self.assertTrue(self.party.admin('configure', {})['autoJokes'])
        result = self.party.admin('configure', {'autoJokes': False})
        self.assertFalse(result['autoJokes'])
        self.assertFalse(self.party.setting('autoJokes'))
        self.assertFalse(json.loads((self.party.data / 'state.json').read_text())['autoJokes'])
        with self.assertRaises(ValueError):
            self.party.admin('configure', {'autoJokes': 'no'})
        reopened = server.Party(self.party.data, client=self.client)
        self.addCleanup(reopened.db.close)
        self.assertFalse(reopened.snapshot()['autoJokes'])

    def test_book_without_filename_shows_another_card(self):
        filename = self.book_fixture()
        directory = self.party.data / 'book'
        (directory / 'second-photo.jpg').write_bytes(b'fixture-image')
        (directory / 'cards.json').write_text(json.dumps([
            {'path': filename, 'kind': 'photo', 'caption': 'Fixture photo'},
            {'path': 'second-photo.jpg', 'kind': 'photo', 'caption': 'Second photo'}]))
        first = Path(self.party.admin('book', {})['bookMoment']['imagePath']).name
        for _ in range(6):
            following = Path(self.party.admin('book', {})['bookMoment']['imagePath']).name
            self.assertNotEqual(following, first, 'a random photo repeated the one on screen')
            first = following

    def test_book_steps_through_the_cards_in_their_order(self):
        filename = self.book_fixture()
        directory = self.party.data / 'book'
        for name in ('second-photo.jpg', 'third-photo.jpg'):
            (directory / name).write_bytes(b'fixture-image')
        (directory / 'cards.json').write_text(json.dumps([
            {'path': filename, 'kind': 'photo', 'caption': 'Fixture photo'},
            {'path': 'second-photo.jpg', 'kind': 'photo', 'caption': 'Second photo'},
            {'path': 'third-photo.jpg', 'kind': 'photo', 'caption': 'Third photo'}]))
        shown = lambda body: Path(self.party.admin('book', body)['bookMoment']['imagePath']).name
        self.assertEqual(shown({'step': 'next'}), filename, 'next starts at the first card')
        self.assertEqual(shown({'step': 'next'}), 'second-photo.jpg')
        self.assertEqual(shown({'step': 'previous'}), filename)
        self.assertEqual(shown({'step': 'previous'}), 'third-photo.jpg', 'previous wraps to the last card')
        # After the moment has expired, the next card follows the last one shown.
        self.party.book_moment = None
        self.assertEqual(shown({'step': 'next'}), filename)
        with self.assertRaises(ValueError):
            self.party.admin('book', {'step': 'sideways'})

    def test_disabled_book_blocks_automatic_and_manual_display_until_reenabled(self):
        filename = self.book_fixture()
        self.party.admin('configure', {'bookEnabled': False})
        self.stamp += 106000
        with patch.object(self.party, '_book_cards', wraps=self.party._book_cards) as cards:
            with self.party.lock:
                self.party._advance_show()
            cards.assert_not_called()
        self.assertIsNone(self.party.book_moment)
        with self.assertRaisesRegex(ValueError, 'disabled'):
            self.party.admin('book', {'filename': filename})
        self.assertIsNone(self.party.book_moment)
        self.assertFalse(self.party._show_book({'path': filename}))
        self.assertIsNone(self.party.book_moment)
        self.assertTrue(self.party.admin('configure', {'bookEnabled': True})['bookEnabled'])
        self.assertTrue(self.party.setting('bookEnabled'))
        manual = self.party.admin('book', {'filename': filename})
        self.assertEqual(Path(manual['bookMoment']['imagePath']).name, filename)
        self.stamp += 106000
        with self.party.lock:
            self.party._advance_show()
        self.assertEqual(self.party.book_moment['createdAt'], self.stamp)
        self.assertEqual(Path(self.party.book_moment['imagePath']).name, filename)

    def test_invalid_book_enabled_leaves_book_and_other_configuration_unchanged(self):
        filename = self.book_fixture()
        self.party.admin('book', {'filename': filename})

        def unchanged_state():
            return (self.party.setting('bookEnabled'), self.party.snapshot()['bookEnabled'],
                    copy.deepcopy(self.party.book_moment), self.party.setting('speechEnabled'),
                    self.party.request_url, self.party.setting('requestUrl'), self.party.revision,
                    (self.party.data / 'state.json').read_bytes())

        before = unchanged_state()
        with patch.object(self.party, '_write_qr') as write_qr:
            for invalid in (None, 0, 1, 'false', 'true', [], {}):
                with self.subTest(value=invalid):
                    with self.assertRaisesRegex(ValueError, 'bookEnabled'):
                        self.party.admin('configure', {'bookEnabled': invalid, 'speechEnabled': False,
                                                      'requestUrl': 'https://fixture.invalid/changed'})
                    self.assertEqual(unchanged_state(), before)
            write_qr.assert_not_called()

    def test_ring_retains_geometry_controls_and_invalid_style_leaves_scene_intact(self):
        self.party.admin('scene', {'audioStyle': 'ring', 'effect': 6, 'mode': 'laser', 'palette': 'ice'})
        before = self.party.scene.copy()
        with self.assertRaises(ValueError):
            self.party.admin('scene', {'audioStyle': 'unknown', 'palette': 'orange'})
        self.assertEqual(self.party.scene, before)
        self.stamp += 2 * server.AUDIO_ACT_MS
        with self.party.lock:
            self.party._advance_show()
        self.assertEqual(self.party.scene['audioStyle'], 'ring')
        self.assertEqual(self.party.scene['effect'], 6)

    def test_the_robots_size_is_kept_as_asked_and_a_number_that_is_no_size_leaves_the_scene_intact(self):
        # The stage holds the range of the size, so the service does not bound
        # it.
        for asked in (.4, 1, 3.2, 4):
            self.party.admin('scene', {'graphicsScale': asked})
            self.assertEqual(self.party.scene['graphicsScale'], asked)
        before = self.party.scene.copy()
        for invalid in (0, -1, float('nan'), float('inf')):
            with self.subTest(value=invalid):
                with self.assertRaisesRegex(ValueError, 'graphicsScale'):
                    self.party.admin('scene', {'graphicsScale': invalid, 'palette': 'ice'})
                self.assertEqual(self.party.scene, before)

    def test_karaoke_sheet_persists_and_follows_the_selected_spotify_occurrence(self):
        self.client.current = {**track(TRACK_A), 'uid': 'karaoke-occurrence',
                               'playing': True, 'progressMs': 1500, 'observedAt': self.stamp}
        self.party._refresh()
        self.party.admin('karaoke', karaoke_sheet())
        self.assertEqual(self.party.snapshot()['karaoke']['trackUid'], 'karaoke-occurrence')
        self.stamp += 250
        self.assertEqual(self.party.snapshot()['karaoke']['positionMs'], 1750)
        reopened = server.Party(Path(self.directory.name), client=self.client)
        self.addCleanup(reopened.db.close)
        reopened._refresh()
        self.assertEqual(reopened.snapshot()['karaoke']['positionMs'], 1750)
        self.client.current = {**self.client.current, 'uri': TRACK_B, 'uid': 'following-track'}
        reopened._refresh()
        self.assertEqual(reopened.snapshot()['karaoke']['status'], 'waiting')
        reopened.admin('karaoke', {'command': 'stop'})
        self.assertIsNone(reopened.snapshot()['karaoke'])
        self.assertIsNone(reopened.setting('karaoke'))

    def test_invalid_karaoke_replacement_preserves_the_persisted_sheet(self):
        self.party.admin('karaoke', karaoke_sheet())
        before = self.party.setting('karaoke')
        bad = karaoke_sheet()
        bad['lines'][0]['syllables'][0]['endMs'] = 0
        with self.assertRaises(ValueError):
            self.party.admin('karaoke', bad)
        self.assertEqual(self.party.setting('karaoke'), before)
        self.assertEqual(self.party.karaoke.saved(), before)

    def test_disconnected_controller_stops_presenting_an_old_track_as_current(self):
        self.party._refresh()
        self.assertIsNotNone(self.party.snapshot()['nowPlaying'])
        with patch.object(self.client, 'status', side_effect=SpotifyError('Browser closed')):
            self.party._refresh()
        state = self.party.snapshot()
        self.assertFalse(state['spotify']['connected'])
        self.assertIsNone(state['nowPlaying'])
        self.assertEqual(state['queue'], [])
        self.client.current = {**track(TRACK_A), 'playing': True}
        self.party._refresh()
        self.assertEqual(self.party.snapshot()['nowPlaying']['uri'], TRACK_A)

    def events(self, kind):
        return [json.loads(row['payload']) for row in self.party.db.execute(
            'SELECT payload FROM events WHERE kind=? ORDER BY id', (kind,))]

    def pending_request_that_cannot_be_sent(self, dedication='Za Juraja.'):
        """Create a request while the service observes Spotify, and keep it
        pending: the client refuses the addition before sending it."""
        self.client.current = {**track(TRACK_B), 'uid': 'before-request', 'playing': True}
        self.party._refresh()
        self.stamp += 1000
        self.party.request({'requestId': 'request-a', 'uri': TRACK_A, 'requestedBy': 'Test guest',
                            'dedication': dedication})
        self.client.enqueue_error = SpotifyError('No targeted queue-addition connection.', dispatched=False)
        self.party._dispatch()
        self.assertEqual(self.row()['status'], 'pending')
        self.client.enqueue_error = None
        self.stamp += 6000

    def test_a_pending_request_takes_an_occurrence_added_another_way_and_is_not_sent(self):
        self.pending_request_that_cannot_be_sent()
        calls = len(self.client.enqueue_calls)
        # The DJ adds the song through the app itself (DJ.md).
        self.client.queue = [{**track(TRACK_A), 'uid': 'q0'}]
        self.party._refresh()
        self.assertEqual(self.row()['status'], 'queued')
        self.assertEqual(json.loads(self.row()['track'])['uid'], 'q0')
        self.assertEqual(self.events('request_matched'),
                         [{'id': 'request-a', 'uri': TRACK_A, 'uid': 'q0', 'place': 'queue'}])
        self.assertEqual([event['id'] for event in self.events('queued')], ['request-a'])
        self.assertIn('Za Juraja.', self.party.caption_queue[-1]['text'])
        self.party._dispatch()
        self.stamp += 6000
        self.party._dispatch()
        self.assertEqual(len(self.client.enqueue_calls), calls)
        queued = next(item for item in self.party.snapshot()['queue'] if item.get('uid') == 'q0')
        self.assertEqual((queued['id'], queued['requestedBy'], queued['dedication']), ('request-a', 'Test guest', 'Za Juraja.'))
        # It then plays and ends as the request's own occurrence.
        self.client.queue = []
        self.client.current = {**track(TRACK_A), 'uid': 'q0', 'playing': True}
        self.party._refresh()
        self.assertEqual(self.row()['status'], 'playing')
        now_playing = self.party.snapshot()['nowPlaying']
        self.assertEqual((now_playing['requestId'], now_playing['requestedBy'], now_playing['dedication']),
                         ('request-a', 'Test guest', 'Za Juraja.'))
        self.client.current = {**track(TRACK_B), 'uid': 'after', 'playing': True}
        self.party._refresh()
        self.assertEqual(self.row()['status'], 'played')
        self.assertEqual(len(self.client.enqueue_calls), calls)
        self.assertEqual(len(self.events('request_matched')), 1)

    def test_a_pending_request_takes_its_recording_when_it_starts_playing_another_way(self):
        self.pending_request_that_cannot_be_sent()
        self.client.current = {**track(TRACK_A), 'uid': 'q0', 'playing': True}
        self.party._refresh()
        self.assertEqual(self.row()['status'], 'playing')
        self.assertEqual(self.events('request_matched')[0]['place'], 'current')
        self.assertEqual(self.party.snapshot()['nowPlaying']['requestId'], 'request-a')
        calls = len(self.client.enqueue_calls)
        self.party._dispatch()
        self.assertEqual(len(self.client.enqueue_calls), calls)

    def test_occurrences_seen_when_the_request_was_created_do_not_count(self):
        # The recording plays and is queued before the guest asks for it.
        self.client.current = {**track(TRACK_A), 'uid': 'playing-before', 'playing': True}
        self.client.queue = [{**track(TRACK_A), 'uid': 'queued-before'}]
        self.party._refresh()
        self.stamp += 1000
        self.request()
        self.stamp += 1000
        self.party._refresh()
        self.party._dispatch()
        self.assertEqual(self.client.enqueue_calls, [(TRACK_A, 'request-a')])
        self.assertEqual(self.events('request_matched'), [])
        self.assertNotIn(json.loads(self.row()['track'])['uid'], ('playing-before', 'queued-before'))

    def test_a_request_created_before_the_first_observation_takes_that_observation_as_its_baseline(self):
        self.client.queue = [{**track(TRACK_A), 'uid': 'queued-before'}]
        self.request()
        self.assertEqual(json.loads(self.row()['request_baseline']), {'observed': False})
        self.party._refresh()
        self.assertEqual(json.loads(self.row()['request_baseline']),
                         {'observed': True, 'occurrences': [['queued-before', TRACK_A]]})
        self.party._dispatch()
        self.assertEqual(self.client.enqueue_calls, [(TRACK_A, 'request-a')])

    def test_a_request_from_before_baselines_ends_as_played_when_its_recording_has_played(self):
        # This is the night's request ea8800e1: created before the service kept
        # baselines, added through the app, played and gone before the service
        # with this code observes again.
        self.client.current = {**track(TRACK_B), 'uid': 'before-request', 'playing': True}
        self.party._refresh()
        self.stamp += 1000
        self.party.request({'requestId': 'request-a', 'uri': TRACK_A, 'requestedBy': 'Gost',
                            'dedication': 'za Juraja od Lobela'})
        self.party.db.execute("UPDATE requests SET request_baseline=NULL WHERE id='request-a'")
        with self.party.lock:
            self.stamp += 1000
            self.party._event('track', {**track(TRACK_A), 'uid': 'q0', 'playing': True})
            self.stamp += 1000
            self.party._event('track', {**track(TRACK_B), 'uid': 'after', 'playing': True})
            self.party.last_track = 'after'
        self.client.current = {**track(TRACK_B), 'uid': 'after', 'playing': True}
        self.stamp += 1000
        self.party._refresh()
        self.assertEqual(self.row()['status'], 'played')
        self.assertEqual(json.loads(self.row()['track'])['uid'], 'q0')
        self.assertEqual(self.events('request_matched'),
                         [{'id': 'request-a', 'uri': TRACK_A, 'uid': 'q0', 'place': 'history'}])
        self.party._dispatch()
        self.assertEqual(self.client.enqueue_calls, [])
        self.assertEqual(self.events('queued'), [])
        self.assertEqual(self.events('dedication_due'), [])

    def test_dispatch_checks_the_last_observation_before_sending_a_pending_request(self):
        self.pending_request_that_cannot_be_sent()
        calls = len(self.client.enqueue_calls)
        # A poll was skipped for a control command, and the command's own
        # observation already showed the addition.
        self.party.playback = {**self.party.playback, 'queue': [{**track(TRACK_A), 'uid': 'q0', 'source': 'queue'}]}
        self.party._dispatch()
        self.assertEqual(len(self.client.enqueue_calls), calls)
        self.assertEqual(self.row()['status'], 'queued')

    def queued_dedication(self, dedication='Za plesače.'):
        self.party._refresh()
        self.stamp += 1000
        self.party.request({'requestId': 'request-a', 'uri': TRACK_A, 'requestedBy': 'Test guest',
                            'dedication': dedication})
        self.party._dispatch()
        self.assertEqual(self.row()['status'], 'queued')
        return self.client.queue[0]['uid']

    def play(self, uid, uri=TRACK_A):
        self.client.queue = [item for item in self.client.queue if item.get('uid') != uid]
        self.client.current = {**track(uri), 'uid': uid, 'playing': True}
        self.stamp += 1000
        self.party._refresh()

    def test_an_undelivered_dedication_is_reminded_once_when_next_and_once_when_playing(self):
        uid = self.queued_dedication()
        self.party._refresh()
        self.party._refresh()
        due = self.events('dedication_due')
        self.assertEqual(due, [{'requestId': 'request-a', 'uid': uid, 'when': 'next', 'title': track(TRACK_A)['title'],
                                'artist': 'Test artist', 'requestedBy': 'Test guest', 'dedication': 'Za plesače.'}])
        self.play(uid)
        self.party._refresh()
        self.assertEqual([event['when'] for event in self.events('dedication_due')], ['next', 'playing'])
        self.assertEqual(json.loads(self.row()['dedication_log'])['reminded'], {uid: ['next', 'playing']})

    def test_a_dedication_cued_or_spoken_for_the_request_is_not_reminded(self):
        uid = self.queued_dedication()
        self.party.admin('cue', {'text': 'Test guest: Za plesače.', 'dedicationFor': 'request-a'})
        self.party._refresh()
        self.play(uid)
        self.assertEqual(self.events('dedication_due'), [])
        self.assertEqual(json.loads(self.row()['dedication_log'])['delivered']['via'], 'cue')

    def test_a_dj_speak_for_the_request_counts_when_it_is_shown_or_spoken(self):
        uid = self.queued_dedication()
        self.party._refresh()
        self.assertEqual([event['when'] for event in self.events('dedication_due')], ['next'])
        # Without speech the service shows the speak's text as a caption, and
        # that delivers the dedication.
        self.party.admin('speak', {'requestId': 'spoken-dedication-001', 'text': 'Za plesače.',
                                   'dedicationFor': 'request-a'})
        self.assertEqual(json.loads(self.row()['dedication_log'])['delivered']['via'], 'cue')
        self.play(uid)
        self.assertEqual([event['when'] for event in self.events('dedication_due')], ['next'])
        # A silent speak without speech delivers nothing.
        self.party.db.execute('UPDATE requests SET dedication_log=NULL')
        self.party.admin('speak', {'requestId': 'spoken-dedication-002', 'text': 'Za plesače.', 'caption': False,
                                   'dedicationFor': 'request-a'})
        self.assertIsNone(self.row()['dedication_log'])
        with self.assertRaises(ValueError):
            self.party.admin('cue', {'text': 'Nepoznato.', 'dedicationFor': 'unknown-request'})

    def test_a_request_without_a_dedication_gets_no_reminder(self):
        uid = self.queued_dedication(dedication='')
        self.party._refresh()
        self.play(uid)
        self.party._refresh()
        self.assertEqual(self.events('dedication_due'), [])

    def test_the_state_says_which_connection_observes_and_writes_and_why(self):
        status = self.client.status
        reason = "The desktop client's player core sends each command to the active Connect device."
        with patch.object(self.client, 'status', side_effect=lambda: {
                **status(), 'playbackState': {'source': 'player-api', 'device': {'id': 'phone'}},
                'control': {'writes': 'desktop', 'reason': reason}}):
            self.party._refresh()
        self.assertEqual(self.party.snapshot()['spotify']['control'],
                         {'connection': 'fixture', 'observations': 'player-api', 'writes': 'desktop', 'reason': reason})

    def test_native_sized_messages_are_preserved_and_oversize_is_rejected(self):
        words = 'A' * 1499 + '!'
        result = self.party.message({'requestId': 'full-native-message', 'text': words})
        self.assertEqual(result['message']['text'], words)
        with self.assertRaises(ValueError):
            self.party.message({'requestId': 'too-long', 'text': words + 'x'})
        self.assertEqual(len(self.party.chat()['messages']), 1)

    def guest_messages(self, count):
        return [self.party.message({'requestId': f'guest-processing-{index}',
                'text': f'Guest request {index}'})['message']['id'] for index in range(count)]

    def test_active_work_capacity_rejects_overflow_until_leases_expire(self):
        identifiers = self.guest_messages(server.WORK_LIMIT + 1)
        self.party.admin('work', {'messageIds': identifiers[:-1], 'state': 'active', 'summary': 'Fixture work.',
                                  'leaseSeconds': 60})
        last_seen = self.party.last_seen
        self.stamp += 1000
        with self.assertRaises(ValueError):
            self.party.admin('work', {'messageIds': [identifiers[-1]], 'state': 'active', 'summary': 'One more.',
                                      'readThrough': identifiers[-1]})
        self.assertIsNone(self.party._message_work(identifiers[-1]))
        self.assertEqual(self.party.last_seen, last_seen)
        self.assertTrue(all(m['status'] == 'delivered' for m in self.party.chat()['messages']))
        self.stamp += 60 * 1000
        result = self.party.admin('work', {'messageIds': [identifiers[-1]], 'state': 'active', 'summary': 'One more.'})
        self.assertEqual(result['dj']['messageWork'][str(identifiers[-1])]['effectiveState'], 'active')

    def test_queue_move_cli_preserves_dispatch_uncertainty_from_http(self):
        class QuietHandler(server.Handler):
            def log_message(self, *args):
                pass
        http = server.ThreadingHTTPServer(('127.0.0.1', 0), QuietHandler)
        http.party = self.party
        http.daemon_threads = True
        worker = threading.Thread(target=lambda: http.serve_forever(poll_interval=.05), daemon=True)
        worker.start()
        body = {'uid': 'second', 'beforeUid': 'first', 'expectedQueuedUids': ['first', 'second']}
        try:
            for dispatched in (False, True):
                with self.subTest(dispatched=dispatched):
                    self.client.move_error = SpotifyError('Move not confirmed', dispatched=dispatched)
                    command = subprocess.run([sys.executable, str(server.ROOT / 'djctl.py'), 'move',
                        '--json', json.dumps(body), '--url', f'http://127.0.0.1:{http.server_port}',
                        '--data', str(self.party.data)], capture_output=True, text=True, timeout=10)
                    self.assertEqual(command.returncode, 1)
                    self.assertEqual(command.stderr, '')
                    self.assertEqual(json.loads(command.stdout),
                                     {'error': 'Move not confirmed', 'dispatched': dispatched})
            self.assertEqual(len(self.client.move_calls), 2)
            self.assertEqual(self.client.control_calls, [])
            self.assertEqual(self.client.enqueue_calls, [])
        finally:
            http.shutdown()
            http.server_close()
            worker.join(timeout=2)


class DjctlTests(unittest.TestCase):
    def test_djctl_sends_every_command_action_of_the_service(self):
        self.assertEqual(set(server.COMMAND_ACTIONS) - set(djctl.ACTIONS), set())


class CaptionSecondsTests(unittest.TestCase):
    """Every caption shows by one rule, and plugins/scene-defaults.json holds
    that rule for the service and the stage modules alike."""

    def test_the_service_reads_the_file_the_stage_modules_embed(self):
        booth = Path(server.__file__).resolve().parent.parent
        self.assertEqual(server.SCENE_DEFAULTS, json.loads((booth / 'plugins/scene-defaults.json').read_text(encoding='utf-8')))
        self.assertIn('booth_embed_json(scene-defaults.json', (booth / 'CMakeLists.txt').read_text(encoding='utf-8'))

    def test_the_service_reads_the_effects_the_stage_modules_embed(self):
        booth = Path(server.__file__).resolve().parent.parent
        self.assertEqual(server.SCENE_EFFECTS, json.loads((booth / 'plugins/scene-effects.json').read_text(encoding='utf-8'))['effects'])
        self.assertIn('booth_embed_json(scene-effects.json', (booth / 'CMakeLists.txt').read_text(encoding='utf-8'))

    def test_a_caption_shows_long_enough_to_read_and_at_least_what_its_sender_asked(self):
        rule = server.SCENE_DEFAULTS['caption']
        self.assertEqual(server.caption_seconds('Bok'), rule['shortestSeconds'])
        sixty = 'x' * 60
        self.assertAlmostEqual(server.caption_seconds(sixty), max(rule['shortestSeconds'], 60 / rule['charactersPerSecond'] + rule['leadSeconds']))
        self.assertEqual(server.caption_seconds('x' * 2000), rule['longestSeconds'])
        self.assertEqual(server.caption_seconds('Bok', 30), 30)
        self.assertEqual(server.caption_seconds('Bok', 1000), server.CAPTION_LONGEST_ASKED_SECONDS)
        # A sender asking for less than the reading time gets the reading time.
        self.assertEqual(server.caption_seconds('x' * 2000, 1), rule['longestSeconds'])


if __name__ == '__main__':
    unittest.main()
