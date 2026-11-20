# Working on qtra

These rules apply to every agent working in this repository: the lead
session, forks, subagents and teammates. Put them in every brief you write.

## Deploy into the running host; never restart

qtra exists to change a running application. Never deploy by killing or
relaunching the stage host or the party service.

- A rebuilt module goes into the running host with `tools/agentctl.py reload`.
  Anything shared between modules must survive a reload of any one of them.
- qtra can replace any part of the running application, all of it if needed.
  "A live reload can't be done" is never an outcome. When one module cannot be
  replaced alone, replace the set together with its state carried over, and
  build the tooling that was missing on the way.
- The agent's two levers work together: modules compiled and loaded live bring
  new capabilities, and the agent's endpoint rewires what is loaded. Design so
  that the agent can read, rewire, extend and take part in everything while it
  runs.
- Starting a new host process is only for recovering a crashed host. Host
  start, attach and recovery belong in `tools/agentctl.py`, with each
  application supplying only a manifest of its modules; today the party's
  `tools/party_dj/launch.py start` still does it, and moves when agentctl has it.

## One source of truth for every fact

Each fact has one owner, and everything else reads it there: a module's
executor, its handover state, which generation is loaded, where an act draws
its sign, how text fits a box, a style rule. Never add a second mechanism beside
an existing one (a reload script beside `agentctl reload`), never copy a table
or a constant into a tool, and never keep a parallel record of what the host
already knows. When a gap appears, fix it in the owner of the fact.

## Improve qtra core where it falls short

qtra's core is the agent runtime (`src/agent`, `include/agent`) and the tools
that work with any application, such as `tools/agentctl.py`,
`tools/compile_snippet.py` and `tools/private_display.py`. Everything else is
an application of it:

- the cube demo: `src/` outside `src/agent`, the `qt_runtime_cube` executable,
  its `cube_patch_*` modules and the other modules in `snippets/`;
- the party, which runs inside the cube's host: `snippets/party_*.cpp`,
  `include/demo/`, `tools/party_dj/` and `tools/launch_party_stage.py`.

Core code and core tools name no application, the cube included. Where they
still do (`src/agent/module_manager.cpp`, the defaults of `agentctl.py`,
`compile_snippet.py` and `analyze_coverage.py`), move the name out into the
application when you work there.

- When application work runs into a gap in the core, such as a missing verb, a
  step that only one application's script performs, or a check that blocks a
  live change, close it in the core so every application gets it. A workaround
  in an application's script or launcher is a second mechanism, and the next
  application would copy it.
- Keep application knowledge out of the core. The core provides mechanisms
  (loading, reloading, handover through the stash, host start and recovery);
  an application supplies data and policy (its modules and their requests, its
  state file, its acts and commands). Before adding something to the core,
  check that a second application would use it unchanged. When only the party
  would, the party keeps that piece, and the core gets the general mechanism it
  plugs into: agentctl starts and recovers hosts, and the party supplies its
  manifest.
- Report each core gap you found and how you closed it. When you leave one
  open, say what closing it would take.

## Fix the process, not the spot

When a flaw is pointed out, ask what produced it and change that, so the whole
class cannot recur:

1. Move the rule into the shared code every case goes through: fleet tags are
   placed against the bounds their robots drew, and every text box is fitted by
   `party_text::fit`.
2. Expose the rule's outcome in status, where it can be observed.
3. Test it across every act or case.

Report the process change, not only the fix.

## No categorical negatives

"Can't be done", "cannot", "impossible" and "no X can Y" are never a
conclusion; they close the road to doing it. State what blocks it today, what
code or tooling would remove the block, and what that costs. Check reports for
such claims before sending them, and challenge them in reports you relay.

## Module code

- **Executors:** stage and dance modules build widgets and must run under the
  `gui` executor. Running them under `render`, inside the cube's paint callback,
  corrupted the live host's heap.
- **Teardown:** a QObject's children are deleted after its own members. An
  object whose children's signals reach its members must cut those connections
  first in its destructor (`cutConnectionsInto` in `snippets/party_stage.cpp`).
- **Shared registries:** the scene, command and formation registries are named
  children of the host cube, one object per layout version
  (`include/demo/party_registry.h`). A layout change raises its layout number.
- **Module symbols:** every snippet module exports only the agent's entry points
  (`include/agent/agent_module.map`). Function-local statics in party headers
  are private to each module generation. State that must outlive a generation
  goes through the host's stash or QObject properties.

## Tests

- Run tests on private displays (`tools/private_display.py`), never on the
  user's screen. The stage fixture fills freed memory with a pattern by default
  (`poison_freed=True`), so a teardown that touches destroyed memory fails
  inside the test.
- Never send real playback or queue commands to Spotify; the user tests those.
- Report a frame-rate measurement together with the load average it was taken
  at; other agents' software-rendered test hosts load the machine heavily.

## Agents working together

- **Worktrees:** do multi-commit work in a worktree of your own, rebase onto
  `master`, and land by `git merge --ff-only` from the main checkout. Never
  commit through the shared index; never push unless the user asks.
- **Landing order is readiness:** each change lands when its own tests pass, and
  later ones rebase onto it. Never make one agent wait for another's landing.
- **Waits:** never wait more than about 270 s in one go, whether in a
  foreground command, a background task or for another agent. The prompt cache
  expires after 5 minutes. Wait for a long suite in steps.
- **Coordination:** the lead decides coordination questions (who fixes what,
  landing order, interim versus structural fixes) and reports the decision. Ask
  the user only about product decisions or actions with real risk.

## Stage and desk style

Elegant and playful, rich in meaning rather than decorative: no pills, no
eyebrow labels, no "·" separators, no italics, little emoji. A standalone name
tag under a scene actor is not a pill.
