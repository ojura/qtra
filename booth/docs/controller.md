# The party's discrete-event controller

The stage (`booth/stage/stage.cpp`) and the dance (`booth/stage/dance.cpp`)
route the party's shared actions through qtra's [discrete-event
controller](../../docs/discrete-events.md). They declare their jobs, resources,
inputs, outputs and rules with it. When the controller starts a job, the module
that declared the job performs it and reports when it is complete, and the
controller then decides what follows.

This document covers the party's side: which actions go through the controller
and which stay outside it, how the party's model is organised, how a Magic box
command is bound to an input, the quiet scene, the countdown and its confetti,
how the controller's decisions appear on the stage, how to read and change the
party's rules while the stage runs, and the board drawn by the seventh dance
act. [The controller's reference](../../docs/discrete-events.md) documents the
mechanism: the formulation and its sources, the engine and its port, the rule
notation, the overlay, guards, the verbs and the agent's endpoint. The reference
also works through two steps of the equations with the party's captions
([Example: the captions](../../docs/discrete-events.md#example-the-captions)).
[DECISIONS.md](../DECISIONS.md#discrete-event-controller) records why the party
has a controller.

## What goes through the controller

Each of these starts only when one of the controller's rules starts it (`v_s`)
and gives its resources back only through a rule (`r_s`):

- captions on the band at the bottom of the stage: the service's cues and the
  stage's own asides;
- the fleet's deliveries, from `/dostava` and `/posveta`, from `/robot <ime>`,
  and from the playlist: a new song or a new request;
- book photographs, whether the service's rotation or `/slika` chose them;
- the countdown and its finale (the rule that starts the finale also feeds the
  confetti);
- pause, resume, next and previous, from the playback button, the playback
  shortcuts and `/pauza`, `/dalje`, `/natrag`;
- speech: the stage's request to the service to speak a line;
- the dance acts, whether a command or the automatic rotation calls them; one
  act at a time holds the floor;
- the confetti cannons.

The stage reaches Spotify only through the service. A transport job calls the
service's `/api/admin/playback` endpoint for a pause or a resume, and
`/api/admin/skip` for next and previous. The service checks the expected
occurrence and device before it sends Spotify one command ([Spotify
transport](spotify-transport.md)). The job sends its request once and holds the
`spotify` resource until the service has answered and the stage has read the
service's state again.

The `voice` resource is held only for the stage's request to the service: the
`speaking` job is complete when the service answers the request, and the
service's mixer then speaks the words on its own schedule.

### What stays with the service

The service makes these decisions on its own: it puts guests' requests into
Spotify's queue, performs the calls of the DJ agent and the admin page, orders
its caption queue, mixes speech and rotates the photographs. It is a separate
process that has to keep working while the stage is not running, so these
decisions do not wait for the controller. Their results reach the model through
the service's state file. From each state it reads, the stage posts a caption
cue, a new song or request and a photograph as events, sets the in-service flags
of the `voice` and `spotify` resources from whether speech and Spotify are
available, and sets the condition `awake` from the scene mode.

Routing the service's decisions through the controller would make the service a
client of the controller's endpoint ([A client's
jobs](../../docs/discrete-events.md#a-clients-jobs)). The service would declare
each decision as a job with a lease, act when the job's start event arrives and
report the completion, and it would keep its present behaviour for the times
when the stage's host is not running. That would take a client of the agent
socket in the service, a request to the host's GUI thread before every routed
decision, and two paths for each decision, one with the controller and one
without it.

Other actions stay outside the controller for simpler reasons. The guest page
draws the service's `bookMoment` itself. The lyrics view is a display toggle and
does not take a shared resource. Scene, palette, style, size and effect changes
are admin calls to the service. `/natpis` asks the service for a caption, and the
caption comes back through the state file as a `cue` event. Beats are not
inputs, because the rules do not read them: the dance receives them as
`audio.beat` events. A rule that reads beats would need them declared as an
input.

### Why the controller runs in the qtra host

- Nearly every job and every visual resource is in that process: captions,
  robots, photographs, the countdown and the acts are drawn there.
- The board reads the controller's elements, marking and event log for every
  frame it draws. With the controller in another process, each of those frames
  would need a request to that process.
- The stage and the dance are loaded and reloaded independently, so the
  controller has to outlive every module generation: its port stays while
  module generations are replaced, and a newer engine takes over the installed
  engine's state ([The engine behind a
  port](../../docs/discrete-events.md#the-engine-behind-a-port)).
- The service has to keep taking guests' requests and remain the only path to
  Spotify while the stage is not running, so the service does not depend on a
  controller in the stage. A controller in the service, in turn, would make each
  of the stage's commands wait for a round trip to the service.

## How the party's model is organised

Each module declares its part in `registerDes()`. The elements are declared in
code, because each has code behind it. The rules are one block of text per
module, and an overlay can replace any of them while the stage runs. Each
element has a group and a label, both in Croatian. The group is the name of the
element's subsystem. The label is the word for the element on the console, on
the board and in the controller's lists of the elements missing for an event.

| Group | Elements | Module |
| --- | --- | --- |
| `pozornica` | the condition `awake` (živa scena) | stage |
| `natpisi` | resource `band`; inputs `cue` (queue) and `aside` (now); job `caption`; output `captions` | stage |
| `flota` | resource `centre`; for each robot the resource `robot.<name>`, the input `call.<name>` (queue) and the jobs `arrive.<name>`, `tell.<name>` and `leave.<name>`; inputs `delivery` (queue) and `news` (latest); output `deliveries` | stage |
| `fotografije` | input `photo` (latest); job `showing`; output `photos` | stage |
| `odbrojavanje` | resource `dial`; inputs `countdown`, `zero` and `cut` (queue); jobs `counting` and `finale`; output `countdowns` | stage |
| `reprodukcija` | resource `spotify`; inputs `pause`, `next`, `previous`, `pause.intent` and `resume.intent` (now); conditions `playing`, `paused`, `karaoke.next`, `karaoke.current` and `karaoke.previous`; jobs `pausing`, `resuming`, `skipping` and `returning`; output `transport` | stage |
| `govor` | resource `voice`; input `say` (now); job `speaking`; output `speeches` | stage |
| `ples` | resource `floor` (podij); input `dance` (queue); a job `act.<act>` for each act; output `acts` | dance |
| `konfeti` | resource `cannons`; input `confetti` (queue); job `volley`; output `volleys` | dance |

The fleet's rules are families over the set `R` of the robots' names
(`called.{R}`, `carry.{R}`, `brings.{R}`, `tells.{R}`, `leaves.{R}`,
`home.{R}`). The dance's act rules are families over the set `A` of its acts
(`{A}.on`, `{A}.off`), and the dance builds `A` from its act table,
`danceActTable()`.

A pause and a resume share the input `pause`: `pause.begin` reads `playing` and
`resume.begin` reads `paused`, so `/pauza` pauses or resumes according to the
playback state when its event arrives. A playback button records, at the
press, the intent shown by its label: pause while the label showed the song
playing, and resume while it showed the song paused. Qt decides as usual
whether the release activates the button. The stage sends a transport
request only while the playback controls are enabled, the same track is current
on the same device, and the intent would change the playback state. It then
posts to the input `pause.intent` or `resume.intent`, and the rules of those
inputs start the same transport jobs as the rules of `pause`. The playback
shortcut, and an activation of a button without a pointer gesture, use the
intent shown by the button at that moment. When the stage is built with native
Wayland presentation support and runs on Wayland, a pointer press uses the
intent of the last frame confirmed by the compositor as presented before the
press's input timestamp. While such a confirmation is still due, the click
waits for it, for at most 250 ms. When the confirmation does not arrive in that
time, or when the confirmations do not identify one intent for the moment of
the press, the click does not send a request. In every other case, a press uses
the intent shown by the button at the press.

Where rules compete, the modules choose with priorities (`caption.cue`,
`called.{R}` and `photo.begin` have priority 1) and with dispatching rules on
three inputs. On the fleet's shared inputs `delivery` and `news`, the stage's
`chooseCarrier` takes the robot preferred by the part when that robot is free,
and otherwise the next free robot in turn. On `dance`, the dance's dispatching
rule takes the act that was called, or the next act in the rotation. Each
dispatching rule recognizes a choice by an element of its rule, not by the
rule's key: `chooseCarrier` by the robot resource on the rule's left side, and
the dance's by the act job on the rule's right side. So both keep working when
an overlay renames the rules.

From each state of the service, the stage sets the conditions and the in-service
flags before it posts the state's events, so the rules evaluate each event
against the conditions and flags from the same state:

- `awake` is on unless the scene mode is `quiet`;
- `playing` and `paused` follow the `paused` flag of the service's playback
  state, and both are off while that flag is unknown. Each `karaoke.*`
  condition is off only while the service's `externalKaraoke` marks the
  external karaoke track of the next, current or previous song as not ready.
  The service's side is described with the [playback
  commands](stage.md#http-endpoints-used-by-the-native-panel);
- `spotify` is out of service whenever the playback controls would be disabled
  for a reason other than a command in progress: while Spotify is disconnected,
  its observation is stale, the track is buffering, the track's position or
  pause state is unconfirmed, the track or the device is unknown, or the stage
  does not have local DJ control (the service's address is not a loopback
  address, or the admin token file is missing). The resource's reason is the
  text shown by the playback button in the same case;
- `voice` is in service only while the state file says that speech is available
  and switched on.

A job ends early only when it has a `finish` callback ([the
conventions](../../docs/discrete-events.md#conventions-of-this-controller)). The
`caption` job has one and does not give way, so a caption ends early only when
it is an aside: the aside's rule reads `awake`, and the aside ends when the
scene turns quiet. The `showing` job has one and does not give way either, so a
waiting robot does not end a photograph, but the scene turning quiet does. The
`counting` job and the acts' jobs have one and give way: a newer countdown cuts
the running one short, and an act lasts until another act is called. The
fleet's jobs and the transport, speech, finale and volley jobs run to their end.

### Attributes

Some facts about an element are needed by a view but are not part of the
model's elements and rules. The stage declares them as the element's
attributes:

| Attribute | On | Value |
| --- | --- | --- |
| `tint` | each robot's resource | the robot's colour, `#rrggbb` |
| `mark` | the resource of each robot placed by the stage on an act's marks | `flyer` or `walker`; MORUS only delivers and does not have one |
| `footprint` | each robot's resource | the fraction of the pane's width taken by the robot as drawn at rest, rounded to three decimals |
| `floor` and `x` | the `centre` resource | `floor` is `centre`, and `x` is the stage centre's position as a fraction of the pane's width |

The stage measures the footprints when it is shown and again when the pane's
size or the graphics scale changes; a robot's walk, hops, turns and deliveries
do not change its footprint. `footprints.publications` in the stage's status
counts the footprint changes published by the stage. A view reads these
attributes from the model, as the board does, and does not keep its own table
of them.

## A command bound to an input

A Magic box command whose run posts an event to one input declares that input
once, in a `DesCommand` (`booth/stage/des_commands.h`). Everything else about
the command and its input follows from that binding and from the controller's
answer:

- the input's label in the model is the command line, such as `/dostava` or
  `/robot VIV`;
- when a run would not take effect now, the command's blocked hook returns the
  labels of the elements missing for its input. A run would not take effect
  when the controller would refuse the event, or when a missing element will
  not come by itself, such as a condition that does not hold or a resource out
  of service. The hook blocks only the command alone and the arguments that post
  to the input, and the popup marks the blocked rows with ⊗ ([The
  popup](stage.md#the-popup));
- a run whose event waits writes `čeka: …` on its console, with ` ili `
  between alternatives when any one of several rules would take it;
- a run whose event is refused writes a ⊗ line for each missing element, and
  its reply gives the reason from the controller's answer.

| Command | Input |
| --- | --- |
| `/dostava` | `delivery` |
| `/posveta` | `delivery` for its robot, and `say` for its spoken line |
| `/robot <ime>` | `call.<ime>` |
| `/slika`, `/slika iduća`, `/slika prethodna` | `photo`, through the service: the service puts the requested photograph in its state, and the stage posts it to `photo`; `/slika uključi`, `isključi` and `stanje` only switch or report the service's rotation |
| `/odbrojavanje` | `countdown` |
| `/pauza` | `pause` |
| `/dalje`, `/natrag` | `next`, `previous` |
| `/reci` | `say` |
| `/ples` and its direct jumps, such as `/kolo` | `dance`; `/ples auto` and `/ples zadrži` only set the rotation's timer and do not post |
| `/konfeti` | `confetti` |

## The guard

The stage's and the dance's callbacks build and delete widgets, and that must
not happen inside Qt's repaint. Both modules register the same guard,
`party::drawingGuard()` (`booth/stage/des_commands.h`). The guard refuses while
`qtra::drawingWidget()` returns a widget, and its reason says whether that
widget is the cube: the render executor runs inside the cube's paint.
`drawingWidget()` reads Qt's own marks of a drawing in progress
(`include/agent/painting.h`). It returns the cube inside every `paintGL()`,
including a `paintGL()` forced by the cube through `grabFramebuffer()` while its
window does not receive frames, and returns null again as soon as `paintGL()`
has returned. While the guard refuses, the engine holds evaluations back as
described in [Guards](../../docs/discrete-events.md#guards). The host keeps the
modules' run and release off the render executor, because the descriptors of
both modules declare the executor `gui`. The controller's model lists the two
guards in `guards`, each with the object that registered it as `owner`
(`partyStage` or `partyDance`) and its current answer as `refuses`.

## Settings that concern the controller

Four of the settings listed by `/postavi` ([Magic box
commands](stage.md#magic-box-commands)) concern the controller or its board:

- `govor` switches the service's speech; the stage reads the setting back from
  the state and keeps `voice` out of service while speech is off;
- `vicevi` switches the service's `autoJokes`, and the stage offers its own
  asides only while `autoJokes` is on;
- `slike` switches the service's photo rotation (`bookEnabled`), and the
  rotation's photographs come to the `photo` input;
- `zumiranje` switches the board's enlarging of the flow in focus and does not
  change the controller.

## The quiet scene

The condition `awake` is off while the scene mode is `quiet`. Three rules read
it: `caption.aside` for the stage's own aside, `photo.begin` for a photograph
and `brings.{R}` for the playlist's news. While `awake` is off:

- a photograph and the playlist's news wait in their inputs. Both inputs are of
  the kind `latest`, so each keeps only its newest event, and when the scene
  wakes, their rules take the waiting events. When a waiting photograph's time
  runs out, the stage withdraws it;
- `aside` is an input of the kind `now`, and the stage posts an aside only when
  the aside's rule could fire at once, so the stage stops offering asides;
- when the condition drops, the controller asks every job that can end early,
  and whose part read the condition on its way, to finish: an aside or a
  photograph on screen ends, and its rule frees the band or the centre. A robot
  already out with the news goes on, because the fleet's jobs do not end early.
  A service cue and a commanded delivery go on as well, because their rules do
  not read the condition;
- `/slika` does not ask the service for a photograph: its run writes a ⊗ line
  for the missing condition, `živa scena`, and its reply gives the same reason.

## The countdown and the confetti

`/odbrojavanje` posts a `countdown` event, and `count.begin` starts the
`counting` job when the dial is free. When a second countdown waits for the
dial, the controller asks the running countdown to finish. The stage then
reports the completion together with a `cut` event, so `count.cut` releases the
dial without a finale and the waiting countdown takes the dial. At zero, the
stage reports the completion together with a `zero` event, and `count.zero`
starts the `finale` job and feeds the dance's `confetti` input:

```text
count.zero:     counting ⊗ zero → finale, confetti
```

The fed event enters `confetti` with the data `{"cause": "count.zero", "part":
<the countdown's part>}`, and the dance's `fire` rule takes the event together
with the cannons in the same evaluation, so the cannons fire with the finale
word. A volley answers a console run only when `/konfeti` asked for it; a volley
fed by a rule, such as the countdown's finale, does not belong to a run. While the
dance module is not loaded, `confetti` is not registered: `count.zero` still
fires and the finale shows, and the model lists `confetti` among the rule's
`missing`.

## On the stage

- Each robot is a resource of its own. A delivery takes its robot when the
  robot sets off and keeps it until the robot is off stage again, so a new
  delivery that needs a busy robot waits and does not replace the delivery in
  progress, and the robot is away from its mark meanwhile. `/robot <ime>` waits
  for the robot given as `<ime>`, and its run says so, for example `čeka: VIV`.
  `/dostava` and the playlist's news take the next free robot in turn, and
  `/posveta` takes EagleRed when it is free, and otherwise the next free robot.
- A robot that has arrived waits at the left of the centre until the centre is
  free, lined up with the other waiting robots in the order of their departures.
  It then moves in, tells its message for 6.5 seconds, hands the centre on and
  leaves. A photograph takes the centre before a waiting robot and keeps it for
  the photograph's whole time.
- A service cue waits until the caption on screen, an aside included, has
  finished. The stage offers an aside only while the band is free and the scene
  is awake, at least 42 seconds after the last service cue.
- In the quiet scene, `/robot`, `/dostava`, `/posveta`, `/natpis` and
  `/odbrojavanje` work as they do in the awake scene, because their rules do not
  read `awake`.
- A newer `/odbrojavanje` cuts the running countdown short without a finale,
  and the old run writes `prekinuto novim odbrojavanjem` on its console.
- While Spotify is out of service, the playback shortcuts are disabled, and the
  playback button and the shortcut buttons look disabled once the wait has
  lasted long enough to show (`scene::Fade::Wait`); a press before then does not
  send a request. `/pauza`, `/dalje` and `/natrag` are refused with ⊗ Spotify.
  While one playback command waits for its confirmation, the others are
  refused, and the refusal gives the job that holds Spotify.
- While speech is off, a line for `/reci` or `/posveta` goes on screen as a
  caption and is not sent to the mixer, and its run writes ⊗ govor.
- The cannons fire one volley at a time, because the dance draws one volley at
  a time: the cannons stay busy until a volley's pieces have fallen (4.6 s on
  the act's clock, `Burst::life` in `booth/stage/dance.cpp`), so a `/konfeti`
  during a volley waits for the pieces to land and does not cut them off in the
  air.

## Waits in the party's model

With the stage's and the dance's rules, the controller's wait relation has four
arcs, one from each robot to the stage centre: a delivery holds its robot from
the moment the robot sets off, and once the robot has arrived, the delivery
waits for the centre while it still holds the robot. The centre's holders, a
robot telling its message and a photograph, need only their own completion to
release it, so the relation is acyclic, `circularWaits` is empty and every rule
stays in the rule base. `G_W` is all zeros, because the rules that release a
resource do not take one. A live edit can change both the relation and `G_W`,
so read `waits`, `circularWaits` and `matrices.Gw` from the running stage. The
party's net is outside the paper's class RFL1, because its scene and transport
conditions are read arcs and a delivery holds its robot across the arrive, tell
and leave jobs ([the
reference](../../docs/discrete-events.md#avoidance-by-limiting-work-in-progress)).

## Reading the controller from the running stage

Every run's result includes a summary of the controller as `des`: the addresses
of the `port` and the `engineObject`, the engine's version (`engine`), the
counters `structure` and `steps`, the numbers of jobs, resources, inputs and
rules, the jobs with parts in progress or complete (`active`), the inputs with
waiting events (`waiting`), the resources that are held (`held`) and out of
service (`outOfService`), the conditions that are off (`conditionsOff`), the
controller's `problems`, the `ruleFile` and the `overlays`. A run request with
`"desModel": true` adds the whole status as `desModel` ([Reading a running
controller](../../docs/discrete-events.md#reading-a-running-controller)):

```sh
python3 tools/agentctl.py --socket /run/user/1000/larics-dj-qtra.sock \
  run --name 'LARICS / LYRICS party stage' --request '{"desModel": true}'
```

In the Magic box, `/pravila` counts the rules in force, the rules set by an
overlay and the rules left out
(`Pravila na snazi: …, uživo izmijenjena: …, izostavljena: …`), and writes each
of the controller's problems as a warning.
`/pravila <tekst>` lists every rule whose key or text contains the text, as
`key: text`. The agent's endpoint gives the same model to a program on the agent
socket ([The agent's endpoint](../../docs/discrete-events.md#the-agents-endpoint)),
and the seventh dance act draws the model ([The board](#the-board)).

## Changing the party's rules while the stage runs

The stage tells the engine which rule file to watch: the file given as the run
request's `rulesFile`, or else `des-rules.json` beside the commands file. With
the launcher's commands file, `booth/plugins/magic-commands.json`, the rule file
is `booth/plugins/des-rules.json`. The engine reads the rule file as the overlay
of the source `file`, and after each reading the desk reports the result in
Croatian: `Pravila iz des-rules.json su na snazi.`, the same words with the
engine's notes after a semicolon, or
`Pravila iz des-rules.json nisu primijenjena:` followed by the errors. A run request with `rules`, and
optionally `sets`, in the file's format sets the overlay of the source `agent`,
and the run's result includes the engine's answer as `rulesEdit`. The
endpoint's `overlay` verb sets the same overlay when its request leaves out
`source`. [The rule base as
data](../../docs/discrete-events.md#the-rule-base-as-data) describes how the
engine applies an edit. A set applies only in the block or the overlay document
that defines it. The stage's set `R` is defined in the stage's own block of
rules, so an overlay that uses `{R}` defines `R` again in its `sets`, as the
example below does.

To fire the confetti cannons whenever a robot is home from a delivery, save this
in `booth/plugins/des-rules.json`:

```json
{"sets": {"R": ["EagleRed", "VIV", "Navines", "MORUS"]},
 "rules": {"home.{R}": "leave.{R} → robot.{R}, deliveries, confetti"}}
```

The overlay replaces the stage's four `home` rules by key with rules that also
feed the dance's `confetti` input. A moment after the save, the desk shows
`Pravila iz des-rules.json su na snazi.`, and `/pravila home` lists the four
rules with their new text. Their `source` is `file`, and they keep their family
`home.{R}` and their bindings. Robots already on the lane continue their
deliveries. The next robot to come home is released by its new rule; that rule
feeds an event to `confetti`, and the dance's `fire` rule takes the event
together with the cannons. When the same `rules` and `sets` are sent in a run
request, the run's result includes
`"rulesEdit": {"applied": true, "errors": [], "notes": []}`. Saving `{"rules":
{}}` removes the file's overlay, and the stage's own `home` rules apply again.
An edit with an error in any rule is refused whole, and the file's previous
overlay stays in force. A rule set to `null` is switched off.

## The board

The seventh dance act, `matrix` (`/ples matrica`), draws the controller itself
from a `DesMirror`, and the act takes its turn in the automatic rotation like
any other act. The board (`booth/stage/des_board.h`) works from the
controller's model alone: it places each element by the element's kind, group,
label and attributes, by the rules that read and mark the element with their
families and bindings, and by the order of the model's arrays. The party's view
(`booth/stage/des_view.h`) gives the board its place on the stage, its Croatian
words and the floor in front of it. [The stage's
reference](stage.md#fleet-marks) describes the board's place on the stage, the
stage panels covered by the board, the song card in the cut at the board's
lower left, the enlarged flow of the rule in focus and the button that turns
the enlarging on and off.

A circle is a job, a diamond a resource, a ring an input, a chevron an output
and a bar a rule; a dot inside a place is its token. The board computes its
layout from the model. The elements fall into flows that run from left to
right. A flow consists of an input, the rules that read the input, the jobs
started by those rules, the rules that end those jobs and the outputs produced
by those rules. The resources shared by these rules join the elements into one
flow. The flow of a family of rules is laid out as parallel tracks, one per
value of the family's set, so the fleet's rules make one track per robot. A
resource shared by rules of several tracks is drawn in a lane of its own. A
condition is drawn as a lamp at each rule that reads it, and the condition
itself is drawn on the top line beside the step counter.

In an enlarged flow, a rule's lamps are followed by the names of the conditions
they read. The layout places those names like any other label: below the arc
that leaves the rule, or else above it, clear of the flow's places, lamps,
arcs, headers and labels. When neither place is free, the layout makes room
until the names fit: the gap after the rule's layer widens, and in a track, the
token of the track's own resource returns along a line under the track, and
that line runs lower. Before an outgoing arc slopes up or down, it passes the
condition labels in its column that lie between its two lanes. This applies
to ordinary lanes as well as to parallel tracks. When a rule's lamps
reach a rule of a lower sub-lane, the track's sub-lanes move further apart as
well. The board's overlap check (`overlaps` in the `matrix` object of the
dance's status) treats a rule's lamps and condition names as labels of the
rule, `<rule> conditions`, and reports each rule whose condition names were
left without a free place as `<rule> conditions without a free place`. An
element registered later by a module, or a rule added by an overlay, gets its
place the same way when the model's structure changes. The colours come from
the `tint` attribute.

When a rule fires, dots run from the places read by the rule into its bar, and
from the bar to the jobs started, the resources released, the inputs fed and
the outputs produced by the rule. The top line writes out the rule that fired
last, as its row of F and its column of S in words, in the order of the rule's
text; between firings, the top line shows the rule base. An event refused by
the controller flashes red at its input, and the top line reads
`<input> ne prolazi, nedostaje: <what it lacked>`. The column on the right
holds the matrices, with one column per rule: `F_v`, `F_r`, `F_u` and `F_D`
above the row of `x`, and `S_v`, `S_r`, `S_u` and `S_y` below it, with the
vectors beside them. The fired rule's column lights up. For a waiting part,
the board outlines the rule that would take the part, draws a dashed line to
each resource missing for that rule, and blinks each missing condition's lamp
red. A held resource is drawn with its holder's colour round its edge.

About 1.2 seconds after the last firing or refusal has been shown and the
controller has logged its last event, the board starts a tour of the model,
and it repeats the tour until the controller logs another event. The tour
shows the whole map, then each flow in turn enlarged, with its rules read out
(one rule per family, at most seven per flow, in the order of the flow's
layers), and the whole map again before the next flow. At the end, the tour
goes through the terms of the rule base one at a time.

On the floor below the board, each resource with a `mark` attribute gets a dock
below the flow that contains its track. The docks follow the order of the
resources in the model, and neighbouring docks are spaced as far apart as their
`footprint` attributes require. A dock is lit while its robot is idle. While
the robot is out, its dock is dashed and shows the label of the job that holds
the robot. The resource whose `floor` attribute is `centre` is drawn as a ring
on the robots' lane, at the fraction `x` of the pane's width, in the colour of
the job that holds it.

## Tests

[The controller's reference](../../docs/discrete-events.md#tests) describes the
mechanism's selftest. The booth's private-display suites (the ctest tests
`booth-stage-tests.<file>`) check the party's use of the controller in the
running stage and dance:

| Test | Checks |
| --- | --- |
| `test_stage.py` `test_controller_shares_the_centre_and_follows_the_scene` | every declared rule in the matrices; the four wait arcs; inputs labelled with their command lines; robots waiting their turn for the centre; the quiet scene holding back a photograph and the playlist's news, the popup marking only the `/slika` choices that show a photograph, and `/foto` reporting the missing condition without asking the service; the photograph taking the centre when the scene wakes and ending when the scene turns quiet; a countdown cut short by a newer one; every resource returned through a rule; the dispatcher's order of robots |
| `test_stage.py` `test_captions_queue_for_the_band_and_asides_follow_the_scene` | cues queueing for the band; an aside refused while a caption holds the band; the quiet scene ending an aside and leaving a service cue running; transport commands refused, without a request to the service, while Spotify is not ready or busy; next and resume refused while the external karaoke track is not ready; speech switched off and on |
| `test_stage.py` `test_rules_change_through_the_request_and_the_file` | an overlay set through the run request and through the rule file, a bad edit through each, `/pravila` and its filter, and the overlay removed |
| `test_stage.py` `test_stage_refuses_and_the_controller_defers_the_render_executor` | the guard: the host refusing to run the stage under the render executor, the engine deferring an event posted from inside the cube's paint, and the stage's guard listed in the model |
| `test_dance.py` `test_matrix_act_draws_the_live_controller` | the board's layout and matrices from the live model; tracks for each family; the docks spaced by the footprints, and the centre's ring at the position given by the stage; a firing read out; the lens holding still on a fired rule before its dots run; an input fed by a rule; a robot leaving its dock; the scene's lamp; the idle tour of the flows and the rule base |
| `test_dance.py` `test_condition_labels_clear_arcs_between_ordinary_lanes` | a client adds four rules in the same column; arcs between their lanes leave room for the condition labels |
