# Runtime-agent protocol

The agent's protocol is newline-delimited UTF-8 JSON over an `AF_UNIX` socket
in the filesystem. The socket file has mode 0600, so only the user who runs the
host can connect to it. The host buffers at most 1 MiB of a client's
unprocessed input; when a client sends more, the host answers with
`request_too_large` and disconnects the client.

## Message forms

Request:

```json
{"id":1,"command":"hello","params":{}}
```

Success:

```json
{"id":1,"ok":true,"result":{"pid":4242}}
```

Failure:

```json
{"id":1,"ok":false,"error":{"code":"object_not_found","message":"..."}}
```

Event:

```json
{
  "event":"operation.finished",
  "sequence":"31",
  "monotonicNs":"918221044",
  "data":{"operationId":"4","outcome":"completed"}
}
```

IDs and counters that may exceed JavaScript's exact integer range are encoded
as decimal strings.

## Commands

### Process and discovery

- `hello`
- `help`
- `process.quit`
- `symbol.resolve {name, object, offset}` answers an address. Without `object`
  and `offset`, it looks up a dynamic symbol of that name, data or function.
  With either of them, or when that lookup fails, it looks up a function by the
  rule that `patch.release` applies to an entry (below).

### QObject and widgets

Object selectors use either `{objectName:"..."}` or `{id:"..."}`. A lookup by
name and `object.list` search the root object passed to the agent by the
application, and then every other child of the application object except the
agent and its children, the agent's server and sockets. `object.tree` without
a selector shows the root.

- `object.tree {selector?, maxDepth?}`
- `object.list`
- `object.describe {selector, includeValues?}`
- `object.get {selector, property}`
- `object.set {selector, property, value}`: a property not declared by the
  object's class is set as a dynamic property, and a null `value` removes that
  dynamic property
- `object.invoke {selector, method}`: invokes a method that takes no arguments
- `action.trigger {selector}`
- `widget.click {selector}`

### Events

- `event.subscribe {all, prefixes}`
- `event.history {afterSequence?, limit?, prefixes?}`

The server keeps every event published since it started, so `event.history`
can return the events published after any sequence number.
Sequence numbers start at 1 and rise. `agent.connected` takes a sequence number
but is not kept in the history, because only the connecting client receives
that event. One answer holds at most `limit` events, or 256 when the request
does not give a limit, and a client continues from the sequence number of the
last event received. The history grows by a few hundred bytes for each event
published and is kept until the process ends. `hello` reports it as
`eventHistory`: the number of events kept, the first and last sequence numbers,
and `bytes`, the length of their lines as published. To observe events that
arrive at a high rate, subscribe to them with `event.subscribe`.

`hello` also reports `operationsInProgress`: every snippet run and release that
has been scheduled and has not finished, with its `operationId`, `moduleId`,
module `name`, `entry` (`run` or `release`), `executor`, `target` (the object's
name, or null), `startedNs` and `runningMs`. The host keeps one record of these
operations (`RuntimeAgent::m_operationsInProgress`): `runSnippet` adds an
operation when it schedules it, and the host removes the operation when it
publishes the operation's `operation.finished` event.

The same request from the command line:

```bash
python3 tools/agentctl.py history --after 200 --limit 128 --prefix operation.
```

### Native modules and snippets

- `module.list`
- `snippet.load {path, acceptUnchecked?, acceptHeaders?}`
- `snippet.run {moduleId, executor?, target?, request}`: `executor` defaults to
  the one declared in the module's descriptor, and to `gui` when the descriptor
  does not declare one
- `snippet.release {moduleId, executor?, target?, request?}`
- `snippet.replace {pairs: [{outgoing, incoming}], apply?: bool}`

Executors:

