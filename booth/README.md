# LARICS / LYRICS

A local party desk for Spotify, with a native qtra show and a phone-friendly song
request page. Guests can search the actual Spotify catalogue, request a track,
add a dedication, vote on the mood, and talk to the live DJ. The native display
reacts to system audio, changes its geometry and introduces robot deliveries.
Photographs and stories from the LARICS Spomenar are an optional visual source.
The reusable operator entry is [Virtual DJ](DJ.md), with
queue workflows, audience guidance and silent performance rehearsals.

## Start the party

From the qtra repository:

```sh
python3 booth/service/launch.py start --fullscreen
```

The command reuses the running service, waiting up to 30 seconds for it to
answer while it reloads its own code, and brings the party's modules up in
the qtra host on its socket through `tools/agentctl.py up` with the party's
manifest, `stage/modules.json`, starting a host when none runs there. A module
whose build output changed since it was loaded is replaced in the running host
and comes up with its state (see
[replacing modules](docs/stage.md#replacing-modules-in-a-running-host)).
Its JSON result gives the guest URL, service status and, under `stage.modules`,
what was done with each module: `loaded`, `replaced` or `reused`.
Phones must be on a network that can reach the laptop. Scan the QR on the display, or open the printed URL.

The laptop keeps its 600-pixel search and chat sidebar open, with 29-pixel text.
Press **R** to focus the bottom Magic box, which accepts song searches or messages.
Suggestions float over the conversation without moving it or the composer.
Selecting a song turns that same box into an optional dedication; Cancel restores
the search. Enter sends, and Shift+Enter adds a line. The labelled button also
sends. **Escape** or the small × recalls the latest own message before acceptance;
another draft is preserved. **F11** toggles fullscreen. A name and song dedication
are optional. Read receipts and work outcomes are separate: active, waiting,
blocked, completed and cancelled work have their own indicators.

### Magic box commands

On the laptop, text that starts with `/` is a command. Typing `/` lists every
command, filtered as you type; diacritics are optional, the arrows move the
highlight, **Tab** completes and **Enter** runs. A partial name or a highlighted
row completes first. The transcript is also the commands' console: every run
appears there between the messages, with its output and outcome, and the notice
repeats only failures. A command that keeps working continues there while the
box takes the next one. **Up** in an empty box recalls earlier commands.
`//text` sends `/text` to the DJ as an ordinary message. The phone page has no
commands.

| Group | Commands |
| --- | --- |
| Govor | `/posveta <tekst>`: a robot brings the dedication and the DJ speaks it over the song. `/reci <tekst>` (`/say`): speech. `/govor uključi\|isključi\|stanje`. `/vic`: a lab joke, spoken when speech is on; `/vic uključeno\|isključeno` switches the stage's own jokes when it has been quiet (the service's `autoJokes`) |
| Prizor | `/natpis <tekst>`, `/robot <ime> [poruka]`, `/dostava [poruka]`, `/odbrojavanje [sekunde] [završni tekst]` (confetti at zero), `/slika [iduća\|prethodna\|uključi\|isključi\|stanje]` (`/foto`), `/stihovi`, `/pravila [tekst]` (the controller's rules) |
| Izgled | `/scena roboti\|laseri\|orbita\|tiho\|auto`, `/stil grad\|slap\|prsten`, `/motiv <rekvizit>\|auto` (for the current song), `/energija 0–100`, `/paleta narančasta\|led`, `/veličina 10–100` (the robots' share of their largest size; like `/energija` it also takes a step from the value now, such as `+5` or `-`), `/efekt ništa\|sfera\|möbius\|mreža` |
| Ples | `/ples <ples>\|auto\|zadrži`, the direct jumps `/disko`, `/trake`, `/konga`, `/stadion`, `/kolo`, `/tramvaj`, `/matrica`, `/matrica zumiraj uključeno\|isključeno` (the matrix board's enlarging), and `/konfeti` |
| Reprodukcija | `/pauza`, `/dalje`, `/natrag`, with the same guards as Ctrl+P, Ctrl+N and Ctrl+B |
| Razgovor | `/pjesma <upit>` searches the catalogue even when the text reads like a message; `/pomoć [naredba]` lists every command, or everything about one, in the console, and completes the command's name; `/postavi` lists the modules' settings with their values, and `/postavi ključ=vrijednost` sets one: `govor`, `vicevi`, `slike`, `stihovi` and `zumiranje`, each `uključeno\|isključeno`, with Tab completing the key and then the value |
| Konzola | `/povijest`, `/ponovi [#posao]`, `/prikaz sve\|razgovor\|konzola`, `/moduli`, `/ispiši <tekst>`, `/očisti`, `/kopiraj` |

Speech needs `/govor uključi` and a playing song; without them the words still
appear as a caption. Service commands use the local admin token, so they work
only against the service on this laptop. The show macros (`/fešta`,
`/rođendan <ime>`, `/refren`, `/val`, `/laku-noć`, `/dron-show`) come from
`booth/plugins/magic-commands.json`; editing that file changes them
immediately. See [the native stage reference](docs/stage.md#magic-box-commands)
for the registry and the file format. The stage's shared actions go through its
discrete-event controller, whose rules change while the stage runs when
`booth/plugins/des-rules.json` is saved ([the party's controller](docs/controller.md)).

Speech is disabled on new installs until deliberately configured for a session.
When enabled, a nonempty dedication must be prepared before its exact requested
occurrence starts. Its lifecycle distinguishes prepared, queued, starting,
speaking, completed, failed, cancelled and missed work. A missed opening remains
missed; late synthesis does not revive the old dedication.

The mixer follows the actual Spotify stream, ducks it by 10 dB, and restores its
owned level after the phrase. Speech volume follows the original stream level
and is capped below full volume. Speech lasts at most 12 seconds; long messages
remain complete on screen and are shortened at word boundaries for speech.
Empty dedications stay silent.

Speech is spoken by Microsoft's neural Croatian voice `hr-HR-GabrijelaNeural`,
through the `edge_tts` package in the voice dependency folder. **Every
spoken text, guest dedications and `/reci` lines included, is sent to
Microsoft's online text-to-speech service.** edge_tts reaches it through the
service behind Edge's Read Aloud, which is not an official API, so Microsoft can
change or close it at any time. When edge_tts is missing, the network is down
or the service fails, `espeak-ng` speaks the line instead. Each line in
`speech-history.json` and each preparation in the state names its voice
(`voice`) and, after a fallback, why the neural voice did not speak
(`voiceFallback`).

Speech also uses `ffmpeg`, `pactl` and `paplay`. On this laptop, the eSpeak NG
command is unpacked under `build/party-audio-deps/` of the main checkout
(`booth/service/deps.py`) and uses the installed engine and Croatian voice
data. On another desktop, install the normal eSpeak NG and PulseAudio command
packages. Public state reports `speech.available`, `speech.enabled`,
`speech.voice`, `speech.fallbackVoice` and the last result.
The DJ can turn spoken dedications off or on with
`djctl.py configure --json '{"speechEnabled":false}'` (or `true`).

The mixer follows the actual native Spotify stream and uses the same audio
output. A song skip, pause or output change cancels speech and returns the owned
stream level. A newer host volume change takes precedence. Persistent occurrence
history prevents duplicate speech across restarts; the song already playing at
startup stays silent. See [REHEARSAL.md](REHEARSAL.md) for guarded
logic tests and actual file-only synthesis/mix measurements. Successful process
completion, waveform quality and an observed audible performance are separate
results.

```sh
python3 booth/service/launch.py status
python3 booth/service/launch.py reload
python3 booth/service/launch.py start --restart --fullscreen
python3 booth/service/launch.py start --request-url http://192.168.1.115:8787
python3 booth/service/launch.py stop
```

`reload` puts a change to the service's Python code into the running service.
The new code first runs once on a copy of the current state, in a separate
process; if it cannot take over, the service keeps its current code and the
command prints why. Otherwise the service finishes the requests it is serving,
hands its in-memory state (guests, rate limits, searches, the DJ's presence,
captions, the Spotify connection's identity) to the new code and executes it
in the same process, on the same listening socket. Guests' requests wait for
the third of a second this takes. While a dedication is being prepared or
spoken, the service refuses the reload until it finishes. `/health` reports
the process, its generation and the last refused reload.

`reload` then does the same for the window switcher that answers the stage's
Ctrl+Tab (`window_toggle.py reload`), on its PID, lock and control socket; its
result is under `windowToggle`. Its Ctrl+Tab and F11 grabs belong to its X
connection, so the next generation grabs the Spotify windows again within a
second.

`stop` stops the request service and releases its Spotify control connection.
The qtra host keeps rendering; it may also contain other loaded modules. A
restart preserves requests, chat and settings in SQLite. `--service-only`
starts the request page without opening qtra. `--data` and `--port` select an
alternative state directory and HTTP port.

### Prerequisites

Spotify should already be open on the intended desktop device; preserve its
current play/pause state. The service
prefers Spotify's own loopback debugging endpoint at port 9224. To enable it,
quit Spotify normally and reopen it with:

```sh
spotify --remote-debugging-port=9224 --remote-debugging-address=127.0.0.1
```

When that endpoint is unavailable, the service uses a signed-in Spotify browser
tab through the existing CDP daemon at `http://127.0.0.1:7799`. Spotify Connect
continues controlling the currently active playback device. Search navigates
this controller tab to Spotify's normal search results. Keep the tab signed in
and keep the CDP daemon available while this fallback is in use. The state
reports `spotify.mode` as `native` or `native-via-web-controller`.

The controller discovers the running Spotify application's React service
registry and uses its PlayerAPI. These application internals can change with a
Spotify update. A failed connection is shown in the guest interface; queued
requests are retained while the service reconnects. An ordinary observation
does not create a controller tab. Use the explicit setup procedure in
[Spotify transport](docs/spotify-transport.md) when recovery needs one.

Install the Python dependencies once per clone, into the ignored
`build/party-deps` and `build/party-voice-deps` of its main checkout:

```sh
python3 -m pip install --target build/party-deps -r booth/service/requirements.txt
python3 -m pip install --target build/party-voice-deps -r booth/service/voice-requirements.txt
```

The second folder holds the neural voice's `edge_tts` and its packages. Only the
edge_tts process gets it on its import path, so they never take the place of
the system's packages or the service's own.

`booth/service/deps.py` names both folders, and every worktree of the clone
uses them: `launch.py` puts `build/party-deps` on the service's import path, the window toggle helper
and the Spotify reconnect helper on their own, and the booth's ctest entries on
their tests'. `BOOTH_PYTHON_DEPS` and `BOOTH_VOICE_DEPS` name other folders. To build
the native modules, use the instructions in
[booth/docs/stage.md](docs/stage.md). The show uses the existing
system audio monitor and QtNetwork support.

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
