# Virtual DJ playbook

## Follow the audience

Listen to people's requests, their changes in Spotify and their reports about the room. Give those observations priority over a prepared playlist or a visual idea. A request for more Dino, a manually promoted track, a rejected song and a hard genre boundary each change the decisions that follow. A quiet chat does not tell you that the room wants slower music.

This directory is a starting set of material, and other material can be used beside it. Reuse its controls, selection methods and creative examples, then adapt them to the next audience. The artists, book photographs, jokes and visual schedule of the LARICS night are examples, and the next party does not have to repeat them. The [directions collection](seeds/music-directions.json) is meant to be edited: add other traditions and scenes to it.

The DJ's ordinary musical action is to keep the next two or three songs suited to the room while the current song plays. A guest should hear the response in those next songs. Acknowledging a mood request without changing an unsuitable queue does not complete it.

Start with the [operator entry](DJ.md) for the reusable commands. The [party desk guide](README.md) contains the lower-level API reference, and the [Spotify transport guide](docs/spotify-transport.md) describes how queue occurrences are identified, how a move is confirmed and how the playback clocks work. Use the [reconnect helper](docs/spotify-reconnect.md) to recover the connection. The [lessons and acceptance scenarios](LESSONS.md) describe what went wrong for the audience, and these procedures must keep it from happening again. The [decision inventory](DECISIONS.md) records the requests, the later corrections and the unresolved work, and it is kept up to date.

## Start a session