- `gui`: queued on the main window;
- `object`: queued on the selected QObject;
- `render`: queued for the application's next OpenGL paint, with its context current
  (the cube demo's is `CubeWidget::paintGL()`).

`snippet.run` returns an operation ID at once, and the host reports completion
through `operation.finished` with kind `snippet`.

`snippet.release` calls the module's `release` entry point instead of `run`, and
reports through `operation.finished` with kind `snippetRelease`. For a module
that does not declare a `release` entry point, the host answers the request
with the error `no_release_declared`. That error means that the module does not
declare a release; a release that ran and failed is reported by `operation.finished`
with outcome `failed`, and a client has to be able to tell the two apart.

Executor and target are optional because the agent records where each module
ran, and a release has to run where its install ran. The executor comes from
the first of these sources that gives one, and `executorSource` in the answer
identifies the source: the module's declared executor (`declared`), the request
(`request`), the last successful run (`recorded`), and the last attempted run
(`attempted`). A request that gives an executor other than the declared one is
refused, as for `snippet.run`.

The last attempted run is used because a run that installs something and then
fails is not recorded as a success, although the installed state remains, and
only the attempt records where that state can be removed safely. Releasing
under a guessed executor is worse than not releasing: Qt requires
`removeEventFilter` to run on the watched object's thread and a timer to be
killed from its own thread, and it forbids deleting a QObject from another
thread. The host does not check thread affinity the way the scene snippets check
the GL context, so a wrong guess fails as a race inside the process, and the
failure is not reported.

A client should handle these errors separately:

| code | meaning |
|---|---|
| `no_release_declared` | the module does not have a release entry point |
| `no_recorded_executor` | the module has never been run, so it has not installed anything, and neither its descriptor nor the request gives an executor |
| `recorded_target_gone` | the module's last run, or its last attempted run, was on an object that has since been destroyed |

When both the module and the host have interface records, the host loads the
module only when the two records agree. The module's record describes the host
interface at the time the module was compiled, and the host's record describes
the host's own build. They agree when every header read in both compilations
has the same declarations in both. When
the host's record includes the toolchain, the compiler family and version, the
effective C++ ABI and the options that decide type layout must also be equal. A
host whose own record does not include the toolchain compares only a digest of
the layout options, and it does not compare the compiler version or the C++
ABI. `compile --host` reports in `interfaceAdmission` how it compared the
records. When both binaries have interface records, neither `acceptHeaders` nor
`acceptUnchecked` overrides a failed comparison of the layout or the toolchain.

A header counts as read in both compilations when both records refer to the
same file, by its place in the source tree or by its spelling in a source's
`#include`. `tools/module_interface.py` writes the records into both binaries,
and its docstring describes them; CMake's module targets and the build oracle
(`agentctl.py compile`) run it. The host reads a module's record from the
module's file before loading the module, so the host does not run any code of
a refused module, not even its static constructors.

The refusal lists the differing headers and gives the two ways to load the
module: build it against this host's interface with
`agentctl.py compile <source> --host <pid>` (the refusal gives the whole
command), or load it with `acceptHeaders`, the list of differing headers
accepted by the operator. The host then loads it only if every differing header
is on the list, and it refuses the module whenever the layout options differ. A
module without a record, or any module in a host without a record, is refused
unless `snippet.load` is given `acceptUnchecked: true`. `module.list` and
`snippet.load` report `admittedBy` (`interface`, `accepted` or `unchecked`),
`interfaceHeadersCompared` and `acceptedHeaders` for every module, and
`src/agent/module_admission.h` defines these three fields. `hello` reports the
running host's `buildId`.

`hello` also reports `builtFrom`, read from the host's own record. It holds
`commit`, the HEAD of the source tree when the host was recorded, and
`differsFromCommit`, the recorded files in the source tree whose content
differed from that commit's (empty when the host was built from the commit's
files as committed). `builtFrom` is null for a host recorded outside a git
checkout. The record also holds the git blob id of each translation unit
(`sourceBlobs`), and the build writes those blobs into the repository's object
database, so a tool can use that id to read a unit's exact text as it was when
the host was compiled, even when that text was never committed.

`module.list` reports `declaresRelease`, `declaredExecutor`, `hadSuccessfulRun`
and `hadAttemptedRun` for each snippet module. After a successful run it also
reports `lastExecutor` and `lastTargetAlive` (whether the object of that run
still exists). After any run that entered the module, it reports
`lastAttemptedExecutor` and `lastAttemptedTargetAlive`. The attempted fields
matter for a module whose runs failed: such a run may have installed something
before it failed, and a release of a module without a successful run takes its
executor and target from the attempt.

