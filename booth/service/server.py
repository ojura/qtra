#!/usr/bin/env python3
"""The party service takes the guests' song requests on the local network,
runs the live chat between the guests and the DJ, and publishes the state
shown by qtra's party stage."""
from __future__ import annotations

import argparse
import collections
import copy
import hmac
import json
import math
import mimetypes
import os
from pathlib import Path
import re
import secrets
import signal
import socket
import sqlite3
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlsplit, unquote

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
import pyhandover
from spotify_native import SpotifyClient, SpotifyError, SpotifySearchCancelled
from speech import DedicationAudio
from karaoke import Karaoke
from lyrics import LOCAL_REASONS, LyricsReader, LyricsReadError, TRACK as LYRICS_TRACK, attach as attach_lyrics, validate_result
from state_dir import DEFAULT_DATA, admin_token_file
from limits import GUEST_INPUT

ROOT = Path(__file__).resolve().parent
MOODS = {'chill': ('Lagano', .22), 'groove': ('Groove', .48),
         'dance': ('Plešemo', .74), 'chaos': ('Kaos', .95),
         'singalong': ('Pjevamo', .64)}
TRACK = re.compile(r'^spotify:track:[A-Za-z0-9]{22}$')
AUDIO_STYLES = ('ring', 'city', 'waterfall')
AUDIO_ACT_MS = 10 * 60 * 1000
# A work update may refer to at most this many guest messages, and at most
# this many guest messages may have active work at once.
WORK_LIMIT = 50
OBSERVATION_TTL_MS = 10000
# The party prepares the songs ahead before they start. Songs start from the
# head of the queue, one place per skip, so the songs ahead are the first
# SONGS_AHEAD distinct queued recordings: the next song and the three songs
# after it, so that up to three further skips in a row still reach a
# prepared song. The service is the single source of truth for this set
# (Party.songs_ahead) and publishes it in its state ('ahead', with each
# song's uri, uid and artUrl). The stage reads the covers of exactly these
# songs, and its cover cache holds them together with the song playing and
# the one before it. The service reads their lines (Party.read_lyrics_ahead)
# and keeps them by recording URI, so a song's lines are ready when it starts
# (read_lyrics attaches them). A read through Spotify's client takes about a
# second, so a song further back is read before a guest's skips reach it.
# The store holds at most SONGS_AHEAD + 1 answers (the songs ahead and the
# song playing), each bounded by lyrics.MAX_TEXT characters.
SONGS_AHEAD = 4
# LYRICS_AHEAD_RETRY_MS is how long a song whose read ahead failed waits
# before it is read again. LYRICS_AHEAD_IDLE_SECONDS is how long the reader
# rests when Party.read_lyrics_ahead returns False: every song ahead has its
# lines or a recent failed read, or Spotify is not connected.
LYRICS_AHEAD_RETRY_MS = 60000
LYRICS_AHEAD_IDLE_SECONDS = 1.0
WATCHER_LEASE_MS = 90000
AGENT_SESSION_LIMIT = 256
AGENT_SESSION = re.compile(r'^[A-Za-z0-9][A-Za-z0-9_.:-]{0,127}$')
SEARCH_ID = re.compile(r'^[A-Za-z0-9][A-Za-z0-9_.:-]{7,127}$')
SEARCH_RETAINED_LIMIT = 256
SEARCH_ACTIVE_LIMIT = 16
SEARCH_RETENTION_MS = 120000
MESSAGE_SOURCES = ('native', 'web', 'api', 'test')
MATCH_BASES = ('title', 'literal_lyrics', 'semantic')
COMMAND_ACTIONS = ('next', 'pause', 'resume', 'move', 'reorder', 'playback', 'skip')
WORK_STATES = ('active', 'waiting', 'blocked', 'completed', 'cancelled')
# The list of song props is ../plugins/song-themes.json, and the stage
# modules embed the same file when they are built.
SONG_THEMES = tuple(theme['id'] for theme in json.loads(
    (Path(__file__).resolve().parent.parent / 'plugins/song-themes.json').read_text(encoding='utf-8'))['themes'])
# The scene's default energy and the rule for how long a caption shows are in
# ../plugins/scene-defaults.json. The stage modules embed that file when they
# are built (stage/scene_defaults.h), so the service and the stage apply the
# same numbers.
SCENE_DEFAULTS = json.loads(
    (Path(__file__).resolve().parent.parent / 'plugins/scene-defaults.json').read_text(encoding='utf-8'))
# A caption's sender may ask for at most this many seconds.
CAPTION_LONGEST_ASKED_SECONDS = 45
# The scene's effects are in ../plugins/scene-effects.json, and the stage
# modules embed the same file (stage/scene_effects.h). scene.effect holds one
# bit for each effect, 1 << its index in the file. The city and waterfall
# audio styles keep the cube clear, so under them the service switches off the
# cube's effects (CUBE_EFFECTS: drawn on the cube or around it) and keeps the
# others, such as the song orbits.
SCENE_EFFECTS = json.loads(
    (Path(__file__).resolve().parent.parent / 'plugins/scene-effects.json').read_text(encoding='utf-8'))['effects']
ALL_EFFECTS = sum(1 << index for index, _ in enumerate(SCENE_EFFECTS))
CUBE_EFFECTS = sum(1 << index for index, effect in enumerate(SCENE_EFFECTS) if effect.get('cubeEffect'))


def caption_seconds(text, asked=0):
    """Return how long a caption shows. The caption shows long enough to be
    read at the file's characters per second, plus the lead, within the
    file's shortest and longest durations, and at least as long as its sender
    asked, up to CAPTION_LONGEST_ASKED_SECONDS. The stage's
    booth::captionSeconds applies the same rule without that cap. Only the
    service caps the sender's request, because every caption from a sender
    comes through the service."""
    rule = SCENE_DEFAULTS['caption']
    reading = min(max(len(text) / rule['charactersPerSecond'] + rule['leadSeconds'], rule['shortestSeconds']),
                  rule['longestSeconds'])
    return min(max(reading, float(asked or 0)), CAPTION_LONGEST_ASKED_SECONDS)


# While the stage shows a prepared timing file, it reports the content of its
# karaoke panel at least every 10 s. A report older than this many
# milliseconds does not count.
KARAOKE_STAGE_REPORT_MS = 30000
EXTERNAL_KARAOKE_MISSING = {'timing': 'its prepared timing file for this exact recording is not loaded',
                            'stage': 'the stage has not reported showing its karaoke'}


def now_ms():
    return int(time.time() * 1000)


def monotonic_ms():
    return int(time.monotonic() * 1000)


def clean(value, maximum=500):
    if not isinstance(value, str):
        raise ValueError('Expected text.')
    return ''.join(c for c in value if c in '\n\t' or ord(c) >= 32).strip()[:maximum]


def bounded_text(value, field, maximum, *, required=False):
    if not isinstance(value, str) or len(value) > maximum:
        raise ValueError(f'{field} must be text of at most {maximum} characters.')
    result = clean(value, maximum)
    if required and not result:
        raise ValueError(f'{field} must not be empty.')
    return result


def search_identifier(value):
    if not isinstance(value, str) or not SEARCH_ID.fullmatch(value):
        raise ValueError('searchId must be an 8 to 128 character letters/digits/._:- identifier.')
    return value


def lyrics_request(query):
    fields = {'requestId', 'expectedCurrentUid', 'expectedUri', 'expectedDeviceId'}
    values = parse_qs(query, keep_blank_values=True, strict_parsing=True, max_num_fields=4)
    if set(values) != fields or any(len(value) != 1 for value in values.values()):
        raise ValueError('Supply requestId and the expected current occurrence, actual URI and device exactly once.')
    result = {key: value[0] for key, value in values.items()}
    if not SEARCH_ID.fullmatch(result['requestId']):
        raise ValueError('requestId must be an 8 to 128 character letters/digits/._:- identifier.')
    if not all(value.strip() and len(value) <= 512
               for value in (result['expectedCurrentUid'], result['expectedDeviceId'])):
        raise ValueError('Supply nonblank expected current occurrence and device IDs of at most 512 characters.')
    if not TRACK.fullmatch(result['expectedUri']):
        raise ValueError('expectedUri must be the actual canonical Spotify track URI.')
    return result


class ExternalKaraokeNotReady(Exception):
    """A transport command (next, a skip, a resume, or a playback command that
    unpauses) would start an external karaoke track before the track is
    ready. The service refuses the command at once and does not send or retry
    it. A request for such a track is not refused: _dispatch leaves it
    pending until the track is ready."""
    def __init__(self, action, entry):
        self.action, self.entry = action, entry
        name = entry.get('title') or entry.get('uri')
        super().__init__(f'{name} is an external karaoke track and is not ready to start: '
                         + '; '.join(EXTERNAL_KARAOKE_MISSING[item] for item in entry['missing']) + '.')


class SearchRejected(ValueError):
    def __init__(self, search_id, status, message):
        super().__init__(message)
        self.search_id = search_id
        self.status = status


def prepare_matches(body, uris):
    """Validate supplied evidence without fetching or independently verifying links."""
    if 'matches' not in body:
        return {}
    matches = body['matches']
    if not isinstance(matches, list) or len(matches) > 8:
        raise ValueError('matches must contain at most eight candidate descriptions.')
    prepared = {}
    for match in matches:
        if (not isinstance(match, dict)
                or set(match) - {'uri', 'basis', 'rationale', 'confidence', 'sources'}):
            raise ValueError('Each match must contain uri, basis, rationale and optional confidence/sources.')
        uri, basis = match.get('uri'), match.get('basis')
        if not isinstance(uri, str) or uri not in uris or uri in prepared:
            raise ValueError('Each match URI must occur once in the selected uris.')
        if basis not in MATCH_BASES:
            raise ValueError('Match basis must be title, literal_lyrics or semantic.')
        evidence = {'basis': basis,
                    'rationale': bounded_text(match.get('rationale'), 'rationale', 500, required=True)}
        if 'confidence' in match:
            confidence = match['confidence']
            if (type(confidence) not in (int, float) or not 0 <= confidence <= 1
                    or not math.isfinite(confidence)):
                raise ValueError('confidence must be a finite number from 0 to 1.')
            evidence['confidence'] = confidence
        sources = match.get('sources', [])
        if not isinstance(sources, list) or len(sources) > 8:
            raise ValueError('sources must contain at most eight HTTP(S) links.')
        evidence['sources'] = []
        for source in sources:
            if not isinstance(source, dict) or set(source) != {'url', 'label'}:
                raise ValueError('Each source must contain url and label.')
            url = bounded_text(source['url'], 'source URL', 2048, required=True)
            parsed = urlsplit(url)
            if (parsed.scheme not in ('http', 'https') or not parsed.hostname
                    or parsed.username is not None or parsed.password is not None
                    or any(c.isspace() or ord(c) < 32 for c in url)):
                raise ValueError('Source links must be HTTP(S) URLs with a host and without credentials.')
            # Accessing port validates a supplied port without opening the link.
            parsed.port
            evidence['sources'].append({'url': url,
                'label': bounded_text(source['label'], 'source label', 120, required=True)})
        prepared[uri] = evidence
    return prepared


def atomic_json(filename, value):
    temporary = filename.with_suffix('.tmp')
    temporary.write_text(json.dumps(value, ensure_ascii=False), encoding='utf-8')
    os.replace(temporary, filename)


