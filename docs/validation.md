# Validating a build

The patcher has to work with the code that each of three builds generates. The
first is the Release build:

```bash
cmake --preset release
cmake --build --preset release --parallel
ctest --preset release --output-on-failure
```

CMakeLists.txt and booth/CMakeLists.txt register the tests, and
`ctest --preset release -N` lists the ones this build registered. A few of
them are registered only when CMake finds their requirements, such as git for
the migration tests and Python 3 for `python-tool-tests`.

The same suite runs in a build with GCC's link-time optimization. In that build,
`-fno-lto` on `src/cube_step.cpp` has to keep the target an ordinary object,
so its callers in other translation units see only its declaration:

```bash
cmake --preset release-lto
cmake --build --preset release-lto --parallel
ctest --preset release-lto --output-on-failure
```

The third build emits the Intel CET/IBT landing pads:

```bash
cmake --preset release-cet
cmake --build --preset release-cet --parallel
ctest --preset release-cet --output-on-failure
```

In it, the target's disassembly begins with `endbr64`, followed by the 20 NOP
bytes that `RUNTIME_AGENT_PATCH_AREA_BYTES` in CMakeLists.txt reserves. The
patcher leaves `endbr64` intact and changes the bytes from `entry + 4` on. The
tests also check that the patcher refuses a replacement without an `ENDBR64`
landing pad for a target prepared behind one.

All three builds need Qt 6. For a Qt outside the system's default prefixes, set
the `CMAKE_PREFIX_PATH` environment variable, because the presets do not set
it:

```bash
export CMAKE_PREFIX_PATH=/path/to/Qt/6.9.3/gcc_64
```

`./scripts/validate.sh` configures, builds and tests all three. For each build
it then compiles the wobble patch through the build oracle against that build's
compile database and runs `hotpatch_selftest` with the result. With
`--with-gui`, it then runs `tools/smoke_test.py` against `build/release`, and
the smoke test starts the application and sends it commands through its agent.

In the Release build's compile database, the command for `src/cube_step.cpp`
contains `-O3`.

Inspect the prepared entry:

```bash
objdump -d -M intel build/release/hotpatch_selftest \
  | sed -n '/<cube_step_builtin>:/,+20p'
readelf -SW build/release/hotpatch_selftest \
  | grep __patchable_function_entries
```

Build a patch module through the build oracle, and run the self-test with it to
redirect the entry to the module's replacement and roll the redirect back.
More than one target compiles `src/cube_step.cpp`, the application and
`hotpatch_selftest` among them, so `--context` identifies the self-test's
object file:

```bash
python3 tools/agentctl.py compile patches/wobble_patch.cpp \
  --context hotpatch_selftest.dir/src/cube_step.cpp.o \
  --output build/release/oracle_wobble.so \
  --respect-access-control

./build/release/hotpatch_selftest build/release/oracle_wobble.so
```

A second patch is built and tested the same way:

```bash
python3 tools/agentctl.py compile patches/reverse_patch.cpp \
  --context hotpatch_selftest.dir/src/cube_step.cpp.o \
  --output build/release/oracle_reverse.so \
  --respect-access-control

./build/release/hotpatch_selftest build/release/oracle_reverse.so
```

The GUI validation command is:

```bash
python3 tools/smoke_test.py --build-dir build/release --keep-runtime
```
