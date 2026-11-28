# LARICS / LYRICS

LARICS / LYRICS is a party desk for Spotify that runs on the party laptop. It
shows a native qtra stage on the laptop's screen and serves a song request page
for the guests' phones. Guests can search Spotify's catalogue, request a track,
add a dedication, vote on the mood and talk to the live DJ. The stage reacts to
the system audio, changes its geometry, and sends a robot across the screen
with each new song and each new request. Photographs and stories from the
LARICS Spomenar can be shown on the stage as well. The DJ's guide is
[Virtual DJ](DJ.md): it describes how to keep the queue, how to respond to the
audience and how to rehearse speech and karaoke without sound.

## Start the party

From the qtra repository:

```sh
python3 booth/service/launch.py start --fullscreen
```

The command uses the request service if it is already running, and starts the
service otherwise. A service that is reloading its own code answers late, so
the command waits up to 30 seconds for it. The command then hands the party's
manifest, `stage/modules.json`, to `tools/agentctl.py up`. `agentctl up` brings
the party's modules up in the qtra host on the party's socket, and first starts
a host if one is not running on that socket. A module whose build output
contains different code from the generation loaded in the host is replaced in
the running host and comes up with its state (see
[replacing modules](docs/stage.md#replacing-modules-in-a-running-host)).
The command prints a JSON result with the guest URL (`requestUrl`), the
service's status and, under `stage.modules`, the action taken for each module:
`loaded`, `replaced` or `reused`. The guests' phones must be on a network that
can reach the laptop. Guests scan the QR code on the stage or open the printed
URL.

On the laptop, the stage keeps a sidebar for searches and chat open, 600 pixels
wide, with 29-pixel text. Press **R** to focus the Magic box at the bottom of the
sidebar. The box takes a song search or a message. Song suggestions appear over
the conversation and do not move it or the box. When you select a song, the same
box takes an optional dedication for it, and **Odustani od pjesme** returns to
the search. Enter sends the text, and Shift+Enter starts a new line. The send
button sends too, and its label tells whether it sends a message, a song or a
command: **Pošalji poruku (Enter)**, **Pošalji pjesmu (Enter)** or **Izvrši
naredbu (Enter)**. **Escape**, or the small × shown on your latest message,
takes that message back while the DJ has not yet accepted it, and puts its text
into the box; the draft that was in the box is kept, and **Vrati skicu** brings
it back. **F11** switches fullscreen on and off. The name and the dedication are optional. A message shows
two things separately: whether the DJ has read it, and the state of the DJ's
work on it. Active, waiting, blocked, completed and cancelled work each have
their own mark.

### Magic box commands

On the laptop, text that starts with `/` is a command. Typing `/` lists every
command, and the list narrows as you type; you can leave out the diacritics. The
arrow keys move the highlight, **Tab** completes the highlighted command and
**Enter** runs it. When you have typed only part of a name, or highlighted a
row, **Enter** first completes the name. The chat transcript also serves as the
commands' console: each command run appears there among the messages, with its
output and its outcome, and the notice line repeats only the failures. A command
that runs for a while goes on reporting there while you type the next one into
the box. **Up** in an empty box brings back earlier commands. `//text` sends
`/text` to the DJ as an ordinary message. The guest page on the phones does not
take commands.

| Group | Commands |
| --- | --- |
| Govor | `/posveta <tekst>`: a robot brings the dedication and the DJ speaks it over the song. `/reci <tekst>` (`/say`): the DJ speaks the text. `/govor uključi\|isključi\|stanje` turns speech on or off, or reports whether it is on. `/vic` shows a lab joke and speaks it when speech is on; `/vic uključeno\|isključeno` turns on or off the jokes that the stage tells by itself after it has been quiet for a while (the service's `autoJokes`) |
| Prizor | `/natpis <tekst>`, `/robot <ime> [poruka]`, `/dostava [poruka]`, `/odbrojavanje [sekunde] [završni tekst]` (with confetti at zero), `/slika [iduća\|prethodna\|uključi\|isključi\|stanje]` (`/foto`) and `/stihovi`. `/pravila [tekst]` lists the controller's rules, or the rules that contain the text |
| Izgled | `/scena roboti\|laseri\|orbita\|tiho\|auto`, `/stil grad\|slap\|prsten`, `/motiv <rekvizit>\|auto` (for the current song), `/energija 0–100`, `/paleta narančasta\|led`, `/veličina 10–100` (the robots' size as a percentage of their largest size; like `/energija`, it also takes a step from the current value, such as `+5` or `-`), `/efekt ništa\|sfera\|möbius\|mreža` |
| Ples | `/ples <ples>\|auto\|zadrži` switches to a dance, lets the dances take turns again, or holds the current dance. `/disko`, `/trake`, `/konga`, `/stadion`, `/kolo`, `/tramvaj` and `/matrica` each switch straight to one dance, and the turns continue from it. `/matrica zumiraj uključeno\|isključeno` turns on or off the enlarging of the matrix board's active part. `/konfeti` fires the confetti cannons from both bottom corners |
| Reprodukcija | `/pauza`, `/dalje` and `/natrag` are sent the same way as Ctrl+P, Ctrl+N and Ctrl+B: only one playback command can be pending at a time, and the command's run stays open until Spotify confirms or refuses it |
| Razgovor | `/pjesma <upit>` searches the catalogue even when the text reads like a message. `/pomoć [naredba]` lists every command in the console, or everything about one command, and completes the command's name. `/postavi` lists the modules' settings with their values, and `/postavi ključ=vrijednost` sets one of them: `govor`, `vicevi`, `slike`, `stihovi` and `zumiranje`, each `uključeno\|isključeno`. Tab completes the key and then the value |
| Konzola | `/povijest`, `/ponovi [#posao]`, `/prikaz sve\|razgovor\|konzola`, `/moduli`, `/ispiši <tekst>`, `/očisti`, `/kopiraj` |

The DJ speaks only when speech is on (`/govor uključi`) and a song is playing;
otherwise the words still appear as a caption. The commands that call the
service send the local admin token, so they work only with the service on this
laptop. The show macros (`/fešta`, `/rođendan <ime>`, `/refren`, `/val`,
`/laku-noć`, `/dron-show`) are defined in `booth/plugins/magic-commands.json`.
The stage watches that file and replaces the macros whenever the file is saved.
[The native stage reference](docs/stage.md#magic-box-commands) describes the
command registry and the file's format. The stage's shared actions go through
its discrete-event controller ([the party's controller](docs/controller.md)).
The controller's rules are in `booth/plugins/des-rules.json`, and saving that
file changes them while the stage runs.

### Speech

Speech is off in a new state directory until the DJ turns it on, and the service
keeps the setting in its database across restarts. With speech on, the service
speaks a dedication only when its audio was prepared before the requested
occurrence of the song started. The service records a dedication's state as
prepared, queued, starting, speaking, completed, failed, cancelled or missed. A
dedication whose audio was not ready when its song started, or whose song had
already played for more than 12 seconds, is recorded as missed and stays
missed: audio that is synthesized later is not spoken for that occurrence.

The mixer finds Spotify's playing stream in PulseAudio and lowers it by 10 dB
while the voice speaks. Afterwards it returns the stream to its earlier level.
The voice plays at 87% of the volume of Spotify's stream, and at most at
87% of full volume. A spoken line lasts at most 12 seconds: a longer message
stays complete on screen, and the spoken line is cut at a word boundary. A
dedication without text is not spoken.

Microsoft's neural Croatian voice `hr-HR-GabrijelaNeural` speaks the lines,
through the `edge_tts` package in the voice dependency folder. **Every
spoken text, guest dedications and `/reci` lines included, is sent to
Microsoft's online text-to-speech service.** edge_tts reaches that service
through the endpoint that Edge's Read Aloud uses. Microsoft does not offer that
endpoint as an official API, so Microsoft can change or close it at any time.
When edge_tts is missing, the network is down or the service fails, `espeak-ng`
speaks the line instead. Each line in `speech-history.json` and each
preparation in the state records the voice that spoke it (`voice`) and, after a
fallback, why the neural voice did not speak (`voiceFallback`).

Speech also uses `ffmpeg`, `pactl` and `paplay`. On this laptop, the eSpeak NG
command is unpacked under `build/party-audio-deps/` of the main checkout
(`booth/service/deps.py`) and uses the installed engine and Croatian voice
data; the service uses it when the system does not have `espeak-ng`. On another
desktop, install the ordinary eSpeak NG and PulseAudio command packages. The
public state reports `speech.available`, `speech.enabled`, `speech.voice`,
`speech.fallbackVoice` and the last result (`speech.last`).
The DJ can turn spoken dedications off or on with
`djctl.py configure --json '{"speechEnabled":false}'` (or `true`).

The voice plays on the audio output of Spotify's stream. A skip, a pause or a
change of output cancels the speech and returns Spotify's stream to its earlier
level. When someone else changes the volume of Spotify's stream meanwhile, the
mixer leaves the new volume as it is. The service records each spoken
occurrence in `speech-history.json`, so a dedication is not spoken twice across
restarts. A dedication for the song that is already playing when the service
starts is not spoken. [REHEARSAL.md](REHEARSAL.md) describes the logic tests
and the measurements of synthesis and mixing. The logic tests run on fake
playback while a guard blocks side effects, and the measurements are made on
files without playing them. A process that exits successfully, a good waveform
and a performance that someone has heard are three separate results.

### Status, reload and stop

```sh
python3 booth/service/launch.py status
python3 booth/service/launch.py reload
python3 booth/service/launch.py start --restart --fullscreen
python3 booth/service/launch.py start --request-url http://192.168.1.115:8787
python3 booth/service/launch.py stop
```

`reload` puts a change to the service's Python code into the running service.
The new code is first run once in a separate process, where it builds the
service from a copy of the current state. If that fails, the service keeps
running its current code, and the command prints the reason. Otherwise the
service finishes the requests it is serving and hands its in-memory state to the
new code: the guests, the rate limits, the searches, the DJ's presence, the
captions and the identity of the Spotify connection. It then executes the new
code in the same process, on the same listening socket. The handover takes
about a third of a second, and a guest's request that arrives meanwhile waits in
the socket's queue. While speech has work in progress (a dedication that is queued or
being spoken, or one that is being prepared or ready for a coming song), the
service refuses the reload; run it again when that work has finished. `/health`
reports the process ID and the generation, and `service.reloadError` describes
the last reload that failed after the service had accepted it.

`reload` then does the same for the window switcher that handles the stage's
Ctrl+Tab (`window_toggle.py reload`). The switcher keeps its PID, its lock and
its control socket, and the command reports its result under `windowToggle`.
The switcher's Ctrl+Tab and F11 grabs belong to its X connection, so the next
generation grabs the keys on the Spotify windows again on its first refresh, as
soon as it runs.

`stop` stops the request service and releases its connection to Spotify. The
qtra host keeps rendering, and other modules may be loaded in it as well. The
service keeps requests, chat and settings in SQLite, so a restart keeps them
too. `--service-only` starts the request service and its page without the qtra
stage. `--data` and `--port` select another state directory and HTTP port.

### Prerequisites

Spotify should already be open on the desktop device that plays the music.
Leave it playing or paused as it is. The service first tries Spotify's own
debugging endpoint on the loopback port 9224. To open that endpoint, quit
Spotify normally and start it again with:

```sh
spotify --remote-debugging-port=9224 --remote-debugging-address=127.0.0.1
```

When that endpoint is not available, the service controls Spotify through a
signed-in Spotify tab in the browser, attached through the CDP daemon at
`http://127.0.0.1:7799`. Spotify Connect then goes on controlling the playback
device that is active. A search moves this tab to Spotify's ordinary search
results. Keep the tab signed in and the CDP daemon running while the service
controls Spotify this way. `spotify.mode` in the state is `native` for the
debugging endpoint and `native-via-web-controller` for the browser tab.

The service's bridge to Spotify (`booth/service/spotify_bridge.js`) finds the
React service registry of the running Spotify application and uses its
PlayerAPI. A Spotify update can change these internals. The guest page shows
when the connection has failed, and the service keeps the queued requests while
it reconnects. Reading Spotify's state does not open a controller tab; when
recovery needs one, follow the setup procedure in
[Spotify transport](docs/spotify-transport.md).

Install the Python dependencies once per clone, into `build/party-deps` and
`build/party-voice-deps` of the clone's main checkout (git ignores `build/`):

```sh
python3 -m pip install --target build/party-deps -r booth/service/requirements.txt
python3 -m pip install --target build/party-voice-deps -r booth/service/voice-requirements.txt
```

The second folder holds `edge_tts` for the neural voice, together with its
dependencies. Only the edge_tts process has that folder on its import path, so its
packages do not replace the system's packages or the service's own.

`booth/service/deps.py` defines where both folders are, and every worktree of
the clone uses the folders of the main checkout. `launch.py` puts
`build/party-deps` on the service's import path, the window toggle helper and
the Spotify reconnect helper put it on their own, and the booth's ctest entries
put it on their tests' import path. The environment variables
`BOOTH_PYTHON_DEPS` and `BOOTH_VOICE_DEPS` select other folders.
[booth/docs/stage.md](docs/stage.md) describes how to build the native modules.
The stage needs the system's audio monitor and Qt's QtNetwork module.

## Working the desk

`booth/dj.py` provides fresh status, full queue, guarded ordering, request
and event-watching workflows. `djctl.py` remains the low-level API entry. Both
read the local admin token and call the running service. The guest
page receives the public state and chat only. `dj.llm` reports the live agent's
explicitly renewed 30-120 second presence lease; `dj.watcher` reports event
polling separately. Polling, ordinary admin actions and work records do not renew
agent availability. The native and web badges expire the lease locally even
when updates stop or the state file remains unchanged. A service restart clears
the in-memory leases. See the [Virtual DJ presence commands](DJ.md#stay-present-and-respond-quickly).

```sh
python3 booth/service/djctl.py events --after 0 --wait 25
python3 booth/service/djctl.py state
python3 booth/service/djctl.py search 'Dino Dvornik'
python3 booth/service/djctl.py reply --json '{"requestId":"dj-welcome-001","text":"Tu sam. Što se sluša?","caption":true}'
python3 booth/service/djctl.py cue 'Robot je upravo zatražio još jedan refren.'
python3 booth/service/djctl.py speak --json '{"requestId":"spoken-dedication-001","text":"Ova je za cijelu ekipu."}'
python3 booth/service/djctl.py scene --json '{"mode":"auto","effect":3,"energy":0.75,"holdSeconds":180}'
python3 booth/service/djctl.py book --json '{"filename":"p0319-robot-drummer-photo.jpg","seconds":35}'
```

After each event read, carry `lastId` into the next `--after`. Events include
guest messages, requests, successful queue additions, mood votes and track
changes. A reply can include `readThrough` with the guest chat message ID. Its
`requestId` makes a repeated submission return the same message. `caption:true`
also schedules the reply on the native screen.

Record what is actually happening to a guest request:

```sh
python3 booth/dj.py work active 93 --summary 'Checking the requested transition'
python3 booth/dj.py work waiting 93 --summary 'Waiting for native review'
python3 booth/dj.py work completed 93 --outcome 'The change is deployed' --evidence 'Actual commit and deployment observation'
```

The authenticated `POST /api/admin/work` accepts `messageIds`, `state`, `summary`,
`outcome`, `evidence` and optional `leaseSeconds`. The batch is validated before
any change. `completed` requires an outcome and evidence; `cancelled` requires a
reason. Durable records survive restart and appear in each chat row's `work`
and the `dj.messageWork` map, so old displayed messages can update without new
chat text. Active lease expiry yields `effectiveState:unconfirmed`, retaining
the stored work. Read receipts, acceptance and completion remain distinct.

New submissions retain caller-declared `source` (`native`, `web`, `api`, `test`),
guest ID and actual HTTP peer privately. Public chat exposes safe source labels
and separate `acceptedAt`/`readAt` timestamps. `booth/dj.py message-info ID`
reads the authenticated detail. Explicit test submissions use `role:test` and
`test_message` events. Legacy origin is unknown. Control-command events record
dispatch and returned/error outcomes, including the operator label and observed
occurrence/device; set `--operator` for the current operator.

To request a track as DJ, first search for it, then use its exact returned URI:

```sh
python3 booth/service/djctl.py request --json '{"requestId":"dj-dino-001","uri":"spotify:track:704GJCYwhZ8w3xsbXXqrMC","requestedBy":"DJ","dedication":"Za ekipu koja je došla samo na jednu."}'
```

`next`, `pause` and `resume` remain low-level controls. The native play/pause
button uses authenticated `playback` with an explicit desired `paused` boolean,
`expectedCurrentUid` and `expectedDeviceId`; the bridge rechecks and verifies the
actual state around one command. The UI never retries an uncertain control.

Authenticated `POST /api/admin/skip` accepts `direction:"next"|"previous"`,
`expectedCurrentUid` and `expectedDeviceId`. The bridge checks the fresh current
occurrence and device before dispatching one navigation command. A verified
response has `ok:true`, `action:"skip"`, the requested `direction`, `changed:true`,
`outcome:"next"|"previous"|"restarted"`, `fromUid`, `toUid`, `device`, the
pre-command `before` observation, mandatory `dispatchedAt` and fresh `status`.
Next/previous outcomes identify a different occurrence. A restarted
outcome retains the occurrence and verifies a backwards jump near the beginning
using valid playback clocks. Stale preconditions are rejected before dispatch.
An unverified or lost result remains uncertain, leaves the published observation
unchanged and never triggers another write; inspect fresh state before deciding
on another action.

Request additions append to its explicit queue. Existing Spotify queue entries
appear alongside guest requests. A guest's repeated click retains the same request ID; active
requests for the same URI share a queue entry.

The native scene modes are `auto`, `orbit`, `laser`, `robots` and `quiet`.
`energy` ranges from 0 to 1. `effect` selects the existing qtra geometry:

| Effect | Geometry |
| ---: | --- |
| 0 | Audio-driven cube |
| 1 | Orbiting sphere |
| 2 | Möbius ribbon |
| 3 | Sphere and ribbon |
| 4 | Wireframe cube |
| 5 | Sphere and wireframe |
| 6 | Ribbon and wireframe |
| 7 | Sphere, ribbon and wireframe |

The audio composition is selected independently with `scene.audioStyle`:
`city` draws a spectrum skyline, `waterfall` draws flowing spectral history,
and `ring` retains the original circular show. The audio module follows this
field from the same state file without restarting capture. Start a new act with:

```sh
python3 booth/service/djctl.py scene --json '{"audioStyle":"city","mode":"laser","energy":0.8}'
```

City and waterfall alternate every 10 minutes. Their start time persists across
service restarts; palette and energy changes keep the existing schedule. An
overdue act changes once on recovery. Selecting a different style starts a fresh
period. Linear acts keep legacy sphere/ribbon geometry off (`effect:0`).
See [docs/audio-acts.md](../docs/audio-acts.md) for native controls and rendering.

In ring mode, automatic geometry changes run every 75 seconds outside a manual hold. Book
rotation runs every 105 seconds, with three original photographs for each page
preview. The service rereads the catalog on every rotation. Captions have IDs
and reading time proportional to their length, and incoming lines wait for the
current line to finish.

## Current-track lyrics

Press **Ctrl+L** for the native LYRICS view of the current Spotify occurrence.
The stage reads the lines in the background as each song is confirmed, so the
view shows them at once. The read uses the actual current track URI, queue UID and playback device from
the observed player state. A requested catalogue URI may differ after relinking;
use the actual URI for this read.

Clients call `GET /api/admin/lyrics` with `Authorization: Bearer <admin-token>`
and only these URL-encoded query fields, each supplied exactly once:

| Field | Value |
| --- | --- |
| `requestId` | Reader-local generation token, 8-128 ASCII letters/digits or `._:-`, starting with a letter or digit |
| `expectedCurrentUid` | Exact current queue occurrence UID |
| `expectedUri` | Actual current Spotify track URI |
| `expectedDeviceId` | Exact current playback device ID |

The service reads the lines of the songs ahead before they start: the first
`SONGS_AHEAD` (four) distinct recordings in the queue, the next song and those
three skips in a row reach, by their URI (`booth/service/server.py`,
`Party.songs_ahead` and `Party.read_lyrics_ahead`, on a thread of its own). It
publishes the same set in its state as `ahead` (each song's `uri`, `uid` and
`artUrl`), and the stage reads exactly those songs' covers. It keeps each answer by that
URI, with the song playing's, and drops the rest as the queue moves, so it holds
at most five answers. A read that fails waits a minute before it is tried
again. Such a read names a recording, `{uri}`, and Spotify's client reads it by
the track's URI without checking what plays (`booth/service/spotify_lyrics.js`);
its answer names only the recording. When a client asks for the song playing,
the service first checks the occurrence as below, then attaches the answer kept
for its URI (`lyrics.attach`), which refuses an answer read for another
recording. Only without a kept answer does it read the provider then. So a new
song's lines are answered at once. `/health` reports `lyricsAhead`: the bound, each kept
recording with its answer's availability, timing and line count (never the
text), and the recordings whose read failed.

A successful response echoes `requestId` and `target:{uid,uri,deviceId}`, then
returns `availability:"ready"|"unavailable"|"instrumental"`, `timing:"line"|"none"`,
`provider:{name,attribution,sourceUrl}|null`, `lines:[{text,startMs}]` and an
optional `reason`. Each line has string text and a numeric millisecond start or
`null`. The request ID belongs to that reader; a later request from another
reader does not supersede it. Consumers discard responses for their own older
generation or a changed target.

For the observed native `LINE_SYNCED` and `SYLLABLE_SYNCED` source values,
`timing:"line"` preserves the supplied line starts. Other source sync values
yield static text with `timing:"none"` and null starts. The response supplies no
invented line ends or syllable timings. Provider attribution follows the source;
the source URL is nullable. A missing capability or a source 404 produces
`availability:"unavailable"`. The envelope reserves `instrumental` for an
explicit source indication; the current adapter has no observed instrumental
flag and does not emit that state.

| HTTP result | Meaning |
| --- | --- |
| `400` | Malformed or repeated query fields |
| `401` | Missing or invalid Bearer token |
| `409 stale_target` | The occurrence, device or control generation changed, or the observation became stale |
| `503 lyrics_read_failed` | The bounded source read failed or its connected client changed |

The service uses the same connected native client and RequestBuilder, with a
bounded begin/poll read and exact UID/URI/device checks before and after it.
The current occurrence comes from Harmony's state. The desktop client has no
Harmony; over Spotify's own debugging connection (`mode` is `native`) the read
takes it from that client's own PlayerAPI state instead, the same state its
observations use.
Service freshness and control-generation checks reject results that no longer
belong to the current observation. Reading lyrics preserves the connection,
navigation, transport and queue, does not renew agent presence, and leaves
public state, persisted settings and the manual karaoke sheet unchanged.

## Karaoke

The native karaoke layer consumes a timed syllable sheet through `state.karaoke`.
Load a UTF-8 JSON sheet with the DJ token; a sheet can be up to 256 KiB. Text
fragments include their own spaces, so highlighting never changes the text layout.
All cue intervals are absolute milliseconds from the beginning of the recording.
Use the lyrics and timing file supplied for the selected performance.

```sh
python3 booth/service/djctl.py karaoke --file /path/to/timed-song.json
python3 booth/service/djctl.py karaoke --json '{"command":"offset","offsetMs":250}'
python3 booth/service/djctl.py karaoke --json '{"command":"stop"}'
```

A short original fixture illustrates the format:

```json
{
  "command": "load",
  "title": "Roboti pjevaju",
  "source": "manual",
  "durationMs": 5000,
  "lines": [{"syllables": [
    {"text": "Ro", "startMs": 1000, "endMs": 1400},
    {"text": "bo", "startMs": 1400, "endMs": 1800},
    {"text": "ti ", "startMs": 1800, "endMs": 2200},
    {"text": "pje", "startMs": 2400, "endMs": 2800},
    {"text": "va", "startMs": 2800, "endMs": 3200},
    {"text": "ju.", "startMs": 3200, "endMs": 3800}
  ]}]
}
```

For Spotify, set `source:"spotify"`, `trackUri` to the exact selected recording,
and `durationMs` to its duration. The sheet waits for that recording, follows
Spotify's play/pause and seek position, and returns to waiting when another song
starts. Loading during the song binds its queue occurrence, including catalogue
relinking. A preloaded request can match the service's `requestedUri`. A positive
`offsetMs` advances the lyric cues; a negative value delays them.

For an external recording, `source:"manual"` provides `start`, `pause`, `resume`
and `seek` commands; `seek` takes `positionMs`. It starts paused unless
`autoplay:true` is supplied. Sheets and transport anchors persist in SQLite.
An invalid replacement leaves the loaded sheet intact.

The renderer receives `status`, `positionMs`, `sampledAt`, `clockState` and
`clockValidUntil`. Position already includes the offset; interpolate only while
status is `playing`, capping elapsed time at the source observation's fixed
ten-second deadline. Repeated snapshot reads never extend that deadline.
The position anchor can be negative before a delayed lyric start; clamp to the
display range only after interpolation, so the note holds until that start.
`waiting`, `paused`, `held` and `finished` hold the note. Cue text and bounds stay fixed
while the note and highlight progress through each syllable.

### External karaoke tracks

Every track can show its source lyrics ([Current-track lyrics](#current-track-lyrics)).
An external karaoke track is one sung from a timing file an agent prepares and
loads, as above. Declare it as soon as a guest asks for it, before the file
exists:

```sh
python3 booth/service/djctl.py karaoke --json '{"command":"external","trackUri":"spotify:track:…","title":"Rasputin"}'
python3 booth/service/djctl.py karaoke --json '{"command":"release","trackUri":"spotify:track:…"}'
```

A declared track, and the track a loaded Spotify timing file belongs to, may enter
the Spotify queue or start only when the timing file for that exact recording
(and occurrence, once bound) is loaded and the stage reports showing its karaoke.
Until then the service keeps its request pending while later requests go on, and
refuses at once a next, skip, previous or resume that would start it: HTTP 409
with `dispatched:false` and the missing conditions, `timing` and `stage`. A pause
is never held. A declared track is released once it has played, or with `release`.

`state.externalKaraoke` publishes the gate: `next`, `current` and `previous` (the
tracks those commands would start, each with `external`, `ready` and `missing`),
`tracks` (the external karaoke tracks with their held requests) and `stage` (the
stage's last report and whether it still counts). The stage reports with
`{"command":"stage","active":true,"trackUri":…}` at least every 10 seconds while
it shows a timing file, and `active:false` when it stops; a report older than 30
seconds does not count.

## State and recovery

Runtime data lives in `~/.local/state/larics-dj/`:

| File | Purpose |
| --- | --- |
| `state.json` | Atomically replaced state for the native stage |
| `party.sqlite3` | Requests, chat, events and settings |
| `speech-history.json`, `speech/` | Spoken occurrence history and prepared voice files |
| `admin-token` | Local DJ control token; `booth/service/state_dir.py` names it, and `state.json` gives its path as `adminTokenFile` |
| `request-qr.png` | Generated guest URL QR |
| `server.pid`, `server.log` | Request service process and diagnostics |
| `qtra.pid`, `qtra-host.json`, `qtra.log` | The native host the stage runs in, its socket and its output |
| `qtra-stash.json` | The host's persisted stash entries, the stage modules' handovers among them, which a host started after a crash takes back |
| `book/cards.json` | Source-linked photographs and page previews |

Requests move from `pending` to `sending` to `queued`, then `playing` and
`played`. The stored Spotify queue UID follows that same occurrence if Spotify
substitutes another catalogue URI during playback; the guest page also receives
the original requested URI. A failure known to occur before dispatch returns the request to
`pending`. A connection loss during a write produces `uncertain`; the service
reconciles it against the actual Spotify queue instead of dispatching it twice.
An item removed in Spotify is released after repeated complete queue observations
and a ten-second grace period. It can then be requested again. If Spotify later
shows that exact stored queue UID again, the original request returns to `queued`
or `playing` and emits `queue_restored`; no new copy is dispatched. A matching song
URI with a different or missing UID does not restore a removed request.

If an uncertain item remains absent, inspect the native Spotify queue and the
service log. The interface keeps its checking status so the DJ can resolve the
actual outcome before attempting another addition. Restarting does not erase
this state.

The request server listens on the local network. The intended deployment is the
party laptop and its guest network. The browser controller and qtra socket use
loopback and the user's runtime directory respectively.

If Spotify control disconnects, the service clears the observed current track
and external queue until a fresh observation arrives. It preserves guest requests
for reconciliation. Guest chat rejects a message longer than the service's bound
without silently truncating it. The service states what it takes from a guest
once, in `booth/service/limits.py` (message, description, name, dedication and
search lengths), enforces it, and publishes it in its state as
`limits.guestInput`; the native desk and the guest page take their bounds from
there and keep none of their own.

## Verification and source context

```sh
ctest --test-dir build/release -R booth-service-tests --output-on-failure
ctest --test-dir build/release -R booth-stage-tests --output-on-failure
node --check booth/service/web/app.js
node --check booth/service/spotify_bridge.js
```

Backend tests exercise request idempotency, concurrent metadata lookup, dispatch
recovery, queue removal, and chat deduplication. Native integration tests exercise
actual Qt widgets, caption timing, scene changes and state recovery. Guest
browser checks covered real search artwork, a real Spotify queue addition,
two-way chat, stale-response handling and the phone layout.

[BOOK.md](BOOK.md) records the fully ingested Spomenar edition, source links,
page mapping, selected photographs and music cues. The procedural robot motion
comes from the Spomenar viewer in `overleaf-workshop` at 7038b0c, especially
`views/pdf-viewer/src/common/prefetch-robots.ts`, `robot-dialogue.ts`,
`robot-screen-scale.ts` and `robot-structure.ts`. The native timing and comic
direction also draw on qtra's `soliloquy_intermission.cpp` and the original
Claude session 7041d14e-f0f1-4ff8-8ea6-47f6e1c84d75, including its dramaturg review.