class Party:
    # A service reload hands every attribute of Party over to the next
    # generation as it is, except the ones listed here. Each generation builds
    # its lock, condition and stop event, its database connection, its handover
    # report, and its Spotify client, speech object, karaoke object and lyrics
    # reader for itself. The Spotify client, the speech object and the karaoke
    # object hand their own state over through handover_state, and the lyrics
    # reader holds only a reference to the client. Each generation reads the
    # admin token and the caption bank again from their files, and it takes
    # the data folder and the port from its constructor's arguments.
    HANDOVER_REBUILT = frozenset({'data', 'port', 'lock', 'changed', 'stop', 'client', 'lyrics_reader', 'audio',
                                  'db', 'admin_token', 'captions', 'karaoke', 'handover_report'})

    def __init__(self, data=DEFAULT_DATA, port=8787, client=None, audio=None, *, lyrics_reader=None, handover=None):
        self.data = Path(data)
        self.data.mkdir(parents=True, exist_ok=True)
        self.port = port
        self.lock = threading.RLock()
        self.changed = threading.Condition(self.lock)
        self.stop = threading.Event()
        self.client = client or SpotifyClient()
        self.lyrics_reader = lyrics_reader if lyrics_reader is not None else LyricsReader(self.client)
        self.audio = audio
        self.db = sqlite3.connect(self.data / 'party.sqlite3', check_same_thread=False)
        self.db.row_factory = sqlite3.Row
        self.db.executescript('''
            PRAGMA journal_mode=WAL;
            CREATE TABLE IF NOT EXISTS requests(
              id TEXT PRIMARY KEY, uri TEXT NOT NULL, requested_by TEXT,
              dedication TEXT, track TEXT NOT NULL, status TEXT NOT NULL,
              created_at INTEGER NOT NULL, updated_at INTEGER NOT NULL, error TEXT);
            CREATE TABLE IF NOT EXISTS chat(
              id INTEGER PRIMARY KEY AUTOINCREMENT, request_id TEXT UNIQUE,
              role TEXT NOT NULL, name TEXT NOT NULL, text TEXT NOT NULL,
              created_at INTEGER NOT NULL, read_at INTEGER);
            CREATE TABLE IF NOT EXISTS events(
              id INTEGER PRIMARY KEY AUTOINCREMENT, kind TEXT NOT NULL,
              payload TEXT NOT NULL, created_at INTEGER NOT NULL);
            CREATE TABLE IF NOT EXISTS settings(key TEXT PRIMARY KEY, value TEXT NOT NULL);
            CREATE TABLE IF NOT EXISTS search_descriptions(
              id TEXT PRIMARY KEY, guest_id TEXT NOT NULL, text TEXT NOT NULL,
              status TEXT NOT NULL, tracks TEXT NOT NULL, note TEXT NOT NULL,
              created_at INTEGER NOT NULL, updated_at INTEGER NOT NULL);
            CREATE TABLE IF NOT EXISTS message_work(
              message_id INTEGER PRIMARY KEY, state TEXT NOT NULL, summary TEXT NOT NULL,
              outcome TEXT NOT NULL, evidence TEXT NOT NULL, updated_at INTEGER NOT NULL,
              active_until INTEGER);
        ''')
        chat_columns = {row[1] for row in self.db.execute('PRAGMA table_info(chat)')}
        if 'guest_id' not in chat_columns:
            self.db.execute("ALTER TABLE chat ADD COLUMN guest_id TEXT NOT NULL DEFAULT ''")
        if 'withdrawn_at' not in chat_columns:
            self.db.execute('ALTER TABLE chat ADD COLUMN withdrawn_at INTEGER')
        if 'accepted_at' not in chat_columns:
            self.db.execute('ALTER TABLE chat ADD COLUMN accepted_at INTEGER')
        if 'origin' not in chat_columns:
            self.db.execute('ALTER TABLE chat ADD COLUMN origin TEXT')
        request_columns = {row[1] for row in self.db.execute('PRAGMA table_info(requests)')}
        if 'origin' not in request_columns:
            self.db.execute('ALTER TABLE requests ADD COLUMN origin TEXT')
        # dedication_log keeps, as JSON, the DJ's delivery of the request's
        # dedication ({'delivered': {...}}) and the reminders already sent for
        # each occurrence ({'reminded': {uid: ['next', 'playing']}}).
        if 'dedication_log' not in request_columns:
            self.db.execute('ALTER TABLE requests ADD COLUMN dedication_log TEXT')
        # request_baseline keeps, as JSON, the occurrences of the request's
        # recording that the service saw when the request was created
        # (_request_baseline).
        if 'request_baseline' not in request_columns:
            self.db.execute('ALTER TABLE requests ADD COLUMN request_baseline TEXT')
        self.db.commit()
        token_file = admin_token_file(self.data)
        if not token_file.exists():
            token_file.write_text(secrets.token_urlsafe(32), encoding='ascii')
            token_file.chmod(0o600)
        self.admin_token = token_file.read_text().strip()
        self.guests = {}
        self.rate = collections.defaultdict(collections.deque)
        self.search_cache = {}
        self.search_requests = {}
        self.track_cache = {}
        self.playback = {'nowPlaying': None, 'queue': []}
        # lyrics_ahead keeps the lines read ahead by recording URI, and
        # lyrics_ahead_failed keeps the time of each read that failed.
        self.lyrics_ahead = {}
        self.lyrics_ahead_failed = {}
        self._control_generation = 0
        self.spotify = {'connected': False, 'error': 'Connecting to Spotify.'}
        self.revision = 0
        self.last_seen = 0
        # The DJ counts as available only through a live agent's presence
        # lease, and reader activity does not count. The sequence watermarks
        # of expired and offline sessions are kept for the life of the
        # process.
        self.agent_presence = {}
        self.watcher_last_seen = 0
        self.watcher_deadline = 0
        self.last_track = ''
        self._queue_signature = None
        self.missing_requests = {}
        self.next_dispatch_at = 0
        self.last_auto_caption = 0
        self.last_auto_scene = 0
        self.scene_index = 0
        self.last_book = 0
        self.book_index = -1
        self.book_moment = None
        # book_last_name keeps the file name of the card put on screen last,
        # so the next and the previous card follow on from it after its moment
        # has expired.
        self.book_last_name = ''
        self.book_enabled = self.setting('bookEnabled', True)
        self.caption = None
        self.caption_queue = collections.deque()
        self.scene = self.setting('scene', {'mode': 'auto', 'energy': SCENE_DEFAULTS['energy'], 'palette': 'orange', 'effect': 5})
        self.scene.setdefault('effect', 0)
        self.scene.setdefault('audioStyle', 'ring')
        self.scene.setdefault('audioActStartedAt', now_ms())
        if self.scene['audioStyle'] in ('city', 'waterfall'):
            self.scene['effect'] &= ~CUBE_EFFECTS
        self.scene_manual_until = 0
        self.karaoke = Karaoke(self.setting('karaoke'))
        # external_karaoke holds, by URI, the external karaoke tracks declared
        # by the DJ: performances sung from a timing file prepared and loaded
        # by an agent, and not from the lyrics that come with the track.
        # karaoke_stage holds the stage's last report about its karaoke panel.
        self.external_karaoke = self.setting('externalKaraoke', {})
        self.karaoke_stage = {'active': False, 'trackUri': None, 'reportedAt': 0}
        self.mood_votes = {}
        self.captions = self._load_captions()
        self.caption_index = 0
        # A previous process may have stopped after it sent a request to
        # Spotify. Requests still marked 'sending' become 'uncertain', so they
        # are reconciled with the native queue before another dispatch is
        # considered.
        self.db.execute("UPDATE requests SET status='uncertain' WHERE status='sending'")
        self.db.commit()
        self.request_url = self.setting('requestUrl', self._lan_url())
        if self.audio:
            self.audio.set_enabled(self.setting('speechEnabled', False))
        self.handover_report = self._restore(handover) if handover is not None else None
        self._write_qr()
        self._publish()

    def handover_state(self):
        with self.lock:
            return {'party': {name: value for name, value in vars(self).items() if name not in self.HANDOVER_REBUILT},
                    'client': self.client.handover_state() if hasattr(self.client, 'handover_state') else {},
                    'karaoke': self.karaoke.handover_state(),
                    'audio': self.audio.handover_state() if self.audio else None}

    def _restore(self, state):
        """Take over a previous generation's state. An attribute of the
        previous generation that is missing in this one is dropped, and an
        attribute that exists only in this generation keeps the value set by
        __init__. The returned report lists both kinds ('dropped' and
        'notCarried')."""
        carried = state.get('party') or {}
        known = set(vars(self)) - self.HANDOVER_REBUILT
        for name in known & set(carried):
            setattr(self, name, carried[name])
        if hasattr(self.client, 'restore_handover'):
            self.client.restore_handover(state.get('client') or {})
        self.karaoke.restore_handover(state.get('karaoke') or {})
        if self.audio and state.get('audio'):
            self.audio.restore_handover(state['audio'])
        return {'dropped': sorted(set(carried) - known), 'notCarried': sorted(known - set(carried))}

    def _lan_url(self):
        try:
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
                s.connect(('1.1.1.1', 80))
                return f'http://{s.getsockname()[0]}:{self.port}'
        except OSError:
            return f'http://{socket.gethostname()}.local:{self.port}'

    def _load_captions(self):
        source = ROOT / 'captions.json'
        return json.loads(source.read_text()) if source.exists() else []

    def _write_qr(self):
        try:
            import qrcode
            target = self.data / 'request-qr.png'
            temporary = target.with_suffix('.tmp')
            qrcode.make(self.request_url, border=3, box_size=8).save(temporary, format='PNG')
            os.replace(temporary, target)
        except ImportError:
            print('QR generation needs qrcode and Pillow; use booth/service/launch.py with the documented dependencies.', flush=True)

    def _book_cards(self):
        source = self.data / 'book/cards.json'
        if not source.exists():
            return []
        raw = json.loads(source.read_text())
        return raw.get('cards', []) if isinstance(raw, dict) else raw

    def _show_book(self, card, seconds=35):
        if not self.book_enabled:
            return False
        candidate = card.get('imagePath') or card.get('path') or card.get('image')
        if not candidate:
            return False
        image = Path(candidate)
        if not image.is_absolute():
            image = self.data / 'book' / candidate
        if not image.is_file():
            return False
        stamp = now_ms()
        self.book_moment = {**card, 'imagePath': str(image),
            'imageUrl': '/book/' + image.name, 'createdAt': stamp,
            'expiresAt': stamp + max(10, min(90, float(seconds))) * 1000}
        self.book_last_name = image.name
        self.last_book = stamp
        return True

    def setting(self, key, default=None):
        row = self.db.execute('SELECT value FROM settings WHERE key=?', (key,)).fetchone()
        return json.loads(row[0]) if row else default

    def set_setting(self, key, value):
        self.db.execute('INSERT OR REPLACE INTO settings VALUES(?,?)', (key, json.dumps(value)))
        self.db.commit()

    def _event(self, kind, payload):
        self.db.execute('INSERT INTO events(kind,payload,created_at) VALUES(?,?,?)',
                        (kind, json.dumps(payload, ensure_ascii=False), now_ms()))
        self.db.commit()
        self.changed.notify_all()

    def _request_dict(self, row):
        track = json.loads(row['track'])
        return {**track, 'id': row['id'], 'requestedBy': row['requested_by'],
                'dedication': row['dedication'], 'status': row['status'],
                'createdAt': row['created_at'], 'error': row['error']}

    def _origin(self, body, context=None):
        """Build the origin record of a message or a request. Handler supplies
        the HTTP context (the operator label and the HTTP peer), and every
        label is recorded as the caller declared it, without verification."""
        declared = 'source' in body
        source = body.get('source', 'unknown')
        if declared and source not in MESSAGE_SOURCES:
            raise ValueError('source must be native, web, api or test.')
        context = context or {}
        return {'guestId': clean(body.get('guestId', ''), 100) or None,
                'source': source, 'sourceDeclared': declared,
                'operatorLabel': bounded_text(context.get('operatorLabel', ''), 'operator label', 120) or None,
                'httpPeer': dict(context['httpPeer']) if context.get('httpPeer') else None}

    def _stored_origin(self, row):
        if row['origin']:
            return json.loads(row['origin'])
        return {'guestId': (row['guest_id'] or None) if 'guest_id' in row.keys() else None,
                'source': 'unknown', 'sourceDeclared': False, 'operatorLabel': None, 'httpPeer': None}

    def _chat_dict(self, row):
        origin = self._stored_origin(row)
        return {'id': row['id'], 'role': row['role'], 'name': row['name'],
                'text': row['text'], 'createdAt': row['created_at'],
                'acceptedAt': row['accepted_at'], 'readAt': row['read_at'],
                'source': origin['source'], 'sourceDeclared': origin['sourceDeclared'],
                'isTest': row['role'] == 'test',
                'work': self._message_work(row['id']),
                'status': 'withdrawn' if row['withdrawn_at'] else 'read' if row['read_at'] else 'delivered'}

    def message_info(self, identifier):
        if type(identifier) is not int or not 0 < identifier <= 2**53 - 1:
            raise ValueError('Choose a positive message ID.')
        with self.lock:
            row = self.db.execute('SELECT * FROM chat WHERE id=?', (identifier,)).fetchone()
            if not row:
                raise ValueError('Unknown message ID.')
            return {'message': self._chat_dict(row), 'attribution': self._stored_origin(row),
                    'requestId': row['request_id'], 'withdrawnAt': row['withdrawn_at']}

    def _withdrawn_ids(self):
        return [row[0] for row in self.db.execute(
            'SELECT id FROM chat WHERE withdrawn_at IS NOT NULL ORDER BY id DESC LIMIT 500')]

    def _dj(self):
        stamp = now_ms()
        monotonic = monotonic_ms()
        active = []
        for presence in self.agent_presence.values():
            if presence['state'] != 'online' or presence['lastSeen'] > stamp:
                continue
            remaining = min(presence['expiresAt'] - stamp, presence['deadline'] - monotonic)
            if remaining > 0:
                active.append((presence, remaining))
        llm = {'status': 'online' if active else 'offline',
               'lastSeen': max((value['lastSeen'] for value, unused in active), default=0) if active else
                           max((value['lastSeen'] for value in self.agent_presence.values()), default=0),
               'expiresAt': max((value['expiresAt'] for value, unused in active), default=0),
               'remainingMs': max((remaining for unused, remaining in active), default=0),
               'activeCount': len(active)}
        watcher_remaining = (max(0, min(self.watcher_last_seen + WATCHER_LEASE_MS - stamp,
                                        self.watcher_deadline - monotonic))
                             if 0 < self.watcher_last_seen <= stamp else 0)
        watcher = {'status': 'polling' if watcher_remaining else 'away',
                   'lastSeen': self.watcher_last_seen,
                   'expiresAt': self.watcher_last_seen + WATCHER_LEASE_MS if watcher_remaining else 0,
                   'remainingMs': watcher_remaining}
        return {'status': 'listening' if active else 'away', 'lastSeen': llm['lastSeen'],
                'llm': llm, 'watcher': watcher, 'messageWork': self._work_map(stamp)}

    def _set_presence(self, body):
        """Validate a presence update from one agent session and store it; the
        caller must hold Party.lock. Return False when the update repeats the
        last accepted one."""
        if set(body) - {'agentSessionId', 'sequence', 'state', 'leaseSeconds'}:
            raise ValueError('Presence accepts agentSessionId, sequence, state and optional leaseSeconds only.')
        session = body.get('agentSessionId')
        sequence = body.get('sequence')
        state = body.get('state')
        lease = body.get('leaseSeconds', 60)
        if not isinstance(session, str) or not AGENT_SESSION.fullmatch(session):
            raise ValueError('agentSessionId must be a 1 to 128 character letters/digits/._:- identifier.')
        if type(sequence) is not int or not 1 <= sequence <= 2**53 - 1:
            raise ValueError('sequence must be a positive integer no greater than 2^53 - 1.')
        if state not in ('online', 'offline'):
            raise ValueError('Presence state must be online or offline.')
        if type(lease) is not int or not 30 <= lease <= 120:
            raise ValueError('leaseSeconds must be an integer from 30 to 120.')
        prepared = {'sequence': sequence, 'state': state, 'leaseSeconds': lease}
        previous = self.agent_presence.get(session)
        if previous:
            if sequence < previous['sequence']:
                raise ValueError('Presence sequence is older than the last accepted update.')
            if sequence == previous['sequence']:
                if any(previous[key] != value for key, value in prepared.items()):
                    raise ValueError('This presence sequence was already used for a different update.')
                return False
        elif len(self.agent_presence) >= AGENT_SESSION_LIMIT:
            raise ValueError('This service has reached its agent-session limit; reuse an existing session with a higher sequence.')
        stamp = now_ms()
        self.agent_presence[session] = {**prepared, 'lastSeen': stamp,
            'expiresAt': stamp + lease * 1000 if state == 'online' else 0,
            'deadline': monotonic_ms() + lease * 1000 if state == 'online' else 0}
        return True

    def _work_dict(self, row, stamp=None):
        stamp = now_ms() if stamp is None else stamp
        effective = row['state']
        if effective == 'active' and (row['active_until'] is None or stamp >= row['active_until']):
            effective = 'unconfirmed'
        return {'state': row['state'], 'effectiveState': effective, 'summary': row['summary'],
                'outcome': row['outcome'], 'evidence': json.loads(row['evidence']),
                'updatedAt': row['updated_at'], 'activeUntil': row['active_until']}

    def _message_work(self, identifier):
        row = self.db.execute('SELECT * FROM message_work WHERE message_id=?', (identifier,)).fetchone()
        return self._work_dict(row) if row else None

    def _work_map(self, stamp=None):
        return {str(row['message_id']): self._work_dict(row, stamp) for row in self.db.execute(
            "SELECT w.* FROM message_work w JOIN chat c ON c.id=w.message_id WHERE c.role='user' AND c.withdrawn_at IS NULL")}

    def _active_work_ids(self, stamp):
        """Return the IDs of the guest messages whose work is active and whose
        lease has not expired."""
        return {row[0] for row in self.db.execute(
            "SELECT message_id FROM message_work WHERE state='active' AND active_until>?", (stamp,))}

    def _guest_message_ids(self, identifiers):
        if not isinstance(identifiers, list) or not 1 <= len(identifiers) <= WORK_LIMIT:
            raise ValueError(f'messageIds must contain 1 to {WORK_LIMIT} guest message IDs.')
        if any(type(value) is not int or not 0 < value <= 2**53 - 1 for value in identifiers):
            raise ValueError('messageIds must contain positive integer guest message IDs.')
        identifiers = sorted(set(identifiers))
        placeholders = ','.join('?' for unused in identifiers)
        found = {row[0] for row in self.db.execute(
            f"SELECT id FROM chat WHERE role='user' AND withdrawn_at IS NULL AND id IN ({placeholders})", identifiers)}
        if found != set(identifiers):
            raise ValueError('Choose existing guest message IDs; replies, tests and withdrawn messages cannot accept work.')
        return identifiers

    def _prepare_work(self, body):
        identifiers = self._guest_message_ids(body.get('messageIds'))
        state = body.get('state')
        if state not in WORK_STATES:
            raise ValueError('Work state must be active, waiting, blocked, completed or cancelled.')
        summary = bounded_text(body.get('summary', ''), 'summary', 500)
        outcome = bounded_text(body.get('outcome', ''), 'outcome', 1000)
        if state in ('active', 'waiting', 'blocked') and (len(summary) < 3 or not any(c.isalnum() for c in summary)):
            raise ValueError('Active, waiting and blocked work need a useful summary.')
        evidence = body.get('evidence', [])
        if not isinstance(evidence, list) or len(evidence) > 8:
            raise ValueError('evidence must contain at most eight text entries.')
        evidence = [bounded_text(value, 'evidence entry', 500, required=True) for value in evidence]
        if state == 'completed' and (not outcome or not evidence):
            raise ValueError('Completed work needs a nonempty outcome and evidence.')
        if state == 'cancelled' and not outcome:
            raise ValueError('Cancelled work needs an outcome explaining the cancellation.')
        lease = body.get('leaseSeconds', 300)
        if type(lease) is not int or not 30 <= lease <= 900:
            raise ValueError('leaseSeconds must be an integer from 30 to 900.')
        stamp = now_ms()
        if state == 'active' and len(self._active_work_ids(stamp) | set(identifiers)) > WORK_LIMIT:
            raise ValueError(f'At most {WORK_LIMIT} guest messages can be active at once.')
        return {'messageIds': identifiers, 'state': state, 'summary': summary, 'outcome': outcome,
                'evidence': evidence, 'updatedAt': stamp,
                'activeUntil': stamp + lease * 1000 if state == 'active' else None}

    def _save_work(self, identifiers, work, *, accept=True):
        for identifier in identifiers:
            first_work = self.db.execute('SELECT 1 FROM message_work WHERE message_id=?', (identifier,)).fetchone() is None
            self.db.execute('''INSERT INTO message_work VALUES(?,?,?,?,?,?,?)
                ON CONFLICT(message_id) DO UPDATE SET state=excluded.state,summary=excluded.summary,
                outcome=excluded.outcome,evidence=excluded.evidence,updated_at=excluded.updated_at,
                active_until=excluded.active_until''',
                (identifier, work['state'], work['summary'], work['outcome'], json.dumps(work['evidence'], ensure_ascii=False),
                 work['updatedAt'], work['activeUntil']))
            # A message's first work record accepts it, unless it was accepted before.
            if accept and first_work:
                self.db.execute('UPDATE chat SET accepted_at=COALESCE(accepted_at,?) WHERE id=?', (work['updatedAt'], identifier))

    def _work_changed(self, identifiers):
        self._event('work_changed', {'messageIds': identifiers,
            'messageWork': {str(identifier): self._message_work(identifier) for identifier in identifiers}})

    def _mood(self):
        active = [m for m, stamp in self.mood_votes.values() if now_ms() - stamp < 20 * 60000]
        counts = collections.Counter(active)
        choice = counts.most_common(1)[0][0] if counts else 'dance'
        energy = sum(MOODS[m][1] for m in active) / len(active) if active else self.scene['energy']
        return {'label': MOODS[choice][0], 'choice': choice, 'energy': round(energy, 3),
                'votes': dict(counts), 'count': len(active)}

    def snapshot(self):
        with self.lock:
            rows = self.db.execute("SELECT * FROM requests WHERE status NOT IN ('played','removed') ORDER BY created_at LIMIT 100").fetchall()
            requests = [self._request_dict(r) for r in rows]
            own = {item['uri']: item for item in requests}
            own_by_uid = {item['uid']: item for item in requests if item.get('uid')}
            queue = []
            seen = set()
            for item in self.playback.get('queue', []):
                merged = {**item, 'status': 'queued'}
                request = own_by_uid.get(item.get('uid')) or own.get(item.get('uri'))
                if request and request.get('uid') and item.get('uid') and request['uid'] != item['uid']:
                    request = None
                if request:
                    merged.update({k: v for k, v in request.items() if k in ('id', 'requestedBy', 'dedication', 'status')})
                    seen.add(request['id'])
                queue.append(merged)
            queue.extend(self._request_dict(r) for r in rows if r['id'] not in seen and r['status'] != 'playing')
            now_playing = self.playback.get('nowPlaying')
            playing = next((r for r in rows if r['status'] == 'playing'), None)
            if now_playing and playing:
                now_playing = {**now_playing, 'requestedUri': playing['uri'],
                    'requestId': playing['id'], 'requestedBy': playing['requested_by'],
                    'dedication': playing['dedication']}
            spotify = self.spotify.copy()
            observed = spotify.get('observedAt')
            valid_stamp = type(observed) in (int, float) and math.isfinite(observed)
            spotify['ageMs'] = max(0, now_ms() - observed) if valid_stamp else None
            spotify['stale'] = (not spotify.get('connected') or not valid_stamp
                                or observed > now_ms() + 1000 or spotify['ageMs'] > OBSERVATION_TTL_MS)
            ahead = [{key: song.get(key) for key in ('uri', 'uid', 'artUrl')} for song in self.songs_ahead()]
            result = {'revision': self.revision, 'nowPlaying': now_playing,
                'queue': queue, 'ahead': ahead, 'scene': self.scene.copy(), 'caption': self.caption,
                'mood': self._mood(), 'guestCount': sum(now_ms() - t < 90000 for t in self.guests.values()),
                'requestUrl': self.request_url, 'qrPath': str(self.data / 'request-qr.png'),
                'adminTokenFile': str(admin_token_file(self.data)),
                'limits': {'guestInput': copy.deepcopy(GUEST_INPUT)},
                'spotify': spotify, 'playbackState': self.playback.get('playbackState'), 'dj': self._dj(),
                'withdrawnMessageIds': self._withdrawn_ids(),
                'bookEnabled': self.book_enabled, 'bookMoment': self.book_moment,
                'autoJokes': self.setting('autoJokes', True),
                'speech': self.audio.snapshot() if self.audio else {'available': False, 'enabled': False},
                'karaoke': self.karaoke.snapshot(now_playing, self.spotify['connected'], now_ms()),
                'externalKaraoke': self._karaoke_gate(),
                'title': 'LARICS / LYRICS'}
            return result

    def _publish(self):
        self.revision += 1
        atomic_json(self.data / 'state.json', self.snapshot())

    # The checks for external karaoke tracks. An external karaoke track is
    # sung from a timing file prepared and loaded by an agent (the karaoke
    # sheet), and not from the lyrics that come with the track. A track is
    # external when the DJ declared it (the karaoke command external) or when
    # the loaded timing file belongs to it. The service sends such a track to
    # the Spotify queue, and lets its own commands start it, only when the
    # timing file for that exact recording is loaded and the stage reports
    # that it shows its karaoke. _dispatch sends a pending request for such a
    # track only when _karaoke_entry reports it ready, and next, skip, resume
    # and a playback command that unpauses go through _require_karaoke. The
    # state publishes the same facts as externalKaraoke (_karaoke_gate), and
    # the stage reads them for its transport conditions.
    def _karaoke_entry(self, item):
        """Report whether the track `item` (an occurrence, or a request's URI)
        may start, and which of its preparations are missing."""
        uri, uid = (item or {}).get('uri'), (item or {}).get('uid')
        sheet = self.karaoke.sheet if self.karaoke.sheet and self.karaoke.sheet.get('source') == 'spotify' else None
        declared = self.external_karaoke.get(uri) if uri else None
        external = bool(uri) and (declared is not None or bool(sheet and sheet.get('trackUri') == uri))
        missing = []
        if external:
            if not (sheet and sheet.get('trackUri') == uri
                    and (not sheet.get('trackUid') or not uid or sheet['trackUid'] == uid)):
                missing.append('timing')
            stage = self.karaoke_stage
            if not (stage['active'] and stage['trackUri'] == uri
                    and now_ms() - stage['reportedAt'] <= KARAOKE_STAGE_REPORT_MS):
                missing.append('stage')
        title = (declared or {}).get('title') or (item or {}).get('title')
        return {'uri': uri, 'uid': uid, 'title': title, 'external': external, 'ready': not missing, 'missing': missing}

    def _previous_track(self):
        rows = self.db.execute("SELECT payload FROM events WHERE kind='track' ORDER BY id DESC LIMIT 2").fetchall()
        return json.loads(rows[1]['payload']) if len(rows) > 1 else None

    def _karaoke_gate(self):
        queue = self.playback.get('queue') or []
        sheet = self.karaoke.sheet if self.karaoke.sheet and self.karaoke.sheet.get('source') == 'spotify' else None
        uris = list(self.external_karaoke)
        if sheet and sheet.get('trackUri') not in uris:
            uris.append(sheet['trackUri'])
        held = collections.defaultdict(list)
        for row in self.db.execute("SELECT id, uri FROM requests WHERE status='pending' ORDER BY created_at"):
            held[row['uri']].append(row['id'])
        tracks = []
        for uri in uris:
            entry = self._karaoke_entry({'uri': uri})
            tracks.append({**entry, 'heldRequests': held.get(uri, []) if not entry['ready'] else []})
        stage = self.karaoke_stage
        return {'next': self._karaoke_entry(queue[0] if queue else None),
                'current': self._karaoke_entry(self.playback.get('nowPlaying')),
                'previous': self._karaoke_entry(self._previous_track()),
                'tracks': tracks,
                'stage': {'active': stage['active'], 'trackUri': stage['trackUri'],
                          'fresh': now_ms() - stage['reportedAt'] <= KARAOKE_STAGE_REPORT_MS}}

    def _require_karaoke(self, action, item):
        entry = self._karaoke_entry(item)
        if not entry['ready']:
            raise ExternalKaraokeNotReady(action, entry)
        return entry

    def _lyrics_recording(self, target, generation=None):
        """Check that the accepted observation is fresh and still shows the
        target occurrence on the target device, and, when `generation` is
        given, that the control generation has not changed since it was read.
        Return a copy of the occurrence. The caller must hold Party.lock."""
        current = self.playback.get('nowPlaying')
        playback = self.playback.get('playbackState')
        device = playback.get('device') if isinstance(playback, dict) else None
        stamp = now_ms()
        def fresh(value):
            return (type(value) in (int, float) and math.isfinite(value)
                    and stamp - OBSERVATION_TTL_MS <= value <= stamp + 1000)
        if (self.spotify.get('connected') is not True or not isinstance(current, dict)
                or not isinstance(device, dict) or current.get('uid') != target['uid']
                or current.get('uri') != target['uri'] or device.get('id') != target['deviceId']
                or not fresh(self.spotify.get('observedAt')) or not fresh(current.get('observedAt'))
                or (generation is not None and generation != self._control_generation)):
            raise LyricsReadError('The recording or device changed, or its observation is stale.',
                                  status=409, code='stale_target')
        return copy.deepcopy(current)

    def read_lyrics(self, request):
        target = {'uid': request['expectedCurrentUid'], 'uri': request['expectedUri'],
                  'deviceId': request['expectedDeviceId']}
        with self.lock:
            recording = self._lyrics_recording(target)
            generation = self._control_generation
            ahead = copy.deepcopy(self.lyrics_ahead.get(target['uri']))
        result, failure = None, None
        try:
            # When lines were read ahead for this recording, they are attached
            # to the occurrence playing, and _lyrics_recording has already
            # checked that occurrence; attach_lyrics requires the recording's
            # URI to match the occurrence's. Otherwise the provider is read
            # now. The read runs outside Party.lock, so its wait and the
            # bounded validation of its result do not block observations or
            # another reader of the same occurrence.
            if ahead is not None:
                result = attach_lyrics(ahead, target)
            else:
                result = validate_result(self.lyrics_reader.read(copy.deepcopy(target), recording), target)
        except LyricsReadError as error:
            failure = error
        except Exception:
            failure = LyricsReadError('Lyrics could not be read from the current provider.')
        with self.lock:
            self._lyrics_recording(target, generation)
            if failure is not None:
                raise failure
            return {**result, 'requestId': request['requestId']}

    def songs_ahead(self):
        """Return the songs ahead: the first SONGS_AHEAD distinct queued
        recordings, each with its uri, uid, cover and duration. The caller
        must hold Party.lock. The state publishes these songs as 'ahead', and
        the read ahead of lyrics takes its songs from here."""
        wanted, seen = [], set()
        for item in self.playback.get('queue') or []:
            if len(wanted) >= SONGS_AHEAD:
                break
            uri = item.get('uri') if isinstance(item, dict) else None
            if isinstance(uri, str) and LYRICS_TRACK.fullmatch(uri) and uri not in seen:
                seen.add(uri)
                wanted.append({key: item.get(key) for key in ('uri', 'uid', 'artUrl', 'durationMs')})
        return wanted

    def _lyrics_ahead_next(self):
        """Drop the stored lines and failed reads of songs that are neither
        ahead nor playing, and the failed reads older than
        LYRICS_AHEAD_RETRY_MS. Return the next song ahead whose lines should
        be read, or None when Spotify is not connected or every song ahead has
        its lines or a recent failed read."""
        with self.lock:
            wanted = self.songs_ahead()
            playing = (self.playback.get('nowPlaying') or {}).get('uri')
            keep = {item['uri'] for item in wanted} | ({playing} if playing else set())
            stamp = now_ms()
            self.lyrics_ahead = {uri: value for uri, value in self.lyrics_ahead.items() if uri in keep}
            self.lyrics_ahead_failed = {uri: at for uri, at in self.lyrics_ahead_failed.items()
                                        if uri in keep and stamp - at < LYRICS_AHEAD_RETRY_MS}
            if self.spotify.get('connected') is not True:
                return None
            return next((item for item in wanted
                         if item['uri'] not in self.lyrics_ahead and item['uri'] not in self.lyrics_ahead_failed), None)

    def read_lyrics_ahead(self):
        """Read the lines of one song ahead that does not have them yet.
        Return True when a read was made, whether it succeeded or failed, and
        False when _lyrics_ahead_next returns None."""
        item = self._lyrics_ahead_next()
        if item is None:
            return False
        target = {'uri': item['uri']}
        try:
            result = validate_result(self.lyrics_reader.read_recording(item['uri'], copy.deepcopy(item)), target)
            if result.get('reason') in LOCAL_REASONS:
                raise LyricsReadError('The recording could not be read ahead.')
        except Exception:
            with self.lock:
                self.lyrics_ahead_failed[item['uri']] = now_ms()
            return True
        with self.lock:
            self.lyrics_ahead[item['uri']] = result
        return True

    def lyrics_ahead_status(self):
        """Describe the read ahead without the lines: the bound, each kept
        recording with its answer's availability, timing and number of lines,
        and each recording whose read failed, with the time of the failure."""
        with self.lock:
            return {'bound': SONGS_AHEAD, 'retryMs': LYRICS_AHEAD_RETRY_MS,
                    'kept': [{'uri': uri, 'availability': value.get('availability'), 'timing': value.get('timing'),
                              'lines': len(value.get('lines') or [])} for uri, value in self.lyrics_ahead.items()],
                    'failed': [{'uri': uri, 'at': at} for uri, at in self.lyrics_ahead_failed.items()]}

    def run_lyrics_ahead(self):
        while not self.stop.is_set():
            if not self.read_lyrics_ahead():
                self.stop.wait(LYRICS_AHEAD_IDLE_SECONDS)

    def visit(self, guest):
        if guest:
            with self.lock:
                self.guests[clean(guest, 100)] = now_ms()
                if len(self.guests) > 500:
                    self.guests = {k: v for k, v in self.guests.items() if now_ms() - v < 3600000}

    def limit(self, identity, action, count, seconds):
        with self.lock:
            bucket = self.rate[(identity, action)]
            cutoff = time.monotonic() - seconds
            while bucket and bucket[0] < cutoff:
                bucket.popleft()
            if len(bucket) >= count:
                raise ValueError('A little breathing room, please. Try again in a moment.')
            bucket.append(time.monotonic())

    def _prune_search_requests(self):
        stamp = monotonic_ms()
        for identifier, request in list(self.search_requests.items()):
            if not request['active'] and request['expiresAt'] <= stamp:
                del self.search_requests[identifier]

    def _search_capacity_error(self, identifier):
        return SearchRejected(identifier, 429, 'Too many retained or active searches. Try again shortly.')

    def _begin_search(self, identifier):
        self._prune_search_requests()
        previous = self.search_requests.get(identifier)
        if previous:
            if previous['cancelled']:
                return None
            raise SearchRejected(identifier, 409, 'This searchId has already been used.')
        if (len(self.search_requests) >= SEARCH_RETAINED_LIMIT
                or sum(request['active'] for request in self.search_requests.values()) >= SEARCH_ACTIVE_LIMIT):
            raise self._search_capacity_error(identifier)
        # An active entry occupies a slot and keeps it as a tombstone after the
        # search finishes, so the entry must not be evicted;
        # _prune_search_requests removes only finished entries whose retention
        # has expired.
        request = {'active': True, 'cancelled': False, 'event': threading.Event(), 'expiresAt': None}
        self.search_requests[identifier] = request
        return request

    def _finish_search(self, identifier, request, tracks):
        request['cancelled'] = request['cancelled'] or request['event'].is_set()
        request['active'] = False
        request['expiresAt'] = monotonic_ms() + SEARCH_RETENTION_MS
        del request['event']
        return {'tracks': [] if request['cancelled'] else tracks,
                'cancelled': request['cancelled'], 'searchId': identifier}

    def cancel_search(self, body):
        if not isinstance(body, dict) or set(body) != {'searchId'}:
            raise ValueError('Search cancellation requires only searchId.')
        identifier = search_identifier(body['searchId'])
        with self.lock:
            self._prune_search_requests()
            request = self.search_requests.get(identifier)
            if request is None:
                if len(self.search_requests) >= SEARCH_RETAINED_LIMIT:
                    raise self._search_capacity_error(identifier)
                # A cancel can arrive before the search's GET request has been
                # admitted. The cancelled tombstone stored here makes
                # _begin_search return None for this ID.
                self.search_requests[identifier] = {'active': False, 'cancelled': True,
                    'expiresAt': monotonic_ms() + SEARCH_RETENTION_MS}
            else:
                request['cancelled'] = True
                if request['active']:
                    request['event'].set()
                # Cancelling again leaves expiresAt as it is, so repeated
                # cancels do not extend how long a finished entry is retained.
            return {'searchId': identifier, 'cancelRequested': True}

    def search(self, query, *, search_id=None):
        if search_id is not None:
            search_identifier(search_id)
        bounds = GUEST_INPUT['query']
        query = clean(query, bounds['longest'])
        key = query.casefold()
        with self.lock:
            request = self._begin_search(search_id) if search_id is not None else None
            if search_id is not None and request is None:
                return {'tracks': [], 'cancelled': True, 'searchId': search_id}
            cached = self.search_cache.get(key)
            if len(query) < bounds['shortest'] or (cached and time.monotonic() - cached[0] < 45):
                tracks = [] if len(query) < bounds['shortest'] else cached[1]
                return self._finish_search(search_id, request, tracks) if request is not None else {'tracks': tracks}
        # The transport receives only an Event (cancel_event) and does not call
        # back into Party. It runs one search at a time under a search lock of
        # its own and holds its transport lock only for each short evaluation,
        # so it releases that lock between polls.
        try:
            tracks = (self.client.search(query, cancel_event=request['event']) if request is not None
                      else self.client.search(query))
        except SpotifySearchCancelled:
            with self.lock:
                if request is None:
                    return {'tracks': [], 'cancelled': True}
                request['cancelled'] = True
                return self._finish_search(search_id, request, [])
        except Exception:
            with self.lock:
                if request is not None:
                    cancelled = request['cancelled'] or request['event'].is_set()
                    result = self._finish_search(search_id, request, [])
                    if cancelled:
                        return result
            raise
        with self.lock:
            try:
                if request is not None and (request['cancelled'] or request['event'].is_set()):
                    return self._finish_search(search_id, request, [])
                if (not isinstance(tracks, list) or any(not isinstance(track, dict)
                        or not isinstance(track.get('uri'), str) or not TRACK.fullmatch(track['uri']) for track in tracks)):
                    raise SpotifyError('Spotify returned malformed catalogue tracks.', dispatched=False)
                for track in tracks:
                    self.track_cache[track['uri']] = track
                self.search_cache[key] = (time.monotonic(), tracks)
                if len(self.search_cache) > 100:
                    self.search_cache.pop(next(iter(self.search_cache)))
                return self._finish_search(search_id, request, tracks) if request is not None else {'tracks': tracks}
            except Exception:
                if request is not None and request['active']:
                    self._finish_search(search_id, request, [])
                raise

    def lookup_track(self, uri):
        if not isinstance(uri, str) or not TRACK.fullmatch(uri):
            raise ValueError('Choose an exact Spotify track URI.')
        with self.lock:
            track = self.track_cache.get(uri)
        if track is None:
            track = self.client.track(uri)
            with self.lock:
                self.track_cache[uri] = track
        return {'track': track}

    def request(self, body, *, context=None):
        origin = self._origin(body, context)
        if origin['source'] == 'test':
            raise ValueError('Test submissions are messages; use an isolated fixture for music requests.')
        rid = clean(body.get('requestId', ''), 100)
        uri = clean(body.get('uri', ''), 100)
        if len(rid) < 8 or not TRACK.fullmatch(uri):
            raise ValueError('Choose a song from the search results.')
        name = clean(body.get('requestedBy', ''), GUEST_INPUT['name']['longest']) or 'Gost'
        dedication = clean(body.get('dedication', ''), GUEST_INPUT['dedication']['longest'])
        with self.lock:
            row = self.db.execute('SELECT * FROM requests WHERE id=?', (rid,)).fetchone()
            if row:
                if row['uri'] != uri:
                    raise ValueError('This request ID belongs to a different song.')
                return {'request': self._request_dict(row), 'status': row['status']}
            row = self.db.execute("SELECT * FROM requests WHERE uri=? AND status IN ('pending','sending','uncertain','queued','playing') ORDER BY created_at DESC LIMIT 1", (uri,)).fetchone()
            if row:
                return {'request': self._request_dict(row), 'status': row['status'], 'alreadyQueued': True}
            track = self.track_cache.get(uri)
        if track is None:
            track = self.client.track(uri)
        with self.lock:
            # The metadata fetch ran outside Party.lock, so check the request
            # ID and the URI again before inserting the request.
            row = self.db.execute('SELECT * FROM requests WHERE id=?', (rid,)).fetchone()
            if row:
                if row['uri'] != uri:
                    raise ValueError('This request ID belongs to a different song.')
                return {'request': self._request_dict(row), 'status': row['status']}
            row = self.db.execute("SELECT * FROM requests WHERE uri=? AND status IN ('pending','sending','uncertain','queued','playing') LIMIT 1", (uri,)).fetchone()
            if row:
                return {'request': self._request_dict(row), 'status': row['status'], 'alreadyQueued': True}
            stamp = now_ms()
            baseline = self._request_baseline(uri, self.playback if self.spotify.get('connected') is True else None)
            self.db.execute('INSERT INTO requests(id,uri,requested_by,dedication,track,status,created_at,updated_at,error,origin,request_baseline) '
                'VALUES(?,?,?,?,?,?,?,?,?,?,?)',
                (rid, uri, name, dedication, json.dumps(track, ensure_ascii=False), 'pending', stamp, stamp, None,
                 json.dumps(origin, ensure_ascii=False), json.dumps(baseline)))
            self._event('request', {**track, 'id': rid, 'requestedBy': name, 'dedication': dedication})
            self._publish()
            return {'request': self._request_dict(self.db.execute('SELECT * FROM requests WHERE id=?', (rid,)).fetchone()), 'status': 'pending'}

    def chat(self, after=0):
        with self.lock:
            if after:
                rows = self.db.execute('SELECT * FROM chat WHERE id>? AND withdrawn_at IS NULL ORDER BY id LIMIT 100', (after,)).fetchall()
            else:
                rows = self.db.execute('SELECT * FROM (SELECT * FROM chat WHERE withdrawn_at IS NULL ORDER BY id DESC LIMIT 80) ORDER BY id').fetchall()
            return {'messages': [self._chat_dict(r) for r in rows], 'dj': self._dj(),
                    'withdrawnMessageIds': self._withdrawn_ids()}

    def message(self, body, role='user', *, context=None):
        origin = self._origin(body, context)
        longest = GUEST_INPUT['message']['longest']
        text = clean(body.get('text', ''), longest + 1)
        if len(text) > longest:
            raise ValueError(f'A message can contain at most {longest} characters.')
        if not text:
            raise ValueError('Write a message first.')
        rid = clean(body.get('requestId', '') or secrets.token_hex(16), 100)
        name = 'DJ' if role == 'assistant' else clean(body.get('name', ''), GUEST_INPUT['name']['longest']) or 'Gost'
        if origin['source'] == 'test':
            role, name, text = 'test', 'TEST / ' + name, '[TEST] ' + text
        with self.lock:
            row = self.db.execute('SELECT * FROM chat WHERE request_id=?', (rid,)).fetchone()
            if row:
                previous = self._stored_origin(row)
                if (row['role'] != role or row['text'] != text
                        or previous['guestId'] != origin['guestId']
                        or previous['source'] != origin['source']):
                    raise ValueError('This message ID was already used.')
                return {'message': self._chat_dict(row)}
            self.db.execute('INSERT INTO chat(request_id,role,name,text,created_at,guest_id,origin) VALUES(?,?,?,?,?,?,?)',
                (rid, role, name, text, now_ms(), origin['guestId'] or '', json.dumps(origin, ensure_ascii=False)))
            row = self.db.execute('SELECT * FROM chat WHERE request_id=?', (rid,)).fetchone()
            item = self._chat_dict(row)
            self._event('test_message' if role == 'test' else 'chat' if role == 'user' else 'reply', item)
            self._publish()
            return {'message': item}

    def recall_message(self, body):
        guest = clean(body.get('guestId', ''), 100)
        identifier = body.get('messageId')
        if len(guest) < 8 or type(identifier) is not int or identifier < 1:
            raise ValueError('Choose your last sent message to recall.')
        with self.lock:
            row = self.db.execute("SELECT * FROM chat WHERE id=? AND guest_id=? AND role='user'",
                                  (identifier, guest)).fetchone()
            if not row:
                raise ValueError('That message does not belong to this guest.')
            result = {'recalled': {'id': row['id'], 'text': row['text'], 'requestId': row['request_id']}}
            if row['withdrawn_at']:
                return result
            latest = self.db.execute("SELECT MAX(id) FROM chat WHERE guest_id=? AND role='user' AND withdrawn_at IS NULL",
                                     (guest,)).fetchone()[0]
            if identifier != latest:
                raise ValueError('Only your latest message can be recalled.')
            if row['accepted_at'] is not None or self._message_work(identifier) is not None:
                raise ValueError('The DJ has already accepted this message for processing.')
            self.db.execute('UPDATE chat SET withdrawn_at=? WHERE id=?', (now_ms(), identifier))
            self._event('message_recalled', {'messageId': identifier})
            self._publish()
            return result

    def _description_dict(self, row):
        return {'id': row['id'], 'text': row['text'], 'status': row['status'],
                'tracks': json.loads(row['tracks']), 'note': row['note']}

    def describe_search(self, body):
        identifier = clean(body.get('requestId', ''), 100)
        guest = clean(body.get('guestId', ''), 100)
        bounds = GUEST_INPUT['description']
        text = clean(body.get('text', ''), bounds['longest'] + 1)
        if len(identifier) < 8 or len(guest) < 8 or not bounds['shortest'] <= len(text) <= bounds['longest']:
            raise ValueError(f"Describe the song in {bounds['shortest']} to {bounds['longest']} characters.")
        with self.lock:
            row = self.db.execute('SELECT * FROM search_descriptions WHERE id=?', (identifier,)).fetchone()
            if row:
                if row['guest_id'] != guest or row['text'] != text:
                    raise ValueError('This search ID belongs to another description.')
                return {'search': self._description_dict(row)}
            stamp = now_ms()
            self.db.execute('INSERT INTO search_descriptions VALUES(?,?,?,?,?,?,?,?)',
                            (identifier, guest, text, 'pending', '[]', '', stamp, stamp))
            self._event('search_description', {'id': identifier, 'text': text})
            return self.description_search(identifier)

    def description_search(self, identifier):
        with self.lock:
            row = self.db.execute('SELECT * FROM search_descriptions WHERE id=?', (clean(identifier, 100),)).fetchone()
            if not row:
                raise ValueError('Unknown song description.')
            return {'search': self._description_dict(row)}

    def _observation_failed(self, error):
        message = str(error)[:300]
        changed = self.spotify['connected'] or self.spotify.get('error') != message
        self.spotify = {'connected': False, 'error': message}
        self.playback = {'nowPlaying': None, 'queue': []}
        if changed:
            self._event('spotify', self.spotify)

    def synchronize(self):
        """Read the actual player now, without sending a transport, queue or
        reconnect command."""
        with self.lock:
            self._control_generation += 1
            try:
                observed = self.client.status()
                self._apply_observation(observed)
            except Exception as error:
                self._observation_failed(error)
                self._publish()
                raise SpotifyError(str(error), dispatched=False) from error
            self._publish()
            recent = [dict(json.loads(row['payload']), eventId=row['id'], seenAt=row['created_at'])
                      for row in self.db.execute("SELECT id,payload,created_at FROM events WHERE kind='track' ORDER BY id DESC LIMIT 200")]
            return {'state': self.snapshot(), 'observation': self.playback,
                    'recentTracks': recent, 'lastId': self.db.execute('SELECT COALESCE(MAX(id),0) FROM events').fetchone()[0]}

    def mood(self, body):
        choice = body.get('mood')
        if choice not in MOODS:
            raise ValueError('Choose one of the mood buttons.')
        guest = clean(body.get('guestId', ''), 100)
        if not guest:
            raise ValueError('A guest ID is required.')
        with self.lock:
            previous = self.mood_votes.get(guest)
            self.mood_votes[guest] = (choice, now_ms())
            if previous is None or previous[0] != choice:
                self._event('mood', {'guestId': guest, 'choice': choice, 'mood': self._mood()})
            if now_ms() > self.scene_manual_until:
                self.scene['energy'] = self._mood()['energy']
            self._publish()
            return {'mood': self._mood()}

    def cue(self, text, seconds=None):
        text = clean(text, 400)
        if not text:
            return
        cue = {'id': secrets.token_hex(6), 'text': text, 'seconds': caption_seconds(text, seconds)}
        self.caption_queue.append(cue)

    def _advance_captions(self):
        stamp = now_ms()
        current_done = not self.caption or stamp > self.caption['createdAt'] + self.caption['seconds'] * 1000
        if current_done and self.caption_queue:
            self.caption = {**self.caption_queue.popleft(), 'createdAt': stamp}
        elif current_done and self.caption:
            self.caption = None
        if stamp - self.last_auto_caption > 55000 and not self.caption_queue and self.captions:
            item = self.captions[self.caption_index % len(self.captions)]
            self.caption_index += 1
            self.last_auto_caption = stamp
            self.cue(item['text'] if isinstance(item, dict) else item)

    def _advance_show(self):
        stamp = now_ms()
        if self.scene['audioStyle'] in ('city', 'waterfall'):
            self.scene['effect'] &= ~CUBE_EFFECTS
            if stamp - self.scene['audioActStartedAt'] >= AUDIO_ACT_MS:
                self.scene['audioStyle'] = 'waterfall' if self.scene['audioStyle'] == 'city' else 'city'
                self.scene['audioActStartedAt'] = stamp
                self.set_setting('scene', self.scene)
                self._event('audio_act', {'style': self.scene['audioStyle'], 'startedAt': stamp})
        elif self.scene.get('mode') == 'auto' and stamp > self.scene_manual_until and stamp - self.last_auto_scene > 75000:
            # The automatic scene turns through combinations of the cube's
            # effects and leaves the other effects as they are.
            effects = [1, 6, 3, 0, 7, 2, 5, 4]
            self.scene['effect'] = (self.scene['effect'] & ~CUBE_EFFECTS) | (effects[self.scene_index % len(effects)] & CUBE_EFFECTS)
            self.scene_index += 1
            self.last_auto_scene = stamp
        if self.book_enabled and stamp - self.last_book > 105000:
            try:
                cards = self._book_cards()
                if cards:
                    photos = [c for c in cards if c.get('kind') == 'photo']
                    pages = [c for c in cards if c.get('kind') != 'photo']
                    self.book_index += 1
                    # The rotation shows three photographs, then one source
                    # page. The photographs and the pages keep separate
                    # positions, so a book with many pages still shows its
                    # photographs three times out of four.
                    page_turn = self.book_index % 4 == 3 and pages
                    pool = pages if page_turn else (photos or pages)
                    index = self.book_index // 4 if page_turn else self.book_index - self.book_index // 4
                    self._show_book(pool[index % len(pool)])
                self.last_book = stamp
            except (ValueError, OSError, TypeError):
                self.last_book = stamp - 90000
        if self.book_moment and stamp > self.book_moment.get('expiresAt', 0):
            self.book_moment = None

    def _command_observation(self):
        current = self.playback.get('nowPlaying') or {}
        playback = self.playback.get('playbackState') or {}
        device = playback.get('device') or {}
        return {'currentUid': current.get('uid'), 'currentUri': current.get('uri'),
                'deviceId': device.get('id'), 'observedAt': self.spotify.get('observedAt'),
                'connected': self.spotify.get('connected') is True,
                'paused': current.get('paused'), 'buffering': current.get('buffering')}

    def _new_command(self, action, body, origin):
        target = {}
        for key in ('uid', 'beforeUid', 'expectedCurrentUid', 'expectedDeviceId', 'requestId', 'uri', 'direction'):
            if isinstance(body.get(key), str):
                target[key] = body[key][:512]
        for key in ('orderedQueuedUids', 'expectedQueuedUids'):
            if isinstance(body.get(key), list):
                target[key] = [value[:512] if isinstance(value, str) else None for value in body[key][:500]]
        if type(body.get('paused')) is bool:
            target['paused'] = body['paused']
        return {'started': False, 'record': {'commandId': secrets.token_hex(16), 'action': action,
            'attribution': origin, 'target': target, 'before': self._command_observation()}}

    def _command_event(self, command, phase, *, result=None, error=None):
        if phase == 'rejected':
            dispatched = False
        elif error is not None:
            value = error.dispatched if isinstance(error, SpotifyError) else None
            dispatched = value if type(value) is bool else None
        elif isinstance(result, dict):
            value = result.get('dispatched')
            if type(value) is bool:
                dispatched = value
            elif any(result.get(key) is True for key in ('changed', 'moved', 'queued')):
                dispatched = True
            elif any(result.get(key) is False for key in ('changed', 'moved')):
                dispatched = False
            else:
                dispatched = None
        else:
            dispatched = None
        record = {**command['record'], 'phase': phase, 'dispatched': dispatched,
                  'dispatchUncertain': dispatched is None or (phase == 'error' and dispatched is True),
                  'current': self._command_observation()}
        if error is not None:
            record.update(error=str(error)[:500], errorType=type(error).__name__)
        if isinstance(result, dict):
            record['returnedStatus'] = isinstance(result.get('status'), dict)
            record['result'] = {key: result[key] for key in ('ok', 'action', 'queued', 'moved', 'changed', 'paused', 'uid', 'uri', 'requestId',
                                                           'direction', 'outcome', 'fromUid', 'toUid')
                                if key in result and type(result[key]) in (str, bool, int, float, type(None))}
        self._event('command', record)

    def _start_command(self, command):
        self._command_event(command, 'dispatch')
        command['started'] = True

    def _verified_playback_status(self, result, paused, current_uid, device_id):
        status = result.get('status') if isinstance(result, dict) else None
        valid = isinstance(status, dict)
        current = status.get('nowPlaying') if valid else None
        playback = status.get('playbackState') if valid else None
        queue = status.get('queue') if valid else None
        device = playback.get('device') if isinstance(playback, dict) else None
        stamp = now_ms()
        def fresh(value):
            return (type(value) in (int, float) and stamp - OBSERVATION_TTL_MS <= value <= stamp + 1000
                    and math.isfinite(value))
        valid = (valid and isinstance(current, dict) and isinstance(playback, dict) and isinstance(device, dict)
                 and isinstance(queue, list) and all(isinstance(item, dict) and
                     all(item.get(key) is None or isinstance(item.get(key), str) for key in ('uid', 'uri', 'source'))
                     for item in queue)
                 and current.get('uid') == current_uid and device.get('id') == device_id
                 and isinstance(current.get('uri'), str) and bool(current['uri'].strip())
                 and current.get('paused') is paused and playback.get('paused') is paused
                 and fresh(status.get('observedAt')) and fresh(current.get('observedAt')))
        if not valid:
            raise SpotifyError('The playback command did not return a fresh verified target observation.', dispatched=True)
        return status

    def _verified_skip_status(self, result, direction, current_uid, device_id):
        status = result.get('status') if isinstance(result, dict) else None
        current = status.get('nowPlaying') if isinstance(status, dict) else None
        playback = status.get('playbackState') if isinstance(status, dict) else None
        queue = status.get('queue') if isinstance(status, dict) else None
        device = playback.get('device') if isinstance(playback, dict) else None
        returned_device = result.get('device') if isinstance(result, dict) else None
        before = result.get('before') if isinstance(result, dict) else None
        dispatched_at = result.get('dispatchedAt') if isinstance(result, dict) else None
        stamp = now_ms()
        def fresh(value):
            return (type(value) in (int, float) and stamp - OBSERVATION_TTL_MS <= value <= stamp + 1000
                    and math.isfinite(value))
        def position(value):
            return type(value) in (int, float) and math.isfinite(value) and value >= 0
        # The desktop client does not have a Harmony controller, so the bridge
        # confirms a skip there against the desktop player's own state. The
        # service accepts that state only for a skip with transport 'desktop'
        # in the native mode. In that mode the service reaches the desktop
        # client over the client's own debugging connection.
        desktop = (isinstance(result, dict) and result.get('transport') == 'desktop'
                   and getattr(self.client, 'mode', None) == 'native')
        valid = (isinstance(result, dict) and result.get('ok') is True and result.get('action') == 'skip'
                 and result.get('direction') == direction and result.get('changed') is True
                 and result.get('fromUid') == current_uid
                 and ('dispatched' not in result or result['dispatched'] is True)
                 and isinstance(status, dict) and isinstance(current, dict) and isinstance(playback, dict)
                 and isinstance(device, dict) and device.get('id') == device_id
                 and isinstance(returned_device, dict) and returned_device.get('id') == device_id
                 and isinstance(before, dict) and before.get('currentUid') == current_uid
                 and before.get('deviceId') == device_id
                 and isinstance(before.get('uri'), str) and bool(before['uri'].strip())
                 and position(before.get('positionMs')) and fresh(before.get('observedAt'))
                 and before.get('clockValid') is True and before.get('buffering') is False
                 and fresh(dispatched_at) and before['observedAt'] <= dispatched_at
                 and isinstance(queue, list) and all(isinstance(item, dict) and
                     all(item.get(key) is None or isinstance(item.get(key), str) for key in ('uid', 'uri', 'source'))
                     for item in queue)
                 and isinstance(current.get('uid'), str) and bool(current['uid'].strip()) and len(current['uid']) <= 512
                 and result.get('toUid') == current['uid']
                 and isinstance(current.get('uri'), str) and bool(current['uri'].strip())
                 and type(current.get('paused')) is bool and playback.get('paused') is current['paused']
                 and playback.get('source') == ('player-api' if desktop else 'harmony')
                 and current.get('clockValid') is True and playback.get('clockValid') is True
                 and current.get('buffering') is False and playback.get('buffering') is False
                 and fresh(status.get('observedAt')) and fresh(current.get('observedAt'))
                 and dispatched_at <= status['observedAt'] and dispatched_at <= current['observedAt'])
        if valid and result.get('outcome') == 'restarted':
            progress = current.get('progressMs')
            valid = (direction == 'previous' and current['uid'] == current_uid
                     and current['uri'] == before['uri']
                     and position(progress) and before['positionMs'] - progress >= 1000
                     and progress <= max(0, status['observedAt'] - dispatched_at) + 1000)
        else:
            valid = (valid and result.get('outcome') == direction and current['uid'] != current_uid)
        if not valid:
            raise SpotifyError('The skip command did not return a fresh verified transition.', dispatched=True)
        return status

    def admin(self, action, body, *, context=None):
        origin = self._origin(body, context) if action in COMMAND_ACTIONS else None
        with self.lock:
            command = self._new_command(action, body, origin) if action in COMMAND_ACTIONS else None
            try:
                result = self._admin(action, body, context=context, command=command)
            except Exception as error:
                if command:
                    self._command_event(command, 'error' if command['started'] else 'rejected', error=error)
                raise
            if command and command['started']:
                self._command_event(command, 'returned', result=result)
            return result

    def _admin(self, action, body, *, context=None, command=None):
        with self.lock:
            if action == 'presence':
                if self._set_presence(body):
                    self._publish()
                return {'dj': self._dj()}
            work = self._prepare_work(body) if action == 'work' else None
            if action == 'configure' and 'bookEnabled' in body and not isinstance(body['bookEnabled'], bool):
                raise ValueError('bookEnabled must be true or false.')
            if action == 'move':
                uid, before_uid = body.get('uid'), body.get('beforeUid')
                expected = body.get('expectedQueuedUids')
                if not all(isinstance(value, str) and value for value in (uid, before_uid)) or uid == before_uid:
                    raise ValueError('Choose two distinct queue occurrence UIDs for the move.')
                if (not isinstance(expected, list) or len(expected) < 2
                        or not all(isinstance(value, str) and value for value in expected)
                        or len(set(expected)) != len(expected)
                        or uid not in expected or before_uid not in expected):
                    raise ValueError('Supply the complete unique explicit queue UIDs, including the moved occurrence and anchor.')
            if action == 'reorder':
                ordered, expected = body.get('orderedQueuedUids'), body.get('expectedQueuedUids')
                current_uid, device_id = body.get('expectedCurrentUid'), body.get('expectedDeviceId')
                if (not all(isinstance(value, list) for value in (ordered, expected))
                        or any(not isinstance(uid, str) or not uid or len(uid) > 512 for values in (ordered, expected) for uid in values)
                        or len(set(ordered)) != len(ordered) or len(set(expected)) != len(expected)
                        or set(ordered) != set(expected)
                        or not all(isinstance(value, str) and 0 < len(value) <= 512 for value in (current_uid, device_id))):
                    raise ValueError('Supply a unique permutation of the complete explicit queue and the expected current occurrence/device.')
            if action == 'playback':
                paused = body.get('paused')
                current_uid, device_id = body.get('expectedCurrentUid'), body.get('expectedDeviceId')
                if type(paused) is not bool or not all(isinstance(value, str) and value.strip() and len(value) <= 512
                                                       for value in (current_uid, device_id)):
                    raise ValueError('Supply paused as a boolean and the expected current occurrence/device IDs.')
            if action == 'skip':
                direction = body.get('direction')
                current_uid, device_id = body.get('expectedCurrentUid'), body.get('expectedDeviceId')
                if direction not in ('next', 'previous') or not all(isinstance(value, str) and value.strip() and len(value) <= 512
                                                                  for value in (current_uid, device_id)):
                    raise ValueError('Supply next or previous direction and the expected current occurrence/device IDs.')
            # Check the track that each command would start, before anything
            # is sent. A pause does not start a track, so it is not checked.
            if action == 'next' or (action == 'skip' and direction == 'next'):
                self._require_karaoke(action, (self.playback.get('queue') or [None])[0])
            if action == 'resume' or (action == 'playback' and paused is False):
                self._require_karaoke(action, self.playback.get('nowPlaying'))
            if action == 'skip' and direction == 'previous':
                # Spotify restarts the current track or returns to the one
                # before it, depending on how far the current one has played.
                self._require_karaoke(action, self.playback.get('nowPlaying'))
                self._require_karaoke(action, self._previous_track())
            if action == 'scene' and 'songVisual' in body:
                visual = body['songVisual']
                if visual is not None and (not isinstance(visual, dict) or set(visual) != {'trackUid', 'theme'}
                        or not isinstance(visual.get('trackUid'), str) or not 0 < len(visual['trackUid']) <= 512
                        or visual.get('theme') not in SONG_THEMES):
                    raise ValueError('songVisual must be null or {trackUid, theme} with a supported motif.')
            if action == 'resolve-search':
                search_id = clean(body.get('id', ''), 100)
                uris = body.get('uris')
                note = clean(body.get('note', ''), 500)
                if (not isinstance(uris, list) or len(uris) > 8
                        or any(not isinstance(uri, str) or not TRACK.fullmatch(uri) for uri in uris)
                        or len(set(uris)) != len(uris) or (not uris and not note)):
                    raise ValueError('Resolve a description with up to eight exact Spotify tracks or a clarification note.')
                if not self.db.execute('SELECT 1 FROM search_descriptions WHERE id=?', (search_id,)).fetchone():
                    raise ValueError('Unknown song description.')
                matches = prepare_matches(body, uris)
            read_through = body.get('readThrough')
            if read_through is not None:
                read_through = int(read_through)
            self.last_seen = now_ms()
            if read_through is not None:
                self.db.execute('UPDATE chat SET read_at=COALESCE(read_at,?) WHERE role=? AND id<=? AND withdrawn_at IS NULL', (now_ms(), 'user', read_through))
                self.db.commit()
            if action == 'heartbeat':
                result = {'dj': self._dj()}
            elif action == 'sync':
                return self.synchronize()
            elif action == 'resolve-search':
                tracks = [{**(self.track_cache.get(uri) or self.client.track(uri)),
                           **({'match': matches[uri]} if uri in matches else {})}
                          for uri in uris]
                self.db.execute("UPDATE search_descriptions SET status='resolved',tracks=?,note=?,updated_at=? WHERE id=?",
                                (json.dumps(tracks, ensure_ascii=False), note, now_ms(), search_id))
                self._event('search_resolved', {'id': search_id, 'uris': uris})
                result = self.description_search(search_id)
            elif action == 'work':
                self._save_work(work['messageIds'], work)
                self._work_changed(work['messageIds'])
                result = {'dj': self._dj()}
            elif action == 'reply':
                result = self.message(body, 'assistant', context=context)
                if body.get('caption'):
                    self.cue(body['text'], body.get('seconds'))
            elif action == 'cue':
                delivers = self._dedication_delivery(body)
                self.cue(body.get('text', ''), body.get('seconds'))
                result = {'queued': True}
                if delivers is not None and clean(body.get('text', ''), 400):
                    self._record_dedication_delivery(delivers, 'cue', clean(body.get('text', ''), 400))
            elif action == 'speak':
                delivers = self._dedication_delivery(body)
                text = clean(body.get('text', ''), 170)
                rid = clean(body.get('requestId', ''), 100)
                result = self.audio.submit(rid, text) if self.audio else {'queued': False, 'error': 'Speech is unavailable.'}
                captioned = bool(body.get('caption', True)) and bool(text)
                if captioned:
                    self.cue(text)
                # The dedication counts as delivered when it was queued for
                # speech or shown as a caption.
                if delivers is not None and (result.get('queued') is True or captioned):
                    self._record_dedication_delivery(delivers, 'speak' if result.get('queued') is True else 'cue', text)
            elif action == 'scene':
                mode = body.get('mode', self.scene['mode'])
                if mode not in ('auto', 'orbit', 'laser', 'robots', 'quiet'):
                    raise ValueError('Unknown scene.')
                style = body.get('audioStyle', self.scene['audioStyle'])
                if style not in AUDIO_STYLES:
                    raise ValueError('Choose ring, city or waterfall for audioStyle.')
                # The stage holds the range of the robots' size and applies it
                # to the value read from the state; the service stores the
                # requested number as it is.
                scale = float(body['graphicsScale']) if 'graphicsScale' in body else None
                if scale is not None and not (math.isfinite(scale) and scale > 0):
                    raise ValueError('graphicsScale is a number above 0.')
                effect = body.get('effect')
                if 'effect' in body and (type(effect) is not int or not 0 <= effect <= ALL_EFFECTS):
                    raise ValueError(f'effect is a whole number from 0 to {ALL_EFFECTS}, one bit for each effect in '
                                     'plugins/scene-effects.json.')
                self.scene.update({'mode': mode, 'energy': max(0, min(1, float(body.get('energy', self.scene['energy'])))),
                    'palette': clean(body.get('palette', self.scene['palette']), 30)})
                if 'effect' in body:
                    self.scene['effect'] = effect
                if scale is not None:
                    self.scene['graphicsScale'] = scale
                if 'songVisual' in body:
                    self.scene['songVisual'] = body['songVisual']
                if style != self.scene['audioStyle']:
                    self.scene['audioActStartedAt'] = now_ms()
                self.scene['audioStyle'] = style
                if style in ('city', 'waterfall'):
                    self.scene['effect'] &= ~CUBE_EFFECTS
                self.scene_manual_until = now_ms() + int(body.get('holdSeconds', 600)) * 1000
                self.set_setting('scene', self.scene)
                self._event('scene', self.scene)
                result = {'scene': self.scene}
            elif action == 'karaoke' and body.get('command') in ('external', 'release'):
                uri = body.get('trackUri')
                if not isinstance(uri, str) or not TRACK.fullmatch(uri) or set(body) - {'command', 'trackUri', 'title'}:
                    raise ValueError('Declare or release an external karaoke track with its exact trackUri '
                                     '(and an optional title).')
                if body['command'] == 'external':
                    title = clean(body.get('title', ''), 180) if body.get('title') is not None else ''
                    self.external_karaoke[uri] = {'title': title or None, 'declaredAt': now_ms()}
                else:
                    self.external_karaoke.pop(uri, None)
                self.set_setting('externalKaraoke', self.external_karaoke)
                self._event('karaoke', {'command': body['command'], 'trackUri': uri})
                result = {'externalKaraoke': self._karaoke_gate()}
            elif action == 'karaoke' and body.get('command') == 'stage':
                active, uri = body.get('active'), body.get('trackUri')
                if (type(active) is not bool or set(body) - {'command', 'active', 'trackUri'}
                        or (active and (not isinstance(uri, str) or not TRACK.fullmatch(uri)))):
                    raise ValueError('The stage reports active true with the trackUri it shows, or active false.')
                self.karaoke_stage = {'active': active, 'trackUri': uri if active else None, 'reportedAt': now_ms()}
                result = {'externalKaraoke': self._karaoke_gate()}
            elif action == 'karaoke':
                self.karaoke.control(body, self.snapshot()['nowPlaying'], now_ms())
                self.set_setting('karaoke', self.karaoke.saved())
                self._event('karaoke', {'command': body.get('command', 'load'),
                                       'title': self.karaoke.sheet['title'] if self.karaoke.sheet else None})
                result = {'karaoke': self.snapshot()['karaoke']}
            elif action == 'configure':
                if 'speechEnabled' in body:
                    if not isinstance(body['speechEnabled'], bool):
                        raise ValueError('speechEnabled must be true or false.')
                    self.set_setting('speechEnabled', body['speechEnabled'])
                    if self.audio:
                        self.audio.set_enabled(body['speechEnabled'])
                if 'requestUrl' in body:
                    url = clean(body['requestUrl'], 300)
                    if not url.startswith(('http://', 'https://')):
                        raise ValueError('Expected an HTTP request URL.')
                    self.request_url = url
                    self.set_setting('requestUrl', url)
                    self._write_qr()
                if 'autoJokes' in body:
                    if not isinstance(body['autoJokes'], bool):
                        raise ValueError('autoJokes must be true or false.')
                    self.set_setting('autoJokes', body['autoJokes'])
                if 'bookEnabled' in body:
                    self.set_setting('bookEnabled', body['bookEnabled'])
                    self.book_enabled = body['bookEnabled']
                    if not self.book_enabled:
                        self.book_moment = None
                result = {'requestUrl': self.request_url, 'bookEnabled': self.book_enabled,
                          'autoJokes': self.setting('autoJokes', True),
                          'speech': self.audio.snapshot() if self.audio else {'available': False, 'enabled': False}}
            elif action == 'book':
                if not self.book_enabled:
                    raise ValueError('Book and photo visuals are disabled. Enable bookEnabled to display them.')
                filename = clean(body.get('filename', ''), 200)
                step = body.get('step')
                if step not in (None, 'next', 'previous'):
                    raise ValueError('step must be next or previous.')
                cards = self._book_cards()
                named = lambda c: Path(c.get('imagePath') or c.get('path') or c.get('image') or '').name
                if filename:
                    card = next((c for c in cards if named(c) == filename), None)
                elif step:
                    # Step through the cards in the book's order, from the card
                    # on screen, or from the last card shown when the screen
                    # does not show one. With neither, next starts at the
                    # first card and previous at the last.
                    listed = [c for c in cards if named(c)]
                    names = [named(c) for c in listed]
                    current = Path((self.book_moment or {}).get('imagePath') or '').name or self.book_last_name
                    at = names.index(current) if current in names else (-1 if step == 'next' else 0)
                    card = listed[(at + (1 if step == 'next' else -1)) % len(listed)] if listed else None
                else:
                    # Without a filename, show any card other than the one on screen.
                    shown = Path((self.book_moment or {}).get('imagePath') or '').name
                    choices = [c for c in cards if named(c) and named(c) != shown] or cards
                    card = secrets.choice(choices) if choices else None
                if not card or not self._show_book(card, body.get('seconds', 35)):
                    raise ValueError('Choose a filename from book/cards.json.')
                result = {'bookMoment': self.book_moment}
            elif action == 'request':
                result = self.request(body, context=context)
            elif action == 'move':
                # The new control generation keeps a poll that started before
                # the move from overwriting the confirmed new order. The bridge
                # sends at most one queue command, and Spotify checks that
                # command against the queue's revision.
                self._control_generation += 1
                self._start_command(command)
                result = self.client.move_queue(uid, before_uid, expected)
                if not isinstance(result, dict) or not isinstance(result.get('status'), dict):
                    raise SpotifyError('The queue move did not return a verified Spotify observation.')
                self._apply_observation(result['status'])
            elif action == 'reorder':
                self._control_generation += 1
                self._start_command(command)
                result = self.client.reorder_queue(ordered, expected, current_uid, device_id)
                if not isinstance(result, dict) or not isinstance(result.get('status'), dict):
                    raise SpotifyError('The queue reorder did not return a verified Spotify observation.', dispatched=True)
                self._apply_observation(result['status'])
            elif action == 'playback':
                if paused and self.audio:
                    self.audio.interrupt()
                self._control_generation += 1
                self._start_command(command)
                result = self.client.set_paused(paused, current_uid, device_id)
                observed = self._verified_playback_status(result, paused, current_uid, device_id)
                self._apply_observation(observed)
                self._event('playback', {'action': 'setPaused', 'paused': paused})
            elif action == 'skip':
                if self.audio:
                    self.audio.interrupt()
                self._control_generation += 1
                self._start_command(command)
                try:
                    result = self.client.skip(direction, current_uid, device_id)
                except SpotifyError as error:
                    if type(error.dispatched) is bool:
                        raise
                    raise SpotifyError(str(error), dispatched=True) from error
                except Exception as error:
                    raise SpotifyError(f'The skip command could not be verified: {error}', dispatched=True) from error
                observed = self._verified_skip_status(result, direction, current_uid, device_id)
                self._apply_observation(observed)
                self._event('playback', {'action': 'skip', 'direction': direction, 'outcome': result['outcome']})
            elif action in ('next', 'pause', 'resume'):
                if self.audio and action in ('next', 'pause'):
                    self.audio.interrupt()
                # The client runs playback operations and queue writes one at a
                # time. A poll that started before this command must not
                # overwrite the command's observation, also when the dispatch
                # fails with an uncertain outcome, so the new control
                # generation makes the service discard that poll's result.
                self._control_generation += 1
                self._start_command(command)
                result = self.client.control(action)
                observed = result.get('status')
                if observed is not None:
                    self._apply_observation(observed)
                else:
                    # A fresh observation after next updates the published
                    # state, but it does not verify that the skip happened.
                    self._refresh()
                self._event('playback', {'action': action})
            else:
                raise ValueError('Unknown DJ action.')
            self._publish()
            return result

    def events(self, after=0, wait=0):
        deadline = time.monotonic() + min(max(wait, 0), 45)
        with self.changed:
            self.last_seen = now_ms()
            self.watcher_last_seen = self.last_seen
            self.watcher_deadline = monotonic_ms() + WATCHER_LEASE_MS
            if after < 0:
                after = self.db.execute('SELECT COALESCE(MAX(id),0) FROM events').fetchone()[0]
                return {'events': [], 'lastId': after, 'state': self.snapshot()}
            while True:
                rows = self.db.execute('SELECT * FROM events WHERE id>? ORDER BY id LIMIT 100', (after,)).fetchall()
                if rows or time.monotonic() >= deadline or self.stop.is_set():
                    return {'events': [{'id': r['id'], 'kind': r['kind'],
                        'payload': json.loads(r['payload']), 'createdAt': r['created_at']} for r in rows],
                        'lastId': rows[-1]['id'] if rows else after, 'state': self.snapshot()}
                self.changed.wait(deadline - time.monotonic())

    def _apply_observation(self, status):
        """Reconcile the stored requests with one Spotify observation and
        publish its events; the caller must hold self.lock."""
        connected_before = self.spotify['connected']
        previous_uri = (self.playback.get('nowPlaying') or {}).get('uri')
        self.playback = status
        # control says which connection serves the observations and the queue
        # and transport writes, and why: the client's one connection (mode)
        # serves both, the bridge reports the playback state it reads
        # (playbackState.source) and the path of its writes with the reason.
        control = status.get('control') if isinstance(status.get('control'), dict) else {}
        self.spotify = {'connected': True, 'error': None, 'mode': self.client.mode,
                        'observedAt': status.get('observedAt'),
                        'explicitQueueComplete': status.get('explicitQueueComplete') is True,
                        'control': {'connection': self.client.mode,
                                    'observations': (status.get('playbackState') or {}).get('source'),
                                    'writes': control.get('writes'), 'reason': control.get('reason')}}
        current = status.get('nowPlaying') or {}
        uri = current.get('uri', '')
        queue = status.get('queue', [])
        by_uri = {t.get('uri'): t for t in queue}
        by_uid = {t['uid']: t for t in queue if t.get('uid')}
        current_key = current.get('uid') or uri
        if uri and current_key != self.last_track:
            self.last_track = current_key
            self._event('track', current)
            if previous_uri in self.external_karaoke and previous_uri != uri:
                self.external_karaoke.pop(previous_uri)
                self.set_setting('externalKaraoke', self.external_karaoke)
                self._event('karaoke', {'command': 'played', 'trackUri': previous_uri})
        # A pending request whose recording reached Spotify another way (the
        # app's own Add to queue, DJ.md) takes that occurrence as its own, so
        # the service does not send it a second time; the loop below then
        # follows it like any queued request.
        for pending in self.db.execute("SELECT * FROM requests WHERE status='pending' ORDER BY created_at").fetchall():
            baseline = json.loads(pending['request_baseline']) if pending['request_baseline'] else None
            if baseline is not None and baseline.get('observed') is not True:
                # The request came before the service had observed Spotify, so
                # this first observation is what it had seen.
                self.db.execute('UPDATE requests SET request_baseline=? WHERE id=?',
                                (json.dumps(self._request_baseline(pending['uri'], status)), pending['id']))
                continue
            found = self._occurrence_since_request(pending, status)
            if found:
                self._take_observed_occurrence(pending, *found)
        for pending in self.db.execute("SELECT * FROM requests WHERE status IN ('queued','uncertain','playing','removed')").fetchall():
            rid = pending['id']
            track = json.loads(pending['track'])
            uid = track.get('uid')
            restoring = pending['status'] == 'removed'
            # The service marks a queued request removed when Spotify's queue
            # has left it out for at least 10 s over two or more observations,
            # and Spotify Connect can leave a song out of its queue for longer
            # than that. When the exact same occurrence (its UID) appears
            # again in the queue or as the current track, its request is
            # restored, and the service does not send another copy.
            if restoring and not (uid and (uid in by_uid or (uri and uid == current.get('uid')))):
                continue
            # Spotify may relink a catalogue URI when a track starts, so a
            # request that has the queue UID of its occurrence is matched by
            # that UID.
            observed = by_uid.get(uid) if uid else by_uri.get(pending['uri'])
            if observed is None and uid:
                same_uri = by_uri.get(pending['uri'])
                if same_uri and not same_uri.get('uid'):
                    observed = same_uri
            if not uid and observed and observed.get('uid'):
                uid = track['uid'] = observed['uid']
                self.db.execute('UPDATE requests SET track=? WHERE id=?', (json.dumps(track, ensure_ascii=False), rid))
            if uid and current.get('uid'):
                is_current = bool(uri) and uid == current['uid']
            else:
                # When the request's exact occurrence (its UID) is still in the
                # queue, the request is not the current track, even when the
                # current track has the same URI and does not have a UID.
                is_current = (bool(uri) and pending['uri'] == uri and not restoring
                              and not (uid and uid in by_uid))
            if is_current:
                if not uid and current.get('uid'):
                    track['uid'] = current['uid']
                    self.db.execute('UPDATE requests SET track=? WHERE id=?', (json.dumps(track, ensure_ascii=False), rid))
                if pending['status'] != 'playing':
                    self.db.execute("UPDATE requests SET status='playing',error=NULL,updated_at=? WHERE id=?", (now_ms(), rid))
                self.missing_requests.pop(rid, None)
            elif pending['status'] == 'playing' and uri:
                self.db.execute("UPDATE requests SET status='played',updated_at=? WHERE id=?", (now_ms(), rid))
            elif observed:
                if pending['status'] in ('uncertain', 'removed'):
                    self.db.execute("UPDATE requests SET status='queued',error=NULL,updated_at=? WHERE id=?", (now_ms(), rid))
                self.missing_requests.pop(rid, None)
            elif pending['status'] == 'queued' and status.get('explicitQueueComplete'):
                first, count = self.missing_requests.get(rid, (now_ms(), 0))
                self.missing_requests[rid] = (first, count + 1)
                if count >= 1 and now_ms() - max(first, pending['updated_at']) >= 10000:
                    self.db.execute("UPDATE requests SET status='removed',updated_at=? WHERE id=?", (now_ms(), rid))
                    self.missing_requests.pop(rid, None)
                    self._event('removed', {'id': rid, 'uri': pending['uri']})
            if restoring:
                self._event('queue_restored', {'id': rid, 'uri': pending['uri'], 'uid': uid,
                                              'status': 'playing' if is_current else 'queued'})
        self.db.commit()
        observed_current = status.get('nowPlaying')
        playing = self.db.execute("SELECT * FROM requests WHERE status='playing' ORDER BY created_at LIMIT 1").fetchone()
        if observed_current and playing:
            observed_current = {**observed_current, 'requestedUri': playing['uri'],
                'requestId': playing['id'], 'requestedBy': playing['requested_by'], 'dedication': playing['dedication']}
        if self.karaoke.observe(observed_current, self.spotify['connected'], now_ms()):
            self.set_setting('karaoke', self.karaoke.saved())
        if self.audio:
            requests = [self._request_dict(r) for r in self.db.execute(
                "SELECT * FROM requests WHERE status IN ('pending','queued','uncertain','playing') ORDER BY created_at").fetchall()]
            self.audio.observe(observed_current, requests, playback_state=status.get('playbackState'))
        self._remind_dedications(status)
        if not connected_before:
            self._event('spotify', {'connected': True, 'mode': self.client.mode})
        # Compare the observed occurrences with the previous ones, including
        # their order and duplicates. The baseline (_queue_signature) is kept
        # across disconnects, because the published queue is cleared on a
        # disconnect, and that does not mean that Spotify removed its queue.
        occurrences = [{key: item.get(key) for key in ('uid', 'uri', 'source')}
                       for item in queue]
        signature = tuple((item['uid'], item['uri'], item['source']) for item in occurrences)
        if self._queue_signature is not None and signature != self._queue_signature:
            self._event('queue_changed', {'queue': occurrences})
        self._queue_signature = signature

    def _dedication_delivery(self, body):
        """Return the request whose dedication a DJ speak or cue delivers
        (dedicationFor), or None; an unknown request is refused before the
        speak or cue runs."""
        if 'dedicationFor' not in body:
            return None
        rid = clean(body.get('dedicationFor', ''), 100)
        row = self.db.execute('SELECT * FROM requests WHERE id=?', (rid,)).fetchone()
        if not row or not row['dedication']:
            raise ValueError('dedicationFor must be the ID of a request that has a dedication.')
        return row

    def _record_dedication_delivery(self, row, via, text):
        log = json.loads(row['dedication_log'] or '{}')
        log['delivered'] = {'via': via, 'at': now_ms(), 'text': text[:400]}
        self.db.execute('UPDATE requests SET dedication_log=? WHERE id=?', (json.dumps(log, ensure_ascii=False), row['id']))
        self.db.commit()

    def _remind_dedications(self, status):
        """Remind the live DJ of a request's dedication that is not arranged:
        once when the request's occurrence is the next song (the first item
        of the observed queue) and once when it plays. A dedication counts as
        arranged when the DJ delivered it with a speak or a cue that refers to
        the request (dedicationFor), or when this service will speak or has
        spoken it for that occurrence (DedicationAudio.dedication_arranged).
        Each reminder is a 'dedication_due' event, sent at most once per
        occurrence; the request's dedication_log keeps the record."""
        current = status.get('nowPlaying') or {}
        queue = status.get('queue') or []
        upcoming = queue[0] if queue and isinstance(queue[0], dict) else {}
        checks = []
        if current.get('uid') and current.get('playing') is True:
            checks.append(('playing', current['uid']))
        if upcoming.get('uid'):
            checks.append(('next', upcoming['uid']))
        for when, uid in checks:
            for row in self.db.execute("SELECT * FROM requests WHERE status IN ('queued','playing') "
                                       "AND dedication IS NOT NULL AND dedication<>''").fetchall():
                track = json.loads(row['track'])
                if track.get('uid') != uid:
                    continue
                log = json.loads(row['dedication_log'] or '{}')
                if log.get('delivered') or when in log.get('reminded', {}).get(uid, []):
                    continue
                if self.audio and self.audio.dedication_arranged(row['id'], uid):
                    continue
                log.setdefault('reminded', {}).setdefault(uid, []).append(when)
                self.db.execute('UPDATE requests SET dedication_log=? WHERE id=?',
                                (json.dumps(log, ensure_ascii=False), row['id']))
                self._event('dedication_due', {'requestId': row['id'], 'uid': uid, 'when': when,
                                               'title': track.get('title'), 'artist': track.get('artist'),
                                               'requestedBy': row['requested_by'], 'dedication': row['dedication']})

    def _request_event_id(self, row):
        """Return the ID of the event that recorded the request's creation, or
        of the last event recorded before it; events with smaller IDs were
        recorded before the request existed."""
        for event in self.db.execute("SELECT id, payload FROM events WHERE kind='request' AND created_at>=? ORDER BY id LIMIT 50",
                                     (row['created_at'],)):
            if json.loads(event['payload']).get('id') == row['id']:
                return event['id']
        return self.db.execute('SELECT COALESCE(MAX(id),0) FROM events WHERE created_at<?', (row['created_at'],)).fetchone()[0]

    @staticmethod
    def _request_baseline(uri, observation):
        """Return the occurrences of the recording uri in an observation, the
        current track and every listed queue item, as the baseline of a new
        request; without an observation the baseline is not known yet."""
        if not isinstance(observation, dict):
            return {'observed': False}
        current = observation.get('nowPlaying') or {}
        items = [current] if current.get('uri') == uri else []
        items += [item for item in observation.get('queue', []) if isinstance(item, dict) and item.get('uri') == uri]
        return {'observed': True, 'occurrences': [[item.get('uid'), uri] for item in items]}

    def _occurrence_since_request(self, row, status):
        """Find an occurrence of a pending request's recording that appeared
        after the request was created: the current track or an explicit queue
        item of this observation, or a track recorded as current by a 'track'
        event after the request's own 'request' event. The occurrences in the
        request's baseline do not count. A request created before the service
        kept baselines takes them from the last 'track' and 'queue_changed'
        events before its 'request' event. Return (uid, place), place being
        'current', 'queue' or 'history', or None."""
        uri, boundary = row['uri'], self._request_event_id(row)
        baseline = json.loads(row['request_baseline']) if row['request_baseline'] else None
        if baseline is not None:
            if baseline.get('observed') is not True:
                return None
            seen = {tuple(pair) for pair in baseline.get('occurrences', [])}
        else:
            seen = set()
            last_track = self.db.execute("SELECT payload FROM events WHERE kind='track' AND id<? ORDER BY id DESC LIMIT 1",
                                         (boundary,)).fetchone()
            if last_track:
                item = json.loads(last_track['payload'])
                seen.add((item.get('uid'), item.get('uri')))
            last_queue = self.db.execute("SELECT payload FROM events WHERE kind='queue_changed' AND id<? ORDER BY id DESC LIMIT 1",
                                         (boundary,)).fetchone()
            if last_queue:
                seen.update((item.get('uid'), item.get('uri')) for item in json.loads(last_queue['payload']).get('queue', [])
                            if isinstance(item, dict))
        current = status.get('nowPlaying') or {}
        candidates = [(current.get('uid'), 'current')] if current.get('uri') == uri else []
        candidates += [(item.get('uid'), 'queue') for item in status.get('queue', [])
                       if isinstance(item, dict) and item.get('uri') == uri and item.get('source') == 'queue']
        for uid, place in candidates:
            if (uid, uri) not in seen:
                return uid, place
        for event in self.db.execute("SELECT payload FROM events WHERE kind='track' AND id>? ORDER BY id", (boundary,)):
            item = json.loads(event['payload'])
            if item.get('uri') == uri and (item.get('uid'), uri) not in seen:
                return item.get('uid'), 'history'
        return None

    def _take_observed_occurrence(self, row, uid, place):
        """Make an occurrence found by _occurrence_since_request the request's
        own: one in the current observation makes the request queued, as a
        confirmed addition does, and one that has already played ends it as
        played."""
        self._event('request_matched', {'id': row['id'], 'uri': row['uri'], 'uid': uid, 'place': place})
        if place == 'history':
            track = json.loads(row['track'])
            if uid:
                track['uid'] = uid
            self.db.execute("UPDATE requests SET track=?,status='played',error=NULL,updated_at=? WHERE id=?",
                            (json.dumps(track, ensure_ascii=False), now_ms(), row['id']))
        else:
            self._request_queued(row, uid)

    def _request_queued(self, row, uid):
        """Record that the request's occurrence (uid) is in Spotify's queue,
        and announce it with a 'queued' event and a caption. A confirmed
        addition by the service and an occurrence that reached Spotify another
        way both end here."""
        if uid:
            track = json.loads(row['track'])
            track['uid'] = uid
            self.db.execute('UPDATE requests SET track=? WHERE id=?', (json.dumps(track, ensure_ascii=False), row['id']))
        self.db.execute("UPDATE requests SET status='queued',error=NULL,updated_at=? WHERE id=?", (now_ms(), row['id']))
        item = self._request_dict(self.db.execute('SELECT * FROM requests WHERE id=?', (row['id'],)).fetchone())
        self._event('queued', item)
        text = f"{row['requested_by']}: {item['title']}"
        if row['dedication']:
            text += f". {row['dedication']}"
        self.cue(text)

    def _refresh(self):
        with self.lock:
            generation = self._control_generation
        try:
            status = self.client.status()
            with self.lock:
                if generation != self._control_generation:
                    return
                self._apply_observation(status)
        except Exception as error:
            with self.lock:
                if generation != self._control_generation:
                    return
                self._observation_failed(error)

    def _dispatch(self):
        with self.lock:
            if self.stop.is_set() or not self.spotify['connected'] or now_ms() < self.next_dispatch_at:
                return
            # A request for an external karaoke track that is not ready stays
            # pending, and the requests after it are sent.
            row = next((pending for pending in
                        self.db.execute("SELECT * FROM requests WHERE status='pending' ORDER BY created_at")
                        if self._karaoke_entry({'uri': pending['uri']})['ready']), None)
            if not row:
                return
            # The observation reconciles pending requests, and a poll skipped
            # for a control command leaves the last observation in place, so
            # the request is checked against it once more before it is sent.
            found = self._occurrence_since_request(row, self.playback)
            if found:
                self._take_observed_occurrence(row, *found)
                return
            self.db.execute("UPDATE requests SET status='sending',updated_at=? WHERE id=?", (now_ms(), row['id']))
            self.db.commit()
            command = self._new_command('enqueue', {'requestId': row['id'], 'uri': row['uri']}, self._stored_origin(row))
            self._start_command(command)
        try:
            result = self.client.enqueue(row['uri'], row['id'])
            if (not isinstance(result, dict) or result.get('queued') is not True
                    or result.get('uri') != row['uri'] or result.get('requestId') != row['id']
                    or not isinstance(result.get('uid'), str) or not result['uid'].strip() or len(result['uid']) > 512):
                raise SpotifyError('The queue add did not return a confirmed requested occurrence.', dispatched=True)
        except Exception as error:
            with self.lock:
                self._command_event(command, 'error', error=error)
                known_not_sent = isinstance(error, SpotifyError) and error.dispatched is False
                state = 'pending' if known_not_sent else 'uncertain'
                self.db.execute("UPDATE requests SET status=?,error=?,updated_at=? WHERE id=?",
                    (state, str(error)[:300], now_ms(), row['id']))
                self.next_dispatch_at = now_ms() + 5000 if known_not_sent else 0
                self._event('queue_retry' if known_not_sent else 'queue_uncertain',
                    {'id': row['id'], 'uri': row['uri'], 'error': str(error)[:300]})
        else:
            with self.lock:
                self._command_event(command, 'returned', result=result)
                self._request_queued(row, result['uid'])

    def run(self):
        while not self.stop.is_set():
            self._refresh()
            if self.stop.is_set():
                break
            self._dispatch()
            with self.lock:
                self._advance_captions()
                self._advance_show()
                self._publish()
            self.stop.wait(2.5)


