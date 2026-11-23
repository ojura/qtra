# Runtime-agent protocol

Transport: newline-delimited UTF-8 JSON over a user-only filesystem `AF_UNIX`
socket. The implementation limits a pending request buffer to 1 MiB.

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

Integer identities and counters that may exceed JavaScript's exact integer range
are encoded as decimal strings.

## Commands

### Process and discovery

- `hello`
- `help`
- `process.quit`
- `symbol.resolve {name, object, offset}`: a dynamic symbol of that name, data
  or function, or a function by the rule `patch.release` names entries by
  (below)

### QObject and widgets

Object selectors use either `{objectName:"..."}` or `{id:"..."}`. Objects are
looked up by name, and listed by `object.list`, under the application's root
object and under every other child of the application object, except the
agent's own subtree (the agent, its server and its sockets). `object.tree`
without a selector shows the root.

- `object.tree {selector?, maxDepth?}`
- `object.list`
- `object.describe {selector, includeValues?}`
- `object.get {selector, property}`
- `object.set {selector, property, value}`: a property the object does not
  declare is set as a dynamic property, and a null `value` removes it
- `object.invoke {selector, method}`: zero-argument methods only
- `action.trigger {selector}`
- `widget.click {selector}`

### Events

- `event.subscribe {all, prefixes}`
- `event.history {afterSequence?, limit?, prefixes?}`

The server keeps every event it has published since it started, so
`event.history` answers what happened after any sequence number. Sequence
numbers start at 1 and rise; the number of `agent.connected`, which only the
connecting client receives, is not in the history. One answer holds `limit` events, 256
when the request names none; a client reads on from the last one it got. The
history grows with the events published, by a few hundred bytes for each, and
is freed when the process ends. `hello` reports it as `eventHistory`: the number
of events kept, the first and last sequence number, and `bytes`, the length of
their lines as published. Live subscription is still preferable for high-rate
observation.

`hello` also reports `operationsInProgress`: every snippet run and release that
has started and not finished, with its `operationId`, `moduleId`, module
`name`, `entry` (`run` or `release`), `executor`, `target` (the object's name,
or null), `startedNs` and `runningMs`. The host keeps this one record
(`RuntimeAgent::m_operationsInProgress`): runSnippet adds an operation when it
schedules it, and finishSnippet removes it when it reports it.

The CLI convenience form is:

```bash
python3 tools/agentctl.py history --after 200 --limit 128 --prefix operation.
```

### Native modules and snippets

- `module.list`
- `snippet.load {path, acceptUnchecked?, acceptHeaders?}`
- `snippet.run {moduleId, executor?, target?, request}`: `executor` defaults to the
  one the module's descriptor declares, else `gui`
- `snippet.release {moduleId, executor?, target?, request?}`
- `snippet.replace {pairs: [{outgoing, incoming}], apply?: bool}`

Executors:

