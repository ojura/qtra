# Working on the booth

The DJ booth (the party, LARICS / LYRICS) is an application of qtra, and this
folder holds all of it: the request service and its guest page in
`booth/service/`, the stage and dance modules and their manifest `modules.json`
in `booth/stage/`, their tests in `booth/tests/`, their docs in `booth/docs/`,
and the DJ's desk, playbook and material at the top level of `booth/`. The
stage shares the scene compositor with the cube demo: `include/demo/scene.h`
and the two headers it includes, `text_fit.h` and `registries.h`. These rules
apply to every booth file and to those shared headers, in addition to the
rules in the repository's `AGENTS.md`.

## Deploying

- The stage runs in a qtra host, so the repository's rule applies: deploy a
  change into the running host, and do not restart the host to deploy it.
  `booth/service/launch.py start` passes the booth's manifest to
  `tools/agentctl.py up`. `agentctl up` replaces the changed modules in the
  running host, and it starts a host only when the party's host is not
  running, to recover a crashed one. When the changed set includes the stage
  or the audio module and the change goes beyond their draw routines,
  `agentctl up` keeps the running modules until it is told to release them
  first: run `launch.py start --release-first` (`booth/docs/stage.md`,
  "Replacing modules in a running host"). A single module is replaced with
  `agentctl reload`; each stage module hands its state to its next generation
  through the host's stash.
- A change to the party service is also deployed while the service runs.
  Restarting the service to deploy is the exception, and it takes a reason
  good enough to state in the report. The service reads its guest page files
  from the checkout on every request, so a change to the page takes effect as
  soon as it is merged into the checkout. A change to the service's Python
  code, or to the scripts it sends to the Spotify page (`spotify_bridge.js`,
  `spotify_lyrics.js`), takes effect through `booth/service/launch.py reload`:
  the running process executes the new code with the same PID and listening
  socket and passes its in-memory state on to the new code. Each generation
  reads the page scripts once, when it imports their modules, so merging a
  change into the checkout does not change the running service, and the page
  always runs the scripts written for the Python code that sends them. `Party.HANDOVER_REBUILT` in
  `server.py` lists the attributes that each generation builds for itself, so
  the handover leaves them out. When a new attribute holds state that must not
  be handed over, add the attribute to that list. The handover passes only
  plain data, and a test in `booth/service/test_reload.py` fails when the
  state contains a value of another kind. The mechanism is qtra's
  `tools/pyhandover.py`, and `server.py` supplies only the service's part of
  it: the service's state, the reasons that make a reload wait, and the steps
  that stop one generation and start the next. The same command also reloads
  the window switcher (`window_toggle.py`) through `tools/pyhandover.py`.

## Shared rules for the party screen

Add a new case to the shared rule instead of fixing a single box, robot or
act:

- every text box is fitted by `text_fit::fit` (`include/demo/text_fit.h`);
- a name tag is placed against the outline drawn by its robot in the same
  frame (`scene::placeTag`);
- an act draws each of its own texts in a box and publishes the same boxes
  with its marks, and visiting performers keep clear of those boxes;
- whatever comes onto the party screen or leaves it does so through
  `scene::Fade` (`include/demo/scene.h`): a scene actor through a fade group
  (`Frame::group`), and anything painted or shown by the stage over the scene
  through `Fade::Level`. Every fade runs at `Fade`'s pace and does not state a
  duration of its own. An element that moves to another place gets there in
  one continuous move that dims along the way (`Fade::pass`), so the eye can
  follow it. While an element moves, the stage draws it over its own region
  from an image rendered once for the move, and the stage draws its cached
  layer again only when a move starts or ends. Each moving element has an
  entry in the stage's single list of moving elements (`movers`), and the
  cached layer, the tick and the frame all work from that list. Everything
  that changes on the screen from frame to frame steps on the scene's frame
  clock (`scene::Scene::onFrame`), so its repaint is part of the cube's frame;
  an element that steps on a timer or a signal of its own makes the window
  composite twice per frame. Qt's animations step on the same clock through
  the scene's animation driver, and `sceneDepth.window.passesWithoutCubeFrame`
  counts every window pass that is made without a cube frame. A scene provider
  (`addOwner`, `addGeometryOwner`) runs inside the cube's paint, and there it
  only draws and records. A widget that is shown, hidden, moved, resized,
  restyled or raised inside the cube's paint is repainted in a pass of its
  own, so a module changes its widgets in its frame step, and
  `sceneDepth.providerWidgetChanges` counts each widget change made by a
  provider, by owner and by kind of change;
