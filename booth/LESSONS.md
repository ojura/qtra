# Lessons and acceptance scenarios

## Judge the result in the room

The audience judged the karaoke and dedication attempts to have failed. The user reported that the speech could not be heard, that other music briefly played at the same time, that the words lost synchronization with the song, that a song stopped again after it was resumed by hand, that the performers were called in the wrong order and that the wrong application was on the screen. Those reports decide the outcome. An internal speech result of `played`, a media time that kept advancing or a command that completed did not show that a performance succeeded.

Before the next party begins, the booth needs tools that work and procedures that have been practiced. [PLAYBOOK.md](PLAYBOOK.md) describes how to run the party. This file connects the recorded audience feedback to concrete requirements for the implementation and for rehearsals. Start from these cases, and add a case whenever a different audience or setup shows another failure.

## What must change

| Audience feedback | What failed | Required behaviour | Acceptance case |
| --- | --- | --- | --- |
| Chat 29 asked for a listener that wakes as soon as a message arrives. Chats 170 and 171 asked for the night's work to become tools, so that the agent stops working everything out from scratch. | Engineering work used up the attention needed for answering guests and managing the next songs. | Keep one event listener running, prepare candidates from the catalogue in advance and use the operations that already exist. Keep music decisions apart from feature development. | A guest message that arrives during a build wakes the listener, gets exactly one reply and stays linked to its work record. |
| Chat 74 reported that the screen showed a different artist from the one playing, and chat 127 asked the agent to coordinate closely with Spotify's actual playback before changing anything. | The controller and the public display could show an old state, or the state of a player that was not active. | Observe the device that is actually active, with its occurrence and clock. Reject synthetic local state, and clear stale metadata from the public display on disconnect. | Feed in an old browser title and a newer clock from the active player, then a disconnect. The display follows the active player, and the stale metadata disappears. |
| Chats 113 to 115 reported that the guest resumed the music and an agent stopped it again. | An agent's command, based on a state older than the guest's resume, overrode the resume. | Immediately before an exceptional transport change, read the current occurrence and playback state again. Only one agent sends transport commands. | Between planning and dispatch, change the active occurrence, or pause or resume playback. The stale action is refused or reconsidered, and it does not reach the new target. |
| Chats 40, 71 and 96 to 98 asked for karaoke with the words marked syllable by syllable, and asked where the words were while the singer waited. | The recording started as an ordinary track before the lyrics, timed syllable by syllable, were ready. | Before the invitation, prepare the exact recording, the cue sheet, the rendering on the stage and the timing. | A turn whose lyrics are missing or whose recording does not match stays unready and does not send its invitation. |
| Chats 110 and 111 reported that the speech could not be heard and that other music played for a moment at the same time. | A successful process exit and the intended ducking of the music were taken as proof of a clear announcement. | Rehearse the exact voice and phrase on an isolated output, with measured levels for the speech and the music. Bind the announcement to its intended turn. | Render the phrase with music into a private sink and capture it. Check the gain envelope, the duration, clipping, cancellation and the restored level while the laptop stays silent. |
| Chats 119 to 124 reported that the words lost synchronization, that the wrong title was visible and that the performers were called in the wrong order. | The browser's state, the visible desktop, the audio and the invitation were not coordinated as one turn. | Before one controlled start, prepare and verify the order of the participants, the identity of the source, the visible window and a single clock. | A browser whose DOM is correct but whose window is hidden does not count as a visible performance. A stale source or a change in the order of participants stops the cue. |
| Chats 130, 131, 135 and 172 made Spotify the main player and other sources an exception. | Playback from another provider in the background disrupted the DJ's ordinary work. | Use Spotify for the normal set. Switch to another source only for a concrete, exceptional need, in one coordinated handoff. | Ordinary searches, inspections of a provider's link and rehearsals never start a second audible source or pause Spotify. |
| Chats 133 to 139, 149 and 155 asked the agent to work actively on the queue and keep the current energy. | Replying with acknowledgements and only appending requests to the queue did not keep the front of the queue in line with the room. | Keep a rolling plan for the next two or three songs, and move forward suitable occurrences that are already in the queue. | When the room turns more energetic, the agent puts concrete, suitable songs at the front, keeps the guest requests that fit and leaves the current song playing. |
| Chat 145 rejected an overplayed song, and later the queue was cleared by hand. | Playing a song again, or restoring an old plan, could contradict a clear new preference. | Keep a record of excluded songs and of the songs already played. Take a queue cleared by hand as a new starting point. | By default, the other URIs of a title that has already played, such as its compilation and remaster versions, are filtered out. An old plan does not rebuild a cleared queue. |
| Chats 31, 55, 151 and 153 asked for fresher acts, and later stopped the photographs from the book. | The guest asked for more visual variety, and the automatic rotation did not provide it. | Store the current display preference persistently, and treat a change of song separately from a change of the larger act. | With photos turned off, the setting survives a restart, and both manual and scheduled photos are refused. A new song changes its motif without resetting the interval between acts. |
| Chats 159, 160, 165 and 166 asked for bottles and glasses, a visual for each song, and visuals readable from a distance. | Small, generic movement and a change that was prepared but not deployed did not show the requested visuals. | Use a large, recognisable prop, check the frames that are actually visible, and report the deployment only after seeing them. | A private preview at the size of the laptop's screen clearly shows the object held by the robots. A real new recording updates the motif, and the sidebar and the draft stay as they were. |
| Chats 93, 107, 112, 175/176, 179/182 and 185/186 refined the interaction. | The interface was harder to use because it did not show clearly when a message was being processed, its layout moved, its scrolling got in the way, the pointer was tiny, the contrast was low and exact search waited for the agent. | Give explicit feedback, keep the layout's geometry stable and return catalogue search results immediately. Implement the host's latest choices about the interaction. | While a guest reads older messages, a reply does not pull the view down before the current inactivity interval has passed. After the guest sends a message, the view follows the true bottom. An undo of the latest message not yet picked up for processing restores the draft exactly. |

