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

The post-party request authorizes thorough testing in silence. Keep the actual Spotify player paused and preserve the user's output routing. Use isolated player fixtures, a private Qt display and a private audio output or captured files for rehearsal. An application-level mute alone is not enough if another process can still reach the party speaker.

At the current consolidation checkpoint, the native pause is confirmed. The investigation permits guarded pure tests, owned private fixtures and reviewed offline file rendering; live player control, audio output, native input and deployment remain on hold. The unexpected resume and the disputed messages are explained under [Transitions and resumes on 17 November](#transitions-and-resumes-on-17-november). The maintained [current state](DECISIONS.md#current-state) records changes to this boundary.

The implemented [guarded rehearsal command](REHEARSAL.md) runs the karaoke and speech logic suites with fake clips, processes and Pulse streams. Its successful result covers those scheduling and mixer checks. The remaining rendering, synthesis, captured-audio and pronunciation observations below have separate results; later intelligibility on the intended speaker needs human listening.

A complete rehearsal must answer these questions:

1. **Is the intended material ready?** Use an original fixture or usable supplied lyric/timing material. Check the exact recording URI, duration, participant and sequence. Missing material should remain a clear preparation state.
2. **Does one clock control the words?** Exercise start, pause, resume, forward/backward seek, buffering, stale observations and a repeated URI with a new occurrence UID. The note must hold or move according to the actual state.
3. **Is the intended content visible?** Inspect a privately rendered frame at native and laptop viewing sizes. Include a competing always-on-top window in the fixture; a hidden player cannot satisfy a visibility check.
4. **Can the phrase be understood?** Pre-generate the exact Croatian name and sentence. Check duration, pronunciation preparation, speech/music gain, clipping and the full duck/restore envelope in captured audio. Keep a clear distinction between these measurements and later human listening on the actual speaker.
5. **Does cancellation work?** Cancel before dispatch, during preparation, during speech and after the guest changes track or volume. Preserve a newer user adjustment instead of restoring an old absolute volume.
6. **Can a result be recovered?** Lose a tool response after an action, restart the service and replay retained observations. Stable request IDs and occurrence history must prevent a repeated invitation or source start.
7. **Is there one audio owner?** A simulated provider turn may start only after the intended Spotify pause is observed, and Spotify may resume only after the provider has stopped and the agreed return is still current.
8. **Does an ordinary request stay ordinary?** A search, a dedication draft and a provider URL do not start media. Empty dedications and cancelled turns remain silent.

The [karaoke format](README.md#karaoke) and [native renderer](stage/stage.cpp) provide the existing clock and cue-sheet foundation. The [speech implementation](service/speech.py) and its tests provide the starting point for isolated audio checks. Record concrete test results in the implementation's maintained documentation. Do not mark the performance ready because a file was generated or a status says it played.

## Connection and listener recovery

The party required repeated controller recovery and later encountered CoS MCP request timeouts. These are different failures.

For Spotify, use the [reconnect helper](docs/spotify-reconnect.md), inspect the active device and require fresh observations. A sustained paused clock can be correct. At the end of this party the user explicitly said they had paused, so recovery work did not authorize playback.

For the agent's event delivery, keep the same watcher and cursor. A timeout can occur after output was read or after a write was dispatched. Recover retained output by original byte offset, assemble partial lines, and deduplicate handled event IDs. Preserve the raw response metadata needed to recover the next failure. A new watcher is justified only after the previous process has been shown gone and its last cursor has been recovered.

The guest's end-of-party instructions arrived during a tool timeout and were recovered from the existing stream. This case belongs in the rehearsal: new user directions must survive a delayed tool result, and the agent must stop party actions when the recovered message changes the task.

## Transitions and resumes on 17 November

The service's events (party.sqlite3) and the agents' transcripts explain the transitions and resumes left open that night:

| Time | What the records show | Explanation | In the code now |
| --- | --- | --- | --- |
| 03:27:31, 03:29:26 | Two `pause` commands; Blam starts at 03:28:29 and Bejbi at 03:32:15, each when the previous song ran out | The pauses went through the browser controller (native-via-web-controller) to the web player, not to the native player, which kept playing | Pause and resume now go to the active device through Spotify Connect (`setPaused`, `control` in spotify_bridge.js), and the bridge refuses a transport it cannot target |
| 03:32:45, 03:34:57 | Two track changes with no service command, 30 s and 2:12 into their songs | xdotool clicks and a space key sent to native Spotify by an agent between 03:29 and 03:35 (chat 115: "i sad si ga ti prekinuo"), and the user's own resume (chats 113 to 115) | Agents send transport only through the service's guarded commands, which check the current occurrence and device |
| 03:36:36 | A second track event for the same occurrence, with a `spotify` connected event | A service restart: a new process emits the current track again with its first observation | The service takes code changes by reload, which carries the last track over |
| about 06:30 | Spotify plays "Ako ima Boga" with no service transport command; the service reports "synthetic local state" at 05:59:16 and 06:30:59 and reconnects through the browser controller at 06:25 and 06:36 | Most likely the web player in synthetic local state transferring playback to its own streamer while the controller reconnected; the records hold no command that proves it | Transport commands refuse synthetic local state (`ensureActualState`); an observation in that state counts as disconnected |

The disputed messages of that morning (chats 218 to 227) came before chat rows recorded their origin, so their sender cannot be identified from these records; every chat row has carried its origin since.

## Search and interface decisions

Exact catalogue queries should return without an agent reasoning step. Descriptive queries need a separate asynchronous identification flow that leaves the current composer and catalogue results usable. An old resolution must not overwrite a new query, and a candidate becomes a music request only after the guest chooses it.

The Bebek example is a useful semantic-search fixture because it combines a named performer, a setting and a remembered meaning. The identified title and exact studio recording are documented in the [playbook](PLAYBOOK.md#exact-and-descriptive-search). Keep alternative recordings selectable, with their album and duration visible.

The newest scrolling instruction is about two minutes without either a user or agent reply. Earlier twenty-second behaviour was superseded. Preserve manual reading, reset inactivity on the relevant interaction and new message, and keep own successful sends at the actual bottom after Qt finishes layout.

The requested Escape undo is limited to the latest message that has not been picked up for processing. Withdrawing it and marking it as being processed must be one consistent decision. A race must have a clear winner. A successful undo restores the exact text for editing; an in-progress message remains visibly in progress. The guest's duplicate message illustrates why this matters.

Chats 255/264-266 exposed a second status problem. The manually renewed processing flags used during the party mixed active work, review/deployment waiting and unresolved requests; the work records replaced them. A status dot needs a durable task state and a real completion outcome behind it. The user explicitly rejected a cosmetic mass-change to completion checks. Exercise the lifecycle through worker delay, a waiting review, cancellation, failure and verified deployment, and show the corresponding state without pretending each open task is actively executing.

A larger cursor inside DJ mode and stronger scrollbar thumb/track contrast are separate changes. The initial global pointer enlargement was restored after chat200 limited the scope to the DJ interface. The guest explicitly accepted a thin scrollbar, so increasing its width would not address the stated contrast problem.

Unexpected text also needs a defined response. Chats199/212 disputed the origin or authorship of earlier text. Preserve that objection, check the available message-source data and suspend interpretations of the disputed wording. The old chat schema has no guest or input-source field, and both native and web clients use UUID request IDs, so attribution remains unresolved. Do not turn an ambiguous phrase into a lasting musical or interface rule.

## Source references

The local party archive is `~/.local/state/larics-dj/party.sqlite3`. Its `events` table stores guest messages as `kind='chat'`, with the numbered chat ID in the JSON payload. Read that database in read-only mode when checking a claim.

The references above use chat IDs, not event IDs. Key requests are:

| Chat IDs | Subject |
| --- | --- |
| 29,74,127,147 | Listener latency, repeatable connection setup, current-player coordination and manual queue monitoring. |
| 40,71,96-98,103,110-124 | Karaoke content, waiting performers, voice quality, inaudible speech, source overlap, timing and performer order. |
| 130,131,135,141,172 | Spotify primary, coordinated rare provider use, cancelled attempts and return to queue curation. |
| 133,134,139,145,149,155,161 | Musical direction, active queue front, repetition and the session's genre boundary. |
| 31,55,151,153,159,160,165,166 | Visual variety, photos off, song motifs, visible glasses and distance readability. |
| 93,107,112,128,175-179,182,185,186 | Processing feedback, scrolling, Tab navigation, search, undo, cursor and contrast. |
| 170,171,187-189 | End of party, reusable nonexclusive seed, full decisions inventory and two review rounds. |

The complete [request and decision inventory](DECISIONS.md) preserves exact user text, later corrections, cancellations and unresolved findings. These lessons connect those records to operating procedures and acceptance cases.