- `gui`: queued on the main window;
- `object`: queued on the selected QObject;
- `render`: queued for the application's next OpenGL paint, with its context current
  (the cube demo's is `CubeWidget::paintGL()`).

`snippet.run` immediately returns an operation ID. Completion is reported through
`operation.finished` with kind `snippet`.

`snippet.release` calls the module's `release` entry point instead of `run`, and
reports through `operation.finished` with kind `snippetRelease`. A module that
does not declare one is answering the question, and says so with
`no_release_declared`; that is a different thing from a release that ran and
failed, and the two are meant to be told apart.

Executor and target are optional because the agent records where each module
ran, and a release belongs where its install ran. The resolution order is the
request, then the last successful run, then the last attempt, reported back as
`executorSource` of `request`, `recorded` or `attempted`.

The third exists because a run that installs something and then fails records no
success while leaving that state behind, and the attempt is the only witness to
where it can safely be torn down. Guessing instead is worse than not releasing
at all: Qt requires `removeEventFilter` to run on the watched object's thread, a
timer to be killed from its own, and forbids deleting a QObject across threads,
and nothing checks thread affinity the way the scene snippets check the GL
context, so a wrong guess fails as a race inside the process, where nobody sees
it.

Errors worth handling separately:

| code | meaning |
|---|---|
| `no_release_declared` | the module has no release entry point |
| `no_recorded_executor` | it has never been run at all, so it installed nothing |
| `recorded_target_gone` | the object it last ran on no longer exists |

A module is let in when the record of the host interface it was compiled
against agrees with the host's own record: every header both were compiled with
has the same declarations. A host with toolchain evidence also requires
matching compiler family and version, effective C++ ABI, and layout options.
An older host keeps its legacy layout digest check, but its native reader
does not compare the producer compiler version or C++ ABI. `compile --host`
reports the comparison it used in `interfaceAdmission`. `acceptHeaders` and
`acceptUnchecked` do not override a failed layout or toolchain comparison
when both binaries have interface records.
Both were compiled with a header when they name the same file by its place in
the source tree or by how a source spelled it. The records are written into
both binaries by `tools/module_interface.py`, whose docstring describes them and
which CMake's module targets and the build oracle (`agentctl.py compile`) call,
and the host
reads a module's from its file before loading it, so a refused module runs no
code. The refusal names the differing headers and the two ways in: building the
module against this host's interface (`agentctl.py compile <source> --host
<pid>`, with the command spelled out), or loading it with `acceptHeaders`, the headers whose
difference an operator accepts; the host then admits it only if every
difference is on the list, and never when the layout options differ. A module
without a record is refused unless `snippet.load` is given
`acceptUnchecked: true`. `module.list` and `snippet.load` report `admittedBy`
(`interface`, `accepted` or `unchecked`), `interfaceHeadersCompared` and
`acceptedHeaders` for every module. `hello` reports the running `buildId`. The three fields have one definition, `src/agent/module_admission.h`.
`hello` also reports `builtFrom`, read from the host's own record: `commit`, the
source tree's HEAD when the host was recorded, and `differsFromCommit`, the
recorded files in the source tree whose content was not that commit's (empty
when the host was built from the commit as committed); null for a host recorded
outside a git checkout. The record also holds each translation unit's blob id
(`sourceBlobs`), so a tool takes a unit's exact text as the host was compiled
from it by that id, also when it was never committed.

`module.list` reports `declaresRelease`, `hadSuccessfulRun`, `hadAttemptedRun`,
and the recorded `lastExecutor`/`lastTarget` for each snippet module. A module
that has attempted a run without completing one also reports
`lastAttemptedExecutor`, which is the interesting case: it installed something
and then failed.

A module that joins objects shared between modules (`include/agent/shared_object.h`)
reports them under `shares`, one per join, read from the host's index of
shared objects (the application object's child `qtraSharedObjects`): the
object's name (`object`), the identity of the code the module compiled its
class from (`identity`), and `split`, true when modules join that name at more
than one identity. A join has `problem` instead of counting towards a split
when the module was built without the step that writes the interface record, so
its identity was never written, or when another generation of the module's
name holds the installed mark (`<name>/installed`, see Module handover) and
this one still holds its join, because its keeper outlived its release. The
interface record lists the same identities under `shares`
(`tools/module_interface.py`), and `agentctl.py reload` and `up` read the index
with `object.tree` to reload every joiner of a changed object together.

### Byte stash

- `stash.list`: the entries, the stash file and the names of its unreadable
  entries
- `stash.get {key}`: returns `base64`, `size`, `monotonicNs`, `moduleId`,
  `persisted` and `restored`
- `stash.drop {key}`
- `stash.persist {path, restore}`: names the application's stash file

The host keeps opaque byte strings under caller-chosen keys and never interprets
them. A module that overwrites host state puts the original here so that code
written afterwards can restore it: a copy kept in the module's own memory dies
with that module's private state and is reachable to nothing else, which is what
makes an undo written later impossible, not merely unwritten.

The namespace is flat on purpose. Scoping keys to a module would shut out
exactly the later repair module the stash exists to serve. The convention is
`<module-name>/<what>`.

An entry means what the displacement currently in effect displaced, not the
oldest value ever seen, so an install overwrites it; `stash_put` takes an
explicit overwrite flag and reports whether the key was already there.

Entries outlive the module that wrote them and go away only on an explicit
`stash.drop`. Deciding that a restore actually worked takes an observation no
module can make about itself, so dropping is the driver's call, not the
module's. A buggy restore that corrupts instead of restoring must not
delete the only good copy as its last act. Dropping an entry whose displacement
is still in effect is how you lose the original: releasing then reports that it
could not restore, and leaves the buffer alone.

#### The stash file

An entry lives in the host's memory, and a crash of the host takes it along,
unless its writer persists it: `stash_persist` (agent_abi.h) keeps it in the
application's stash file as well. The application names the file with
`stash.persist {path}`; `agentctl up --stash-file` does that every time it
attaches. With `restore: true`, which `up` sends to a host it has just
started, the host first reads the file back: each readable entry returns
under its key and owner, with `restored` set and `moduleId` 0, since its
writer belonged to the previous process, and an entry already in the stash is
kept as it is. An entry that cannot be read is skipped and reported by name, in
the answer, in `hello`'s `stash.unreadable`, in `stash.list` and in the host's
log; a file that cannot be read at all is reported by its path and kept beside
the new one as `<path>.unreadable`. The readable entries are restored either
way.

The host writes the file by temporary file and rename, so a crash leaves the
previous file or the new one. It writes at most once every
`RUNTIME_AGENT_STASH_WRITE_INTERVAL_MS` (250 ms) while persisted entries
change, at once when a release completes, and when it exits cleanly. A crash
therefore loses at most the changes made to persisted entries in the last
250 ms before it.

Consumers replay an entry only after checking the displacement it describes is
still in effect. For these snippets that check is that the face is still all
zeros; if it is not, something else has changed it since and replaying would
revert that.

Each entry is stamped by the host with its size, a monotonic timestamp, and both
the id and the descriptor name of the module that wrote it, so provenance does
not depend on the depositor reporting it honestly.

Those stamps decide one thing: overwrite rights. `stash_put` with overwrite set
succeeds when the existing entry's stamped name matches the caller's and answers
-2 when it does not, so a reloaded generation may replace its predecessor's
entry while an unrelated module may not. Keyed on the name, because a
reload gives the same source a new id. Reads are not restricted, which is what
keeps a module written later to repair an earlier one able to fetch what it
saved.

### Module handover

These conventions let a tool replace any module with a rebuilt generation that
comes up as its predecessor was, without knowing the module.
`include/agent/module_handover.h` implements them for a Qt module;
`tools/agentctl.py reload` and `up` rely on them and handle a module that does
not follow them.

- **Coordinated drawing replacement.** Load the exact candidate files, then
  send `snippet.replace` with the pairs of module IDs. Omitting `apply` checks
  readiness while the outgoing modules continue to draw. `apply: true` repeats
  every check before selecting the set in one GUI-thread call between paints.
  Both modules must pass interface admission and declare the same non-object
  executor. An outdated outgoing ID, a different compiled runtime, a missing participant
  or an operation still in progress returns `ready: false` and a reason. On
  success `applied` is true. `unconfirmed` lists any incoming IDs that did not
  write their installed mark after selection; inspect those before proceeding.
  The new generation handles exact runs and releases using the live runtime.
  Releasing a superseded generation leaves that runtime alone. `module.list`
  reports `retainedRuntime` and, for a selected generation, the `runtimePath`
  of the implementation that still owns its objects and shared joins.

  Modules use `include/agent/drawing_generation.h`. Put the stateless draw
  routine in one `QTRA_DRAWING_UNIT` translation unit. The other units own
  the runtime and the data passed to the draw routine. The build compares
  their compiled objects, ignoring debug information, and the identities of
  shared objects. LTO builds require release-first replacement because link-time
  optimization can inline drawing code into the retained caller. Loading a
  candidate does not install it. Cancelling before publication consists of
  leaving its resident ID unselected; the outgoing runtime keeps serving input.
- **Executor.** A module declares the executor it needs in its descriptor,
  `executor_utf8` (`include/agent/agent_abi.h`). The host runs and releases it
  there when a request names no executor, refuses a request that names another
  with `wrong_executor`, and reports the declaration in `module.list` as
  `declaredExecutor`. The refusal's code and words have one definition,
  `src/agent/declared_executor.h`. `reload` runs a new generation under
  the executor `module.list` reports; a module that declares none runs under
  the executor recorded for the generation it replaces, and with no such
  record the request names none and the host decides.
- **Installed generation.** The installed generation writes
  `<descriptor name>/installed`, and its release drops the entry when it wrote
  it. The host stamps the entry with the writer's module id, so `stash.get`
  answers which generation is current, and every other generation of that name
  is superseded. For modules that write no entry, tools take the newest
  generation of that name whose run completed, and say so; one that never ran
  installed nothing, and one whose run failed is not taken as installed.
- **State.** `<descriptor name>/handover` is a JSON object in the fields of the
  module's run request, holding everything a new generation needs to come up as
  the installed one is. The installed generation keeps it current, writing it
  whenever its configuration may have changed and once more on release
  (`module_handover::Keeper`), so it is the one record of that configuration; a
  generation writes it only after it has come up, so the entry it came up from
  stays intact until then. A generation coming up takes those fields as
  defaults under its run request's own and leaves the entry in place. The
  entry outlives a new generation that fails to run, so running the previous
  generation again takes the state back. `{"handover": true}` answers the
  object without changing anything. When a predecessor handed nothing over,
  `agentctl up` gives the new generation the manifest's request.
- **Status.** A module that reports a status answers `{"status": true}` with
  it without changing anything, as `{"handover": true}` answers the handover:
  no installed mark, no handover write, no configuration. Every other run marks
  its generation installed and writes its handover, so a tool that reads a
  module sends one of these two, as agentctl's checks before and after a change
  do (README, "Checking the host before and after a change"). A module states
  which of its fields such a change keeps with `QTRA_KEEP`, which the build
  copies into its interface record.
  `module_handover::Keeper` persists the entry (`stash_persist`), so it
  survives a crash of the host (the stash file, below).
- **Protocol commands:** `command_install` (agent_abi.h) puts a module's
  handler on a command: on one the host or another module has, it is asked
  first and answers (`command_answer`) or hands the request to the handler
  below (`command_continue`); on a name nothing has, it adds the command with
  the parameters it lists. The handler answers before it returns; one that
  does not is answered for with `command_unanswered`. A module removes its
  layers in its release (`command_remove`). `help` with `{"detail": true}`
  lists each command with what it reads, whether the host handles it, and its
  layers, newest first, with their owners.
- **A trap gateway:** `patch_bind_trap` (agent_abi.h) redirects a function
  the jump redirect refuses (a one-byte first instruction, a branch into the
  bytes a jump would take other than one to the first instruction itself, or,
  when the module accepts it, an indirect jump in its body) by one INT3 over
  its first instruction, which a SIGTRAP handler the host installs turns into
  a resume at the replacement; the replacement reaches the original through a
  copy of the moved first instruction. The bind sweeps the body with the jump
  redirect's decoder first. A jump back to the first instruction closes a loop
  whose every pass would trap and enter the replacement as a new call, so it
  refuses the bind, as does a sweep that cannot finish. An indirect jump could
  arrive there too, so a body with one is refused unless the module passes
  `RUNTIME_AGENT_PATCH_ACCEPT_INDIRECT_JUMPS`. Every call goes through the kernel, a
  few microseconds, so it suits a counter or a printf and not a function on
  every frame. A thread that blocks SIGTRAP and enters the function ends the
  process: the kernel unblocks a synchronous trap and resets SIGTRAP to its
  default action, a core dump (`force_sig_info_to_task`, kernel/signal.c).
  So while any thread of the process blocks SIGTRAP, the bind is refused and
  the refusal lists those threads by id and name, unless the module states
  that the function is entered only on the thread the bind is made on
  (`RUNTIME_AGENT_PATCH_ENTERED_ONLY_ON_BINDING_THREAD`) or the build's
  coverage manifest shows that every caller runs on that thread; that
  thread's own mask is checked then. The statement also covers threads
  started after the bind, which the host cannot see then, and when it is
  wrong the process ends. The bind is refused while a tracer is attached:
  gdb's default for SIGTRAP is to stop and not pass it on, and the thread
  would then resume inside the first instruction. `patch.entries` lists it
  with `"kind": "trap"`; `trapsTaken`, the traps taken at this site since its
  first install; `sigtrapAction`, SIGTRAP's action read with `sigaction` at
  the request: `gateways` while it is the handler the gateways installed at
  the first trap bind, `other` once code installed its own handler over it,
  `default` or `ignore`; when it is not `gateways`, `callOutcome`, what a call
  arriving there does now (another handler receives the trap, or the kernel
  ends the process, which it also does for an ignored trap); and
  `installedOn`: the basis the INT3 was written on, the threads that blocked
  SIGTRAP then, and `indirectJumpsAccepted`, the number of indirect jumps in
  the body the module accepted (0 for a body without one). `hello` reports
  the process's gateways once, as `trapGateways`: `sites`, the sites the
  handler knows, installed now or before, without a fixed limit;
  `trapsTaken`, the sum of every site's count; `handlerInstalled`; and
  `sigtrapAction`. A release with `removeGateways` puts the byte back; until
  then the byte traps, into the original once no binding is live.
- **A slot of the global offset table:** `patch_bind_slot` (agent_abi.h)
  redirects the calls one loaded object, named by the end of its path, makes
  to a symbol through its slot: one aligned store, no code written, so the
  rules about a function's first instructions do not apply, and only that
  object's calls are reached. Its binding takes an id from the counter entries
  use and is released with `patch_unbind` or `patch.release`; `patch.entries`
  lists the slot with `"kind": "slot"`, the caller, the symbol, what it names
  now and which binding chose it. A symbol spelled `&name` asks instead for a
  data word of that object the loader relocated to hold the function's address
  (`callKind` "a word holding the function's address"): the global offset table
  entry of a function the object defines, or a table or vtable slot initialized
  with it, found by a relative relocation whose result is the address (also
  packed, `DT_RELR`, whose link-time content is read from the object's file),
  or an absolute one naming it. That redirects a function whose
  entry cannot be written and that is reached through a stored address, such as
  a host callback, whose address the host copies from its own table into every
  invocation's struct. `&0x<address>` gives a local function by its address.
  Where several words hold it, the bind is refused and the refusal lists each
  word's offset, and `&name@0x<offset>` or `&0x<address>@0x<offset>` binds one.
  The address selects the function; the offset selects the word within the
  caller object. A caller redirecting several words binds each and releases
  what it bound when one is refused. The first
  binding on a word is refused when the word no longer holds the address the
  loader wrote. A copy of the address taken out of the word earlier still
  reaches the function.
- **Executor of an invocation:** `invocation_executor` (agent_abi.h), read
  through `module_handover::invocationExecutor`, names the executor the host
  runs this invocation under, and null outside an invocation.

### Replacing any function of the host

A module replaces a host function by calling `patch_bind(target,
replacement)` from the `gui` executor; the replacement receives the original
in the binding and calls it, so a printf, a counter or a timer is a
replacement that does its work and calls the original. `patch_unbind` selects
the original again. `patch_bind_set` and `patch_unbind_set` do the same for
several targets at once: every redirect is selected, or none is.

A target is a function's entry. Its name and extent come from the dynamic
symbol table, or, for a function with local binding (a static function, one in
an anonymous namespace, one a version script hides), from the `.symtab` of the
host or the loaded module it is in. That section is read from the file the
object was mapped from, which is opened through `/proc/self/map_files` where
the process may, through `/proc/self/exe` for the host, and otherwise by its
path, and used only when its device, inode and build id are the mapped
image's. `src/agent/elf_object.h` gives every refusal: a stripped object, an
address inside a function or in none, a function of size 0, a `.cold`
fragment, a file replaced or rewritten since it was mapped.

The host redirects a target's entry through a prepared area where the build
reserved one, and otherwise by moving the function's opening instructions to a
copy and writing a jump through a word over them. It writes the entry while the
process runs in one of two ways: at a request boundary, when the build's
coverage manifest declares that every caller runs on the patching thread, or by
spin-and-drain, which holds threads arriving at the entry while every other
thread is shown to be outside the bytes written, and needs no claim about
callers. A target neither way reaches is refused, and the `patch.bindRefused`
event says why for that function and what would supply it; a refused release
publishes `patch.unbindRefused`.

Whether a replacement reaches every call is answered per target by the
manifest the build wrote in the coverage folder beside the executable,
`<folder>/<build id>.json`, for the build id of the object the target is in.
The folder is `patch-coverage` unless the build's `RUNTIME_AGENT_COVERAGE_FOLDER`
names another; `hello`'s `coverageManifest` gives the host's own path. A
function the manifest names by its dynamic name is reported under that name; a
local function, found in `.symtab`, under `<name>@0x<offset>` with its offset in
the file, since one local name can belong to functions of several translation
units, and the decision looks up that key first and the bare name after it. A target whose coverage is not complete, including one the manifest says
nothing about, is refused unless the module passes
`RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE`. Where there is no manifest, the
reason lists the copies of the function the compiler made that the object's
`.symtab` holds (`name.constprop.0`, `name.isra.0`, `name.part.0`), since calls
into them do not pass through the entry.

- `patch.entries` lists every entry the host has redirected: its `symbol`, the
  table it came from (`symbolTable`, `.dynsym` or `.symtab`), its `offset` and
  `size` in the `object` it is in, that object's build ID, where the agent read
  the symbols (`symbolsReadBy`), the compiler's `clones` of
  the function, its state (`original` or `replacement`), the live `bindings`
  with the module that owns each, what admitted the write (`installedUnder`),
  how long the write held threads arriving at the entry (`write`), and the
  coverage decision. When the mapped ELF lacks `.symtab`, the agent checks the
  GNU build-ID location under `/usr/lib/debug/.build-id` and the GNU debuglink
  locations. It uses a companion only if its build ID matches the loaded image
  and its bytes match the debuglink CRC when the runtime ELF provides one.
  `symbolsReadBy` gives the companion's path on success; a local lookup that
  fails reports the paths checked and why they were refused.
- `patch.release {bindingIds}` or `patch.release {entry, object, offset}`
  releases bindings without their modules' help, by id or every binding on one
  entry. It checks that every id is distinct and live before changing any
  selection. An entry is a `0x` address or a
  symbol name, resolved by one rule: a dynamic symbol first, then the `.symtab`
  of `object` (the path a module was loaded from, or a `0x` address inside it;
  without one, the host's). A local name several functions share is refused
  with each one's offset and size, and `offset` names the one meant, as `0x`
  hex the way a status reports it, as decimal text or as a whole number. Every
  reader of these three fields (`patch.check`, `patch.release`,
  `symbol.resolve`) reads
  them by `functionRequestFrom` in `src/agent/function_json.h`, so a malformed
  address or offset is refused with the same words by each.
  If a slot write fails, the service restores the pre-call selections,
  binding owners, and page permissions before returning `release_refused`.
  If recovery itself fails, the error lists which bindings remain released
  and which pages remain writable. `patch.entries` reports the resulting
  selections. Entry and trap gateways in a set publish their new destinations
  at one point. Separate calls on opposite sides of that point may see different
  generations. A set that changes raw GOT slots has rollback on write failure,
  but raw readers do not share that publication point. For a `bindingIds`
  request, pass `atomic: true` to refuse, before writing, a set that changes a
  raw GOT slot and any other destination. A binding that is not selected does
  not count as a destination change.
  With `removeGateways: true`, the service attempts to restore the function's
  original opening bytes after releasing the bindings. This also works by
  entry for a gateway whose bindings were released earlier. Cleanup warnings
  appear in the success response's `note`; they do not undo a binding release.
  A cleanup-only request is refused if it cannot restore the opening bytes.
  Releasing a binding that is not selected leaves the selection alone.
  Releasing the selected binding selects the newest still live, or the
  original. Successful releases are published as `patch.released`.
- `patch.check {symbols}` answers, for each item (a name or `0x` address, or
  `{symbol, object, offset}` named by the same rule), what binding a
  replacement for it would do at its entry, decided the way `patch_bind`
  decides it and without writing anything: `redirect` (`prepared area`,
  `relocated prologue`, or `installed` for an entry that already has a
  gateway) and `write` (`spin-and-drain` or `same-thread-request-boundary`),
  with the `coverage` decision (`coverage`, `allow`, `reason`) that decides
  whether a replacement there reaches every call, or the `code` and `error`
  `patch_bind` would refuse with. Tools ask it before
  building a replacement the host would refuse.

#### A delivery module

`agentctl patch --deliver` (tools/deliver_units.py, README "Bringing the
host's own code to the tree's version") builds a module from the shell
`src/agent/inline_patch_module.cpp` that binds a set of the host's functions
to the tree's code. It runs under `gui` and answers three requests:
- `{"action": "status"}`: `bound`, the binding ids, each member with its role
  (`entry`, bound at its entry; `rebuilt`, reached only through the module's
  code), its host address and its replacement; each word it binds (`at`,
  `holds`, `holdsTheFunction`, `holdsTheReplacement`, `pageProtection`,
  `bindingId`); the plan records each word's `offset` and the selected
  `functionOffset` in the executable. When a dynamic name identifies that
  function, the plan also records `functionSymbol`. The shell reports `word`
  as `&name@0x<offset>` for that case or `&0x<address>@0x<offset>` otherwise,
  and `member` as the source symbol. The checks bind makes
  before it writes: `placed` (loaded at the
  address it was linked for, every entry at its recorded address) with
  `placement` saying why not, `precondition` (null when the host is in the
  state the delivery starts from), and each retired object's
  `equalsInitialBytes`; `ownChanged`, the module's own objects that differ from
  their content at load, and `ownChangedBlockingRelease`, those of them that
  stop a release; `atBindRan`; `mixedReleaseSupported`, whether the running
  host advertises the checked mixed release callback; and `identity`, the base, the tree and each
  unit's blobs.
- `{"action": "bind"}`: the checks, then the entries through `patch_bind_set`,
  then the words through `patch_bind_slot`. A delivery with words refuses
  before binding unless the host supplies `patch_unbind_set_report`. If a word
  fails (`failedWord`) or the run-once hook fails (`atBindFailed`), the shell
  asks the host to release every binding it installed in one call. A refused
  rollback reports `rollbackCode`, `rollbackError` and the bindings still
  recorded by the shell.
- `{"action": "unbind"}` and the module's release ask the host to release the
  whole owned list together. The shell removes only the IDs the host reports
  released. An entry-only delivery on an older host uses its entry-only set
  operation. A release refuses while `ownChangedBlockingRelease` is not empty,
  so the delivery stays bound while its code is needed to read that state.

### Explicitly unsafe operations

Available only with `QT_RUNTIME_AGENT_UNSAFE=1` or `--unsafe-agent`:

- `unsafe.status`
- `unsafe.memory.read {address, size}`
- `unsafe.memory.write {address, base64}`
- `unsafe.crash`

Memory transfers are capped at 65,536 bytes per request.

The cube demo's own commands, events and stash records are in
[cube-protocol.md](cube-protocol.md).