## Music curation needs an explicit plan

Asking to keep the front of the queue energetic was not asking to interrupt the current song. To respond usefully, choose the next few recordings, confirm their actual order in the queue and keep listening to the room. Record in the plan why those tracks fit the current signal from the room and which older requests will follow them.

The guarded move operation built during the party is useful because it keeps the Spotify occurrence UIDs and the rest of Spotify's internal queue (the previous items, the context tracks and the delimiters) and changes only the order. It helps only when the agent uses it promptly to follow the audience's direction: a working move endpoint does not choose a coherent set by itself.

Include these cases in the queue rehearsal:

- A guest adds an energetic request while calmer songs are already queued.
- A guest asks for a long block of one artist, then later asks to mix the older requests back in.
- The same recording is in the queue twice, with different UIDs.
- Someone reorders the queue by hand after a move has been prepared.
- The guest clears the entire explicit queue.
- A move is acknowledged, but the resulting order is never confirmed.
- The response to an add request is lost after dispatch.
- The current song ends and the next one starts while a plan is being worked out.

The expected result is a next sequence chosen on purpose and one dispatch for each intended action. The guest's edits are kept, and the current song plays on unless the guest explicitly asked for a transport change. The [transport tests and implementation](docs/spotify-transport.md#verification-and-deployment) cover the move operation itself, and the direction examples in the seed ([music-directions.json](seeds/music-directions.json)) add the scenarios for musical decisions.

Treat the artist and the album as separate, labelled fields. During the set, the album name **Svicky** was briefly taken for the artist of **Ritam moj**, as if the wrong artist's recording were playing. Spotify's exact metadata and the label's release information confirmed that **Dino Dvornik** is the performer, so a move to correct the track would have been unnecessary. For this reason the playbook asks for the artist and the album to be compared as separate fields, and for a check before any correction based on the title.

## Silent performance rehearsal

The user's requests after the party (chats 170 and 246) authorize thorough testing in silence. Keep the real Spotify player paused and leave the user's audio routing as it is. Rehearse with isolated player fixtures, a private Qt display, and a private audio output or captured files. Muting one application is not enough while another process can still play through the party speaker.

At the checkpoint of the post-party consolidation, the native player's pause was confirmed. During the investigation, the agent was allowed to run tests without side effects under the guard, use its own private fixtures and render to files offline with reviewed commands. Live control of the player, audio output, native input and deployment were on hold. The unexpected resume and the disputed messages are explained under [Transitions and resumes on 17 November](#transitions-and-resumes-on-17-november). The [current state](DECISIONS.md#current-state) in the decision inventory records the later changes to these limits.

The [guarded rehearsal command](REHEARSAL.md) tests the karaoke and speech logic with fake clips, fake processes and fake Pulse streams, and it tests the voice renderer with fake executors and its command line with a fixture renderer. A passing run covers that scheduling and mixer logic. The questions below about rendering, synthesis, captured audio and pronunciation have results of their own, and a person has to listen on the intended speaker to judge whether the speech can be understood.

A complete rehearsal must answer these questions:

