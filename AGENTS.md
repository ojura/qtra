# Working on qtra

These rules apply to every agent working in this repository: the lead session,
forks, subagents and teammates. Put them in every brief you write.

Each application has its own rules beside its code, and they apply to its
files in addition to these. The DJ booth's rules are in `booth/AGENTS.md`; read
them before working on any file in `booth/` or on the scene headers shared by
the booth and the cube demo (`include/demo/scene.h`, `text_fit.h` and
`registries.h`).

## Deploy into the running host

qtra exists to change a running application, so deploy a change into the
running host. Killing or relaunching the host to deploy is the exception, and
it needs a reason good enough to state in the report.

- A rebuilt module is loaded into the running host with
  `tools/agentctl.py reload`.
  Anything shared between modules must survive a reload of any one of them.
- A change to the host's own code (the core in `src/agent` and the
  application's units) is applied to the running host with
  `tools/agentctl.py patch --deliver`. The tool compiles the changed functions
  from the tree and binds them over the host's functions as one set (README,
  "Bringing the host's own code to the tree's version"). When the tool refuses
  a delivery, its answer says what would make the delivery possible, such as a
  conversion for a class whose layout changed while the host holds objects of
  that class. A host started again from its file runs that file's code, so
  after a restart the delivery is repeated or the file is rebuilt from the
  tree.
