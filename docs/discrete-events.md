# Discrete-event controller

This controller runs inside the qtra host for an application. Its engine decides
which jobs start and which shared resources are released, and the application's
modules perform the jobs and report what happened as events. The engine
evaluates rules that are stored as data, and the agent can read and change them
while the host runs. A newer engine can replace the engine in the running host
and adopt the replaced engine's whole state. Through the controller's endpoint,
a program on the agent's socket can use the same verbs as a module, with the
exceptions listed in [The agent's endpoint](#the-agents-endpoint).

This document is written for any application. The party's stage and dance
(`booth/`) are the first application that uses the controller:
`booth/docs/stage.md` describes the party display, and
`booth/docs/controller.md` describes how the stage and the dance use the
controller. [Example: the captions](#example-the-captions) computes two steps
of the equations below for one of the party's subsystems.

## Where the code is

| Part | File |
| --- | --- |
| The engine `DesMachine`, its interface `DesEngine` and `DesHooks`, the port `Des`, the rule notation (`desParse`, `desExpand`, `desRules`), the field tables (`desJobFields()` and the others) and the read model `DesMirror` | `include/agent/discrete_events.h`, namespace `qtra` |
| The agent's endpoint, built as the module `agent_snippet_des` | `src/agent/modules/des_endpoint.cpp` |
| The selftest, run by ctest as `discrete-events` | `tests/discrete_events_selftest.cpp` |

The rest of this document refers to the controller's code by its classes, verbs
and objects, and this table gives the files that contain that code.

## Modules, elements and rules

The modules are the plant, the control-theory term for the system under control.
A module declares four kinds of element: jobs, the work performed by the module;
resources, shared with other modules; inputs, the events and conditions sensed
by the module; and outputs, the places where parts leave the model. It also
registers rules. Each rule lists its conditions, and the jobs to start, the
resources to release, the outputs to produce and the inputs to feed when it
fires. When a rule fires, the engine calls the module's callback to start a job
or to produce an output. When the job ends, the module reports its completion,
and the engine decides which rules fire next.

| Element | Declared with | In the model |
| --- | --- | --- |
| job | key, label, group, a `start` callback, an optional `finish` callback, `givesWay`, `finishOnDrain`, `completionInputs`, attributes | a place whose parts are in progress and then complete |
| resource | key, label, group, capacity, attributes | a place with idle units; rules take units and release them, and the resource's module can take the resource out of service |
| input | key, label, group, kind, attributes | a place where events wait, or a condition set by its module |
| output | key, label, group, a `produce` callback, attributes | the place where a part leaves the model |
| rule | key, `needs` (its conditions), `marks` (its consequences), priority | a row of `F` and a column of `S` |

A key identifies one element. A registration that would give a key to a second
element of another kind, or to a different owner, is refused. The refusal of an
owner conflict identifies the current owner, and the `problems` of the model and
of the status list the refusal. The same owner object can register a key of the
same kind again, and a key is free for any owner once its owner object has been
destroyed, so a new generation of a module can register its places again under
the same keys. When the same owner registers an existing element again, a job's
parts leave and the resources held by them return to idle, because the module
that registers the job again did not start them. An input's waiting events
leave. A resource keeps its counters and the units held by other modules' parts,
and an output keeps its count.

The label is the element's name in the application's language. Views show it,
and the answer to a post lists the labels of the elements still missing for the
event. The group is a name given by the owner to a set of its elements. The
attributes are a JSON object, set by the owner, with facts about the element
that are needed by a view and absent from the rest of the model, such as its
colour. The engine keeps the attributes without interpreting them and returns
them with the model. An owner replaces them with the `attrs` verb, and that verb
raises only the `attrs` revision ([Reading the controller every
frame](#reading-the-controller-every-frame)).

### The field tables

Each kind of element, and a part, has one table of its fields
(`desJobFields()`, `desResourceFields()`, `desInputFields()`,
`desOutputFields()`, `desRuleFields()`, `desPartFields()`). An entry gives the
field's JSON key, the struct member that holds the field, and the answers that
contain it:

- *declared* fields hold the values given at registration. They appear in the
  model and in the export, a takeover copies them, and the mirror reads them
  from the model.
- *computed* fields hold the values derived by the engine from the rule base.
  They appear only in the model, and the mirror reads them from there.
- *marked* fields hold the state. They appear in the marking and in the export,
  a takeover copies them, and the mirror reads them from the marking.

`model()`, `marking()`, `exported()`, the takeover and `DesMirror` all write and
read an element through its table, so a field added to a table appears in each
of them. A struct that lacks one of the members, such as the mirror's part,
omits that field. `DesRule::json()` writes a rule's own fields: its key,
label, group, needs, marks, priority, family, binding and change stamp.

## Formulation

The controller follows the matrix model of Lewis, Bogdan, Gürel and Pastravanu
(see [Sources](#sources)) and evaluates these equations in the or/and algebra:

```text
x̄   = F_v ⊗ v̄_c  ⊕  F_r ⊗ r̄_c  ⊕  F_u ⊗ ū  ⊕  F_D ⊗ ū_D      rule base
v_s = S_v ⊗ x                                               job start
r_s = S_r ⊗ x                                               resource release
y   = S_y ⊗ x                                               output
m(k+1) = m(k) + (Sᵀ − F)ᵀ x                                 marking
```

`⊗` is AND, `⊕` is OR, and an overbar is logical negation. For a logical matrix
`A` and vector `b`, `(A ⊗ b)_i = OR_j (a_ij AND b_j)`. Row `i` of the rule base
therefore sets `x_i` when every job among the rule's conditions is complete,
every resource among them is idle, every input among them is present and, if the
rule competes with another rule, the dispatcher has granted it.

The controller adds one product of its own, `S_u ⊗ x`, for the events fed to
inputs by firing rules ([Events fed by a rule](#events-fed-by-a-rule)).

| Symbol | Size | Meaning in this controller |
| --- | --- | --- |
| `x` | rules | 1 for a rule that fires in this step |
| `v_c` | jobs | 1 for a job with a complete part not yet taken by a rule |
| `r_c` | resources | 1 for a resource that is in service and has an idle unit |
| `u` | inputs | 1 for an event input with an event waiting, or a condition input that holds |
| `u_D` | rules in conflict | 1 for a rule in a conflict, if the dispatcher grants that rule in this step |
| `v_s` | jobs | 1 for a job started by a firing rule |
| `r_s` | resources | 1 for a resource released by a firing rule |
| `y` | outputs | 1 for an output produced by a firing rule |
| `S_u ⊗ x` | inputs | 1 for an input that receives an event from a firing rule |
| `F_v` | rules × jobs | `F_v(i,j) = 1`: rule `i` needs job `j` complete |
| `F_r` | rules × resources | `F_r(i,j) = 1`: rule `i` needs resource `j` idle, and takes a unit of it |
| `F_u` | rules × inputs | `F_u(i,j) = 1`: rule `i` needs input `j` |
| `F_D` | rules × rules in conflict | `F_D(i,d) = 1`: component `d` of `u_D` belongs to rule `i` |
| `S_v` | jobs × rules | `S_v(j,i) = 1`: rule `i` starts job `j` |
| `S_r` | resources × rules | `S_r(j,i) = 1`: rule `i` releases resource `j` |
| `S_y` | outputs × rules | `S_y(j,i) = 1`: rule `i` produces output `j` |
| `S_u` | inputs × rules | `S_u(j,i) = 1`: rule `i` feeds an event to input `j` |
| `m` | jobs and resources | the number of parts in each job place and of idle units of each resource |

In the marking equation `F = [F_v F_r]` and `S = [S_v; S_r]`, so `Sᵀ − F` is the
Petri net incidence matrix with a row per rule and a column per job or resource
place. The input places are outside `m`. An event enters its place when a module
posts it or a rule feeds it, and leaves when a rule takes it; a condition keeps
the value set by its module.

A step is one firing of `x`. Because `x` is a logical vector, a rule fires at
most once per step, and several rules fire in the same step when the dispatcher
can grant each of them its own tokens. A rule outside every conflict is not
given a column of `F_D`, and the dispatcher grants it whenever it is ready,
because only that rule reads its places. After a step the controller evaluates
again, and it continues while a rule fires or a job is asked to finish, for at
most 512 rounds per evaluation. After the whole step is in the marking, the
engine calls the modules' `start` and `produce` callbacks for the jobs started
and the outputs produced.

## Sources

The equations and terms come from two texts by Lewis, Bogdan and their
colleagues. The book by Bogdan, Lewis, Kovačić and Mireles was not available, so
the statements below are based on the paper and the patent alone.

- F. L. Lewis, S. Bogdan, A. Gürel, O. Pastravanu, "Analysis of Deadlocks and
  Circular Waits Using a Matrix Model for Discrete Event Systems", Proc. 36th
  IEEE Conference on Decision and Control, San Diego, December 1997. This
  document cites it as CDC 1997, with its equation and theorem numbers.
- F. L. Lewis, D. A. Tacconi, O. C. Pastravanu, A. Gürel, "Method and apparatus
  for testing and controlling a flexible manufacturing system", US patent
  6,185,469 B1, filed 11 May 1998, granted 6 February 2001, in the text
  published by Google Patents. This document cites it as the patent.
- S. Bogdan, F. L. Lewis, Z. Kovačić, J. Mireles, *Manufacturing Systems Control
  Design: A Matrix-Based Approach*, Springer, 2006. It was not read.

The controller takes these statements from them:

| Statement | Source and wording |
| --- | --- |
| The rule base `x̄ = F_v v̄_c + F_r r̄_c + F_u ū + F_D ū_D`, with job start `v_s = S_v x`, resource release `r_s = S_r x` and output `y = S_y x` | CDC 1997, equations 13 to 16; the patent, equations 1 to 4 (the patent's text renders 2 and 3 as `V_s = S_v x_1` and `R_S = S_r x_1`) |
| The overbar is logical negation; products are AND and sums are OR | CDC 1997: "The overbar in (13) denotes logical negation (e.g. so that jobs complete are denoted by 0). Finally, all matrix operations are defined to be in the or/and algebra." The patent: "the overbar means logical negation", "The bilinear products in equations (1)-(4) are logical AND operations and all additions either explicit or implied by component sums are logical OR operations." |
| A 1 in `v_c` is a complete job, a 1 in `r_c` an idle resource, and `x_i = 1` means every condition of rule `i` holds | CDC 1997: "Entries of 1 in vc, rc respectively indicate jobs complete and resources idle. A computed entry of xi = 1 in x indicates that all conditions required to fire rule i have been met." |
| `F_v(i,j) = 1` when job `j` is an immediate precursor of job `i`; `F_r(i,j) = 1` when resource `j` is required for job `i`; `S_v(i,j) = 1` when job `i` starts once `x_j` is set; `S_r(i,j) = 1` when resource `i` is released once `x_j` is set | CDC 1997, section 4, where each rule has the number of the job place fed by the rule. The patent indexes the rows by transition: "An entry of logic 1 in the (i,j) position of the Fv matrix indicates that job event-state j is a prerequisite for transition i of the PN." The controller indexes them by rule, as the patent does |
| `u_D` is a conflict-resolution input that selects which jobs start when several request the same shared resource | CDC 1997: "Input uD is a conflict resolution input that selects which jobs to initiate when there are simultaneous requests involving shared resources." |
| The marking equation `m(k+1) = m(k) + Wᵀ x(k+1)`, with the incidence matrix `W = O − I`; `F = [F_v F_r]`, `S = [S_v; S_r]` and `(A, X, F, Sᵀ)` is a Petri net | CDC 1997, equations 1, 2 and 19, Theorem 5. The patent writes the same equation as `m_k+1(s) = m_k(s) + [S − Fᵀ] x_k` (equation 5). The controller writes `(Sᵀ − F)ᵀ x`, and this expression equals both |
| A conflict is a step whose trial marking would go negative; it is resolved by assigning parts to dispatched states `u_D` through a matrix `F_D` chosen by priority rules for the plant | The patent: "A conflict occurs when the trial mk+1(s) contains negative components." "The dispatching step assigns work pieces affected by the conflict to dispatched event-states uD." "Variations exist for the priority rules that fix FD in real FMS's." |
| A job place is split into an in-state, occupied when the job starts, and an out-state, entered when the job is complete. The controller's two states of a job's parts, in progress and complete, come from this split | The patent: "the program 75 splits the j-th event-state into the two event-states called in- and out-event-states." "The in-state is occupied immediately when a job starts. A transition to the out-state is made in the program after the completion time for the job." |
| Resource `r_i` waits for `r_j` when its release is immediately preceded by the availability of `r_j`; the wait relation graph is `G_W = S_r F_r` in the or/and algebra; a circular wait is an elementary circuit of `G_W` | CDC 1997, section 2 and Theorem 7 (equation 22). Theorem 7 is stated for the class RFL1 |
| A circular blocking is a circular wait whose resources all stay unavailable for ever; critical siphons, critical subsystems and the MAXWIP limit `m(S_C̄) < m_0(C)` on the parts in the critical subsystem `S_C̄` of each circular wait `C` avoid circular blockings | CDC 1997, Definition 4, Theorems 1 to 4, equations 9 to 12. All are stated for reentrant flow lines of class RFL1 (Definition 1) under the assumptions of no preemption, mutual exclusion and hold while waiting |

Both texts write the rule base with `+` and juxtaposition and state that the
algebra is or/and; the code, its views and this document write `⊗` for AND and
`⊕` for OR. Tacconi and Lewis's 1997 simulation paper was not read. The patent
lists Tacconi as an inventor and describes the split into an in-state and an
out-state quoted above. The remaining conventions below are this controller's
own.

## Conventions of this controller

**Job places.** A job place holds parts in the patent's two states: in progress
(the module is performing the job) and complete (the module has reported the
completion, and the part waits for a rule to take it). `v_c` is 1 for a job with
a complete part. The patent's program moves a part to the out-state after a
fixed completion time; in this controller the module reports the completion as
an event and may add an outcome to the part's data.

**Resources.** A resource has a capacity, an idle count and an in-service flag.
`r_c` is 1 while the resource is in service and has an idle unit, so a resource
out of service reads 0 even while every unit is idle. Its module sets the flag
and gives a reason, and the controller includes that reason in its answers
about missing elements ([Inputs and events](#inputs-and-events)).

**Inputs.** An input is an event place of one of three kinds, or a condition;
[Inputs and events](#inputs-and-events) describes them. In Petri net terms, a
condition is a place connected by a read arc to each rule that reads it. A read
arc acts as a self-loop, and the paper's class RFL1 does not allow self-loops:
Definition 1, item 1, excludes a place that is both an input and an output of
one transition.

**Parts.** A token is a part with a number and data. The part keeps both from
the input that created it until it leaves by an output. It also records the
resources taken by the rules that moved it and not yet released, and the
conditions read by those rules. When a rule takes several tokens, the resulting
part keeps the number of the first token taken: the rule takes from the job
places among its conditions before the event inputs, and from each group in the
order of the rule's conditions. The data of the other tokens is added to the
part's data, and where two tokens have the same key, the value from the token
taken later is kept. When a rule starts several jobs, the first job on its
right side receives the part with its held resources, and each other job
receives a copy of the part with an empty list of held resources.

**Events fed by a rule.** When an event input is on a rule's right side, the
rule feeds that input: when the rule fires, a new event enters the input with
the data `{"cause": <the rule's key>, "part": <the number of the part moved by
the rule>}`. The event starts a new part, and that part does not inherit the
other part's data, resources or conditions. The engine does not feed a
condition from a rule's right side; the model lists such a condition in the
rule's `missing`.

**Releases belong to parts.** A rule releases a resource only if the part moved
by its firing holds that resource. A release in `S_r` of a resource not held by
the part leaves the idle count unchanged and is counted as a stray release
(`strayReleases`).

**Returns outside `r_s`.** A resource returns to idle without a rule's release
in three cases, and each return is logged as a `returned` event and counted in
`returnedResources`:

1. A module leaves while parts are in its jobs. The resources held by those
   parts return, because the rules that would have released them were removed
   with the module. The same happens when a newer engine adopts the state of
   the installed one and a job's owner has been destroyed in the meantime.
2. A job is registered again under its key. Its parts leave, because the module
   that registers it did not start them, and the resources held by them return.
3. A rule that does not start a job ends the part's path, and every resource
   still held by the part returns.

When the module that owns a resource leaves, the parts of other modules that
held the resource remove it from their lists of held resources. A module that
registers the resource again starts it with every unit idle.

**Conflicts.** Rules that read the same job place, resource or event input are
in conflict, and each of them has a component of `u_D`. The dispatcher chooses
among them before the step fires, so the trial marking never goes negative.
[Conflicts and dispatching](#conflicts-and-dispatching) describes the
dispatcher.

**No preemption.** The controller does not take a resource from a job. A job
that can end early declares a `finish` callback. The engine asks such a job to
finish when a condition read by the rules that moved its part stops holding,
and, if the job also declares that it gives way, when a rule lacks only a
resource held by its part. The job ends and reports its completion, and the rule
that takes the completed part releases the resource through `r_s`. [Giving
way](#giving-way) describes this in detail.

**Deadlock.** The controller prevents deadlock through the structure of the rule
base: it excludes a rule that would close a circular wait among the resources.
[Deadlock](#deadlock) describes the check.

**Module lifetime.** Each element, rule, dispatching rule, listener and guard
belongs to the owner object given with its registration. It is removed when
that object is destroyed or when its module calls `removeOwner` (the `forget`
verb). Events waiting in a departing module's inputs are removed with the
inputs. The overlays' rules stay in force and wait for the missing elements.

**Nested evaluations and batches.** A module may post an event or report a
completion from inside a job's `start`. The controller then evaluates the rule
base again at once, in a nested evaluation, and this is safe because the engine
calls `start` only after the whole step is in the marking. Nesting deeper than
24 levels moves the evaluation to the next turn of the event loop and is counted
in `depthLimited`. Several events that belong to one moment, such as a job's
completion and the event that reports how the job ended, are posted inside a
`Des::Together` block (the `batch` verb) and evaluated together when the block
closes. While a batch is open, every evaluation waits until it closes,
whichever module posts. Everything runs on the GUI thread, and the engine
refuses a verb called from another thread.

## Conflicts and dispatching

The controller computes the conflicts from the rule base in force. Two rules are
in conflict when both read the same job place, the same resource or the same
event input. Condition inputs do not count, because a rule that reads a
condition does not take it. Only resolved rules are counted ([Rules the engine
excludes](#rules-the-engine-excludes)). Each rule in a conflict gets its own
column of `F_D`, so `F_D` has a 1 in that rule's row and column and zeros
elsewhere. The model gives each rule's column in `dispatch`, and -1 for a rule
outside every conflict.

In each step the dispatcher first finds the ready rules: those whose rows of
`F_v`, `F_r` and `F_u` are satisfied by the marking. It orders them by priority,
higher first. Among rules of equal priority, the rule whose oldest token in a
job place or an event input arrived first comes first. A token gets its arrival
number when it enters its place: when an event is posted or fed, when a job
reports its completion, and when a rule moves the part to its next place. The
dispatcher then examines the ordered rules in turn and grants a rule when the
remaining marking still contains a complete part in every job place among its
conditions and a waiting event in every event input among them, each not taken
by an earlier grant, and an idle unit of every resource among them. A resource
out of service counts as having every unit taken. `u_D` is 1 for each granted
rule in a conflict, and `x` is 1 for each ready rule granted by the dispatcher.
Rules that fire in one step therefore never take the same token, or more units
of a resource than are idle.

A place can have a dispatching rule of its own (`setPolicy`, the `policy` verb).
The dispatching rule is a callback. When at least two ready rules read the
place, the engine calls it with the place's oldest token and the candidate
rules, each as `{rule, needs, marks}`, and the callback returns the index of the
rule that takes the token, or -1 to keep the order. In that step only the chosen
rule may take from the place, and only the oldest token. Because the callback
sees each candidate's elements, it can choose by element, for example the rule
that needs a given resource, and its choice still works after an overlay renames
the rules.

## Example: the captions

The caption subsystem is small enough to show its matrices in full: it has one
job, one resource, three inputs, one output and three rules. The stage registers
its rules in this order:

```text
caption.cue:    cue ⊗ band → caption [1]
caption.aside:  aside ⊗ awake ⊗ band → caption
caption.end:    caption → band, captions
```

When the subsystem is registered alone, in the stage's order, the engine builds
the matrices below. Their columns follow the order of registration: the inputs
are `awake`, `cue` and `aside`, and the rules are `caption.cue`,
`caption.aside` and `caption.end`.

```text
            F_v        F_r       F_u                  F_D
            caption    band      awake  cue  aside    cue  aside
caption.cue    0         1         0     1     0       1     0
caption.aside  0         1         1     0     1       0     1
caption.end    1         0         0     0     0       0     0

            caption.cue  caption.aside  caption.end
S_v caption      1             1             0
S_r band         0             0             1
S_y captions     0             0             1
```

`caption.cue` and `caption.aside` both need the band, so each has a column of
`F_D`. `caption.end` is the only rule that reads the `caption` job, so it is not
given a column. `S_u` is all zeros, because these rules do not feed an input.

A cue from the party service arrives while the band is idle and the scene is
awake: `v_c = (0)`, `r_c = (1)`, `u = (1, 1, 0)`. Then `v̄_c = (1)`,
`r̄_c = (0)`, `ū = (0, 0, 1)`, and

```text
F_v ⊗ v̄_c = (0, 0, 1)    caption.end lacks a complete caption
F_r ⊗ r̄_c = (0, 0, 0)    the band is idle
F_u ⊗ ū   = (0, 1, 0)    caption.aside lacks an aside event
```

Only `caption.cue` is ready. The dispatcher grants it, so `u_D = (1, 0)`,
`ū_D = (0, 1)` and `F_D ⊗ ū_D = (0, 1, 0)`. The OR of the four terms is
`x̄ = (0, 1, 1)`, so `x = (1, 0, 0)`: `v_s = S_v ⊗ x = (1)` starts the caption,
`r_s = (0)` and `y = (0)`. The marking changes by the first row of `Sᵀ − F`,
the row of `caption.cue`: the caption job gains a part and the band loses its
idle unit. The cue event leaves its input place.

When the caption's reading time has passed, the stage reports the job complete:
`v_c = (1)`, `r_c = (0)`, `u = (1, 0, 0)`. Now `F_v ⊗ v̄_c = (0, 0, 0)`,
`F_r ⊗ r̄_c = (1, 1, 0)` and `F_u ⊗ ū = (1, 1, 0)`. Only `caption.end` is ready.
Neither rule in the conflict is granted, so `u_D = (0, 0)` and
`F_D ⊗ ū_D = (1, 1, 0)`. `caption.end` is outside every conflict and does not
need a grant, so `x = (0, 0, 1)`: `r_s = (1)` releases the band and `y = (1)`
counts the caption as read.

If a cue and an aside had been posted together in one batch (one
`{"calls": [...]}` request through the endpoint), both rules would have been
ready. The dispatcher grants `caption.cue` first because of its priority. The
band's only unit is then taken, so the `u_D` component of `caption.aside` stays
0 and that rule does not fire: `x = (1, 0, 0)` and `u_D = (1, 0)`. The aside is
a `now` event, so when the evaluation ends without a rule taking it, it is
refused, and the `detail` of its `refused` entry in the event log gives
`traka natpisa`, the band's label, as the missing element. On its own, the stage
does not post the two together, because it posts an aside only when the aside's
rule can fire at once.

The engine reports the matrices and vectors above in `model` and in
`marking.vectors`, before and after each step, when the subsystem is registered
on its own.

## Deadlock

### The controller's wait relation

Whenever the structure changes (a registration, a module leaving, an overlay),
the controller computes, for each job, the resources still held by a part while
it is in that job. For each rule that starts a job, it takes the resources held
by the parts in the job places among the rule's conditions, adds the resources
taken by the rule and removes those released by it, and it records the result
as held in the first job started by the rule. The controller repeats this over
all rules until the result stops changing, and so obtains a relation from jobs
to resources.

From this relation the controller derives a wait relation among resources:
resource `a` waits for resource `b` when a rule needs `b` idle together with a
complete part in a job whose part holds `a`. A circuit in this relation is a
circular wait. If the relation has a circuit, the controller excludes the most
recently changed rule among those that contribute an arc to the circuit, builds
the matrices again, and repeats until the relation is acyclic.

A rule gets a new change stamp when it is registered, or set by an overlay,
with a text that differs from the last text recorded for its key. A rule
registered again with the same text, for example by a new generation of its
module, keeps its stamp. Between rules with equal stamps, the rule later in the
rule base is excluded. The rule base's order is the order of the model's
`rules` array: the modules' rules in the order of their first registration,
then the overlays' rules under new keys. A rule registered again, and a rule
replaced by an overlay, keep their place in it. So when an overlay replaces an
early rule and closes a circuit with a later rule, the overlay's own rule is
excluded, and when a new generation of a module registers the same rules
unchanged, the same rule as before is excluded.

The controller does this whichever registration completes the circuit, for
example when the last registration is a resource of a second module. An excluded
rule returns automatically when a later change breaks its circuit, for example
when the module whose rule completed the circuit leaves. When the excluded rule
was the only rule in force that takes a job's complete parts, and those parts
would hold resources, the rule that starts the job is excluded as well ([Rules
the engine excludes](#rules-the-engine-excludes)). `addRule` and `addRules`
return the reason when a rule registered by them is excluded. In every case the
model lists the circuit in `circularWaits` and the reason in `problems`, and the
status adds the reasons as `refusedRules`.

### The paper's G_W

The model also reports `G_W = S_r ⊗ F_r` as `matrices.Gw`, the paper's wait
relation graph (CDC 1997, Theorem 7): `a` waits for `b` when some rule releases
`a` and needs `b`. An arc of `G_W` is also an arc of the controller's relation
when the resource released by the rule is held by the part arriving from one of
the job places among the rule's conditions. The controller's relation has more
arcs: it also contains the arcs of a part that holds a resource across several
jobs and takes another resource in the meantime.

### Avoidance by limiting work in progress

The paper avoids circular blocking by limiting the number of parts in each
critical subsystem (the MAXWIP limit, CDC 1997, Theorem 3). The controller
prevents circular waits instead: it keeps its wait relation acyclic, and a limit
on the parts in a critical subsystem has an effect only where a circular wait
exists. With avoidance, a rule base could keep a circular wait and still run,
and prevention does not allow that. Avoidance takes three pieces of work:

1. keeping the rules that close circuits in the rule base;
2. computing the critical siphon and the critical subsystem of each circular
   wait, from the circuits already provided by the engine's wait relation;
3. a dispatcher check that refuses a grant that would raise the number of parts
   in a critical subsystem to the limit.

What prevents avoidance today is the theory: the paper's theorems are stated for
reentrant flow lines of class RFL1, and a net with condition inputs (read arcs)
or with parts that hold a resource across several jobs is outside that class.
For such nets it would first have to be proven that the limit avoids circular
blocking. The party's net is outside RFL1 for both reasons: its scene and
transport conditions are read arcs, and a delivery robot holds its robot
resource across its arrive, tell and leave jobs.

## Giving way

The controller does not take a resource from a job. When a round of evaluation
ends with every rule blocked, the controller finds the rules that have a
complete part in each of their job places and every input present, and that lack
only resources that are in service but busy. For each such resource, the
controller asks a job to finish when the job has declared that it gives way and
its part in progress holds the resource. Each part is asked once. The job ends
and reports its completion, the rule that takes the completed part releases the
resource, and the waiting rule can then fire in the same evaluation.

When a condition input stops holding, every job that can end early is asked to
finish if a rule that moved its part in progress read that condition, whether or
not the job gives way.

The model gives each job `endsEarly` (true when the job has a `finish` callback)
and `givesWay` (true when the job also ends early for a waiting rule). A job
declared with `givesWay` but without a `finish` callback shows
`givesWay: false`.

## Inputs and events

An input has one of four kinds. In `DesInput` the kind is the member `kind`,
and the `declare` verb takes the kind's name as `admit`:

| `admit` | `DesInput::Kind` | What happens to a post |
| --- | --- | --- |
| `queue` | `Queue` (0) | The event waits in its place, in order, until a rule takes it. |
| `now` | `Now` (1) | The event is refused unless a rule takes it in the same evaluation; the answer and the event log list the missing elements. |
| `latest` | `Latest` (2) | A newer event replaces the event still waiting and gets that event's arrival number. |
| `condition` | `Condition` (3) | A condition is not an event: its module sets its `on` value (`setLevel`, the `level` verb), and rules read it without taking it. A post to it is refused. |

An event waits while its rule lacks an element, a condition included, and only
a `now` event is refused because of a missing element. The answer to a post
(`DesOffer`, the `post` verb) contains these fields:

- `accepted`: the event entered its place, or has already left it through a
  rule;
- `started`: a rule took the event in the same evaluation;
- `lacking`: the labels of the elements missing for the best-placed rule that
  reads the input: resources that are busy or out of service, conditions that do
  not hold, and jobs without a complete part. A rule that can fire is best
  placed, then a rule that only waits for busy resources or complete jobs, then
  a rule that lacks a resource out of service or a condition. When several rules
  are equally well placed and each lacks different elements, `lacking` lists the
  missing elements of all of them and `anyOf` is true: the event waits until any
  one of those rules can fire;
- `down`: a missing element depends on an action of a module, because a resource
  is out of service or a condition does not hold;
- `reason`: the explanation set by its module for a resource out of service,
  the guard's reason while a guard defers evaluation, or the drain's reason
  while posts are paused;
- `holders`: for each busy resource in `lacking`, the labels of the jobs whose
  parts hold it.

An event posted to an input that is not registered, or to a condition, is
refused, and the answer gives the input's key in `lacking`. The `ask` verb with
`what: "lacking"` (`Des::lack`) gives the same information for an input without
posting to it. A module can remove a waiting event with `withdraw`, for example
a cue that expired while it waited. Inside a batch, the answer to a post
reports only that the event was accepted into the batch; the event's outcome is
in the event log once the batch closes, and a `now` event that was not taken is
refused then.

### Events fed by a rule

A rule's right side can contain an event input, and the rule then feeds an event
to that input, as described in [the
conventions](#conventions-of-this-controller). The fed event waits, is refused
or replaces another event according to its input's kind, like a posted event,
and a rule of another module can take it in the same evaluation. In this way one
module's sequence of jobs can continue in another module: the party stage's
countdown finale feeds the dance's confetti input. A rule that feeds an input
and needs only events, conditions and resources is checked for circuits of
inputs that feed one another ([Rules the engine
excludes](#rules-the-engine-excludes)).

## Guards

A module whose callbacks must not run at some moments, such as inside the
application's paint, registers a guard: a callback that returns the reason why
evaluation must wait, or an empty string when evaluation may proceed. While a
guard refuses, the engine does not call any module callback. It records each
event and completion, accepts a `queue` or `latest` event without starting it
(the answer gives the guard's reason), refuses a `now` event with the guard's
reason, and tries the evaluation again from the event loop every 10 ms until
every guard allows it.

The model lists the guards, each with its owner's object name and its current
answer. In the marking, `deferred` counts the times evaluation was deferred,
and `guardReason` is the current answer of the first refusing guard (empty when
every guard allows evaluation). While evaluation is deferred, `held` gives the
time the deferral started, its duration, the owner of the guard that defers it
and the reason. `lastRefusal` keeps the last reason given by any guard, with its
time.

## The rule base as data

### Notation

A rule is text:

```text
key: conditions → consequences [priority]
```

A name on the left refers to a job that must be complete, a resource that must
be idle or an input that must be present. A name on the right refers to a job to
start, a resource to release, an output to produce or an input to feed. The
engine finds each name's element among the registered elements. Names are
separated by `⊗` or `&` on the left and by commas on the right (either separator
is read on either side), `->` is read as `→`, and the optional priority is an
integer in brackets at the end, 0 when it is missing; the dispatcher grants the
higher priority first. A name consists of ASCII letters, digits and `_ . / -`. A
rule needs at least one condition, and its right side may be empty. For example:

```text
begin: cue ⊗ band → show
end:   show → band, shown
```

A block of rules (`addRules`, the `rules` verb) has one rule to a line, `#`
starts a comment, and `R = a b c` defines a set. In a rule, `{R}` is replaced by
each value of `R` in turn, so the block

```text
R = left right
pick.{R}: order ⊗ arm.{R} → move.{R}
```

produces the rules `pick.left` and `pick.right`. A rule with two sets is
expanded for every combination. Each expanded rule keeps its `family`, the key
as written (`pick.{R}`), and its `binding`, the value taken by each set
(`{"R": "left"}`). A set belongs to the block or the overlay document that
defines it.

The model gives each rule's `text` in the same notation, for example
`cue ⊗ band → show [1]`.

### Where rules come from

The rule base in force is built from two kinds of declaration:

- **The modules' rules.** Each module registers its rules with its elements, as
  text (`addRules`, the `rules` verb) or as an object (`addRule`, the `rule`
  verb). The rules are removed with their owner.
- **Overlays.** Each source that sets an overlay has one. An overlay is a
  document like this one:

  ```json
  {"sets": {"R": ["left", "right"]},
   "rules": {"key": "conditions → consequences", "other": null}}
  ```

  A rule under an existing key replaces the rule with that key. The replacement
  keeps that rule's place in the rule base, and its label and group unless it
  gives its own. A rule under a new key is added, and a key whose value is
  `null` disables its rule. A key with a set disables or replaces every
  expansion. Overlays stay in force while modules are loaded, reloaded and
  removed, and an overlay's rule that refers to an element not yet registered
  waits for that element.

The engine applies the modules' rules first, and then the overlays, in the order
of each source's first overlay: a later source's rule replaces an earlier
source's rule, and a later `null` disables a rule set before it. A source that
removes its overlay and then sets one again is applied last.

An overlay can be set in three ways:

- the `overlay` verb, with a `source` (`agent` when it is missing) and the
  document;
- the rule file (`useRuleFile`, the `ruleFile` verb): the engine reads the file
  as the overlay of the source `file`, at once and again 150 ms after the file
  or its directory changes. The directory is watched because editors often
  replace the file. A missing file counts as an empty overlay. A file whose
  content is not a JSON object is an error, and the overlay in force stays. The
  engine keeps watching while modules are reloaded and when a newer engine
  adopts its state. Listeners (`onRuleFile`, the `listen` verb) receive the
  result of each reading that differs from the reading before;
- the requests of an application that use one of these two, such as the party
  stage's run request: its `rules` and `sets` set the agent's overlay.

An overlay is applied whole or not at all. An edit with an error is not applied,
and the source's previous overlay stays in force. An empty document removes the
source's overlay, and the rules replaced or disabled by it are restored.

### Rules the engine excludes

The engine excludes four kinds of rule from the rule base, and gives the reason
for each. The engine's problem text for such a rule begins with "<key> is left
out".

| Rule | Reason |
| --- | --- |
| A rule that needs only conditions and resources | Something has to happen for a rule to fire: a job completes or an event arrives. If conditions and idle resources alone could fire a rule, it would fire again in every evaluation. |
| A rule that would close a circular wait among the resources | See [Deadlock](#deadlock). The most recently changed rule on the circuit is excluded. |
| Among rules that need only events, conditions and resources, the most recently changed rule on a circuit of inputs that feed one another | Such events would fire one another without end, because each rule on the circuit fires as soon as the rule before it feeds its input. |
| A rule that brings parts holding resources into a job whose parts are not taken by any rule in force | The parts would keep those resources, and every rule that needs them would wait permanently. This happens when the rule that takes the job's parts is excluded for one of the reasons above, disabled by an overlay, or removed with its module. While the rule is excluded, its events wait and do not take resources. |

An excluded rule stays in the model with its key, its text, `refused: true`,
`resolved: false` and the reason in `why`. Its row of `F` and its column of `S`
are zeros, and the dispatcher does not count it in a conflict. The reasons are
listed in the model's `problems` and the status's `refusedRules`. When complete
parts are in a job whose parts are not taken by any rule in force, the model's
`problems` also reports the job, the number of those parts and the resources
they hold.

A rule that refers to an unregistered element is in force and waits for it. A
missing element among its conditions makes the rule unresolved
(`resolved: false`), and the dispatcher skips unresolved rules. Its row of `F`
and its column of `S` contain the elements that exist. A missing element on its
right side does not stop it: the rule fires and marks the elements that exist.
The rule's `missing` lists the missing names from both sides.

### The answer to an edit

The `overlay` verb answers with `applied`, `errors` and `notes`. `errors` are
the reasons why the edit was not applied, such as a rule without an arrow.
`notes` report the source's own rules excluded by the engine, the source's own
rules that refer to unregistered elements, and every other rule excluded because
of the edit, whoever owns it. The model's `problems` lists every excluded rule,
including the rules excluded before the edit. Each reading of the rule file
gives its listeners the same fields.

## The engine behind a port

The controller is shared by the agent and by the modules that register with
it, so it has to keep running while any one module is reloaded, and a change to
its own code has to be deployed into the running host as well (see `AGENTS.md`,
"Deploy into the running host"). One design rule meets both
requirements: only the engine depends on the engine's memory layout.

- **The port.** `Des` is a QObject child of the application object, with the
  object name `qtraDes`. `Des::acquire()` finds the port or creates it, and
  installs the engine compiled into the calling module when that engine is newer
  than the installed one. `Des::find()` only finds the port, and it does not
  create a port or install an engine. The port's `qtraDesEngine` property holds
  the installed engine, and `qtraDesEngineVersion` holds its version. The
  engine's code has a digest (`DesMachine::codeDigest`), and
  `tests/test_engine_identity.py` checks the digest against the header.
  `Des::engineDigest()` reads the digest from the installed engine's `version`
  reply, and the result is empty for an engine of version 4 or older. When a
  module's engine has the installed version but another digest, the module runs
  against the installed engine, and `acquire()` records the mismatch in the
  port's `qtraDesEngineMismatches` property; the endpoint reports that property.
  Every module, whichever version of the header was used to build it, finds the
  same port object, and the port outlives every module and every window.
- **The engine.** `DesMachine` is the engine. A module reaches it through the
  two virtual functions of `DesEngine`: `call(verb, arguments, hooks)` for every
  verb, and `hooksInto` when a newer engine replaces the installed one. `call`
  takes a verb, a JSON object and a pointer to a `DesHooks`, the struct of
  callbacks passed with a registration: its owner, `start`, `finish`,
  `produce`, `choose`, `notify` and `refuse`. The layout of `DesHooks` is fixed
  ([What stays fixed and what can be
  added](#what-stays-fixed-and-what-can-be-added)). The port's member functions
  (`addJob`, `post`, `complete` and the rest) are inline wrappers that build the
  JSON object and call `call`, and each module contains its own compiled copy
  of them.
- **Takeover.** A module built from a header with a higher `DesMachine::version`
  than the installed engine's installs its own engine when it acquires the port.
  `DesMachine::install` asks the installed engine for all of its callbacks
  (`hooksInto`) and for its whole state (the `export` verb), and passes both to
  the new engine (`adopt`). It then retires the old engine, sets the port's
  engine property to the new engine and evaluates the rule base once; the
  retired engine stops acting and deletes itself. The new engine adopts the
  marking with every part in progress, complete or waiting, the held resources,
  the conditions and out-of-service flags, the clock, the counters and the event
  log, the drain's paused state, the jobs asked to finish, the registration
  problems, the modules' declared rules, the overlays and the watched rule file,
  the attributes, and the callbacks of every job, output, dispatching rule,
  listener and guard. An engine of version 3 or older exports the attributes in
  one map by key, and the takeover reads that map too. An element whose owner
  has been destroyed in the meantime is not adopted, and the resources held by
  its parts return to idle.
- **Forced install.** `DesMachine::install` can also be called for an engine
  that is not newer, and the endpoint's `{"install": true}` does that ([The
  agent's endpoint](#the-agents-endpoint)).

The engine's version and its `never` time stamp are enumerators, not static data
members. An enumerator is a value without a symbol, so each module reads the
version of its own header however the module was built. A static member would be
a symbol, and it would be private to each module only as long as the module
exports just its entry points ([README](../README.md#runtime-native-snippets)).
A module linked without that export map would read the copy in the first loaded
module, and with it an older engine's version.

The code of the installed engine, and of every callback passed in by a module,
is part of a module's file. The host does not unload modules
([README](../README.md#project-aware-on-demand-compilation)), so that code stays
valid for as long as the port refers to it.

### What stays fixed and what can be added

Three things stay fixed, because modules built at different times rely on them:

- the two virtual functions of `DesEngine`, `call` and `hooksInto`, in that
  order: every module calls the installed engine through them;
- the layout of `DesHooks`: `size` first, then the fields that exist now. A
  later field goes at the end, and `size` gives the size of the caller's
  `DesHooks` in bytes, so an engine with a longer `DesHooks` reads a later field
  only when the caller's `size` covers it;
- the meaning of every verb already defined, and of its arguments and answer
  fields.

New verbs, new fields in the arguments and answers, and new fields at the end of
`DesHooks` can be added. The `version` verb lists the verbs understood by the
installed engine.

### Reading the controller every frame

`DesMirror` is a read model for code that reads the controller often, such as a
view drawn in every frame. `refresh(des)` asks for the `revision`, and the
revision has three counters: `structure` changes with every registration,
removal and overlay, `state` with every change of the marking, and `attrs` with
every change of an element's attributes; a change of attributes leaves the other
two unchanged. The mirror reads the `model` again when `structure` changed,
reads only the elements' attributes from the model when only `attrs` changed
(`attrsRevision()`), and reads the `marking`, with the events after its newest
stored event, when `state` or `structure` changed. Between refreshes it returns
plain vectors and the matrices from memory.

## Draining the controller

The `drain` verb with `action: "pause"` makes the engine reject new `post`
requests, including those from internal timers and commands. A rejected post is
not given a token, and both its input's refusal count and the drain's `rejected`
count increase. `resume` admits posts again and does not replay the rejected
ones.

An event accepted before the pause remains in its input. During the pause, rules
still take such events and complete parts, but a condition alone does not start
new work. `complete` still accepts an active part's token. If a job declares
`completionInputs`, its completion may supply one of those inputs (the
`continuation` argument of `complete`) in the same operation. A second
completion of the same token is refused before an event is posted to the input,
so it does not supply the input again.

A perpetual job can declare `finishOnDrain` when its finish callback stops the
job safely and completes its part. While the pause lasts, each evaluation asks
every active part of such a job to finish, once per part, and calls the finish
callback before it evaluates the rules; the pause itself starts an evaluation.
`drain` reports `drained` only when every job and input is empty, every
resource is fully idle, and evaluation is not pending, running, deferred by a
guard or inside a batch. A part that waits for an unavailable condition or
resource remains in its place and keeps `drained` false; the drain does not
discard it.

## Verbs

`Des::call(verb, arguments, hooks)` runs one verb; through the endpoint the
request is `{"verb", "arguments", "as"}`. A registration belongs to its owner
object and is removed with it. The endpoint reuses each client's
`desClient:<name>` object across requests and endpoint reloads. A module's rules
also belong to their owner. Overlays are edits of the rule base by a source, and
they stay in force while modules are loaded, reloaded and removed.

| Verb | Arguments | Effect |
|---|---|---|
| `post` | `key`, `data` | Posts an event to an input. The answer says whether the event was accepted and started, and lists the missing elements. |
| `complete` | `key`, `token`, `outcome`, `continuation` | Completes one active part. The completion may also supply one of the job's declared `completionInputs`. |
| `drain` | `action` | `pause` rejects new posts without queuing them. `status` reports active, completed and waiting parts, held resources and rejected posts. `resume` admits posts again. |
| `ask` | `what`, `key` | Answers one question, chosen by `what`: `has`, `idle`, `held`, `active`, `waiting`, `refusal` or `lacking`. |
| `revision` | | Returns the `structure`, `state` and `attrs` revisions. |
| `level` | `key`, `on` | Sets a condition input. |
| `service` | `key`, `up`, `reason` | Sets whether a resource is in service, with the reason when it is not. |
| `withdraw` | `key`, `token` | Removes a waiting event. |
| `batch` | `open` | Defers evaluation while calls are grouped; the endpoint takes `{"calls": [...]}` instead. |
| `declare` | `kind`, `key`, `label`, `group`, `attrs`, and `givesWay`, `finishOnDrain` and `completionInputs` for a job, `capacity` for a resource or `admit` for an input | Registers a job, resource, input or output. |
| `rule` | `key`, `needs`, `marks`, `priority`, `group` | Registers one rule. |
| `rules` | `text`, `group` | Registers rules from text, with sets. |
| `overlay` | `source`, `document` | Sets the source's overlay: its rules replace rules by key, and a key set to null disables its rule. |
| `ruleFile` | `path` | Reads the rule file and watches it for changes. |
| `policy` | `place` | Sets a place's dispatching rule (a module's callback). |
| `listen` | `events` | Registers a listener for notices: rule-file readings and, with `events`, every controller event. |
| `attrs` | `key`, `attrs` | Replaces the attributes of one of the owner's elements. |
| `guard` | | Registers the owner's guard (a module's callback). |
| `forget` | | Removes every registration of the owner. |
| `model` | | Returns the elements' declarations, the rule base, the matrices, the waits, the problems and the guards. |
| `marking` | `since` | Returns the places' tokens and counters, the last step's vectors and the events after `since`. |
| `status` | | Returns the model and the marking in one view, with the jobs that hold each resource. |
| `version` | | Returns the engine's version, its digest and its verbs. |
| `export` | | Returns the state needed by a newer engine that adopts it. |
| `retire` | | Stops the engine; the endpoint refuses it. |

## Reading a running controller

Three verbs read the controller, and each answer is plain JSON.

- **`model`**, the structure: `engine`, `structure`, `attrs` (the attributes
  revision), the arrays `jobs`, `resources`, `inputs`, `outputs` and `rules`,
  the matrices, `waits` (the arcs of the controller's wait relation, as pairs of
  resource keys), `circularWaits`, `problems`, `overlays` (each source with its
  rules and, in `off`, the keys disabled by it), `ruleFile` and `guards`. Every
  element has `key`, `label`, `group` and `attrs`. A job also has `givesWay`,
  `finishOnDrain`, `completionInputs` and `endsEarly`, a resource `capacity`,
  and an input `admit`, the name of its kind (`queue`, `now`, `latest` or
  `condition`). A rule has `key`, `label`, `group`, `text`, `needs`, `marks`,
  `priority`, `family`, `binding`, `changed` (its change stamp), `source` (empty
  for a module's rule, otherwise the overlay's source), `resolved`, `refused`,
  `why`, `missing`, `dispatch`, and the indices of the elements in its `needs`
  and `marks` (`needJobs`, `needResources`, `needInputs`, `startJobs`,
  `releaseResources`, `emitOutputs`, `feedInputs`).
- **`marking`**, the state, with each place in the order of the model's arrays:
  a job's parts `active` and `done`, a resource's `idle`, `up` and `reason`, an
  input's `on` and `waiting`, an output's `count` and a rule's `fired`, with
  their counters and the time stamps of their last changes; the last step's
  `vectors` (`vc`, `rc`, `u`, `uD`, `x`, `vs`, `rs`, `y`, `fed` as strings of 0
  and 1, and `firedAt`); `events`; `problems`; the guard fields described in
  [Guards](#guards); and the counters `state`, `steps`, `tokens`,
  `depthLimited`, `returnedResources` and `strayReleases`.
- **`status`**, for people and agents: the model, with each element's state from
  the marking added to its object, each resource with the labels of the jobs
  whose parts hold it (`holders`), the counters, the vectors, the event log and
  `refusedRules`.

The matrices are `Fv`, `Fr`, `Fu`, `FD`, `Sv`, `Sr`, `Sy`, `Su` and `Gw`, each
as `rows`, `columns` and `cells`, a list of rows written as strings of 0 and 1.
Rows and columns follow the order of the model's arrays: `Fv` has a row per rule
and a column per job, `Sv` a row per job and a column per rule, and so on. A
part is `{id, data, since, turn, holds, conditions, asked}`.

Time stamps are milliseconds on the engine's clock, and the clock continues
across takeovers. A time stamp for something that has not happened yet is
`never`, -2305843009213693952. The event log keeps up to 128 events and drops
the oldest 32 when it is full. An event has `sequence`, `at`, `kind`, `key`,
`label`, `token` and `detail`. The kinds are `input`, `refused` (its `detail`
gives the missing elements, or the reason of the guard or the drain), `fired`,
`started`, `completed`, `released`, `output`, `askedToFinish`, `returned`,
`added` and `removed`.

## The agent's endpoint

The endpoint module gives a program on the agent's socket the verbs available to
a module, with the exceptions listed below. It must run under the `gui`
executor. A request is

```json
{"verb": "...", "arguments": {...}, "as": "name"}
```

and the reply is the engine's answer. `as` is the client's name, and it is
`agent` when it is missing. `{"calls": [...]}` sends several requests, and the
engine evaluates them together in one batch; the reply is `{"answers": [...]}`,
with one answer per call. A bare `batch` is refused, because a batch kept open
between requests would defer every evaluation if its client stopped sending
requests. A client's registrations belong to a child object of the port with
the object name `desClient:<name>`, so they stay when the endpoint module is
released or reloaded, and `{"verb": "forget", "as": "name"}` removes them. A
request without a verb, `calls` or `install` reports the installed engine
(`engine`, `engineDigest`), a description of each module whose engine has the
installed version and another digest (`engineMismatches`), the registered
clients (`clients`) and the verbs accepted by the endpoint (`verbs`).

The endpoint passes every verb to the engine unchanged, with these exceptions:

- `declare`, `rule`, `rules`, `attrs` and `listen` are given the client's owner
  object, and the endpoint creates that object on the client's first such
  request. `declare` also gets the endpoint's callbacks for a client's job or
  output, and `listen` gets the endpoint's callback that emits the notices on
  the socket. Every other verb is given the client's object when it exists;
- `forget` removes the client's registrations and deletes its object;
- a `complete` that succeeds also ends the part's lease;
- `policy`, `retire` and `batch` are refused. `retire` would leave the
  controller without an engine, and `install` replaces the engine with a
  successor instead. For `batch`, see above; for `policy`, see [Dispatching
  rules from a client](#dispatching-rules-from-a-client).

So a client can read and change the rule base, post any input, report any job's
completion, set conditions and take resources out of service, as a module can.

### Loading the endpoint and sending requests

```sh
python3 tools/agentctl.py compile src/agent/modules/des_endpoint.cpp
python3 tools/agentctl.py --socket "$SOCKET" snippet build/release/agent_snippet_des.so \
  --executor gui --request '{"verb": "version"}'
```

An application usually lists the endpoint in its manifest, so `agentctl up`
loads it, and `agentctl run --name 'discrete-event controller endpoint'` then
finds the installed generation.

The reply's `loaded.moduleId` is the module's ID. Later requests go to the
loaded module, so that every request reaches the same endpoint and its clients:

```sh
python3 tools/agentctl.py --socket "$SOCKET" call snippet.run \
  --params '{"moduleId": "ID", "executor": "gui", "request": {"verb": "status"}}'
python3 tools/agentctl.py --socket "$SOCKET" wait OPERATION_ID
```

### A client's jobs

A job declared by a client is performed by that client. The `declare` arguments
take two fields that only the endpoint reads: `endsEarly` (true gives the job a
`finish` callback) and `leaseMs` (30000 when missing, at least 500). The
endpoint emits these events on the agent's socket:

| Event | When | Data |
| --- | --- | --- |
| `des.start` | a rule starts the client's job | `as`, `job`, `part` (`id`, `data`, `holds`) |
| `des.finish` | the job, declared with `endsEarly`, is asked to finish | `as`, `job`, `part` |
| `des.timeout` | a part's lease expired | `as`, `job`, `part` |
| `des.output` | a rule produces the client's output | `as`, `output`, `part` |
| `des.event` | any controller event, for a client that listens with `events: true` | the event's fields, with `notice: "event"` |
| `des.ruleFile` | a reading of the rule file that differs from the one before, for every listening client | `notice`, `applied`, `errors`, `notes` |

The client reports the completion with `{"verb": "complete", "arguments":
{"key": job, "token": part.id, "outcome": {...}}}`. When the client does not
complete a part within its lease, the endpoint completes it with the outcome
`{"timedOut": true}` and emits `des.timeout`, so a client that has stopped
responding does not keep the application's resources. A client receives these
events by subscribing on the socket ([protocol](protocol.md),
`event.subscribe`), for example with `python3 tools/agentctl.py --socket
"$SOCKET" events --prefix des.`.

### Forced install

`{"install": true}` installs the engine compiled into the endpoint module,
whatever the installed version is, even when the endpoint's engine is older; the
installed engine passes its state and every module's callbacks to the new one.
The reply has `installed` (the new engine's version), `replaced` (the old
engine's version) and `status` (the number of jobs, resources, inputs, outputs
and rules after the takeover, and the `problems`). When the same request also
has a verb or `calls`, `answer` holds their reply from the new engine.

### Dispatching rules from a client

The endpoint refuses `policy` because the engine calls a dispatching rule inside
the evaluation and uses its answer at once, while a client on the agent socket
answers in a later request. Until one of the two additions below is made, a
client orders its rules with priorities. Each addition needs only a new verb or
new fields, and the port allows those without a change to its fixed parts:

- the engine evaluates a dispatching rule given as data, such as "the candidate
  that needs the element whose key is in the part's field X". This needs an
  evaluator in the engine and a small notation for the choices;
- the endpoint keeps a dispatching rule for the client, as a table updated by
  the client through requests, and answers the engine's callback from that
  table. This needs a format for the table, and code in the endpoint that stores
  and updates it.

## Changing a running controller

- **Rules.** Set an overlay with the `overlay` verb, or edit the rule file
  chosen by the application; [The rule base as data](#the-rule-base-as-data)
  describes how edits are applied and the fields of their answers. A client can
  also register rules of its own with `rules`; they belong to the client and are
  removed with it.
- **Elements and jobs.** A client declares elements with `declare` and performs
  its jobs as described in [A client's jobs](#a-clients-jobs). Its rules can use
  the application's resources and inputs, and the application's rules can use
  the client's.
- **The engine.** Change the engine's code in the header, raise
  `DesMachine::version`, set `DesMachine::codeDigest` to the digest given by
  `tests/test_engine_identity.py`, rebuild the endpoint module and load it as a
  new generation with `{"install": true}`:

  ```sh
  python3 tools/agentctl.py compile src/agent/modules/des_endpoint.cpp
  python3 tools/agentctl.py --socket "$SOCKET" reload build/release/agent_snippet_des.so \
    --executor gui --request '{"install": true}'
  ```

  `agentctl.py reload` is described in [the
  README](../README.md#editing-a-loaded-snippet-without-restarting). The modules
  keep running, and their callbacks move to the new engine. When the new
  endpoint generation's engine has a higher version, the generation installs it
  as soon as it acquires the port; `install` forces the installation when the
  version was not raised. The clients' registrations stay under the port while
  the endpoint is reloaded, and the new generation finds them. A module of the
  application that is rebuilt with a newer header also installs the newer engine
  when it is reloaded.

## Tests

```sh
cmake --build build/release --target discrete_events_selftest
ctest --test-dir build/release -R discrete-events --output-on-failure
```

The selftest runs without a display, and each case uses an object of its own in
place of the application object, so every case starts from an empty model. It
checks the or/and algebra; the rule notation, its sets and its errors; one part
through one job and one resource, with every matrix and the `x`, `v_s`, `r_s`
and `y` of both steps; two rules competing for one resource, granted to the
higher priority and, at equal priority, to the event that arrived first; the
four kinds of input; a part that holds one resource while it waits for another,
with the wait relation; a circular wait completed by a second module, the rules
excluded because of it, the first module's jobs running meanwhile, and the
problems that clear when the second module leaves; jobs that give way, and a
place's dispatching rule that chooses by element and still works after an
overlay renames the rules; a countdown cut short, a finale whose rule feeds the
confetti's input in the same evaluation, and an event posted from inside a job's
start; a job that ends when its condition drops, and one that does not give way
to a waiting part; the overlay replacing, adding and disabling rules while parts
are in progress, a bad edit that leaves the rule base unchanged, the excluded
rules, and two sources applied in order; the rule file read when it is set and
again when it changes; a module that leaves with its job running, and a new
generation that registers its places again; a newer engine that adopts the state
of a running one with a part in progress, a waiting event and an overlay; the
marking equation in a net with a resource of capacity 2, checked over 400 random
events after each event that caused exactly one step; and the status view.

Further cases check the registration problems and their codes; complete parts in
a job whose parts are not taken by any rule in force; the answers about the
elements missing for an input; a `latest` event that keeps the older event's
arrival number; a resource taken out of service while a job holds it;
`withdraw`; the change stamps that decide which rule of a circular wait is
excluded; a caller with a smaller `DesHooks`; owner conflicts; guards;
attributes; a takeover that keeps every field; the drain; an engine of version 4
without a digest; and random runs over a small application model of captions,
robots, photographs, a scene condition and a music module. Each run reloads
modules and checks the marking after every event. One case compares the verbs in
the table under "Verbs" with the engine's `version` reply.
