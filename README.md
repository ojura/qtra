# Qt Runtime Agent / Hotpatch Cube

This is a Linux/GCC/Qt 6 prototype that gives an external agent semantic and
native control over a running optimized C++ application. The demo is a
`QMainWindow` with a rotating OpenGL cube. An agent inside the process listens
on a Unix socket that only the user can open, and through it you can inspect
the object tree, operate widgets, load compiled C++ into the process, and
replace a function in the running binary.

The [DJ booth](booth/README.md) uses this runtime for a Spotify request desk, a
reactive stage, queue tools and silent rehearsals of karaoke and dedications.
The DJ's own guide is [Virtual DJ](booth/DJ.md).

This is not a production debugger or a security boundary. Its operating
principle is: **correct native code can do almost anything; incorrect native
code may corrupt or crash the process.**

## Quick start

You need two terminals and about five minutes. On Debian or Ubuntu, install
the dependencies first:

```bash
sudo ./scripts/install_deps_debian.sh
```

Build the optimized application and every module:

```bash
export CMAKE_PREFIX_PATH=/path/to/Qt/6.9.3/gcc_64   # only if cmake cannot find Qt
./scripts/build.sh release
```

In the first terminal, start the demo. A window with a rotating cube appears:

```bash
./build/release/qt_runtime_cube
```

In the second terminal, send requests to the demo. `hello` reports the process,
the Qt version, the build id, and the current contents of the target function's
entry:

```bash
python3 tools/agentctl.py call hello
python3 tools/agentctl.py call cube.state
```

Now replace the function that computes the cube's motion in the running
process, and then restore the original:

```bash
python3 tools/agentctl.py patch build/release/cube_patch_wobble.so
python3 tools/agentctl.py call patch.status
python3 tools/agentctl.py call patch.rollback
```

Between the first command and the last, the cube pulses in size, cycles
through colours, and turns at about half its usual rate, as computed by
`patches/wobble_patch.cpp`. Stop the application with Ctrl-C in the first
terminal when you are done.

The three commands did the following:

- `patch` loaded a shared object and pointed the entry of `cube_step_builtin`
  at the replacement function in that object. `entryState` went from
  `pristine` to `replacement`.
- `patch.status` reported `quiescedBy` as `same-thread-request-boundary`. This
  is the claim that made the write into live code safe: according to the
  coverage manifest, the thread that handles the request is the only thread
  that reaches the target, and that thread was busy writing the entry, so the
  target was not running. The status also reported `threadsAtInstall`, the
  number of threads covered by the claim.
- `patch.rollback` pointed the entry back at the original. `entryState` is now
  `original` and not `pristine`, because the gateway installed by the first
  command stays for the life of the process.

## The two mechanisms

The agent runs native code in the process by one of two mechanisms. They can
be combined, and one module can use both.

**A snippet** is an ordinary shared object that is loaded into the running
process and run on a chosen event loop. It uses the application's real C++
types, because it is compiled against the same headers with the same flags, and
it may connect signals, install event filters, add menu entries, or draw into
the current OpenGL context. A snippet's life cycle is compile, `snippet.load`,
`snippet.run`, and optionally `snippet.release`. The host does not unload a
snippet, because the snippet may have left a callback whose machine code is in
the module.

**A function replacement** redirects the calls to an existing function to other
code, without cooperation from the application. The first replacement writes a
gateway into the target's reserved entry space, and every later switch between
implementations is one aligned store into the gateway's slot. Its life cycle is
`patch.load`, `patch.activate`, and `patch.rollback`. The gateway is not
removed: at any moment a thread may be between the slot load and the jump, and
removing the gateway then would change the instructions being executed by that
thread.

Two checks can refuse a function replacement.

The build determines whether replacing a function reaches every call, and
records the result. Inlined copies, specialised clones and bodies merged with
an identical function keep running the original code, because calls to them do
not go through the function's entry. An optimized binary does not keep enough
information to find all of these copies afterwards, so
`tools/analyze_coverage.py` finds them at build time, and the runtime refuses
any operation that contradicts the recorded result.

The write itself needs a claim about which threads can reach the target. A
thread that executes code while several of its bytes change can crash, so a
quiescence policy that cannot account for every thread refuses the write.

## Choosing a workflow

