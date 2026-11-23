# The party's discrete-event controller

The stage (`booth/stage/stage.cpp`) and the dance (`booth/stage/dance.cpp`)
route the party's shared actions through qtra's [discrete-event
controller](../../docs/discrete-events.md). They declare their jobs, resources,
inputs, outputs and rules with it, carry a job out when the controller starts
it and report when it is complete; the controller then decides what follows.
This document covers the party's side: what goes through the controller and what
stays outside it, how the party's model is organised, how a Magic box command is
bound to it, the quiet scene, the countdown and its confetti, what the flows
look like on the stage, how to read and change the party's rules while the
stage runs, and the board that the seventh dance act draws. The mechanism, from the formulation and its sources to the
engine, its port, the rule notation, the overlay, guards, the verbs and the
agent's endpoint, is in [its reference](../../docs/discrete-events.md), which
also works the party's captions through two steps of the equations ([Example:
the captions](../../docs/discrete-events.md#example-the-captions)). Why the
party has a controller is recorded in
[DECISIONS.md](../DECISIONS.md#discrete-event-controller).

## What goes through the controller

Each of these starts only when one of the controller's rules starts it (`v_s`)
and gives its resources back only through a rule (`r_s`):

- captions on the band at the bottom of the stage: the service's cues and the
  stage's own asides;
- the fleet's deliveries, from `/dostava` and `/posveta`, from `/robot <ime>`,
  and from the playlist: a new song or a new request;
- book photographs, whether the service's rotation or `/slika` chose them;
- the countdown and its finale, whose rule also feeds the confetti;
- pause, resume, next and previous, from the playback button, the playback
  shortcuts and `/pauza`, `/dalje`, `/natrag`;
- speech: the stage's request to the service to speak a line;
- the dance acts, one of which holds the floor at a time, whether a command or
  the automatic rotation calls them;
- the confetti cannons.

The service remains the only way to Spotify. A transport job calls the service's
playback endpoint, which checks the expected occurrence and device before it
sends one command ([Spotify transport](spotify-transport.md)). The job sends its
request once and holds the `spotify` resource until the service has answered and
the stage has read the service's state again.

The `voice` resource stands for the stage's request to the service, not for the
spoken words: the `speaking` job is complete when the service answers the
request, and the service's mixer then speaks the words on its own schedule.

### What stays with the service

The service decides on its own: it puts guests' requests into Spotify's queue,
carries out the DJ agent's and the admin page's calls, orders its caption queue,
mixes speech and rotates the photographs. It is a separate process that has to
keep working while the stage is not running, so these decisions do not wait for
the controller. Their results reach the model when they appear in the state
file: a caption cue, a new song or request and a photograph as events, whether
speech and Spotify are available as the service flags of the `voice` and
`spotify` resources, and the scene mode as the condition `awake`.

Routing the service's decisions through the controller would make the service a
client of the controller's endpoint ([A client's
jobs](../../docs/discrete-events.md#a-clients-jobs)). It would declare each
decision as a job with a lease, act when the job's start event arrives, report
the completion, and keep its present behaviour for the time the stage's host is
not running. That costs a client of the agent socket in the service, a request to
the host's GUI thread before every routed decision, and two paths for each
decision, with the controller and without it.

The rest stays outside for plainer reasons. The guest page draws the service's
`bookMoment` itself. The lyrics view is a display toggle that does not take a
shared resource. Scene, palette, style, size and effect changes are admin calls
to the service. `/natpis` asks the service for a caption, which comes back
through the state file as a `cue` event. Beats are not inputs, because the rules
do not read them; the dance receives them as `audio.beat` events, and a rule
that needs them would make them an input.

### Why it runs in the qtra host

- Nearly every job and every visual resource is in that process: captions,
  robots, photographs, the countdown and the acts are drawn there.
- The board reads the controller's elements, marking and event log for every
  frame it draws, which a process boundary would turn into a request per frame.
- The stage and the dance load and reload independently, so the controller has
  to outlive any one module generation: its port stays while modules come and
  go, and a newer engine takes the installed one's state over ([The engine
  behind a port](../../docs/discrete-events.md#the-engine-behind-a-port)).
- The service has to keep taking guests' requests and protecting Spotify while
  the stage is not running, so it does not depend on a controller in the stage,
  and the stage's commands do not wait on a round trip to a controller in the
  service.

## How the party's model is organised

Each module declares its part in `registerDes()`. The elements are declared in
code, because each has code behind it; the rules are one block of text per
module, which an overlay can replace while the stage runs. Each element has a
group, the Croatian name of its subsystem, and a Croatian label, which is what
the console, the board and the answers about what an event lacks call it.

| Group | Elements | Module |
| --- | --- | --- |
| `pozornica` | the condition `awake` (živa scena) | stage |
| `natpisi` | resource `band`; inputs `cue` (queue) and `aside` (now); job `caption`; output `captions` | stage |
| `flota` | resource `centre`; for each robot the resource `robot.<name>`, the input `call.<name>` and the jobs `arrive.<name>`, `tell.<name>` and `leave.<name>`; inputs `delivery` (queue) and `news` (latest); output `deliveries` | stage |
| `fotografije` | input `photo` (latest); job `showing`; output `photos` | stage |
| `odbrojavanje` | resource `dial`; inputs `countdown`, `zero` and `cut` (queue); jobs `counting` and `finale`; output `countdowns` | stage |
| `reprodukcija` | resource `spotify`; inputs `pause`, `next` and `previous` (now); conditions `playing`, `paused`, `karaoke.next`, `karaoke.current` and `karaoke.previous`; jobs `pausing`, `resuming`, `skipping` and `returning`; output `transport` | stage |
| `govor` | resource `voice`; input `say` (now); job `speaking`; output `speeches` | stage |
| `ples` | resource `floor` (podij); input `dance` (queue); a job `act.<act>` for each act; output `acts` | dance |
| `konfeti` | resource `cannons`; input `confetti` (queue); job `volley`; output `volleys` | dance |

The fleet's rules are families over the set `R` of the robots' names
(`called.{R}`, `carry.{R}`, `brings.{R}`, `tells.{R}`, `leaves.{R}`,
`home.{R}`), and the dance's over the set `A` of its acts (`{A}.on`,
`{A}.off`), which the dance builds from its act table, `danceActTable()`. A
pause and a resume share the input `pause`: `pause.begin` reads `playing` and
`resume.begin` reads `paused`. The playback buttons instead record the intent
shown by their Qt label when the user presses. Qt still decides whether the
release activates the button. If the same track and device already satisfy
that intent, the stage sends no transport request. Otherwise its explicit
`pause.intent` or `resume.intent` input reaches the same transport jobs. A
keyboard shortcut or a button activation without a pointer gesture uses the
intent shown at activation. When built with native Wayland presentation
support, pointer presses use the last frame confirmed as presented before the
input timestamp. If feedback is pending the accepted click waits briefly; an
ambiguous or missing receipt sends no request. Other window systems use the
Qt widget state at press.

Where rules compete, the modules choose with priorities (`caption.cue`,
`called.{R}` and `photo.begin` have priority 1) and with three dispatching
rules: the stage's `chooseCarrier` for the fleet's shared inputs `delivery` and
`news`, which takes the robot the part prefers when it is free and otherwise the
next free one in turn, and the dance's for `dance`, which takes the act that was
called or the next one in the rotation. A dispatching rule finds its choice by
the element a rule starts, so it keeps working when an overlay renames the
rules.

The stage sets the conditions and the service flags from the service's state
before it posts that state's events, so the events of a state find the
conditions it brings:

- `awake` is on unless the scene mode is `quiet`;
- `playing`, `paused` and the three `karaoke.*` conditions follow the playback
  state and `externalKaraoke`, as the [playback
  commands](stage.md#http-endpoints-used-by-the-native-panel) describe;
- `spotify` is out of service while the observed playback state is not fresh
  and confirmed, with the reason the playback button shows;
- `voice` is out of service while the state file does not say that speech is
  available and switched on.

A job ends early only when it has a `finish` callback ([the
conventions](../../docs/discrete-events.md#conventions-of-this-controller)). A
caption has one and does not give way, so only an aside, whose rule reads
`awake`, ends early, when the scene turns quiet. A photograph has one and does
not give way: a waiting robot does not end it, and the scene turning quiet does.
The countdown and the acts have one and give way: a newer countdown cuts the
running one short, and an act lasts until another is called. The fleet's jobs
and the transport, speech, finale and volley jobs run to their end.

### Attributes

The stage declares what a view needs to know about an element and the model does
not say as the element's attributes:

| Attribute | On | Value |
| --- | --- | --- |
| `tint` | each robot's resource | the robot's colour, `#rrggbb` |
| `mark` | the resource of each robot that the stage stands on an act's marks | `flyer` or `walker`; MORUS only delivers and does not have one |
| `footprint` | each robot's resource | the fraction of the pane's width the robot takes as drawn at rest, to three decimals |
| `floor` and `x` | the `centre` resource | `centre`, and the fraction of the pane's width where the stage centre stands |

The stage measures the footprints when it is shown and again when the pane's
size or the graphics scale changes; a robot's walk, hops, turns and deliveries
leave its footprint as it is. The stage's status counts each change it
published as `footprints.publications`. A view reads these attributes from the
model, as the board does, instead of keeping a table of its own.

## A command bound to an input

A Magic box command whose run is an event on one input states that input once,
in a `DesCommand` (`booth/stage/des_commands.h`), and everything else about the
pair follows from that binding and from the controller's answer:

- the input's label in the model is the command line, such as `/dostava` or
  `/robot VIV`;
- the command's blocked hook names what its input lacks when a run would not
  take effect now: the event would be refused, or what it lacks will not come by
  itself, such as a condition that does not hold or a resource out of service.
  Arguments that do not post to the input are not marked by it; the popup shows
  the marks ([The popup](stage.md#the-popup));
- a run whose event waits writes `čeka: …` on its console, with ` ili `
  between alternatives when any one of several rules would take it;
- a run whose event is refused writes a ⊗ line for each element it lacked, and
  its reply says why, from the controller's answer.

| Command | Input |
| --- | --- |
| `/dostava` | `delivery` |
| `/posveta` | `delivery` for its robot, and `say` for its spoken line |
| `/robot <ime>` | `call.<ime>` |
| `/slika`, `/slika iduća`, `/slika prethodna` | `photo`; `/slika uključi`, `isključi` and `stanje` ask the service and do not post |
| `/odbrojavanje` | `countdown` |
| `/pauza` | `pause` |
| `/dalje`, `/natrag` | `next`, `previous` |
| `/reci` | `say` |
| `/ples` and its direct jumps, such as `/kolo` | `dance` |
| `/konfeti` | `confetti` |

## The guard

The stage's and the dance's callbacks build and delete widgets, which must not
happen inside Qt's repaint. Both modules register the same guard,
`party::drawingGuard()` (`booth/stage/des_commands.h`): it refuses while
`qtra::drawingWidget()` names a widget, and says whether that widget is the
cube, whose paint the render executor runs in. `drawingWidget()` reads Qt's own
marks of a drawing in progress (`include/agent/painting.h`): it names the cube
inside every `paintGL()`, also one the cube forces through `grabFramebuffer()`
while its window gets no frames, and stops naming it as soon as `paintGL()` has
returned. While it refuses, the engine holds
evaluations back as [Guards](../../docs/discrete-events.md#guards) describes.
The modules' run and release are kept off the render executor by the host,
since both descriptors declare `gui`. The controller's model lists the two guards by their owners, `partyStage` and
`partyDance`, with what each answers now.

## Settings that reach the controller

Of the settings `/postavi` lists ([Magic box commands](stage.md#magic-box-commands)):

- `govor` switches the service's speech; the stage reads it back from the state
  and keeps `voice` out of service while it is off;
- `vicevi` switches the service's `autoJokes`, which the stage's own asides
  need;
- `slike` switches the service's photo rotation (`bookEnabled`), whose
  photographs come to the `photo` input;
- `zumiranje` belongs to the board and leaves the controller as it is.

## The quiet scene

The condition `awake` is off while the scene mode is `quiet`. Three rules read
it: the stage's own aside (`caption.aside`), a photograph (`photo.begin`) and the
playlist's news (`brings.{R}`). While it is off:

- a photograph and the playlist's news wait in their inputs, which are of the
  kind `latest` and so keep only the newest of each; when the scene wakes, their
  rules take them. The stage withdraws a photograph whose time runs out while it
  waits;
- an aside is an input of the kind `now`, and the stage posts one only when the
  aside's rule could fire at once, so asides stop;
- dropping the condition asks the jobs whose rules read it to finish: an aside
  or a photograph on screen ends, and its rule frees the band or the centre. A
  robot already out with the news goes on, because the fleet's jobs do not end
  early. A service cue and a commanded delivery did not read the condition and
  go on as well;
- `/slika` names what the photograph would lack instead of asking the service
  for one.

## The countdown and the confetti

`/odbrojavanje` posts a `countdown` event, and `count.begin` starts the
`counting` job when the dial is free. A second countdown asks the running one to
finish; the stage then posts `cut` and reports the completion together, so
`count.cut` releases the dial without a finale and the waiting countdown takes
it. At zero the stage posts `zero` and reports the completion together, and
`count.zero` starts the `finale` job and feeds the dance's `confetti` input:

```text
count.zero:     counting ⊗ zero → finale, confetti
```

The fed event enters `confetti` with the data `{"cause": "count.zero", "part":
<the countdown's part>}`, and the dance's `fire` rule takes it with the cannons
in the same evaluation, so the cannons fire with the finale word. Only a
`/konfeti` volley answers a console run. While the dance module is not loaded,
`confetti` is not registered: `count.zero` still fires and the finale shows, and
the model lists `confetti` among the rule's `missing`.

## On the stage

- Each robot is a resource of its own. A delivery takes its robot when it sets
  off and keeps it until the robot is off stage again, so a new delivery waits
  instead of replacing the one in progress, and the robot is gone from its mark
  meanwhile. `/robot <ime>` waits for the robot it names, and its run says so,
  for example `čeka: VIV`; `/dostava` and the playlist's news take the next free
  robot in turn, and `/posveta` prefers EagleRed.
- A robot that has arrived waits at the left of the centre, lined up in the
  order the robots set off, until the centre is free; it then moves in, tells
  its message for 6.5 seconds, hands the centre on and leaves. A photograph
  takes the centre before a waiting robot and keeps it for its whole time.
- A service cue waits for the caption on screen to finish, an aside included.
  The stage offers an aside only while the band is free and the scene is awake,
  at least 42 seconds after the last service cue.
- In the quiet scene, commands that name what they want, such as `/robot`,
  `/dostava`, `/posveta`, `/natpis` and `/odbrojavanje`, work as before.
- A newer `/odbrojavanje` cuts the running countdown short without a finale,
  and the old run writes `prekinuto novim odbrojavanjem` on its console.
- While Spotify is out of service, the playback button and the playback
  shortcuts are disabled, and `/pauza`, `/dalje` and `/natrag` are refused with
  ⊗ Spotify; while one playback command waits for its confirmation, the others
  are refused with the job that holds Spotify named.
- While speech is off, a line for `/reci` or `/posveta` goes on screen as a
  caption and is not sent to the mixer, and its run names ⊗ govor.
- The cannons fire one volley at a time, and the dance draws one volley at a
  time: the cannons stay busy until a volley's pieces have fallen (4.6 s on
  the act's clock, `Burst::life` in `booth/stage/dance.cpp`), and a `/konfeti`
  during a volley waits for them instead of cutting them off in the air.

## Waits in the party's model

With the stage's and the dance's rules, the controller's wait relation has four
arcs, one from each robot to the stage centre: a robot holds itself from the
moment it sets off, and when it has arrived it waits for the centre. The
centre's holders, a robot telling its message and a photograph, need only their
own completion to release it, so the relation is acyclic, `circularWaits` is
empty and every rule stays in the rule base. `G_W` is all zeros, because the
rules that release a resource do not take one. A live edit can change both, so
read `waits`, `circularWaits` and `matrices.Gw` from the running stage. How the
party's net stands to the paper's class RFL1 is in [the
reference](../../docs/discrete-events.md#avoidance-by-limiting-work-in-progress).

## Reading it from the running stage

The stage reports a summary of the controller in every run's result as `des`:
the `port` and the `engineObject` by address, the engine's version, `structure`,
`steps`, the number of jobs, resources, inputs and rules, the jobs with parts in
progress or complete (`active`), the inputs with waiting events (`waiting`), the
resources that are held (`held`) and out of service (`outOfService`), the
conditions that are off (`conditionsOff`), the controller's `problems`, the
`ruleFile` and the `overlays`. A run request with `"desModel": true` adds the
whole status as `desModel` ([Reading a running
controller](../../docs/discrete-events.md#reading-a-running-controller)):

```sh
python3 tools/agentctl.py --socket /run/user/1000/larics-dj-qtra.sock \
  run --name 'LARICS / LYRICS party stage' --request '{"desModel": true}'
```

In the Magic box, `/pravila` counts the rules in force, those an overlay set and
those left out (`Pravila na snazi: …, uživo izmijenjena: …, izostavljena: …`),
and writes each of the controller's problems as a warning. `/pravila <tekst>`
lists every rule whose key or text contains the text, as `key: text`. The
endpoint gives the same model to a program on the agent socket ([The agent's
endpoint](../../docs/discrete-events.md#the-agents-endpoint)), and the seventh
dance act draws it ([The board](#the-board)).

## Changing the party's rules while it runs

The stage names the controller's rule file: the run request's `rulesFile`, or
`des-rules.json` beside the commands file, which the launcher makes
`booth/plugins/des-rules.json`. The engine reads it as the overlay of the source
`file`, and the desk says what each reading did: `Pravila iz des-rules.json su
na snazi.`, the same with the engine's notes after it, or `Pravila iz
des-rules.json nisu primijenjena:` with the errors, in Croatian. A run request
with `rules`, and `sets` in the file's format, sets the overlay of the source
`agent` and returns the engine's answer as `rulesEdit`; the endpoint's `overlay`
verb sets the same overlay when the request leaves out `source`. The mechanism's
rules for edits are in [The rule base as
data](../../docs/discrete-events.md#the-rule-base-as-data). A set has to be
defined in the document that uses it: the stage's set `R` belongs to the stage's
own block of rules.

To fire the confetti cannons whenever a robot is home from a delivery, save this
in `booth/plugins/des-rules.json`:

```json
{"sets": {"R": ["EagleRed", "VIV", "Navines", "MORUS"]},
 "rules": {"home.{R}": "leave.{R} → robot.{R}, deliveries, confetti"}}
```

The overlay replaces the stage's four `home` rules by key with rules that also
feed the dance's `confetti` input. A moment after the save the desk says
`Pravila iz des-rules.json su na snazi.`, and `/pravila home` lists the four
rules with their new text; their `source` is `file`, and they keep their family
`home.{R}` and their bindings. The robots on the lane go on where they are; the
next robot to come home is released by its new rule, which feeds an event to
`confetti`, and the dance's `fire` rule takes it with the cannons. Sent as a run
request instead, with the same `rules` and `sets`, the edit answers
`"rulesEdit": {"applied": true, "errors": [], "notes": []}`. Saving `{"rules":
{}}` takes the edit back, and the stage's own `home` rules return. An edit with
an error in any rule is refused whole, and the overlay the file had before
stays in force. A rule set to `null` is switched off.

## The board

The seventh dance act, `matrix` (`/ples matrica`), draws the controller itself
from a `DesMirror`, in the automatic rotation like any other act. The board
(`booth/stage/des_board.h`) knows only the matrix model; the party's view
(`booth/stage/des_view.h`) gives it its place, the words it writes in Croatian
and the floor in front of it. Where the board stands on the stage, what it
covers, the song card in its cut, the enlarged flow of the rule in focus and
the button that turns the enlarging off are in [the stage's
reference](stage.md#fleet-marks).

A circle is a job, a diamond a resource, a ring an input, a chevron an output
and a bar a rule; a dot inside a place is its token. The board lays itself out
from the model: the elements fall into flows, each an input, the rules that
read it, the jobs they start, the rules that end them and the outputs they
produce, joined by the resources the rules share, running from left to right. A
family of rules lays its flow out as parallel tracks, one per value of its set,
so the fleet's rules make one track per robot. A resource that rules of several
tracks share stands in a lane of its own; a condition is a lamp at each rule
that reads it, and stands itself on the top line beside the step counter. In
an enlarged flow a rule's lamps are followed by the names of the conditions
they read. The layout gives those names a place like any label: below the arc
that leaves the rule, or else above it, clear of the flow's places, lamps,
arcs, headers and labels. Where neither is free, the gap after the rule's
layer widens, and in a track the line on which the track's own resource
returns runs lower, until the names fit; an arc that leaves another rule of
the same track and layer up or down past the names bends after them, and a
rule's lamps that reach a rule of a lower sub-lane spread the track's
sub-lanes too. The board's overlap check (the `overlaps` of the dance's
`matrix` status) counts a rule's lamps and names as its labels,
`<rule> conditions`, and reports names that found no place as
`<rule> conditions without a free place`. An
element that a module registers later, or a rule an overlay adds, gets its place
the same way when the model's structure changes. The colours come from the
`tint` attribute.

When a rule fires, dots run from the places it read into its bar and on to what
it starts, releases, feeds and produces. The top line reads the rule that fired
last in words, in the order the rule was written, and the rule base between
firings; an event the controller refuses flashes red at its input and
reads as `<input> ne prolazi, nedostaje: <what it lacked>`. The column on the
right holds the matrices, one column per rule, `F_v`, `F_r`, `F_u` and `F_D`
above the row of `x` and `S_v`, `S_r`, `S_u` and `S_y` below it, with the vectors
beside them; the fired rule's column lights. A part that waits shows what it
waits for: the rule that would take it is outlined, a dashed line runs to each
resource it lacks, and a lamp it lacks blinks red. A held resource takes its
holder's colour round its edge. When the controller has been still for a
while, the board goes through the terms of the rule base one at a time.

On the floor below the board, each resource with a `mark` attribute gets a dock
below the flow its track runs in, in the order the model lists them, as far from
its neighbours as their `footprint` attributes need; a dock is lit while its
robot is idle, and while the robot is out its dock is dashed and shows the job
its part is in. The resource whose
`floor` attribute is `centre` is a ring on the robots' lane at the fraction `x`
of the pane's width, coloured by the job that holds it.

## Tests

The selftest of the mechanism is described in [the controller's
reference](../../docs/discrete-events.md#tests). The booth's private-display
suites (`booth-stage-tests` in ctest) check the party's use of it in the
running stage and dance:

| Test | What it checks |
| --- | --- |
| `test_stage.py` `test_controller_shares_the_centre_and_follows_the_scene` | every declared rule in the matrices; the four wait arcs; inputs labelled with their command lines; robots waiting their turn for the centre; the quiet scene holding a photograph and the playlist's news, marking only `/slika`'s showing choices and naming the condition on `/foto`; the photograph taking the centre when the scene wakes and ending when it turns quiet; a countdown cut short by a newer one; every resource back through a rule; the dispatcher's order of robots |
| `test_stage.py` `test_captions_queue_for_the_band_and_asides_follow_the_scene` | cues queueing for the band; an aside refused while a caption holds the band; the quiet scene ending an aside and leaving a cue; transport commands refused while Spotify is not ready or busy, without a request; speech off and on |
| `test_stage.py` `test_rules_change_through_the_request_and_the_file` | an overlay through the run request and through the rule file, a bad edit of each, `/pravila` and its filter, and the overlay taken away |
| `test_stage.py` `test_stage_refuses_and_the_controller_defers_the_render_executor` | the guard: the render executor refused by the stage and deferred by the engine, with the stage's guard listed in the model |
| `test_dance.py` `test_matrix_act_draws_the_live_controller` | the board's layout and matrices from the live model; tracks for each family; the docks spaced by the footprints and the centre's ring where the stage says; a firing read out; the lens's hold; a fed input; a robot leaving its dock; the scene's lamp; the idle tour of the rule base |
