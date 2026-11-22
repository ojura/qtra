# Working on qtra

These rules apply to every agent working in this repository: the lead session,
forks, subagents and teammates. Put them in every brief you write.

An application keeps its own rules beside its code, and they apply on top of
these to its files. The DJ booth's are in `booth/AGENTS.md`; read them before
working on any file in `booth/` or on the scene headers the booth shares with
the cube demo (`include/demo/scene.h`, `text_fit.h` and `registries.h`).

## Deploy into the running host

qtra exists to change a running application, so deploy a change into the
running host. Killing or relaunching the host to deploy is the exception, and
it takes a reason good enough to state in the report.

- A rebuilt module goes into the running host with `tools/agentctl.py reload`.
  Anything shared between modules must survive a reload of any one of them.
- A change to the host's own code (the core in `src/agent` and the
  application's units) goes into the running host with
  `tools/agentctl.py patch --deliver`, which compiles the changed functions
  from the tree and binds them over the host's as one set (README, "Bringing
  the host's own code to the tree's version"). When the tool refuses a
  delivery, its answer says what would supply it, such as a conversion for a
  class the host holds objects of whose layout changed. A host started again
  from its file runs that file's code, so after a restart the delivery is
  repeated or the file is rebuilt from the tree.
- The running host should not be bound to a scratch development worktree. The
  host never unloads a module, so it keeps every file it loaded mapped until it
  ends, and a file loaded from a development worktree keeps that worktree in
  use for the host's whole life. Load what the host needs (a module, a
  delivery's module, a tracer, a probe) from a place that stays when the
  worktree it was developed in is removed. This is a guideline, and a good
  reason overrides it: say the reason in the report, and that worktree then
  stays until the host ends.
- qtra can replace any part of the running application, all of it if needed.
  When a live reload looks out of reach, say what blocks it and what would
  supply it. When one module cannot be replaced alone, replace the set together
  with its state carried over, and build the tooling that was missing on the
  way.
- The agent's two levers work together: modules compiled and loaded live bring
  new capabilities, and the agent's endpoint rewires what is loaded. Design so
  that the agent can read, rewire, extend and take part in everything while it
  runs.
- A new host process is started to recover a crashed host, or when a restart is
  decided for a stated reason. Host start, attach and recovery are
  `tools/agentctl.py up`, with each application supplying only a manifest of
  its modules (README, "Bringing a set of modules up in a host").

## Look inside the running host

qtra's hot patching lets an agent put a printf, a counter or a timer into any
function of the running host, whenever it needs one, and take it out again: the
replacement does the extra work and continues into the original. A snippet run
in the host reads any object's state at any moment. Use them to see what the
host does before you guess, restart it, or rebuild it with debug prints.

`patch_bind` takes any function of the host or of a loaded module that its
dynamic symbol table or its `.symtab` names, local ones included
(`src/agent/patch_service.h`, `src/agent/elf_object.h`), and `patch.entries`
shows what is redirected. A function the host cannot redirect with a jump is
refused with what is missing for it and what would supply it; `patch_bind_trap`
redirects most of those by one INT3, at a kernel round trip per call, and only
where the threads that enter the function do not block SIGTRAP, since such a
thread ends the process on the trap (`include/agent/agent_abi.h`). The calls
one loaded object makes to another through a slot of its global offset table
are redirected by `patch_bind_slot`, one store with no code written, which
reaches that object's calls and not every caller's. When you need a function
that is refused, close the gap in the core.

## One source of truth for every fact

Each fact has one owner, and everything else reads it there: a module's
executor, its handover state, which generation is loaded, a rule in these
files. Avoid adding a second mechanism beside an existing one (a reload script
beside `agentctl reload`), copying a table or a constant into a tool, and
keeping a parallel record of what the host already knows. When a gap appears,
fix it in the owner of the fact.

## Improve qtra core where it falls short

qtra's core is the agent runtime (`src/agent`, `include/agent`) and the tools
that work with any application, such as `tools/agentctl.py` (with the build
oracle its `compile` command runs, `tools/compile_snippet.py`) and
`tools/private_display.py`. Everything else is an application of it:

- the cube demo: `src/` outside `src/agent`, the `qt_runtime_cube` executable,
  its `cube_patch_*` modules, the modules in `snippets/` and the headers in
  `include/demo/`, among them the scene compositor (`scene.h`) that the cube's
  modules and the booth's stage share;
- the DJ booth (the party), which runs inside the cube's host: everything in
  `booth/`.

Core code and core tools name no application, the cube included.
`tests/test_core_names.py` fails when one does; its list of the core files that
still do says what moving each name out takes. Move it when you work there, and
shorten the list.

- When application work runs into a gap in the core, such as a missing verb, a
  step that only one application's script performs, or a check that blocks a
  live change, close it in the core so every application gets it. A workaround
  in an application's script or launcher is a second mechanism, and the next
  application would copy it.
- Keep application knowledge out of the core. The core provides mechanisms
  (loading, reloading, handover through the stash, host start and recovery); an
  application supplies data and policy (its modules and their requests, its
  state file, its acts and commands). Before adding something to the core,
  check that a second application would use it unchanged. When only one
  application would, that application keeps the piece, and the core gets the
  general mechanism it plugs into: agentctl starts and recovers hosts, and each
  application supplies its manifest.