A module that joins objects shared between modules
(`include/agent/shared_object.h`) reports them under `shares`, one entry per
join, read from the host's index of shared objects (the application object's
child `qtraSharedObjects`). An entry holds the object's name (`object`), the
identity of the class's code as the module compiled it (`identity`), and
`split`, true when modules join that name at more than one identity. In two
cases a join has `problem` and does not count towards a split: when the module
was built without the step that writes the interface record, so its identity
was never written; and when another generation with the module's name holds
the installed mark (`<name>/installed`, see Module handover) while this
generation still holds its join, because its keeper outlived its release. The
interface record lists the same identities under `shares`
(`tools/module_interface.py`). `agentctl.py reload` and `up` read the index
with `object.tree` and reload together every module that joins a changed
object.

### Byte stash

- `stash.list`: the entries, the path of the stash file, and the keys of the
  entries that could not be read from it (`unreadable`)
- `stash.get {key}`: returns `key`, `base64`, `size`, `monotonicNs`,
  `moduleId`, `moduleName`, `persisted` and `restored`
- `stash.drop {key}`
- `stash.persist {path, restore}`: sets the path of the application's stash
  file

The host keeps opaque byte strings under keys chosen by the caller, and it does
not interpret them. A module that overwrites host state saves the original
here so that code written afterwards can restore it. A copy in the module's own
memory would be private to that module: a module exports only the agent's entry
points (`include/agent/agent_module.map`), and the host does not record where
such a copy is, so code written later does not know where to find it.

The key namespace is flat, because the stash exists for a repair module written
later, and keys scoped to the original module would exclude that repair module.
By convention a key is `<module-name>/<what>`.

An entry holds the original values replaced by the displacement in effect now,
and not the oldest values ever seen, so an install overwrites it. `stash_put`
takes an explicit overwrite flag and reports whether the key existed before.

While the host runs, entries outlive the module that wrote them, and only an
explicit drop removes one: `stash.drop` over the protocol, or `stash_drop` from
a module with the descriptor name of the entry's writer. A crash of the host
loses every entry that is not persisted (see "The stash file" below). A module
that checked its own restore would repeat the restore's mistakes, so the driver
decides when the original is dropped, and a faulty restore that corrupts the
state instead of restoring it does not also delete the only good copy.
Dropping an entry while its displacement is still in effect loses the
original: the module's release then reports that it could not restore, and
leaves the overwritten state as it is.

A module replays an entry only after checking that the displacement described
by the entry is still in effect. For the cube's displacement snippets
([cube-protocol.md](cube-protocol.md)), the check is that the face still holds
only zeros; when it does not, something else has changed the face since, and
replaying the entry would revert that change.

The host stamps each entry with its size, a monotonic timestamp, and both the id
and the descriptor name of the module that wrote it, so the record of the writer
does not depend on the writer reporting itself honestly.

The stamped name decides which modules may change an entry. `stash_put` with
overwrite set, `stash_drop` and `stash_persist` succeed when the stamped name
of the existing entry matches the caller's descriptor name, and answer -2 when
it does not, so a reloaded generation may replace its predecessor's entry and an
unrelated module may not. The rule compares names because a reload gives the
same source a new id. Reads are not restricted, so a module written later to
repair an earlier one can read the entries saved by the earlier one.

#### The stash file

An entry is kept in the host's memory and is lost when the host crashes, unless
its writer persists it: `stash_persist` (agent_abi.h) also keeps the entry in
the application's stash file. The application sets the file's path with
`stash.persist {path}`, and `agentctl up --stash-file` sends that request every
time it attaches. When `up` has just started the host, it also sends
`restore: true`, and the host then first restores the entries from the file.
Each readable entry is restored under its key and owner, with `restored` set and
`moduleId` 0, because its writer belonged to the previous process; an entry
that is already in the stash is kept as it is. An entry that cannot be read is
skipped, and its key is reported in the answer, in `hello`'s
`stash.unreadable`, in `stash.list` and in the host's log. A file that cannot
be read at all is reported by its path and kept beside the new file as
`<path>.unreadable`. The readable entries are restored even when others are
not.

