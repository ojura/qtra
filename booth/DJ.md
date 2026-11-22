# Virtual DJ

Use the existing Spotify player, keep a short intentional queue ahead of it, and
let the room determine the next move. This directory gathers the working desk,
practiced procedures, silent rehearsals and creative material from the LARICS
night. Its songs, robots and jokes are starting points for a future set; they do
not define the audience's taste.

The native Spotify application produces the music. qtra renders the stage and
request desk. The local party service observes Spotify, stores requests and
forwards deliberate queue or transport commands. An existing signed-in browser
controller can provide Spotify Connect access when native debugging is absent.

## Open the desk

Run commands from the qtra repository root:

```sh
python3 booth/service/launch.py status
python3 booth/dj.py status
python3 booth/dj.py queue
python3 booth/dj.py inbox
```

`status` requests a fresh Spotify observation. `status --cached` inspects only
the service's published state. `queue` returns every observed explicit queue
occurrence with its UID, plus context tracks and separately identified pending
requests. A saved request is not yet a confirmed Spotify queue entry.

Queue planning requires a complete explicit queue, an identified current
occurrence and active device, and an observation no older than ten seconds.
Disconnected or invalid observations stop the operation. Ordinary observations
do not create a controller tab. Explicit connection setup and recovery are
documented in [Spotify transport](docs/spotify-transport.md).

