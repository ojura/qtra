# The cube demo's protocol

The cube demo (`src/` outside `src/agent`, the `qt_runtime_cube` host) is one
application of the agent runtime. It registers these commands and events
itself (`registerCubeProtocol`, `src/cube_protocol.h`) beside the core protocol
in [protocol.md](protocol.md). Its `render` executor queues work for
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

The snippets that overwrite part of the widget's vertex buffer use the stash to
say so, under two keys per region:

```text
cube.vertexBuffer/<offset>+<length>           the displaced originals
cube.vertexBuffer/<offset>+<length>/claimed   a displacement is in effect
```

Installing queries the claims and refuses when one overlaps the region it wants,
which is arithmetic over records, not a pattern read out of the vertex
values. A six-vertex displacement and a thirty-six-vertex one therefore see each
other, and a module can be excluded by another it has never heard of.

A byte record outlives its claim, so a region can be free while its record still
names the snippet that last displaced it. A different snippet taking that region
is then refused: its own snapshot cannot be recorded, and displacing the region
while the record describes somebody else's displacement would be worse than not
displacing it. The remedy is a `stash.drop` of the stale byte record, which is
safe precisely because nothing claims the region, and which is left to the
driver because deciding a record is stale is an observation no module can make.

The two keys exist because the two facts have different lifetimes. The bytes
persist after release, since deciding a restore worked takes an observation no
module can make about itself. The claim is dropped on release, because its whole
meaning is "right now"; if the bytes carried both meanings, the first install
would block every later one forever. A claim whose module never released successfully blocks its
region until a `stash.drop`. A process crash is not that case: the stash lives
in the process, so a crash takes the claims, the bytes and the displaced buffer
together. Where the region still holds the zeros, dropping the claim alone
leaves it collapsed and unclaimed, so the restore has to come first.

## The cube's step function

The cube's own patch commands replace `cube_step_builtin` through the core's
`patch_bind` path ([protocol.md](protocol.md), "Replacing any function of the
host"), and follow its observer, so a module bound there by `patch_bind` is
what `patch.status` reports.

- `patch.load {path}`
- `patch.activate {moduleId, acceptIncompleteCoverage}` points the target's
  entry at the module's replacement. The first activation writes a gateway that
  jumps through a slot; later ones store into that slot.

  Refused unless the build recorded that replacing this function reaches every
  call. `acceptIncompleteCoverage` proceeds anyway and activates a replacement
  that may not reach every caller.

- `patch.status` reports:

  | field | meaning |
  |---|---|
  | `mode` | what runs the patched function, `builtin` or `entry` |
  | `entryState` | what the entry holds: `pristine`, `original`, `replacement` |
  | `gatewaySlot` | the address the gateway loads its destination from |
  | `quiescedBy` | the policy that made the one code write safe |
  | `threadsAtInstall` | threads observed then, or null if they could not be counted |
  | `coverage` | the build's decision, and whether it allows activation |
  | `mappingLeftWritable` | whether the page the gateway is on is still writable, because putting its permissions back failed after the bytes were copied. The gateway is complete either way |
  | `installedUnder` | what admitted the write that installed the gateway |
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
