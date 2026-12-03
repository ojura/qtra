"""This module reads bounded lyrics through the Spotify client already
attached by the service.

A read identifies its target in one of two forms. An occurrence,
{uid, uri, deviceId}, is the song playing on that device: the read checks
before and after that the song still plays there, and its answer is for that
occurrence. A recording, {uri}, is a track identified by its URI and read
before it plays (the songs that can start next); its answer does not refer
to any occurrence. `attach` is the only function that turns a recording's
answer into an occurrence's answer: it requires the occurrence's URI to be
the recording's, and the caller must have checked that the occurrence is the
one playing."""
from __future__ import annotations

import copy
import json
import math
from pathlib import Path
import re
import threading
import time
from urllib.parse import urlsplit
import uuid


READ_TIMEOUT = 8.0
POLL_INTERVAL = .12
LOCK_INTERVAL = .05
STEP_TIMEOUT = 1.0
TRACK = re.compile(r'^spotify:track:[A-Za-z0-9]{22}$')
MAX_LINES = 1000
MAX_TEXT = 100000
# The page script is read once per generation, as spotify_native.BRIDGE is, so
# a change to spotify_lyrics.js reaches the running service through a reload.
LYRICS_SCRIPT = Path(__file__).with_name('spotify_lyrics.js').read_text(encoding='utf-8').strip().rstrip(';')


class LyricsReadError(RuntimeError):
    def __init__(self, message, *, status=503, code='lyrics_read_failed'):
        super().__init__(message)
        self.status, self.code = status, code


def _target(value):
    if (not isinstance(value, dict) or set(value) != {'uid', 'uri', 'deviceId'}
            or not all(isinstance(value.get(key), str) and value[key].strip()
                       and len(value[key]) <= 512 for key in ('uid', 'deviceId'))
            or not isinstance(value.get('uri'), str) or not TRACK.fullmatch(value['uri'])):
        raise LyricsReadError('Lyrics require an exact current recording and device.')
    return value.copy()


def _recording(value):
    if not isinstance(value, dict) or set(value) != {'uri'} or not isinstance(value.get('uri'), str) or not TRACK.fullmatch(value['uri']):
        raise LyricsReadError('Lyrics read ahead require an exact recording URI.')
    return value.copy()


def _either(value):
    """Check an occurrence or a recording target and return a copy of it."""
    return _recording(value) if isinstance(value, dict) and set(value) == {'uri'} else _target(value)


# A read gives these reasons from the service's own checks, without an answer
# from the provider, so they do not tell whether a recording has lines.
# Party.read_lyrics_ahead treats such an answer as a failed read and does not
# keep it.
LOCAL_REASONS = frozenset({'missing_artwork', 'missing_metadata', 'provider_unavailable'})


def attach(result, target):
    """Return the lines read ahead for a recording as the answer for an
    occurrence of that recording. The occurrence's URI must be the
    recording's, and the caller must check that the occurrence is the one
    playing (Party._lyrics_recording)."""
    occurrence = _target(target)
    recording = _recording(result.get('target') if isinstance(result, dict) else None)
    if recording['uri'] != occurrence['uri']:
        raise LyricsReadError('The lines read ahead are for another recording.', status=409, code='stale_target')
    bound = copy.deepcopy(result)
    bound['target'] = occurrence
    return validate_result(bound, occurrence)


def _unavailable(target, reason):
    return {'target': target.copy(), 'availability': 'unavailable', 'timing': 'none',
            'provider': None, 'lines': [], 'reason': reason}


def validate_result(value, target):
    """Check an answer against the public cue schema and return a copy that
    holds only the schema's fields, so raw provider data and errors are not
    published."""
    target = _either(target)
    invalid = LyricsReadError('The lyrics source returned an invalid response.')
    if not isinstance(value, dict) or value.get('target') != target:
        raise invalid
    availability, timing = value.get('availability'), value.get('timing')
    if availability not in ('ready', 'unavailable', 'instrumental') or timing not in ('line', 'none'):
        raise invalid
    provider = value.get('provider')
    if provider is not None:
        if not isinstance(provider, dict) or set(provider) != {'name', 'attribution', 'sourceUrl'}:
            raise invalid
        if not all(isinstance(provider[key], str) and provider[key].strip()
                   and len(provider[key]) <= 200 for key in ('name', 'attribution')):
            raise invalid
        source = provider['sourceUrl']
        if source is not None:
            if not isinstance(source, str) or len(source) > 2048 or any(c.isspace() or ord(c) < 32 for c in source):
                raise invalid
            try:
                parsed = urlsplit(source)
                if parsed.scheme != 'https' or not parsed.hostname or parsed.username is not None or parsed.password is not None:
                    raise invalid
                parsed.port
            except ValueError:
                raise invalid from None
        provider = provider.copy()
    raw_lines = value.get('lines')
    if not isinstance(raw_lines, list) or len(raw_lines) > MAX_LINES:
        raise invalid
    lines, previous, characters = [], -1, 0
    for line in raw_lines:
        if not isinstance(line, dict) or set(line) != {'text', 'startMs'}:
            raise invalid
        text, start = line['text'], line['startMs']
        if (not isinstance(text, str) or len(text) > 2000
                or any(ord(c) < 32 and c not in '\n\t' for c in text)):
            raise invalid
        characters += len(text)
        if characters > MAX_TEXT:
            raise invalid
        if timing == 'line':
            if (type(start) not in (int, float) or not math.isfinite(start)
                    or start < previous or start < 0 or start > 86400000):
                raise invalid
            previous = start
        elif start is not None:
            raise invalid
        lines.append({'text': text, 'startMs': start})
    if availability == 'ready':
        if provider is None or not any(line['text'].strip() for line in lines):
            raise invalid
    elif lines or timing != 'none':
        raise invalid
    result = {'target': target, 'availability': availability, 'timing': timing,
              'provider': provider, 'lines': lines}
    if 'reason' in value:
        reason = value['reason']
        if not isinstance(reason, str) or not re.fullmatch(r'[a-z][a-z0-9_]{0,79}', reason):
            raise invalid
        result['reason'] = reason
    return result