| you want to | use | where |
|---|---|---|
| read or change a property, click something, trigger an action | `agentctl.py call` | [Basic control](#basic-control) |
| watch the process's activity | `agentctl.py events` and `history` | [Basic control](#basic-control) |
| take a screenshot of the cube | `cube.capture` | [Basic control](#basic-control) |
| run your own C++ inside the process | a snippet | [Runtime-native snippets](#runtime-native-snippets) |
| change the cube's appearance | one of the prebuilt scene snippets | [Ready-made scene modifications](#ready-made-scene-modifications) |
| compile a source file and run it in one step | `agentctl.py snippet SOURCE` | [Project-aware on-demand compilation](#project-aware-on-demand-compilation) |
| load an edited snippet into the running process without restarting it | `agentctl.py reload` | [Editing a loaded snippet without restarting](#editing-a-loaded-snippet-without-restarting) |
| change the behavior of an existing function | a patch module | [Replacing a function](#replacing-a-function) |
| do that from inside a snippet | `patch_bind` on the host ABI | [Binding a replacement from a snippet](#binding-a-replacement-from-a-snippet) |
| read or write arbitrary process memory | `--unsafe-agent` | [Unsafe memory and symbols](#unsafe-memory-and-symbols) |

## Assumptions and limits

The tooling assumes the following:

- Linux on x86-64, GCC, and Qt 6.4 or later. The entry patcher is written only
  for that combination.
- The target function was built with a reserved entry area. The build supplies
  `-fpatchable-function-entry=20,0`, `-fno-lto` and `-fno-ipa-icf` for
  `src/cube_step.cpp`, and the source file does not contain any attributes for
  this. Preparing one of your own functions is a change to the build, so the
  application's logic does not have to change.
- The build directory still exists. The coverage manifest is read from a path
  compiled into the binary, so an executable moved away from its build tree
  does not find its manifest and refuses every activation.
- A module reads application types at offsets fixed when it was compiled, so it
  records the host headers used to compile it, and a host built from other
  declarations refuses it (see "Refusing a module built against a different
  host interface").

The tooling has these limits:

- It does not relocate an arbitrary prologue. A function without a prepared
  entry area is redirected only when the decoder recognises each of its opening
  instructions and no branch in its body jumps into the bytes occupied by those
  instructions (`src/agent/prologue_relocation.h`); otherwise the bind is
  refused.
- It does not make installing the gateway atomic, because the install writes
  the whole reserved area. Choosing a replacement afterwards is one aligned
  pointer store, and that store is atomic. When several threads may run the
  target, every one of them must be accounted for before the install, so a
  quiescence policy that cannot account for every thread refuses it.
- It does not drain the calls in progress. A store into the slot affects the
  next call that loads the slot, and a call already in progress continues in
  its current code.
- It does not unload modules. The host keeps every module that loaded
  successfully and closes a module whose load failed.
- It does not reflect application state that is held outside QObjects. The
  semantic registry covers the main window's QObject tree and explicitly
  registered objects; other state needs a generated or hand-written adapter.
- It does not invoke methods with arguments. `object.invoke` handles methods
  without arguments.
- It does not reach objects with affinity to a worker thread from the socket
  handler. QObject property operations run on the GUI thread, so for such an
  object, queue a native snippet on the `object` executor with that object as
  its target.
- It does not recover a variable removed by the optimizer. The agent can read
  DWARF and assembly where they still show the value, or install a rebuilt
  probe in the running process that computes the value the next time the code
  runs.
- It does not tell whether a module is correct. When the module's interface
  record agrees with the host's, the offsets compiled into the module describe
  the types in this process. The module's use of those offsets is not checked.

## Cleanup and troubleshooting

Apart from files that you ask for, such as a stash file, the application
creates only its socket, and it removes the socket on a clean exit. A process
killed with `SIGKILL` leaves a stale `/tmp/qtra-agent-<uid>.sock`. The next
start tries to connect to it and removes the file when the connection is
refused or finds no server. When the attempt fails in another way, the start
reports that it could not prove the existing socket stale; delete the file and
start again.

| symptom | cause |
|---|---|
| `patch.activate` refused with "no coverage manifest" | the build did not record whether replacing the function reaches every call. Use a preset with `PATCH_READY` on; all three presets in `CMakePresets.json` have it on. |
| `patch.activate` refused with two build ids in the error | the manifest beside the binary describes a different build. Rebuild, or run the binary described by the manifest. |
| a module refused with a list of headers that differ | the module was compiled against declarations that differ from those used to build the running host. Rebuild it from the headers used to build the host; it then loads into the running host. |
| `snippet.run` succeeded but the change does not show | the code that owns the written value recomputes it every tick. See [Changing a value recomputed every frame](#changing-a-value-recomputed-every-frame). |
| a rebuilt snippet runs its old code | `dlopen()` keys objects by pathname and returned the handle of the object already loaded from that path. Use `agentctl.py reload`. |
| queued `render` work waits while the window is hidden | the compositor has stopped sending frame callbacks to the hidden window. A 100 ms watchdog then drains the queue through `grabFramebuffer()`, so the work runs anyway. |
| `unknown_parameter` | the command does not read that parameter, and the error lists the parameters it reads. |
| `agentctl.py` cannot connect | it waits up to 10 seconds (`--wait`) for an application that is still starting, so it can be run immediately after starting the application; after that, its error contains the socket path that was tried. The application prints the path of its socket. Both default to `/tmp/qtra-agent-<uid>.sock` (`RuntimeAgent::defaultSocketName`), in the directory given by `TMPDIR` when it is set. `QT_RUNTIME_AGENT_SOCKET` replaces the default path for both; otherwise give a custom path to the application with `--agent-socket` and to `agentctl.py` with `--socket`. |
| cmake cannot find Qt | install the distribution's Qt 6 development packages, or point `CMAKE_PREFIX_PATH` at another installation. |
| no display, or no OpenGL context | `./scripts/run_xvfb.sh` starts the application with software rendering, on a virtual X display when `DISPLAY` is unset. `scripts/install_deps_debian.sh` installs Xvfb and Mesa. |
| the build oracle reports an ambiguous compilation context | the application and the self-test both compile `src/cube_step.cpp`. Give `--context` enough of the output path of one object listed in the error, such as `qt_runtime_cube.dir/src/cube_step.cpp.o`, to make the match unique. |
| a snippet run is refused, and the error mentions an executor | Qt widget work belongs on `gui`, work on an object with affinity to another thread on `object`, and OpenGL work on `render`. |
| `agent_snippet_audio_pulse` is missing | the PulseAudio development files were not installed when cmake ran. Install `libpulse-dev` and build again; cmake skips only that target. |

## Terms

| term | meaning |
|---|---|
| client | any local program that speaks the JSON-lines protocol, such as `agentctl.py` |
| host | the running application, and its interface for native modules |
| snippet | a shared object exporting `runtime_agent_snippet_init` |
| executor | the Qt context used to run a snippet: `gui`, `object` or `render` |
| patch module | a shared object exporting a replacement for the step function |
| patch site | a resolved function entry and the area prepared at it |
| gateway | the code written at an entry; it jumps through a slot |
| continuation | the address of the code that continues into the original function |
| binding | one module's claim that the entry should reach its replacement |
| generation | a retained replacement and its owner. Released generations stay mapped, because a thread can be between reading the slot and jumping |
| build oracle | the tooling that derives a module's compiler command from `compile_commands.json` |
| coverage manifest | the build's record of aliases, clones, preparation, identity, and the threads that reach the target |

## Validation

```bash
./scripts/validate.sh
```

The script builds three Release configurations and runs the whole CTest suite
in each one (`scripts/build.sh` ends with `ctest --preset <preset>`): ordinary
`-O3` with branch protection off, `-O3` with GCC LTO, and `-O3` with Intel
CET/IBT. `ctest --preset release -N` lists the tests. Each configuration runs
them against its own binary, and among them are:

- the two raw hotpatch tests;
- the admission-order checks;
- thread accounting;
- the state found by a second adapter after the first one is gone;
- a redirect through the GOT of a function already resolved by the loader;
- the contents of an entry when its page cannot be made executable again;
- the effect of destroying the agent on module code that is still running;
- how a host without an interface record treats a module that has one;
- the kangaroo planet's physics and the tesseract's maths;
- the Python tests. They cover, among other things, the transformation of
  compilation commands, the replay of retained events, quiet event streams,
  the behavior of the socket protocol, and activation over the socket.

For each configuration, the build oracle then derives a fresh `-O3`
shared-object command from that build's `compile_commands.json`, compiles
`patches/wobble_patch.cpp` with it, and runs the same redirect and rollback
test on the result.

Every run calls the optimized built-in function, installs an x86-64 entry
redirect, checks the replacement behavior, rolls back by storing the
continuation's address into the gateway's slot, and checks the original
behavior again. The CET configuration also checks that `ENDBR64` is kept, that
the gateway is written into the NOP area after it, and that a replacement
entry point without `ENDBR64` is rejected.

`./scripts/validate.sh --with-gui` adds a smoke test (`tools/smoke_test.py`)
that operates the running application through the agent.

[`docs/validation.md`](docs/validation.md) lists the individual commands and
the expected test names, and shows how to inspect a prepared entry by hand.

## Architecture

```text
                       external model / operator
                                  |
                       JSON-lines over AF_UNIX
                                  |
       +--------------------------v--------------------------+
       | RuntimeAgent, in the application GUI thread         |
       |                                                     |
       | QObject registry       event publisher              |
       | semantic actions       operation lifecycle          |
       | DSO/snippet loader     symbol + unsafe memory API    |
       | patch bindings         x86-64 entry gateway          |
       +-----------+-----------------------+-----------------+
                   |                       |
          queued Qt invocation       paintGL callback queue
                   |                       |
             GUI/object loop          current GL context
                   |                       |
       +-----------v-----------------------v-----------------+
       | MainWindow / CubeWidget / QtConcurrent demo job      |
       +------------------------------------------------------+

       compile_commands.json + source
                   |
          agentctl.py compile
                   |
             exact GCC context
                   |
                snippet.so
```

Normal control goes through the semantic interface: QObjects, their properties
and their actions. Raw symbols, access to private fields, memory writes and
machine-code patching bypass that interface, and a client uses them only
deliberately.

## Prerequisites on Debian/Ubuntu-like systems

[The dependency script](scripts/install_deps_debian.sh) lists and installs the
required packages:

```bash
sudo ./scripts/install_deps_debian.sh
```

The application needs these Qt 6 components: Core, Gui, Widgets, Network,
Concurrent, OpenGL and OpenGLWidgets. The CMake project requires Qt 6.4 or
later.

One snippet has a dependency of its own. `agent_snippet_audio_pulse` reads the
system audio mix through PulseAudio, and on Debian-like systems that needs the
`libpulse-dev` package. The dependency script does not install it. The
build looks for it with `pkg-config` and skips only that target when it is
missing, so everything else configures and builds either way. Install it to
get the beat visualizer:

```bash
apt-get install -y --no-install-recommends libpulse-dev
```

## More builds

`./scripts/build.sh release` runs these three commands as background work
(`tools/cpu_weight.py`):

```bash
cmake --preset release
cmake --build --preset release --parallel
ctest --preset release
```

`release` asks for `-fcf-protection=none`. Distributions ship GCC with branch
protection on by default, so a build without that flag emits landing pads and
has the IBT property note. Such a build would duplicate the CET build instead
of serving as its control.

Two more builds test the patcher against other code generation. In the LTO
build, `-fno-lto` on the target's source file keeps the target's body out of
link-time optimization, so callers in other files cannot inline it:

```bash
./scripts/build.sh release-lto
```

In the Intel CET/IBT build, the entry begins with a landing pad, and the
patcher must keep it intact:

```bash
./scripts/build.sh release-cet
```

The build exports `compile_commands.json`, and the build oracle reads the
compiler, include paths, macros, language, target and ABI settings from it.
With GCC and Clang, the build passes `-ffile-prefix-map`, so debug information
and `__FILE__` contain `/qtra/source` and `/qtra/build` in place of the
checkout and build directories. `hello` reports their actual locations as
`sourceDir` and `buildDir`. To display source in GDB, use
`set substitute-path /qtra/source /path/to/checkout` and
`set substitute-path /qtra/build /path/to/build`.

## Run options

Without a display of your own, use the wrapper. It starts the application on
an Xvfb display and forces Mesa software rendering:

```bash
./scripts/run_xvfb.sh
```

By default the Unix socket is:

```text
/tmp/qtra-agent-<uid>.sock
```

Override it with `--agent-socket PATH` or `QT_RUNTIME_AGENT_SOCKET`.
Add `--unsafe-agent` to enable raw memory reads and writes and the command that
crashes the process on purpose. Snippets and function patches do not need this
option, so the commands below work without it.

## Basic control

```bash
python3 tools/agentctl.py call hello
python3 tools/agentctl.py call cube.state
python3 tools/agentctl.py call object.tree --params '{"maxDepth":3}'
python3 tools/agentctl.py call object.describe \
  --params '{"objectName":"cubeView","includeValues":true}'
python3 tools/agentctl.py call object.set \
  --params '{"objectName":"cubeView","property":"angularVelocity","value":180}'
python3 tools/agentctl.py call action.trigger \
  --params '{"objectName":"actionWireframe"}'
python3 tools/agentctl.py events --prefix operation. --prefix patch. --seconds 60
python3 tools/agentctl.py history --after 100 --prefix operation.
```

`--seconds` sets the maximum duration of the `events` stream. `--timeout` is a
different setting. It is a client option, so it goes before the subcommand
name, and it sets the maximum wait of a single read. When the stream is quiet,
the client starts another read interval, so raising `--timeout` does not
extend the session.

The protocol sends one compact JSON object per line. A request has `id`,
`command` and `params`. A reply has the request's `id`, `ok`, and either
`result` or `error`. An event has `event`, a monotonically increasing
`sequence`, `monotonicNs` and `data`.

See [`docs/protocol.md`](docs/protocol.md) for the list of commands.

## Runtime-native snippets

A snippet is an ordinary ELF shared object with one stable exported initializer:

```cpp
extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet*
runtime_agent_snippet_init();
```

The descriptor returned by the initializer points to a function that receives
a `RuntimeAgentHost`. The host ABI provides logging, structured events, QObject
lookup, dynamic-symbol lookup, the request's JSON, the reporting of completion
or failure, and monotonic time.

Each module built by this project exports only that initializer.
`limit_module_exports` in `CMakeLists.txt` compiles the module with hidden
visibility and links it with `include/agent/agent_module.map`, and the build
oracle (`agentctl.py compile`) does the same when the compile context has
hidden visibility. Every other symbol binds to the module's own definition, so
a function-local static of an inline function, or a static data member of a
class template, belongs to the module. If such data were exported, GCC would
mark it `STB_GNU_UNIQUE`, the dynamic linker would give the whole process one
copy of it, and a newer generation of the module would keep using an older
generation's copy (`tests/test_module_statics.py`). Calls into the host and
into Qt remain ordinary imports.

The sample `snippets/inspect_cube.cpp` is compiled with GCC's
`-fno-access-control` on purpose. It includes the application's own header and
reads and writes private `CubeWidget` fields directly. Doing so bypasses
setters, signals, clamping, undo and every other invariant, and the unsafe
native path exists for exactly this kind of access.

Load and run a prebuilt snippet:

```bash
python3 tools/agentctl.py snippet \
  build/release/agent_snippet_inspect.so \
  --executor gui \
  --request '{"nudgeAngle":15,"setSpeed":120}'
```

To run a snippet inside the next OpenGL paint callback:

```bash
python3 tools/agentctl.py snippet SOME_RENDER_SNIPPET.so \
  --executor render --request '{}'
```

The prebuilt `agent_snippet_render_probe.so` reports the current GL context,
thread, vendor, renderer, viewport, program, framebuffer, and sample count from
inside `paintGL()`.

To run a snippet on the event loop of a selected QObject's thread:

```bash
python3 tools/agentctl.py snippet SOME_SNIPPET.so \
  --executor object --target-name cubeView --request '{}'
```

### Ready-made scene modifications

Eight prebuilt snippets change the widget's rendering. Each installs a direct
connection to `CubeWidget::frameRendered`. The widget emits this signal at the
end of `paintGL()`, while the context is still current and the depth buffer
still holds the cube, so a hook connected to it gets correct occlusion without
changes to `paintGL()`.
All eight read private `CubeWidget` state for the frame's angle, scale, tint,
elapsed time, and projection, and all eight are compiled with
`-fno-access-control`.

```bash
python3 tools/agentctl.py snippet \
  build/release/agent_snippet_orbit_sphere.so --executor render --request '{}'
python3 tools/agentctl.py snippet \
  build/release/agent_snippet_catmull_clark.so --executor render --request '{}'
python3 tools/agentctl.py snippet \
  build/release/agent_snippet_mobius_ring.so --executor render --request '{}'
python3 tools/agentctl.py snippet \
  build/release/agent_snippet_pillow_cube.so --executor render --request '{}'
python3 tools/agentctl.py snippet \
  build/release/agent_snippet_jack_in_the_box.so --executor render --request '{}'
python3 tools/agentctl.py snippet \
  build/release/agent_snippet_audio_pulse.so --executor render --request '{}'
python3 tools/agentctl.py snippet \
  build/release/agent_snippet_kangaroo_planet.so --executor render --request '{}'
python3 tools/agentctl.py snippet \
  build/release/agent_snippet_tesseract.so --executor render --request '{}'
```

| module | effect | parameters |
| --- | --- | --- |
| `agent_snippet_orbit_sphere` | shaded sphere on a tilted orbit | none |
| `agent_snippet_catmull_clark` | replaces the cube with its Catmull-Clark subdivision surface, keeping the six face colors | `level` 0 to 5, default 2 |
| `agent_snippet_pillow_cube` | turns each side into a stuffed pillow panel with sewn edges and stitching | `puff`, `roundness`, `tuck`, `resolution`, `seam`, `stitches`, `fabric` |
| `agent_snippet_mobius_ring` | a rotating Mobius strip with a translucent surface and an opaque rim | `radius`, `width`, `tilt`, `spin`, `alpha`, `edgeInset` |
| `agent_snippet_jack_in_the_box` | hollows one face and puts a sprung jack inside it | `side`, one of `front`, `back`, `left`, `right`, `top`, `bottom`, default `front`; the spring's `zeta`, `stiffness`, `damping`, `smoothing`, `defaultTuning`, and `chart`; see [Tuning the jack's spring](#tuning-the-jacks-spring) |
| `agent_snippet_audio_pulse` | sets the cube's angle, tint and scale and draws geometry around it from the system audio mix | `device`, `sensitivity`, `dynamicRangeDb`, `events` |
| `agent_snippet_kangaroo_planet` | turns the cube into a planet with a mob of kangaroos on it, under the cube's real gravity | `mob`, `gravity`, `water`, `seed`, `inertia`, `spinShare`, `contours`, `events`, `hopEvents`; see [A planet with kangaroos on it](#a-planet-with-kangaroos-on-it) |
| `agent_snippet_tesseract` | turns the cube into a tesseract that rotates through the fourth dimension, shown in perspective, stereographically or sliced | `view`, `direction`, `sweep`, `position`, `rates`, `faces`, `corners`, `events`; see [A tesseract](#a-tesseract) |

### Switching the scene modifications on and off

Each of the eight snippets adds a checkable entry to the application's Cube
menu when it is loaded, below a separator that divides the entries added at
run time from the application's own:

| entry | shortcut | object name |
| --- | --- | --- |
| Orbiting sphere | `Ctrl+Shift+O` | `actionOrbitSphere` |
| Catmull-Clark | `Ctrl+Shift+C` | `actionCatmullClark` |
| Mobius ring | `Ctrl+Shift+M` | `actionMobiusRing` |
| Pillow mode | `Ctrl+Shift+P` | `actionPillowMode` |
| Jack in the box | `Ctrl+Shift+J` | `actionJackInTheBox` |
| Beat visualizer | `Ctrl+Shift+B` | `actionBeatVisualizer` |
| Kangaroo planet | `Ctrl+Shift+K` | `actionKangarooPlanet` |
| Tesseract | `Ctrl+Shift+T` | `actionTesseract` |

The application's code does not refer to these snippets, and it must not,
because they are separate shared objects that may not be loaded at all. Each
entry is therefore created by its snippet once the snippet is in the process,
and the entry's handler is code inside that module. This is one more reason
why the host does not unload a loaded snippet.

Because the entry is an ordinary `QAction` in the application's object tree, the
semantic API can trigger and query it like any other action:

```bash
python3 tools/agentctl.py call action.trigger --params '{"objectName":"actionPillowMode"}'
python3 tools/agentctl.py call object.get \
  --params '{"objectName":"actionMobiusRing","property":"checked"}'
```

The same toggle is available over the socket as the request
`{"toggle": true}`, and the checkbox shows the effect's state whichever way it
was switched:

```bash
python3 tools/agentctl.py call snippet.run \
  --params '{"moduleId":1,"executor":"render","request":{"toggle":true}}'
```

A menu click arrives on the GUI thread while no OpenGL context is current, and
both installing and removing need a current context, so the handler defers the
work to the next `paintGL()` through `CubeWidget::enqueueRenderCallback()`; a
context is current there. Parameters are kept while an effect is switched off:
a snippet keeps its most recent parameter values and uses them again when it
is switched back on.

A second copy of the same snippet, loaded from a different path, does not add a
second entry. That entry would have the same name but control different state,
so the module that was loaded first keeps the menu entry, and the later one can
be reached only through its own `moduleId`.

**The mesh replacements exclude each other through claims recorded in the
stash.** Five of the eight snippets replace part of the mesh. `catmull_clark`,
`pillow_cube`, `jack_in_the_box`, `kangaroo_planet` and `tesseract` each
displace a region of the widget's vertex buffer by overwriting it with zeros,
and they record this in the host's byte stash: the displaced originals under
`cube.vertexBuffer/<offset>+<length>`, and beside them a claim that says a
displacement is in effect. Before installing, a snippet checks whether any
claim overlaps its region. When one does, the snippet refuses to install and
reports the region and the snippet that holds the claim.

A claim records a float range, so the overlap of two claims is computed
arithmetically: a one-face displacement and a whole-mesh one are compared
directly, and neither snippet has to guess the other's granularity. A snippet
also does not need a list of the other snippets, so a snippet written later is
taken into account without changes to the existing ones.

A check of the values also runs, and it answers a different question: the
claim identifies the snippet that holds a region, and the values show whether
the region is displaced right now. Both checks are needed. A release that could
not recover the originals leaves a region of zeros without a claim, and if a
later install recorded those zeros as the originals, the face would be lost
permanently:

```text
floats 0..36 of the widget's mesh are already displaced by "hollow one side of
the cube and hide a jack in the box in it"; saving the values written by that
module as the originals would lose the real originals
```

A byte record can remain after its claim is released, so a region can be free
while its record still identifies the snippet that displaced it last. Two rules
decide whether that record stops a later install, and they work at different
granularities on purpose.

Claims are compared arithmetically. `cube_mesh::overlappingClaim` reads every
`/claimed` entry from `stash_list` and intersects the float ranges, so it finds
the overlap of a six-vertex displacement and a thirty-six-vertex one whatever
offsets they use.

Records are compared by exact key. `stash_put` refuses an overwrite when an
entry under *that key* belongs to another snippet, and returns -2 so that the
caller can report it. Two snippets that need the same key therefore exclude
each other: `pillow_cube` is refused when a `catmull_clark` record remains at
`cube.vertexBuffer/0+216`, and the refusal contains the key. Two snippets at
different granularities do not exclude each other: `jack_in_the_box` writes its
record at `cube.vertexBuffer/0+36`, a different key, so it installs even though
that range lies entirely inside the record above.

The host compares only exact keys, on purpose. To know that `0+216` and `0+36`
describe overlapping float ranges, `stash_put` would have to parse a key
schema, and the byte store described below does not interpret the data in its
entries. Ownership by exact key is the strongest rule available to a store that
does not read its keys. Range arithmetic needs the meaning of a key, so it
belongs to the application: the overlap test is in `snippets/cube_mesh.h`, next
to the definition of the mesh layout. `stash_list` reports every key with its
owner, and that is all the information an application needs to build such a
test.

This has a consequence for the meaning of an entry. Further down, an entry is
declared to hold *the data displaced by the displacement currently in effect*.
A `catmull_clark` record at `0+216` stops matching that declaration once
`catmull_clark` has released and the jack owns `0+36` inside it. A repair
module that replayed `0+216` would write the widget's original vertices over
the face held open by the jack. The mesh stays intact, because the jack replays
only onto its own zeros and declines when the face holds anything else. The
record is stale all the same: the host does not parse keys, so it does not
detect that, and the claims do not mark it. A client clears an unclaimed record
with `stash.drop`.

When an install started from the menu is refused, the only visible sign is that
the checkbox returns to unchecked. The reason is in the module's log line and in
the result of the same install requested over the socket.

The overlays work differently: the sphere, the ring and the beat visualizer
only add draw passes, so they do not take a claim, and they combine with each
other and with any of the mesh replacements.

Each snippet also accepts `{"restore": true}` to remove its effect. The
Catmull-Clark and pillow snippets must suppress the widget's own draw call,
because `paintGL()` calls `glDrawArrays(GL_TRIANGLES, 0, 36)` with the count as
a constant in compiled code, so that call draws only 36 vertices. These two
snippets save the widget's 36 original vertices, overwrite them with zeros so
that the widget's draw call rasterizes only degenerate triangles, and write the
saved vertices back on `restore`.

The pillow's six panels are separate grids that share their border curves, so
the surface is closed while each panel has its own normals along the seam, and
the seam is shaded as a crease. The pillow's parameters interact: when `puff` is
much larger than the corner radius set by `roundness` and `tuck`, the panel
centers are as far from the middle as the corners, and the silhouette becomes a
ball. `fabric` fades the six saturated face colors toward a linen tone; its
default of 0 keeps the colors exactly as the widget draws them. When the loaded
module is run again, it keeps every parameter omitted from the new request.

Run a loaded module again, so that its static state is updated:

```bash
python3 tools/agentctl.py call snippet.run \
  --params '{"moduleId":2,"executor":"render","request":{"level":4}}'
python3 tools/agentctl.py call snippet.run \
  --params '{"moduleId":3,"executor":"render","request":{"restore":true}}'
```

Loading a *different* path gives a separate module with its own copy of that
state; for these snippets, that means a second draw hook beside the first.
`agentctl.py snippet SOURCE --context ...` writes the module to a new path
every time, so `dlopen()` does not return an already loaded object, and
recompiling one of these snippets and running it again adds a second copy.

Loading the *same* path twice is safe. The agent records a new module id for
each load, but `dlopen()` returns the same handle, so both ids refer to one copy
of the module's static state, and the second run reports that the modification
is already installed and does not install another. Either id works as
`moduleId`.

### Tuning the jack's spring

The jack's head is a mass on a spring, pulled toward a target that rises from 0
to 1 as the open side turns toward the camera and decreases again as it turns
away:

```text
x'' = k (r - x) - c x'
```

`k` and `c` are per unit mass. The defaults, `k = 62` and `c = 2.2`, put the
poles at -1.10 ± 7.80j: a natural frequency of 1.25 Hz and a damping ratio of
0.14, about a seventh of critical damping. A unit step would overshoot by 64%,
and each peak of the ringing would be 41% as high as the one before. The one
ratio determines both the overshoot and the duration of the ringing, so
changing the damping changes both together. Instead, the target passes through
a first-order filter with a time constant of 0.18 s before it reaches the
spring. The filter adds a pole at -5.6 on the input side and does not move the
oscillator's poles, so it reduces the first swing and does not change the
decay.

Requests change the tuning while the jack runs, and the change applies from
the next frame:

| request | effect |
| --- | --- |
| `{"zeta": 1}` | damping ratio; sets `c = 2 zeta sqrt(k)` |
| `{"stiffness": 62}`, `{"damping": 2.2}` | `k` and `c` directly |
| `{"smoothing": 0.18}` | the filter's time constant in seconds; 0 passes the target straight through |
| `{"defaultTuning": true}` | restores the defaults |
| `{"chart": true}` | draws charts over the cube: the head and its target as they move, the poles in the s-plane, and the response from rest on each pass, with one curve per tuning and its measured first swing, so tunings tried one after another are shown side by side; `false` removes the charts, and so does removing the jack |

Every reply includes `tuning`: the values, `zeta`, `naturalHz`, the `poles` and
`stepOvershootPercent`, the overshoot of a unit step. After each pass of the
open side past the camera, a `jack.peaked` event reports how far the first
swing went, as `peak` and as `overshootPercent` beyond fully out, and when a
pass reaches fully out, the snippet also emits one `jack.popped` event.
Measured on the cube at its default rate of 75 deg/s:

| tuning | unit step overshoot | first swing measured |
| --- | --- | --- |
| defaults, zeta 0.14 | 64.2% | 21.8% |
| zeta 1 | 0% | -0.4% |
| zeta 0.05 | 85.4% | 32.7% |
| zeta 0.03 | 91.0% | 35.6% |
| defaults, filter off | 64.2% | 49.1% |

The measured swings are smaller than the unit-step figures because the side's
sweep raises the target gradually. For this linear system, a rise that does not
decrease is a step smoothed by a kernel that is not negative anywhere, so the
response to it peaks no higher than the response to the step. Below the
default damping, the first swing grows only a little, but the ringing lasts
much longer: the decay's time constant `1 / (zeta * omega_n)` is 0.9 s at the
defaults and 4.2 s at zeta 0.03.

The integrator is semi-implicit Euler, with steps limited to 50 ms. With step
`h` it is stable while `k h^2 + 2 c h < 4` and `c h < 2`; requests are limited
to `k` between 1 and 200 and `c` up to 30, and these limits keep both
conditions true at the longest step. The end stop at 1.75 is above every swing
produced by the default tuning, and it stops a step large enough to move the
head out of the scene.

### Changing the application's own dialogs

`agent_snippet_about_signature` adds a line to the About box of a process that
is already running, without an edit to `src/main_window.cpp` and without a
restart:

```bash
python3 tools/agentctl.py snippet \
  build/release/agent_snippet_about_signature.so \
  --executor gui --request '{"line":"claude was here"}'
```

The snippet installs an application-wide event filter. The filter receives a
`QMessageBox`'s `QEvent::Show` before the box appears on the screen, so the
application builds its dialog exactly as it always does, and the snippet
appends the line to the box's text at that point.

Appending keeps this correct. The wording is in a lambda in `main_window.cpp`,
and a snippet that depended on it would have to find that string literal in
the compiled code. The filter depends only on the text produced by the
application at run time: it appends the line to that text and does not depend
on its contents.

Reading the text back while the dialog is open gives:

```text
An optimized Qt 6/OpenGL process with semantic RPC, runtime-compiled C++
snippets, and function replacement by entry rewriting.

claude was here
```

`{"restore": true}` removes the filter and reports the number of dialogs it
changed.

### Changing a value recomputed every frame

`agent_snippet_audio_pulse` moves and colours the cube from the audio the
machine is playing. It follows a rule that applies to any process this tooling
works on: change a value through the code that writes it.

A value recomputed by the target every frame has an owner: the code that writes
it on each tick. Only writes made through that owner persist. A write to the
same field from anywhere else succeeds, and the field holds the new value for
part of a frame, but the next tick overwrites it before anything draws with it.
The write fails silently, so a write in the wrong place looks like a bug in your
own code.

The cube's tint is such a value. `advanceAnimation()` writes `m_angleDegrees`,
`m_tint` and `m_scale` from the step function's output once per tick, before
the next `paintGL()` reads them. Setting the tint from the `frameRendered`
hook, where the other scene snippets do their work, therefore has no effect.

This snippet therefore uses two mechanisms at once, each for the values it can
change:

| mechanism | changes | reason |
| --- | --- | --- |
| a host patch binding | the cube's angle, tint and scale | the widget recomputes all three every tick from its step function's output, so a replacement of that function sets them on every tick |
| `frameRendered` hook | the geometry drawn around the cube | it runs while the context is current and the depth buffer still holds the cube, so the cube occludes the drawing without extra work |

The snippet asks the host, through `patch_bind`, to bind the snippet's own step
function, and it releases that binding when it is switched off. The application
does not hold a function pointer for this: the host rewrites the target
function's entry and records the binding, so when this binding is released, a
replacement bound after it stays in effect.

```bash
python3 tools/agentctl.py snippet \
  build/release/agent_snippet_audio_pulse.so --executor render --request '{}'
python3 tools/agentctl.py --timeout 12 events --prefix audio.
```

The snippet reads audio from PulseAudio's `@DEFAULT_MONITOR@`, the monitor of
the current default sink, so it follows the machine's current output without
being told the device. A capture thread runs a 2048-point FFT every 512 samples
and reduces it to 64 log-spaced bands. It detects onsets from the spectral
flux, with a separate detector over the low bands for kicks, and estimates the
tempo from the median interval between onsets. The GUI thread only copies the
result struct.

Each detected onset is published as an `audio.beat` event with its strength,
its spectral centroid and the current tempo estimate, so a client can consume
the analysis without drawing anything. `{"events": false}` turns the events
off. `sensitivity` and `dynamicRangeDb` adjust the detection and the display
range, and `device` selects a monitor source explicitly.

Its CMake target is built only when a `pkg-config` check finds
`libpulse-simple`. On a machine without that library, cmake skips this target
and configures everything else normally.

### A planet with kangaroos on it

`agent_snippet_kangaroo_planet` turns the cube into a small planet and puts a
mob of kangaroos on it:

```bash
python3 tools/agentctl.py snippet \
  build/release/agent_snippet_kangaroo_planet.so --executor render --request '{}'
```

Each face becomes an Australian landscape and keeps its original hue: pink salt
lakes on the magenta face, eucalypt woodland on the green one, Mitchell grass
plains on the yellow one, coastal heath on the blue one, red dunes and spinifex
on the red one, and a white salt crust on the cyan one. Every face has a
billabong and grass; the mob grazes the grass down, and it grows back. Every
face except the salt crust has gum trees, and the grassland has a kangaroo road
sign. The kangaroos hop, graze on five legs with the tail and forepaws planted,
drink, lick their forearms, box, and thump the ground when something startles
them, and then the whole mob bolts. One mother carries a joey that looks out of
her pouch when she is settled. Another has a joey at foot that dives into her
pouch at an alarm and climbs out again when the mob is calm.

The motion is computed from the physics of a uniform solid cube that turns on a
fixed axle:

- Gravity is the cube's own, computed exactly in `snippets/cube_gravity.h`. It
  points at the centre only along the lines through face centres, edges and
  corners, and everywhere else it tilts toward the nearest face centre.
  Measured against gravity, a face is a bowl: walking from its centre to an
  edge gains as much potential energy as climbing 0.28 half-sides at the
  centre's gravity. The kangaroos lean into that slope, and the water collects
  at the centres. The grass and the trees grow along the local "up", and near
  an edge "up" leans toward the edge.
- The kangaroos are simulated in the cube's own rotating frame. A body in that
  frame feels a centrifugal push away from the axle, a Coriolis force sideways
  to its motion, and, while the spin rate changes, an Euler force as the ground
  turns under it. Hops therefore curve, and the hop planner aims to one side to
  allow for the curve.
- The billabongs lie on equipotential surfaces of gravity plus the centrifugal
  term. The snippet solves for the level that holds the planet's water whenever
  the spin changes, so as the spin rises, the water runs off the faces nearest
  the axle and onto the faces furthest from it, and on a fast planet it lies in
  long lakes across the parts of each face furthest from the axle. Water
  collects only where the ground holds it down with at least a quarter of the
  surface gravity, because the lowest potential on a spinning planet is where
  that hold is weakest: water that collected wherever the hold was merely
  positive would form walls.

When you spin the cube up with `Ctrl++`, the planet's gravity stops holding the
mob, at the corners first. With the default gravity of 14 at a face centre:

| spin | presses from 75 deg/s | what happens |
| --- | --- | --- |
| 75 deg/s | 0 | near the face centres gravity already tilts by up to 24 degrees |
| 101 deg/s | 1 | the jolt startles the mob, and it stampedes |
| 137 deg/s | 2 | the corners furthest from the axle can no longer hold anything |
| 185 deg/s | 3 | 15% of the surface cannot hold anything, and the kangaroos hunker down instead of hopping |
| 249 deg/s | 4 | 60% of the surface cannot hold anything, and the mob is thrown into space |

A kangaroo that is thrown off tumbles away, and a few seconds later the snippet
drops it over the face that holds best, from as high up as the planet will
still pull it down. When you slow the cube down, the mob returns within
seconds.

The mob's motion changes the planet's spin. Every push-off and landing changes
a kangaroo's angular momentum about the axle, and the planet takes the opposite
change, because the axle is fixed and that component is conserved between
them. The snippet binds its own step function with `patch_bind`, because the
step function owns the angle, and adds the spin transferred from the mob; the
cube's motor then returns the rate to its setting over a few seconds. A
stampede changes the planet's spin by up to about 10 deg/s. `inertia` sets the
planet's moment of inertia about its axle. Its default of 40 already makes the
planet react far more than a real planet would; smaller values make it react
even more.

The planet turns on its own axle at the cube's set rate, plus a share of the
rate change made by a step function bound before it. The binding calls that
earlier step function and keeps its tint and scale, so the beat
visualizer still pulses the planet's size and colour with the music.
`spinShare`, 0.5 by default, is the fraction of that function's rate changes
passed on to the planet, and each change is passed on through a lag of 0.06
seconds, so a beat arrives as a surge instead of a jolt. A jolt startles the mob: the
alarm depends on how sudden a change is, and a jolt throws an animal that is in
the air. With a song at 3.7 beats a second and the cube set to 162 deg/s, the
default share speeds the planet up by about 40 deg/s, with a surge of about
10 deg/s on each beat, and in two simulated minutes 4 kangaroos are flung and 2
alarms go off. When the kicks are passed on whole and without the lag, the
planet reaches 291 deg/s, 54 kangaroos are flung, and an alarm goes off every
eight seconds, the minimum interval between the mob's alarms.
`{"spinShare": 0}` keeps the planet at the set rate, and `1` passes on all of
the change, still smoothed by the lag. The same share applies to a patch that
changes the rate; the wobble patch, for example, halves it.

The snippet uses three mechanisms, each for one part of the state:

| mechanism | use |
| --- | --- |
| the widget's vertex buffer | the planet draws all six faces itself, so it displaces and claims the widget's cube like the other mesh replacements, and the planet and the other mesh replacements refuse each other |
| `frameRendered` | the scene, drawn while the context is current |
| a host patch binding | the angle; the mob's pushes change the spin through it |

Two rules apply to any snippet that simulates something in the turning cube's
frame:

- **Read the rate from the turn, not from the angle.** The drawn angle changes
  without any rotation when the cube is reset, when `angleDegrees` is set, or
  when a snippet nudges it, and the step function returns its angle modulo 360,
  so one tick in every revolution looks like a turn of almost -360 degrees. If
  either change is read as a rate, a single frame gets a spin of thousands of
  degrees a second, and the centrifugal term at that rate throws everything off
  the planet within that frame. The snippet takes the rate from its own step
  function's record of each turn, unwrapped. It uses the drawn angle, ignoring
  one-frame jumps, only when a binding made later stops calling it.
- **Measure momentum against the same rate as the velocity.** While the spin
  changes, the Euler force accelerates every body in the air. That acceleration
  is an effect of the rotating frame and not a real push. If an airborne body's
  momentum is measured at one rate at both ends of a step, the frame's effect
  appears as momentum gained, and the planet takes the opposite change. That
  change speeds up a planet that is already speeding up, so the feedback loop
  diverges. `kangaroo_sim.h` uses the rate at each end of the step.

Installing the planet also docks a control panel beside the cube and adds a
Kangaroo panel entry (`Ctrl+Shift+D`, `actionKangarooPanel`) to the Cube menu;
the entry shows and hides the panel. The panel is removed together with the
planet.

| part | function |
| --- | --- |
| Planet | the planet's spin rate and its sources (the cube's setting, the share of the visualizer's change, the mob's push), a button that resets the spin to 75 deg/s, and sliders for `spinShare` and the planet's weight |
| Camera | Ride with the planet turns the camera with the planet so that the planet is still on screen, and Reset the camera resets it. Dragging the cube orbits the camera, the wheel zooms, and a double click resets the camera |
| Mob | buttons to thump an alarm, start a bout, bring back the lost kangaroos, and throw any kangaroo at a chosen speed; a throw at a kangaroo in mid-hop waits until it lands. A table lists every kangaroo with its activity, its face, and its hops, flings and wins, and a line below it counts flings, returns, bouts, alarms and the share of the water on the ground |
| Scene | settings for the number of kangaroos, gravity, water and seed, applied together by Rebuild the scene, and switches for the equipotential lines and both kinds of events |
| Take the planet off | restores the cube, the same as unchecking its menu entry |

The widget does not have a camera of its own: `paintGL()` and every overlay
build their view from the same fixed distance. They all use the widget's
projection matrix, so the snippet puts the camera into that matrix: it writes
projection × camera × the inverse of the widget's own translation. The
widget's draw call and every overlay then show the scene from the camera's
position, without any change to their code. Riding with the planet adds the
inverse of the planet's rotation to the camera, so the picture is still while
the planet keeps spinning in the simulation; the sun stays fixed in space, so
day and night still move across the faces. The step function writes the
camera for the angle that the step function returns, so a camera that rides
with the planet follows it exactly. The frame hook writes the camera again in
case the window was resized, because `resizeGL()` rewrites the projection.
Removing the planet restores the widget's own projection. The camera code is in
`snippets/projection_camera.h`, and the tesseract uses it too.

Every control has an object name beginning with `kangaroo`, so the semantic API
can operate the panel too: `object.invoke` with `click` presses a button, and
`object.set` on `value` moves a slider or a spin box.

```bash
python3 tools/agentctl.py call object.invoke \
  --params '{"objectName":"kangarooAlarmButton","method":"click"}'
python3 tools/agentctl.py call object.set \
  --params '{"objectName":"kangarooSpinShareSlider","property":"value","value":30}'
```

Requests:

| request | effect |
| --- | --- |
| `{}` | install, or report the mob's activity |
| `{"status": true}` | reports every kangaroo with its position, activity and tallies, the water on each face, and the planet's spin |
| `{"alarm": true}` | the biggest adult thumps an alarm and the mob bolts |
| `{"box": true}` | the two nearest males start a bout |
| `{"throw": "Big Red"}` | throws that kangaroo off the ground; `throwSpeed` sets the speed, default 4.5 |
| `{"mob": 6, "gravity": 14, "water": 0.05, "seed": 1}` | rebuilds the scene with that many kangaroos (1 to 12), that gravity at a face centre, that depth of water at a face centre at rest, and that seed |
| `{"inertia": 40}` | sets the planet's moment of inertia about its axle |
| `{"spinShare": 0.5}` | sets the fraction, from 0 to 1, of the rate changes made by a step function bound before this one that is passed on to the planet |
| `{"contours": false}` | hides the equipotential lines drawn on the ground |
| `{"events": false}`, `{"hopEvents": true}` | stops the events below, or adds one per hop |
| `{"recall": true}` | returns every kangaroo lost in space to the planet, if a face can hold them |
| `{"syncCamera": true}` | makes the camera ride with the planet; `false` releases it without a jump in the picture |
| `{"orbit": [30, -10]}`, `{"distance": 8}`, `{"resetCamera": true}` | turns the camera by degrees across and up, sets its distance from the planet's centre, or resets it |
| `{"restore": true}`, `{"toggle": true}` | as for the other scene snippets |

The events are `kangaroo.flung`, `kangaroo.returned`, `kangaroo.alarm`,
`kangaroo.bout.started`, `kangaroo.bout.ended` with the winner, the loser and
the kicks each landed, `kangaroo.drink`, `kangaroo.joey`, and `kangaroo.hop`
when `hopEvents` is on:

```bash
python3 tools/agentctl.py --timeout 12 events --prefix kangaroo.
```

The kangaroos are drawn without meshes. `kangaroo_rig.h` turns a pose (crouch,
leg swing, body pitch, tail, head and arms) into about thirty-five rounded
cones, and the fragment shader ray-marches their smooth union inside each
animal's bounding box and writes the depth of the first surface hit by the
ray, so the kangaroos occlude other geometry and are occluded by it correctly.

The physics, the rig and the mob need only the standard library
(`cube_gravity.h`, `kangaroo_math.h`, `kangaroo_rig.h`, `kangaroo_sim.h`), so
`kangaroo_physics_selftest` checks them without a display. It compares the
gravity with numerical integration over the solid, with finite differences of
the potential, with Poisson's and Laplace's equations, with the cube's symmetry
and with the point-mass limit; checks that flight conserves the Jacobi
integral and that the water keeps its volume under spin; and runs the mob for
simulated minutes, also with the planet's response fed back into the mob under
spin-ups and beat-like kicks. That feedback loop diverges when momentum is
measured at a single rate.

### A tesseract

`agent_snippet_tesseract` turns the cube into a tesseract, the
four-dimensional cube, and rotates it through the fourth dimension:

```bash
python3 tools/agentctl.py snippet \
  build/release/agent_snippet_tesseract.so --executor render --request '{}'
```

A tesseract is the set of points whose four coordinates all lie in [-1, 1]. It
has 16 corners, 32 edges, 24 square faces and 8 cubic cells; each cell is the
part where one coordinate is fixed at +1 or -1. Each cell has its own colour in
every view. The six cells that fix x, y or z keep the hue of the cube's face in
that direction, and the two cells that fix w are warm white and orange, because
the cube does not have a face in the w direction.

The tesseract's rotation follows the cube's own spin. A rotation in four
dimensions turns a plane, not an axis, and there are six coordinate planes;
each turns at some multiple of the cube's angle, so `Ctrl++` and `Ctrl+-` speed
the tesseract up and slow it down, and pausing the cube stops it. By default,
the xw and yz planes turn together at the same rate. In this double rotation
every point moves, and the cells turn inside out in a steady cycle: the small
inner cube grows into the big outer one while the outer one shrinks through
the middle.

The snippet shows the tesseract in one of three views:

| view | description |
| --- | --- |
| perspective | the coordinates are divided by the distance along w, as a photograph divides by depth: the cell nearest the eye in w is the big outer cube, the furthest is the small inner one, and the six between them are the frustums that join them. Edges are thicker and brighter nearer the eye in w |
| stereographic | the corners are projected radially onto the three-sphere and then projected from its pole. This projection preserves angles: the edges are arcs of great circles and appear as circular arcs, and the cells are curved |
| slice | the exact cross-section by a hyperplane that sweeps through the tesseract. A being in three dimensions would see this cross-section as the tesseract passed through their space. Each face of the solid is cut from one cell and has that cell's colour |

The slice is computed exactly. The cross-section of a convex polytope is
convex, each of its faces is the cut through one cell, and a cell's cut is the
polygon formed by the hyperplane's intersections with that cell's edges, so
the solid is built cell by cell in `snippets/tesseract_math.h`. The solid
depends on whether the hyperplane first meets a cell, a face, an edge or a
corner of the tesseract:

| cut | solids in the sweep |
| --- | --- |
| cell first | a cube, the same all the way through |
| face first | a square prism, longest at the middle |
| edge first | a triangular prism near the ends, a hexagonal prism in the middle |
| corner first | a tetrahedron growing from a point; the tetrahedron through four of the tesseract's corners a quarter of the way in from each end; truncated tetrahedra beyond that; and at the middle an octahedron whose six corners are six of the tesseract's own |
| turning | a fixed hyperplane through the turning tesseract, so the solid changes shape continuously |

The corner-first sweep pauses at the middle and a quarter of the way in from
each end. The octahedron and the tetrahedron through four corners exist only
at exactly those cuts, and a sweep that passed straight through would show
each for less than a frame. Each time the slice becomes a different solid, the
snippet publishes a `tesseract.slice` event with the solid's name and its
corner, edge and face counts:

```bash
python3 tools/agentctl.py --timeout 30 events --prefix tesseract.
```

Installing the tesseract docks a panel beside the cube and adds a Tesseract
panel entry to the Cube menu (`Ctrl+Shift+H`, `actionTesseractPanel`); the
entry shows and hides the panel. The panel has controls for the view, the cut
and its position, the turning rate of each plane with three presets (the
double rotation, xw alone, and no rotation), and a Take the tesseract off
button; its controls' object names begin with `tesseract`. Dragging the cube
orbits the camera, the wheel zooms, and a double click resets the camera; the
tesseract uses the same camera code as the kangaroo planet. Like the planet,
the tesseract displaces and claims the widget's mesh, so the tesseract and the
other mesh replacements refuse each other. A record of the cube's original
vertices left by another mesh replacement belongs to that snippet, and
`stash_put` refuses to let the tesseract overwrite it. After removing one of
the other mesh replacements, drop the key given in the refusal with
`stash.drop` before installing the tesseract.

Requests:

| request | effect |
| --- | --- |
| `{}` | install, or report the current view |
| `{"view": "slice"}` | selects the view: `perspective`, `stereographic` or `slice` |
| `{"direction": "corner"}` | selects the cut: `cell`, `face`, `edge`, `corner` (or `vertex`), or `turning` |
| `{"sweep": false, "position": 0}` | stops sweeping and holds the cut at a position from -1 to 1; 0 is the middle |
| `{"rates": {"xw": 1, "yz": 1}}` | sets the turning rate of each plane given, in units of the cube's own spin, from -2 to 2 |
| `{"faces": false}`, `{"corners": false}`, `{"events": false}` | hides the cells' glass or the corners, or stops the events |
| `{"orbit": [30, -10]}`, `{"distance": 8}`, `{"resetCamera": true}` | moves the camera |
| `{"status": true}`, `{"restore": true}`, `{"toggle": true}` | as for the other scene snippets |

`tesseract_selftest` checks that the rotations remain rotations and that the
projections map points to the expected places; that each cut above produces
the solid listed for it, with the octahedron and both tetrahedra regular, and
with the truncated tetrahedron halfway from the middle to the four-corner cut
being the Archimedean one, every edge the same length; and that two thousand
random cuts each produce a closed, convex, outward-facing solid with one face
per cell.

### Soliloquies and intermissions

`agent_snippet_soliloquy_intermission` plays short scripts in captions over the
cube. A script shows cards of text that fade in and out across the bottom of
the view, and it can also change the window's title, ease the cube's speed up
or down, and close a red curtain across the view.

```bash
python3 tools/agentctl.py snippet \
  build/release/agent_snippet_soliloquy_intermission.so --executor gui \
  --request '{"play": "intermission", "guest": "Stribor"}'
```

| request | effect |
| --- | --- |
| `{"play": "soliloquy"}` | an apology in verse for the About box crash; the cube slows to 18 deg/s while it plays |
| `{"play": "intermission"}` | warm-up cards about four dimensions and a quiz, repeated until stopped |
| `{"play": "epilogue"}` | a closing speech that stops the cube and ends with the curtain closed |
| `{"guest": "...", "host": "..."}` | the names of the guest and the host, used in the scripts |
| `{"cards": [{"text": "...", "ms": 6000, "effect": "actionMobiusRing"}], "loop": false, "curtainAtEnd": false}` | a script of your own; `text` is rich text, and `{frames}` and `{turns}` are replaced with values from the running cube; with `curtainAtEnd`, the script ends as the epilogue does, with the cube stopped and the curtain closed |
| `{"title": "..."}`, `{"restoreTitle": true}` | sets or restores the window's title |
| `{"ramp": {"to": 0, "seconds": 4, "easing": "out"}}` | eases the cube's speed; easing is `in`, `out` or `inout` |
| `{"curtain": "close"}`, `{"curtain": "open"}` | closes or opens the curtain; the closed curtain shows a thank-you to the guest |
| `{"stop": true}` | ends the current script and restores the title and the speed |

A card's `effect` can contain the object name of a menu entry. That entry is
switched on while the card is shown and switched off when a card without it
appears. The intermission switches the entries of the Möbius ring, pillow
mode, the orbiting sphere and the jack in the box through their own handlers,
so it shows the snippets among those that are loaded and skips the others.
Pillow mode and the jack both replace the mesh, and each refuses to install
while the other holds its claim; their records are kept under different keys,
so they can be switched on one after the other.

An Intermission entry in the Cube menu (`Ctrl+Shift+I`, `actionIntermission`)
starts and stops the intermission. Releasing the module ends the script that
is playing, removes the caption and the curtain, and restores the title and
the speed:

```bash
python3 tools/agentctl.py call snippet.release --params '{"moduleId":1}'
```

### Project-aware on-demand compilation

`agentctl.py compile` is the build oracle (`tools/compile_snippet.py`). It
compiles a source with the command recorded by the build for a context in
`compile_commands.json`, at that context's own optimisation level, links it
with the libraries listed in the build's link record for the module target,
writes its interface record, and renames the object to the target's output
path, so a host that has mapped the previous file keeps that file.
The build writes one link record per module target in
`build/release/module-links/` (`write_module_link_record` in `CMakeLists.txt`),
because the compile database holds compile options only. For a source that
belongs to a module target, one call without flags rebuilds that module:

```bash
python3 tools/agentctl.py compile booth/stage/stage.cpp
```

A source is built with the build tree of the source's checkout: the tree
written by the `release` preset in that checkout's `CMakePresets.json` (its
`binaryDir`, `build/release` today), unless `--build-dir` gives another tree.
When that tree does not exist, the oracle configures it with that preset. The
tools read the tree's location from the presets file (`preset_tree` in
`tools/compile_snippet.py`), and agentctl's default `--build-dir` and the
tests' default build directory come from the same place. That configure uses
the Qt installation used to build the host: `CMAKE_PREFIX_PATH` from the
environment when it is set, otherwise the `CMAKE_PREFIX_PATH` or `Qt6_DIR` in
the `CMakeCache.txt` of the main worktree's tree; git finds the main worktree
from any worktree. The answer reports the source of the Qt location under
`configured`; when neither is available, the oracle refuses and describes both
ways to supply it. The oracle refuses a tree configured for another checkout,
because its include paths, generated files and records describe that
checkout's sources; a source in a worktree is therefore built with the
worktree's tree and not with the main checkout's. Such a tree does not have to
be built first: the oracle runs a module target's autogen step itself when it
compiles the target's generated unit. For both Ninja and Unix Makefiles, it
reads the configured build's own regeneration inputs and autogen rules, and
refuses an autogen step that requires a separate build recipe. The `autogen`
result identifies the generator that supplied the rules. Every step that
regenerates or builds the tree (its configure, the autogen steps, and the
reading of the compile database and link records written by those steps) runs
under one exclusive lock on the tree (`qtra-build.lock` in the tree,
`tools/file_lock.py`). Compiles started at the same time in one tree therefore
run those steps one at a time, and then compile and link their modules in
parallel; when a compile had to wait for the lock, its answer reports the wait
under `buildTreeLock` (`waitedMs`). `--host <pid>` builds the module against a
running host's interface and reads that interface's record from the host, so a
module built in a worktree's configured tree matches the live host. Both the
compiler and Qt's moc read the host's headers. The oracle writes the generated
files to a private directory and uses them without changing the ordinary
build's autogen output. If AUTOMOC discovers a different working-tree header
when it reads a `moc_*.cpp` include, list that header in the CMake target's
sources so the oracle can substitute the host's version. A running host should
not depend on a development worktree, so the files loaded by the host come
from a location that remains when the worktree is removed (AGENTS.md, "Deploy
into the running host"). `--host <executable>` does the same for a host binary
that is not running, and reads the record embedded in the binary. The reported
revision is the commit of the source's checkout.

A source that does not belong to any module target takes another
compilation's flags with `--context` and needs an explicit `--output`; a
source outside any checkout, as below, takes the tree of the context's
checkout:

```bash
python3 tools/agentctl.py compile /tmp/my_probe.cpp \
  --context src/cube_widget.cpp \
  --output build/release/runtime-snippets/my_probe.so
```

`snippet`, `reload` and `patch` take a source as well and compile it first; with
`--context`, the object is written to a new path beside the build's copies. To
compile a snippet, load it, run it on the GUI loop and wait for its completion
event:

```bash
python3 tools/agentctl.py snippet /tmp/my_probe.cpp \
  --context src/cube_widget.cpp \
  --executor gui \
  --request '{"anything":"the snippet expects"}'
```

To compile a replacement generation and activate it immediately in the
running process:

```bash
python3 tools/agentctl.py patch patches/wobble_patch.cpp \
  --context hotpatch_selftest.dir/src/cube_step.cpp.o
```

The context refers to an object and not to the source, because the
application and the self-test each compile `src/cube_step.cpp`, and the oracle
refuses a context that matches more than one compilation. Add
`--accept-incomplete` to activate a replacement even when the build could not
show that it reaches every call.

Each automatically named output gets a new path, because `dlopen()` would
otherwise reuse an already loaded object with the same canonical filename.

The build oracle keeps the original compiler and working directory, the
include order, the defines, the language dialect, the architecture and ABI
options, the forced includes and similar settings of the context's command. It
removes the original input, output, dependency, LTO, profile and PIE settings,
and the original optimization level when `--optimization` gives another one.
It then adds `-fPIC`, `-shared` for a linked module, and `-fno-access-control`
unless `--respect-access-control` is given.

The host does not unload a snippet module that loaded successfully, on
purpose: a snippet may have installed a Qt callback whose machine code or
static state is in the module. Before it could unload a module safely, the
host would need to track generations and epochs or references to the module's
code.

### Editing a loaded snippet without restarting

`dlopen()` keys loaded objects by pathname, so a request for a path that is
already loaded returns the handle and the code of the object already in memory,
whatever the file on disk now contains, and the agent answers with the module
id already assigned to that path. Rebuilding a snippet target and loading it
again therefore runs the old module and reports success: `snippet.run`
completes, and the edit is ignored silently.

Loading the new code takes two steps: tell the installed generation to release
everything it installed, and load the object under a pathname that has not
been loaded before. `agentctl.py reload` does both:

```bash
cmake --build --preset release --target agent_snippet_jack_in_the_box

python3 tools/agentctl.py reload build/release/agent_snippet_jack_in_the_box.so \
  --request '{}'
```

`reload` copies the object to `runtime-snippets/<name>-<hash>.so`, loads the
copy, finds the generation to be replaced, asks that generation to release
everything it installed, and then runs the new one. The edited code then runs
in the same process, without a restart.

The handover does not need a payload or an executor, because the outgoing
module declares a release entry point and the agent has recorded where the
module ran. The new generation runs on the executor declared in its
descriptor, and `module.list` reports that executor as `declaredExecutor`. A
module that does not declare an executor runs where the replaced generation
ran (`lastExecutor` in `module.list`, or else `lastAttemptedExecutor`). Without
such a record, the request does not specify an executor and the host chooses
one; the output then reports the host's choice (`host`). The output's
`executor` reports the executor used and the reason for it. `--executor`
selects one executor for both the handover and the new generation.

A widget module run on `render` would build its widgets inside the cube's
`paintGL()`, in the middle of Qt's repaint, and that corrupts the heap. The
host refuses such a run for a module that declares `gui`, and
`booth/tests/test_party_reload.py` reloads each party module and checks that
it ran on its declared executor.

The generation that is replaced is the current one, as reported by the host:
an installed generation writes the stash entry `<descriptor name>/installed`,
the host stamps the entry with the writer's module id (`stash.get`), and the
generation's release drops the entry. A module that does not follow that
convention (most sample snippets do not) does not write the entry; the newest
generation with that name whose run completed is then treated as the current
one, and the output's `outgoingFrom` reports this. A generation that has not
run has not installed anything, so a copy that was loaded but not run is not
treated as the current one, and neither is a generation whose run failed; `up`
replaces such a generation again.

A module hands its state to its next generation through the same stash
(`include/agent/module_handover.h`, [protocol](docs/protocol.md#module-handover)):
its release writes `<descriptor name>/handover`, and a starting generation uses
those fields as defaults, with the fields of its own run request taking
precedence. A reload therefore does not need `--request` to start a module in
its predecessor's state, and the state is kept when a new generation fails to
run: running the previous generation again restores it. The output's
`handedOver` is the entry as `reload` read it just before the new generation
ran: its key, the id of the module that wrote it, its size and its record, or
`null` when the entry did not exist. `up` reports the same for each module
that is replaced or loaded, so a module's starting state can be read
afterwards.

`reload` loads every candidate first and works on the complete set given by
the shared-object planner. For a change that affects only drawing, in the
stage overlay or the audio GL draw routine, `mode: coordinated` means that the
host kept the live runtime and selected all the new routines together. The
editor, the capture stream and the animation keep running. Edit
`booth/stage/stage_draw.cpp` or `snippets/audio_draw.cpp` to use this path.
Changes to the widget layout, the controller or the capture implementation
require a full reinstall; the tool reports the incompatible pair before it
releases anything. `--release-first` requests that reinstall explicitly, for
`reload` or `up`.

A host built before `snippet.replace` existed can admit a drawing module and
return its exact ID, but it does not have the code to select the module's
renderer. The current client recognizes the module's opt-in record in the
file. By default it reports the loaded candidate IDs with `installed: false`,
keeps the outgoing generations installed, and stops before release or run.
After this refusal, `up` also leaves new entries in the same manifest
uninstalled. `--release-first` uses the older release-then-run sequence on
purpose; with it, the old generation is released before the new one runs, so
the module's effect is absent between the two steps.

For ordinary modules, `mode: release-first` means that the outgoing
generations release in reverse dependency order, and then the incoming
generations run in forward order. When admission fails, the outgoing set stays
installed in both modes. `snippet.load`, `snippet.run` and `snippet.release`
still work on individual files and IDs. See `docs/protocol.md`, "Module
handover", for the explicit selection of a loaded candidate.

`handover.outcome` is one of:

| outcome | meaning |
|---|---|
| `retained` | the new drawing routine was selected on the existing runtime |
| `released` | the module's release ran and completed |
| `declared-none` | the module does not declare a release, so its effects were not undone |
| `never-ran` | the module has not been run, so it has not installed anything to undo |
| `payload-sent` | the `--handover-request` payload was sent instead; its effect cannot be verified |
| `failed` | a release ran and did not complete |

Only `failed` stops the new generation from running, and `--force` overrides
that. The host does not unload modules, so in that case the new module stays
loaded without running. Without a handover, the new generation would install
beside the old one; with two `frameRendered` hooks, both copies would draw.

`--handover-request` is for a module that does not declare a release. It sends
a request payload, and it cannot report whether the module acted on the
payload; a declared release entry point removes that uncertainty.

Generations are matched by the descriptor's `name_utf8`, the same string in
every build of one source. Reloads and compiled snippets do not share a
filename stem, so the descriptor name is the only key that stays the same.
`--replace ID` selects the outgoing module explicitly.

`agentctl.py reload SOURCE` compiles a source that belongs to a module target
through the build oracle, with the target's compile command, optimisation
level and link libraries, and reloads the result. The result matches the
module linked by the build, except that libraries given to the build as CMake
targets (Qt here) are not recorded as needed libraries; the module resolves
their symbols from the host, and the host links them.

Two properties hold across a reload:

- The host does not unload modules, so every iteration leaves its predecessor
  loaded.
- A menu entry created by `scene_toggle` is handed to the newest generation.
  The entry's connection moves to the new generation, so the checkbox controls
  the installed code. This requires the handover to have run first.

When plain `agentctl.py snippet` is given a path that is already loaded, it
reports this on stderr with the path and suggests `reload`.

### Bringing a set of modules up in a host

`agentctl.py up MANIFEST` attaches to the host on `--socket`, after checking
that it is this user's qtra host, or starts one from `--build-dir`, and brings
the manifest's modules up in it:

```json
{"host": "qt_runtime_cube",
 "modules": [{"path": "agent_snippet_orbit_sphere.so", "request": {"restore": true}},
             {"path": "agent_snippet_party_stage.so", "defaults": {"stateFile": {"$var": "stateFile"}},
              "request": {"fullscreen": {"$var": "fullscreen"}}}]}
```

A module's `defaults` are its configuration, and the module receives them at
every bring-up. Its `request` is the starting state of a generation without a
predecessor. A module without an installed generation is loaded from a fresh
copy and run with both, and the request's fields take precedence over the
defaults'. A module whose installed generation runs different code from its
build output is replaced through `reload`, with all such modules in one call,
and starts with the state handed over by its predecessor. Each default field
missing from the handover is added (`defaultsAdded` in the report), so a field
added to the manifest after the predecessor started reaches the new
generation, while the fields in the handover keep their values. When the
predecessor did not hand over any state, the defaults and the request apply as
for a freshly loaded module. The other modules are left unchanged.

Two files run the same code when every section mapped by the loader has the
same name, type, flags, address and bytes, apart from the build ID note, their
symbol tables are equal, and their interface records are equal apart from the
fields that record a binary's origin (`revision` and `sourceBlobs`,
`module_interface.PROVENANCE`); `module_interface.same_code` implements the
rule. A module linked again after a commit, or compiled again after a header
edit that changed only line numbers or comments, differs from the installed
generation's file only in those fields, its build ID and its debug
information, so the installed generation is kept, and the module's entry in
the report and in `--plan` lists the differences under `sameCodeDespite`. A
replaced module's entry lists the reasons why its code differs under
`codeDiffers`. The bytes of a generation are recorded by the file it was
loaded from: a fresh copy keeps those bytes, while the build output's own path
holds the latest build, so a generation loaded from the build output's path
counts as changed, once.

Before it loads anything, `up` asks `tools/module_interface.py` whether the
host would admit each module file to be loaded or replaced, from the module's
interface record and the host's (see "Refusing a module built against a
different host interface"). When one of them would be refused, `up` does not
load any module, leaves every installed generation unchanged, and reports each
module's verdict. When the records cannot be compared because the host or the
module does not have one, the host decides at load time. Each module's entry in
the report contains the prediction under `predictedAdmission` and, for a
loaded or replaced module, the host's own answer from `module.list` under
`admission`.

`{"$var": NAME}` in a request or defaults takes the value of `--var NAME=VALUE`
(JSON, or else a string), or the object's `"default"`; a field whose variable
is not set and that does not have a default is omitted. `socket` and `buildDir` are always
set. After a crash, `up` starts a new host and brings the same modules up with
the manifest's defaults and requests, because the stash in memory is lost with
the host. `--no-reload` reuses every installed generation; `--log` and
`--pid-file` record the started host. `--stash-file` gives the path of the file
for the host's persisted stash entries, among them the modules' handovers. A
host started by `up` restores the entries from that file, so after a crash the
modules start in their earlier state instead of from the manifest's defaults
and requests alone ([protocol](docs/protocol.md#the-stash-file)).

Work queued for the `render` executor runs inside `paintGL()`, and `update()`
only asks for a repaint. A window that no longer receives frame callbacks from
the compositor, because it is covered, unfocused or minimised, may not repaint
until it is shown again, and queued work would then wait for as long as the
window stays hidden, while the caller sees only its own request time out.
`CubeWidget` therefore starts a 100 ms single-shot watchdog whenever it queues
render work. When the watchdog fires while the queue still holds work, the
widget drains the queue through `grabFramebuffer()`, and that call renders
regardless of the compositor's state. In a visible window, the next repaint
serves the queue before the watchdog fires. The watchdog is part of the
widget, so it works for every caller.

`grabFramebuffer()` returns with the widget's context current and its
framebuffer bound. The watchdog and the `cube.capture` command each draw inside
a `qtra::CurrentContextScope` (`include/agent/current_context.h`). The scope
makes the previously current context current again afterwards, or releases the
widget's context when the thread did not have a current context before, so code
that runs on the GUI thread after a forced frame finds the OpenGL state
unchanged. Work queued for `render` that runs in such a frame still runs inside
`paintGL()`, and there
`qtra::drawingWidget()` (`include/agent/painting.h`) identifies the drawing
widget from Qt's own records of a widget's painting: the widget's paint-event
attribute and its context's default framebuffer.

### Sharing the CPU with tests and builds

A live host draws every frame on its GUI thread, and that thread wakes a few
hundred times per frame, while test hosts, their display servers and builds
use every CPU available to them. `tools/cpu_weight.py` separates the two kinds
of work, without root privileges:

| | test processes, their displays and hosts; the build oracle's cmake, ninja, compiler and linker runs | a host started or attached to by `agentctl up` |
|---|---|---|
| systemd user scope | a scope of its own in `background.slice` (CPUWeight 30, shared by all of them) | a scope of its own beside `app.slice` and `session.slice`, CPUWeight 1000 |
| cores | every CPU except the two fastest physical cores with their SMT siblings | those two cores |
| slice | the default | 100 µs for every thread |

The weight determines how a contended CPU is shared between groups. The core
assignment keeps background work off the live host's cores, because an
efficiency core or a busy SMT sibling makes each frame take longer even when
the GUI thread does not wait. The slice limits how long a woken thread waits
for the task running on its CPU: with the default 2.8 ms slice, the live party
host's GUI thread waited 11.0 ms per frame for a CPU at load 31 to 36, and with
100 µs it waited 1.2 ms. The weight alone did not shorten that wait.

`child_environment` and `OwnDisplay` (`tools/private_display.py`) turn the test
process into background work before it starts anything, so every process
started by it, directly or through `agentctl`, runs the same way. A test
process gets a scope of its own even inside another test's scope. When the test
process ends, however it ends, a watcher ends every process left in its scope,
so a host or a display server started by the test does not keep drawing after
the test. When `agentctl up` is called from background work, it leaves the
placement of the started or attached host unchanged, so a test's host remains
background work. `up` reports the host's placement under `cpu`. These commands
show and change the placement of processes:

```bash
python3 tools/cpu_weight.py show PID            # scope, weights, cores and slice of a process
python3 tools/cpu_weight.py live PID            # make a running host a live host
python3 tools/cpu_weight.py background PID...   # make running processes background work
python3 tools/cpu_weight.py run -- COMMAND...   # run a command as background work
```

Run a build or a test by hand as background work through `run`, as
`scripts/build.sh` does for its configure, build and test steps:

```bash
python3 tools/cpu_weight.py run -- cmake --build build/release
```

Without `run`, the command runs in the shell's group, `app.slice`, on every
core, including the two kept for live hosts. Without a user manager on the
bus, processes stay in their original group, and the cores and the slice are
still set.

### Checking the host before and after a change

`reload`, `up` and `patch --deliver` read the host just before their first
write and again after their last, and their answer's `checks` section compares
the two readings (`tools/host_state.py` defines every rule). Each reading
includes `hello`, `module.list`, `patch.entries`, the index of shared objects,
and the state declared as kept by each installed generation (`QTRA_KEEP`,
below). The core's checks apply to every application:

- `host`: the host is the same process.
- `stayed`: every module that was not replaced is identical in every
  `module.list` field, and every new module was loaded by the change.
- `successor:<descriptor name>`: each replaced or loaded module is the
  installed generation with its name, was admitted, and ran on the executor
  declared in its descriptor.
- `patch.entries`: a module that is replaced by releasing it first hands its
  bindings to its successor, together with the bindings of any runtime adopted
  by it in an earlier coordinated replacement; a coordinated replacement keeps
  every binding unchanged; every other entry is unchanged field by field.
- `shared.index`: there is one identity per shared object, and every join is
  held by an installed generation.

A module declares the parts of its own state to be kept across a change in
its source, beside the code that produces that state (`QTRA_KEEP`,
`include/agent/module_handover.h`):

```cpp
QTRA_KEEP(R"({"objects": ["registry", "port/engine"],
              "requests": [{"request": {"status": true},
                            "fields": {"steps": "rising", "problems": "equal", "clock": "changes"}}]})");
```

The build checks the declaration and copies it into the module's interface
record (`keep`), and each reading reads it from the file of every installed
generation, so a plain `reload` checks the declarations of the code running in
the host. A declared object, identified by its object name or by a path of
names, must keep its id and address (`object:<name>`). A declared request is
sent to the module's installed generation, and each field of the answer is
checked by its rule: `equal`; `rising`, a number that is the same or larger
afterwards; or `changes`, a field that is reported but may change
(`<descriptor name>#<field>`; a `*` in the field's path compares every key
present in both answers). The request must not change anything:
`{"handover": true}`, or `{"status": true}` for a module that answers it
([protocol](docs/protocol.md#module-handover)). The host records every run of
a module in `module.list`, so a reading sends the request only to a generation
whose last run succeeded on its declared executor: for such a generation,
another successful run leaves the record unchanged. A generation that has not
run, such as the successor selected by a coordinated replacement, is not
asked, and neither is a generation whose build does not contain declarations.
Their fields are not compared. When a change is meant to alter a checked
value, such as an engine takeover that replaces an object, give
`--expect-change <check>`: the check then passes when the value changed and
fails when it did not, and an `--expect-change` that does not match any check
of this change is refused before anything is written. `up --plan` lists the
checks and the requests to be sent by the readings.

A failed check is reported with both values and sets the exit code to 1; it
does not undo anything by itself, and the report's own fields still show what
was installed. The section's `rollback` lists, for each replacement, the
replaced generation, the file it was loaded from, and the handover used to
start the new generation; the stash still holds that handover. When a change
stops with an error after the first reading, it prints the error together with
the checks of the host's state at that moment.

### Refusing a module built against a different host interface

A module compiled with `-fno-access-control` reads application members
directly, and `cube->m_angleDegrees` becomes a byte offset when that module is
compiled. The offset matches the declarations used to compile the module. If
the module is loaded into a process whose declarations put that member
elsewhere, it reads and writes whatever is now at that offset.

Every binary therefore records the host interface used to compile it.
`tools/module_interface.py` is the only code that writes the record; CMake
calls it after each link of the host and of every module target, and the build
oracle (`agentctl.py compile`, `tools/compile_snippet.py`) calls it after
building each module. For every header read by the compiler, the record
holds the header's path in the source tree
(`source:include/agent/patch_manager.h`), or its absolute path outside the
tree; the spelling used in the source's `#include` when the header was found
through a `-I` or `-iquote` directory (`include:agent/patch_manager.h`); a
digest of its declarations that ignores comments and whitespace; and, for a
header in the source tree, its git blob id, so the text can be fetched again
from the repository. The record also holds the compiler family and version,
the effective C++ ABI version, and the options that affect type layout. The
recorder queries each translation unit's compiler with that unit's own
options. A host whose record includes this compiler information compares it,
so a compiler alias (the same compiler under another name) does not affect
admission on that host. A host built before this information was recorded
keeps its layout digest and header checks, and its reader does not compare the
producer's compiler version or C++ ABI. `compile --host` reports the
comparison it used. The record also holds the translation units and the build
directory, so that a refusal can give advice. The record is in the
`.qtra_interface` section; that section is not allocated, so the loader does
not map it. Before loading a module, the host reads the module's record from
its file and compares it with its own record, read from `/proc/self/exe`:

| the module's record | what happens |
|---|---|
| every header read by both has the same declarations, and the compiler, C++ ABI and layout options agree | it loads, `admittedBy: interface` |
| a header read by both differs | it is refused before `dlopen`, so its code does not run; the error lists the headers and the two ways to load the module that are described below |
| the same, with every differing header listed in `snippet.load`'s `acceptHeaders` | it loads, `admittedBy: accepted`, and `acceptedHeaders` lists them |
| the digest method differs, or the host records the toolchain and the module's toolchain record is missing or different | it is refused, whatever `acceptHeaders` contains |
| a host built before toolchain recording finds a different legacy layout digest | it is refused, whatever `acceptHeaders` contains |
| absent | it is refused, unless `snippet.load` sets `acceptUnchecked`; then it loads, `admittedBy: unchecked` |

The two records count as having read the same header when they refer to the
same file by its path or by a common spelling. A changed copy placed earlier
on a module's search path is compared with the host's copy by its spelling,
and a host header reached by a module through a relative path outside its
search directories is compared by its path. `include/agent/agent_abi.h` is
excluded from the comparison (`"compared": false` in the record), because its
structures are versioned by `struct_size`.

The record does not depend on the host binary, so building a module does not
build the host, and a module built after the host was relinked without a
header change, for instance after a reconfigure, loads into the host that is
still running. `hello` reports the running `buildId` for information; no
check uses it.

The record also contains the binary's origin, and the comparison does not use
it: the git blob id of each translation unit in the source tree
(`sourceBlobs`, written into the object database like the headers'), and
`revision`, the checkout's HEAD at the time of recording, together with the
recorded files whose content differed from that commit. A host reports its own
origin as `builtFrom` in `hello`, so a tool that needs a translation unit in
the version compiled into the running host fetches it by its blob id.

#### When a host header has changed since the host was built

The comparison refuses more than the incompatible modules: a non-virtual
method added to a host header does not move any member, and yet a host built
before the change refuses every module that reads that header. A module
refused this way can be loaded into the running host in two ways, and the
refusal describes both, with the command for the first.

The first way is to build the module against the host's interface. The build
oracle takes the host as a running host's PID or socket, or as an executable,
reads the host's record (from `/proc/<pid>/exe` or from the executable),
fetches the host's project headers from git by their blob ids into a directory
below the build directory, and puts that directory's counterpart of each
search directory immediately before the original:

```bash
python3 tools/agentctl.py compile booth/stage/stage.cpp --host /run/user/1000/agent.sock
```

The module is then compiled against exactly the headers used to compile the
host, so its record agrees with the host's, and the oracle checks the
agreement before it returns. A module whose own source needs a declaration
added by a newer header fails to compile, and that is the correct result: such
a module requires replacing the objects of the changed types together with the
code that uses them. The oracle keeps every option of the context's compile,
its optimization level included, unless `--optimization` gives another, and
writes the module to its target's output as an ordinary `agentctl.py compile`
does; every translation unit of a module with several units is built against
the host's headers.

The second way is to accept the difference. When an operator judges the
difference in a listed header harmless and the build oracle is not an option,
`snippet.load` takes the headers whose difference is accepted
(`agentctl.py reload --accept-header HEADER`, once per header, with the names
printed in the refusal). The host admits the module only if every difference
is on the list; a difference in the layout options is not accepted in any
case.

Any committed header remains available by its blob id. Recording writes every
source-tree header into the object database, so a header that existed only in
the working tree when the host was built can be fetched until `git gc` prunes
unreachable objects (`gc.pruneExpire`, two weeks by default); committing the
header keeps it permanently. A generated header in the build tree does not
have a blob id; the module reads the copy in its own build tree, and the
comparison then decides on that copy. A system or Qt header is recorded by its
digest alone. When a package update changes a header read by the running
host, that host refuses every module built afterwards that reads it: build
such a module with the previous package's headers placed first (an overlay of
the old files from the package's previous version, as the oracle builds for
project headers), or accept the header when the change is known to leave the
types used by the module unchanged.

#### Limits of the header digest

The header digest depends on the header's text. If a macro selects different
members in two compilations of the same header, its digest still matches. When
the compiler finds a different file through an include directory, the common
include spelling lets the host compare the two files' digests. If different
headers complete a forward declaration, the text check compares those headers
only when their paths or include spellings match.

To check compiled layouts at module load, the interface record would need the
size, alignment and member offsets of the types used by both the module and
the host, including bit-field positions and widths. A missing alignment
attribute in DWARF does not establish an alignment. The delivery planner
reads layouts from objects with complete DWARF; `-gno-split-dwarf` requests
that format when the build otherwise uses split DWARF. To use the build's
existing split DWARF, the recorder would need to read each skeleton together
with its `.dwo` file. The host would then need to compare the recorded
layouts before loading the module. The text digest would still check inline
functions and constants, since their values and behavior can change without
a change in layout.

### Declaring a module's release

A snippet that installs something that outlasts its run can declare how to undo
it, in a fifth field of its descriptor:

```cpp
const RuntimeAgentSnippet descriptor{
    RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), "...", &run, &release,
};
```

`release` receives a host and reports through `complete_json`/`fail` exactly as
`run` does, so a client program learns of a failed release and can act on it.

A sixth field, `executor_utf8`, declares the module's required executor
(`"gui"`, `"render"` or `"object"`). The host runs and releases the module
there when a request does not give an executor, refuses a request that gives
another executor with `wrong_executor`, and shows the declaration in
`module.list` as `declaredExecutor`. `src/agent/declared_executor.h` defines
the refusal's code and text in one place.

`RUNTIME_AGENT_ABI` is version 1 (`0x0001'0000`), and it is kept at that
value. A version number is useful for refusing a module built against an
`agent_abi.h` that the host does not have, and the modules here do not need it
for that: the structures in `agent_abi.h` are versioned by `struct_size`, and
the host catches a module built against other host headers by comparing the
module's interface record with its own at load.

The loader accepts only an exact match of the version, so a module with
another number fails to load instead of reading fields not written by the
host. Rebuild the snippets when the header changes; a stale `.so` under
`runtime-snippets/` is rejected at load.

A null `release` declares that the module does not need a release. Of the
snippets here, `inspect_cube` and `render_probe` do not install anything that
outlives the call, and they do not declare a release; `install_observer`
connects a frame observer that remains connected and writes its installed
entry, and its release disconnects the observer, so a reload replaces it.

```bash
python3 tools/agentctl.py call snippet.release --params '{"moduleId":1}'
python3 tools/agentctl.py call module.list
```

A release request does not need an executor. A module that declares an
executor is released on it, and a request that gives another executor is
refused. For a module without a declaration, the agent uses the executor given
in the request; without one, it uses the executor of the module's last
*successful* run, and after that the executor of its last attempted run. The
last successful run comes first because a snippet that needs a GL context
fails on `gui` with "use executor=render" and is then run again on `render`;
the last attempted run is used when a run installed something and then failed.
`module.list` reports these records beside `declaresRelease`. `target`
overrides the recorded target, and a recorded target that no longer exists is
reported as `recorded_target_gone`.

A release must not report completion before its effects are applied, because a
handover waits for that completion before its next step. For this reason the
scene snippets refuse a release on `gui`: the error tells you to use `render`,
because a deferred teardown would report success while the cube is still
collapsed.

The release does not verify that its effects are gone. It establishes only
that the release ran and reported: a faulty release that leaves half of its
state in place still reports success. The declaration is also a single bit per
module, so a snippet that installed three things cannot declare that it can
undo only two of them. The checks at install time, such as the scene snippets'
refusal to save an already-collapsed vertex buffer, matter for that reason:
the declaration cannot distinguish "nothing to release" from "the author
forgot".

### The byte stash

A module that overwrites host state can store the original in memory owned by
the host:

```cpp
host->stash_put(host->agent_context, "jack_in_the_box/face-front",
                vertices.data(), byteCount, /*overwrite=*/1);
```

The reason is more specific than "plan your cleanup". Undo *code* can be
written later: Qt keeps the state of connections, filters and actions, so a
module written afterwards can disconnect a hook that it did not install. Undo
*data* cannot be reconstructed after it is overwritten, unless the binary or
the source contains it (see the end of this section). Without the stash, the
jack's six original vertices would exist only in its own `static` behind an
anonymous-namespace pointer, and a later repair module could remove the draw
hook but would not have the data to restore the face.

An entry holds *the data displaced by the displacement currently in effect*,
not the oldest value ever seen, so each install overwrites it. If the first
copy were kept forever, replaying it would write the widget's original vertices
over a later legitimate edit and revert that edit silently.

Two rules follow from that meaning, and both are about where the module writes
and replays the entry:

- **Write the entry after the check that makes the install safe.** The jack
  refuses to install onto an already-collapsed face, and the write to the
  stash comes after that check, so only bytes just validated by the module
  reach the stash. The author of the next snippet does not have to do anything
  extra.
- **Replay only onto your own displacement.** Before writing the saved bytes
  back, the jack checks that the face still holds the zeros it wrote. If
  something else has changed the face since then, the jack leaves the bytes in
  place and reports this in the result. That check makes it safe to keep an
  entry after its release.

The stash holds the *only* copy. The jack does not keep a private duplicate,
and its own restore reads the bytes from the stash. This is deliberate: if no
code read a saved copy, a fault in it would go unnoticed, whereas here the
module's own restore uses the same bytes as any other module would. If the
entry is dropped while the face is still open, the release reports that the
face could not be restored and leaves the buffer unchanged.

```bash
python3 tools/agentctl.py call stash.list
python3 tools/agentctl.py call stash.get --params '{"key":"jack_in_the_box/face-front"}'
python3 tools/agentctl.py call stash.drop --params '{"key":"jack_in_the_box/face-front"}'
```

The host does not interpret the bytes. It stamps each entry with its size, a
monotonic time and the id of the module that wrote it, so the record of an
entry's origin does not depend on the writing module reporting it honestly.
The namespace is flat on purpose: scoping keys per module would prevent access
by a later repair module, and serving such a module is the reason the stash
exists. The convention is `<module-name>/<what>`.

Entries are not dropped when a module releases. Deciding that a restore
actually worked needs an observation from outside the module, because a module
that checked its own restore could repeat the restore's mistakes, so the
client that controls the host makes that decision; and a restore that corrupts
the state must not delete the only good copy as its last step.

The stash is not an undo log. The host stores bytes without knowing what they
mean, and that is intended: a host that had to replay effects would need a
vocabulary for everything a snippet might do, and that contradicts the
principle that a snippet can do almost anything.

Not everything needs saving. `cubeVertices` is `constexpr` in an anonymous
namespace, so it is absent from `.dynsym`, and `symbol.resolve` does not find
it because that command reads `.symtab` only for functions. It is still in
`.symtab`, so it can be read from the live process with `unsafe.memory.read`
at an address computed from the load base of any resolvable symbol, and the
repository also contains it as source. The rule is: save the data you
overwrite *unless it can be reconstructed from the binary or the source*.

## Replacing a function

The application calls `cube_step_builtin` directly once per animation tick.
It does not hold a function pointer for the agent to swap, and its code does
not support patching in any way. Everything below is done to the application
without its help.

The steps, in order:

```text
read the build's record
        |
check the replacement's effect, and that the evidence identifies this binary
        |
resolve the prepared site, and check that the replacement can be reached from it
        |
first time only: admit a write into live text, and install the gateway
        |
select the replacement with one store into the slot
        |
release it, and the slot then holds the newest live predecessor, or the original
```

Only the fourth step changes instruction bytes, and only that step needs
execution to be stopped. Selecting and releasing afterwards each change one
aligned pointer.

### The gateway

The build reserves 20 bytes at the function's entry. The first time a client
asks to replace the function, the agent writes this code into that space:

```text
movabs r11, <slot address>     10 bytes
jmp    qword ptr [r11]           3 bytes
endbr64                          4 bytes
```

The `endbr64` is the continuation. The slot initially points at it, so a call
goes through the gateway, jumps to the `endbr64`, runs the remaining NOPs and
continues into the function's own instructions. The program's behavior is
unchanged.

Choosing a replacement is a store into the slot. On x86-64 an aligned pointer
store is atomic, so a thread reading the slot gets the old address or the new
one and never half of either. Returning to the original is the same store with
the continuation's address.

This is the purpose of the arrangement: writing the gateway into a live
function is the dangerous part, and it happens once. Every later choice is a
single store and needs no coordination with other threads.

Under `-fcf-protection=full`, GCC puts an `ENDBR64` at the function's entry.
The agent keeps that instruction and writes the gateway after it, at
`entry + 4`. The jump is indirect, so a replacement must also start with
`ENDBR64`, and the agent refuses one that does not.

The host does not remove the gateway of a prepared entry, because a thread can
be between the slot load and the jump at any instant
(`PatchManager::removeGateway` in `src/agent/patch_manager.h` removes only a
relocated gateway). Pointing the slot back at the continuation restores the
function's original behavior at any time, and `entryState` reports the entry's
state:

| entryState | meaning |
|---|---|
| `pristine` | the entry holds its reserved NOPs, and the gateway is not installed |
| `original` | the gateway is installed and the slot holds the continuation's address |
| `replacement` | the gateway is installed and the slot holds the address of a replacement |

When a write copies the whole gateway but cannot remove the write permission
from the page again, the entry still works: the copy does not fail halfway, so
the gateway is complete and the slot holds its continuation's address.
`mappingLeftWritable` reports that the page is still writable. Restoring that
permission does not need a code write or stopped threads.

```bash
python3 tools/agentctl.py patch build/release/cube_patch_wobble.so
python3 tools/agentctl.py call patch.status
python3 tools/agentctl.py call patch.rollback
```

Rolling back stores the original's address into the gateway's slot. It does
not restore the entry's own bytes: the gateway stays for the life of the
process, and `entryState` changes to `original` and not to `pristine`. The
entry's bytes are restored only when an install changed bytes and could not
finish.

### Preparing the target

A function needs three compile flags before its entry can be rewritten, and
all three are set in the build, not in the source:

```cmake
-fpatchable-function-entry=20,0   reserve the space
-fno-lto                          keep the body out of link-time optimization
-fno-ipa-icf                      keep it from being merged with an identical function
```

`src/cube_step.cpp` does not contain any attributes for this. The second flag
makes the first safe: because the body is opaque, a caller in another
translation unit has only the declaration, so it cannot have inlined a copy or
assumed which registers the body preserves. A replacement may therefore use
those registers.

This is weaker than GCC's `noipa` attribute: that attribute applies per
function and also covers optimization passes added in later GCC versions. The
flags suffice here because `cube_step.cpp` does not contain any callers of the
function, so the object boundary separates the function from all its callers.
A function in the same file as its callers needs a compiler plugin or a much
broader set of build flags.

### Knowing whether a replacement reaches every call

Rewriting an entry affects only the calls that arrive at the entry. If the
compiler inlined the function somewhere, made a specialised copy, or merged it
with an identical function, those copies keep running the original code,
because calls to them do not pass through the entry. An optimised binary does
not keep enough information to find all of these copies afterwards.

The build therefore determines the coverage and records it. `PATCH_READY`
keeps split DWARF and GCC's clone dumps, and `tools/analyze_coverage.py --all`
combines them with the final ELF symbols into one report for each function
that is in the dynamic symbol table or has a prepared area, in a manifest
keyed by the binary's build id. A function with local binding, found by the
host in its `.symtab`, is not in the manifest, so its coverage is not
recorded, and binding it needs `RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE`. Each
build writes its own file, so a rebuild keeps the manifest of a host that is
still running:

```bash
python3 -m json.tool build/release/patch-coverage/$(cat build/release/patch-coverage/last-build-id).json
```

`PATCH_READY` is on in all three presets, so an ordinary build records this
evidence, and replacing the function is admitted. Turning it off produces a
build that did not record coverage, and both the socket and a module's
`patch_bind` refuse a replacement in it.

Activation reads the manifest, checks that it describes this build and this
function, and refuses unless the manifest reports complete coverage. A missing
manifest also leads to a refusal, because a build without a manifest did not
record coverage.

```text
there is no coverage manifest at .../build/release/patch-coverage/<build id>.json,
so the build did not record whether replacing this function reaches every call
```

`acceptIncompleteCoverage` proceeds anyway and reports the consequences. It
also applies to a target missing from the manifest: that target's coverage is
unknown.

Each kind of evidence is checked separately, because targets differ. For this
target, split DWARF reports `not required`: the body was opaque to callers in
other units, so they could not inline it, and there is no inline instance to
look for. A function without that preparation needs the DWARF evidence and is
refused without it.

### A printf in an inlined function

A function marked as inlined in the manifest is changed as a set: the change
goes into its body, and every function that holds a copy of it is compiled
again from the host's own translation unit, with the build's own options, and
bound together with it. `PATCH_READY` builds also keep the whole inline graph
beside each manifest (`<build id>.inline-graph.json`), and the set is computed
from that graph.

```bash
python3 tools/agentctl.py patch --inline <symbol> --dry-run
python3 tools/agentctl.py patch --inline <symbol> --printf 'n=%lld' --arg '(long long)n'
python3 tools/agentctl.py run --id <module> --request '{"action": "status"}'
python3 tools/agentctl.py run --id <module> --request '{"action": "unbind"}'
```

`--counter` and `--timer` are the other two changes. Each printed line
contains the name of the function whose copy ran. The rebuilt code works on the
host's own globals, statics and vtables, at the host's addresses, so the module
is built for one process and refuses to bind in another. A local function that
holds a copy is rebuilt inside its callers instead of being redirected,
because its callers may keep values in registers on the assumption that the
function does not change them. `patch.check` reports, before anything is
built, each entry that would be refused by the core, with the reason. The details and
the refusals are described in `tools/inline_set.py` and
`tools/inline_patch.py`.

### Bringing the host's own code to the tree's version

A host keeps running while its code changes, so a change to the host's own
code (src/agent, the application's units) is applied as a delivery: the changed
functions are compiled from the tree, against each unit as the host was built,
and a module binds them over the host's functions as one set.

```bash
python3 tools/agentctl.py patch --deliver src/agent/trap_gateway.cpp --deliver src/agent/patch_service.cpp \
    --function @src/agent/trap_gateway.cpp --function <symbol> --dry-run --workdir <dir>
python3 tools/agentctl.py patch --deliver ... --build-only --workdir <dir>
python3 tools/agentctl.py call snippet.load --params '{"path": "<module>", "acceptHeaders": [...]}'
python3 tools/agentctl.py run --id <module> --request '{"action": "status"}'
python3 tools/agentctl.py run --id <module> --request '{"action": "bind"}'
```

`--dry-run` compiles the objects needed for comparison and prints the plan
without linking a delivery module. `--build-only` also builds the module and
leaves it available to load and bind in separate steps. Without either option,
agentctl loads and binds the module immediately. An empty delivery without an
explicit bind hook or precondition returns the plan without building or loading
a module. The planner goes through these steps, and when a check fails, it
explains what blocks the delivery and how to proceed (`tools/deliver_units.py`):

1. The base: the revision and the exact unit blobs recorded in the running
   executable's interface record, read through `/proc/<pid>/exe`. If a
   recorded blob is unavailable, the planner refuses. For a host built before
   the record included the revision, the planner searches for commits whose
   header blobs match.
2. The proof: the base's units, compiled with the build's own options against
   the host's headers, are compared with the running executable's code.
3. The set: the planner preprocesses with the build's own options, then
   compares code compiled without optimization. The set includes the changed
   functions and the functions that hold inlined copies of them.
   `--function SYMBOL` or `--function @UNIT` selects the affected functions to
   deliver. If the optimized code of a selected function differs, and the
   source comparison and the inline graph do not explain the difference, the
   planner refuses. Unselected functions with such differences appear in
   `optimizedOnlyDifferences`, and a delivery that calls one of them is also
   refused.
4. The entries: the planner's answer (`patch.check`) for every function bound
   at its entry. An entry refused by the planner is either rebuilt, when every
   caller is in the set, or reached through the data words that hold its
   address (the address-word route, `&name@0x<offset>` through
   `patch_bind_slot`). The address-word route is used, for example, for a
   function whose address is copied by the host from its own table into each
   invocation's struct.
5. Functions that exist only in the base: each must be unreachable once the
   set is bound, or left at the host's version when it is not selected, or
   bound to an adapter, that is, a function with the base's signature in the
   delivery's inputs (`--adapter BASE=FUNCTION --adapter-source FILE`) that
   calls the tree's code; otherwise the planner refuses.
6. References from the rebuilt code: the rebuilt code refers to the host's
   objects and unchanged functions at the host's addresses, and to code that
   exists only in the tree; that code is in the new module. The planner reuses the
   code and objects of an earlier bound delivery when the units' preprocessed
   input, layout options and generated assembly match, and the earlier
   delivery's own dependencies also match. If the planner does not verify an
   earlier delivery, it refuses a plan that selects that delivery's units or
   needs its code or objects, and it leaves that delivery's bindings and state
   in place.
7. Objects: if the tree removes an object and only unchanged host code reads
   it, the delivery leaves the object in use. If a replaced function read the
   object, the planner checks that its readers will not use it after the
   change. For a file-backed object, bind compares the running executable's
   file bytes with the planned bytes and with the object's bytes in memory.
   For a zero-filled object it checks that the live bytes are zero. If the
   initial image is unavailable or the bytes differ, bind refuses before
   writing. A module can take its own copy of changed read-only data when the
   planner has accounted for its readers. The planner refuses a delivered read
   of a writable object whose initial contents changed: the host's copy may
   already hold a different value.
8. Layouts: the planner reads DWARF for the base and tree versions of each
   requested unit. It identifies classes and enums in the signatures of the
   delivered functions and the host functions they call. When a declaration
   is missing, the planner can also use an unambiguous type in the demangled
   symbol. It follows member and template argument types and compares sizes,
   recorded alignments, base and member offsets, bit-field widths and
   positions, and enum values. A constant member offset can be encoded as a
   number or a DWARF expression, and a virtual base is located by its vtable
   slot. Public definitions must agree across units
   within each build. Missing, conflicting or incomplete evidence for a
   required layout causes a refusal.

   A type in an unnamed namespace belongs to its translation unit. A local
   declaration belongs to its lexical scope. To admit a change to a private
   type, the planner checks whether objects of the old layout can survive the
   change or reach code outside the set. This includes variables with static
   or thread storage, local values in reachable host functions, and types held
   through pointers and containers. If the evidence leaves such a use
   unresolved, the planner refuses the private layout change.

   The reader takes a variable's storage from its DWARF location and the
   object's symbols. In a function, a location list or a description that
   reads a register or the frame belongs to an automatic variable, because
   compilers describe a static variable by its address, its TLS offset or its
   value. A variable without a location has static storage only if the object
   defines or refers to a symbol that can belong to it: for a function's
   variable, a local entity's symbol (`_ZZ<function>E<name>`). Each symbol at
   a function's address, such as both variants of a constructor, owns the
   function's variables. The reader cannot tell what a `void*` or an object of
   a class that the unit only declares holds, so a static variable whose types
   reach either leaves every private type of its unit unresolved.
9. Admission: the module's interface record covers the delivered units, and
   the load accepts exactly the headers that differ from the host's record.
10. The build: the module is linked for an address near the host, and every
    undefined symbol of the module, resolved by the dynamic loader, is defined
    by the host or its libraries.

At bind, before it writes, the module checks again that it is loaded at its
link address, that every entry is at its address, the delivery's precondition
(`--precondition`, a function among the inputs that reports why the host is
not in the delivery's starting state), and the retired objects; its status
reports each of these checks first. It binds the whole set or none of it, then
the address words, and it unbinds the set when a word is refused. Rebinding a
function that ran only at the host's start and is not called again has no
effect; the change to such a function takes effect through a run-once
function at bind (`--at-bind`), and the delivery takes that function as an
input, like an adapter.

A delivery can be unbound (`{"action": "unbind"}`, or the module's release) as
long as each of its own objects that is used by a function with a copy in the
host still holds its content from load time. Once such an object differs, the
host's code would run again without the state in that object, so from then on
the module refuses to unbind, and the delivery stays for the life of the
process. A restart of the host starts the executable as it was built and loses
every delivery; the next host has the change when its executable is built from
the changed tree.

### Writing safely

For the step function, the build declares that its only caller runs on the
thread that answers requests, and every code path that leads to the write
refuses when it runs on another thread. The bytes therefore change between two
ticks of a single-threaded event loop, while the function is not on the stack
(`same-thread-request-boundary`).

Any other function is written by spin-and-drain (`src/agent/spin_drain.h`): a
two-byte jump to itself is stored over the first instruction, so threads
arriving at the entry wait there; then, from the kernel's reports in /proc,
the agent confirms that every other thread is outside the bytes being written;
finally the rest is written, and the first two bytes last. It does not send
signals, so it works in a host whose Mesa threads block every signal, and it
does not need a claim about callers. It refuses a function whose first
instruction is one byte long, because a thread that has just executed that
instruction would be inside the two bytes of the spin.

`quiescedBy` contains the name of the quiescence policy that made the claim,
and `threadsAtInstall` records the number of threads covered by the claim.
Twenty threads with a same-thread claim is a different statement from one
thread without a claim, and the two fields together tell them apart.

The quiescence policies are `same-thread-request-boundary` and
`spin-and-drain`, described above; `stop-the-world`
(`src/agent/stop_the_world.h`); and three general policies in
`src/agent/quiescence_providers.h`. Of those three, `already-quiescent`
asserts that the caller controls the phase before any thread could reach the
target, `single-thread` checks that claim by counting threads, and `refusing`
refuses when some threads cannot be accounted for, because a thread that
executes code while several of its bytes change can crash.

### Binding a replacement from a snippet

A snippet can ask the host, through `patch_bind`, to replace any host
function; the step function is one example:

```cpp
RuntimeAgentPatchBinding bound{};
host->patch_bind(host->agent_context,
                 reinterpret_cast<void*>(&cube_step_builtin),
                 reinterpret_cast<void*>(&myStep),
                 0,
                 &bound);
```

The flags are zero here, so the host follows the coverage recorded by its
build for this target, and refuses when the build did not record any.
`RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE` proceeds when the build could not show
that the replacement reaches every call, and it affects only that question:
whether the entry may be written at all depends on the build's record of the
threads that reach the target.

The snippet receives a binding id, the address of the original, and the
address displaced by its binding, so a replacement can call either.
`patch_unbind` releases the binding.

Bindings form a stack, and releasing one out of order is safe. Releasing a
binding that is not selected leaves the selection unchanged; releasing the
selected one selects the newest binding still live. Otherwise, a module that
released its binding could overwrite a replacement chosen after it. Ownership
comes from the calling module, so `patch_unbind` releases only the calling
module's own bindings; the protocol's `patch.release` releases a binding
whoever owns it.

Call both on the executor that runs the target. Both calls work on the object
that owns the target, and a call from another thread is refused, because that
work on the wrong thread would fail as a race inside the process, without a
visible error.

`agent_snippet_audio_pulse` does exactly this: it binds a step function that
sets the cube's angle, tint and scale from the audio, and unbinds it when the
snippet is switched off.

### Calls already in progress

A store into the slot affects the next call that loads the slot. A call
already in progress continues in its current code. The agent does not drain
the calls in progress, so a module must keep the code and data used by its
replacement alive until its own thread is idle.

## Unsafe memory and symbols

The executable is linked with `--export-dynamic`, so dynamically visible host
symbols can be resolved by name, and a function with local binding is found in
the `.symtab` of the host or of the module given by `object` (`offset` selects
one of several functions with the same name):

```bash
python3 tools/agentctl.py call symbol.resolve \
  --params '{"name":"cube_step_builtin"}'
```

With `--unsafe-agent`:

```bash
python3 tools/agentctl.py call unsafe.memory.read \
  --params '{"address":"0x...","size":32}'
python3 tools/agentctl.py call unsafe.memory.write \
  --params '{"address":"0x...","base64":"..."}'
```

These commands use `process_vm_readv` and `process_vm_writev` on the current
PID. They can read or corrupt any mapped user-space state, within the kernel's
permissions. `unsafe.crash` dereferences a null pointer on purpose, to test
crash collection.

`dlsym` does not expose every ordinary ELF symbol, and the agent reads
`.symtab` only for functions (`src/agent/elf_object.h`). A fuller
implementation would also index data symbols, DWARF, build IDs, loaded-module
biases and the Ninja object of each symbol, and then pass typed raw addresses
to modules compiled at run time or to an in-memory ELF linker.

## End-to-end test

After a Qt build, run:

```bash
python3 tools/smoke_test.py --build-dir build/release --keep-runtime
```

The test launches the application on the current display or on Xvfb,
connects to the socket, queries the object tree, tests entry patching, loads
the private-state, persistent-observer and render-context snippets, replays
retained completion events, captures a PNG of the framebuffer, and requests a
clean process exit. The logs, the screenshot and the transcript are kept when
requested (`--keep-runtime`) or when a failure occurs.

## Repository map

```text
include/agent/agent_abi.h       stable snippet host ABI
include/demo/cube_step_abi.h    patch function/descriptor ABI
src/agent/runtime_agent.*       JSON socket, one command table, and dispatch; does not
                                mention any application
src/agent/object_registry.*     QObject IDs and reflection
src/agent/module_registry.*     dlopen, snippet descriptors, module identities
src/agent/patch_service.*       patch_bind for any host function, and sets of them
src/agent/elf_object.*          ELF sections and symbols; a function by address or name,
                                from the dynamic symbol table or a .symtab
src/agent/function_json.h       the JSON form of a function reference in a request, read by
                                one rule
src/agent/address_text.h        the text form of an address or offset, written in answers and
                                sent back in requests
src/agent/elf_note.h            the GNU build-id note, parsed in one place
src/agent/module_admission.h    the record of a module's admission; its fields are defined
                                only here
src/agent/spin_drain.*          writing an entry while other threads may call it
src/cube_patches.*              the cube's patch commands for its step function
src/agent/build_id.*            the running executable's GNU build id
src/agent/entry_hotpatch.*      writing mapped text, and encoding the gateway
src/agent/patch_site.*          where a function may be patched, from the compiler's record
src/agent/patch_manager.*       what is installed, and which replacement is selected
src/agent/patch_registry.*      owns a manager per entry for the life of the process
src/agent/write_admission.*     the admission record of a write into live text
src/agent/gateway_record.h      one gateway's slot; the slot is not freed
src/agent/quiescence*.h         the quiescence policies that decide when writing an entry
                                is safe
src/agent/coverage_manifest.*   reading the build's coverage decision at run time
tools/analyze_coverage.py       deciding, at build time, whether replacing reaches every call
src/cube_protocol.*             the cube's commands, events, executor and hello fields,
                                registered with the agent from main.cpp
src/cube_widget.*               the OpenGL cube, its frameRendered signal and its queue of
                                render work
snippets/                       native runtime code examples and scene modifications
snippets/scene_toggle.h         the Cube menu entry added at run time, shared by the scene
                                snippets
snippets/cube_mesh.h            vertex-buffer claim and overlap rules for the scene snippets
snippets/audio_pulse.cpp        sets the cube's angle, tint and scale and draws geometry
                                around it from the system audio
snippets/cube_gravity.h         the gravity of a uniform cube in closed form, and the forces
                                in its turning frame
snippets/kangaroo_math.h        vectors and walking over the cube's surface
snippets/kangaroo_rig.h         a kangaroo as rounded cones, from a pose
snippets/kangaroo_sim.h         the mob, the billabongs and the planet's response to the
                                mob; standard library only
snippets/kangaroo_planet.cpp    draws the planet and the mob and binds the step function
snippets/kangaroo_panel.h       the planet's control panel, docked beside the cube
snippets/soliloquy_intermission.cpp
                                captions over the cube: soliloquies, intermissions,
                                an epilogue and a curtain
snippets/projection_camera.h    a camera for the cube's widget, written into the widget's
                                projection matrix
snippets/tesseract.cpp          the cube as a tesseract, in perspective, stereographically or sliced
snippets/tesseract_math.h       the tesseract, its rotations, projections and exact slices;
                                standard library only
snippets/tesseract_panel.h      the tesseract's control panel
snippets/response_chart.h       the jack's head charted as a second-order system, over the cube
snippets/audio_analysis.h       capture, FFT and onset detection; it depends only on
                                PulseAudio and the standard library, so, unlike cube_mesh.h
                                and scene_toggle.h beside it, it does not use Qt, the agent
                                ABI or this demo's code
patches/                        function replacement examples
tests/                          the C++ self-tests (hotpatch_selftest.cpp,
                                kangaroo_physics_selftest.cpp, tesseract_selftest.cpp and
                                others) and the Python tests of the protocol, agentctl and
                                the build oracle
tools/agentctl.py               protocol client, including snippet reload
tools/compile_snippet.py        the build oracle, run by agentctl.py compile
tools/file_lock.py              one exclusive file lock, waited for or tried once: a build
                                tree's cmake and ninja steps, agentctl's start of a host on a
                                socket, and an application's launcher and single-instance
                                processes, such as the booth's
tools/read_build_id.py          reads an executable's GNU build id
tools/pyattach.py               runs a Python file inside a live Python process without an
                                agent
tools/pyhandover.py             reloads a Python HTTP service in place, with its state
                                handed over
tools/smoke_test.py             end-to-end GUI test
scripts/validate.sh             O3/LTO/CET and build-oracle validation
```