1. **Is the intended material ready?** Use a fixture with original text, or supplied lyrics and timing that are usable. Check the exact recording URI, the duration, the participant and the order of turns. When material is missing, the turn stays visibly in preparation.
2. **Does one clock control the words?** Test start, pause, resume, seeking forward and backward, buffering, stale observations, and a repeated URI with a new occurrence UID. The note must hold or move according to the actual playback state.
3. **Is the intended content visible?** Inspect a frame rendered on a private display, at the native size and at the size of the laptop's screen. Include a competing always-on-top window in the fixture: a hidden player fails the visibility check.
4. **Can the phrase be understood?** Generate the exact Croatian name and sentence in advance. In the captured audio, check the duration, how the pronunciation was prepared, the gain of the speech relative to the music, clipping, and the whole envelope of the duck and the restore. Report these measurements separately from a later listening check by a person on the actual speaker.
5. **Does cancellation work?** Cancel before dispatch, during preparation, during speech, and after the guest changes the track or the volume. When the user has adjusted the volume in the meantime, keep the user's level and do not restore the old absolute volume.
6. **Can a result be recovered?** Lose a tool's response after an action, restart the service, and replay the retained observations. Stable request IDs and the history of occurrences must prevent a second invitation or a second start of a source.
7. **Does only one source play at a time?** A simulated turn on another provider may start only after Spotify is observed paused as intended, and Spotify may resume only after the provider has stopped and the agreed return still holds.
8. **Does an ordinary request stay ordinary?** A search, a dedication draft and a provider URL do not start media. Empty dedications and cancelled turns stay silent.

