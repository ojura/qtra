# LARICS / LYRICS party stage

`booth/stage/stage.cpp` adds a live party display to qtra, together with a
panel where guests request songs and chat with the DJ. The display follows
the state file published by the DJ service, while the `audio_pulse` module
goes on analysing the system audio and drawing its spectrum ring, beat shells,
shockwaves and particles.

The stage shows the current track's metadata, a QR code that takes a phone to
the request page, a footer with the queue, readable captions for the service's
cues and the stage's own asides, photographs from the LARICS Spomenar, and
robots that deliver records. The stage and the dance route their shared
actions through qtra's discrete-event controller; [controller.md](controller.md)
describes the party's model, how its commands are bound to the model, and the
board drawn by the matrix act. The stage's orange, cyan and indigo design is
based on the LARICS identity in the book and on the anecdote on its printed
page 34, “Did you mean LYRICS?”

## Build and load

Build the party's modules in the host's own build tree, so that each module
matches the interface the host was built from:

```sh
cmake --build build/release --target \
  agent_snippet_audio_pulse agent_snippet_party_stage agent_snippet_party_dance \
  agent_snippet_orbit_sphere agent_snippet_mobius_ring agent_snippet_song_orbits --parallel 3
```

The audio module replaces the cube's step function only when the coverage
manifest for the running host's exact build allows it. The host's link writes
that manifest into `patch-coverage/` beside the executable when `PATCH_READY`
is on, as it is in the GUI presets.

Start the party's request service and bring the stage up in qtra:

```sh
python3 booth/service/launch.py start --fullscreen
```

