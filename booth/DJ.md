# Virtual DJ

Use the existing Spotify player, keep a short queue of deliberately chosen songs
ahead of it, and let the room decide the next move. This directory collects the
DJ's command-line desk (`dj.py`), practiced procedures, silent rehearsals and
creative material from the LARICS night. Its songs, robots and jokes are
starting points for a future set; they do not define the audience's taste.

The native Spotify application plays the music. qtra draws the stage and the
request desk. The local party service observes Spotify, stores requests and
forwards to Spotify the queue and transport commands sent by the DJ and the
guests. When the native application's debugging connection is unavailable, the
service can use Spotify Connect through a Spotify web page that is already open
and signed in.

## Open the desk

Run commands from the qtra repository root:

```sh
python3 booth/service/launch.py status
python3 booth/dj.py status
python3 booth/dj.py queue
python3 booth/dj.py inbox
```

`status` asks the service for a fresh observation of Spotify. `status --cached`
reads only the state last published by the service. `queue` lists every
occurrence observed in the explicit queue, with its UID, and lists the tracks of
the playing context and the pending requests separately. A saved request
becomes a Spotify queue entry only when Spotify confirms it.

To plan a queue change, the desk requires the complete explicit queue, a known
current occurrence and active device, and an observation at most ten seconds
old. A disconnected or invalid observation stops the operation. An ordinary
observation does not open a controller tab; [Spotify
transport](docs/spotify-transport.md) describes how to set up and recover the
connection explicitly.

