# The cube demo's protocol

The cube demo (`src/` outside `src/agent`, the `qt_runtime_cube` host) is one
application of the agent runtime. It registers these commands and events
itself (`registerCubeProtocol`, `src/cube_protocol.h`), in addition to the core
protocol in [protocol.md](protocol.md). Its `render` executor queues work for
`CubeWidget::paintGL()`.

## Commands

- `cube.state`
- `cube.pause`
- `cube.resume`
- `cube.reset`
- `cube.speed {degreesPerSecond}`
- `cube.wireframe {enabled}`
- `cube.capture {path?}`

## Displacement records

The snippets that overwrite part of the widget's vertex buffer record each
region they displace in the stash, under two keys:

```text
cube.vertexBuffer/<offset>+<length>           the displaced originals
cube.vertexBuffer/<offset>+<length>/claimed   a displacement is in effect
```

Before it installs, a snippet reads the claims and refuses when one overlaps
the region it wants. The check compares the offsets and lengths in the
records and does not look for a pattern in the vertex values. So a
displacement of six vertices and one of thirty-six detect each other, and a
module can be refused because of a module it does not know about.

A byte record outlives its claim, so a region can be free while its record
still identifies the snippet that displaced it last. When a different snippet
then tries to take that region, the host refuses to let it overwrite the
record, and the snippet refuses to install: displacing the region while the
record describes another snippet's displacement would leave a record of a
displacement that has ended and lose the originals of the one in effect. The
driver resolves this with a `stash.drop` of the stale byte record. Dropping it
is safe because the region has no claim. The decision is left to the driver,
who can check from outside the module whether the last restore worked; a module
that checked its own restore would repeat any mistake the restore made.

There are two keys because the two facts last for different times. The bytes
stay after release until the driver has made that check, so a restore that
corrupted the region instead of restoring it does not delete the only good
copy. The claim is dropped on
release, because it only says that a displacement is in effect now. If the
byte record also meant that, the first install would block every later one. A
claim whose module did not release successfully blocks its region until a
`stash.drop`: a release that could not recover the originals keeps its claim,
and so does a module whose release is never called. A crash of the host does
not leave such a claim. The snippets do not persist these records to the stash
file, so a crash takes the claims, the bytes and the displaced buffer together.
Where the region still holds the zeros, dropping the claim alone leaves the
region collapsed and unclaimed, and the next install would record the zeros as
its originals, so the bytes have to be restored first.

## The cube's step function

The cube's own patch commands replace `cube_step_builtin` through the core's
`patch_bind` path ([protocol.md](protocol.md), "Replacing any function of the
host"). The cube registers itself as the core's patch observer, so the window's
label follows every binding of the step function, and `patch.status` reports a
module that bound the function with `patch_bind`.

- `patch.load {path}`
- `patch.activate {moduleId, acceptIncompleteCoverage}` points the target's
  entry at the module's replacement. The first activation writes a gateway that
  jumps through a slot; later ones store into that slot.

  The command is refused unless the build recorded that replacing this function
  reaches every call. With `acceptIncompleteCoverage`, it activates the
  replacement anyway, and the replacement may miss some callers.

- `patch.status` reports:

  | field | meaning |
  |---|---|
  | `mode` | `entry` while a replacement is selected at the entry, otherwise `builtin` |
  | `entryState` | `pristine` before a gateway is installed, then `original` or `replacement` for the destination the gateway selects |
  | `gatewaySlot` | the address of the slot that holds the gateway's destination |
  | `quiescedBy` | the quiescence provider that made the write of the gateway's code safe, such as `spin-and-drain` |
  | `threadsAtInstall` | the number of threads seen at that write, or null if they could not be counted |
  | `coverage` | the build's coverage decision, and whether it allows activation |
  | `mappingLeftWritable` | whether the gateway's page is still writable, because restoring its permissions failed after the bytes were copied. The gateway is complete either way |
  | `installedUnder` | the admission of the write that installed the gateway: its basis, provider, target, build ID and detail |
- `patch.rollback`

## Events

- `agent.connected`
- `cube.stateChanged`
- `cube.frame` (throttled)
- `cube.capture.finished`
- `action.triggered`
- `operation.started`
- `operation.progress`
- `operation.finished`
- `snippet.loaded`
- `snippet.log`
- arbitrary snippet-defined events
- `patch.loaded`
- `patch.activated`
- `patch.changed`
- `patch.rolledBack`
- `render.glInitialized`
- `render.glMessage`
