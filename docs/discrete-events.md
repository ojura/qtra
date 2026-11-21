# The discrete-event controller

`include/agent/discrete_events.h` is a controller in the matrix form of
Lewis, Bogdan, Gürel and Pastravanu: jobs, resources, inputs and outputs are
places, rules are the transitions between them, and the engine evaluates the
rule base with logical matrices whenever an event, a completion or a change
of a condition arrives. Modules of one host share one engine. Every verb
below is also available on the agent's socket through the endpoint module
(`src/agent/modules/des_endpoint.cpp`), which names no application.

## Elements

- A **job** is work a module carries out. A rule starts a part in it; the
  module reports the completion with `complete`. A job that can end early
  has a finish callback (`endsEarly` in the model); it is asked to finish
  when a condition it started under drops and, when its registration says
  `givesWay`, when a rule lacks only a resource its part holds.
- A **resource** has a capacity. A part takes it on its way and releases it
  where a rule says so. A resource can be out of service with a reason.
- An **input** admits events as one of four kinds: `queue` (they wait in
  order), `now` (refused unless a rule takes it in the same evaluation),
  `latest` (a newer one replaces the one that waits) and `condition` (a level
  the module sets; rules read it without consuming it).
- An **output** is where a part leaves; its module hears it.
- A **rule** reads as `needs ⊗ … → marks, …`: the jobs complete, the
  resources idle and the inputs present that it needs, and the jobs it
  starts, the resources it releases, the outputs it produces and the inputs it
  feeds. `[n]` gives it a priority. Sets expand a rule over their values:
  `R = VIV MORUS` and `carry.{R}: delivery ⊗ robot.{R} → arrive.{R}`.

A part keeps its data, the time it entered its place, its turn, the
resources it holds, the conditions its rules read and whether its job was
asked to finish.

Each element's fields are described once, in one table per kind
(`desJobFields()` and the others): the model, the marking, the export, the
takeover and `DesMirror` all go through them.

## Rule base

The modules' rules, an overlay of rules by an agent (`overlay`), and a rule
file (`ruleFile`, read again when it changes) make the rule base. Where two
change the same rule, the newer change is in force. The engine leaves out a
rule that would make a circular wait between resources, feed itself without
end, or bring parts that hold resources into a job that no rule in force
takes; each left-out rule is in the problems with its reason.

## Problems

Every problem has a code, the names involved and an English sentence, so a
program can word it in its own language: `notRuleOrSet`, `badRuleName`,
`badElementName`, `noArrow`, `noCondition`, `notText`, `kindTaken`,
`noSuchKind`, `noSuchAdmit`, `noEvent`, `circularWait`, `endlessFeed`,
`deadEnd`, `unregistered`, `fileUnreadable`, `fileNotJson`, `notTaken` and
`error`. A registration's problem stays until its owner registers again or
leaves.

## Guards

A module whose callbacks must not run at some moments registers a guard: a
callback that returns why nothing may be evaluated now, or nothing. While a
guard refuses, the engine records each event and completion, answers an
event that may wait as accepted and not started (with the reason), refuses an
event that may not wait, and evaluates again from the event loop. The model
lists the guards by their owners with what each answers now; `deferred`
counts the evaluations held back and `guardReason` keeps the last reason.

## Revisions

Three counters say what changed: `structure` (elements and the rule base),
`state` (the marking) and `attrs` (the elements' attributes, which views
read, such as a robot's footprint). An attribute change raises only `attrs`.
`DesMirror` reads the model again on a structure change, only the attributes
on an attribute change, and the marking on a state change.

## Takeover

The port object `qtraDes` under the application object holds the engine. A
module whose header carries a higher engine version installs its engine
there: the old engine exports its state and hands over its modules'
callbacks, and the new one takes over every element whose owner is still
there, with its parts, counters and event log. The port stays while modules
come and go.

## Verbs

`Des::call(verb, arguments, hooks)` carries out one verb; through the
endpoint the request is `{"verb", "arguments", "as"}`. A registration belongs
to its owner and leaves with it.

| Verb | Arguments | What it does |
|---|---|---|
| `post` | `key`, `data` | An event on an input. Answers whether it was accepted and started, and what it lacks. |
| `complete` | `key`, `token`, `outcome` | A part of a job is complete. |
| `ask` | `what`, `key` | One answer: `has`, `idle`, `held`, `active`, `waiting`, `refusal` or `lacking`. |
| `revision` | | The `structure`, `state` and `attrs` revisions. |
| `level` | `key`, `on` | Sets a condition input. |
| `service` | `key`, `up`, `reason` | Puts a resource out of service or back in. |
| `withdraw` | `key`, `token` | Takes a waiting event back. |
| `batch` | `open` | Holds evaluation back while calls are grouped; the endpoint takes `{"calls": [...]}` instead. |
| `declare` | `kind`, `key`, `label`, `group`, `attrs`, and `givesWay`, `capacity` or `admit` | Registers a job, resource, input or output. |
| `rule` | `key`, `needs`, `marks`, `priority`, `group` | Registers one rule. |
| `rules` | `text`, `group` | Registers rules from text, with sets. |
| `overlay` | `source`, `document` | Replaces an overlay of rules by key; a rule set to null is left out. |
| `ruleFile` | `path` | Reads the rule file and follows it. |
| `policy` | `place` | A dispatching rule for the parts competing at a place (a module's callback). |
| `listen` | `events` | Hears notices: rule-file readings, and with `events` every controller event. |
| `attrs` | `key`, `attrs` | The owner replaces what it says about an element for a view. |
| `guard` | | Registers the owner's guard (a module's callback). |
| `forget` | | Removes everything the owner registered. |
| `model` | | The elements' declarations, the rule base, the matrices, the waits, the problems and the guards. |
| `marking` | `since` | The places' tokens and counters, the last step's vectors and the events after `since`. |
| `status` | | The model and the marking in one view, each resource with the jobs holding it. |
| `version` | | The engine's version and its verbs. |
| `export` | | The state a taking-over engine needs. |
| `retire` | | Stops the engine; the endpoint refuses it. |
