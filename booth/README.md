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
it back. **F11** switches fullscreen on and off. The name and the dedication are
optional. A message shows two things separately: whether the DJ has read it, and
the state of the DJ's work on it. Active, waiting, blocked, completed and
cancelled work each have their own mark.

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
| Govor | `/posveta <tekst>`: a robot brings the dedication and the DJ speaks it over the song. `/reci <tekst>` (`/say`): the DJ speaks the text. `/govor uključi\|isključi\|stanje` turns speech on or off, or reports whether it is on. `/vic` shows a lab joke and speaks it when speech is on; `/vic uključeno\|isključeno` turns on or off the jokes told by the stage itself after it has been quiet for a while (the service's `autoJokes`) |
| Prizor | `/natpis <tekst>`, `/robot <ime> [poruka]`, `/dostava [poruka]`, `/odbrojavanje [sekunde] [završni tekst]` (with confetti at zero), `/slika [iduća\|prethodna\|uključi\|isključi\|stanje]` (`/foto`) and `/stihovi`. `/pravila [tekst]` lists the controller's rules, or the rules that contain the text |
| Izgled | `/scena roboti\|laseri\|orbita\|tiho\|auto`, `/stil grad\|slap\|prsten`, `/motiv <rekvizit>\|auto` (for the current song), `/energija 0–100`, `/paleta narančasta\|led`, `/veličina 10–100` (the robots' size as a percentage of their largest size; like `/energija`, it also takes a step from the current value, such as `+5` or `-`), `/efekt ništa\|sfera\|möbius\|mreža\|orbite…` (the whole set of effects in one command, such as `/efekt sfera orbite`; an effect left out is switched off) |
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
through the endpoint used by Edge's Read Aloud. Microsoft does not offer that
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
and a performance confirmed by a listener are three separate results.

### Status, reload and stop

```sh
python3 booth/service/launch.py status
python3 booth/service/launch.py reload
python3 booth/service/launch.py start --restart --fullscreen
python3 booth/service/launch.py start --release-first
python3 booth/service/launch.py start --request-url http://192.168.1.115:8787
python3 booth/service/launch.py stop
```

`reload` puts a change to the service's Python code into the running service.
The new code is first run once in a separate process, where it builds the
service from a copy of the current state. If that fails, the service keeps
running its current code, and the command prints the reason. Otherwise the
service finishes serving the requests in progress and hands its in-memory state
to the new code: the guests, the rate limits, the searches, the DJ's presence, the
captions and the identity of the Spotify connection. It then executes the new
code in the same process, on the same listening socket. The handover takes
about a third of a second, and a guest's request that arrives meanwhile waits in
the socket's queue. While speech has work in progress (a dedication that is
queued or being spoken, or one that is being prepared or ready for a coming
song), the service refuses the reload; run it again when that work has finished.
`/health` reports the process ID and the generation, and `service.reloadError`
describes the last reload that failed after the service had accepted it.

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
`start --release-first` releases the changed stage modules before their new
generations are installed. A change to the stage or the audio module beyond
their draw routines needs the option: without it, the command keeps the
running modules and reports them as `coordinated-refused`
([replacing modules](docs/stage.md#replacing-modules-in-a-running-host)).

### Prerequisites

Spotify's desktop client should already be open on this computer. The music
plays on the active Spotify Connect device, this computer or another device
such as a phone or a tablet; leave it playing or paused as it is. The service
first tries the desktop client's debugging endpoint on the loopback port 9224.
To open that endpoint, quit Spotify normally and start it again with:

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

Through the debugging endpoint, the service reads the player and sends queue
additions, reorders, pause, resume and skips through the desktop client's
player core, and the core applies each command to the active Connect device,
whether that is this computer or another device. Lyrics, searches and track
lookups use the same connection. `spotify.control` in the state says which
connection serves the observations and the writes, and why
([Spotify transport](docs/spotify-transport.md#the-desktop-clients-player-core)).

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
dependencies. Only the edge_tts process has that folder on its import path, so
its packages do not replace the system's packages or the service's own.

`booth/service/deps.py` defines where both folders are, and every worktree of
the clone uses the folders of the main checkout. `launch.py` puts
`build/party-deps` on the service's import path, the window toggle helper and
the Spotify reconnect helper put it on their own, and the booth's ctest entries
put it on their tests' import path. The environment variables
`BOOTH_PYTHON_DEPS` and `BOOTH_VOICE_DEPS` select other folders.
[booth/docs/stage.md](docs/stage.md) describes how to build the native modules.
The stage needs the system's audio monitor and Qt's QtNetwork module.

## Working the desk

`booth/dj.py` runs the DJ's routine operations on the service
(`booth/service/desk.py`). `status` reads a fresh state, and `queue` lists the
complete queue. `front`, `order` and `apply` reorder the queue, and the service
refuses the change when the queue, the current occurrence or the device has
changed since the plan was made. `add` requests a track, and `watch` and
`listen` follow the service's events. `booth/service/djctl.py` sends one
request to one of the service's endpoints. Both tools read the local admin token
and call the running service. The guest page receives only the public state and
the chat.

In the state, `dj.llm` reports the live agent's presence. The agent declares
its presence explicitly with `dj.py presence`; each declaration is a lease of 30
to 120 seconds, and the agent renews it before it expires. `dj.watcher`
separately reports whether a listener has polled the events in the last 90
seconds. Event polls, ordinary admin actions and work records do not renew the
agent's lease. The badges on the stage and on the guest page let the lease
expire by their own clocks, even when updates stop or the state file stays the
same. The service keeps the leases in memory, so a restart clears them and a
reload hands them over. See the
[Virtual DJ presence commands](DJ.md#stay-present-and-respond-quickly).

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

After each read of the events, pass the returned `lastId` as the next
`--after`. The events include guest messages, requests, confirmed queue
additions, mood votes and track changes. A reply, like any other admin request, can include
`readThrough` with the ID of a guest's chat message; the service then marks the
guests' messages up to that ID as read. The reply's `requestId` makes a
repeated submission return the same message. `caption:true` also queues the
reply as a caption on the stage.

Record the state of the work on a guest's message:

```sh
python3 booth/dj.py work active 93 --summary 'Checking the requested transition'
python3 booth/dj.py work waiting 93 --summary 'Waiting for native review'
python3 booth/dj.py work completed 93 --outcome 'The change is deployed' --evidence 'Actual commit and deployment observation'
```

`POST /api/admin/work`, sent with the admin token, accepts `messageIds`,
`state`, `summary`, `outcome`, `evidence` and an optional `leaseSeconds`. The
service validates the whole batch before it changes anything. `active`,
`waiting` and `blocked` require a summary, `completed` requires an outcome and
evidence, and `cancelled` requires an outcome that gives the reason. The
service stores the records in its database, so they survive a restart. They
appear in each chat row's `work` and in the `dj.messageWork` map, so a message
that is already on screen shows its new state without new chat text. When the
lease of `active` work expires, its `effectiveState` becomes `unconfirmed`, and
the stored work stays as it was. Whether the DJ has read a message, accepted it
and completed the work on it are three separate facts.

For each new message and request, the service privately stores the caller's
declared `source` (`native`, `web`, `api` or `test`), the guest ID and the
address of the HTTP peer. The public chat shows the source label, without the
guest ID or the peer, and the separate `acceptedAt` and `readAt` timestamps.
`booth/dj.py message-info ID` reads the full record with the admin token. A
message declared as a test by its caller is stored with the role `test`, and
the service records a `test_message` event for it. A message stored before the
service recorded its origin, or one whose caller did not declare a source, has
the source `unknown`. The `command` events record each control command when it
is sent and when it returns or fails, with the operator's label and the
occurrence and device observed at each step. Pass `--operator` (or set
`QTRA_DJ_OPERATOR`) so the events record who sent the command.

To request a track as the DJ, search for it first, and then request it by the
exact URI in the search result:

```sh
python3 booth/service/djctl.py request --json '{"requestId":"dj-dino-001","uri":"spotify:track:704GJCYwhZ8w3xsbXXqrMC","requestedBy":"DJ","dedication":"Za ekipu koja je došla samo na jednu."}'
```

`next`, `pause` and `resume` are low-level controls: they do not take the
expected occurrence or device. The play/pause button on the stage calls
`playback` with the admin token, with the wanted state as the boolean `paused`,
and with `expectedCurrentUid` and `expectedDeviceId`. The bridge checks the
current state before it sends the one command and verifies the state after it.
The stage does not retry a control command whose outcome is uncertain.

`POST /api/admin/skip`, sent with the admin token, accepts
`direction:"next"|"previous"`, `expectedCurrentUid` and `expectedDeviceId`. The
bridge checks a fresh observation of the current occurrence and device before it
sends one skip command. A verified response has `ok:true`, `action:"skip"`, the
requested `direction`, `changed:true`, `outcome:"next"|"previous"|"restarted"`,
`fromUid`, `toUid`, `device`, the observation from before the command as
`before`, the time of sending as `dispatchedAt` (always present) and a fresh
`status`. With the outcome `next` or `previous`, a different occurrence is
playing. With `restarted`, the same occurrence is playing, and valid playback
clocks show that it jumped back to near its beginning. A request whose expected
occurrence or device does not match the current one is refused before anything
is sent. A result that cannot be verified, or that is lost, stays uncertain: the
service leaves the published observation as it was and does not send another
command. Read a fresh state before you decide on another action.

A request is added at the end of Spotify's explicit queue. The entries that are
already in Spotify's queue appear beside the guests' requests. A guest's
repeated click sends the same request ID, so it does not make a second request,
and active requests for the same URI share one queue entry.

The stage's scene modes are `auto`, `orbit`, `laser`, `robots` and `quiet`.
`energy` is a number from 0 to 1. `effect` selects the scene's effects, one bit
for each effect in [plugins/scene-effects.json](plugins/scene-effects.json),
from 0 to 15, and the effects combine as the sum of their bits:

| Bit | Effect | `/efekt` word |
| ---: | --- | --- |
| 1 | Orbiting sphere | `sfera` |
| 2 | Möbius ribbon | `möbius` |
| 4 | Wireframe cube | `mreža` |
| 8 | Song orbits: the queue as planets around the playing song | `orbite` |

0 leaves the cube alone, reacting to the audio, and 5 is the sphere with the
wireframe. The service refuses a value outside the bits.

`scene.audioStyle` selects the audio visual separately: `city` draws the
spectrum as a skyline, `waterfall` draws the recent spectra as a flowing stream,
and `ring` draws the spectrum ring with the cube, shockwaves and particles. The
audio module reads this field from the same state file and switches without
restarting its audio capture. Start a new act with:

```sh
python3 booth/service/djctl.py scene --json '{"audioStyle":"city","mode":"laser","energy":0.8}'
```

While the style is `city` or `waterfall`, the service switches between the two
every 10 minutes. It stores when the current act started
(`scene.audioActStartedAt`), so the turns continue across service restarts, and
a change of palette or energy leaves the schedule as it is. When the service
starts after an act's 10 minutes have passed, it switches the act once.
Choosing another style starts a new 10-minute period. During the city and
waterfall acts the service keeps the bits of the cube's effects (1, 2 and 4) at
0, so the sphere, the ribbon and the wireframe stay off; the song orbits stay
as they were set. `/efekt` switches to the ring style when it turns on one of
the cube's effects, and leaves the style as it is for the orbits alone.
[docs/audio-acts.md](../docs/audio-acts.md) describes the audio module's
controls and drawing.

With the ring style and the scene mode `auto`, the service changes the cube's
effects every 75 seconds and leaves the orbits as they are, except during a
manual hold: a `scene` request holds the scene for its `holdSeconds`, 600 by
default. While photos are on, the book
rotation shows a new card every 105 seconds: three original photographs, then
one page preview. The service reads the catalog again at every turn of the
rotation. Each caption has an ID and stays on screen long enough to be read, so
a longer text stays longer, and a new caption waits until the current one has
finished.

## Current-track lyrics

Press **Ctrl+L** to open the stage's lyrics view, **Stihovi**, for the song
playing in Spotify. The stage reads the lines in the background as soon as
an observation confirms each song, so the view shows them at once. The read
uses the track URI, the queue UID and the playback device of the current
occurrence, as the observed player state reports them. After Spotify relinks a
track, its URI can differ from the URI that was requested, so use the URI of the
observed occurrence for this read.

A client calls `GET /api/admin/lyrics` with `Authorization: Bearer <admin-token>`
and exactly these URL-encoded query fields, each of them once:

| Field | Value |
| --- | --- |
| `requestId` | The reader's own ID for this request: 8 to 128 ASCII letters, digits or `._:-`, starting with a letter or a digit |
| `expectedCurrentUid` | The queue UID of the current occurrence, exactly as observed |
| `expectedUri` | The Spotify URI of the track that is playing |
| `expectedDeviceId` | The ID of the current playback device |

The service reads the lines of the songs ahead before they start. The songs
ahead are the first `SONGS_AHEAD` (four) distinct recordings in the queue: the
next song and the three after it. A song starts only from the head of the
queue, one place per skip, so up to four skips in a row each start one of these
songs. The service reads them by their URI, on a thread of its own
(`booth/service/server.py`, `Party.songs_ahead` and `Party.read_lyrics_ahead`).
It publishes the same list in its state as `ahead`,
with each song's `uri`, `uid` and `artUrl`, and the stage reads the covers of
exactly these songs. The service keeps each answer under the song's URI,
together with the answer for the song playing, and drops the other answers as
the queue moves, so it holds at most five answers. After a read fails, the
service waits a minute before it reads that song again. Such a read targets a
recording, `{uri}`: Spotify's client reads the lines by the track's URI and does
not check which song is playing (`booth/service/spotify_lyrics.js`), and the
answer identifies only the recording.

When a client asks for the lines of the song playing, the service first checks
the occurrence as described below. It then attaches the answer kept for the
occurrence's URI (`lyrics.attach`), and `attach` refuses an answer that was read
for another recording. The service reads the provider at that moment only when
it has not kept an answer for the URI, so the lines of a new song come back at
once. `/health` reports `lyricsAhead`: the bound (`SONGS_AHEAD`), each kept
recording with the availability, the timing and the number of lines of its
answer (without the text), and the recordings whose read failed.

A successful response returns the request's `requestId` and
`target:{uid,uri,deviceId}`, then
`availability:"ready"|"unavailable"|"instrumental"`, `timing:"line"|"none"`,
`provider:{name,attribution,sourceUrl}|null`, `lines:[{text,startMs}]` and an
optional `reason`. Each line has its text as a string, and its start in
milliseconds as a number or `null`. The request ID is the reader's own, and a
later request from another reader does not cancel it. A reader discards a
response to one of its own older requests, and a response for a target that has
changed.

Spotify's native client has been seen to report the sync types `LINE_SYNCED`
and `SYLLABLE_SYNCED`. For both, the response has `timing:"line"` and keeps the
line starts as the source gave them. For any other sync type, the response has
the text without timing: `timing:"none"`, and `null` for every start. The
response contains only the line starts; the service does not invent line ends
or syllable timings. The provider's name and attribution come from the source,
and `sourceUrl` can be `null`. The response has `availability:"unavailable"`,
with a `reason`, when Spotify's client does not offer the read, when the song's
cover or duration is missing, when the source answers 404, and when every line
is empty. The response format reserves `instrumental` for a source that marks a
track as instrumental. Spotify's lyrics responses have not been seen with such
a mark, so the current adapter never returns `instrumental`.

| HTTP result | Meaning |
| --- | --- |
| `400` | A query field is missing, repeated, unknown or malformed |
| `401` | The Bearer token is missing or wrong |
| `409 stale_target` | The occurrence, the device or the control generation changed, or the observation is too old |
| `503 lyrics_read_failed` | The read from the source failed or timed out, or the connection to Spotify's client changed during the read |

The service reads the lines through its existing connection to Spotify's
client, with the client's RequestBuilder. A read starts with `begin` and is
polled until it finishes, for at most eight seconds, and for an occurrence it
checks the exact UID, URI and device before and after the read. The read takes
the current occurrence from Harmony's state. The desktop client does not have
Harmony, so over Spotify's own debugging connection (`spotify.mode` is
`native`) the read takes the occurrence from that client's PlayerAPI state; the
service's observations read the same state. After the read, the service checks
the observation again, and it refuses the result when the occurrence, the
device or the control generation has changed, or when the observation has
become too old. Reading lyrics leaves the connection, the page's navigation, the
playback and the queue as they are. It does not renew the agent's presence, and
it does not change the public state, the stored settings or the manual karaoke
sheet.

## Karaoke

The stage's karaoke layer reads a sheet of timed syllables from
`state.karaoke`. Load the sheet as UTF-8 JSON with the DJ's admin token; a sheet
can be up to 256 KiB. Each syllable's text includes its own spaces, so
highlighting a syllable does not change the layout of the text. Every cue's
start and end are in milliseconds from the beginning of the recording. Use the
lyrics and timing file that belongs to the chosen performance.

```sh
python3 booth/service/djctl.py karaoke --file /path/to/timed-song.json
python3 booth/service/djctl.py karaoke --json '{"command":"offset","offsetMs":250}'
python3 booth/service/djctl.py karaoke --json '{"command":"stop"}'
```

A short sheet with original words shows the format:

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

For a Spotify recording, set `source:"spotify"`, set `trackUri` to the exact
recording chosen, and set `durationMs` to its duration. The sheet waits for that
recording, follows Spotify's play, pause and seek position, and waits again when
another song starts. A sheet loaded while its song plays is bound to that queue
occurrence, also when Spotify has relinked the song to another catalogue URI. A
sheet loaded before its song plays also matches an occurrence whose
`requestedUri` in the service's state is the sheet's `trackUri`, and the sheet
is bound to the first occurrence that matches. A positive `offsetMs` moves the
lyric cues earlier, and a negative value moves them later.

For a recording played outside Spotify, `source:"manual"` gives the sheet the
commands `start`, `pause`, `resume` and `seek`, and `seek` takes `positionMs`. A
manual sheet starts paused unless the load includes `autoplay:true`. The service
stores the sheet and its playback position in SQLite. A replacement sheet that
fails validation leaves the loaded sheet as it is.

The renderer receives `status`, `positionMs`, `sampledAt`, `clockState` and
`clockValidUntil`. `positionMs` already includes the offset. Move the position
forward with the elapsed time only while `status` is `playing`, and only up to
`clockValidUntil`, ten seconds after the source's observation. Reading the
snapshot again does not move that deadline. Before a delayed lyric start the
position can be negative; clamp it to the displayed range only after moving it
forward, so the note stays where it is until that start. While the status is
`waiting`, `paused`, `held` or `finished`, the note stays where it is. The cue
text and its bounds stay fixed while the note and the highlight move through
each syllable.

### External karaoke tracks

Every track can show its source lyrics ([Current-track lyrics](#current-track-lyrics)).
An external karaoke track is sung from a timing file prepared and loaded by an
agent, as described above. Declare it as soon as a guest asks for it, before the
file exists:

```sh
python3 booth/service/djctl.py karaoke --json '{"command":"external","trackUri":"spotify:track:…","title":"Rasputin"}'
python3 booth/service/djctl.py karaoke --json '{"command":"release","trackUri":"spotify:track:…"}'
```

The service lets a declared track, or the track of a loaded Spotify timing
file, enter the Spotify queue or start only when the timing file for that exact
recording is loaded (and for its occurrence, once the file is bound to one), and
when the stage reports that it shows the track's karaoke. Until then, the
service keeps a request for the track pending, and the requests after it go
into the queue. The service also refuses at once a next, skip, previous or
resume command that would start the track: the answer is HTTP 409 with
`dispatched:false`, and `karaoke.missing` lists the conditions that are not met,
`timing`, `stage` or both. The service does not hold back a pause, because a
pause does not start a track. A declaration ends when the track has played, or
with `release`.

`state.externalKaraoke` publishes these conditions. `next`, `current` and
`previous` give the track that would start after a next, a resume and a
previous command, each with `external`, `ready` and `missing`. `tracks` lists
the external karaoke tracks with their held requests, and `stage` gives the
stage's last report and whether it still counts. While the stage shows a timing
file, it reports `{"command":"stage","active":true,"trackUri":…}` at least
every 10 seconds, and it reports `active:false` when it stops. A report older
than 30 seconds does not count.

## State and recovery

The service and the stage keep their data in `~/.local/state/larics-dj/`:

| File | Purpose |
| --- | --- |
| `state.json` | The state read by the stage; the service replaces the file atomically each time it publishes the state |
| `party.sqlite3` | The requests, the chat, the events, the settings, the work records and the song descriptions |
| `speech-history.json`, `speech/` | The history of spoken occurrences, and the prepared voice files |
| `admin-token` | The DJ's local admin token; `booth/service/state_dir.py` defines the file's name, and `state.json` gives its path as `adminTokenFile` |
| `request-qr.png` | The QR code of the guest URL |
| `server.pid`, `server.log` | The request service's process ID and its log |
| `qtra.pid`, `qtra-host.json`, `qtra.log` | The process ID of the qtra host that runs the stage, the record of that host (its PID, socket and build directory) and the host's output |
| `qtra-stash.json` | The host's stash entries saved to disk, including the stage modules' handovers; a host started after a crash reads them back |
| `book/cards.json` | The catalog of the photographs and page previews, with links to their sources |

A request goes from `pending` to `sending` to `queued`, then to `playing` and
`played`. The service stores the request's Spotify queue UID, and the UID keeps
identifying the same occurrence when Spotify plays it under another catalogue
URI; the guest page also receives the URI that was requested. When a failure is
known to have happened before the command was sent, the request returns to
`pending`. When the connection is lost during a write, the request becomes
`uncertain`, and the service compares it with Spotify's queue as observed, so
it does not send the request twice. When Spotify's complete queue has been
observed without a queued request at least twice, and ten seconds have passed
since it was first missing, the service marks the request `removed`, and the
song can then be requested again. When Spotify later shows the exact stored queue
UID again, the original request returns to `queued` or `playing`, the service
records a `queue_restored` event, and it does not send a new copy. An entry with
the same song URI but another UID, or without a UID, does not restore a removed
request.

When an uncertain request stays absent from the queue, inspect Spotify's queue
and the service log. The service keeps the request `uncertain`, and the guest
page shows it as **Provjeravam Spotify…**, so the DJ can find out what happened
before anyone tries to add it again. A restart keeps this state.

The request service listens on the local network: it binds `0.0.0.0` by
default. It is meant to run on the party laptop and to serve the guests'
network. The service reaches the browser controller over loopback, and the qtra
socket is in the user's runtime directory.

When the connection to Spotify is lost, the service clears the observed current
track and Spotify's queue from its state until a fresh observation arrives. It
keeps the guests' requests, so it can reconcile them with the queue later. The
chat refuses a message that is longer than its limit, with an error, and does
not shorten it. The limits on guest input are defined once, in
`booth/service/limits.py`: the lengths of a message, a song description, a
name, a dedication and a search. The service enforces them and publishes them
in its state as `limits.guestInput`. The stage's desk and the guest page read
their limits there and do not define their own.

## Tests and sources

```sh
ctest --test-dir build/release -R booth-service-tests --output-on-failure
ctest --test-dir build/release -R booth-stage-tests --output-on-failure
node --check booth/service/web/app.js
node --check booth/service/spotify_bridge.js
```

The service's tests cover idempotent requests, concurrent metadata lookups,
recovery of a dispatch, removal from the queue and deduplication of chat
messages. The stage's integration tests run real Qt widgets and cover caption
timing, scene changes and recovery of the state. The guest page was checked in a
browser with real search results and their artwork, a real addition to
Spotify's queue, chat in both directions, the handling of stale responses and
the phone layout.

[BOOK.md](BOOK.md) describes the Spomenar edition that was read in full, with
its source links, the mapping of printed pages to PDF pages, the selected
photographs and the music cues. The procedural motion of the robots is taken
from the Spomenar viewer in `overleaf-workshop` at commit 7038b0c, mainly from
`views/pdf-viewer/src/common/prefetch-robots.ts`, `robot-dialogue.ts`,
`robot-screen-scale.ts` and `robot-structure.ts`. The stage's timing and its
comic direction also follow qtra's `snippets/soliloquy_intermission.cpp` and the
Claude session 7041d14e-f0f1-4ff8-8ea6-47f6e1c84d75, including the dramaturg's
review in that session.