class Handler(BaseHTTPRequestHandler):
    server_version = 'LaricsDJ/1.0'

    @property
    def party(self):
        return self.server.party

    def log_message(self, fmt, *args):
        if args and len(args) > 1 and str(args[1]).startswith(('4', '5')):
            super().log_message(fmt, *args)

    def send_json(self, value, status=200):
        data = json.dumps(value, ensure_ascii=False).encode()
        self.send_response(status)
        self.send_header('Content-Type', 'application/json; charset=utf-8')
        self.send_header('Content-Length', str(len(data)))
        self.send_header('Cache-Control', 'no-store')
        self.send_header('X-Content-Type-Options', 'nosniff')
        self.end_headers()
        try:
            self.wfile.write(data)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def authorized(self):
        token = self.headers.get('Authorization', '')
        return hmac.compare_digest(token, 'Bearer ' + self.party.admin_token)

    def request_context(self):
        return {'operatorLabel': self.headers.get('X-DJ-Operator', ''),
                'httpPeer': {'address': self.client_address[0], 'port': self.client_address[1]}}

    def file(self, base, relative):
        base = base.resolve()
        filename = (base / unquote(relative)).resolve()
        if not filename.is_relative_to(base) or not filename.is_file():
            self.send_json({'error': 'Not found.'}, 404)
            return
        data = filename.read_bytes()
        self.send_response(200)
        self.send_header('Content-Type', mimetypes.guess_type(filename.name)[0] or 'application/octet-stream')
        self.send_header('Content-Length', str(len(data)))
        self.send_header('Cache-Control', 'no-cache' if base == (ROOT / 'web').resolve() else 'public, max-age=3600')
        self.send_header('X-Content-Type-Options', 'nosniff')
        self.end_headers()
        try:
            self.wfile.write(data)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def do_GET(self):
        url = urlsplit(self.path)
        query = parse_qs(url.query)
        lyrics_request_id = None
        try:
            if url.path.startswith('/api/admin/'):
                if not self.authorized():
                    self.send_json({'error': 'DJ access required.'}, 401)
                elif url.path == '/api/admin/lyrics':
                    request = lyrics_request(url.query)
                    lyrics_request_id = request['requestId']
                    self.send_json(self.party.read_lyrics(request))
                elif url.path == '/api/admin/events':
                    self.send_json(self.party.events(int(query.get('after', ['0'])[0]), float(query.get('wait', ['0'])[0])))
                elif url.path == '/api/admin/message-info':
                    self.send_json(self.party.message_info(int(query.get('id', ['0'])[0])))
                else:
                    self.send_json({'error': 'Unknown endpoint.'}, 404)
            elif url.path == '/api/state':
                self.party.visit(query.get('guestId', [''])[0])
                self.send_json(self.party.snapshot())
            elif url.path == '/api/search':
                identifiers = parse_qs(url.query, keep_blank_values=True).get('searchId')
                if identifiers is not None and len(identifiers) != 1:
                    raise ValueError('Supply searchId exactly once.')
                search_id = search_identifier(identifiers[0]) if identifiers is not None else None
                self.party.limit(self.client_address[0], 'search', 30, 60)
                self.send_json(self.party.search(query.get('q', [''])[0], search_id=search_id))
            elif url.path == '/api/search/describe':
                self.send_json(self.party.description_search(query.get('id', [''])[0]))
            elif url.path == '/api/track':
                self.party.limit(self.client_address[0], 'track', 30, 60)
                self.send_json(self.party.lookup_track(query.get('uri', [''])[0]))
            elif url.path == '/api/chat':
                self.send_json(self.party.chat(int(query.get('after', ['0'])[0])))
            elif url.path == '/health':
                self.send_json({'ok': True, 'spotify': self.party.spotify,
                                'service': {**self.server.status(), 'handover': self.party.handover_report},
                                'lyricsAhead': self.party.lyrics_ahead_status()})
            elif url.path.startswith('/book/'):
                self.file(self.party.data / 'book', url.path[6:])
            elif url.path == '/request-qr.png':
                self.file(self.party.data, 'request-qr.png')
            else:
                self.file(ROOT / 'web', 'index.html' if url.path == '/' else url.path.lstrip('/'))
        except LyricsReadError as error:
            detail = {'error': str(error), 'code': error.code}
            if lyrics_request_id is not None:
                detail['requestId'] = lyrics_request_id
            self.send_json(detail, error.status)
        except SearchRejected as error:
            self.send_json({'tracks': [], 'searchId': error.search_id, 'error': str(error)}, error.status)
        except ValueError as error:
            self.send_json({'error': str(error)}, 400)
        except SpotifyError as error:
            self.send_json({'tracks': [], 'error': str(error)}, 503)
        except Exception as error:
            print(f'GET {url.path}: {type(error).__name__}: {error}', flush=True)
            self.send_json({'error': 'The DJ connection is recovering. Try again shortly.'}, 503)

    def do_POST(self):
        url = urlsplit(self.path)
        try:
            length = int(self.headers.get('Content-Length', '0'))
            maximum = 262144 if url.path == '/api/admin/karaoke' and self.authorized() else 16384
            if length <= 0 or length > maximum:
                raise ValueError('Invalid message size.')
            origin = self.headers.get('Origin')
            if origin and urlsplit(origin).netloc != self.headers.get('Host'):
                self.send_json({'error': 'Use the party page to send requests.'}, 403)
                return
            body = json.loads(self.rfile.read(length))
            if not isinstance(body, dict):
                raise ValueError('Expected a JSON object.')
            if url.path.startswith('/api/admin/'):
                if not self.authorized():
                    self.send_json({'error': 'DJ access required.'}, 401)
                    return
                if url.path == '/api/admin/reload':
                    result, status = request_reload(self.server, body)
                    self.send_json(result, status)
                    if status == 202:
                        self.server.shutdown()
                    return
                self.send_json(self.party.admin(url.path.rsplit('/', 1)[-1], body, context=self.request_context()))
            elif url.path == '/api/request':
                self.party.limit(self.client_address[0], 'request', 15, 60)
                self.send_json(self.party.request(body, context=self.request_context()))
            elif url.path == '/api/message':
                self.party.limit(self.client_address[0], 'message', 20, 60)
                self.party.visit(body.get('guestId', ''))
                self.send_json(self.party.message(body, context=self.request_context()))
            elif url.path == '/api/message/recall':
                self.party.limit(self.client_address[0], 'recall', 30, 60)
                self.send_json(self.party.recall_message(body))
            elif url.path == '/api/search/cancel':
                self.send_json(self.party.cancel_search(body))
            elif url.path == '/api/search/describe':
                self.party.limit(self.client_address[0], 'describe', 15, 60)
                self.send_json(self.party.describe_search(body))
            elif url.path == '/api/mood':
                self.party.limit(self.client_address[0], 'mood', 20, 60)
                self.party.visit(body.get('guestId', ''))
                self.send_json(self.party.mood(body))
            else:
                self.send_json({'error': 'Unknown endpoint.'}, 404)
        except ExternalKaraokeNotReady as error:
            self.send_json({'error': str(error), 'karaoke': error.entry, 'dispatched': False}, 409)
        except SearchRejected as error:
            self.send_json({'tracks': [], 'searchId': error.search_id, 'error': str(error)}, error.status)
        except (ValueError, TypeError) as error:
            self.send_json({'error': str(error)}, 400)
        except SpotifyError as error:
            detail = {'error': str(error)}
            if url.path in ('/api/admin/move', '/api/admin/reorder', '/api/admin/sync', '/api/admin/playback', '/api/admin/skip',
                            '/api/admin/next', '/api/admin/pause', '/api/admin/resume'):
                detail['dispatched'] = error.dispatched
            if url.path == '/api/admin/sync':
                detail['state'] = self.party.snapshot()
            self.send_json(detail, 503)
        except Exception as error:
            print(f'POST {url.path}: {type(error).__name__}: {error}', flush=True)
            self.send_json({'error': 'The DJ connection is recovering. Try again shortly.'}, 503)