The [karaoke format](README.md#karaoke) defines the cue sheets, and the [native renderer](stage/stage.cpp) moves through them on the playback clock; a rehearsal starts from both. The [speech implementation](service/speech.py) and its tests are the starting point for isolated audio checks. Record concrete test results in the documentation kept with the implementation, such as [REHEARSAL.md](REHEARSAL.md). Do not mark the performance ready because a file was generated or because a status reports that it played.

## Connection and listener recovery

During the party, the Spotify controller had to be recovered several times, and later the agent's requests through the CoS MCP tools timed out. These are different failures.

For Spotify, use the [reconnect helper](docs/spotify-reconnect.md), inspect the active device and require fresh observations. A clock that stays paused for a long time can be correct: at the end of this party the user explicitly said that they had paused playback, so recovering the connection was not a reason to resume it.

For the delivery of events to the agent, keep the same watcher and the same cursor. A timeout can happen after the output was read or after a write was sent. Recover the retained output from its original byte offset, join partial lines, and skip event IDs that were already handled. Keep the raw metadata of each response, because the recovery from the next failure needs it. Start a new watcher only after confirming that the previous process has exited and recovering its last cursor.

The guest's instructions for the end of the party arrived during a tool timeout, and the agent recovered them from the existing stream. Include this case in the rehearsal: new directions from the user must survive a delayed tool result, and the agent must stop its party actions when the recovered message changes the task.

## Transitions and resumes on 17 November

The service's events (in party.sqlite3) and the agents' transcripts explain the transitions and resumes that were left unexplained that night:

| Time | What the records show | Explanation | In the code now |
| --- | --- | --- | --- |
| 03:27:31, 03:29:26 | Two `pause` commands. Blam started at 03:28:29 and Bejbi at 03:32:15, each when the song before it ended. | The pauses went through the browser controller (`spotify.mode` was `native-via-web-controller`) to the web player. The native player did not receive them and kept playing. | On the web player, the bridge sends pause and resume to the one active Connect device through Harmony (`setPaused` and `control` in spotify_bridge.js), and it refuses them there when Harmony is missing. |
| 03:32:45, 03:34:57 | Two track changes without a service command, 30 s and 2:12 into their songs. | Between 03:29 and 03:35 an agent sent xdotool clicks and a space key press to native Spotify (chat 115: "i sad si ga ti prekinuo"), and the user resumed playback by hand (chats 113 to 115). | Agents send transport only through the service's guarded commands, `playback` and `skip`, and both check the current occurrence and device before dispatch. |
| 03:36:36 | A second `track` event for the same occurrence, together with a `spotify` event reporting the connection. | The service was restarted, and the new process emitted the current track again with its first observation. | The service takes code changes by reload (`booth/service/launch.py reload`), and the reload keeps the last track (`last_track`), so the new generation does not emit it again. |
| about 06:30 | Spotify played "Ako ima Boga" without a transport command from the service. The service reported "synthetic local state" at 05:59:16 and 06:30:59, and it reconnected through the browser controller at 06:25 and 06:36. | Most likely the web player, in synthetic local state, transferred playback to its own streamer while the controller reconnected. The records do not contain a command that proves it. | Transport commands refuse synthetic local state (`ensureActualState`), and an observation in that state counts as a disconnection. |

The disputed messages of that morning (chats 218 to 227) were sent before chat rows recorded their origin, so these records do not identify their sender. Every chat row since then records its origin.

## Search and interface decisions

An exact catalogue query must return its results without waiting for an agent to reason about it. A descriptive query needs a separate, asynchronous identification by an agent, and the composer and the catalogue results stay usable while it runs. The answer to an older query must not overwrite the results of a newer one, and a candidate becomes a music request only after the guest chooses it.

The Bebek example makes a good fixture for descriptive search because the guest combined the performer's name, a setting and the meaning of the song as they remembered it. The [playbook](PLAYBOOK.md#exact-and-descriptive-search) gives the identified title and the exact studio recording. Keep alternative recordings selectable, with their album and duration visible.

The latest instruction about scrolling (chat 185) asks for the return to the bottom after about two minutes without a reply from the user or the agent, and it replaces the twenty seconds of chat 107. Leave the position alone while the guest reads older messages. Restart the inactivity interval when the guest types, scrolls or clicks, and when a message arrives or changes. After a message from the guest is sent successfully, keep the view at the true bottom once Qt has finished the layout.

Escape undoes only the latest message that has not yet been picked up for processing (chat 176). Withdrawing that message and marking it as being processed must be decided in one atomic step, so that when both happen at the same time exactly one of them takes effect. A successful undo puts the exact text back into the composer for editing, and a message that is already being processed stays visibly in progress. The guest sent this very request twice (chats 176 and 177) and withdrew the copy in chat 178, saying that it was a message they would have undone.

Chats 255 and 264 to 266 showed a second problem with the status of messages. During the party, the agent renewed the processing flags by hand, and the same orange dots marked work in progress, work waiting for review or deployment, and requests that were never resolved; the work records replaced those flags. Behind each status dot there must be a task state that is stored durably and, once the task ends, its real outcome. The user explicitly refused a cosmetic change that would have turned all the dots into check marks at once (chat 266). Test the lifecycle through a delayed worker, a waiting review, a cancellation, a failure and a verified deployment, and check that the display shows each of these states without presenting an open task as running when it is not.

A larger cursor inside DJ mode and a stronger contrast between the scrollbar's thumb and its track are separate changes. The first change enlarged the pointer for the whole desktop; after chat 200 limited the request to the DJ interface, the desktop's pointer size was restored. The guest explicitly accepted a thin scrollbar (chat 182), so a wider scrollbar would not fix the reported lack of contrast.

Unexpected text also needs a defined response. In chats 199 and 212 the sender questioned the origin and the authorship of earlier text. Keep that objection on record, check the available data about each message's source, and do not act on any interpretation of the disputed wording. The old chat schema stored only `id`, `request_id`, `role`, `name`, `text`, `created_at` and `read_at`, so it did not record the guest or the input source. The native and web clients both generate UUID request IDs, so a request ID does not tell them apart either. The authorship of that text therefore remains unresolved. Do not turn an ambiguous phrase into a lasting rule for the music or the interface.

## Source references

The local party archive is `~/.local/state/larics-dj/party.sqlite3`. Its `events` table stores each guest message as a row with `kind='chat'`, and the chat ID is a number in the row's JSON payload. Open the database read-only when checking a claim.

The references in this file are chat IDs, not event IDs. The main requests are:

| Chat IDs | Subject |
| --- | --- |
| 29, 74, 127, 147 | How quickly the listener answers, a repeatable connection setup, coordination with the player that is actually playing, and watching the queue for manual changes. |
| 40, 71, 96-98, 103, 110-124 | Karaoke content, performers left waiting, the quality of the voice, speech that could not be heard, two sources playing at once, timing and the order of performers. |
| 130, 131, 135, 141, 172 | Spotify as the main player, rare use of another provider only when coordinated, the cancelled attempts and the return to curating the queue. |
| 133, 134, 139, 145, 149, 155, 161 | The musical direction, an actively curated front of the queue, repetition and the genre limit for the session. |
| 31, 55, 151, 153, 159, 160, 165, 166 | Variety in the visuals, turning photos off, a motif for each song, glasses visibly held by the robots, and readability from a distance. |
| 93, 107, 112, 128, 175-179, 182, 185, 186 | Feedback that a message is being processed, scrolling, switching windows with Tab, search, undo, the cursor and contrast. |
| 170, 171, 187-189 | The end of the party, a reusable nonexclusive seed, the full inventory of decisions and two review rounds. |

The complete [inventory of requests and decisions](DECISIONS.md) keeps the exact text of each user message, later corrections, cancellations and unresolved findings. This file connects those records to operating procedures and acceptance cases.