class LyricsReader:
    """Read lyrics through the Spotify client in short evaluations, and release
    the client's shared lock between polls."""
    def __init__(self, client):
        self.client = client

    @staticmethod
    def _remaining(deadline):
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise LyricsReadError('The lyrics read timed out.')
        return remaining

    def _step(self, expression, deadline, connection=None):
        client = self.client
        while not client.lock.acquire(timeout=min(LOCK_INTERVAL, self._remaining(deadline))):
            pass
        try:
            self._remaining(deadline)
            if not (client.ws or client.session):
                raise LyricsReadError('The existing Spotify connection is unavailable.')
            current = client._connection_key()
            if connection is not None and current != connection:
                raise LyricsReadError('The Spotify connection changed during the lyrics read.')
            result = client._evaluate_connected(expression, timeout=min(STEP_TIMEOUT, self._remaining(deadline)))
            self._remaining(deadline)
            if client._connection_key() != current:
                raise LyricsReadError('The Spotify connection changed during the lyrics read.')
            return result, current
        except LyricsReadError:
            raise
        except Exception:
            # An exception from CDP or the provider may contain source data, so
            # the error raised here does not include it.
            raise LyricsReadError('The existing Spotify connection could not read lyrics.') from None
        finally:
            client.lock.release()

    def _abandon(self, identifier, connection):
        client = self.client
        if connection is None or not client.lock.acquire(blocking=False):
            return
        try:
            if connection == client._connection_key() and (client.ws or client.session):
                client._evaluate_connected(
                    f'window.__laricsLyrics?.cancel?.({json.dumps(identifier)})', timeout=.2)
        except Exception:
            pass
        finally:
            client.lock.release()

    def read_recording(self, uri, recording):
        """Read the lines of the recording `uri` before it plays; `recording` is
        its queued item, with its cover and duration."""
        target = _recording({'uri': uri})
        if not isinstance(recording, dict) or recording.get('uri') != target['uri']:
            raise LyricsReadError('The queued recording is not the requested one.', status=409, code='stale_target')
        return self._read(target, recording)

    def read(self, target, recording):
        target = _target(target)
        if not isinstance(recording, dict) or recording.get('uri') != target['uri'] or recording.get('uid') != target['uid']:
            raise LyricsReadError('The current recording changed before the lyrics read.',
                                  status=409, code='stale_target')
        return self._read(target, recording)

    def _read(self, target, recording):
        art = recording.get('artUrl')
        if (not isinstance(art, str) or not art.startswith('https://') or len(art) > 2048
                or any(ord(c) < 32 for c in art)):
            return _unavailable(target, 'missing_artwork')
        duration = recording.get('durationMs')
        if type(duration) not in (int, float) or not math.isfinite(duration) or not 0 < duration <= 86400000:
            return _unavailable(target, 'missing_metadata')
        deadline = time.monotonic() + READ_TIMEOUT
        identifier, connection, started, finished = uuid.uuid4().hex, None, False, False
        try:
            source = LYRICS_SCRIPT
            # The desktop client does not have Harmony. The page script reads
            # that client's own player only when the service reaches the client
            # over Spotify's native debugging connection (the native mode).
            options = {'desktopClient': getattr(self.client, 'mode', None) == 'native'}
            ready, connection = self._step(f'((laricsLyricsOptions) => {source})({json.dumps(options)})', deadline)
            if not isinstance(ready, dict):
                raise LyricsReadError('The lyrics helper could not be loaded.')
            if ready.get('ready') is not True:
                return _unavailable(target, 'provider_unavailable')
            expires = int(time.time() * 1000 + self._remaining(deadline) * 1000)
            arguments = [identifier, target, {'artUrl': art, 'durationMs': duration}, expires]
            started = True  # A timed-out evaluation may still have begun the read.
            result, _ = self._step('window.__laricsLyrics.begin(...' + json.dumps(arguments) + ')', deadline, connection)
            while True:
                if not isinstance(result, dict) or result.get('id') != identifier:
                    raise LyricsReadError('The lyrics helper returned a mismatched response.')
                state = result.get('state')
                if state == 'done':
                    checked = validate_result(result.get('result'), target)
                    finished = True
                    return checked
                if state == 'stale':
                    raise LyricsReadError('The current recording or device changed during the lyrics read.',
                                          status=409, code='stale_target')
                if state != 'pending':
                    raise LyricsReadError('The current lyrics are temporarily unavailable.')
                threading.Event().wait(min(POLL_INTERVAL, self._remaining(deadline)))
                result, _ = self._step(f'window.__laricsLyrics.poll({json.dumps(identifier)})', deadline, connection)
        except LyricsReadError:
            raise
        except Exception:
            raise LyricsReadError('The current lyrics could not be read.') from None
        finally:
            if started and not finished:
                self._abandon(identifier, connection)
