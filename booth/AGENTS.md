# Working on the booth

The DJ booth (the party, LARICS / LYRICS) is an application of qtra, and this
folder holds all of it: the request service and its guest page in
`booth/service/`, the stage and dance modules and their manifest `modules.json`
in `booth/stage/`, their tests in `booth/tests/`, their docs in `booth/docs/`,
and the DJ's desk, playbook and material at the top. The stage shares the scene
compositor with the cube demo (`include/demo/scene.h`, which includes
`text_fit.h` and `registries.h`). These rules apply to every booth file
and to those shared headers, on top of the repository's `AGENTS.md`.

## Deploying

- The stage runs in a qtra host, so the repository's rule holds: deploy into
  the running host, not by restarting it. `booth/service/launch.py start`
  hands the booth's manifest to `tools/agentctl.py up`, which replaces changed
  modules in the running host and starts a host only when none runs, to
  recover a crashed one. A single module goes in with `agentctl reload`; each
  stage module hands its state over through the host's stash.
- A change to the party service goes in while it runs too; restarting it to
  deploy is the exception, and it takes a reason good enough to state in the
  report. It reads its guest page files from the checkout on every request, so
  a page change goes live when it lands. A change to its Python code goes live
  with `booth/service/launch.py reload`: the running process executes the new
  code on the same PID and listening socket and carries its in-memory state
  over (`Party.HANDOVER_REBUILT` in `server.py` lists what each generation
  builds for itself instead). State a new attribute must not carry goes in that
  list; a test fails when the state holds a value the handover cannot carry.
  The mechanism is qtra's `tools/pyhandover.py`; `server.py` holds only the
  service's policy. The same command reloads the window switcher
  (`window_toggle.py`) on the same mechanism.

## Shared rules the party already has

Add a new case to the shared rule instead of fixing one box, one robot or one
act:

- every text box is fitted by `text_fit::fit` (`include/demo/text_fit.h`);
- a name tag is placed against the outline its robot drew in the same frame
  (`scene::placeTag`);
- an act publishes its text areas with its marks, from the same boxes it draws
  them with, and visiting performers keep clear of them.
- whatever comes onto the party screen or leaves it does so by
  `scene::Fade` (`include/demo/scene.h`): a scene actor through a
  fade group (`Frame::group`), anything the stage paints or shows over the
  scene through `Fade::Level`; nothing states a fade's own duration. An
  element that goes to another place goes there in one continuous move that
  dims on its way (`Fade::pass`), so the eye can follow it. While an element
  moves, the stage draws it from an image rendered once for the move, over
  its own region; the cached layer is drawn again only when a move starts or
  ends. A moving element joins the stage's one list of them (`movers`), which
  the layer, the tick and the frame all go through. Whatever changes on the screen from frame to frame steps on the
  scene's frame clock (`scene::Scene::onFrame`), so its repaint joins the
  cube's frame; a timer or a signal of its own makes the window composite
  twice per frame. Qt's animations step on the same clock through the
  scene's animation driver, and `sceneDepth.window.passesWithoutCubeFrame`
  counts every pass that still bypasses it. A scene provider (`addOwner`,
  `addGeometryOwner`) runs inside the cube's paint and only draws and
  records: a widget shown, hidden, moved, resized, restyled or raised there
  is repainted in a pass of its own, so a module changes its widgets in its
  frame step, and `sceneDepth.providerWidgetChanges` counts each change a
  provider makes, by owner and by change;
- every change over time takes its curve from `scene::Ease`
  (`include/demo/scene.h`), painted or animated by Qt; a new kind of
  change gets its entry there. A performer or a prop moving out of the way
  follows `scene::motion` in the same header, the third part of that policy
  beside `Ease` and `Fade`.
- a wait the screen passes through (a command being confirmed, content
  being read, a fresh state awaited) goes through `scene::Fade::Wait`: it
  shows nothing until it has lasted, so a short one never flashes text or
  greys a control. Its words are an entry of `WaitWords` (`stage.cpp`),
  shown in a label through `ShownWait` and `presentWait`, and a desk notice
  that announces a wait goes through `waitNotice`, not `setNotice`. Content a screen will show is read before anyone asks
  for it wherever it can be: the service names the songs ahead (its state's
  `ahead`), the stage reads their covers and the service their lyrics; a
  read that starts only when its content is due is a defect.

## Module code

- **Teardown:** `cutConnectionsInto` (`booth/stage/stage.cpp`) cuts every
  connection into an object and leaves other objects' connections to its
  signals; call it first in the destructor of any party object whose
  children's signals reach its members.
- **Shared registries:** the scene, command and formation registries are named
  children of the host cube, one object per identity of their code
  (`include/demo/registries.h`, `include/agent/shared_object.h`). Change
  them as freely as any other code: agentctl's reload and up bring every module
  that joins a changed registry in together.
- **Widget looks:** the stage, the desk and the dance write a widget's style
  sheet, text, plain text, HTML and tooltip only through `showLook`, and raise
  a widget only through `raiseInOrder` (`booth/stage/widget_looks.h`). Each
  changes something only when it differs from what the widget holds (the
  HTML from what `showLook` last wrote there, kept beside the widget): Qt
  restyles a widget on every `setStyleSheet` call, an equal sheet included,
  and its repaint and the layouts that run again after it repaint the window
  outside the frame clock; `QWidget::raise` moves a widget past any later
  child of its parent, and each move repaints what lies under it
  (`booth/tests/test_widget_looks.py`). What a network reply or a timer
  brings is stored and shown by the next frame step, as the DJ's presence and
  the chat's failure from the chat's reply, and the playback controls after a
  state read, are. An editable text field is made through `FrameCarets::add`
  (same header), whose owner steps it in its frame step, so the caret's blink
  repaints inside the cube's frame instead of on Qt's own timer.
- **Network replies:** the stage and the desk read a reply only through
  `replyBody` or `readBounded`, which read nothing from a closed (aborted)
  reply, and let a reply go only through `dropReply`, which cuts its
  handlers before aborting it (`booth/tests/test_reply_reads.py`).
- **Shared headers:** each header in `booth/stage` and `include/demo` includes
  the Qt headers for the types it uses, so it compiles as the first include of
  any module. `booth/tests/test_headers.py` compiles each one alone.

## Tests

- For screenshots of the booth as guests see it, run its manifest on a private
  display with the audio visual drawing from the private PulseAudio fixture
  (`tests/capture_booth.py`). An isolated widget or module capture is useful
  for debugging but does not show the complete booth.
- The stage fixture fills freed memory with a pattern by default, through
  `child_environment` in `tools/private_display.py` (`poison_freed=True` in
  `booth/tests/test_stage.py`).
- While developing or testing, never send real playback or queue commands to
  Spotify; the user tests those. Running the party as its DJ follows
  `booth/PLAYBOOK.md`.

## Stage, desk and guest page style

Elegant and playful, rich in meaning rather than decorative: no pills, no
eyebrow labels, no "·" separators, no italics, little emoji. A standalone name
tag under a scene actor is not a pill.