The host writes a temporary file and renames it over the stash file, so a
crash leaves either the previous file or the new one. While persisted entries
change, it writes at most once every `RUNTIME_AGENT_STASH_WRITE_INTERVAL_MS`
(250 ms); it also writes at once when a release completes, and when it exits
cleanly. A crash therefore loses at most the changes made to persisted entries
in the last 250 ms before it.

### Module handover

These conventions let a tool replace any module with a rebuilt generation that
starts in its predecessor's state, and the tool does not need to know the
module.
`include/agent/module_handover.h` implements them for a Qt module.
`tools/agentctl.py reload` and `up` rely on them, and they also handle a module
that does not follow them.

- **Coordinated drawing replacement.** Load the exact candidate files, then
  send `snippet.replace` with the pairs of module IDs. Without `apply`, the host
  checks whether the set is ready while the outgoing modules continue to draw.
  With `apply: true`, it repeats every check and then selects the whole set in
  one call on the GUI thread between paints. Both modules of a pair must have
  been admitted by `interface` (`admittedBy`), and both must declare the same
  executor, other than `object`. The answer is `ready: false` with a reason when
  an outgoing ID is not the installed generation, when the two modules do not
  keep the same compiled runtime, when an ID of a pair does not refer to a
  loaded module or the two modules have different names, or when an operation
  is still in progress. When the set is selected, `applied` is true, and
  `unconfirmed` lists the incoming IDs that had not written their installed
  mark after selection; inspect those modules before you continue. Runs and
  releases sent to the new generation use the runtime that stays live. A release
  of a superseded generation leaves that runtime as it is. `module.list` reports
  `retainedRuntime` and, for a selected generation, the `runtimePath` of the
  implementation that still owns its objects and shared joins.

  A module supports this replacement by using
  `include/agent/drawing_generation.h`. Its stateless draw routine goes in one translation unit marked
  `QTRA_DRAWING_UNIT`, and the other units hold the runtime and the data passed
  to the draw routine. The build records an identity computed from the compiled
  objects of those other units, without their debug information, and from the
  identities of the shared objects, and `snippet.replace` requires the outgoing
  and the incoming module to have the same identity. An LTO build leaves the
  identity empty, because link-time optimization can move drawing code into a
  retained caller, so such a module is replaced by releasing the old generation
  first (`agentctl.py reload --release-first`). Loading a candidate does not
  install it. To cancel before publication, leave the loaded candidate
  unselected; the outgoing runtime keeps handling input.
- **Executor.** A module declares its executor in its descriptor,
  `executor_utf8` (`include/agent/agent_abi.h`). The host runs and releases the
  module there when a request does not give an executor, refuses a request that
  gives another executor with `wrong_executor`, and reports the declaration in
  `module.list` as `declaredExecutor`. `src/agent/declared_executor.h` defines
  the refusal's code and text in one place. `reload` runs a new generation
  under the module's declared executor, as reported in `module.list`. A module
  that does not declare one runs under the executor recorded for the replaced
  generation, and when there is no such record, the request does not give an
  executor and the host decides.
- **Installed generation.** The installed generation writes
  `<descriptor name>/installed`, and its release drops the entry if this
  generation wrote it. The host stamps the entry with the writer's module id, so
  `stash.get` of the entry tells which generation is current, and every other
  generation with that name is superseded. For a module that does not write the
  entry, tools take the newest generation with that name whose run completed,
  and they report that they used this rule. A generation that never ran has not
  installed anything, and one whose run failed is not taken as installed.
