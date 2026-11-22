# Native visual seed

These modules are starting material for another DJ, another renderer or a new
act. Keep, replace or extend the parts that fit the room. The existing title
heuristics and party props are defaults; they do not prescribe a music catalogue
or require every show to use robots, photographs or cocktail glasses.

## Existing pieces

| Piece | Responsibility | Reuse seam |
|---|---|---|
| `booth/stage/dance.cpp` | Disco, streamers, conga, stadium wave, circular kolo, blue tram and the board of the stage's [discrete-event controller](../docs/controller.md#the-board); large figures and props | GUI module requests, state file and `audio.beat` events |
| `booth/stage/stage.cpp` | Track display, captions, robot fleet, optional photos, karaoke and guest desk | The state file's fields and named controls |
| `snippets/audio_pulse.cpp` | Audio analysis and ring/city/waterfall renderer | Already-running `audio.beat` event stream |
| `booth/stage/modules.json` | The party's modules, their configuration and their first-load requests, brought up by `agentctl up` | Each module's handover and installed entries in the host's stash |
| `booth/tests/test_dance.py` | Private renderer fixture and synthetic beat source | Silent preview and regression entry point |

The dance layer is mouse-transparent and confined to the free main pane. It
submits its actors to the shared scene, which orders them by depth with the
fleet, and it offers each act's marks to the visiting fleet (see
[Fleet marks](../docs/stage.md#fleet-marks)). It owns one asynchronous
local socket subscription, its poll timer and its widget.
It consumes beat strength/count/BPM; it does not open an audio device. Releasing
this layer leaves the other modules running.

## Choose artwork for a real song

Read `/api/state` and use the actual `nowPlaying.uid`, or a known queued
occurrence's UID when preparing ahead. A Spotify URI identifies a recording;
the occurrence UID distinguishes repeated plays of that recording.

The authenticated scene operation accepts this optional field:

```json
{"songVisual":{"trackUid":"q123","theme":"compass"}}
```

With the service's existing CLI, from the repository root:

```sh
python3 booth/service/djctl.py state
python3 booth/service/djctl.py scene --json '{"songVisual":{"trackUid":"q123","theme":"compass"}}'
python3 booth/service/djctl.py scene --json '{"songVisual":null}'
```

Replace `q123` with the observed occurrence. Supply `--url` and `--data` for the
chosen session. The last command clears the cue. Clearing restores automatic
selection; it does not advance the song or act.

The props, their Croatian names for `/motiv` and what each looks like are listed
in `booth/plugins/song-themes.json`.

A cue applies only to its exact current occurrence. A mismatched UID, an absent
cue or an unsupported theme leaves automatic selection in charge. The existing
automatic seed uses title cues for drinking, cocktails, location, flowers and
ashes; other songs cycle musical props and colors. Queue edits and playback
clock updates do not alter the current song's identity.

Native status exposes `theme`, `automaticTheme`, `themeSource` (`automatic` or
`cue`), `songKey` and `songRevision`. Changing a cue on the same song leaves the
revision and independent form interval alone. The last accepted themes
survive unreadable state and module reload. A valid state with no current track
uses the remembered automatic theme; the cue becomes eligible again only when
its exact occurrence returns.

## Build and preview silently

Use the repository's configured build and host-matched modules. Once the normal
host/stage dependencies are built, only the dance target needs rebuilding:

```sh
cmake --build build/release --target agent_snippet_party_dance --parallel 2
PARTY_DANCE_CAPTURE=/tmp/dj-visual-preview \
  python3 -m unittest discover -s booth/tests -p test_dance.py -v
convert /tmp/dj-visual-preview.disco.png -resize 1280x800 \
  /tmp/dj-visual-preview.disco-small.png
```

The test owns an Xvfb display, qtra host, HTTP fixture, temporary state file and
synthetic beat socket. It never loads the live audio analyzer or contacts a
Spotify account. Its captures are actual private native renders, including the
guest panel. The prefix produces `.disco.png`, `.bottles.png`, `.dandelion.png`,
`.streamers.png`, `.conga.png`, `.stadium.png`, `.kolo.png` and `.tram.png`. Inspect the native render and
the exact smaller resample, then delete the generated preview files.

`RUNTIME_AGENT_TEST_BUILD_DIR` selects another built tree. The required host and
stage setup is described in [the maintained party-stage guide](../docs/stage.md).
Omit `PARTY_DANCE_CAPTURE` when only a state/protocol change needs validation;
the same test command then runs without creating previews.

## Reuse and extend

Start with a runtime cue for an existing prop. For a new silhouette, add it to
`booth/plugins/song-themes.json` with its Croatian name, held or worn, and any
title words that pick it; the service, `/motiv` and the dance all read that
file. Draw a held prop in `drawHeld` in `booth/stage/dance.cpp`, rising from its
grip at (0, 0); its carrier places the grip from the prop's measured drawing. A
worn prop is drawn from the carrier's head box, as `headphonesAround` does.
Rebuild the stage and dance modules, and inspect the prop's private render; the
dance test already draws every prop in the file on every carrier.

For a new act, preserve the event connection and release path. Extend the
bounded drawing function and add the act with its Croatian name to the dance's
act table, `danceActTable()` in `booth/stage/dance.cpp`. The rotation, the act's
job and rules in the [discrete-event controller](../docs/controller.md), its
`/ples` choice and its direct jump such as `/kolo` are built from that table,
and the controller's board places the new job from the model. The cycle follows
the table's order, disco → streamers → conga → stadium → kolo → tram → matrix,
which status reports as `availableActs`. `act:"auto"` advances every
60 seconds, independently of state-file updates and the background scene anchor.
Explicit `act` requests hold a form; `{"act":"auto","startAct":"kolo"}` begins
automatic rotation at the circle. `formSeconds` accepts whole seconds from 1 to
600 for deliberate cadence changes. The form, interval and next-change deadline
survive reload. Status exposes `availableActs`, `formation`, `formIntervalMs` and
`nextActAt`. Per-song props remain independent of that schedule.

Kolo uses shared hand positions, eight stepping robots and depth-sorted bodies
to make a closed circle. The tram uses six passengers, a moving skyline and a
large blue vehicle with a readable destination. Its full composition differs
from the open-floor robot formations.

At the current 2560×1600 layout, the fixed 600-pixel guest panel leaves about
1954 pixels for art. Judge the free pane rather than the full screen width.
For a 15-inch laptop, prefer a few large figures, thick outlines and simple
silhouettes. Check hand-held props at 1280×800 too. Keep captions and current
track labels readable, preserve the composer's fixed bounds, and avoid new
layout movement while search or chat updates.

The act is drawn for every frame the cube renders, about 60 per second, stops
when hidden, and caps confetti at 24 pieces. Prefer reducing tiny details before adding expensive
effects. Use smooth movement and soft fades; keep full-screen flashes and blur
out of this seed. `frames`, `beats`, `audioConnected`, `stateError` and `drawMs`
make real progress and rendering cost observable. Empty status calls do not
request a repaint.

## Replace only this layer during an agreed live change

1. Read the session's `qtra-host.json` and verify the recorded socket with
   `AgentClient.hello`. Read the dance status, `party_stage`'s
   `getComposerDraft:true`, the name/focus and window state.
2. Build and inspect privately. Then reload the dance in the session's host:

   ```sh
   python3 tools/agentctl.py --socket "$DJ_SOCKET" --compact reload \
     build/release/agent_snippet_party_dance.so
   ```

   `DJ_SOCKET` is the `socket` in `qtra-host.json`. The reload replaces the
   generation the host reports as installed, runs the new one under the
   executor it declares, and the dance comes up with the state its predecessor
   handed over, so it needs no request.
3. Require `installed:true` and `executor.source` `describe`. Verify the current
   act, effective song cue, draft/selection/name, panel geometry, focus and
   visibility are retained.
4. Read real frame/beat progress when the stage is already visible. If the guest
   has switched away, leave the foreground choice intact. No playback command or
   live screenshot is needed for this handoff.
5. Record the scoped commit and deployment. Remove private previews and other
   proved temporary files. Keep active build outputs and resident module copies:
   the host retains loaded modules until it exits.

For a new session or a deliberate whole-stage start, use the launcher described
in the maintained guide. Treat the photo, caption, karaoke, audio and guest-control
interfaces as separate extension points rather than coupling them to this act.