For a new session, start the service and the native show, or reuse the running
ones, as [Start the party](README.md#start-the-party) describes. That section
also covers the guest URL, the QR code and how the laptop's box sends songs,
dedications and messages.

The laptop's request box sends a short song or artist query straight to the
catalogue search; an exact search does not wait for the DJ. The separate
**Traži po opisu** action asks the live DJ to interpret a description.

**Ctrl+K** focuses the Magic box and searches the catalogue for its current
text, even when the box would otherwise treat the text as a message. **Ctrl+P**
asks Spotify to pause when the latest fresh observation shows it playing, and to
resume when that observation shows it paused. **Ctrl+N** asks for the next song.
**Ctrl+B** behaves like Spotify's own previous button: near the start of a song
it returns to the previous song, and later in the song it restarts the current
one when seeking is allowed. **Ctrl+L** opens or closes **Stihovi**, the lyrics
screen, and leaves the editor and the playback state as they are. **Ctrl+Tab**
switches to the native Spotify window, and plain **Tab** completes Magic box
commands. A button in the header, beside the playback indicator, shows each of
these shortcuts. The buttons' labels and the key bindings come from one shortcut
table in the stage (`guestShortcuts`). Play/pause, next and previous share one
guard for a pending command: while one of them waits for Spotify, the stage
refuses another. Each of them reports success only after a fresh observation
confirms the change.

**Stihovi** shows a cue sheet written for the current recording when one
exists; otherwise it shows the recording's source lyrics, the lines supplied
through Spotify. The service reads the source lyrics of the next queued songs
before those songs start, and the stage reads the playing song's lines in the
background, whether the screen is open or not, so the lines are ready when a
song starts or the screen opens. When the lines are timed, the screen highlights
the whole current line and shows the next one. Untimed text can be scrolled. The
panel credits the lyrics provider in both cases.

The source lyrics on the screen belong to the current recording, occurrence and
device: when any of the three changes, the stage discards the reply for the old
one. The screen shows unavailable lyrics differently from a failed read. A wait
for the lines or for their clock appears only after it has lasted a second.
Opening the screen after a failed read starts the read again. While playback is
paused or buffering, and after the observation's deadline has passed, the
highlight on timed lines stays at the last trusted position. [The
native lyrics reference](docs/stage.md#karaoke) describes how the lyrics are
read, how their clock works and how they are rehearsed, and
[DECISIONS.md](DECISIONS.md) records the outcome of the feature's live
deployment.

The laptop's Magic box also takes slash commands. [Magic box
commands](README.md#magic-box-commands) lists them and the show macros in
[magic-commands.json](plugins/magic-commands.json), and explains how the
transcript serves as the commands' console. The DJ agent's runs appear in that
console under the agent's own name.

## Keep the next two or three songs intentional

1. Read the current song, the real explicit queue and the recent history
   together.
2. Read the room: dancing, singing, conversation, requests and departures. Use
   [the playbook](PLAYBOOK.md) to respond quickly, then search the catalogue for
   actual candidates.
3. Keep two or three fitting songs at the front. While changing the order of the
   upcoming songs, leave the current song and the rest of the queue as they are.
4. Observe Spotify again after a queue change and at each change of song. Keep
   the plan short, so that a new signal from the audience can still change it,
   and do not program a long, fixed set.

```sh
python3 booth/dj.py history
python3 booth/dj.py directions
python3 booth/dj.py search 'Dino Dvornik'
python3 booth/dj.py front 'ACTUAL_QUEUE_UID_1' 'ACTUAL_QUEUE_UID_2'
```

`front` prints the complete queue order that would result, and it changes
Spotify's queue only when `--apply` is given. Take the UIDs from the current
`queue` result. The chosen occurrences move to the front in the order given, and
every other explicit occurrence keeps its order. When the whole order needs
changing, `order` takes a complete permutation of the explicit queue.

```sh
python3 booth/dj.py front 'ACTUAL_QUEUE_UID_1' --save /tmp/dj-front.json
python3 booth/dj.py apply /tmp/dj-front.json
```

Immediately before the write, the bridge reads the queue again and compares the
full queue, the current occurrence and the device with the plan. It sends one
write together with the queue's revision from that read, and Spotify applies the
write only at that revision.
When the observation has changed, the plan is rejected; read the new queue and
decide again. When the response to a write is lost, the write's outcome stays
uncertain, and the desk does not send it again. The output includes the result
as observed in Spotify.

To add a recording found by a search, use its exact URI and a stable request ID:

```sh
python3 booth/dj.py add 'spotify:track:SEARCH_RESULT_ID' --request-id 'set-next-001'
```

With `--front`, the desk waits up to 15 seconds for Spotify to give the request
an occurrence UID, and moves that occurrence to the front only if the queue, the
current occurrence and the device are unchanged apart from the new occurrence.
If the desk observes a manual change while it waits, it remembers that change
even if the queue later returns to its earlier state. The new occurrence must
first appear at the end of the explicit queue, where Spotify appends an
addition; if it appears anywhere else, the desk treats that as a manual
placement and leaves it for the DJ to review. A result with `frontPending` means
that the saved request needs inspection; do not submit it again. The command
prints the request ID to standard error before it submits the request, so the ID
is known even when the response is lost.

If Spotify Connect does not see the device but the standalone app still works,
inspect the app's complete queue before you consider adding the song through
the app's own interface. Check the exact link of the selected recording, keep
the current play or pause state, use Add to queue once, and check the new entry
and the order in the same app. Leave the original request and the uncertain
operation as they are. The service's next observation links the new entry to
the request, and the service then does not send the request:

- A pending request takes an occurrence of its recording that appeared after
  the request was created: an explicit queue entry or the current track
  becomes the request's occurrence, and the request becomes queued and then
  playing and played, as if the service had added it: the service shows the
  caption with the requester's name and the dedication, the now-playing state
  contains the requester and the dedication, and the dedication reminders below
  apply. A track that has already played since the request was
  created ends the request as played. The occurrences of the recording that
  the service saw when the request was created do not count, so a song that
  was already playing or queued then does not satisfy a new request.
- An uncertain request takes an observed occurrence of its recording in the
  queue or as the current track.

A `request_matched` event records each match of a pending request, with the
occurrence UID and the place where the service found it (`queue`, `current` or
`history`). Report the confirmation seen in the app separately until the
service's observation shows the match.

Before adding a recording, the desk compares it with the observed history, by
URI and by artist and title, after removing common suffixes such as "Remastered
2011", "Live" or "Radio Edit" from the title. Use `--allow-repeat` for an
intentional repeat. The check catches another recording of a song that has
already played. It compares only with the played history, so the seed catalogue
does not limit the songs that can be added.

## Stay present and respond quickly

Only one operator moves the event cursor and replies to the guests, and that
operator runs the guest listener ([PLAYBOOK](PLAYBOOK.md#the-guest-listener)
says who runs it and what to do with each event):

```sh
python3 booth/dj.py --operator 'night-dj' listen
```

`listen` keeps its cursor in the state directory and refuses to start while
another listener runs. `watch` runs the same loop without the lock, for looking
at the events with a cursor of your own (`--cursor`). The first read starts at
the present; later reads continue from the saved cursor, also after a restart.
The loop prints each batch before it moves the cursor past it. After a temporary
read failure it retries with the same cursor, and malformed data stops it with
an error. Recalled messages are left out of both the concise and the `--raw`
output. `--raw` prints the full event payloads and the full published state. The
concise output shows only the first six entries of a changed queue, so when an
operation needs the fresh full queue, use `queue`. The concise state shows how
many work records are in each state. The changed work records themselves are in
their `work_changed` events, and `inbox`, `message-info` and the raw state give
the details, so a quiet poll does not repeat every earlier outcome.

The watcher reports incoming events even while the agent is away; its polling
marks the watcher as running but does not mark the agent as available. The DJ
badge at the top right follows a separate, short lease, and only the designated
live DJ renews it, while actually attending to the session:

```sh
python3 booth/dj.py --operator 'morning-dj' presence online --agent-session 'morning-dj-20261117-a' --sequence 1 --lease-seconds 60
python3 booth/dj.py --operator 'morning-dj' presence offline --agent-session 'morning-dj-20261117-a' --sequence 2
```

Choose a new session identifier each time you start attending. Increase the
sequence for each later assertion; a retry of the same assertion sends exactly
the same sequence and payload, and the service accepts it without extending the
lease. While attending, send the next `presence online` each time you check the
listener's output, before the previous lease expires. A lease lasts 60 seconds
by default, and `--lease-seconds` accepts 30 to 120. At a handover or when you
leave, send `presence offline` for that session. A lease that is not renewed
expires even while the watcher keeps running or state.json stays unchanged. The
service keeps the leases in memory: a restart of the service clears them, and
`launch.py reload` hands them to the new code. Coding helpers do not renew the
live DJ's badge. `presence`, `status` and `watch` show `dj.llm` and `dj.watcher`
as separate fields, and they count the work records by state without listing
their history.

Before the Magic box searches the catalogue automatically, the stage decides
locally whether the text is a song query, and it does not search text that is
plainly conversation or an instruction about the interface. The DJ can override
that decision for one exact draft, read from the native box first:

```sh
python3 booth/dj.py composer --save /tmp/dj-composer.json
python3 booth/dj.py intent chat --draft /tmp/dj-composer.json
```

`chat` treats that exact text as a message, `music` searches the catalogue for
it, and `auto` returns the decision to the stage. These commands find the qtra
host through the record written by its launcher (`qtra-host.json`, with the
host's PID and socket), and they stop before sending anything when the host on
that socket has another PID. They send the request to the stage generation
reported as installed by the host, so a generation that is loaded but has not
run is not addressed. A stage whose editor is inactive refuses composer
requests. The saved draft records the guest, the editor instance, the draft
revision, the text and the mode (message or dedication), and `intent` applies
only when all five still match the box. When any of them has changed, the stage
refuses the cue; read and assess the new draft before trying again. A `music`
cue searches, but it does not select or submit a song. The draft's identity and
revision are used only between the desk and the stage. Text treated as a song
query can go to the catalogue search before it is submitted, and an explicit
`composer` read returns the full draft exactly. When the text is edited, the
stage cancels an automatic search already sent, by the search's unique request
ID, so an outdated lookup stops holding the catalogue.

Acknowledge a song request, a mood change or a description quickly, then take
the action that is actually required. Send each reply with a stable request ID
and the ID of the last message actually read:

```sh
python3 booth/service/djctl.py reply --json '{"requestId":"dj-reply-001","readThrough":123,"text":"Vidim zahtjev. Provjeravam sljedeće pjesme."}'
```

Reuse a request ID only to recover the same reply. `readThrough` marks the
guests' messages up to that ID as read; that is only a receipt. Record accepted
work and its outcome separately, with `work` below. For a description, search
the catalogue for candidates and resolve the description, by the ID from its
event, with exact URIs:

```sh
python3 booth/dj.py describe 'ona Bebekova iz kafane gdje nije sklopio oka zbog ljubavi'
python3 booth/dj.py resolve 'DESCRIPTION_ID' 'spotify:track:2QQYG5M39oAaxz3hbzfCB8' --note 'Željko Bebek: Sinoć sam pola kafane popio'
```

Resolving a description returns choices to the guest who asked; it does not add
them to the queue. `resolve --matches /path/to/matches.json` can supply an array
with one `{uri,basis,rationale,confidence,sources}` object per candidate.
`basis` is `title`, `literal_lyrics` or `semantic`; the optional `confidence` is
a number from 0 to 1, and each entry of `sources` is a `{url,label}` object. The
resolved track keeps this object as `track.match`. Explain whether a clue
matches the title, the actual words of the lyrics or the song's meaning. Keep
the links used for that judgment. The server stores the supplied sources without
checking them.

### Dedication reminders

The service reminds the live DJ of a request's dedication that has not been
arranged. When the request's occurrence is the next song (the first item of the
observed queue), and again when it plays, the service records a
`dedication_due` event with the request ID, the occurrence UID, `when` (`next`
or `playing`), the title, the artist, the requester's name and the dedication.
Each of the two reminders comes at most once per occurrence, and the listener
delivers them like any other event. A dedication counts as arranged when:

- the DJ delivered it with a `speak` or a `cue` that refers to the request in
  `dedicationFor`: `python3 booth/dj.py cue --for REQUEST_ID 'Text'`, or
  `"dedicationFor": "REQUEST_ID"` in the JSON body of `djctl.py speak` or
  `djctl.py cue`. A speak counts when its text was queued for speech or shown
  as a caption; or
- the service will speak it, or has spoken it, for that occurrence: speech is
  on and the dedication is waiting for preparation, being prepared or ready,
  or the automatic dedication of that occurrence is queued, starting, speaking
  or completed.

The service sends reminders only for a request that has a dedication. The caption that the service
shows when a request enters the queue does not count, because it is shown
before the song. On a reminder, deliver the dedication at the song's opening
with a speak or a cue for the request.

## Distinguish receipt, work and outcome

A read receipt means that the message was seen. The first work record for a
message accepts it, and the acceptance time is recorded then. Migrated work
records keep an unknown acceptance time through later status changes. An orange
`active` mark means that someone is working on the message now. Work that waits
for review or deployment, and blocked work, have states of their own (`waiting`
and `blocked`).

```sh
python3 booth/dj.py work active 123 --summary 'Checking the requested transition'
python3 booth/dj.py work waiting 123 --summary 'Implementation is awaiting native review'
python3 booth/dj.py work completed 123 --outcome 'The requested change is deployed' --evidence 'Actual commit and observed deployment result'
python3 booth/dj.py message-info 123
```

Use real message IDs and evidence. `completed` requires an outcome and evidence,
`cancelled` requires an outcome that gives the reason, and `active`, `waiting`
and `blocked` require a useful summary. When an `active` record's lease expires,
the record becomes `unconfirmed`: the recorded work stays, and the service does
not mark it complete. Read receipts, replies and the passage of time do not
finish work. Reconcile old unresolved items with the request inventory and with
the changes actually delivered.

`message-info` requires the admin token. It returns the source declared by the
caller, the guest ID, the HTTP peer seen by the service, the operator label, and
the times when the message was delivered, accepted and read. Together they show
how the message reached the service. For older messages stored without origin
data, the origin is reported as unknown. A message submitted explicitly as a
test fixture has the `test` role and produces a `test_message` event, so it
stays out of the guests' ordinary messages.

## Change the show without interrupting the song

```sh
python3 booth/dj.py cue 'Robot je došao samo na jednu pjesmu. Prije tri sata.'
python3 booth/dj.py visual cocktail
python3 booth/dj.py visual --clear
```

A visual cue applies to the current occurrence UID, and it ends by itself when
the next song starts. [Visual plugins](plugins/visuals.md) describes the
motifs, the procedurally drawn robots, the 60-second cycle of forms that runs
independently of the songs, and the extension points. The cycle goes through
disco, streamers, conga, stadium, kolo, tram and matrica; matrica draws the
stage's discrete-event controller while it runs. The props that follow the
songs keep their own timing. Vary rhythm, scale, colour and humour as the room
responds; the show kept from the LARICS night is only a modest starting point.
The book's photographs are optional and can stay switched off.

## Rehearse speech and karaoke quietly

```sh
python3 -B booth/rehearsal.py --json
python3 -B booth/render_voice.py --json
```

The first command tests timing, identity, cancellation, control of the mixer and
failure paths under a guard that blocks starting processes and network access.
The second allows only the reviewed commands that render to files, measures real
Croatian speech and an offline mix of it over synthetic tones, and removes its
WAV files unless an export is requested. Neither needs the player used at the
party. [REHEARSAL.md](REHEARSAL.md) gives the full procedure and the meaning of
each result.

Prepare a dedication before the selected occurrence starts. Tie karaoke to the
exact recording and occurrence, and do not interpolate the playback position
past the deadline of the source's clock. On a new installation speech stays off
until someone switches it on (`speechEnabled`). A pause, a skip, a change of
output, or preparation that was not ready in time cancels the pending
announcement. A speech process that completes and audio that measures well do
not show that the intended words were heard on the intended speakers.

At closing time, keep the playback state chosen by the host. Silent engineering,
screenshots and rehearsals work without pausing or resuming playback, switching
the provider or changing the audio routing. A rare performance from an external
source needs its own handoff, prepared in advance; an ordinary request or a
failed dedication stays with Spotify.

## Documents and material

| Material | Purpose |
| --- | --- |
| [PLAYBOOK.md](PLAYBOOK.md) | Reading audience signals, deciding on the queue quickly, handling requests and transitions, and the procedures for performances |
| [LESSONS.md](LESSONS.md) | The concrete failures of the LARICS night and the mechanisms that address them |
| [DECISIONS.md](DECISIONS.md) | The user's exact requests, later corrections, disputed authorship of messages and the outcome of each implementation |
| [seeds/music-directions.json](seeds/music-directions.json) | Broad musical directions with verified examples, open to additions |
| [plugins/visuals.md](plugins/visuals.md) | The reusable visuals, and how to choose artwork for a song, preview the visuals silently, extend them and replace them during a live change |
| [REHEARSAL.md](REHEARSAL.md) | Silent checks, speech actually synthesized to files, and the checks that show a performance is ready |
| [Service reference](README.md) | Details of the API and the command line, the state, installation and recovery |
| [Native stage](docs/stage.md) | Building the stage, checking its interface on a private display, and the native controls |
| [The party's controller](docs/controller.md) | The actions routed by the stage through its discrete-event controller, how to read and change its rules while the stage runs, and the board drawn by the matrix act |

`dj.py` is the entry point for the commands, and their implementation is in
`booth/service/desk.py`, beside the service. `dj.py <command> --help` lists a
command's options. The global options `--url`, `--data` and `--operator` go
before the command. The service's credentials stay in the local state
directory, and the guest page does not receive them.