- **State.** `<descriptor name>/handover` is a JSON object with the same fields
  as the module's run request, and it holds everything needed by a new
  generation to start in the installed generation's state. The installed
  generation keeps the entry current: it writes the entry whenever its
  configuration may have changed, and once more on release
  (`module_handover::Keeper`), so the entry is the single source of truth for
  that configuration. A generation writes the entry only after its first run
  has completed, so its predecessor's entry stays intact until then. In its
  first run, a new generation takes those fields as defaults, overridden by the
  fields of its own run request, and leaves the entry unchanged. The entry remains when a new
  generation fails to run, so running the previous generation again restores
  the state. A run with `{"handover": true}` answers with the object without
  changing any state. When the predecessor did not write a handover,
  `agentctl up` gives the new generation the request from the manifest.
  `module_handover::Keeper` persists the entry (`stash_persist`), so the entry
  survives a crash of the host (see "The stash file" above).
- **Status.** A module that reports a status returns it for a run with
  `{"status": true}`. Like a run with `{"handover": true}`, such a run does not
  mark the generation installed, does not write the handover and does not
  change the configuration. Every other run marks its generation installed and
  writes its handover, so a tool that only reads a module sends one of these two
  requests; agentctl's checks before and after a change do so (README,
  "Checking the host before and after a change"). A module declares with
  `QTRA_KEEP` the fields to be kept across such a change, and the build copies
  the declaration into the module's interface record.

### Other host calls for modules

Modules also use these calls of the host (`include/agent/agent_abi.h`):

- **Protocol commands.** `command_install` puts a module's handler on a
  command. On a command handled by the host or by another module, the new
  handler is asked first, and it either answers (`command_answer`) or passes the
  request to the handler below it (`command_continue`). On a name that is not a
  command yet, `command_install` adds the command with the parameters given in
  the call. A handler answers before it returns; when one returns without
  answering, the host answers the request with `command_unanswered`. Each
  handler installed on a command is a layer of that command, and a module
  removes its layers in its release (`command_remove`). `help` with
  `{"detail": true}` lists each command with its parameters (`reads`), whether
  the host handles it, and its layers, newest first, with their owners.
- **A trap gateway.** `patch_bind_trap` redirects a function refused by the
  jump redirect: a function whose first instruction is one byte long, one with
  a branch into the bytes overwritten by a jump, other than a branch to the
  first instruction itself, or, when the module accepts it, one with an
  indirect jump in its body. It writes one INT3 over the function's first
  instruction, and a SIGTRAP handler installed by the host turns each trap into
  a resume at the replacement. The replacement reaches the original through a
  copy of the moved first instruction.

  The bind first sweeps the function's body with the jump redirect's decoder. A
  jump back to the first instruction would close a loop, and every pass through
  the loop would trap and enter the replacement as a new call, so the bind is
  refused when the body has such a jump, and also when the sweep cannot finish.
  An indirect jump could also arrive at the first instruction, so a body with
  one is refused unless the module passes
  `RUNTIME_AGENT_PATCH_ACCEPT_INDIRECT_JUMPS`. Every call goes through the
  kernel and costs a few microseconds, so a trap gateway suits a counter or a
  printf, but not a function called on every frame.

  When a thread that blocks SIGTRAP enters the function, the process ends: the
  kernel unblocks a synchronous trap and resets SIGTRAP to its default action,
  a core dump (`force_sig_info_to_task`, kernel/signal.c). So while any thread
  of the process blocks SIGTRAP, the bind is refused, and the refusal lists
  those threads by id and name, unless the module states that the function is
  entered only on the thread that makes the bind
  (`RUNTIME_AGENT_PATCH_ENTERED_ONLY_ON_BINDING_THREAD`), or the build's
  coverage manifest shows that every caller runs on that thread. In those two
  cases the host checks the signal mask of that thread. The statement or the
  manifest also covers threads started after the bind, because the host does
  not see those threads when it checks, and when the statement or the manifest
  is wrong, the process ends. The bind is refused while a tracer is attached:
  gdb's default for SIGTRAP is to stop and not pass the signal to the program,
  and the thread would then resume inside the first instruction.

  `patch.entries` lists the site with `"kind": "trap"` and these fields:
  `trapsTaken`, the number of traps taken at the site since its first install;
  `sigtrapAction`, SIGTRAP's action as `sigaction` reads it at the request:
  `gateways` while the action is the gateways' handler (installed at the first
  trap bind), `other` once other code has installed its own handler over it, or
  `default` or `ignore`; `callOutcome`, present when `sigtrapAction` is not
  `gateways`: the effect of a call that arrives at the site now (another handler
  receives the trap, or the kernel ends the process, as it also does for an
  ignored trap); and `installedOn`: the basis for writing the INT3, the threads
  that blocked SIGTRAP at that time, and `indirectJumpsAccepted`, the number of
  indirect jumps in the body accepted by the module (0 for a body without one).
  `hello` reports the process's trap gateways together as `trapGateways`:
  `sites`, the number of sites known to the handler, installed now or earlier,
  without a fixed limit; `trapsTaken`, the sum of the counts of all sites;
  `handlerInstalled`; and `sigtrapAction`. A release with `removeGateways`
  restores the original byte. Until then the byte keeps trapping, and once every
  binding has been released, the trap resumes into the original function.