- every change over time takes its curve from `scene::Ease`
  (`include/demo/scene.h`), whether a module paints the change or a Qt
  animation runs it, and a new kind of change gets its own entry there. A
  performer or a prop that moves out of the way follows `scene::motion` in the
  same header. The header describes how things change over time in these three
  parts: `Ease`, `Fade` and `motion`;
- every wait on the screen (a command being confirmed, content being read, a
  fresh state awaited) goes through `scene::Fade::Wait`. A wait is not shown
  until it has lasted longer than `Fade::waitSeconds`, so a shorter wait does
  not flash text or grey out a control. The words of a wait are an entry of
  `WaitWords` (`stage.cpp`), and a label shows them through `ShownWait` and
  `presentWait`; a desk notice that announces a wait goes through
  `waitNotice`, not `setNotice`. Content to be shown on a screen is read before
  anyone asks for it, wherever possible: the service publishes the songs ahead
  (`ahead` in its state), the stage reads their covers, and the service reads
  their lyrics. A read that starts only when its content is due is a defect.

## Module code

- **Teardown:** `cutConnectionsInto` (`booth/stage/stage.cpp`) disconnects
  every connection from the object or one of its descendants to the object,
  and it keeps the connections from the object's signals to other objects.
  Call it first in the destructor of any party object whose children's signals
  reach its members.
- **Shared registries:** the scene, command and formation registries are
  children of the host cube, and the modules find each of them by its object
  name. There is one object for each identity of a registry's code
  (`include/demo/registries.h`, `include/agent/shared_object.h`). Change them as freely as any other code:
  `agentctl reload` and `agentctl up` reload together every module that joins
  a changed registry.
- **Widget looks:** the stage, the desk and the dance write a widget's style
  sheet, text, plain text, HTML and tooltip only through `showLook`, and they
  raise a widget only through `raiseInOrder` (`booth/stage/widget_looks.h`).
  Both change a widget only when the result differs from the widget's current
  state. `showLook` writes a value only when it differs from the widget's
  current value; for HTML, it compares with a copy of the last HTML written by
  `showLook`, kept in a property of the widget. `raiseInOrder` restacks
  widgets only when they are out of the wanted order. Qt restyles a widget on
  every `setStyleSheet` call, also when the sheet is unchanged, and the
  restyle's repaint and the layouts that run again after it repaint the window
  outside the frame clock. `QWidget::raise` moves a widget whenever any child
  of its parent comes after it, and each move repaints the area under the
  widget (`booth/tests/test_widget_looks.py`). A change brought by a network reply or
  a timer is stored and shown by the next frame step. The DJ's presence and
  the error of a failed chat request, both taken from the chat's reply, and
  the playback controls after a state read are shown this way. Every editable
  text field is created through `FrameCarets::add` (same header), and the
  `FrameCarets` object's owner calls `FrameCarets::step()` in its own frame
  step, so the caret's blink is repainted inside the cube's frame and not on
  Qt's own timer.
- **Network replies:** the stage, the desk and the song orbits read a reply
  only through `replyBody` or `readBounded` (the orbits through the cover
  reader in `booth/stage/covers.h`). `replyBody` returns empty data for a closed
  (aborted) reply, and `readBounded` reads through `replyBody`. They let a
  reply go only through `dropReply`, and `dropReply` disconnects the reply's
  handlers before it aborts the reply (`booth/tests/test_reply_reads.py`).
- **Shared headers:** each header in `booth/stage` and `include/demo` includes
  the Qt headers for the types it uses, so it compiles as the first include of
  any module. `booth/tests/test_headers.py` compiles each header on its own.

## Tests

- For screenshots of the booth as guests see it, run its manifest on a private
  display, with the audio visualizer reading the private PulseAudio fixture
  (`booth/tests/capture_booth.py`). A capture of an isolated widget or module
  is useful for debugging but does not show the complete booth.
- The stage fixture fills freed memory with a pattern by default, through
  `child_environment` in `tools/private_display.py` (`poison_freed=True` in
  `booth/tests/test_stage.py`).
- A test host draws in software at a low CPU priority, so a busy machine
  slows it down. A test waits for the host's own progress, for at most
  `STALL_SECONDS` (`booth/tests/test_stage.py`): `eventually` for a
  condition, `rise` for a counter such as frames drawn, and
  `keep_spotify_observed` for a Spotify observation that must stay fresh
  across slow steps. A test does not sleep for a fixed time and then expect
  a fixed amount of work done.
- While developing or testing, never send real playback or queue commands to
  Spotify; the user tests those. When you run the party as its DJ, follow
  `booth/PLAYBOOK.md`.

## Stage, desk and guest page style

Make the stage, the desk and the guest page elegant, playful and rich in
meaning, without decoration: do not use pills, eyebrow labels, "·" separators
or italics, and use emoji sparingly. A standalone name tag under a scene actor
is not a pill.