- A place where the core falls short of the goals stated here is a defect to
  fix when you find it, in a worktree, with a test. Whether it predates your
  work does not matter, and review decides when a fix lands, not whether it is
  built. Report each gap you found and how you closed it; if something blocks
  the fix, say what, and what removing it takes.

## Fix the process, not the spot

When a flaw is pointed out, ask what produced it and change that, so the whole
class does not recur:

1. Move the rule into the shared code every case goes through.
2. Expose the rule's outcome in status, where it can be observed.
3. Test it across every case.

Report the process change, not only the fix.

## No categorical negatives

Avoid "can't be done", "cannot", "impossible" and "no X can Y" as a conclusion
unless it is proven; such a claim closes the road to doing it. State what
blocks it today, what code or tooling would remove the block, and what that
costs. Check reports for such claims before sending them, and challenge them in
reports you relay.

## Module code

- **Executors:** a module declares the executor it needs in its descriptor
  (`executor_utf8`, `docs/protocol.md`, "Module handover"); the host runs it
  there and refuses another. A module that builds widgets declares `gui`:
  building them inside the host's paint callback, under `render`, corrupts the
  heap.
- **Handover:** a module hands its state to its next generation through the
  host's stash and marks its installed generation there
  (`include/agent/module_handover.h`); tools read both from the host.
- **Teardown:** a QObject's children are deleted after its own members. An
  object whose children's signals reach its members must cut those connections
  first in its destructor, and only those whose receiver is the object
  (`QObject::disconnect(self, nullptr, self, nullptr)`,
  `child->disconnect(self)`): a wildcard `disconnect()` also cuts other
  objects' connections to its `destroyed()` signal, by which registries and the
  index of shared objects learn that it is gone.
- **Module symbols:** every snippet module exports only the agent's entry
  points (`include/agent/agent_module.map`), so function-local statics in the
  headers it includes are private to each module generation. State that must
  outlive a generation goes through the host's stash or QObject properties.
- **Shared classes:** an object that several modules use, such as a registry
  one module creates and the others find by name, is reached through
  `qtra::join` (`include/agent/shared_object.h`), whose class states
  `QTRA_SHARED_OBJECT`. The build writes the identity of the class's code into
  each module, and `agentctl reload` and `up` reload every module that joins a
  changed class together, so change a shared class as freely as any other code,
  without numbering its layout by hand or shaping a change around keeping it.

## Tests

- Run tests on private displays (`tools/private_display.py`), not on the user's
  screen.
- Run test hosts with freed memory filled with a pattern, so a teardown that
  touches destroyed memory fails inside the test. `child_environment` in
  `tools/private_display.py` sets it for every private host, unless a test
  passes `poison_freed=False`.
- Test hosts yield to the live ones (`tools/cpu_weight.py`, README, "Sharing
  the CPU with tests and builds"). `child_environment` and the private display
  make the test process background work: a scope of its own in the user
  manager's `background.slice`, off the cores kept for live hosts, at niceness
  10, so everything it starts runs the same way, and its hosts draw with 4
  llvmpipe threads (`TEST_NICENESS`, `TEST_LLVMPIPE_THREADS`). Everything left
  in that scope ends with the test process, however it ends. The build
  oracle's cmake, ninja, compiler and linker runs are background work too, and
  a host `agentctl up` starts or attaches to is a live host: a scope of its
  own with a high CPU weight, on the kept cores, each thread with a short
  slice. Start test hosts and builds through these, not beside them; run a
  build or a test run by hand through `python3 tools/cpu_weight.py run --`.
- Report a frame-rate measurement together with the load average it was taken
  at; other agents' software-rendered test hosts load the machine heavily.

## Agents working together

- **Worktrees:** do multi-commit work in a worktree of your own, rebase onto
  `master`, and land by `git merge --ff-only` from the main checkout. Commit in
  your worktree and not through the main checkout's shared index, where a
  commit takes other sessions' staged entries with it. Push when the user asks.
  Remove a worktree when its commits are on `master`. A running host should not
  be bound to one ("Deploy into the running host"); when one is, for a stated
  reason, that worktree stays until the host ends.
- **Landing commands stop on failure:** run them without pipes, each step
  checked before the next, so a refused fast-forward stops the chain instead of
  letting a later step remove the worktree that holds the only copy.
- **One live step at a time:** a step that changes the running host or the
  party service waits for the lead's go, which the lead gives when no other
  live step is in progress.
- **Checks in a live procedure:** each check is one of two kinds. A check on
  the host's state after a load, install, write or release fails into recovery.
  A precondition of the next write (a planner's answer, a file's hash, an entry
  that must exist) fails into writing nothing, keeping what is verified, and
  reporting. A target of a live write is confirmed beforehand by the tool that
  will perform the write, such as the patch service's `check` action, not by a
  weaker rule of the procedure's own. A comparison with an earlier reading says
  which fields may differ and why.
- **Landing order is readiness:** each change lands when its own tests pass,
  and later ones rebase onto it. Avoid making one agent wait for another's
  landing, unless there is a good reason for it.
- **Waits:** keep each wait under about 270 s, whether in a foreground command,
  a background task or for another agent, because the prompt cache expires
  after 5 minutes. Wait for a long suite in steps.
- **Coordination:** the lead decides coordination questions (who fixes what,
  landing order, interim versus structural fixes) and reports the decision.
  Questions to the user are for product decisions and actions with real risk.