- **A slot of the global offset table.** `patch_bind_slot` redirects the calls
  made by one loaded object to a symbol through the object's slot for that
  symbol. The caller identifies the object by the end of its path. The bind is
  one aligned store and does not write code, so the rules about a function's
  first instructions do not apply, and only the calls of that object are
  redirected. A slot binding takes its id from the same counter as entry
  bindings and is released with `patch_unbind` or `patch.release`.
  `patch.entries` lists the slot with `"kind": "slot"`, the caller, the symbol,
  the address now in the slot (`selected`) and the binding that selected it.

  A symbol written as `&name` asks instead for a data word in that object,
  relocated by the loader to hold the function's address (`callKind` "a word
  holding the function's address"). Such a word is the global offset table
  entry of a function defined in the object, or a table or vtable slot
  initialized with the function's address. The host finds the word by a
  relative relocation whose result is the address, also in the packed form
  `DT_RELR` (the link-time content of a packed word is read from the object's
  file), or by an absolute relocation against the function's symbol. This way a
  function reached through a stored address can be redirected even when the
  host refuses to redirect its entry. An example is a host callback: the host
  copies the callback's address from its own table into the struct of every
  invocation. `&0x<address>` identifies a local function by its address. When
  several words hold the address, the bind is refused, and the refusal lists the
  offset of each word; `&name@0x<offset>` or `&0x<address>@0x<offset>` binds one
  of them. The address selects the function, and the offset selects the word in
  the caller object. A caller that redirects several words binds each one, and
  when one bind is refused, it releases the words already bound. The
  first binding on a word is refused when the word has changed since the loader
  wrote the address into it. A copy of the address read from the word before
  the bind still leads to the original function.
- **Executor of an invocation.** `invocation_executor`, read through
  `module_handover::invocationExecutor`, gives the name of the current
  invocation's executor, and null outside an invocation.

### Replacing any function of the host

A module replaces a host function by calling `patch_bind(target, replacement)`
from the `gui` executor. The binding gives the replacement the original
function, so a printf, a counter or a timer is a replacement that does its work
and calls the original. `patch_unbind` releases the binding, and the entry
selects the newest binding that is still live, or the original.
`patch_bind_set` and `patch_unbind_set` do the same for several targets at
once: they change every selection in the set, or leave all of them as they
were.

A target is a function's entry. Its name and extent come from the dynamic
symbol table or, for a function with local binding (a static function, one in
an anonymous namespace, or one hidden by a version script), from the `.symtab`
of the host or of the loaded module that contains it. The host reads that
section from the object's file: it opens the file through
`/proc/self/map_files` where the process is allowed to (opening it needs
`CAP_CHECKPOINT_RESTORE`), through `/proc/self/exe` for the host, and otherwise
by its path, and it uses the
section only when the file's device, inode and build id match the mapped image.
`src/agent/elf_object.h` describes every refusal: a stripped object without a
matching debug companion (see `patch.entries` below), an address inside a
function and not at its entry, an address outside every function, a function of
size 0, a `.cold` fragment, and a file replaced or rewritten since it was
mapped.