For a new session, start or reuse the service and native show as in
[Start the party](README.md#start-the-party), which also covers the guest URL,
the QR code and how the laptop's box sends songs, dedications and messages.

The laptop's request box searches concise song and artist queries directly.
The separate **Traži po opisu** action asks the live DJ to interpret a description.
Exact searches have no reasoning step.
**Ctrl+K** focuses the Magic box and explicitly searches its current text;
**Ctrl+P** requests the opposite of the freshly observed playback state.
Matching header controls beside the playback indicator show those shortcuts and
**Ctrl+Tab** for switching to native Spotify; plain **Tab** completes Magic box
commands. **Ctrl+N** requests the next song;
**Ctrl+B** uses Spotify's previous behavior: near the start it returns to the
previous song, while later it restarts the current song when seeking is allowed.
**Ctrl+L** opens or closes **Stihovi** for the current recording. It keeps the
editor and playback state intact. Matching authored cues take precedence;
otherwise it shows the current recording's source lyrics. The service reads them
for the next queued songs before they start, and the stage for the song playing
in the background, so they are there when a song starts or the screen opens. Timed text
highlights the whole current line and previews the next one. Untimed text is
scrollable, with the provider credited in the same panel.
The labels and key bindings share one native shortcut definition. Playback,
next and previous share a pending-command guard and wait for a fresh confirmed
observation before reporting success.

Source lyrics stay bound to the actual current recording, occurrence and device.
Changing that target discards the old reply. The display distinguishes
unavailable content and a failed read; a wait for the lines or their clock shows
only once it has lasted a second. Opening the screen after a failed read
requests it again. Pause, buffering and
the observation deadline hold timed highlighting at the last trusted position.
See [the native lyrics reference](docs/stage.md#karaoke) for source,
clock and rehearsal behavior, and [DECISIONS.md](DECISIONS.md) for the live outcome.

The laptop's Magic box also takes slash commands. [Magic box
commands](README.md#magic-box-commands) lists them, the show macros in
[magic-commands.json](plugins/magic-commands.json) and the console the
transcript keeps for them; the DJ agent's runs appear there under its own name.

## Keep the next two or three songs intentional

1. Read the current song, real explicit queue and recent history together.
2. Read the room: dancing, singing, conversation, requests and departures. Use
   [the playbook](PLAYBOOK.md) for a fast response, then search actual candidates.
3. Maintain two or three fitting songs at the front. Preserve the current song
   and the rest of the queue while changing upcoming order.
4. Reobserve after a queue change and at each transition. Keep an escape route
   for a new audience signal instead of programming a long inflexible set.

```sh
python3 booth/dj.py history
python3 booth/dj.py directions
python3 booth/dj.py search 'Dino Dvornik'
python3 booth/dj.py front 'ACTUAL_QUEUE_UID_1' 'ACTUAL_QUEUE_UID_2'
```

`front` previews the full requested order; it writes nothing by default. Select
UIDs from the current `queue` result. The chosen occurrences move to the front
in the supplied order, and every other explicit occurrence keeps its order.
`order` accepts a complete permutation when the whole order needs attention.

```sh
python3 booth/dj.py front 'ACTUAL_QUEUE_UID_1' --save /tmp/dj-front.json
python3 booth/dj.py apply /tmp/dj-front.json
```

The bridge compares the full queue, current occurrence and device immediately
before one revision-checked write. A changed observation rejects the plan; read
the new queue and decide again. A lost write response remains uncertain and is
not replayed automatically. The return includes Spotify's observed result.

To add a searched recording, use its exact URI and a stable request ID:

```sh
python3 booth/dj.py add 'spotify:track:SEARCH_RESULT_ID' --request-id 'set-next-001'
```

`--front` waits briefly for that request's actual Spotify UID and promotes it
only if the observed queue, current occurrence and device stayed compatible.
Any observed intervening manual change is remembered even if the state later
reverts. A newly added occurrence must appear in its expected appended position
before automatic promotion; an observed manual placement is left for review.
`frontPending` means the saved request needs inspection, not resubmission.
The command prints its request ID before submitting, so a response loss does
not lose the identity of the intended request.

If Connect cannot observe the device but the standalone app remains usable,
inspect its complete actual queue before considering a native UI addition.
Check the selected recording's exact link, preserve the current pause/play state,
use Add to queue once, and verify the new entry and order in that same app.
Keep the original request and uncertain operation intact until a fresh Connect
observation can bind the actual occurrence UID. Report the native confirmation
separately from that pending service reconciliation.

The desk checks observed history by URI and normalized artist/title, including
common remaster and version suffixes. An intentional repeat uses `--allow-repeat`.
This catches familiar alternate recordings without treating the seed catalogue
as a ban on music the room wants.

## Stay present and respond quickly

One operator owns the event cursor and guest replies, through the guest listener
([PLAYBOOK](PLAYBOOK.md#the-guest-listener) says who runs it and what to do with each event):

```sh
python3 booth/dj.py --operator 'night-dj' listen
```

`listen` keeps its cursor in the state directory and refuses to start while
another listener runs. `watch` is the same loop without the lock, for a look at
the events with a cursor of your own (`--cursor`). The first read starts at the
present. Subsequent reads resume the saved cursor, including across a restart. Output is delivered before that cursor advances.
Temporary read failures retry with the same cursor; malformed data stops with
an error. Recalled messages are filtered from both concise and `--raw` output.
`--raw` includes the full event payload and published state. Use `queue` whenever
an operation needs the fresh full queue rather than the watcher's short preview.
Concise state shows work counts; changed work records remain in their events,
and `inbox`, `message-info` or raw state provide the details without repeating
every historical outcome on every quiet poll.

The watcher reports incoming events even while the agent is away. It never
asserts LLM availability. The top-right DJ badge follows a separate, short lease
that the designated live DJ renews only while actually attending to the session:

```sh
python3 booth/dj.py --operator 'morning-dj' presence online --agent-session 'morning-dj-20261117-a' --sequence 1 --lease-seconds 60
python3 booth/dj.py --operator 'morning-dj' presence offline --agent-session 'morning-dj-20261117-a' --sequence 2
```

Choose a fresh session identifier at each activation. Increase its sequence for
each subsequent assertion; a retry of the same assertion uses exactly the same
sequence and payload, without extending its expiry. While attending, issue the
next one-shot online assertion during each actual listener check, before the
previous lease expires. The default is 60 seconds and the permitted range is
30-120 seconds. On handoff or departure, send offline for that session. An
unrenewed lease expires even if the watcher keeps running or state.json remains
unchanged. A service restart clears the in-memory leases. Coding helpers do not
renew the live DJ's badge. `presence`, `status` and `watch` show `dj.llm` and
`dj.watcher` separately, with compact work counts instead of the full history.

Local intent gating suppresses obvious conversation and interface instructions
before automatic catalogue lookup. The DJ can correct that decision for the
exact native draft it has read:

```sh
python3 booth/dj.py composer --save /tmp/dj-composer.json
python3 booth/dj.py intent chat --draft /tmp/dj-composer.json
```

Use `music` to search that exact text, or `auto` to restore local gating. These
commands address the existing qtra stage from its launcher metadata. If a newer
stage generation is loaded, stale metadata is rejected without invoking the old
resident module. An inactive editor also rejects composer control. The commands retain
the exact guest, editor instance, draft revision, text and message/dedication
mode. A changed binding is rejected; read and assess the new draft before trying
again. A music cue does not select or submit a song. Draft identity and revision
remain local. Text treated as a music query may be sent to catalogue search
before submission; an explicit composer read returns the exact full draft.
Editing cancels an
already dispatched automatic search by its unique request ID so old lookups
release the catalogue promptly.

Song requests, mood changes and descriptions deserve a quick acknowledgement
followed by the action they actually need. Send a reply using a stable request ID
and the last message actually read:

```sh
python3 booth/service/djctl.py reply --json '{"requestId":"dj-reply-001","readThrough":123,"text":"Vidim zahtjev. Provjeravam sljedeće pjesme."}'
```

Reuse that ID only when recovering the same reply. `readThrough` is a receipt;
record accepted work and its eventual outcome separately with `work` below.
For a description, search catalogue
candidates and resolve its event ID with exact URIs:

```sh
python3 booth/dj.py describe 'ona Bebekova iz kafane gdje nije sklopio oka zbog ljubavi'
python3 booth/dj.py resolve 'DESCRIPTION_ID' 'spotify:track:2QQYG5M39oAaxz3hbzfCB8' --note 'Željko Bebek: Sinoć sam pola kafane popio'
```

Resolution returns choices to the person who asked; it does not enqueue them.
For each candidate, `resolve --matches /path/to/matches.json` can supply an array
of `{uri,basis,rationale,confidence,sources}`. `basis` is `title`, `literal_lyrics`
or `semantic`; optional confidence is a number from 0 to 1, and sources contain
`{url,label}`. The result retains this as `track.match`. Explain whether a clue
matches the title, actual lyric wording or the song's meaning. Retain the links
used for that judgment; supplied attribution is not server verification.

## Distinguish receipt, work and outcome

A read receipt means the message was seen. The acceptance time records the first
explicit acceptance when available. Migrated work can retain an unknown historical
acceptance time through later status changes. An orange active marker means work
is currently being performed; review, deployment waits and blocked work have their
own states.

```sh
python3 booth/dj.py work active 123 --summary 'Checking the requested transition'
python3 booth/dj.py work waiting 123 --summary 'Implementation is awaiting native review'
python3 booth/dj.py work completed 123 --outcome 'The requested change is deployed' --evidence 'Actual commit and observed deployment result'
python3 booth/dj.py message-info 123
```

Use real message IDs and evidence. `completed` requires an outcome and evidence;
`cancelled` requires a reason. Active leases expire to `unconfirmed`, preserving
the recorded work instead of inventing completion. Read receipts, replies and
the passage of time do not finish work. Reconcile old unresolved items against
the request inventory and actual delivered changes.

`message-info` is authenticated. It returns the stored caller-declared source,
guest ID, actual HTTP peer, operator label and delivery/acceptance/read times.
These identify an observed submission path. Legacy messages without origin
metadata remain unknown. Explicit fixture submissions have a test role and
event kind, so they do not enter the ordinary guest instruction stream.

## Change the show without interrupting the song

```sh
python3 booth/dj.py cue 'Robot je došao samo na jednu pjesmu. Prije tri sata.'
python3 booth/dj.py visual cocktail
python3 booth/dj.py visual --clear
```

A visual cue binds to the current occurrence UID. It yields to the next song
automatically. See [visual plugins](plugins/visuals.md) for the motif vocabulary,
procedural robots, the independent 60-second form cycle and extension points.
Disco, streamers, conga, stadium, kolo, tram and matrica share that cycle;
matrica draws the stage's discrete-event controller as it runs. Song-driven
props retain their separate timing. Vary rhythm, scale, colour and humour in
response to the room; the archived show is a mild seed.
Book/photo material is optional and can remain disabled.

## Rehearse speech and karaoke quietly

```sh
python3 -B booth/rehearsal.py --json
python3 -B booth/render_voice.py --json
```

The first command exercises timing, identity, cancellation, mixer ownership and
failure paths under a guard that blocks processes and network access. The second
allows only the reviewed file-render commands, measures actual Croatian speech
and an offline synthetic mix, and removes its WAVs unless export is requested.
Neither needs the production player. The full procedure and result meanings are
in [REHEARSAL.md](REHEARSAL.md).

Prepare a dedication before its selected occurrence starts. Bind karaoke to the
exact recording and occurrence, and stop interpolation at the source clock's
deadline. Speech is disabled on new installs until deliberately configured.
Pause, skip, output changes and missed preparation cancel the old announcement.
Speech process completion and measured audio quality are separate from hearing
the intended words on the intended speakers.

At closing time, preserve the host's playback decision. Silent engineering,
screenshots and rehearsal need no pause, resume, provider switch or audio-routing
change. A rare external-source performance needs a separately prepared handoff;
an ordinary request or failed dedication stays in the Spotify workflow.

## Maintained material

| Material | Purpose |
| --- | --- |
| [PLAYBOOK.md](PLAYBOOK.md) | Audience signals, fast queue decisions, requests, transitions and performance procedures |
| [LESSONS.md](LESSONS.md) | Concrete failures from the night and the mechanisms that address them |
| [DECISIONS.md](DECISIONS.md) | Exact user asks, later corrections, disputed attribution and implementation outcomes |
| [seeds/music-directions.json](seeds/music-directions.json) | Broad musical directions and verified examples, open to expansion |
| [plugins/visuals.md](plugins/visuals.md) | Reusable visuals and source history |
| [REHEARSAL.md](REHEARSAL.md) | Silent checks, actual file synthesis and performance readiness |
| [Service reference](README.md) | API/CLI details, state, installation and recovery |
| [Native stage](docs/stage.md) | Build, private UI checks and native controls |
| [The party's controller](docs/controller.md) | What the stage routes through its discrete-event controller, how to read and change its rules while the stage runs, and the board the matrix act draws |

The command entry is `dj.py`; implementation stays in
`booth/service/desk.py` beside the service. Use `--help` for individual commands.
Global `--url`, `--data` and `--operator` options precede the command. Service
credentials stay in the local state directory and are never guest-page data.