# The service reloads itself through tools/pyhandover.py. The code below
# supplies pyhandover with the service's state, the work that makes a reload
# wait, and the steps that start and stop a generation.

Server = pyhandover.Server


def request_reload(server, body):
    """Reload into `script`, this file by default, unless speech has work in
    progress. That work's temporary audio files and the lowered Spotify level
    belong to this process image, so pyhandover refuses the reload until the
    work finishes."""
    if not isinstance(body, dict) or set(body) - {'script'}:
        raise ValueError('A reload takes only an optional script.')
    party = server.party
    return server.request_reload(body.get('script') or __file__, folder=party.data, state=party.handover_state,
                                 busy=party.audio.pending_work if party.audio else list)


def check_handover(path):
    state = pyhandover.decode(Path(path).read_bytes())
    with tempfile.TemporaryDirectory(prefix='booth-handover-check-') as folder:
        party = Party(folder, 0, client=SpotifyClient(), handover=state)
        report = party.handover_report
        party.db.close()
    print(json.dumps({'ok': True, **report}))


def build(args, state):
    """Build one generation's service objects, from the previous generation's
    state when there is one. When restoring that state fails, the generation
    starts without it."""
    audio = DedicationAudio(args.data)
    client = SpotifyClient(args.spotify_debug_port, args.spotify_controller)
    try:
        party = Party(args.data, args.port, client=client, audio=audio, handover=state)
    except Exception as error:
        if state is None:
            raise
        print(f'The handed-over state could not be restored, so this generation starts without it: '
              f'{type(error).__name__}: {error}', flush=True)
        party = Party(args.data, args.port, client=client, audio=audio)
    audio.start()
    return party