The host redirects a target's entry through a prepared area where the build
reserved one. Otherwise it moves the function's opening instructions to a copy
and replaces them with a jump through a word. It writes the entry while the
process runs, in one of two ways: at a request boundary, when the build's
coverage manifest declares that every caller runs on the patching thread, or by
spin-and-drain. Spin-and-drain holds the threads arriving at the entry while
every other thread is shown to be outside the bytes written, and it does not
need any claim about callers. When neither way applies to a target, the bind is
refused, and the `patch.bindRefused` event says why, for that function, and
what would make the bind possible. A refused release publishes
`patch.unbindRefused`.

For each target, the manifest written by the build answers whether a
replacement reaches every call. The manifest is `<folder>/<build id>.json` in
the coverage folder beside the executable, for the build id of the object that
contains the target. The folder is `patch-coverage` unless the build sets
`RUNTIME_AGENT_COVERAGE_FOLDER` to another name, and `hello`'s
`coverageManifest` gives the path of the host's own manifest. The manifest lists
a function from the dynamic symbol table under its name, and a local function,
found in `.symtab`, under `<name>@0x<offset>` with its offset in the file,
because one local name can belong to functions of several translation units.
The decision looks up that key first and the bare name after it. A target whose
coverage is not complete, including a target missing from the manifest, is
refused unless the module passes `RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE`. When
the manifest does not describe the target, the reason lists the compiler's
copies of the function found in the object's `.symtab` (`name.constprop.0`,
`name.isra.0`, `name.part.0`), because calls into them do not pass through the
entry.

- `patch.entries` lists every redirected entry: its `symbol`, the symbol table
  that holds it (`symbolTable`, `.dynsym` or `.symtab`), its `offset` and
  `size` in the `object` that contains it, that object's build ID, where the
  agent read the symbols (`symbolsReadBy`), the compiler's `clones` of the
  function, its state (`original` or `replacement`), the live `bindings` with
  the module that owns each, the admission of the write (`installedUnder`), how
  long the write held threads arriving at the entry (`write`), and the coverage
  decision. It also lists the trap sites and the slots described above. When
  the mapped ELF file lacks `.symtab`, the agent looks for a debug companion
  file in the GNU build-ID location under `/usr/lib/debug/.build-id` and in the
  GNU debuglink locations. It uses a companion only if the companion's build ID
  matches the loaded image and, when the runtime ELF provides a debuglink CRC,
  the companion's bytes match that CRC. On success `symbolsReadBy` gives the
  companion's path; a failed lookup of a local function reports the paths
  checked and why each was refused.
- `patch.release {bindingIds}` or `patch.release {entry, object, offset}`
  releases bindings without their modules' help: the bindings with the given
  ids, or every binding on one entry. It checks that every id is distinct and live before changing
  any selection. An entry is a `0x` address or a symbol name, resolved by one
  rule: a dynamic symbol first, then the `.symtab` of `object` (the path of a
  loaded module, or a `0x` address inside it; without `object`, the host's
  `.symtab`). A local name shared by several functions is refused with the
  offset and size of each, and `offset` selects one of them, given as `0x` hex
  the way a status reports it, as decimal text or as a whole number. Every
  reader of these three fields (`patch.check`, `patch.release`,
  `symbol.resolve`) reads them with `functionRequestFrom` in
  `src/agent/function_json.h`, so each refuses a malformed address or offset
  with the same words.

  If a slot write fails, the service restores the selections, binding owners
  and page permissions that were in effect before the call, and then returns
  `release_refused`. If that recovery fails as well, the error lists the
  bindings that remain released and the pages that remain writable.
  `patch.entries` reports the resulting selections. The entry and trap gateways
  of a set publish their new destinations at one point, so two separate calls
  on opposite sides of that point may see different generations. A set that
  changes raw GOT slots is rolled back when a write fails, but calls through
  those slots read the slots directly, so that publication point does not order
  them. For a `bindingIds` request, pass `atomic: true` to have the host refuse,
  before writing anything, a set that changes a raw GOT slot and any other
  destination. A binding that is not selected does not count as a change of
  destination.

  With `removeGateways: true`, the service tries to restore each function's
  original opening bytes after releasing the bindings. This also works by entry,
  for a gateway whose bindings were released earlier. Cleanup warnings appear in
  the `note` of the success response, and they do not undo the release of a
  binding. A request that only cleans up is refused if the opening bytes cannot
  be restored. Releasing a binding that is not selected leaves the selection
  unchanged. Releasing the selected binding selects the newest binding still
  live, or the original. Successful releases are published as `patch.released`.