`launch.py` manages the request service and hands the stage to
`tools/agentctl.py up` with the party's manifest, `booth/stage/modules.json`.
The manifest lists the modules in launch order. For each module it gives
`defaults`, the configuration the module receives at every bring-up, and
`request`, the request that starts a module without a predecessor, or one
whose predecessor's handover is missing. A module that comes up after a
predecessor keeps the state handed over by the predecessor and receives only
the default fields missing from the handover. `agentctl up` attaches to the host
on the party's socket, or starts a host when the socket does not answer, and
brings the modules up: it loads each module that is not loaded, replaces through
`agentctl reload` each module whose loaded generation runs different code from
its build output, and leaves the other modules as they are (see the README's
[Bringing a set of modules up in a host](../../README.md#bringing-a-set-of-modules-up-in-a-host)).

At each start, `launch.py` works out the state file, the base URL, the
commands file, fullscreen, panel, and the interpreter, script and data
directory for the window toggle, and passes them to `agentctl up` as `--var`
values. `agentctl` puts these values, and the `socket` and `buildDir` values set
by `agentctl` itself, into the manifest's `{"$var": NAME}` fields. A module receives the
values in its `request` only when it starts without a predecessor; after that,
it takes its state from its predecessor's handover. After a successful
bring-up, `launch.py` writes the host's PID and socket, and the build directory
of the bring-up, to `qtra-host.json` beside the state file, and the next start uses
that build directory again unless `--build-dir` gives another.
`booth/service/desk.py` reads the host's PID and socket from that file and asks
the host for everything else. `launch.py` then starts the window toggle helper.
The host's output goes to `qtra.log` and its PID to `qtra.pid`. The native
request desk is always open: `launch.py` accepts `--panel` and passes it on as
`panel`, and the stage keeps the desk open for either value.

Switching to native Spotify with Ctrl+Tab needs `python-xlib`, one of the
booth's Python dependencies ([installing them](../README.md#prerequisites)).

The launcher runs `booth/service/window_toggle.py start`, and reports the
helper's status under `windowToggle`. The command reuses a helper that
answers on its control socket, and starts one only when the socket does not
answer. The
helper keeps its PID in `window-toggle.pid`, its control socket at
`window-toggle.sock` and its log in `window-toggle.log`, all in the directory
of the state file. Its `status` command reports the key bindings, and its
`stop` command ends the helper and releases them; both leave playback as it
is. Ctrl+Tab in qtra is a Qt action and works on Wayland and on X11. The
helper grabs the key that returns from Spotify to qtra, and Spotify's F11, in
native Spotify's X11 window, so both of these need that window. The helper
grabs each key separately: when F11 is already bound in the Spotify window,
Ctrl+Tab still returns to qtra. The helper releases both keys when the stage
disables its return action or the host stops answering.

To load the modules by hand, start qtra on a socket of its own:

```sh
build/release/qt_runtime_cube --agent-socket /run/user/1000/larics-dj-qtra.sock
```

Use the [runtime protocol](../../docs/protocol.md) or `tools/agentctl.py` to load these modules:

| Module | Executor | Initial request |
|---|---|---|
| `agent_snippet_audio_pulse.so` | `render` | `{"events":true}` |
| `agent_snippet_orbit_sphere.so` | `render` | `{"restore":true}` |
| `agent_snippet_mobius_ring.so` | `render` | `{"restore":true}` |
| `agent_snippet_party_stage.so` | `gui` | `{"stateFile":"/home/juraj/.local/state/larics-dj/state.json"}` |
| `agent_snippet_song_orbits.so` | `render` | `{"stateFile":"/home/juraj/.local/state/larics-dj/state.json"}` |

Run with `restore`, each of the two scene modules adds its checkable menu
action and leaves its visual off; the party state's `scene.effect` then
selects which visuals are on. The song orbits read their own bit of
`scene.effect` from the same state (see [Song orbits](#song-orbits)), so their
run takes only the state file. A loaded module stays resident, and new code
comes as a new generation loaded from a fresh copy of its file (see
[Replacing modules in a running host](#replacing-modules-in-a-running-host)).
Releasing the party module removes its widgets and shortcuts, restores the
menu bar, the status bar, the window title and the window cursor to their
state from before the stage started, and returns each effect action to its
state from the moment the stage took control of it.

A request to the party stage also accepts `panel:true|false` (the desk stays
open for both values), `fullscreen:true|false`, `requestBaseUrl`, a URL for the
local API that replaces the state's `requestLocalUrl`, and an inline `state`
object. `restore:true` releases the stage. The core module
`agent_snippet_window_capture` captures the host's window, with the native
overlay and the request panel, under `executor=gui`:
`{"window": "mainWindow", "path": "/absolute/path.png"}`; the tests call it
through `PartyStage.capture_window`. Every run returns the stage's status. Its
fields include the state's revision, the scene, the effect, the current caption
and the number of captions waiting, whether the book photograph, the QR code
and the artwork are loaded, the panel's state, and the errors from reading the
state file or from a missing scene module.

With `getComposerDraft:true`, the result also includes `composerDraft`: the
multiline text, the cursor and anchor positions, the selected track, the saved
query, the ID of the latest message sent successfully, and the other draft
set aside by a recall, when there is one. While a descriptive search is
running, the object also includes the search's text and request UUID. The next
generation posts the search again under the same UUID, and the service answers
with the search already stored under that UUID, so resuming the search is
idempotent. The stage hands the object to its next generation itself (see
[Replacing modules in a running host](#replacing-modules-in-a-running-host));
to restore a draft by hand, pass the object as `composerDraft` in a run
request. The name field's object name is `partyName`, and the composer's is
`partyMessage`; the composer exposes Qt's `plainText` property.

The draft also includes `guestId`, the editor's own `composerId`,
`draftRevision`, the exact untrimmed `text`, and `editorMode` (`message` or
`dedication`). An operator can send a GUI request with `setSearchIntent`,
holding those five fields with the values just read, plus
`intent:chat|music|auto`. The result includes `searchIntentResult`, with
`applied` and either `effectiveIntent` or an error. An edit, a recall, a send,
selecting or cancelling a song, and a change of service each invalidate the
intents set before them, and so does restoring a draft without `composerId`
and `draftRevision`. A draft restored with both fields, as each stage
generation hands its draft to the next, keeps that identity and revision, so an
intent set before a reload still applies after it. A chat intent at once hides
the automatic results and invalidates them; a music intent searches the current
text and does not select or submit a song. The complete draft is returned only
when a request asks for it with `getComposerDraft`. The draft's identity and
revision stay in the stage. Before the guest sends anything, the stage can send
text classified as music to the service as a catalogue query, with its
whitespace collapsed and shortened to the longest query the service accepts
(`limits.guestInput.query` in the service's state, set in
`booth/service/limits.py`). The service does not receive drafts or keep a
record of them.

The calls that read the composer (`getComposerDraft`) or set its intent
(`setSearchIntent`) need a stage and an editor that are already active. A
module that is loaded but released refuses these calls before it builds a
stage, so install and configure the stage in a separate request first. The
module makes this check inside the GUI invocation itself, so a call made on
module metadata that is out of date fails there and does not create an
inactive editor.

Each catalogue request sent by the stage, a `GET /api/search`, includes a
fresh opaque UUID as `searchId`. When the request is invalidated, the stage
aborts its reply and sends `POST /api/search/cancel {searchId}` to the service
that received the request. An edit, an intent change, a selection, a send, a
recall, a change of service and the module's release all invalidate it. The
cancellation goes through a network manager whose parent is the application
object, so it still reaches the service when a hot reload has deleted the old
desk. The stage takes a reply only when it matches the current request ID and
revision. A cancelled reply clears the results without a message, and a reply
that does not match is dropped before it reaches the activity indicator, so an
old reply leaves the indicator of a newer request running. Sending or
recalling also removes the choices already shown for the old text, and keeps
the editor's draft. When a catalogue response fails or belongs to another
request, the stage cancels the abandoned request ID before it shows the error,
and it does not repeat the GET on its own.

## Guest controls

- **Ctrl+Tab** switches from qtra to native Spotify in fullscreen, and
  **Ctrl+Tab** in Spotify returns to qtra with the same draft and focus. Plain
  **Tab** completes a Magic box command, and otherwise moves the focus as usual.
  The helper grabs Ctrl+Tab only on Spotify's managed windows, so plain Tab
  keeps working in Spotify and other applications keep their own Ctrl+Tab. The
  helper updates these grabs when Spotify closes or starts again. Switching
  windows leaves the track, the queue and the volume as they are.
  The header of the main stage has a clickable control for each shortcut,
  beside the playback button that shows the observed state and directly above
  **Daj pjesmu**. The controls show **Ctrl+Tab**, **Ctrl+P**, **Ctrl+K**,
  **Ctrl+B**, **Ctrl+N** and **Ctrl+L**. The `guestShortcuts` table in
  `stage.cpp` gives each shortcut's key, label and QAction, and the header
  controls have the playback button's style and scale. The help under the Magic
  box mentions Ctrl+Tab, and the sidebar does not list the shortcuts in a block
  of their own.
- The native panel for requests and chat stays open. Click the stage's request
  card (**Daj pjesmu.**), or press **R** or **Ctrl+K**, to focus the
  **Magic box** at the bottom of the panel; the box takes a song, an artist or a
  message to the DJ. Typing shows results above the box once the typing pauses;
  **Pošalji poruku (Enter)** sends the text as a chat message until a song is
  selected.
- A query for an exact song or artist goes to the direct catalogue search once
  typing has paused for 330 ms. Before a catalogue call, the stage classifies
  the text locally with a few word lists. Text about the interface (buttons,
  fonts, the cursor, the popup, shortcuts, the panel) and text that reads as
  conversation (it starts with a phrase such as “hvala” or “why”, contains
  eight or more spaces, or spans several lines) does not reach the catalogue,
  and a short title that does not match any list still goes straight to it.
  **Ctrl+K** searches the current text in any case, also when the local
  classification took it for conversation. **Traži po opisu** asks the DJ to
  find a song from a remembered description. The panel shows that search as
  pending and polls for its result as long as the same query is active. An edit
  cancels that view and goes straight back to the ordinary catalogue search,
  and a descriptive reply that arrives after the edit is dropped. The guest
  still has to select one of the songs found and send it.
  When the resolver gives a match basis, the row shows whether the song matched
  by its title, by a literal lyric or by meaning. When the pointer or the
  selection rests on a row, the row opens to show the resolver's rationale, its
  confidence when it gave one, and up to four HTTP(S) sources with their labels
  and URLs (see "The popup"); the selected song's page shows the same
  explanation below the artist (`partySelectedMatch`) and keeps all of the
  track's data. A plain catalogue result is shown without a basis or a
  confidence, and the stage does not infer them. The explanation is plain text,
  so the resolver's words are shown as written, and the stage does not fetch or
  open the source links.
- Selecting a result shows the chosen song in the floating suggestion panel and
  turns the box into a field for an optional dedication. **Pošalji pjesmu**
  sends the song with the dedication. **Odustani od pjesme** restores the
  original query and the cursor.
- **Shift+Enter** adds a new line. **Enter** and the Send button send the
  current message or the selected song. The Send button is under the two action
  buttons, and the key legend is the panel's last row. The multiline composer
  wraps its text and shows about four lines; the panel uses 29-pixel text,
  larger controls and proportional spacing. The DJ's replies stay in the
  transcript.
- A grey check beside a guest message means the DJ has marked it read. When the
  receipts are refreshed, the stage updates the messages already shown, without
  adding duplicates or wordy send confirmations under the composer.
- The **DJ online/offline** badge at the top right follows only the explicit
  `dj.llm` lease from the service. When the lease is missing or malformed, the
  badge shows the DJ as unavailable. The lease runs out on a local monotonic
  clock even when the latest JSON has not changed, and a running event watcher
  or an old work mark does not renew it.
  The stage accepts an online lease only when its times are finite, its expiry
  lies 30 to 120 seconds after its `lastSeen` time, and its count of active
  sessions is an integer from 1 to 256. Each chat callback belongs to the
  service generation that started it, so a late response from a previous URL
  is dropped and leaves the current conversation and presence as they are.
  A lease with an unchanged expiry does not move the monotonic deadline later,
  even when the agent count or the reported remaining time changes, and also
  when unavailable or offline replies came in between.
- **Escape**, or the small **×** beside the guest's latest pending message,
  recalls that message, but only before the DJ has accepted it for processing.
  A read receipt alone keeps the message recallable; the recall is refused once
  the message has an acceptance timestamp or a durable work record. The text
  returns to the composer for editing. **Vrati skicu** restores the previous
  draft, with any selected song, dedication and text selection. If the guest
  types while the recall's reply is on its way, the new draft stays in place
  and **Uredi povučenu** opens the recovered text. A failed recall keeps the
  draft. Escape only recalls: the panel stays open, and fullscreen stays as it
  was.
  The recall icon has the shared icon size of 34 pixels and a padded area that
  takes the click.
- Work marks are separate from the grey read check: an orange **●** means
  active work, **◷** waiting, **◇** blocked, **?** an active lease that expired
  without confirmation, a green **◆** completed, and **–** cancelled. Hover over
  a work mark to see its actual summary, outcome and evidence. `chat.work` and
  `dj.messageWork` update the rows already shown even when a new chat message
  does not arrive. An expired lease is shown as **?** and does not turn into a
  completion check.
- New messages scroll smoothly into view while the transcript follows its
  bottom, and sending a guest message also scrolls to the bottom. Typing,
  scrolling or clicking interrupts that motion. After about two minutes without
  input and without a new or edited message from the guest or the DJ, the
  conversation eases back to the latest message. Typing, scrolling, dragging or
  a reply restarts that quiet period; a refresh of the receipts or of the
  heartbeat does not. Status lists the recent smooth scrolls under
  `chatScrolls`: the reason for each (`follow` for new content, `layout` when
  that content finished its layout, `idle` for the return), its start and
  target values, its duration, the quiet time when it started, and how it ended
  (`finished`, or the reason for stopping it). `chatQuietCause` gives the cause
  of the last restart of the quiet period, and `chatQuietRestarts` counts the
  restarts, so tests check the recorded scroll and do not have to sample it
  while it moves.
- The sidebar is 600 pixels wide. Suggestions float over the bottom of the
  conversation, directly above the composer, and disappear when there are no
  results. The transcript and the composer keep the same bounds while results
  load, when a song is selected, and when the results are empty or fail. While
  the guest types, the results already shown stay in place with a quiet
  activity bar, and the old choices are disabled until the new results arrive.
  Hover highlights and pixel scrolling make the list easier to scan. The popup
  is up to 340 pixels high and is limited to the height of the transcript. Long
  titles are shortened with an ellipsis, and the tooltip shows the full text.
  The scrollbars keep their thin width and have a lighter thumb that contrasts
  with the track. A blue background, a cyan border and a light selected row set
  the popup apart from the conversation. Spotify covers supplied with the
  results appear beside the song's metadata; when an image is missing or fails,
  the row keeps a musical placeholder. At most two covers download at once, the
  stage caches up to 24 of them, and the bounds on their URLs and decoding are
  the same as for the current track's covers. Changing the query cancels the
  old thumbnails and invalidates them.
- Send is ten pixels above the bottom of the panel. A notice of an outcome or
  an error appears over the transcript for six seconds, longer for longer text
  (4 seconds plus 45 ms per character, up to 14 seconds), without reserving an
  empty footer or moving the composer, the button or the results.
- One cursor scope covers the DJ window, the child widgets created in it later,
  and its pop-up windows. It keeps the arrow, text, link and resize cursors at
  48 pixels, and sets the cursor on the native window again after a hover change
  or a change of a widget's enabled state, also when the pointer does not move.
  Releasing the stage restores the original cursors of the widgets and of the
  native window; other windows and the desktop keep their own cursors. Tests on
  a private Xvfb display read the displayed cursor's size, alpha and hotspot
  through XFixes over a tooltip, when the pointer moves outside the window,
  while playback is disabled and after the release.
- The stage window shows its tooltips inside itself (`StageToolTip`): Qt shows a
  tooltip as a separate window, and in a Wayland session the compositor can
  place that window in a corner of the screen, far from its widget. The stage's
  tooltip is one label in the window, with the desk's colours and size
  (`tooltipStyle`). `text_fit::fit` fits its text, and the label opens below the
  pointer's cursor (above it near the window's bottom) and stays inside the
  window. Every tooltip request from a widget in the window comes to this
  label: a widget's `toolTip`, a row of an item view through its tooltip role,
  and the chat's work marks, where the text depends on the mark under the
  pointer. The tooltip closes when the pointer leaves the widget or the part of
  it explained by the tooltip, on a click, a key press or a wheel turn, and
  after ten seconds (longer for long text). Qt does not open a tooltip window
  for the stage, and when a widget opens one itself, the stage closes it and
  counts it. The stage's status reports the tooltip under `tooltip`: `shown`,
  `text`, `box` and `window` in the window's coordinates, the `owner` widget,
  the fit of the text (`fit`), the number of times it opened (`shows`) and the
  number of Qt tooltip windows it closed (`qtWindows`).
- **F11** toggles qtra's fullscreen. In native Spotify, plain **F11** toggles
  fullscreen for the focused window only, also with Caps Lock or Num Lock on.
  F11 with other modifiers, and F11 in other applications, keep their own
  behaviour. F11 does not switch to qtra, and it leaves playback as it is.
- The current-track card shows the album cover supplied with the track. Up to
  four upcoming songs, with title and artist, appear in a larger fixed strip at
  the bottom. `UiMetrics` sets the native typography in one place: 29-pixel body
  text, 26-pixel secondary text, 24-pixel small text and 34-pixel icons at the
  target desktop size; painted elements follow the scale of the free pane. The
  larger QR code and the request heading are aligned with the current-track
  heading. The bands for captions, photo labels and the queue stay separate and
  fixed, and the guest controls stay in place. Pending requests are labelled as
  waiting for the DJ.
- The playback button shows the observed state and takes one explicit pause or
  resume click, or **Ctrl+P**. Its observed play or pause label stays until the
  confirmed state replaces it. The controller refuses a command when the clock
  is disconnected, stale, buffering or invalid, when the occurrence or the
  device is missing, when the private local control is unavailable, or while a
  request is in flight. Such a wait is shown only once it has lasted one second
  (`scene::Fade::Wait`): before that, the button and the shortcut buttons keep
  their look and the line under the button stays empty; after it, the buttons
  look disabled and the line fades in with the reason, such as
  **Provjeravam promjenu reprodukcije…**. Status reports the wait as
  `playbackControl.wait` and the buttons' look as `looksEnabled`. The client
  does not retry an uncertain command or toggle it.
  Every wait text shown by the stage, its desk and the console is an entry of
  the `WaitWords` table in `stage.cpp`, and is shown only through a wait: in a
  label through `ShownWait` and `presentWait` (the playback line, the desk's
  notice while a request is sent, `waitNotice`), on the lyrics card through the
  card's own `scene::Fade::Wait`, and on the console's running row and a
  playback command's progress line once the command has lasted the same second.
  Status reports the waits under `waits`, with the table (`words`) and the
  `playback`, `notice` and `lyrics` waits.
  The progress bar of the current track also keeps its last accepted position
  when the clock is invalid or lies in the future, and it interpolates for at
  most ten seconds, the time an observation stays valid; an invalid position value
  does not reset the bar to zero.
- **Ctrl+N** skips to the next song; **Ctrl+B** uses Spotify's previous action.
  Depending on the current position and on native restrictions, previous either
  returns to the preceding occurrence or restarts the current song. The
  matching header buttons call the same actions. Playback, next and previous
  share one check of fresh state, UID and device, and one pending state; the
  keys do not autorepeat. After an uncertain or lost response, the stage
  refreshes from the service's state and does not retry the command. The stage
  reports a restart only when the reply shows the same URI, UID and device and
  valid clocks before and after, neither of them buffering, that show a rewind
  to near the start. A navigation key posts to `/api/admin/skip` with
  `direction`, the expected current occurrence and device, `source:native` and
  the private operator header used by the stage's other admin requests. The
  display changes only with the next observation in the service's state.
- **Ctrl+L**, or the matching **Stihovi** header button, opens and closes the
  local card for lyrics and karaoke. The highlighted button shows that the mode
  is open. Toggling the mode keeps the editor, the selection, the focus and
  playback as they are, and the guest's choice to show the card survives song
  changes and a hot reload of the stage. The mode starts closed.
  Whenever the service has not prepared karaoke for the song playing, the stage
  reads the provider's lines for that song in the background, with the card
  open or closed, so opening the card shows them at once. The card comes and
  goes through `scene::Fade` as it opens and closes; when the song changes, the
  old lines fade out over the new ones (drawn from an image of them taken before
  the change), and the untimed text fades in with its content. Its waits (lines
  not read yet, a held clock) show only once they have lasted, as above. Status
  reports `karaoke.cardShown`, `karaoke.contentShown`, `karaoke.leaving`,
  `karaoke.waiting`, `karaoke.wait` and `sourceLyrics.staticTextOpacity`, and
  `sourceLyrics.needed` shows whether the stage keeps the lines. The service
  reads the lines of the first songs in the queue before they start, and
  attaches them to the song that starts playing (see “Current-track lyrics” in
  the booth README), so the stage's first read for a new song is answered at
  once.
- The QR code opens the separate guest page on phones. The native panel uses
  the service's loopback URL, independent of the address used by phones.

The panel uses QtNetwork, a library that qtra links already. Search waits for
typing to pause, stale search replies are dropped, and a retry of an
interrupted submission keeps its request UUID. Chat messages in both
directions are deduplicated by ID and shown as escaped text. The chat's read
cursor moves forward only for history fetched by the panel.

## State file

By default the service writes its state to
`~/.local/state/larics-dj/state.json`, and it replaces the file atomically with
a complete JSON object, as every writer of the file should. The stage polls the
file four times per second, keeps the last valid state when a write is partial
or malformed, and reports the error in its runtime status. It reads at most
1 MiB.

| Field | Meaning |
|---|---|
| `revision` | The state's version, repeated in the stage's status |
| `nowPlaying` | `title`, `artist`, `uid`, `uri` or `id`, `playing`, `paused`, `buffering`, `clockValid`, `progressMs`, `durationMs`, and `observedAt` in epoch milliseconds |
| `queue` | Tracks with `title`, `artist`, `uri` or `id`, and `requestedBy` |
| `scene` | `mode`, `energy` from 0 to 1, `palette`, `effect` from 0 to 15, and `graphicsScale` from 0.4 to 4 |
| `caption` | `id`, `text`, `seconds`, and `createdAt` in epoch milliseconds |
| `bookMoment` | `imagePath`, `title`, the printed `page`, and an optional `expiresAt` in epoch milliseconds |
| `bookEnabled` | The service's switch for photographs; `false` clears the photo cue and stops both scheduled and manual photos |
| `requestUrl` | The guest address, printed on the request card |
| `requestLocalUrl` | The base URL of the native API, by default `http://127.0.0.1:8787` |
| `qrPath` | The path of the local QR image |
| `mood` | The display shows `label`; the voting rules are in the service |
| `autoJokes` | Turns on the stage's occasional original captions about LARICS and the robots; true by default |

`scene.mode` accepts `auto`, `orbit`, `laser`, `robots` or `quiet`. In `auto`,
the stage changes its embellishments every 85 seconds. The service can select a
mode at any time. Energy sets the strength of the extra light effects; until
something has set it, the service, the stage and the dance take `energy` from
`booth/plugins/scene-defaults.json`. `palette:"ice"` makes the main accent
cyan; any other value keeps it warm orange.

The service switches `scene.audioStyle` between `city` and `waterfall` every
ten minutes. A change of palette or energy does not restart the current act's
timer. Book photographs change on their own timer, about every 105 seconds,
and the curated changes of the visuals follow the guests' mood and requests.
`bookEnabled:false` turns photographs off for an act that uses only procedural
visuals. Whether photographs show is decided by the switch at run time and by
the audience's current requests; the code does not fix a taste for them.

`scene.graphicsScale` is 1 by default. It scales the robot fleet and the
delivered records at once; 1.5 makes them fifty percent larger. The stage
defines the scale's range (`GraphicsScale` in `stage.cpp`), clamps the value read
from the state to that range, and reports the applied value as `graphicsScale`
in its runtime status. `/veličina` sets the scale as a percentage of the range's
largest value: `/veličina 100` gives a scale of 4, and the default scale of 1
shows as 25 %. Under `commands.ranges`, the status lists the range and the
current value of each command that takes a number, for `/veličina` and for
`/energija`. A photograph fits within 75% of the width of the free main pane,
the part of the window left of the right panel. It stays centred and keeps its
aspect ratio. The photograph's title and its page in the book are on a dark
band of their own between the photograph and the queue strip, so their
contrast does not depend on the photograph; the photograph ends above that
band. The visualizer goes on behind the photograph and stays visible around
its edges. The fleet's name tags grow with the robots and have their own dark
backing. The request controls, the QR code and the current-track panel keep
their readable size.

Book images and robot paths keep the same bounds when a caption appears,
disappears or wraps onto more lines, and a caption does not change the
photograph's size. A long caption fits its fixed largest height by using a
smaller font.

`scene.effect` selects the scene's effects, independent of the stage mode. It
holds one bit for each effect in `booth/plugins/scene-effects.json`, the effect
at index i having the bit 1 << i, and the effects combine as the sum of their
bits; 0 leaves the audio-driven cube alone. The stage embeds the file
(`booth/stage/scene_effects.h`), and the service reads it, so `/efekt`, the
song orbits and the service use the same bits:

| Bit | Effect | Menu action | `/efekt` word |
|---:|---|---|---|
| 1 | Orbiting sphere | `actionOrbitSphere` | `sfera` |
| 2 | Möbius ribbon | `actionMobiusRing` | `möbius` |
| 4 | Wireframe cube | `actionWireframe` | `mreža` |
| 8 | Song orbits ([Song orbits](#song-orbits)) | `actionSongOrbits` | `orbite` |

The first three are the cube's effects (`cubeEffect` in the file): they change
the cube or are drawn around it. The city and waterfall audio styles keep the
cube clear, so under those styles the service clears the bits of the cube's
effects and keeps the orbits' bit, and `/efekt` asks for the ring style
together with a set that holds one of the cube's effects. The service refuses
an `effect` outside the bits.

The stage switches each of the cube's effects through its menu action. The
scene modules queue their GL changes on the render executor. Audio capture
stays attached while the effects change. The song orbits' module reads its own
bit from the state (`readsState` in the file), so the stage leaves its action
to the module. When the action of an effect that is on is missing, the stage
reports it in `effectError` and applies the effect once the module that adds
the action is loaded.

`/efekt` takes the whole set as words, such as `/efekt sfera orbite`, and an
effect left out is switched off; `/efekt ništa` switches every effect off. A
user's activation of an effect's menu action (a click, its shortcut, or the
agent's `action.trigger`) asks for the state's set with that effect switched
over, by the same request as `/efekt`, and a failed request is shown in the
desk. While the service has not answered, the stage keeps the menu actions of
the cube's effects at the asked set (`effectAsked` in its status, otherwise
-1); with the answer, it reads the state, which the service has already
published.

The stage shows each caption ID once during its lifetime. Every caption, put up
by the service, by a command, by a step of a declared command, as a joke or as
the stage's own aside, shows for the time given by one rule
(`booth::captionSeconds`): long enough to read it at `charactersPerSecond`,
plus `leadSeconds`, between `shortestSeconds` and `longestSeconds`, and at least
as long as the `seconds` requested by its sender. The numbers are in
`booth/plugins/scene-defaults.json`. The service reads that file, and a sender
can ask for at most 45 seconds, and the build embeds the file in the
stage modules (`booth/stage/scene_defaults.h`). A new cue waits for the
previous one, and a caption comes and goes through the scene's one fade. When
the stage reads a caption created more than three minutes earlier, such as one
in a state file left from before a restart, it does not show it. A new track
or a change of the queue sends a robot on a delivery; its dialogue stays in a
fixed rectangle, with a leader line to the moving vehicle.

Book images keep their aspect ratio. Prefer the original photographs listed in
`~/.local/state/larics-dj/book/cards.json` with `kind` set to `photo`; a whole
page works when its typography is the subject. `page` is the page number
printed in the book; the PDF numbers its pages differently.

## HTTP endpoints used by the native panel

| Request | Expected response |
|---|---|
| `GET /api/search?q=...` | `{tracks:[{id,uri,title,artist,album,artUrl,durationMs}],error?}` |
| `POST /api/search/describe` with `{guestId,requestId,text}` | `{search:{id,text,status:"pending"\|"resolved",tracks:[],note}}` |
| `GET /api/search/describe?id=...` | The same result of the descriptive search; resolved tracks are in the catalogue format |
| `POST /api/search/cancel` with `{searchId}` | `{searchId,cancelRequested:true}`; the stage ignores the answer |
| `POST /api/request` with `{requestId,uri,requestedBy,dedication}` | The request's status, either at the top level or inside `request` |
| `GET /api/chat?after=...` | `{messages:[{id,role,name,text,createdAt,status,readAt,acceptedAt,work}],withdrawnMessageIds:[],dj:{status,lastSeen,messageWork}}` |
| `POST /api/message` with `{guestId,name,text,requestId,source:"native"}` | `{message:{id,role,name,text,createdAt}}` |
| `POST /api/message/recall` with `{guestId,messageId}` | `{recalled:{id,text,requestId}}`; a retry of a successful recall returns the same result |
| Authenticated `POST /api/admin/playback` with `{paused,expectedCurrentUid,expectedDeviceId,source:"native"}` | `{ok,action:"setPaused",paused,changed,device,status}`; a failure reports `dispatched` |
| Authenticated `POST /api/admin/skip` with `{direction:"next"\|"previous",expectedCurrentUid,expectedDeviceId,source:"native"}` | `{ok,action:"skip",direction,changed,outcome,fromUid,toUid,device,before,dispatchedAt,status}`; a failure reports `dispatched` |
| Authenticated `POST /api/admin/karaoke` with `{command:"stage",active,trackUri}`, where `trackUri` is sent only while the panel is active | `{externalKaraoke:{next,current,previous,tracks,stage:{active,trackUri,fresh}}}` |
| Authenticated `POST /api/admin/configure` with one of `speechEnabled`, `autoJokes` or `bookEnabled`, or `{}` to read the settings | `{requestUrl,bookEnabled,autoJokes,speech}` |

The `RequestDesk` constructor receives the native API's base URL, so the desk
has the URL before it becomes visible and makes its first fetch. The search
request also includes `searchId`, and the stage accepts only a response that
returns the same `searchId` (see "Guest controls"). `requestBaseUrl` replaces
the local URL from the state file; a private caller, such as a test, should
give it in its first run of the stage, also when it tests a missing or
malformed state. A descriptive search polls every 1.5 seconds, and only while
the same editor intent is active. Once a message has `acceptedAt`, its recall
control stays hidden, also after a processing lease ends. The IDs in
`withdrawnMessageIds` remove the rows already in the transcript, and a pending
retry of a recall keeps its identity.

A resolved candidate has `track.match:{basis,rationale,confidence?,sources}`.
The native reader also accepts the fields `matchBasis`, `rationale`,
`confidence` and `sources` directly on the track, so a service in the middle
of an upgrade can send them that way. A work record contains `state`,
`effectiveState`, `summary`, `outcome`, `evidence`, `updatedAt` and
`activeUntil`; the UI keeps the latest record, and it also marks an active
lease that has expired as `unconfirmed` by itself.

The stage reads the playback token only on an explicit click, from the file
given as `adminTokenFile` in the configured state file. It takes that path only
from the state file on disk, and not from the service's network answer, and it
sends the token only to the loopback API, with `X-DJ-Operator:qtra-native`. The
token does not appear in the status or in artwork requests. After a success,
and after an uncertain result, the client reads the state published by the
service; the observations in a command's raw reply do not replace the metadata
of requests and dedications. A refresh over HTTP that is older than the
current observation of the file, or than its revision, is ignored. The server
checks the occurrence and the device against a fresh observation and performs
the single explicit transport operation.

`/pauza`, Ctrl+P and the playback button send an explicit pause while Spotify
plays and an explicit resume while it is paused; they do not send a toggle.
Before the stage handles the events of a published state, it sets five
conditions of its controller from that state: `playing` and `paused` from
`playbackState`, and `karaoke.next`, `karaoke.current` and `karaoke.previous`
from `externalKaraoke`, the service's rules for tracks sung from a prepared
timing file (when the field is absent, all three hold). When the condition for
a next, a resume or a previous does not hold, the stage refuses the command at
once, gives the condition's name and does not send a request; a pause does not
wait on any condition. While the lyrics mode shows a prepared Spotify timing
file, the stage reports this to the service (`/api/admin/karaoke`,
`command:"stage"`) at once and every 10 seconds, and reports `active:false`
when it stops; the status field `karaokeReport` shows the last report and the
service's answer.

The artwork comes from `nowPlaying.artUrl`, or from a supplied `image` URL.
The stage reads at most 2 MiB of the response, accepts a source image of at
most 4096 pixels on a side, and decodes it to 320 pixels. The stage reads
covers into a cache, with one read per address at a time: the current song's
cover when the cache lacks it, and the covers of the songs ahead as soon as the
service lists them. The service is the single source of truth for that set
(its state's `ahead`, `SONGS_AHEAD` in `booth/service/server.py`: the next song
and the songs reached by up to three skips in a row), and the stage reads the
covers of exactly those songs. As a result, the card shows a song's cover
together with its title even after a skip or two, and the stage and the
service agree on the songs ahead. The cache's limit is the number of songs
ahead plus two, for the song playing and the one before it
(`Cover::besidesAhead`), so the limit follows the size of the set. A cover is
stored only while its song is playing or ahead, and a cover that arrives after
its song has left both is not stored. A cover that arrives after its song's
card is already shown fades in over the musical placeholder. Status lists the
reads in flight as `artwork.reading`, the number of songs ahead as
`artwork.ahead`, the cache's limit as `artwork.cacheLimit`, and how far the
cover has faded in as `artwork.shown`.
Painting does not touch the network or files; a cover that fails to load
leaves the musical placeholder in place.

## Text in boxes

Every text box on the stage is fitted by one rule, `text_fit::fit` in
`include/demo/text_fit.h`. Text takes the largest size between its design size
and a minimum that lets it fit its box in at most a given number of lines. Text
that does not fit even at the minimum size is cut at a whole word and ends with
"…"; a single word longer than a line is cut inside the word. Wrapped text
keeps the size and the line count found by the fit, and the rule then chooses
where the lines break. It breaks first at the end of a sentence, wherever that
keeps the line count, and then so that the lines form a slight comb: each line
a little longer than the next, or each a little shorter (an inverse comb), and
the rule picks the form that fits the words more closely. The first and the
last line differ in length by about an eighth of the box's width (`combSpread`
in `include/demo/text_fit.h`), or by less when the lines are too full to step
by that much. As a result, a block of lines does not look cut to one length,
and the last line does not hold a single leftover word. A full stop after a
number or a single letter ("21. studenoga", an initial) does not end a
sentence. The record of each fit in a status reports `sentenceBreaks`, the
lines that end where a sentence ends, and `lineShape`: `comb`, `inverse comb`,
or `even` for a single line or for lines too full to step. The same layout
measures the text and draws it, so the drawn text matches the measured text
exactly. The parts of a text can differ in weight and colour, such as a key in
bold cyan followed by its action; they are measured as they are drawn, and a
cut leaves the text before it unchanged, so each part keeps its look.

The rule covers the header and current-track panel, the request card and its
guest address, the queue cards and the mood line, the photograph's caption band,
captions, the delivery bubble, the countdown's number and finale, both lyric
panels (the sung line keeps its syllable colours), the playback check under the
current track, the scene's name tags, and the dance's tram sign and stadium card.
On the desk it covers the title, the DJ's online state, the line above the
chat, the hint in the Magic box, the chosen song's title and artist, the Magic
box keys and the notice. The desk's labels are `FitLabel`s: each keeps its
whole text in the `text` property and draws the fitted text. The Magic box rows
cut each text at a whole word at the row's design size, so all rows of a list
have the same size. Unless a box sets another minimum, its text can shrink to
80% of the design size before it is cut. A caption can shrink to 60%, so a very
long caption is cut while it is still readable; the notice and the Magic box
rows do not shrink.

The labels do not use separators: the Magic box keys are in two columns, each
key in the accent colour followed by its action, and the request card and the
mood line set their keys apart in the same way.

The stage's status reports every fitted box under `text.boxes`, by name: its
box, the extent of its lines, the size chosen, the line count, whether words
were cut, and whether the text fits. The overlay's boxes are as they were last
drawn. The desk's boxes (`desk.*`, `notice`, and `popup.<row>.<part>` for the
Magic box rows, each in its widget's coordinates) show their state at the
moment the status is read. `text.overflow` lists every text that left its box,
and `text.shortened` lists every text that was cut. The scene's tags and signs
are listed there too, under their names.

```sh
(cd build/release && ctest -R text-fit --output-on-failure)
python3 -m unittest discover -s booth/tests -p test_stage.py -k every_text_box -k every_desk_text -v
```

The self-test checks the rule on fixed cases, on formatted parts and on random
texts in random boxes: the lines stay inside every box that can hold one line
at the minimum size. `every_text_box` gives every box on a private stage a text
far too long for it, and checks each report while the timed parts (the notice,
the finale, the delivery bubble) come and go. `every_desk_text` does the same
for the desk, with a long error from a failing chat service, songs with long
titles and artists in the Magic box rows and as the chosen song, the command
rows, the hint for an unknown command, and the notice. The every-act test of
the dance suite checks the scene's text in each act, the tram's sign included.

## Verification

```sh
python3 -m unittest discover -s booth/tests -p test_stage.py -v
```

The integration test starts its own Xvfb display, qtra process and HTTP
fixture, and checks their display, PID and private service port before it
sends input. It refuses the host's display mode, and it passes the service URL
before the stage is constructed. It tests the atomic replacement of the state
file, how long captions stay and that each shows once, the recovery from
invalid JSON, changes to the real scene actions, the native search and request
widgets, multiline chat and dedications, the restoring of a query, retries
after a failed send, stale search replies, the fixed bounds of the Magic box,
the real keyboard behaviour of Enter, Shift+Enter and Escape, incoming replies,
a recall that fails, a recall that races an edit and an idempotent recovery,
the explicit descriptive search and its stale results, the cursor's sizes in
its scope, the bounds of the compact footer, and the complete release of the
stage. The idle-return test waits for the actual quiet interval of two minutes
and checks that an incoming DJ reply restarts it.
Every private host runs with glibc filling freed memory with a pattern, and
with glibc's per-thread cache turned off, because that cache skips the fill.
A stage or dance generation whose teardown touches a destroyed object then
crashes the host in the test that releases it, instead of corrupting the heap
unnoticed; `test_stage_release_during_a_chat_scroll_keeps_the_host_alive`
releases the stage while a chat scroll is running.
The keyboard checks use `xdotool` on the test's private X display. Set
`PARTY_STAGE_CAPTURE` to an absolute PNG path to inspect the private window;
the same run also writes `native-ux-search.png` and `native-ux-empty.png`
beside that file, and `native-artwork-queue.png` from the fixture for covers
and controls. The private tests cover stale artwork, the bounds of the cache and
of responses, the separation of durable work marks from read marks, explicit
playback commands marked with their source, that an uncertain dispatch is not
retried, and a delayed HTTP reply from the service that races a newer state
file. Other fixtures read the actual cursor pixels through XFixes while the
pointer stays still over a click, a busy state and a disabled state, exercise
Ctrl+P and Ctrl+K, check that a stale intent bound to an exact draft is
rejected, let unchanged LLM leases expire, and cancel stale result thumbnails.
`python3 -m unittest discover -s booth/tests -p test_window_toggle.py -v` runs
the separate private fixture for the life cycle of the Ctrl+Tab and F11
bindings.

## Procedural dance act

`booth/stage/dance.cpp` is an independent GUI module that submits its actors
to the shared scene compositor. It follows the bounds of the free main pane,
while the guest panel, open at all times, and the captions keep their layout in
screen space. The fleet and the dancers share the scene's depth. The first act
combines a faceted disco ball, a neon floor in perspective, slowly sweeping
lights and up to 24 larger pieces of confetti drifting over the whole stage.
The second act has flowing ribbons and orbiting records. The third adds six
larger conga robots, led by a smiling vinyl record in a party hat; their
speaker bodies, antennae, arms and legs dance along a winding trail on the
floor. The fourth is a stadium wave of eight large robots with speaker bodies,
with occasional four-second OPA and BIS scorecards that fade in and out
softly. The floor has fewer tiles and the mirror ball fewer facets, so the
large silhouettes stay readable on a 15-inch laptop.

The fifth is a circular **kolo**: eight large robots hold hands in a closed
ring, step together and turn, drawn in the order of their depth. The sixth is
a blue tram with six dancing robot passengers, a moving city backdrop, turning
wheels and the destination display **SLJEDEĆA: REFREN**. Both are procedural
drawings in the same bounded scene, and they do not need image downloads or
another audio source.

The song artwork is chosen from the actual `nowPlaying` occurrence, URI, title
and artist. The props are listed once, in `booth/plugins/song-themes.json`,
each with its id, the Croatian name accepted by `/motiv`, whether it is held or
worn, and the title words that pick it. A title that contains every word of one
group picks that group's prop, and when several groups match, the first in the
file's order wins. Songs without a match take the props marked `rotation` in
turn. The build embeds the file in the stage modules and the party service
reads it, so adding or renaming a prop takes a change to that file and a
rebuild of the two modules. The props' colours change with each new song;
progress updates, searches and queue edits leave the art of the song playing
as it is. The song key and revision survive a module reload. The native status
includes `theme`, `automaticTheme`, `themeSource`, `songKey` and
`songRevision`, so the DJ can coordinate captions with the art. `themeSource`
is `automatic` or `cue`.

Status lists the props as `propThemes`, each held or worn. A worn prop, the
headphones, is drawn around the box of its carrier's head: a cup over each
side of the head and the band above it. A held prop is drawn upward from a
grip at its base, and its extent is measured from its own drawing in each
frame. It keeps clear of its carrier's head and body, of every keep-clear
region published by the act (its other performers, its scenery and its text,
see below), and of the props placed before it. In each frame, before it draws
anything, the dance decides where each performer is (its cast), then the
regions, and then the place of every prop; the drawing, the regions and the
placement all read the same cast. A held prop is tried beside the body on the
side of the carrying hand, then on the other side, then raised above the head
on either side, at each of the scales from 1.35 down to 0.45, and the first
free place wins. The side and the pose from the previous frame are tried first,
so a prop changes hands only when its place is taken. When every place
overlaps something, the place with the least overlap wins, and the status lists
its collisions. The carriers are the fans of the disco and the streamers acts,
the stadium's two fans in the middle of the front row, and conga robots 0 and
3; the tram's passengers do not carry a prop. The fans and robots that toast
hold a cocktail whatever the song's theme. Status reports every placement of
the last frame under `props`: the carrier, the theme, `carry`, the side, the
pose, the scale, the grip, the boxes of the prop, the head and the body in
pixels, and the regions that overlap the prop, with `clear` for a held prop
and `fits` for a worn one; it lists the regions under `keepClear`. A worn prop
goes where its carrier's head goes, so the status judges it by its fit, and it
still lists every region that crosses the prop. The dance test draws every
theme on every act, and checks each held prop against its carrier, every region
and every other prop, and each worn prop's fit.

The optional `scene.songVisual` selects an existing prop without a rebuild:
`{"trackUid":"the-current-occurrence-uid","theme":"compass"}`, with `theme`
set to the id of one of the props. The UID must match the actual current
occurrence; a cue prepared for another queued occurrence waits and leaves the
current art as it is. Set the field to `null`, or leave it out, to return to
the automatic art. The renderer also uses the automatic art for an unknown
theme. A change of the cue leaves the song revision and the act's clock as
they are. When the state file cannot be read, the dance keeps the last accepted
art, also through a module reload. A valid state without a current track shows
the remembered automatic motif until a matching occurrence comes back.

The visuals are reusable starting material, and
[the visual plugin seed](../plugins/visuals.md) describes how to select and
extend them at run time.

The launcher loads the dance with `stateFile` and `agentSocket`. One
asynchronous local socket subscribes to the existing `audio.beat` events; the
module does not open an audio device or control playback. The beat's strength
gently raises the brightness of the geometry, with a decay of 0.55 seconds. The
act is drawn for every frame rendered by the cube, about 60 per second, and
stops while the window is hidden. The act does not use full-screen flashes or
blur passes. Status reports the frames, the beats received, the connection's
state and the paint time.

Disco, streamers, conga and stadium keep the current song's large held motif
and the party toast. In the kolo, the robots keep both hands linked; the tram
shows its passengers dancing inside its windows.

`act:"auto"` moves through the six forms every **60 seconds**, independent of
the service's slower changes of the background scene. The order is `disco`,
`streamers`, `conga`, `stadium`, `kolo`, `tram`. `act` set to one of those
forms holds it until automatic mode is selected again. `startAct` selects the
first form and keeps automatic mode, for example
`{"act":"auto","startAct":"kolo"}`. The optional `formSeconds` accepts a whole
number from 1 to 600, to change the interval deliberately. `clockSeconds` sets
the acts' clock to a number from 0 to 1000000, so a test can reach a chosen
moment of an act; the stadium card, for example, shows from second 1 to second
5 of every 22. The rotation goes on when the state file is unchanged or cannot
be read for a while. Status includes `availableActs`, `formation`,
`formIntervalMs`, `nextActAt` and `clockSeconds`.
Releasing or hot-reloading this module removes only its scene owner, its timers
and its event connection; the audio module and the stage with its request
panel keep running. The module runs on the GUI executor. The dance's handover
entry keeps the current choice across a module reload, together with the time
left in the current form.

`python3 -m unittest discover -s booth/tests -p test_dance.py -v` runs the
regression tests for the module's life cycle on a private display, for
synthetic audio events and for occurrence cues, and the cases for the kolo and
tram drawings, the independent clock, the manual hold and the reload. These
tests start their own display, host, HTTP fixture and socket of synthetic
beats. The photograph case reads the composited screen with ImageMagick's
`import`, because a grab of the window paints the front layer itself, and
checks that the confetti cover a grey photograph without darkening it.
For [visual previews](../plugins/visuals.md#build-and-preview-silently), use
`booth/tests/capture_booth.py`. It runs the manifest with the audio visual,
while the isolated dance fixture leaves that module out and shows the demo
cube.

## Shared scene depth

`include/demo/scene.h` defines the scene, a QObject with the object name
`sceneDepth` and a child of the existing CubeWidget. The stage, dance, orbit,
Möbius, song orbit and audio modules are loaded separately, and the modules built with the
same identity of the scene's code find that same object and each register
their own owners (see [Registry identities](#registry-identities) for modules
of different identities). The registry is an object in the host's object tree,
and not a static variable of each library, so every module reaches the same
one. Each owner unregisters before it destroys its drawing state. When its
last owner leaves, the scene deletes itself: it disconnects the frame hook and
releases its GL resources with the right context current. The host keeps every
loaded library, including the code of the generation that created the
registry, so the other owners can go on using the registry.

The frame hook uses the host's current projection, framebuffer and depth
buffer. Each body and each name tag of the fleet, and each dancer, prop holder
or piece of scenery, is a billboard of its own. Wheels, hands, carried props and
tram passengers are drawn with their body. A name tag is placed against the
bounds of its robot's drawing in the same frame, as measured by the recorder
(`scene::placeTag`), so the tag stays beside its robot through a carried prop,
a pose or a change to the drawing. A walking robot's tag is on the floor just in
front of its wheels, so the floor rows in front of the robot do not cover it. A
flying robot's tag is just above its rotors at its depth, because a carried
record hangs below the robot. A tag stays within the stage's width: when its
robot is partly past the left or the right edge, the tag sits at that edge,
next to the part of the robot still drawn. A tag moves to its robot's other
side when, on its own side, it would leave the stage above the queue strip or
cover a tag placed earlier. The stage status lists every tag in
`sceneDepth.tags` with its owner, its side, its gap and whether it still
overlaps another tag. A tag whose box does not fit on the stage on either side
is not placed, and the status lists only the tags drawn by the scene. One
shared function gives the depth of the ground plane: it maps the projected
position of a foot to its distance from the camera. Floors and shadows use
that ground plane, and ambient marks are on a far plane. Opaque pixels are
depth-tested and write depth; transparent padding is discarded, and translucent
edges and marks blend without writing depth. The host cube draws first. The
shared scene then runs every geometry provider's preparation and its optional
background, each once, and draws all opaque work of the sphere and the rim
before the actors' opaque pixels.

The transparent interiors of the Möbius ribbon and the triangles and points of
the audio ring use the same intervals of camera distance as the actors. For an
interval from far F to near N, the half-open rule is N < distance <= F. At each
row of the viewport, the common ground depth splits that interval, and the
scene draws in this order: the geometry owners' translucent passes (the Möbius
interiors and the audio ring) on the far side of the ground, the complete
stable ground group, and then those passes on the near side. The groups of flat
actors follow from far to near, and actors at equal depth share one interval.
A fragment's distance is computed from the actual projection, the viewport's
origin and height, and the depth range. Ground meshes are split where the
reciprocal depth is clamped, so their rasterized depth matches the calculation
for each row. As a result, partly transparent actors can cross the actual
translucent rings as well as the opaque geometry of the cube, the sphere and
the rim. During the slices, the providers only draw their prepared buffers;
the analysis, the history, the animation clocks and the beat events advance
once per frame.

Delivery speech bubbles, photographs, lyrics, captions and request controls are
screen UI above the scene. The stage draws the parts of its UI that follow the
state (the header, the current track, the request card and QR code, the
photograph and the queue) into a cached layer, once per change of the state. A
repaint copies the changed part of that layer and draws on top only the parts
that change with time: the track's progress line when its filled width
changes, the fades of captions, the delivery bubble while its pointer follows
the robot, and the lyrics. The delivery bubble belongs to the scene, so it is
hidden while a photograph is shown. Status reports `overlayPaintMs` and
`overlayLayerPaints`.

Front actors are drawn above all of that. An actor submitted with
`Frame::front()` is taken out of the scene's depth order and goes to the front
layer (`sceneFront`), a QOpenGLWidget kept on top of the stage pane and
composited by Qt after the widgets' backing store. The layer is a child of the
window, is kept over the cube's rectangle, and is created when the first front
actor arrives. Confetti, both the act's drifting pieces and the `/konfeti`
cannons, are front actors, one per piece, so they fly over photographs, the
countdown card, captions, panels and buttons. Front actors have a budget of 192
per frame, separate from the scene's 96. The scene rasterizes them into its
atlas with the other actors, and the layer copies each one out of the atlas as
a textured quad: Qt shares the OpenGL contexts of the widgets in one window, so
the layer samples the atlas texture directly. The scene sets a fence after it
writes the atlas in the cube's context, and the layer waits on that fence before
it samples. The layer's framebuffer is single-sampled, without a depth or
stencil buffer, so a frame of the layer costs one clear and one draw call. Qt
blends a QOpenGLWidget's texture over the window as straight colour, so the
layer divides the atlas's premultiplied colour by its alpha; without that step,
faint pieces would darken the content under them. The layer lets every mouse
event through, repaints with each frame of the cube's animation timer, and is
hidden while its list of actors is empty. A QOpenGLWidget first shown inside
another widget's paint does not join the window's composition, so the layer is
shown and hidden from the event loop, after the paint that changed its actors.
Stage status lists front actors with `front: true` and reports the layer's
`visible`, `frames`, `paints`, `quads` and `sharesAtlas` under
`sceneDepth.front`.

The compositor records and draws every actor for each frame rendered by the
cube, so actors move at the cube's frame rate, about 60 per second. A paint
engine records each actor's QPainter commands in memory and also measures their
bounds on the device, text included. Qt's OpenGL paint engine replays the
recordings into a page the size of the window with 4x multisampling, and the
page is resolved into one atlas texture that holds up to four pages. A run of
text is drawn from a cached image of the text, placed at its exact fractional
position with bilinear filtering. Qt's glyph cache would put the text on whole
pixels while the shapes around it move by fractions, and the tram's destination
sign would then step against the swaying tram, and a robot's name against its
tag. The compositor rasterizes everything on the GPU and does not upload images
to it. One shared sampling scale shrinks only when the actors would need more
than four pages, so a large viewport keeps every actor submitted. The scene
accepts at most 96 actors per frame. A ground sprite drawn for one interval of
depth covers only the screen rows whose floor depth lies in that interval.

Qt's paint engine sets only the GL state needed for its own drawing and assumes
defaults for the rest. Before painting a page, the compositor therefore
disables face culling (the cube enables it, and the flipped page reverses the
winding of every glyph quad) and unbinds the sampler objects and the
pixel-unpack buffer. It binds the page through QOpenGLFramebufferObject, so Qt
records the page as the context's current framebuffer: Qt's glyph cache copies
through a framebuffer of its own and then binds the recorded framebuffer again.
For the neighbouring render callbacks, the compositor restores the GL program,
buffer and texture bindings, the sampler, blending, the depth test and depth
range, the stencil, viewport, scissor and framebuffer state, the clear values,
the point size, and the rasterization and pixel-unpack state. The stage's
status includes `sceneDepth`, with the counts of owners and frames, each
actor's bounds and depth, the atlas pages, the rasterized pixels and the scale,
the per-frame `timingMs` for recording, page painting and compositing, the
counts of transparent draws, and errors. Its `gpu` field reports where the
GPU's time goes, measured with timestamp queries in one frame of every four
(`src/gpu_timeline.h`). `gpu.cube.phasesMs` holds the recent average of each
phase of the cube's frame: the render queue, the cube, the other
frameRendered receivers, the scene's record, its raster (with the clear of the
multisampled page, the drawing of the actors and the resolve into the atlas),
each geometry owner's background and opaque passes, and the composite.
`gpu.cube.markedFrameMs` is their sum, and `gpu.cube.processBusyMsPerFrame` is
the process's GPU busy time per frame from the driver, which also covers the
work outside the marked frame, such as Qt composing the window. `gpu.front`
reports the front layer, which draws in its own context. An interval is the
time that passed on the GPU between two marks, so it includes any time the
GPU waited for the CPU; on a loaded machine the phases grow by that waiting. The audio module reports
`framesPrepared`, `backgroundDraws` and `sliceDraws`. Each entry point refuses
a call from the wrong QObject thread before it touches its owner, and a release
that needs GL also requires the cube's own context to be current.

### Coming on and going off

When anything comes onto the party screen or leaves it gradually, it
follows one rule, `scene::Fade` in `include/demo/scene.h`. A fade takes 0.8
seconds from hidden to shown and back, eased at both ends, and a fade that
reverses halfway continues from the level reached so far, so the element
does not jump. Interface elements that respond to the user's own typing,
such as the Magic box's panel, fade at the rule's shorter `responseSeconds`
(0.17 s), and that panel unfolds from 60% of its height as it comes in
(`Fade::unfoldShare`).

An element that moves to another place gets there in one continuous move,
eased at both ends, so the eye can follow it from its old place to its new
one (`Fade::pass`). A move along the party screen is a large motion for
someone watching it, so the element dims on its way, to 35% opacity
(`passStrength`) at the middle of the move, and returns to full opacity at
its end. An element that comes onto the screen during its move fades in on
the way, and one that leaves the screen fades out. When the queue changes, as
when the next song starts, each queue card moves to its new place this way,
and its old number crossfades into its new one. A card that is new on the
strip comes in from the place to its right, a card that left the queue moves
towards the place to its left, and a card pushed past the end of the strip
moves towards the place beyond the end.

Stage status reports the queue's last passage under `queuePassage`: its
`progress` (1 once the cards are at rest), its `seconds` and `passStrength`,
and under `cards` each card that changes its place. For each such card it
gives the places `from` and `to` (counted from 1, and 0 for a place off the
strip), whether the card `left` the queue, its `way` (`moves`, `arrives` or
`leaves`), its current position (`at`) and opacity (`strength`), and the
shares of that opacity drawn with its old number (`leaving`) and with its new
one (`arriving`). During the passage, `queuePreview`, the stage's `text`
records and its published panels already give each card at its new place.

An element in motion (the queue's cards on their way, the photograph fading
in or out, a cover that arrived after its song fading in) is drawn in the
stage's time-driven pass, from an image of it rendered once for the move, and
only over its own region. The cached layer holds everything at rest, and the
stage draws it again when an element starts or ends a move, not on every
frame of the move. The stage keeps these moving elements in one list, and
the layer, the tick and the frame all go through that list. Each time the
layer is drawn, the stage records for each element whether the layer left it
out, and the frame draws an element exactly while the last layer left it
out, whatever the clock says at that paint. An element whose move has ended
is therefore drawn by the frame at its end position until the next layer
takes it over, and in every paint exactly one of the two draws it. Stage
status lists the elements under `movers`, each with its `name`, whether it is
`moving`, the pass that draws it (`drawnBy`: `layer` or `frame`), and how
many times the frame has painted it since the layer was drawn
(`framePaints`). The queue's passage also reports whether the last layer
left it out (`layerLeftOut`) and how many card images the last frame drew
(`spritesLastFrame`). A new moving element goes into the same list.

The overlay advances with each step of the scene's frame clock
(`scene::Scene::onFrame` in `include/demo/scene.h`). The clock steps on the
cube's animation timer, right after the cube asks for its next frame, so Qt
paints the overlay's changes in the same pass as the cube's frame, and the
window composites once per frame. A step taken after the cube's paint would
ask for a pass of its own between two cube frames, and the window would
composite more often than the cube draws. When the stage needs a repaint
between two frames, as after a state read that changes the overlay, the
repaint waits for the next step (`requestRepaint`), and so does the update of
the stage's controls after a state read or under an act's cover. The stage's
own 33 ms timer ticks only when the clock has not stepped for a second
(`Pace::stallMs`), as when the stage has no scene or the cube's window is
hidden. Stage status counts every tick in `tickCount` and the ticks on the
frame clock in `frameTickCount`, and the scene reports its `frameSteps` and
the number of owners that step on its clock (`frameStepOwners`). Qt's own
animations, such as the slide and the highlight of the Magic box popup, step
on the same clock: the scene installs a plain `QAnimationDriver` that
advances only in the scene's frame steps, in place of Qt's default driver and
its timer.

The scene counts the window's passes against the cube's frames under
`sceneDepth.window`: `passes` counts every pass, and `passesWithoutCubeFrame`
counts the passes that did not include a frame of the cube, so a repaint
outside the frame clock, from any module, appears in that count. For the
last 16 such passes, `window.offFrame.last` records the widgets painted in
each (`painted`) and the events delivered by the application since the
window's previous update request (`before`). These events are timers, queued
calls, socket activity, and layout, move, resize, show, hide, style, font,
palette and stacking changes; each appears as its kind and the name of its
receiver, a record keeps up to `eventsPerRecord` of them, and `moreEvents`
counts the rest. `window.offFrame.painters` counts how often each widget
painted in such passes, and `window.offFrame.causes` counts how often each
event came before one. A timer without a name appears with its interval,
such as `timer: QTimer 1500 ms`.

A scene provider (`addOwner`, `addGeometryOwner`) runs inside the cube's
paint. When a provider shows, hides, moves, resizes, restyles or raises a
widget there, Qt repaints the widget in a pass of its own, and
`sceneDepth.providerWidgetChanges` counts each such change by the provider's
owner and by the kind of change, and keeps the last 16. Modules therefore
change their widgets in their frame step: the dance places its lens button
there, and the scene shows and hides its own front layer there too.

The desk's own work every 250 ms (its badges, the DJ's presence, the
console's running rows, and the return to the end of the chat when it has
been idle) runs on the same clock, in the stage's frame step. When the chat's
reply changes the DJ's presence or the line above the transcript, as when it
reports the chat's failure, the change shows with the next frame step too. A
state read, a transport reply and a lyrics or playback command update the
playback controls with the next frame (`controlsDue_`).

The stage, the desk and the dance write a widget's style sheet, text, plain
text, HTML and tooltip only when the new value differs from the current one
(`showLook` in `booth/stage/widget_looks.h`): Qt restyles a widget on every
`setStyleSheet` call, and the repaint and the layouts that run again after it
repaint the window outside the frame clock. Qt's `toHtml()` returns its own
rendering of a document, so `showLook` stores the HTML written to a widget in
a property of that widget and compares new HTML with that copy; the desk
writes the transcript this way. The desk's status counts the transcript's
renders, the renders that produced unchanged HTML, and the writes
(`transcript`: `renders`, `sameHtml`, `writes`). The three modules raise
widgets only when the stacking order is wrong (`raiseInOrder`): raising the
eight playback controls one by one would move each of them and repaint the
overlay under them every time they are laid out.

A focused text field's caret blinks on the same clock (`FrameCarets` in
`booth/stage/widget_looks.h`). Qt blinks a caret on a timer of the field's
input control, every half of the flash time, and each blink repaints the
caret's rectangle in a pass of its own, even at a caret width of 0.
`FrameCarets` holds each blink of the fields made through `FrameCarets::add`
and hands it to the control in the desk's frame step, so Qt toggles and
repaints its own caret inside the cube's frame, at most one frame late. The
desk makes two such fields, the name field and the composer; the composer
also serves as the dedication field and the search field. The flash time
itself is a setting of the whole application (`QStyleHints`), and
`FrameCarets` leaves it as it is. When no step has come for a whole flash
time, the control blinks on its own timer again. The stage's status reports
`carets`: for each field, the blinks handed over in a frame step (`blinks`),
the blinks made by the control's own timer (`unheld`), whether a blink waits
for the next step (`held`) and the field's `box` in the window, and for all
fields the flash time (`flashMs`) and the age of the last step
(`stepAgeMs`). `booth/tests/test_widget_looks.py` fails when a module makes
an editable field outside `FrameCarets::add`, declares a `FrameCarets`
without calling its `step()`, or changes the application's flash time.

### Easing

Every change over time takes its curve from `scene::Ease` in
`include/demo/scene.h`. The stage, the dance, the matrix act's board and the
Qt animations of the stage's panels all read their curves there; the
duration of a change is set where the change is made, and a fade takes its
duration from `Fade`. A change that starts and ends at rest (every fade and
crossfade, a queue card's passage, the lens's zoom, the board's rings growing
and its lights and tours coming and going) eases in and out (`inOut`,
smoothstep). A fade that runs along with a motion or a flash and ends with it
(the confetti, the delivered record on the deck, the board's rings and
flashes and the ripples on its floor) changes at a steady rate (`steady`),
and so does the stadium card's fade. The board's docks approach their places
exponentially (`approach`); a performer or a prop moving out of the way
follows the motion rule (`scene::motion` in `include/demo/scene.h`). The
Magic box's panel grows, and its list scrolls to the chosen row, in response
to the user's input, so both start at full speed and then settle (`settle`);
its highlight springs past its row by about 4% of the move and comes back
(`spring`); the panel fades with `responseFade`, and the chat scrolls to new
content with `scrollToNew`.

The scene fades actors by the same rule when it composites them. A sprite
has an opacity, and an owner opens a fade group (`Frame::group`) around the
actors that come and go together. The scene fades a group in when the group
starts to appear. When the group stops appearing, the scene keeps showing the
actors from the group's last frame in their last positions and fades them
out until they are gone. Actors outside every group appear and go at once.
The dance's acts are groups (`dance.act.<act>`), so an act change is a
crossfade, and the matrix act's board fades in and out with its act. The
stage's ambience (`stage.ambience.<mode>`) and its fleet (`stage.fleet`) are
groups, so a change of scene mode fades them. Scene status lists each actor's
`group` and `opacity`, and each group under `fades` with how far it is
`shown`, whether it is `present`, and how many actors it keeps while leaving
(`retained`).

Everything painted by the stage over the scene fades by the same rule,
through `Fade::Level`:

- the panels under an act's cover (the header, the song card, the request
  card and the QR code) fade out under the act and come back after it; the
  song card fades out of its usual place and into the place reserved for it
  by the act, and the control buttons grow faint as the cover comes and
  return as it goes (stage status `covered`);
- the photograph;
- the delivery's speech bubble;
- captions;
- the countdown's count as it comes in, and the finale word as it goes;
- a fleet robot that leaves its mark for a delivery and comes back.

### Fleet marks

`booth/stage/formation.h` defines a second shared object, `partyFormations`.
An act publishes marks in it: floor points for visiting walkers, floor
points under visiting flyers with each flyer's height above its point, and a
floor lane for performers who cross the set. The dance module computes the
marks for the current act from the same set geometry as the act's drawing.
The stage's fleet reads them every frame: EagleRed takes the first flyer
mark, VIV and Navines take the walker marks, and the delivery robot drives or
flies along the lane. Each robot's depth comes from its floor point, and a
flyer casts a floor shadow there. While no act provides marks, the fleet
rests spread across the stage (`FleetRest` in `booth/stage/stage.cpp`).

The registry has two kinds of owner, the act that provides the marks and the
stage that publishes its panels, and it deletes itself when its last owner has
left, as the scene and the command registry do. The stage acquires it once,
when the stage is built, and remains its owner through its panels for as long
as the stage exists. The next act of the stage's identity therefore publishes
into the same object, and the fleet follows the marks of a replaced dance
through it (`test_stage_fleet_follows_the_marks_of_a_replaced_dance` in
`booth/tests/test_dance.py`). Once the stage and the act have both left, the
object deletes itself, so an object of an older identity does not stay under
the cube.

| Act | Walkers | Flyer | Lane |
| --- | --- | --- | --- |
| disco | dance on the floor in front of the fans | circles the disco ball, passing in front of and behind it | in front of the fans |
| streamers | dance between the fans | weaves along the ribbons | in front of the fans |
| conga | join the end of the line | leads the line with a record | in front of the line |
| stadium | wait in the aisle between the rows | sweeps above the crowd | the aisle |
| kolo | turn a small ring inside the kolo, against its direction | circles above the dancers with a record | in front of the ring |
| tram | wait on the platform in front of the tram | patrols above the roof, in front of the wire | the platform |

Visiting performers, their records, their name tags and their speech bubbles
keep clear of an act's text. With its marks, an act publishes keep-clear
regions (`Formation::keepClear`), computed from the same boxes as its
drawing, each with a kind. Its text areas are of kind `text`: the tram's
destination sign for the whole act, and the stadium's card from 0.6 seconds
before it fades in until 0.6 seconds after it has gone, marked as shown only
while the card is drawn. Its performers' heads and bodies are of kind
`performer`, and its scenery, the disco ball and the streamers' orbiting
records, of kind `scenery`. The act's own props keep clear of every kind. The
stage's visiting performers, on the floor or in the air, keep clear of the
text only, and pass in front of or behind the act's performers, props (kind
`prop`) and scenery by depth: EagleRed circles the disco ball through the
fans' raised props instead of steering around them. An act that adds text or
scenery publishes it in the same way.

Every visiting performer's depth goes through one rule, `scene::OverlapSides`
in `include/demo/scene.h`: the depth of each robot on its mark, of a delivery
robot and of the delivery's record. A performer's depth comes from its floor
point. Where the performer overlaps an actor and both stand on the floor, each
drawn above its own floor point (a robot on its wheels, a dancer, a fan, the
tram on its rails; the dance adds these actors with `Frame::stand`), their
floor points give their true order, and the performer takes that side in every
frame: a walker passes a dancer and her raised prop as it walks past her, and
a walker on the platform is drawn in front of the tram. Where one of the two
is not drawn above its floor point (a flyer above its shadow, a record in the
air, the disco ball, the streamers, the city behind the tram), its depth does
not tell which of the two is in front where they overlap. In the conga, for
example, while the drone hovers over the leader's prop, the nearer of the
drone's floor point and the leader's changes twice in every wave. For such a
pair the performer holds a side for as long as the two overlap, so it changes
sides beside the actor and not while it is drawn over the actor, unless its
sides conflict. A hold starts on the side given by the floor points, unless
the sides already kept by the performer rule that side out and allow the
other; then the hold starts on the other side. Two visiting performers that
overlap keep one shared side between them: the performer placed later in the
frame keeps that side against the other's depth in the same frame. When the
performer cannot keep every side, as when EagleRed overlaps two kolo dancers
that circle past each other, it keeps as many sides as it can: first the floor
orders, then the sides of the act's actors, then those of other visiting
performers, and among the choices that keep equally many it takes the one that
leaves it nearest to its depth in the frame before. It then passes each actor
whose side was given up, and from then on it holds its current side of each of
them.

The stage reports the rule's outcome under `overlapSides`. For each performer
it gives whether the performer stands on the floor (`stands`), its floor
point's depth (`floor`), its kept sides (`holds`: each actor, the side,
`front` or `behind`, whether the floor points give the side, and whether the
floor point asks for the other side now), the number of refused changes of
side (`refused`), the number of frames with conflicting sides (`conflicts`),
whether the sides conflict now (`conflicting`), and the sides given up in the
last conflict (`lastConflict`). The rule also checks its outcome in every
frame the scene draws. Where the drawings of a performer and of an actor
overlap in two frames in a row, and one of the two does not stand, the
performer must be drawn on the same side of the actor in both frames, unless
it gave up that side in a conflict. The performer gives up a side against the
actor's depth in the frame before, so the two drawings pass each other in that
frame or in a later one, and the check allows that change. The stage counts
the pairs compared this way (`comparedOver`) and those drawn on different
sides (`swappedOver`), and reports the last such change of side
(`lastSwappedOver`: the actor, the sides before and after, and the bounds of
both drawings). A test reads these counts instead of comparing two of its own
readings, because two readings are one or more frames apart and the performer
may pass beside the actor between them. The rule takes a performer to be
beside an actor once the bounds of the performer's drawing are clear of the
actor's bounds in the frame before, which add a margin of two pixels round the
actor's drawing. The scene reports, for each actor under `sceneDepth.actors`,
whether it stands, the bounds of its drawing (`drawn`) and the area rasterized
for it, those bounds rounded out with that margin (`bounds`). For each
performer, the stage lists the kinds of region to keep clear of in
`keepClear.avoids`, and for each name tag in `keepClear.tagAvoids`.

An act can also be drawn in front of the stage's own panels.
`Formation::covers` lists the regions covered by the act, and there the stage
leaves out its header and the shade behind it, the card of the song playing
and the request card with its QR code, and shows its control buttons (the
playback button, its status line and the shortcut row) at 8% opacity until the
pointer is on one. An act that covers the song card's usual place can keep
another place for the card (`Formation::songCard`). The stage then draws the
card there, as wide as the place and as tall as the place allows, and does not
publish it as a panel, so the act's props do not keep clear of it. The matrix
act does both. Its board is at the top of the pane, 48.8% of the pane's height
tall, and it arranges its flows as it would a quarter of the pane lower
(`boardTopBefore` in `booth/stage/des_view.h`). The board is drawn just behind
the robots on the docks, so the set is behind it and the robots and their
props are in front. The board's outline leaves out a cut at its lower left,
below the flow of the robots' resources (`DesBoard::cutBox`); every flow and
every enlarged flow stays out of the cut, and the stage shows the song card
there. The board does not push the performers: the robots cross it freely.
Stage status reports `actCovers`, `songCardPlace` and `faintControls`; the
dance's `matrix` status reports the board's `area`, the `songCard` box, the
board's `depth`, and its `cut`, with whatever reaches into the cut listed in
`cutCrossed`.

When a rule fires, the board shows its flow enlarged (the lens). The lens
opens and closes at its own pace, 0.9 seconds each way, continuing from its
current opening. When the same flow fires again while the lens closes, the
lens opens again from there, and a firing in another flow waits until the
lens has closed on its current flow, so the lens moves without a jump and
shows one flow at a time. Once the lens is open, the board holds still on
the rule before the rule's dots run: 1.1 seconds after the lens has opened,
or 0.6 seconds when the lens was open on that flow already. Meanwhile a soft
glow pulses along the rule's arcs, round its bar and round each place that
the rule is going to mark, and the glow fades as the dots arrive; the places
and the rule's column in the matrices light up when the dots get there. The
board shows the rules that fired and the events that were refused as entries
of a queue, in the order of the controller's log. Because of the lens's pace
and its hold, an entry lasts at least 5.2 seconds: the lens closing and
opening, the hold of 1.1 seconds, and 2.3 seconds for the dots. An entry
waits at most two entries' time (10.4 seconds) behind the firings before it,
so the rules that fire in one step after another firing, such as a
countdown's end and the volley that follows it, are each shown in turn; a firing
that would wait longer is shown on the map only. When the rule in
focus started a job that ended before the board shows the job's dot
arriving, such as the 2-second volley, the job glows from then on for as
long as it ran. The board's `focus` status reports the hold as `leadMs` (-1
while the lens is not open on the rule's flow) and the flow shown in the
lens as `lensFlow`.

A button in the board's lower right corner, showing a play triangle with a
magnifying glass over its corner, turns the enlarging on and off. The
commands `/matrica zumiraj uključeno` and `/matrica zumiraj isključeno` do the
same without changing the act, and so does the setting
`/postavi zumiranje=uključeno|isključeno`. With the enlarging off, the flow in
focus stays in its place on the map and only the rest of the map dims around
it, at the same pace and with the same hold before its dots run. The button
shows only in the matrix act. Like the stage's buttons, it is a child widget
of the cube, because the dance's own layer lets mouse events through. The
board holds the only copy of the setting (`DesBoard::Settings`). It makes
each new layout on a worker thread with the settings of the moment the
layout starts, and when it shows the new layout it keeps the settings of that
moment, so the setting holds across every layout. The button only displays
the setting, and the dance reads the setting from the board for its handover
entry (`lensZoom`), its status and `/postavi`. The dance reports the setting
as `lensZoom` and the button as `lensButton`, and the button's `showsSetting`
is false whenever the button's state differs from the setting. The board reports
the setting as `focus.lensZoom`.

The button is an act's control over the stage, and `party::placeControl` in
`formation.h` places an act's control clear of the stage's panels and
controls. Where one of the stage's panels, such as the karaoke card, meets the
button's place, the button moves the shortest way inside the board, upward
where it can, until its margin is clear of the panel. While every place on
the board meets a panel, the button is hidden. `lensButton.keptClearOf` gives
the name of the panel that moved or hid the button. The button is placed after
each frame, and `lensButton.placedAgainst` lists the panels published at that
moment. A panel published after the placement can meet the button until the
next frame places it again.

Everything shown by the stage over the set is published as one of its
panels. The stage draws each card through one function that also records the
card (`drawPanel`), and
it records the QR code and the book's photograph through `recordPanel`, so
drawing the song card, the request card, the karaoke card, the caption, a
delivery's bubble, the book or the queue preview also publishes it. Each
widget placed by the stage over the set is registered where the stage makes
it (`overSet`) and is published while it is visible: the playback
button, its status line, the shortcut row and the view of untimed lyrics. The
act's props keep clear of all of these panels, as they keep clear of the
act's own set.

The act does not know the size of the performers drawn by the stage's fleet,
so the stage places them. In every frame the stage measures each robot's
drawing, the carried record included, and the regions repel the robot through
a potential field (`party::clearPush`), with 6 pixels to spare. The push
follows the gradient of a smooth distance between the robot's box and each
region, so it turns and shrinks continuously as the robot and the region move:
a robot drifts around text that moves in, such as the stadium's card, instead
of flipping between the exit above and the exit below. The sideways part of
the push is scaled down to 0.4 (`clearPushSideways`), so a walker mostly walks
forward or back along the floor, and a flyer mostly climbs or sinks over the
same floor point. A weak spring draws the robot back toward its mark
(`scene::motion::springBack`) by 95% of its offset in a second, at most 144
pixels a second sideways and 360 up or down, by the same distance over a
second at any frame rate. The push then moves the drawn-back place out of
every region that overlaps it, so a robot held off its mark by a region rests
at the region's edge. The drift follows the stage's motion rule
(`scene::motion`) and starts as soon as a region is announced, so the robot
has left the region before its text shows. The drift does not take a performer
off the stage, and the stage does not hold a performer on it either: a
performer whose own path leaves the stage, as EagleRed's does in the conga and
a delivery robot's does as it arrives and leaves, follows that path off the
stage and back. The stage keeps a shown region uncovered: when the drift has
not got far enough, or when text appears already shown, as when the act
changes, the robot moves off the region at once by the shortest move that
clears it (`party::clearOffset`). The stage's `clearRules` lists the kinds of
region to keep clear of, and the list holds only the act's text (`text`). For
the push, the act's text counts as wider on each side: by 120 layout units, or
by half the robot's width if that is more, for a robot on its mark, and by 240
layout units for the delivery robot, so the delivery robot's lane rises or
sinks well before the robot reaches the text, and its speech bubble moves with
it. A layout unit is a pixel at the stage's reference size of 1280 by 800
pixels, and on another pane it scales with the pane, from 0.65 to 2 pixels
(`layoutUnit`). When the act's text leaves the lane too little height for the
delivery robot, its bubble and its record, the robot is drawn smaller, down to
the size that fits in the free height above or below the text and under the
header, but not below scale 0.65 (`smallestDelivery`). When the deck lies
under the act's text, the delivered record lands beside the text, on the side
where its flight begins, so the flight does not cross the text; on the tram it lands on
the roof. A name tag keeps clear of the act's text, as its robot does: the tag
treats the text like another tag and moves to its robot's other side. It
passes the props by depth together with its robot, because the tag stays
placed against its robot.

Stage status reports the regions used in the last scene frame under
`keepClear.regions`, and each performer's move under `keepClear.shifts`;
`delivery.bubble` is the speech bubble's box while the bubble shows. `marks`
reports the marks read in the last scene frame: whether an act provides them
(`active`), the identity of the marks registry (`identity`), the walkers' and
the flyers' marks, and the lane (`laneY`). `party::Formation` holds the
regions with their kinds, the regions where the act covers the stage's
panels, and the song card's place. A dance and a stage of different
identities do not see each other's marks (see
[Registry identities](#registry-identities)), so a reload replaces the two
together.

These tests check the shared scene and the marks, each with a private
display and host:

```sh
python3 -m unittest discover -s booth/tests -p test_stage.py -k shared_scene_crosses -v
python3 -m unittest discover -s booth/tests -p test_stage.py -k shared_scene_transparency -v
python3 -m unittest discover -s booth/tests -p test_stage.py -k book_caption_band -v
python3 -m unittest discover -s booth/tests -p test_dance.py -k shared_scene_budget -v
python3 -m unittest discover -s booth/tests -p test_dance.py -k shared_scene_keeps_its_owners -v
python3 -m unittest discover -s booth/tests -p test_dance.py -k acts_place -v
python3 -m unittest discover -s booth/tests -p test_dance.py -k fleet_tags -v
python3 -m unittest discover -s booth/tests -p test_dance.py -k registry_layouts -v
python3 -m unittest discover -s booth/tests -p test_dance.py -k registries_leave -v
python3 -m unittest discover -s booth/tests -p test_dance.py -k keep_clear -v
python3 -m unittest discover -s booth/tests -p test_dance.py -k covers_the_stages_panels -v
python3 -m unittest discover -s booth/tests -p test_stage.py -k fleet_robots_move_out -v
```

The crossing case draws a real OpenGL plane in front of the fleet and behind
it, and checks that the scene behind an actor shows through the actor's
transparent padding, that the compositor leaves the GL state for the
neighboring render callbacks as it found it, and that the composer's draft, the
Magic box's bounds and the lyrics mode stay as they were. The budget case
draws the streamers in a 4K window within four atlas pages, and releases and
reloads separate module generations in both orders of acquisition. The
marks case checks that the tram's walkers are nearer than the tram and below
its wheels, that its flyer stays above the roof and in front of the tram, and
that the kolo's inner pair stays inside the ring and moves. The tags case
runs the six acts of the table over several frames each, and checks that each
fleet tag touches its own robot's drawing, that the flyer's tag is above the
flyer, and that the tags do not overlap. `-k keep_clear` selects two tests.
The first sends a delivery through the six acts of the table, the tram
twice, with the stadium's card timed to show while the delivery passes, and
checks in every sampled frame that the fleet's and the delivery's actors,
records, tags and bubbles keep clear of every shown region, that each region
encloses its text, and that the delivery robot moved in the tram and in the
stadium and its record moved in the tram. The second checks in the same six
acts that a held prop that crosses one of the stage's panels lists that panel
in its collisions, and that in the conga only a prop on its way to another
hand crosses a panel. The covers case runs the matrix act and checks that
the board covers the stage's header and cards,
that the stage shows the song card inside the board's cut and its playback
controls at 8% opacity, that the robots stay in front of the board, and that
another act gives the stage its panels back. The fleet case loads a probe act
whose text lies across both walkers and the flyer's record, and checks that
each robot moves out vertically without covering the text. The caption case
shows a photograph with a white lower edge and checks that the photograph
ends above its caption band, that the band is dark beside its text, and that
an unchanged state does not redraw the overlay layer. The transparency case
uses the real Möbius and orbit providers, peers drawn with partial alpha and
a tilted ground, and replaces the providers with new generations in the
reverse order of their registration. Its host loads a synthetic PulseAudio
library in front of the real one: the library accepts only the fixture's
own device token and bounds every read, the PulseAudio server address is
unreachable and autospawn is off, so the test does not open a monitor of the
desktop's audio. The release case
(`test_shared_scene_keeps_its_owners_when_a_release_elsewhere_is_refused`)
asks the host to release the stage and the dance under the `object`
executor, checks that the host refuses with `wrong_executor` while the scene,
its two owners and the composer's draft stay, and then releases both under
`gui`. The registry identity cases run a dance of a second identity beside
the stage and are described under [Registry identities](#registry-identities).
With `PARTY_DEPTH_CAPTURE=/tmp/depth.png`, the crossing, budget and
transparency cases save captures of the window beside that path, with the
suffixes `.far.png`, `.near.png`, `.kolo.png`, `.transparent-front.png` and
`.transparent-ground.png`. All input, rendering and synthetic events stay on
the fixture's own private display and in its own host.

### Replacing modules in a running host

A change goes into the live host from master as it is at that moment. Other
changes can reach master between the review of a change and its fast-forward,
so the deployment first rebases the change onto that master and runs the
tests again for every file touched both by the change and by the newer
commits; the modules are built from the result.

Rebuild the modules, then run the launcher, or run `agentctl reload` for the
modules to replace. `python3 tools/agentctl.py compile booth/stage/stage.cpp`
rebuilds one module without running the whole build: it compiles the source
with the build's own command and optimisation level, links the libraries of
the module's target, writes the module's interface record, and renames the
result onto the target's output, the path given in the manifest, so a host
that has the previous file mapped keeps that file. `agentctl reload` also
accepts a source and builds it first. The launcher, and a reload of the dance
from its built file:

```sh
python3 booth/service/launch.py start
python3 tools/agentctl.py --socket "$XDG_RUNTIME_DIR/larics-dj-qtra.sock" reload \
  build/release/agent_snippet_party_dance.so
```

The launcher replaces every module whose loaded generation runs code other
than its build output, all of them in one `reload`. `reload` first loads every
new file. When every outgoing generation and its successor keep the same
compiled runtime, as they do for a change confined to the stage's draw routine
(`booth/stage/stage_draw.cpp`) or the audio module's
(`snippets/audio_draw.cpp`), the host keeps the live runtime, so the editor,
the audio capture and the animations keep running, and it selects all the new
draw routines together (`mode: coordinated`). Otherwise `reload` hands each
outgoing generation over and releases it, in reverse order, and then runs each
new generation in order under its declared executor
(`mode: release-first`). The stage and the audio module take part in the
coordinated replacement, so a set that includes either of them and changes
anything besides their draw routines needs `--release-first`. Without that
option, `reload` and `up` report `coordinated-refused` for the modules of the
set and leave the running set as it was (README, "Editing a loaded snippet
without restarting"). The launcher passes the option to `agentctl up`: such a
change goes in with `python3 booth/service/launch.py start --release-first`,
or with `agentctl reload --release-first` for the modules it changes. When
`up` refuses a set, the launcher's error gives each module's `mode` and says
how to retry (`retry`). A set that contains neither the stage nor the audio
module, such as the dance alone, takes the release-first path without the
option.

The manifest (`booth/stage/modules.json`) lists seven modules. Six of them hand
over their own state through the host's stash
([protocol](../../docs/protocol.md#module-handover)), so a new generation of
each comes up as its predecessor was, without a request:

| Module | Handed over |
|---|---|
| stage | state file, base URL, commands file, window toggle configuration, the rules file when a request gave one, composer draft, panel, fullscreen, lyrics mode, the commands declared by the DJ agent, the console |
| dance | state file, agent socket, act, cycle, form interval and lens setting, and, to resume them, the running form timer, the act's clock, the start of the confetti, the song and the prop theme |
| audio | capture device, sensitivity, dynamic range, style and the state file's key for the style, beat events, state file, whether the visualizer was on |
| orbit | whether the sphere was on |
| Möbius | whether the ring was on, and its radius, width, tilt, spin, alpha and edge inset |
| song orbits | the state file, and the phase of each planet and comet on its orbit; whether the system is on is read from `scene.effect` |

The seventh module, the endpoint of the discrete-event controller
(`agent_snippet_des.so`, built from `src/agent/modules/des_endpoint.cpp`),
hands over an empty entry: its clients' registrations belong to objects under
the controller's port object (`qtraDes`), stay there through a reload, and
the next generation finds them there.

Each module keeps its handover entry current while it is installed, so the
entry is the single record of that state. The stage writes the entry whenever
its configuration changes, and at most every half second while the guest
types; the other modules write theirs whenever a run or a menu toggle changes
their state. A new dance continues the handed-over act, cycle and form timer
from where they are; setting them anew would restart the timer. The stage
switches the orbit and the ring on and off through their menu actions, as the
party state's scene effect asks, and when the stage is released it sets those
actions back to their state before it took control. The song orbits read
their bit of the scene effect themselves, so their handover holds only the
state file and the bodies' phases. A stage refuses to run
beside a live stage of another generation, as the dance does, and releasing a
generation that has no stage installed answers `{"removed": false}`.

After a crash, `launch.py start` starts a new host and brings the modules
back. It gives the host `qtra-stash.json`, beside the state file, as its stash
file (`--stash-file`), and each module persists its handover entry there
(`stash_persist`), so the modules come up with their handovers: the console,
the composer draft, the panel and fullscreen state, the lyrics mode, the
commands declared by the DJ agent, the dance's act and timer, the audio
settings, the Möbius parameters and whether the orbit and the ring were on. A
change made in the last 250 ms before the crash can be lost
([protocol](../../docs/protocol.md#the-stash-file)).

`python3 -m unittest discover -s booth/tests -p test_party_reload.py -v`
brings the six modules of the manifest up on a private host and reloads the
stage, the dance, the audio module, the orbit and the ring with their state,
and `tests/test_module_reload.py` tests `agentctl up` and `reload` with small
modules of its own.

### Registry identities

The scene, the marks and the commands registries are header-only classes, so
every module compiles in the code of the headers as they were at its build,
and an object has the layout and the code of the module that created it. Each
class is a shared object (`include/agent/shared_object.h`): it states
`QTRA_SHARED_OBJECT` with its object's name, and its `acquire` goes through
`qtra::join` with an object of the joining module that lives as long as the
join. For each shared class, the build step that writes the module's interface
record also writes into the module the identity of the class's code as the
module compiled it: a digest of the class's header and of the project headers
it includes, as the module's compilation saw them after the preprocessor
applied the compilation's defines, together with the compiler options that
decide type layout. The interface record lists the same identities under
`shares`, and each registry object holds its identity in the property
`qtraSharedIdentity`.

A change to a registry's header, or to a project header included by it,
changes the identity of every module that joins that registry, and so does a
define that changes the code seen by the compiler in those headers.
`agentctl reload` and `agentctl up` read the host's index of joins, take every
module that joins a changed registry into the same reload, and rebuild each
such module that was not given on the command line from its own sources
against the host (`shared_closure` in `tools/agentctl.py`). A change to the
scene reloads the audio, orbit, Möbius, stage, dance and song orbit modules
together; a change to the commands reloads the stage and the dance, and a
change to the marks reloads the stage, the dance and the song orbits. Both
sets include the stage, so they go in with `--release-first` (see
[Replacing modules in a running host](#replacing-modules-in-a-running-host)).
`include/demo/registries.h` states the rules shared by the three
registries.

A module's `acquire` returns the cube's direct child with the registry's name
and the module's own identity, and creates that child when it does not exist
yet, so a module always gets a registry. The registries' `create` leaves an
object of another identity to the modules of that identity. The scene deletes
itself when its last owner leaves; the commands registry deletes itself when
the last owner of a command or a setting and the console's owner have left;
and the marks registry deletes itself when the act that provides the marks and
the stage that publishes its panels have both left (see [Fleet
marks](#fleet-marks)). Only those removals delete an object, so a module that
has just acquired one keeps it until its first registration.

A registry object runs code of two kinds. The scene's own work runs the copy
compiled into the module that created the object: its frame hook (recording
the owners' actors, keeping the tags drawn in the frame, rasterizing and
compositing), its timer and its front layer. A change to that code therefore
goes live only when the object is replaced, after its last owner has left.
The functions called by a module, such as `acquire`, `addOwner`, `Frame::add`,
`placeTag` and `addTag`, run the calling module's own copy and go live with
that module. That holds for every reload, within one identity as well as
across two.

Two identities of a registry exist side by side while the modules of one
reload come up one after another, when a reload is told to keep a split
(`--allow-layout-split`), and in the test build below. The first module of the
new identity creates its objects beside the old ones, and the old objects
stay until the last module of the old identity is released. The cube keeps
its children in creation order. For as long as both identities exist:

- Two scenes draw in every frame rendered by the cube, in the order of their
  creation, each with its own frame hook, timer, front layer, atlas, fence
  and GL objects. Each front layer copies only its own scene's front actors
  out of that scene's atlas, after that scene's fence, and the layer shown
  last lies above the other. Each scene has its own budget of 96 actors and
  192 front actors, so a frame can hold twice as many, and the cube
  rasterizes two atlases. Each scene sorts only its own actors and slices
  only the translucent passes of its own geometry owners, so the depth buffer
  alone orders the two scenes' pixels. Opaque pixels are ordered correctly.
  Translucent pixels do not write depth, so a pixel of the later scene is
  drawn over a translucent pixel of the earlier one even where it lies behind
  that pixel. A geometry owner's background pass is drawn after the actors of
  the older scene; the audio module draws its linear acts in that pass with
  depth testing off and additive blending, so while the audio module is in
  the newer scene, its glow lies over the older scene's actors.
- The desk lists and runs only the commands registered in the object of its
  own identity, and the fleet reads only the marks published in the object of
  its own identity. A new stage beside an old dance lists neither `/ples` nor
  `/konfeti`, and its fleet rests spread across the stage until the dance is
  reloaded too.

A reloaded module could take over an object of another identity, with the
old object's owners moved into the module's own object. That needs the old
header kept in a namespace of its own, and an adapter in the class's
`create` that reads the owners of the old object and registers them in the
new one; `qtra::join` passes the objects of the other identities to `create`
for that purpose. The registries do not have such adapters today.

The build target `test_party_dance_layout_shift` builds the dance from
`booth/tests/dance_layout_shift.cpp`, a file that includes the dance's
source, with `-DQTRA_SHARED_IDENTITY_VARIANT=shift`; the define gives the
build a second identity for all three registries. The dance tests ask CMake
to build this target before starting their hosts:

```sh
python3 tools/cpu_weight.py run -- python3 -m unittest discover -s booth/tests -p test_dance.py -k registry_layouts -v
python3 tools/cpu_weight.py run -- python3 -m unittest discover -s booth/tests -p test_dance.py -k registries_leave -v
```

The two identity cases run that dance beside a stage of the normal identity.
They check that the scene of each identity draws its own actors with one owner
and without an error, that the front layers of both scenes show and repaint
their own scene's front actors from that scene's atlas at the same time, and
that the commands and the marks stay in the objects of their identity. They
then release the stage and the shifted dance, one case in each order, run a
normal dance, and check that the scene, command and marks objects leave with
their last owner and that one of each remains. The third case
(`test_command_and_marks_registries_leave_with_their_last_owner`) checks that
the command and marks registries leave when their last owner has left and are
created again by the next acquire, and that the marks registry stays while the
stage is its owner through its panels, with the next dance publishing into it.
A probe module built in the test reports the cube's registries in child order
with their identities.

## Song orbits

`booth/stage/song_orbits.cpp` (`agent_snippet_song_orbits.so`, executor
`render`) shows the queue as a solar system. The playing song is a sun at the
centre of the stage: its cover on a glowing disk, with an arc around the disk
that fills clockwise over the song's length. Each song in the queue is a
planet with its own cover, lit from the sun, so a planet behind the sun shows
its lit face and a planet passing in front of it shows its dark side with a
lit rim. A planet's distance from the sun is the time until its song starts,
on a square-root scale, and dashed rings with their minutes mark that time.
The outermost ring is the first of 20, 30, 45, 60 or 90 minutes by which every
song in the queue has started. Each planet goes round at the speed given to
its distance by Kepler's third law (the period grows as the distance to the
power 1.5), and a trail shows where it was in the last seconds. While a song
plays, the planets drift inward and speed up; when the next song starts, its
planet falls into the sun, its cover becomes the sun's, and a ring spreads
from the sun.

A request in the state's `queue` whose status is `pending`, `sending` or
`uncertain` is a comet on a long ellipse around the system, with two tails
that point away from the sun. A guest's comet (one whose `requestedBy` is not
`DJ`) carries a tag with its title and its dedication. When the service
confirms the request in the queue, the comet moves into its orbit
(`scene::Fade::pass`) and goes on as a planet. The three planets nearest in
time carry tags with their titles; each tag is placed against a thin ring
drawn around its planet (`scene::placeTag`) and keeps clear of the stage's
panels and of the act's text, which the module reads from the marks registry
(`booth/stage/formation.h`).

The module reads the state file four times a second: `nowPlaying` with its
playback clock (the stage's rule, `booth/stage/track_clock.h`), `queue` with
each entry's `status`, `durationMs` and `artUrl`, and `scene.palette`. It reads
the covers through `booth/stage/covers.h`, with the stage's limits, which
the stage reads there too. It does
not use the audio analysis. The scene draws the system in its opaque phase,
after every geometry owner's background, with depth testing against the host
cube and without writing depth, so every actor, the other scene geometry and
the stage's panels are drawn over it. The tags and the rings' labels are
scene actors in fade groups.

The system is one of the scene's effects: it is on while the party state's
`scene.effect` has its bit, 8 (see [State file](#state-file)), so `/efekt
orbite` switches it on and `/efekt ništa` switches it off, and it comes and
goes at `scene::Fade`'s pace. The state is the only record of whether the
system is on. The module reads the bit with the rest of the state, from its
first run until its release, also while the system is off, so the songs and
their covers are ready when it comes on. The city and waterfall audio styles
leave the bit as it is. Loading the module adds a checkable **Song orbits**
entry to the Cube menu (`actionSongOrbits`, Ctrl+Shift+Q), checked while the
system is on. The entry does not switch the system itself: the stage turns a
user's activation of the entry into a change of `scene.effect`, by `/efekt`'s
request, and without the stage the entry shows the state again in the next
frame.

A run with `{"stateFile": path}` sets the state file. The first generation
reads the state in its run and fades the system in when the bit is set; a
generation that takes over from a previous one (a reload, or a recovery from
the stash file) shows a system that is on at once, with every body where the
previous generation left it. The handover holds only the state file and the
bodies' phases. A run with `{"restore": true}`, `{"remove": true}` or
`{"toggle": true}` is refused, because the party state switches the system. A
run with `{"status": true}` only reports: `installed`, `on`, `effectBit`,
`shown`, `stateError`, `reads`, `sun`, `planets` (each with `startsInMs`,
`radius`, `periodSeconds`, `angle`, `arrived` and its place on the screen),
`comets`, `rings`, `actors`, `covers`, `menuToggle`, `menuChecked`,
`prepareMs` and `drawMs`.

`python3 -m unittest discover -s booth/tests -p test_song_orbits.py -v` checks
the radii, the periods, the comets and their tags, the capture of a request,
the fall into the sun, the fade as the party state switches the system, the
menu entry, the refused run requests, and a reload, on a private host.
`python3 -m unittest discover -s booth/tests -p test_stage.py -k
scene_effects_include_the_song_orbits -v` checks the stage's effect bits with
the orbits, `/efekt`'s words and combinations, and the menu actions'
activations. `python3 booth/tests/capture_booth.py --orbits FOLDER` captures the
booth with the orbits, with the lyrics card open, and after a guest's request
has entered the queue.

## Magic box commands

`booth/stage/commands.h` defines a third shared object, `partyCommands`, one
per registry identity (see [Registry identities](#registry-identities)). It
deletes itself when the last owner of a command or a setting and its console
owner have left. Each module registers its own commands, with itself as their
owner, and the desk lists, completes and runs every command registered at the
moment. A command has a name, aliases, a usage line, a one-line help, a group
and the choices for its first argument. Names match regardless of case and of
Croatian diacritics. A newer registration takes over every name and alias it
uses from the older commands, an older command whose names have all been taken
leaves the list, and an owner's commands leave with their owner, so a released
or reloaded module takes its commands along without a restart of the desk. The
stage registers the speech, scene, caption, robot, countdown, photo, lyrics
and playback commands, the dance registers `/ples` and `/konfeti`, and the
desk registers `/pjesma`, `/pomoć`, `/postavi` and the console's commands. A
command replies once, with whether it succeeded and a notice for the desk; a
second reply is ignored. It may also write console output lines, before or
after that reply. The desk completes a command's first argument from the
command's `complete` function, given the text typed, when the command has one,
and from its choices otherwise. Each offer can have its own help, and its row
then shows that help in place of the command's. `/pomoć` completes every
command word, each with the help of its command. `/postavi` completes the
setting keys followed by `=`, each with its setting's help and current value,
and after a key, it offers the key's values, the current one marked as already
set. The desk's `commands.details` status gives the help of each listed row.

The registry also holds the modules' settings, with the same owners. A setting
has a key, aliases, its values, a help line, a function that reads its current
value, and a function that sets it and replies as a command does. `/postavi`
lists the settings with their values, and `/postavi ključ=vrijednost` (or
`ključ vrijednost`) sets one; the desk's `commands.settings` status reports
the same list. The stage's switches are `govor` (the service's
`speechEnabled`), `vicevi` (`autoJokes`), `slike` (`bookEnabled`) and
`stihovi` (the lyrics view), and the dance's switch is `zumiranje` (the matrix
board's enlarging). Each switch is set by one function, also called by
`/govor`, `/vic`, `/slika`, Ctrl+L or `/matrica zumiraj`, and accepts
`uključeno`, `isključeno` and their short forms (`uključi`, `da`, `on`,
`true`, `1` and the opposites).

Service commands post to `/api/admin/<action>` with the local admin token and
the `qtra-native` operator label. The stage sends them only to a service on
the loopback address and only with a readable token; otherwise the command
fails before anything is sent. `/slika` (`/foto`) shows a random photograph
other than the one on screen; `/slika iduća` and `/slika prethodna` step
through the book's cards in their order, from the card on screen or the last
one shown (the service's `book` action with `step` `next` or `previous`);
`/slika uključi` and `/slika isključi` set `bookEnabled`, and `/slika stanje`
reports it and the card on screen. `/robot` and `/posveta` start a delivery
whose bubble keeps the message's words to the end, and the bubble widens and
wraps the words onto up to three lines. `/odbrojavanje` draws a large number
with a sweeping ring in the time-driven overlay and, at zero, its finale
word. Each second of the count is a console line, and the finale's rule feeds
the input of the confetti cannons, an input of the dance module
([The countdown and the confetti](controller.md#the-countdown-and-the-confetti)).
`/pauza`, `/dalje` and `/natrag` go through the same dispatch as the
keyboard shortcuts: the controller must accept the run, and the request to the
service includes the expected song and device (`dispatchPlayback`). Their
run stays open until Spotify confirms or refuses. The confetti cannons fire
120 pieces from both bottom corners with drag, gravity and flipping, each
piece a front actor over the whole stage.

### The popup

Command completions and song results are rows of one list, drawn by one
delegate in the colours of one palette, `DeskPalette`. The panel above the
composer fits its height to its rows, unfolds when it appears, and eases its
height, its highlight and its scrolling. A command row shows its group's
line icon, the name with the typed letters in the warm colour, its arguments
and its help. On the right, the row shows the command's effect from the
current state, as a discrete-event transition. A setting shows its current
value, such as `/govor` šuti, `/ples` kolo, or samo kolo while an act is
held. A command that changes state shows the resulting transition: `/pauza`
svira → stoji, `/stihovi` zatvoreni → otvoreni, `/dalje` → the next title,
`/natrag` → početak pjesme or → prethodna. A space after a name lists the
command's choices, and the choice that matches the current state is marked
with a self-loop, sada ↺. A command that cannot take effect in the current
state is dimmed and shows the missing resource, such as ⊗ Spotify or
⊗ pjesma koja svira, as the console does. The desk asks about each choice row
separately, so only the choices that need the missing resource are marked:
while the scene is quiet, the photograph's rule lacks its condition `awake`,
and `/slika` iduća and prethodna show ⊗ živa scena, while uključi, isključi
and stanje stay unmarked because they only ask the service. The row completed
by Tab, the first one or the one picked with the arrow keys, shows the key.

A click on a command row puts its text into the box. A double click also runs
the row when the row gives a complete command, ready to run: a command that
takes no argument, a final choice (a value of `/postavi`, whereas a key of
`/postavi` leads on to its values), or a command typed with its argument. The
row that runs is the row of the first press. The first click lists the rows
again and the popup shrinks or grows with them, so the second press may be on
another row or outside the popup; from the first press until the double
click, the stage therefore takes a second press within Qt's double-click
interval and distance, and the double click after it, wherever the pointer
is. The stage's status lists the complete rows in `commands.whole`, and gives
in `commands.pressed` the row to be run by a double click now.

When the selection or the pointer rests on a row for 650 ms, the row opens and
shows its text in full, wrapped by `text_fit::fit` over as many lines as it
needs: a command row shows its whole help, a choice row shows the help of its
command below the choice, and a song row shows its whole title and artist (two
lines each) and how a description matched it. An open row stays open until the
selection or the pointer has rested on another row. Then the two rows change
in one motion: the old row closes while the new one opens at the fade's pace
(`scene::Fade`), their texts crossfade inside the rows' heights, and the panel
follows the rows in the same frame. The row under the pointer or the selection
keeps its place while the rows above it change. The desk identifies an open
row by its contents, not by its place, so the row stays open when typing
replaces the list around it, and a list of one row keeps its row open. Only a
moving pointer counts as pointing: when rows move under a pointer that is
still, the row now under the pointer does not start a rest, and when the
list's own motion moves a row out from under the pointer, the rest does not go
back to the selection. The stage's status reports an open command row in
`commands.expanded`, with `by` (`single`, `selection` or `pointer`), `level`
(how far the row has opened, eased) and `opening` (rows still moving). The
rows do not show tooltips; a row's text is shown in full when the row opens. A
song row shows upravo svira for the song playing and već u redu for a song in
the queue, and how a description matched it.

A command supplies its state through two optional callbacks, `now` and
`blocked`. `blocked` receives the choice, or the text typed after the name,
and an empty argument for the command alone. A command bound to a controller
input gives the arguments whose run does not post to the input
(`DesCommand::blockedHook`), and while the input is blocked, the other
arguments and the command alone are marked. The stage's status lists the
marked rows in `commands.blocked`.

### Declared commands

Commands can also be declared as data. The launcher sets the manifest
variable `commandsFile` to `booth/plugins/magic-commands.json`, and the stage
receives the path in the `commandsFile` field of its run request. The stage
watches the file and its directory, and replaces the declared commands
whenever the file is saved. A run request's `commands` array declares the DJ
agent's commands in the same format; each request replaces the previous set.

```json
{"commands": [
  {"name": "rođendan", "aliases": ["rodendan"], "group": "Show", "usage": "<ime>",
   "help": "Rođendanska čestitka", "steps": [
     {"run": "/odbrojavanje 3 SRETAN ROĐENDAN!"},
     {"run": "/robot EagleRed Sretan rođendan, {args}!", "delay": 3.2},
     {"speak": "Sretan rođendan, {args}!", "delay": 3.5}]}
]}
```

A declared command has a name and steps, and it may have aliases, a group, a
usage line, a help line and choices for its first argument. A step has
exactly one of `run` (another command line), `admin` (`cue`, `speak`, `scene`
or `book`, with a `body`), `caption` (with optional `seconds`) or `speak`,
and an optional `delay` from 0 to 600 seconds after the command starts.
`{args}` and `{sender}` are replaced in every string. A name has no spaces or
slashes, and a command has 1 to 24 steps; the stage reports problems in
`magicCommands.error` and on the desk. Each step announces itself in the
console when it starts, a command run by a step is nested under the step,
and a failed step is reported there without stopping the others. The
declared command's run answers once its last step has answered, and it
reports success when every step succeeded. Stage status lists every live
command with its names, group and owner in `magicCommands`; the desk reports
`commands` with the current suggestions, the run count and the last command.

### Console

The desk's transcript is also the commands' console: one timeline of guest and
DJ messages, command runs and notes, in chronological order. The registry
tells one console about every run, whoever starts it: the Magic box, the
countdown, a declared command's steps or the DJ agent through the stage's run
request. A run shows its line (a click on the line puts it back in the Magic
box), its number, time and sender, its output lines (`→` progress, `⚠`
warning, `✗` error, `⊗` a missing resource, and plain information) and its
outcome with the time it took. A run keeps its last 80 output lines
(`consoleOutputLimit`); when it wrote more, its first row says how many
earlier lines were left out, and the stage's status reports that count as the
run's `omitted`. A run started by another run is indented under it. A run
still working shows how long it has been working, and after a minute it also
says that it has not answered yet. In the console, every `/name` of a live
command is a link that puts the command into the Magic box.

A command started from the Magic box clears the box at once, unless it fails
before answering; a command that keeps working continues as a console job,
and the box takes the next command meanwhile. The console shows every
outcome, and the notice bubble repeats only failures, or every outcome while
the console rows are hidden. A run nested deeper than six levels fails
without running, so a declared command that runs itself stops. When a
module adds or removes commands, a note marks the change with ⊕ or ⊖ and
counts the live commands, for example `⊕ ples: /konfeti, /ples (31 naredbi)`.
A run that lacked a resource shows the resource with `⊗`: Spotify for the
playback commands, speech for `/posveta` and `/reci`, a playing song for
`/motiv`. ⊕ and ⊗ are the OR and AND of the matrix-based discrete-event
control in Bogdan, Lewis, Kovačić and Mireles, *Manufacturing Systems Control
Design* (Springer, 2006).

**Up** in an empty Magic box recalls the commands typed there, newest first,
and **Down** goes back toward the draft; the history keeps 200 lines across
restarts. The console's own commands:

| Command | Effect |
| --- | --- |
| `/pomoć [naredba]` | lists every command in the console once, grouped, with its usage, its help and the other words that run it on the same row; given a command, it shows everything about that command (names, usage, choices, group and module), and it completes the command's name |
| `/postavi [ključ=vrijednost]` | lists the modules' settings with their values and choices, or sets one |
| `/povijest [broj]` | lists the last commands typed, 15 by default or the given number |
| `/ponovi [#posao]` | runs the last command again, or the run with the given number, nested under the `/ponovi` run |
| `/prikaz sve\|razgovor\|konzola` | shows everything, only the conversation or only the console; for a partial view, the line above the transcript says which view is shown and counts the hidden messages |
| `/moduli` | lists each module with its commands and the words that run them |
| `/ispiši <tekst>` | prints text in the console, for declared commands |
| `/očisti` | removes the finished runs and the notes from the console; runs still working and the conversation stay |
| `/kopiraj` | copies the shown transcript as text |

The console outlives a reload of the stage module: the window keeps its runs,
notes and view, and runs whose callbacks belonged to the old module show as
interrupted. A run request with `runCommand` runs a command line as the DJ
agent (`sender` gives the sender's name, `agent` by default) and returns the
run's console number as `commandJob`. The desk reports `console` with the
view, the last 40 runs with their output, the notes, the count of hidden
messages and the last 20 lines of the history.

```sh
python3 -m unittest discover -s booth/tests -p test_stage.py -k magic_box -v
python3 -m unittest discover -s booth/tests -p test_stage.py -k console_multiplexes -v
python3 -m unittest discover -s booth/tests -p test_dance.py -k magic_box -v
```

In test_stage.py, `-k magic_box` selects two tests. The first checks the
listing, filtering, diacritics, Tab completion, every service action with its
token and operator label, rejected arguments that do not send a request, robot
messages, the countdown, `//` messages, a declared file that is edited while
the stage runs, invalid declarations and the agent's commands. The second
checks that a row opens once under a pointer that is still, although opening
it moves the rows under the pointer. The console case checks the order of runs
and messages in one transcript, nested step output, the depth limit,
`/ponovi`, the history keys, the views, `/očisti`, an agent run, the notes for
commands that come and go, and that the console survives a reload of the
stage. The test in test_dance.py switches, holds and resumes acts, fires
confetti directly and from a countdown, and releases and reloads the dance to
show its commands leaving and returning.

## Source context

The fleet's colours, the rotors' motion, the wheel distance, the cargo's swing
and the separation of motion from dialogue come from the Spomenar viewer's
`views/pdf-viewer/src/common/prefetch-robots.ts`. EagleRed, VIV, Navines and
MORUS keep their distinct silhouettes. MORUS has no mark and appears only in
deliveries, and in a delivery its rotors span about three times as wide as
EagleRed's (`fleetRobots` in `booth/stage/stage.cpp`).

The caption timing follows `snippets/soliloquy_intermission.cpp` and the
original Claude dialogue in session `7041d14e-f0f1-4ff8-8ea6-47f6e1c84d75`,
together with its dramaturg review `agent-a39663083c88bd523`. The captions
follow the direction given there: sustained comic acts, readable payoff
lines, changing motion and smooth handovers.

## Karaoke

**Ctrl+L** opens the fixed lyrics region for the song playing. Unless an
authored sheet matches the song, the stage reads
`GET /api/admin/lyrics?requestId=...&expectedCurrentUid=...&expectedUri=...&expectedDeviceId=...`
in the background as soon as the song is confirmed, whether the region is
open or not, so opening the region shows the lines at once. The request has
exactly these four query fields. The service answers with lyrics only when
the song's URI, its occurrence UID and the active device all match the
expected values; a repeat of the same recording is a new occurrence, and so a
new target. The request is sent with the local private token and
`X-DJ-Operator:qtra-native`, and it does not change playback, the queue,
speech or the authored karaoke state.

The response gives `availability:ready|unavailable|instrumental`,
`timing:line|none`, the provider's attribution, and `{text,startMs}` lines.
With line timing, the stage highlights the whole current line and shows the
next line of the source. It keeps the line starts as supplied and does not
invent word, syllable or end timestamps. Untimed lyrics are shown as given,
as scrollable text in the same panel. The provider's attribution stays
visible, and the stage labels a song instrumental only when the source says
so explicitly. The unavailable and error states use the same fixed area; a
wait (lines not read yet, or a held clock) shows there only once it has
lasted (`scene::Fade::Wait`). Lines read for the current target stay on
screen, with their clock held, while Spotify's connection or the state file
is briefly unavailable.

A change of the service, the state file or the current UID, URI or device,
an authored sheet taking over, and a release of the stage each start a new
request generation. The stage uses a late reply only when the reply belongs
to the current generation and echoes the request's id and the exact target.
A state read that changes only the clock does not start another read. After
an unsuccessful lookup, the stage does not ask again until the target changes
or the region is opened again, and the failure does not make it retry
playback or any other control. The stage reads at most 2 MiB of JSON, and
the service serves at most 1,000 lines and 100,000 characters of text
(`booth/service/lyrics.py`). The stage's `sourceLyrics` status reports the
availability, the target, the timing, the provider, the clock and the scroll
state of untimed text, and it leaves out the admin token.

`state.karaoke` holds an authored cue sheet for rehearsals, independent of
the lyrics read from the provider. It is either `null` or an
enabled cue sheet with `title`, `source`, `trackUid`, `trackUri`, `status`,
`positionMs`, `sampledAt`, `durationMs`, `offsetMs`, `clockState`,
`clockValidUntil` and `lines`. Each line has `text`, `startMs`, `endMs` and
its `syllables` in order, each syllable with the same timing fields and its
fragment of the text. The stage keeps the spaces in those fragments. A valid
authored sheet takes precedence over the lyrics read in the background.

For an authored Spotify sheet, a nonempty `trackUid` must exactly match the
current occurrence. The UID decides the match even when Spotify relinks the
URI. The stage does not show the text of a sheet that waits to be bound to
its first occurrence, of a sheet for another occurrence, or of a sheet marked
unmatched or disconnected. A manual sheet uses its own title (by default
Ručna proba) and its own clock, independently of Spotify, and the
card's state place shows Proba stihova for it unless the place shows a wait,
a pause, a count-in, the outro or the end. Manual sheets are meant for
rehearsing with supplied text.

The run request field `lyricsMode:true|false` opens or closes the lyrics view,
as the lyrics action (Ctrl+L) does. Stage status reports whether the view is
open (`karaoke.mode`, `panelVisible`), whether material matches the song
(`available`, `manual`) and why it does not (`reason`); `active` is true when
the view is open and its lyrics are available. Opening and closing
the view keep the editor, the focus, the window state and the rest of the
stage's layout as they were.

The stage adds elapsed time only while a trusted clock is running. For the
provider's lyrics, it picks the current line by the same track clock as the
progress display: on invalid data the clock keeps its last accepted position,
and it advances at most ten seconds past the last observation
(`TrackClock::holdsMs`). A pause and buffering hold the clock. The stage does
not invent timing for untimed text.

For authored Spotify cues, the service sets `clockValidUntil` to the time of
the observation plus 10,000ms; the stage's interpolation stops exactly at
that deadline, and the status becomes `held`. `clockState` must be
`running`, and `nowPlaying.clockValid:false`, a pause or buffering also hold
the clock. A stale sample stays at the position reached at the deadline:
it neither advances further nor goes back to its anchor. Manual cues advance
by their own clock, without the deadline of a Spotify observation. The stage
adds the elapsed time to the signed `positionMs` anchor first and clamps the
sum to the song's duration afterwards, so a negative anchor does not make
delayed lyrics jump early. The service has already applied `offsetMs`. Paused
and waiting clocks hold still, and a seek selects the corresponding line at
once.

The renderer of authored syllables changes the colour of the current
syllable while a musical note moves across it and bounces. The text keeps its
layout while syllables are highlighted; in a gap between lines, the note
waits and a count-in for the next cue shows. Long lines wrap to fit their
area. The lyrics panel lies between the header and the subtitle band, and
the guest desk and the photograph keep their bounds.

Each private-display fixture runs its own HTTP server, Xvfb and qtra process,
and uses text written for the tests. The tests cover the match of the lyrics
to the song and races between request generations, repeated songs, a change
of service, closing, reopening and releasing, malformed and oversized
replies, untimed text shown as given and scrollable, the provider's
attribution, held clocks, a manual sheet taking precedence, and an editor
and a focus that stay as they were. They use neither a live provider nor a
live player. The authored fixture “Roboti pjevaju.” covers a pause, a
negative anchor, a gap, a seek, the syllable note and the exact deadline.

`PARTY_SOURCE_LYRICS_CAPTURE=/tmp/source-lyrics.png` writes
`native-source-lyrics-line.png` and `native-source-lyrics-static.png` from the
same private source fixture, in the directory of the given path.
`PARTY_KARAOKE_CAPTURE=/absolute/path.png` saves the authored frame at that
path. `PARTY_LYRICS_CAPTURE=/absolute/path.png` saves the unavailable view of
the Ctrl+L fixture as `native307-lyrics-unavailable.png`, in the directory of
the given path.