def start_workers(party):
    """Start a generation's threads: the Spotify state loop and the reader of
    the lines of the songs ahead (Party.run_lyrics_ahead). Both end when
    party.stop is set, and a handover waits for both (quiesce), so neither of
    them uses the party or Spotify's client after the handover."""
    workers = [threading.Thread(target=party.run, name='spotify-state', daemon=True),
               threading.Thread(target=party.run_lyrics_ahead, name='lyrics-ahead', daemon=True)]
    for worker in workers:
        worker.start()
    return workers


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--bind', default='0.0.0.0')
    parser.add_argument('--port', type=int, default=8787)
    parser.add_argument('--data', type=Path, default=DEFAULT_DATA)
    parser.add_argument('--spotify-debug-port', type=int, default=9224,
                        help="Spotify's own loopback debugging port")
    parser.add_argument('--spotify-controller', default='http://127.0.0.1:7799',
                        help='the browser controller used when that port is closed')
    parser.add_argument('--listen-fd', type=int, help=argparse.SUPPRESS)
    parser.add_argument('--handover', type=Path, help=argparse.SUPPRESS)
    parser.add_argument('--check-handover', type=Path, help=argparse.SUPPRESS)
    args = parser.parse_args()
    if args.check_handover:
        check_handover(args.check_handover)
        return
    args.data = args.data.expanduser().resolve()
    state = None
    if args.handover:
        try:
            state = pyhandover.read_once(args.handover)
        except Exception as error:
            print(f'The previous generation\'s state could not be read: {type(error).__name__}: {error}', flush=True)
    server = Server((args.bind, args.port), Handler, listen_fd=args.listen_fd, state=state)
    server.party = build(args, state)
    workers = start_workers(server.party)
    if state is None:
        print(f'LARICS / LYRICS is listening at {server.party.request_url}', flush=True)
        print(f'State: {server.party.data / "state.json"}', flush=True)
    else:
        print(f'Generation {server.generation} took over: {json.dumps(server.party.handover_report)}', flush=True)

    def quiesce():
        party = server.party
        party.stop.set()
        with party.changed:
            party.changed.notify_all()
        deadline = time.monotonic() + 30
        for worker in workers:
            worker.join(max(0, deadline - time.monotonic()))
        running = [worker.name for worker in workers if worker.is_alive()]
        return f'{", ".join(running)} did not stop within 30 s.' if running else None

    def resume():
        server.party.stop.clear()
        workers[:] = start_workers(server.party)

    def release():
        party = server.party
        if party.audio:
            party.audio.close()
        party.client.detach_for_handover()
        party.db.close()

    def rebuild(state):
        server.party = build(args, state)
        workers[:] = start_workers(server.party)

    def argv(handover, listen_fd):
        return ['--data', str(args.data), '--port', str(args.port), '--bind', args.bind,
                '--spotify-debug-port', str(args.spotify_debug_port), '--spotify-controller', args.spotify_controller,
                '--listen-fd', str(listen_fd), '--handover', str(handover)]

    try:
        server.run(quiesce=quiesce, resume=resume, release=release, rebuild=rebuild, argv=argv, folder=args.data,
                   state=lambda: server.party.handover_state(),
                   busy=lambda: server.party.audio.pending_work() if server.party.audio else [])
    except KeyboardInterrupt:
        pass
    finally:
        party = server.party
        party.stop.set()
        with party.changed:
            party.changed.notify_all()
        if party.audio:
            party.audio.close()
        for worker in workers:
            worker.join()
        party.client.close()
        server.server_close()


if __name__ == '__main__':
    main()
