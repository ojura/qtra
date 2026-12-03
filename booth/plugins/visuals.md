# Starting material for native visuals

These modules are starting material for another DJ, another renderer or a new
act. Keep, replace or extend the parts that fit the room. The rules that pick a
prop from a song's title, and the party props themselves, are defaults: they do
not prescribe a music catalogue, and a show does not have to use robots,
photographs or cocktail glasses.

## Existing pieces

| Piece | Responsibility | Interface for reuse |
|---|---|---|
| `booth/stage/dance.cpp` | The disco, streamers, conga, stadium wave, circular kolo and blue tram acts, the board of the stage's [discrete-event controller](../docs/controller.md#the-board), and large figures and props | GUI module requests, the state file and `audio.beat` events |
| `booth/stage/stage.cpp` | Track display, captions, robot fleet, optional photos, karaoke and guest desk | The state file's fields and the object names of its controls |
| `snippets/audio_pulse.cpp` | Audio analysis and the ring, city and waterfall renderer | Its running `audio.beat` event stream |
| `booth/stage/song_orbits.cpp` | The queue as planets orbiting the playing song, and requests on their way as comets ([Song orbits](../docs/stage.md#song-orbits)) | The state file's `nowPlaying`, `queue` and `scene.effect` (`/efekt orbite`) |
| `booth/plugins/scene-effects.json` | The scene's effects: each effect's bit in `scene.effect`, its `/efekt` word and its menu action | Read by the service and embedded in the stage modules (`booth/stage/scene_effects.h`) |
| `booth/stage/modules.json` | The party's modules, their configuration and their requests for the first load, brought up by `agentctl up` | Each module's handover and installed entries in the host's stash |
| `booth/tests/test_dance.py` | Private renderer fixture and synthetic beat source | Entry point for silent previews and regression tests |

The dance layer is transparent to mouse events and confined to the free main
pane. It submits its actors to the shared scene, and the scene orders them by
depth together with the fleet's robots. It also offers each act's marks to the
visiting fleet (see [Fleet marks](../docs/stage.md#fleet-marks)). The layer
holds one asynchronous subscription on a local socket, its poll timer and its
widget. It reads the beat strength, count and BPM from the `audio.beat` events
and does not open an audio device. Releasing this layer leaves the other
modules running.

## Choose artwork for a real song

Read `/api/state` and use the UID in `nowPlaying.uid`, or the UID of a known
queued occurrence when you prepare a song ahead. A Spotify URI identifies a
recording, and the occurrence UID tells repeated plays of that recording
apart.

The authenticated scene operation accepts this optional field:

```json
{"songVisual":{"trackUid":"q123","theme":"compass"}}
```

The service's existing command-line tool sends it; run these commands from the
repository root:

```sh
python3 booth/service/djctl.py state
python3 booth/service/djctl.py scene --json '{"songVisual":{"trackUid":"q123","theme":"compass"}}'
python3 booth/service/djctl.py scene --json '{"songVisual":null}'
```

Replace `q123` with the UID of the observed occurrence, and give `--url` and
`--data` for the chosen session. The last command clears the cue. Clearing the
cue restores the automatic selection; it does not advance the song or the act.

`booth/plugins/song-themes.json` lists the props, the Croatian name of each for
`/motiv` and a description of its look.

A cue applies only while its occurrence is the current one. When the UID does
not match, when the cue is absent, or when its theme is not supported, the
automatic selection chooses the prop. The automatic selection picks a prop from
words in the title for drinking, cocktails, a place, flowers and ashes, and the
other songs take the musical props and colors in turn. Queue edits and updates
of the playback clock do not change the identity of the current song.

The dance's status reports `theme`, `automaticTheme`, `themeSource`
(`automatic` or `cue`), `songKey` and `songRevision`. Changing the cue during
the same song changes neither `songRevision` nor the act interval; the act
interval runs independently of the song. The dance keeps the last accepted
themes while the state file is unreadable and across a module reload. When a
valid state has no current track, the dance uses the remembered automatic
theme, and the cue applies again only when its occurrence becomes current
again.

## Build and preview silently

For previews of the screen as guests see it, bring up the booth's manifest on
a private Xvfb display. The renderer is the real waterfall, and its PulseAudio
input is synthetic. The stage reads from a local HTTP fixture. The capture
waits for audio samples and drawn frames, and it checks that the renderer has
hidden the demo cube. It grabs the displayed pixels, the guest panel included,
and does not ask Qt to repaint a widget.

From the repository root, with the configured booth modules built, run:

```sh
python3 booth/tests/capture_booth.py --acts /tmp/dance-preview
python3 booth/tests/capture_booth.py /tmp/board-preview
```

Use a new output directory for each run. The first command writes an image of
each act at display size, and images of the bottles and dandelion themes. The
second command writes a full frame for each flow on the controller's board,
enlarged by its lens, and `lenses.png`, a montage of the lens regions. The
script needs Pillow with XCB support. `RUNTIME_AGENT_TEST_BUILD_DIR` selects
another build tree. For isolated tests of the protocol and the layout, see the
[party-stage guide](../docs/stage.md).

## Reuse and extend

Start with a runtime cue for an existing prop. To add a new silhouette, add it
to `booth/plugins/song-themes.json` with its Croatian name, whether it is held
or worn, and the title words that select it; the service, `/motiv` and the
dance all read that file. Draw a held prop in `drawHeld` in
`booth/stage/dance.cpp`, upward from its grip at (0, 0); the robot that carries
the prop places the grip according to the measured bounds of the prop's
drawing. A worn prop is drawn from the carrier's head box, as
`headphonesAround` does. Rebuild the stage and dance modules and inspect the
prop in a private render; the dance test draws every prop in the file on every
carrier.

To add an act, keep the event connection and the release path working. Write a
function that submits the act's actors to the scene frame, as `submitKolo` and
`submitTram` do, and call it from `submit()`; `cast()` places the act's
performers, and `actRegions()` returns the regions of its set that are kept
clear. Add the act with its Croatian name to the dance's act table,
`danceActTable()` in `booth/stage/dance.cpp`. The rotation, the act's job and
rules in the [discrete-event controller](../docs/controller.md), its choice in
`/ples` and its own command such as `/kolo` are all built from that table, and
the controller's board places the new job according to the model. The rotation
follows the table's order, disco → streamers → conga → stadium → kolo → tram →
matrix, and the status reports that order as `availableActs`. With
`act:"auto"`, the dance moves to the next act every 60 seconds, independently
of updates to the state file and of the background scene anchor. A request
with an explicit `act` holds that act; `{"act":"auto","startAct":"kolo"}`
starts the automatic rotation at the kolo. `formSeconds` changes the interval
between acts, in whole seconds from 1 to 600. The current act, the interval and
the time of the next change survive a reload. The status reports
`availableActs`, `formation`, `formIntervalMs` and `nextActAt`. The props of
each song change independently of that schedule.

The kolo makes a closed circle from eight stepping robots that share hand
positions, and their bodies are sorted by depth. The tram has six passengers, a
moving skyline and a large blue vehicle with a readable destination sign. Its
whole composition differs from the robot formations on the open floor.

At the current 2560×1600 layout, the fixed 600-pixel guest panel leaves about
1954 pixels for the art. Judge a design by the free pane, not by the full
screen width. For a 15-inch laptop, prefer a few large figures, thick outlines
and simple silhouettes. Check hand-held props at 1280×800 too. Keep the
captions and the labels of the current track readable, keep the composer's
fixed bounds, and do not let the layout move while the search results or the
chat update.

The act is drawn for every frame rendered by the cube, about 60 per second,
and it stops when hidden. The drifting confetti has 24 pieces, and a volley of
the confetti cannons has 120. Remove tiny details before adding effects that
take long to draw. Use smooth movement and soft fades, and keep full-screen
flashes and blur out of these modules. The status fields `frames`, `beats`,
`audioConnected`, `stateError` and `drawMs` show the real progress and the
drawing time. A status call with an empty request does not request a repaint.

## Replace only this layer during an agreed live change

1. Read the session's `qtra-host.json` and verify the recorded socket with
   `AgentClient.hello`. Read the dance's status, the composer draft from
   `party_stage` with `getComposerDraft:true`, the guest's name and the focus,
   and the window state.
2. Build the module and inspect it on a private display. Then reload the dance
   in the session's host:

   ```sh
   python3 tools/agentctl.py --socket "$DJ_SOCKET" --compact reload \
     build/release/agent_snippet_party_dance.so
   ```

   `DJ_SOCKET` is the value of `socket` in `qtra-host.json`. The reload
   replaces the installed generation reported by the host and runs the new
   generation under the executor declared in its descriptor. The dance comes
   up with the state handed over by its predecessor, so the reload needs no
   request.
3. Require `installed:true` and an `executor.source` of `describe`. Verify that
   the current act, the song cue in effect, the draft, the selection, the name,
   the panel geometry, the focus and the visibility are kept.
4. When the stage is already visible, read the real progress of the frame and
   beat counters. If the guest has switched to another window, leave the
   guest's choice of foreground window as it is. This handover does not need a
   playback command or a live screenshot.
5. Record the change's commit and its deployment. Remove the private previews
   and other files proven to be temporary. Keep the build outputs in use and the
   copies of the loaded modules: the host keeps loaded modules until it exits.

For a new session or a deliberate start of the whole stage, use the launcher as
[Start the party](../README.md#start-the-party) describes. Extend the photo,
caption, karaoke, audio and guest-control interfaces each on its own, and do
not couple them to this act.