- The running host should not depend on a scratch development worktree. The
  host does not unload modules, so every file loaded by the host stays mapped
  until the host ends, and a file loaded from a development worktree keeps
  that worktree in use for as long as the host runs. Load each file needed by
  the host (a module, a delivery's module, a tracer, a probe) from a location
  that remains when the file's development worktree is removed. This is a
  guideline, and a good reason overrides it: give the reason in the report,
  and that worktree then stays until the host ends.
- qtra can replace any part of the running application, all of it if needed.
  When a live reload does not look feasible, say what blocks it and what would
  remove the block. When one module cannot be replaced alone, replace the set
  of modules that must change with it and hand their state over to the new
  generations; if the replacement needs tooling that does not exist yet, build
  it.
- The agent has two means of changing the host, and they work together:
  modules compiled and loaded while the host runs add new capabilities, and
  the agent's endpoint changes how the loaded code is connected. Design every
  part so that, while the host runs, the agent can read it, change its
  connections, extend it and take part in it.
- A new host process is started to recover a crashed host, or when a restart is
  decided for a stated reason. `tools/agentctl.py up` starts a host, attaches
  to a running one, and recovers from a crash by starting a new one; each
  application supplies only a manifest of its modules (README, "Bringing a set
  of modules up in a host").

## Look inside the running host

qtra's hot patching lets an agent add a printf, a counter or a timer to any
function of the running host whenever it needs one, and remove it again: the
replacement does the extra work and then continues into the original. A
snippet run in the host reads the state of any object at any moment. Use
patches and snippets to observe the host's behavior before you guess, restart
the host, or rebuild it with debug prints.

`patch_bind` accepts any function of the host or of a loaded module that
appears in that object's dynamic symbol table or its `.symtab`, local functions
included (`src/agent/patch_service.h`, `src/agent/elf_object.h`), and
`patch.entries` lists the redirected functions. When a function cannot be
redirected with a jump, `patch_bind` refuses it and says what is missing and
what would provide it. `patch_bind_trap` redirects most of those functions
with a single INT3, at the cost of a round trip through the kernel on each
call. It works only where the threads that enter the function do not block
SIGTRAP, because a thread that blocks SIGTRAP ends the process when it reaches
the trap (`include/agent/agent_abi.h`). Calls made by one loaded object to
another through a slot of its global offset table are redirected by
`patch_bind_slot` with a single store into the slot, without writing code. The
store redirects only that object's calls, and other callers still reach the
original function. When you need a function that is refused, close the gap in
the core.

## One source of truth for every fact

Each fact has one owner, and everything else reads it there: a module's
executor, its handover state, which generation is loaded, a rule in these
files. Avoid adding a second mechanism beside an existing one (a reload script
beside `agentctl reload`), copying a table or a constant into a tool, and
keeping a parallel record of information already held by the host. When a gap
appears, fix it in the owner of the fact.

## Improve qtra core where it falls short

qtra's core is the agent runtime (`src/agent`, `include/agent`) and the tools
that work with any application, such as `tools/agentctl.py` (with
`tools/compile_snippet.py`, the build oracle run by its `compile` command) and
`tools/private_display.py`. Everything else is an application of the core:

- the cube demo: `src/` outside `src/agent`, the `qt_runtime_cube` executable,
  its `cube_patch_*` modules, the modules in `snippets/` and the headers in
  `include/demo/`, among them the scene compositor (`scene.h`) shared by the
  cube's modules and the booth's stage;
- the DJ booth (the party): everything in `booth/`. The booth runs inside the
  cube's host.

Core code and core tools do not mention any application, including the cube.
`tests/test_core_names.py` fails when one of them does. The test lists the
core files that still mention an application, each with a note on what moving
the mention out of the core takes. When you work on one of those files, move
the mention out of the core and shorten the list.

- When application work reveals a gap in the core, such as a missing verb, a
  step that only one application's script performs, or a check that blocks a
  live change, close it in the core so that every application gets the fix. A
  workaround in an application's script or launcher is a second mechanism, and
  the next application would copy it.
- Keep application knowledge out of the core. The core provides mechanisms
  (loading, reloading, handover through the stash, host start and recovery); an
  application supplies data and policy (its modules and their requests, its
  state file, its acts and commands). Before adding something to the core,
  check that a second application would use it unchanged. When only one
  application would use it, the piece stays in that application, and the core
  gets a general mechanism that accepts such pieces: agentctl starts and
  recovers hosts, and each application supplies its manifest.
- When the core falls short of the goals stated here, the shortfall is a
  defect: fix it when you find it, in a worktree, with a test. Whether the
  defect predates your work does not matter, and review decides when a fix
  lands, not whether it is built. Report each gap and how you closed it; if
  something blocks a fix, say what blocks it and what removing the block
  takes.

## Fix the process, not the spot

When a flaw is pointed out, ask what produced it and change that, so that flaws
of the same class do not recur:

1. Move the rule into the shared code path used by every case.
2. Show the rule's outcome in status output, so that it can be observed.
3. Test the rule across every case.

Report the process change, not only the fix.

## No categorical negatives

Avoid "can't be done", "cannot", "impossible" and "no X can Y" as the
conclusion about a task unless the conclusion is proven, because such a claim
discourages anyone from attempting the task. State what blocks the task today,
what code or tooling would remove the block, and the cost of that work. Check
reports for such claims before sending them, and challenge such claims when
you relay another agent's report.

## Module code

- **Executors:** a module declares its required executor in its descriptor
  (`executor_utf8`, `docs/protocol.md`, "Module handover"); the host runs the
  module on that executor and refuses a request for another. A module that
  builds widgets declares `gui`: the `render` executor runs work inside the
  host's paint callback, and building widgets there corrupts the heap.
- **Handover:** a module hands its state to its next generation through the
  host's stash and marks its installed generation there
  (`include/agent/module_handover.h`); tools read both from the host.
- **Teardown:** a QObject's children are deleted after its own members. When
  the signals of an object's children reach the object's members, the object
  must disconnect those connections first in its destructor, and only the
  connections whose receiver is the object
  (`QObject::disconnect(self, nullptr, self, nullptr)`,
  `child->disconnect(self)`). A wildcard `disconnect()` also removes other
  objects' connections to the object's `destroyed()` signal, and registries
  and the index of shared objects rely on that signal to learn that the object
  is gone.
- **Module symbols:** every snippet module exports only the agent's entry
  points (`include/agent/agent_module.map`), so function-local statics in the
  headers included by a module are private to each module generation. State
  that must outlive a generation is kept in the host's stash or in QObject
  properties.
- **Shared classes:** an object used by several modules, such as a registry
  created by one module and found by name by the others, is reached through
  `qtra::join` (`include/agent/shared_object.h`), and its class contains
  `QTRA_SHARED_OBJECT` in its body. The build writes the identity of the
  class's code into each module, and when a shared class changes,
  `agentctl reload` and `up` reload every module that joins the class, all in
  one step. Change a shared class as freely as any other code, without giving
  its layout a version number by hand and without designing a change so that
  the layout stays the same.

## Tests

- Run tests on private displays (`tools/private_display.py`), not on the user's
  screen.
- Run test hosts with freed memory filled with a pattern, so that a teardown
  that touches destroyed memory fails inside the test. `child_environment` in
  `tools/private_display.py` enables the pattern for every private host
  unless a test passes `poison_freed=False`.
- Test hosts yield to the live ones (`tools/cpu_weight.py`, README, "Sharing
  the CPU with tests and builds"). `child_environment` and the private display
  run the test process as background work: in a scope of its own in the user
  manager's `background.slice`, on cores other than those kept for live hosts,
  and at niceness 10 (`TEST_NICENESS`), so every process started by the test
  process runs the same way. The test's hosts draw with 4 llvmpipe threads
  (`TEST_LLVMPIPE_THREADS`). Every process left in that scope ends with the test
  process, however the test process ends. The build oracle's cmake, ninja,
  compiler and linker runs are background work too. A host started or attached
  to by `agentctl up` runs as a live host: in a scope of its own with a high
  CPU weight, on the kept cores, with a short scheduler slice for each thread.
  Start test hosts and builds through these tools, not directly; run a build
  or a test run by hand through `python3 tools/cpu_weight.py run --`.
- Report a frame-rate measurement together with the load average at the time
  of the measurement; other agents' software-rendered test hosts load the
  machine heavily.
- Before a change lands, `python3 tools/landing_tests.py`, run in the change's
  worktree, builds the worktree's tree and runs the tests that the change
  needs, and the change lands only when they pass. Each ctest test states in
  its labels the paths it checks (`test_covers` in `CMakeLists.txt`), and the
  tool runs the static source checks for every change, every test that
  covers a changed path, and every test when a changed path is outside every
  test's coverage. A new test states its coverage where it is registered;
  agents do not choose suites by hand for a landing. `--list` prints the
  selection and the reason for each test.

## Agents working together

- **Worktrees:** do multi-commit work in a worktree of your own, rebase onto
  `master`, and land by `git merge --ff-only` from the main checkout. Commit in
  your worktree and not through the main checkout's shared index, because a
  commit there takes other sessions' staged entries with it. Push when the user
  asks. Remove a worktree when its commits are on `master`. A running host
  should not depend on a worktree ("Deploy into the running host"); when a
  host does, for a stated reason, that worktree stays until the host ends.
  The same holds for a build tree made for a rollout or a delivery, a tree
  other than the trees of the checkout's configure presets: remove it once
  its work is on `master` and no running host has files from it loaded.
  `agentctl up` lists such trees that no running process uses under
  `unusedBuildTrees` in its report.
- **Landing commands stop on failure:** run them without pipes and check each
  step before the next, so that a refused fast-forward stops the sequence
  before a later step removes the worktree that holds the only copy of the
  commits.
- **One live step at a time:** a step that changes the running host or the
  party service waits for the lead's go, and the lead gives it when no other
  live step is in progress.
- **Checks in a live procedure:** each check is one of two kinds. When a check
  on the host's state after a load, install, write or release fails, the
  procedure goes into recovery. When a precondition of the next write fails (a
  planner's answer, a file's hash, an entry that must exist), the procedure
  does not write, keeps what is verified, and reports. A target of a live write
  is confirmed beforehand by the tool that will perform the write, such as the
  patch service's `check` action, not by a weaker rule of the procedure's own.
  A procedure that compares a reading with an earlier one states which fields
  may differ and why.
- **Landing order follows readiness:** each change lands when the tests chosen
  by `tools/landing_tests.py` pass, and later changes rebase onto it. Avoid making one agent wait for
  another's landing, unless there is a good reason for it.
- **Waits:** keep each wait under about 270 s, whether in a foreground command,
  a background task or for another agent, because the prompt cache expires
  after 5 minutes. Wait for a long suite in steps.
- **Coordination:** the lead decides coordination questions (who fixes what,
  landing order, interim versus structural fixes) and reports the decision.
  Questions to the user are for product decisions and actions with real risk.