- `patch.check {symbols}` answers, for each item (a name, a `0x` address, or
  `{symbol, object, offset}` resolved by the same rule), how `patch_bind` would
  bind a replacement at its entry, decided the same way and without writing
  anything. The answer gives `redirect` (`prepared area`, `relocated prologue`,
  or `installed` for an entry that already has a gateway) and, for an entry
  without a gateway, `write` (`spin-and-drain` or
  `same-thread-request-boundary`), together with the coverage decision
  (`coverage`, `allow`, `reason`) about whether a replacement there reaches
  every call. For a target that `patch_bind` would refuse, it gives the
  refusal's `code` and `error` instead. Tools send it before they build a
  replacement, so that they do not build one that would be refused.

#### A delivery module

`agentctl patch --deliver` (tools/deliver_units.py, README "Bringing the
host's own code to the tree's version") builds a module from the shared source
`src/agent/inline_patch_module.cpp`, and the module binds a set of the host's
functions to the tree's code. It runs under `gui` and answers three requests:
- `{"action": "status"}` answers with `bound`; the binding ids; each member
  with its role (`entry`, bound at its entry, or `rebuilt`, reached only
  through the module's code), its host address and its replacement; and each
  word it binds (`at`, `holds`, `holdsTheFunction`, `holdsTheReplacement`,
  `pageProtection`, `bindingId`). For each word, the plan records its `offset`
  and the selected `functionOffset` in the executable, and also
  `functionSymbol` when a dynamic name identifies that function. The module
  reports `word` as `&name@0x<offset>` in that case and as
  `&0x<address>@0x<offset>` otherwise, and `member` as the source symbol. The
  status also gives the checks that bind makes before it writes: `placed` (the
  module is loaded at its link-time address, and every entry is at its recorded
  address), with `placement` giving the reason when it is false;
  `precondition` (null when the host is in the delivery's starting state); and
  `equalsInitialBytes` for each retired object. It also gives `ownChanged`, the
  module's own objects whose content differs from their content at load, and
  `ownChangedBlockingRelease`, the ones among them that make a release refuse;
  `atBindRan`; `mixedReleaseSupported`, whether the running host provides
  `patch_unbind_set_report`, the checked release of a set that mixes entry, trap
  and slot bindings; and `identity`, the base, the tree and the blobs of each
  unit.
- `{"action": "bind"}` makes the checks, binds the entries through
  `patch_bind_set`, and then binds the words through `patch_bind_slot`. A
  delivery with words is refused before binding when the host does not provide
  `patch_unbind_set_report`. If binding a word fails (`failedWord`), or the hook
  that runs once after the bind fails (`atBindFailed`), the module asks the host
  to release, in one call, every binding installed so far. When the host refuses
  that rollback, the answer reports `rollbackCode`, `rollbackError` and the
  bindings still recorded by the module.
- `{"action": "unbind"}` and the module's release ask the host to release all of
  the module's bindings together, and the module removes from its list only the
  IDs reported as released by the host. On a host without
  `patch_unbind_set_report`, a delivery that binds only entries is released
  with the host's set release for entries (`patch_unbind_set`). A release
  refuses while `ownChangedBlockingRelease` is not empty, so the delivery stays
  bound while its code is needed to read the state of those objects.

### Explicitly unsafe operations

`unsafe.status` reports whether these operations are enabled. The other three
work only when the host was started with `QT_RUNTIME_AGENT_UNSAFE=1` or
`--unsafe-agent`:

- `unsafe.status`
- `unsafe.memory.read {address, size}`
- `unsafe.memory.write {address, base64}`
- `unsafe.crash`

A memory read or write transfers at most 65,536 bytes per request.

The cube demo's own commands, events and stash records are in
[cube-protocol.md](cube-protocol.md).