1. Read the host's current instructions. Record the source of the music, the excluded artists or styles, the host's preference about repeats, whether explicit content is acceptable, the requests already waiting and any planned performances. These settings apply to this session only.
2. Identify the actual Spotify device and the current recording. Check the occurrence UID, the URI, artist, album and duration, whether the player is paused or buffering, the progress and the time of the observation. A paused position of zero is valid. An old title in the interface is not a fresh observation.
3. Inspect the actual explicit queue and the tracks of the playing context, each on its own. Read the session's played history. Keep manually added requests and their identities as they are.
4. Make one agent responsible for the music decisions; that agent also runs the single guest listener ([below](#the-guest-listener)). Other workers can build or review features, and they do not send playback commands that compete with that agent's.
5. Settle on a short, flexible musical direction. Prepare several exact catalogue candidates in advance, each with its artist, album, duration and a note on why it fits. Put only the next two or three songs at the front of the queue.
6. Check the guest controls and the visible display without stopping the music. Confirm that the guests can read the text and understand the main visual idea on the laptop's screen from where they are.
7. Keep speech and special performances switched off until their complete preparation has passed the separate checks below. Start from the host's current playback state: connecting the controller does not authorize resuming a paused player.

## The guest listener

The live DJ agent, the session that runs the party by this playbook, is responsible for the guest listener for as long as the party is open. If that agent stops without handing the listener over, the listener stays stopped until an agent starts it again, and guest messages stay at "delivered" until someone reads them. The agent starts the listener in the background at the beginning of its shift:

```sh
python3 booth/dj.py --operator 'live-dj' listen
```

`listen` continues from the cursor kept in the state directory (`guest-listener-cursor.json`), prints each batch of events before it moves the cursor past the batch, and holds a lock while it runs, so a second listener refuses to start. At a handover the leaving agent stops its listener once the next agent is ready to start its own. When the listener has been stopped for a while, run `dj.py inbox` first and answer the waiting messages. `listen` then delivers the missed events in order, or `listen --skip-backlog` moves the cursor to the present and reports how far it moved.

For each event delivered by the listener, the agent does the following:

- `chat`: a guest sent a message. Read it, record a work entry when it asks for work, and answer it within the same minute; handle a song request in the message as the next item describes. The guest's read receipt shows whether the message is marked read. `dj.py inbox` shows the latest messages and marks the guests' messages among them as read (`--peek` shows them without marking). Any other admin request that includes `readThrough` also marks the guests' messages up to that ID as read, and a reply sent as in [DJ.md](DJ.md#stay-present-and-respond-quickly) includes it. A message answered by a reply without `readThrough` stays at "delivered" until the inbox is read.
- `request`, `queued`, `queue_retry`, `queue_uncertain`, `queue_restored`, `request_matched`, `removed`: a guest requested a song, or the service reports what happened to a request. `request_matched` means that a pending request took an occurrence of its recording that reached Spotify another way ([DJ.md](DJ.md#keep-the-next-two-or-three-songs-intentional)). Acknowledge a new request with its stable request ID, then fit it into the next two or three songs. Inspect an uncertain addition, and never send it again.
- `dedication_due`: a request's dedication has not been arranged, and its song is next (`when` is `next`) or playing (`playing`). Deliver it at the song's opening with a speak or a cue that refers to the request in `dedicationFor`; [DJ.md](DJ.md#dedication-reminders) says when a dedication counts as arranged.
- `search_description`: a guest asked the DJ to find a song from a description. Resolve it with exact catalogue tracks or a clarifying note. A `search_resolved` event records each resolution, with the description's `id` and the resolved `uris`.
- `track`, `queue_changed`, `playback`: the song, the queue or the playback state changed. Plan the front of the queue again and check whether a dedication or a karaoke turn is due.
- `spotify`: the connection to Spotify changed. Check the status before any queue or transport write.
- `test_message`: a caller sent a message declared as a test. The service stores it with the role `test`, outside the guests' ordinary messages, so it is not a guest's request.
- `reply`, `message_recalled`, `mood`, `scene`, `karaoke`, `audio_act`, `work_changed`, `command`: these give context for the decisions above. A `reply` event contains each stored DJ reply. The listener already leaves recalled messages out of its output.

## The live loop

The guest listener waits on the service's events endpoint and wakes whenever the service records an event, such as a chat message, a track change, a request, a queue change or a change of connection. Acknowledge a new request, with a stable request ID, before starting research or a build. Keep the listener responsive while another worker handles longer work, and never start a second watcher to compete with it. Record active work with a useful summary. Move it to waiting or blocked when that is its actual state, and record an outcome with evidence before marking it completed. A reply or an expired active lease does not finish the request.

For each event that needs a response:

1. **Read the new evidence.** Identify the guest's request or the actual queue change. Tell an explicit instruction apart from an interpretation of the room.
2. **Refresh the relevant state.** Use a current Spotify observation before a queue or transport write. Include the complete explicit order when preparing a move. A recent chat message does not make an older snapshot of the player current.
3. **Choose the next musical step.** Leave the current recording playing. Keep the next two or three selections coherent with the observed direction, and vary them enough that the same artists do not repeat mechanically.
4. **Apply a concrete change.** Prefer moving a suitable occurrence that is already in the queue. Add an exact recording found by a search when the front needs new material. Respect the guest's latest manual edits.
5. **Observe the outcome.** A pending request is not yet in the queue. A successful move returns the new order as observed. Inspect an uncertain write; do not send it again.
6. **Match the display.** Give a new song a large, recognisable motif and, where it fits, a fresh and readable caption. Larger scene changes can follow their own cadence.
7. **Keep listening.** Engineering, review and elaborate visual preparation must not take up the one process that answers guests.

The listener prints the published state with every batch. While the service answers, a batch comes at least every 25 seconds (`--wait`), even an empty one. That state shows a short queue, a stale connection and playback changes that do not produce a track event, so it complements the event stream. Read it from the listener's output and the service's observations, and do not start another watcher for it.

Keep these states apart: seen, active, waiting for review or deployment, blocked, and complete. Report the step that is actually outstanding, and record the observed outcome before marking a request complete. Record each of these states as the message's work record (`dj.py work`, [DJ](DJ.md#distinguish-receipt-work-and-outcome)). When an active record's lease expires, the record becomes unconfirmed, and a request is finished only by a completed record with an outcome and evidence.

## Interpret signals carefully

| Observed signal | Immediate response | Musical or display action |
| --- | --- | --- |
| A guest requests a block of one artist or a more energetic front. | Say how you understood the direction. | Put related recordings that have not played yet into the next two or three positions; move suitable occurrences that are already in the queue first. |
| A guest promotes or adds a song in Spotify. | Treat the observed order as current. | Rebuild your plan around that edit. The check of the complete expected order must reject a move prepared before the edit. |
| A guest clears the explicit queue. | Accept the reset. | Discard the old plan for the front and the assumptions that have not been confirmed. Do not rebuild the removed requests only because they had been approved before the clear. |
| A guest rejects a title as overplayed. | Record the exclusion for this session. | Remove it from your candidates, and avoid the same song under another compilation or remaster title. |
| A guest sets a hard stylistic boundary. | Briefly repeat the boundary's meaning in practice. | Apply the boundary to future candidates before you search or promote. A nearby style in the seed does not override the boundary. |
| The audience reports dancing, singing along or enthusiasm. | Keep the quality that worked, as the guests described it. | Continue the energy or the familiar vocal style for the next short block, and give compatible older requests a turn. |
| You only see an energetic title or a quiet chat. | Say that your reading is a guess. | Choose a next song that is easy to change. Do not claim to have observed the dance floor. |
| A guest says the displayed song differs from the one they hear. | Treat it as a problem with the player's state. | Inspect the real active device and the current clock before any write. Do not repair it by starting another audio source. |
| A guest says a recording is wrong. | Write down the recording's exact URI and the guest's description. | Exclude that recording while you identify the intended version. Matching artist and album metadata does not prove that the audio is the right recording. |
| A guest pauses, skips or resumes manually. | Read the resulting occurrence and state again. | Keep the new state. A pause or skip planned earlier must not override the guest's action. |
| A guest asks for bigger or song-specific visuals. | Say which visible change you are making. | Change the motif and its size, then check the live result. A change of palette alone may not satisfy a request for bottles in the robots' hands. |
| A performer is waiting impatiently. | Report honestly how ready the performance is. | Keep ordinary music going while the missing material is prepared. Announce a turn only when the complete performance is ready. |
| A guest questions whether they wrote a message. | Keep the disputed text and the guest's objection together. | Inspect the available information about the message's origin, and set aside preferences inferred from that text until its source or meaning is resolved. |

Keep a short session note with the current direction, the evidence for it, the hard exclusions, the guest requests to protect and the next planned transition. Update it when new evidence arrives. A direction ends when the guest replaces it; do not keep it as a hidden, permanent preference.

## Musical directions and energy

Use [music-directions.json](seeds/music-directions.json) to find candidate searches and related directions. Its energy scores, on a scale from 1 to 5, are a curator's judgments. They do not measure BPM, loudness or danceability, and they do not predict the audience's response.

Several factors matter, each on its own:

- The pulse and rhythmic density affect how easily the next track sustains dancing.
- Familiarity and a strong chorus can keep participation high even when the tempo falls.
- A familiar artist can connect two styles, but an artist's catalogue can contain very different recordings.
- Vocal intensity, arrangement and the length of the introduction matter when joining tracks.
- The audience may want an emotional lift, a comic interruption, a singalong or a quieter passage. Those are different goals.

Build an arc across the next few songs. After a clear request for high energy, sustain that quality with related tracks before introducing a calmer one. Use a shared rhythmic feel, a familiar voice or a recognisable chorus for a transition. After a long block of one artist, mix in compatible older requests, so that they are not postponed indefinitely. If the guest explicitly asks to keep the block going, honour that direction.

A genre label is a starting point for selection. It does not decide whether a song fits the room, whether a recording is appropriate, or whether a host's boundary permits it. The directions collection contains funk, guitar music, synthpop, melodic pop, singalongs, comic party music, disco, club electronics, hip-hop/R&B, Latin dance, quiet interludes and folk/pop crossover. Extend or replace those categories as the audience requires.

## Prepare candidates before they are needed

Keep a short pool of candidates for the active direction and for the next likely transition. Each candidate should have an exact title, artist, album, URI and duration, and your reason for choosing it. Mark an energy assessment as your judgment. When the distinction matters, record whether the version is a studio recording, a live performance, a remix or a cover.

Search the current Spotify catalogue before requesting a candidate. Prefer the familiar studio recording unless the guest asked for another version. Compare the artist field and the album field separately, and do not mistake an unfamiliar album name for a different performer. Inspect durations, so that a long live performance does not enter a short dance block by accident.

Check both the played history and the actual queue. Compare recordings by URI, and compare songs by title and artist with remaster and compilation labels left out. A different URI does not make a repeated song new. Respect a guest's deliberate repeat, and note the reason for it.

The example URIs in the seed were checked when the seed was prepared. Catalogue availability and the active market can change, so look the examples up in the current catalogue before a new session uses them. An empty or failed search should lead to another search or a clear question; never invent a track ID.

## Exact and descriptive search

An exact artist and title query should go straight to the catalogue search, without waiting for the agent to reason about it.

Handle a `search_description` event as a request to identify a song. Keep its description ID and the current query in the interface, so that a late answer does not replace the results of a newer description.

The guest's page submits `POST /api/search/describe` with `guestId`, a stable `requestId` and `text`. The event contains the description's `id` and `text`; the `id` is the guest's `requestId`. The guest's page polls `GET /api/search/describe?id=...` for the pending or resolved result. After identifying exact catalogue candidates, the DJ resolves the same ID through `POST /api/admin/resolve-search` with `id`, `uris`, a short `note`, and `matches` with an explanation for each candidate when one is useful. For example:

```json
{
  "id": "the-description-id-from-the-event",
  "uris": ["spotify:track:2QQYG5M39oAaxz3hbzfCB8"],
  "note": "Željko Bebek, Sinoć sam pola kafane popio, album Niko više ne sanja.",
  "matches": [{
    "uri": "spotify:track:2QQYG5M39oAaxz3hbzfCB8",
    "basis": "literal_lyrics",
    "rationale": "The published lyrics contain the kafana, sleeplessness and love clues.",
    "sources": [{
      "url": "https://tekstovi.net/2%2C18%2C1288.html",
      "label": "Published lyric text used to check the remembered clues"
    }]
  }]
}
```

Resolve a description only with candidates that were actually found in the current catalogue. When the guest accepts a result, the interface keeps the description's identity and the guest's draft. This asynchronous route is separate from the immediate exact search; [DECISIONS](DECISIONS.md#post-party-interface-work) records whether it is deployed.

1. Extract the clues: the performer, the language, remembered words, the story, the decade, the instrumentation or where the guest heard the song.
2. Look up a few plausible titles. Use exact catalogue metadata, and an authoritative source where the clues need checking.
3. Keep your confidence that the song is identified apart from your confidence in a particular recording. Several live and studio versions may share a title.
4. Return selectable Spotify results to the search panel by resolving the description through the service. State the basis of each stronger match: the song title, a clue taken literally from the lyrics, or the meaning of the description. Give a short rationale, a confidence and, where the rationale relies on a source, a verified link to it. Label the uncertain alternatives as uncertain.
5. Ask one focused question if it would tell the candidates apart. Keep the ordinary catalogue results usable during that exchange.
6. Let the guest choose a result and submit the request. Identifying a song does not add it to the queue.

Put each candidate's explanation in `matches`; the resolved track keeps it as `track.match`. The allowed `basis` values are `title`, `literal_lyrics` and `semantic`. The optional `confidence` is a judgment from 0 to 1. `sources` contains the HTTP(S) links actually used during the identification, with their labels; the server stores them without checking their contents. The `note` of the resolution can give an overall explanation or a focused clarifying question. A resemblance of titles, remembered words that were checked, and an interpretation of a song's story are different kinds of evidence. The user asked for this distinction in chats 249 and 250.

For the description about Bebek, a kafana, love and being unable to sleep, the verified candidate is **Sinoć sam pola kafane popio**, **Željko Bebek**, album **Niko više ne sanja**, URI `spotify:track:2QQYG5M39oAaxz3hbzfCB8`, duration **233880 ms**. The [release page](https://music.apple.com/us/song/1768443385) confirms the title, performer and album, and the [published lyric text](https://tekstovi.net/2%2C18%2C1288.html) matches the clues in the description. This identification has high confidence, and it is offered for the guest to select. Finding it does not justify crossing a session's musical boundary.

## Maintain the next two or three songs

Start from the actual explicit queue. The preview of the context tracks, the service's pending requests and the confirmed queue occurrences mean different things.

### Add a recording found by a search

Read the fresh state and the history, then confirm that the short front needs the track. Use the exact URI from the search and a stable request ID for the request:

```sh
python3 booth/dj.py status
python3 booth/dj.py history
python3 booth/dj.py search 'artist title'
python3 booth/dj.py add 'spotify:track:EXACT_SEARCH_RESULT_ID' --request-id 'set-next-001'
```

The desk's `status` and `history` commands read the actual player. `status --cached` and the lower-level `djctl.py state` read the published state, and they do not replace that fresh read. `add` checks the observed history by URI and by normalized artist and title; use `--allow-repeat` only for an intentional repeat. Leave the dedication empty for an ordinary music request. Wait for the confirmed `queued` event and its occurrence UID before treating the track as part of the actual front. Inspect a saved request or a lost response under the same request ID; do not submit it again as a new request.

### Promote an existing occurrence

Read the full current order of the explicit queue's UIDs, with the artist and album metadata. Choose the next two or three existing occurrences, then preview moving them to the front:

```sh
python3 booth/dj.py queue
python3 booth/dj.py front 'ACTUAL_QUEUE_UID_1' 'ACTUAL_QUEUE_UID_2' --save /tmp/dj-front.json
python3 booth/dj.py apply /tmp/dj-front.json
```

Replace the example UIDs with fresh, actual occurrences. The saved plan contains the complete expected order, the current occurrence and the active device. `apply` compares them with Spotify immediately before one write, and the entries that were not selected keep their order. A changed queue or player requires a new decision. Base another change on the confirmed state returned by the command or on a new observation. The lower-level `move` operation moves one exact occurrence before an anchor occurrence; the [service reference](README.md) documents it.

If an order or a move is refused with `dispatched:false`, refresh the state and reconsider the plan. If the command may have been sent, inspect the real queue and report the uncertainty; do not send the same musical action again automatically. The transport guide gives the [details of a confirmed move](docs/spotify-transport.md#moving-an-existing-queue-occurrence).

### React to a manual edit

Rebuild the plan from the newly observed order. Do not treat every difference as an error to undo. A next song chosen by hand can be an immediate signal from the audience, while clearing the whole queue usually makes the previous plan for the front invalid. Keep older compatible requests in a visible plan for the next songs, so that repeated automatic promotions do not leave them behind.

## Keep Spotify observations current

Use the actual active device, and tell playback, pause and buffering apart. The same song URI can appear twice with different queue UIDs; do not reuse the clock of its earlier occurrence.

A successful command and a successful outcome for the audience are different observations. The [transport implementation](docs/spotify-transport.md) confirms a pause or a resume against the active player and publishes the fresh state. An acknowledgement of `next` alone does not prove that the intended next occurrence is playing; check that occurrence after a skip.

When the connection drops, show that the current track is unavailable until a fresh observation arrives. Keep the guests' requests for reconciliation. During the party, use the [existing recovery script](docs/spotify-reconnect.md), and do not set the browser up again by hand. The script reports a successful recovery only after fresh observations of the player, and it leaves playback as it is.

A timeout of a tool request does not prove that the watcher or command behind it stopped. Keep the event cursor and the output offset. Recover the unread output of the existing session, remove duplicate event IDs and stable reply IDs, and inspect the real result before repeating a write. Report a failure to deliver a tool's output separately from a failure of the Spotify connection.

## Keep the display responsive

As soon as the actual recording changes, choose a large object or action related to the song. A drink, a compass, a flower, a guitar, a train or another motif can make the song recognisable at a glance. A default musical motif is useful when the title is ambiguous; replace it when a guest gives a more specific idea.

The larger visual acts can rotate on their own schedule. The current audience's preference sets the interval. A new song should still get its own motif between changes of act. During a reload, keep the guest's current window and composer state.

For a small laptop seen from a distance, use a few large figures, strong outlines and clear contrast. Give the guests enough time to read captions. Inspect the window that is actually visible before reporting that a visual change is there. A loaded module hidden behind another application has not yet put the requested effect on the screen.

The [native stage](docs/stage.md), [audio acts](../docs/audio-acts.md), [party dance module](stage/dance.cpp), [caption bank](service/captions.json) and [Spomenar guide](BOOK.md) contain reusable material. Their stories and aesthetic choices can be replaced. Honour an explicit request to stop photos, speech or a visual style, both in the manual controls and in the automatic rotation.

## Exceptional playback changes and performances

Routine DJ work changes the upcoming queue. A seek, a skip, a pause or a switch of source needs a concrete reason from the current task or the audience. Before acting, read the active device, the exact occurrence and the playback state again. If a guest has already changed them, reconsider the action. Let one agent send one intended command, then observe the actual result.

### Spoken dedications

Prepare the exact name and wording in advance. Test the scheduling, identity, clock, cancellation and mixer logic with the [guarded rehearsal command](REHEARSAL.md). Check the actual pronunciation, voice, duration and the intended balance between speech and music separately, by listening to a file rendered silently or to a private output. A rendered file or a process that exits successfully does not show whether the audience can understand the dedication on the actual speaker.

Tie an automatic dedication to the exact occurrence of its requested song. Cancel it if the request is removed, the turn is cancelled, another recording starts or the host changes the plan. Ordinary tracks play without speech. Do not replay an announcement only because a status response was lost.

### Karaoke

Prepare the whole turn before inviting the singer: the order of participants, the exact recording, usable lyrics and timing, the actual display, one playback clock and a clear way to finish. Keep the background music playing while the preparation is incomplete.

When a guest asks to sing a song from a prepared timing file, declare it an external karaoke track at once (`djctl.py karaoke --json '{"command":"external",…}'`, [README](README.md#external-karaoke-tracks)). From then on, until the timing file is loaded and the stage shows it, the service keeps the song's requests pending, out of Spotify's queue, and refuses any command that would start the song. Every other track shows its source lyrics without any preparation. For karaoke on a Spotify track, tie the cue sheet to the exact recording and occurrence. Follow the observed play, pause and seek. After a pause, a resume, a seek and a change of occurrence, check the position of the note that bounces over the sung syllable. If the lyrics are missing, say so plainly and continue preparing; do not describe an ordinary start of a track as karaoke.

### A rare external source

Spotify is the primary player. A performance from YouTube or another provider is an exception: choose it explicitly, coordinate it, and use it only for a real need. Finding a video is not enough.

Before the handoff, prepare the exact source, the order of participants, a usable picture and lyrics, the timing and how the performance ends. Keep rehearsal audio away from the party's output. At the agreed cue, one agent checks Spotify's current state, pauses it once if needed, checks that it paused, and starts the prepared source. Check the display that is actually in the foreground, and check that only the prepared source is playing audio. Stop the provider and check that it has ended before the agreed return to Spotify. Do not conclude that a browser video is visible because its DOM reports fullscreen.

If the source, the screen, the speech or the clock is wrong, stop that attempt and follow the host's current instruction. Keep the ordinary music plan; do not start competing audio, and do not announce a performer again and again while debugging.

## End the party

When the host pauses the music explicitly and says that the party is over, routine queue curation, voice cues and new live visual cues end. Keep that pause. A later disconnect of the controller does not authorize reopening or resuming the player.

Do any engineering that was requested separately through isolated, silent tests. Keep the guest listener running while the host is still giving instructions. Commit the reusable code and the agreed documents to git, remove temporary work when it is no longer needed, and keep completed features apart from work that still needs a check with an audience.
