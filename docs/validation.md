# Validating a build

Three builds, differing in the codegen the patcher has to survive:

```bash
cmake --preset release
cmake --build --preset release --parallel
ctest --preset release --output-on-failure
```

Expected tests:

```text
thread-accounting
writable-page
raw-entry-hotpatch-wobble
raw-entry-hotpatch-reverse
module-teardown
agent-lifetime
unstamped-host
got-reach
kangaroo-physics
tesseract-maths
coverage-admission-order
python-tool-tests
```

The same suite with GCC interprocedural optimization enabled, which is what
`-fno-lto` on the target has to hold out against:

```bash
cmake --preset release-lto
cmake --build --preset release-lto --parallel
ctest --preset release-lto --output-on-failure
```

The CET/IBT layout has its own build:

```bash
cmake --preset release-cet
cmake --build --preset release-cet --parallel
ctest --preset release-cet --output-on-failure
```

Its target disassembly begins with `endbr64`, followed by 16 NOP bytes. The
patcher leaves `endbr64` intact and changes the bytes beginning at `entry + 4`.
The tests also reject a CET-prepared target paired with a replacement lacking
an `ENDBR64` landing pad.

Qt 6 is required for all three. `cmake` finds it from the `CMAKE_PREFIX_PATH`
environment variable, which the presets do not set:

```bash
export CMAKE_PREFIX_PATH=/path/to/Qt/6.9.3/gcc_64
```

`./scripts/validate.sh` runs all three, then rebuilds the patch module through
the build oracle against each one's compile database and exercises it. Add
`--with-gui` to drive the running application afterwards.

The Release compile database should show `-O3` for `src/cube_step.cpp`.

Inspect the prepared entry:

```bash
objdump -d -M intel build/release/hotpatch_selftest \
  | sed -n '/<cube_step_builtin>:/,+20p'
readelf -SW build/release/hotpatch_selftest \
  | grep __patchable_function_entries
```

Build a fresh patch module through the build oracle, then exercise redirect and
rollback. The application and the self-test each compile `src/cube_step.cpp`, so
the context names the object:

```bash
python3 tools/agentctl.py compile patches/wobble_patch.cpp \
  --context hotpatch_selftest.dir/src/cube_step.cpp.o \
  --output build/release/oracle_wobble.so \
  --respect-access-control

./build/release/hotpatch_selftest build/release/oracle_wobble.so
```

A second patch, through the same command:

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
