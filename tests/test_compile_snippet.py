from __future__ import annotations

import dataclasses
import json
import sys
import tempfile
import unittest
from pathlib import Path

TOOLS_DIR = Path(__file__).resolve().parents[1] / "tools"
sys.path.insert(0, str(TOOLS_DIR))

from compile_snippet import (
    AGENT_MODULE_MAP,
    BuildOracleError,
    compile_module,
    derive_shared_object_command,
    host_binaries,
    link_arguments,
    load_database,
    load_link_record,
    preset_tree,
    select_entry,
)


class CompileSnippetTests(unittest.TestCase):
    def make_database(self, root: Path, *, arguments: bool = True) -> Path:
        source = root / "src" / "widget.cpp"
        source.parent.mkdir(parents=True)
        source.write_text("int widget() { return 1; }\n", encoding="utf-8")
        tokens = [
            "/usr/bin/c++",
            "-DAPP=1",
            "-I../include",
            "-std=gnu++20",
            "-march=x86-64-v3",
            "-O3",
            "-flto=auto",
            "-fno-fat-lto-objects",
            "-fuse-linker-plugin",
            "-fPIE",
            "-MMD",
            "-MF",
            "widget.d",
            "-MT",
            "widget.o",
            "-c",
            str(source),
            "-o",
            "widget.o",
        ]
        item = {
            "directory": str(root),
            "file": str(source),
            "output": "CMakeFiles/app.dir/src/widget.cpp.o",
        }
        if arguments:
            item["arguments"] = tokens
        else:
            import shlex

            item["command"] = shlex.join(tokens)
        path = root / "compile_commands.json"
        path.write_text(json.dumps([item]), encoding="utf-8")
        return path

    def test_load_select_and_transform_arguments(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            database = self.make_database(root)
            entry = select_entry(load_database(database), "src/widget.cpp")
            snippet = root / "snippet.cpp"
            snippet.write_text("extern \"C\" int x() { return 2; }\n", encoding="utf-8")
            output = root / "snippet.so"
            command = derive_shared_object_command(entry, snippet, output)

            self.assertEqual(command[0], "/usr/bin/c++")
            self.assertIn("-DAPP=1", command)
            self.assertIn("-I../include", command)
            self.assertIn("-std=gnu++20", command)
            self.assertIn("-march=x86-64-v3", command)
            # The command keeps the context's own optimisation level, as the
            # build compiled the context.
            self.assertIn("-O3", command)
            self.assertNotIn("-Og", command)
            self.assertIn("-fPIC", command)
            self.assertIn("-fno-access-control", command)
            self.assertIn("-shared", command)
            self.assertNotIn("-flto=auto", command)
            self.assertNotIn("-fno-fat-lto-objects", command)
            self.assertNotIn("-fuse-linker-plugin", command)
            self.assertNotIn("-fPIE", command)
            self.assertNotIn("-MMD", command)
            self.assertNotIn("widget.d", command)
            self.assertNotIn(str(entry.file), command)
            self.assertEqual(command[-2:], ["-o", str(output.resolve())])

    def test_a_named_optimisation_level_replaces_the_contexts(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            entry = select_entry(load_database(self.make_database(root)), "src/widget.cpp")
            command = derive_shared_object_command(entry, root / "snippet.cpp", root / "snippet.so", optimization="Og")
            self.assertIn("-Og", command)
            self.assertNotIn("-O3", command)

    def write_link_record(self, root: Path, **fields) -> Path:
        folder = root / "module-links"
        folder.mkdir(exist_ok=True)
        record = {"target": "app_module", "output": str(root / "app_module.so"), "sourceDir": str(root),
                  "sources": [str(root / "autogen" / "mocs_compilation.cpp"), "src/widget.cpp"],
                  "linkLibraries": ["Qt6::Core", "pulse-simple", "/usr/lib/libextra.so", "-pthread", ""],
                  "hostBinary": str(root / "host")}
        record.update(fields)
        (folder / "app_module.json").write_text(json.dumps(record), encoding="utf-8")
        return folder / "app_module.json"

    def test_the_link_record_of_a_module_target_names_its_output_libraries_and_host(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            database = self.make_database(root)
            self.write_link_record(root)
            record = load_link_record(database, root / "src" / "widget.cpp")
            self.assertEqual(record["target"], "app_module")
            self.assertIsNone(load_link_record(database, root / "src" / "other.cpp"))
            # Libraries given as CMake targets are resolved from the host, and
            # files and plain library names are passed to the linker.
            self.assertEqual(link_arguments(record), ["-lpulse-simple", "/usr/lib/libextra.so", "-pthread"])
            # host_binaries() lists the host binary, and a configure must leave
            # that binary unchanged.
            self.assertEqual(host_binaries(root, None), [(root / "host").resolve()])

            # Both targets compile this source. load_link_record selects the
            # record by the compilation's output, even when the other target's
            # record sorts first.
            folder = root / "module-links"
            (folder / "another.json").write_text(json.dumps({**record, "target": "another"}))
            selected = load_link_record(database, root / "src/widget.cpp", "CMakeFiles/app_module.dir/src/widget.cpp.o")
            self.assertEqual(selected["target"], "app_module")

    def test_a_module_targets_source_builds_to_its_output_with_its_libraries_after_the_source(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            database = self.make_database(root)
            self.write_link_record(root, hostBinary="")
            built = compile_module(root / "src" / "widget.cpp", database, dry_run=True)
            self.assertEqual(built["output"], str((root / "app_module.so").resolve()))
            arguments = built["arguments"]
            source = arguments.index(str((root / "src" / "widget.cpp").resolve()))
            self.assertLess(source, arguments.index("-lpulse-simple"))
            # The module is written beside the output and then renamed onto it.
            self.assertEqual(arguments[-1], str((root / "app_module.so.new").resolve()))
            # A source that is not built by any module target needs an
            # --output.
            (root / "snippet.cpp").write_text("int y() { return 3; }\n", encoding="utf-8")
            with self.assertRaisesRegex(BuildOracleError, "name --output"):
                compile_module(root / "snippet.cpp", database, context="src/widget.cpp", dry_run=True)

    def test_a_module_of_several_units_compiles_each_and_links_them(self) -> None:
        """Every translation unit of the context's module target is compiled
        with its own flags to an object of its own, and the objects are linked.
        The source being built takes the place of the context in the module."""
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            database = self.make_database(root)
            entries = json.loads(database.read_text(encoding="utf-8"))
            entries[0]["output"] = "CMakeFiles/app_module.dir/src/widget.cpp.o"
            helper = root / "src" / "helper.cpp"
            helper.write_text("int helper() { return 2; }\n", encoding="utf-8")
            entries.append({"directory": str(root), "file": str(helper),
                            "output": "CMakeFiles/app_module.dir/src/helper.cpp.o",
                            "arguments": ["/usr/bin/c++", "-DHELPER=1", "-O2", "-c", str(helper),
                                          "-o", "helper.o"]})
            database.write_text(json.dumps(entries), encoding="utf-8")
            self.write_link_record(root, hostBinary="", sources=["src/widget.cpp", "src/helper.cpp", "src/helper.h"])
            built = compile_module(root / "src" / "widget.cpp", database, dry_run=True)
            units = built["units"]
            self.assertEqual([unit["contextFile"] for unit in units],
                             [str((root / "src" / "widget.cpp").resolve()), str(helper.resolve())])
            for unit in units:
                self.assertIn("-c", unit["arguments"])
                self.assertTrue(unit["arguments"][-1].endswith(".o"), unit["arguments"])
            self.assertIn("-DHELPER=1", units[1]["arguments"])
            self.assertNotIn("-DHELPER=1", units[0]["arguments"])
            arguments = built["arguments"]
            self.assertIn("-shared", arguments)
            for unit in units:
                self.assertIn(unit["output"], arguments)
            self.assertLess(arguments.index(units[1]["output"]), arguments.index("-lpulse-simple"))
            self.assertEqual(arguments[-1], str((root / "app_module.so.new").resolve()))

            # Selecting the second unit must not move it ahead of the first:
            # both the linker and the recorded retained runtime use this order.
            from_helper = compile_module(helper, database, dry_run=True)
            self.assertEqual([u["contextFile"] for u in from_helper["units"]],
                             [u["contextFile"] for u in units])
            first, second = (u["output"] for u in from_helper["units"])
            self.assertLess(from_helper["arguments"].index(first), from_helper["arguments"].index(second))

    def test_agentctl_compile_adds_no_build_id(self) -> None:
        # A host admits a module by its interface record, so agentctl compile
        # does not write a host's build id into a module. --host-binary gives
        # the path of a binary that a configure must leave unchanged, and it
        # does not add anything to the command.
        import agentctl
        from contextlib import redirect_stdout
        from io import StringIO

        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            self.make_database(root)
            self.write_link_record(root)
            host = Path(sys.executable).resolve()
            printed = StringIO()
            with redirect_stdout(printed):
                status = agentctl.main(["--compact", "compile", str(root / "src" / "widget.cpp"),
                                        "--build-dir", str(root), "--host-binary", str(host), "--dry-run"])
            self.assertEqual(status, 0)
            built = json.loads(printed.getvalue())
            self.assertNotIn("buildId", built)
            self.assertFalse([token for token in built["arguments"] if "BUILD_ID" in token], built["arguments"])

    def test_a_stale_database_is_configured_again_or_refused(self) -> None:
        import os
        import compile_snippet
        with tempfile.TemporaryDirectory() as tmp:
            build = Path(tmp)
            lists = build / "CMakeLists.txt"
            lists.write_text("project(x)\n")
            (build / "build.ninja").write_text(f"rule RERUN_CMAKE\n  command = cmake\nbuild build.ninja: RERUN_CMAKE | {lists} $\n    {build}/other$ dir/x.cmake\n  pool = console\n")
            self.assertEqual(compile_snippet.cmake_inputs(build), [lists, build / "other dir" / "x.cmake"])
            database = build / "compile_commands.json"
            database.write_text("[]")
            os.utime(lists, ns=(database.stat().st_mtime_ns + 10**9,) * 2)
            self.assertEqual(compile_snippet.stale_inputs(database), [lists])
            source = build / "module.cpp"
            source.write_text("int x;\n")
            with self.assertRaisesRegex(BuildOracleError, "older than .*CMakeLists.txt.*configure the build again"):
                compile_snippet.compile_module(source, database, output=build / "m.so", configure=False)

    def test_a_stale_build_without_a_host_binary_to_guard_is_not_configured(self) -> None:
        import os
        import compile_snippet
        with tempfile.TemporaryDirectory() as tmp:
            build = Path(tmp)
            lists = build / "CMakeLists.txt"
            lists.write_text("project(x)\n")
            (build / "build.ninja").write_text(f"build build.ninja: RERUN_CMAKE | {lists}\n")
            database = build / "compile_commands.json"
            database.write_text("[]")
            os.utime(lists, ns=(database.stat().st_mtime_ns + 10**9,) * 2)
            source = build / "module.cpp"
            source.write_text("int x;\n")
            with self.assertRaisesRegex(BuildOracleError, "the link records do not give a host binary"):
                compile_snippet.compile_module(source, database, output=build / "m.so")
            self.assertEqual(compile_snippet.host_binaries(build, None), [])
            (build / "module-links").mkdir()
            (build / "module-links" / "m.json").write_text(json.dumps({"hostBinary": str(build / "host")}))
            self.assertEqual(compile_snippet.host_binaries(build, None), [build / "host"])
            self.assertEqual(compile_snippet.binary_reading(build / "host"), {"missing": True})

    def test_the_files_a_compile_read_come_from_its_dependency_listing(self) -> None:
        import compile_snippet
        with tempfile.TemporaryDirectory() as tmp:
            listing = Path(tmp) / "m.d"
            listing.write_text("m.so.new: ../src/m.cpp /usr/include/a\\ b.h \\\n /abs/c.h\n")
            self.assertEqual(compile_snippet.dependencies(listing, Path("/build")),
                             [Path("/build/../src/m.cpp"), Path("/usr/include/a b.h"), Path("/abs/c.h")])

    def test_command_string_database(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            database = self.make_database(root, arguments=False)
            entries = load_database(database)
            self.assertEqual(len(entries), 1)
            self.assertEqual(entries[0].file.name, "widget.cpp")
            raw = json.loads(database.read_text())
            del raw[0]["output"]
            database.write_text(json.dumps(raw))
            self.assertEqual(load_database(database)[0].output, "widget.o")

    def test_unknown_context_is_reported(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            entries = load_database(self.make_database(root))
            with self.assertRaises(BuildOracleError):
                select_entry(entries, "does-not-exist.cpp")

    def test_a_hidden_visibility_context_links_with_the_agent_module_map(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            entry = select_entry(load_database(self.make_database(root)), "src/widget.cpp")
            snippet = root / "snippet.cpp"
            snippet.write_text("extern \"C\" int x() { return 2; }\n", encoding="utf-8")
            output = root / "snippet.so"
            link = f"-Wl,--version-script={AGENT_MODULE_MAP}"
            self.assertTrue(AGENT_MODULE_MAP.is_file())
            # A context compiled the way limit_module_exports compiles agent
            # modules is linked the same way.
            module = dataclasses.replace(entry, arguments=(entry.arguments[0], "-fvisibility=hidden", *entry.arguments[1:]))
            self.assertIn(link, derive_shared_object_command(module, snippet, output))
            # Any other context keeps its exports, such as a host translation
            # unit used as the build context of a patch.
            self.assertNotIn(link, derive_shared_object_command(entry, snippet, output))
            # The last visibility option counts.
            self.assertNotIn(link, derive_shared_object_command(module, snippet, output, extra=["-fvisibility=default"]))


ROOT = TOOLS_DIR.parent
BUILD = Path(__import__("os").environ.get("RUNTIME_AGENT_TEST_BUILD_DIR", preset_tree(ROOT)))


def configure_only(directory: Path) -> Path:
    """Return a build directory of this checkout that CMake has configured and
    that has not been built. The oracle promises to work in such a tree: it
    runs its own configure there and builds only the autogen steps needed by a
    module, because a crashed host is started again from the host binary in
    such a tree. It is configured with the host build's settings
    (build_settings)."""
    import subprocess
    import compile_snippet
    import file_lock
    options = compile_snippet.build_settings(ROOT).options
    directory.mkdir(parents=True, exist_ok=True)
    with file_lock.exclusive(compile_snippet.build_tree_lock(directory)):
        subprocess.run(["cmake", "-S", str(ROOT), "-B", str(directory), "-G", "Ninja",
                        "-DCMAKE_BUILD_TYPE=Release", *options], check=True, capture_output=True, timeout=240)
    return directory


class FileLock(unittest.TestCase):
    """tools/file_lock.py takes one exclusive lock on a file and reports how
    long it waited for the lock."""

    def test_a_held_lock_makes_another_process_wait_and_says_how_long(self) -> None:
        import subprocess
        import time
        import file_lock
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "tree" / "qtra-build.lock"
            waiter = [sys.executable, "-c",
                      "import sys; sys.path.insert(0, sys.argv[1]); import file_lock; from pathlib import Path\n"
                      "with file_lock.exclusive(Path(sys.argv[2])) as waited: print(waited)",
                      str(TOOLS_DIR), str(path)]
            with file_lock.exclusive(path) as waited:
                self.assertEqual(waited, 0.0)
                self.assertTrue(path.is_file())
                self.assertEqual(path.stat().st_mode & 0o777, 0o600)
                other = subprocess.Popen(waiter, stdout=subprocess.PIPE, text=True)
                time.sleep(.3)
                self.assertIsNone(other.poll(), "the other process did not wait for the lock")
                with self.assertRaisesRegex(RuntimeError, "already holds the lock"):
                    with file_lock.exclusive(path):
                        pass
            stdout, _ = other.communicate(timeout=10)
            # The other process waited from reaching the lock until the holder
            # released it.
            self.assertGreater(float(stdout), 0, stdout)
            with file_lock.exclusive(path) as waited:
                self.assertEqual(waited, 0.0)

    def test_an_attempt_says_whether_it_got_the_lock_and_reads_the_holders_note(self) -> None:
        import subprocess
        import file_lock
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "listener.lock"
            other = [sys.executable, "-c",
                     "import sys; sys.path.insert(0, sys.argv[1]); import file_lock; from pathlib import Path\n"
                     "with file_lock.attempt(Path(sys.argv[2])) as lock: print(lock.acquired, lock.note())",
                     str(TOOLS_DIR), str(path)]
            with file_lock.attempt(path) as lock:
                self.assertTrue(lock.acquired)
                lock.leave_note("4242")
                self.assertEqual(lock.note(), "4242")
                # Another process finds the lock taken at once and reads the
                # note.
                self.assertEqual(subprocess.run(other, capture_output=True, text=True, timeout=10).stdout.split(),
                                 ["False", "4242"])
                # So does this process when it opens the file again, without
                # waiting for itself.
                with file_lock.attempt(path) as again:
                    self.assertFalse(again.acquired)
                    self.assertEqual(again.note(), "4242")
                    with self.assertRaisesRegex(RuntimeError, "only the holder"):
                        again.leave_note("1")
                with self.assertRaisesRegex(RuntimeError, "already holds the lock"):
                    with file_lock.exclusive(path):
                        pass
            self.assertEqual(subprocess.run(other, capture_output=True, text=True, timeout=10).stdout.split(),
                             ["True", "4242"])

    def test_an_inherited_descriptor_is_adopted_held_and_released_when_the_block_ends(self) -> None:
        import os
        import subprocess
        import file_lock
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "toggle.lock"
            other = [sys.executable, "-c",
                     "import sys; sys.path.insert(0, sys.argv[1]); import file_lock; from pathlib import Path\n"
                     "with file_lock.attempt(Path(sys.argv[2])) as lock: print(lock.acquired)",
                     str(TOOLS_DIR), str(path)]
            with file_lock.attempt(path) as first:
                self.assertTrue(first.acquired)
                # A previous generation passes its descriptor on. The
                # descriptor refers to the same open file, so the lock stays
                # held across the handover.
                passed = os.dup(first.descriptor)
            with file_lock.attempt(path, inherited=passed) as adopted:
                self.assertTrue(adopted.acquired)
                self.assertEqual(subprocess.run(other, capture_output=True, text=True, timeout=10).stdout.split(), ["False"])
            self.assertEqual(subprocess.run(other, capture_output=True, text=True, timeout=10).stdout.split(), ["True"])


class ConfiguredTree(unittest.TestCase):
    """The oracle builds modules in a tree that was configured and never built.
    Generated output appears in that tree only when the oracle asks the build
    for it."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.scratch = tempfile.TemporaryDirectory(prefix="qtra-configured-")
        cls.build = configure_only(Path(cls.scratch.name) / "build")
        cls.out = Path(cls.scratch.name) / "out"
        cls.out.mkdir()

    @classmethod
    def tearDownClass(cls) -> None:
        cls.scratch.cleanup()

    def test_a_module_of_several_units_builds_where_nothing_was_built(self) -> None:
        import subprocess
        autogen = self.build / "test_patch_tracer_autogen"
        self.assertFalse(autogen.exists())
        built = compile_module(ROOT / "tests" / "patch_tracer_module.cpp", self.build / "compile_commands.json",
                               context="test_patch_tracer.dir/tests/patch_tracer_module.cpp.o",
                               output=self.out / "tracer.so")
        self.assertEqual([unit["contextFile"] for unit in built["units"]][2:],
                         [str((ROOT / "src" / "agent" / "elf_object.cpp").resolve())], built["units"])
        (step,) = built["autogen"]
        self.assertEqual((step["step"], step["ran"], step["created"]), ("test_patch_tracer_autogen", True, True), step)
        self.assertTrue((autogen / "mocs_compilation.cpp").is_file())
        exports = subprocess.run(["nm", "-D", "--defined-only", str(self.out / "tracer.so")],
                                 capture_output=True, text=True, check=True).stdout
        self.assertIn("runtime_agent_snippet_init", exports)
        # The oracle did not build anything else: the tree has neither a host
        # nor an object of any target.
        self.assertFalse((self.build / "qt_runtime_cube").exists())
        self.assertEqual(list(self.build.rglob("*.o")), [])

        # When the module is built again, the autogen step runs and finds its
        # output up to date.
        again = compile_module(ROOT / "tests" / "patch_tracer_module.cpp", self.build / "compile_commands.json",
                               context="test_patch_tracer.dir/tests/patch_tracer_module.cpp.o",
                               output=self.out / "tracer.so")
        self.assertEqual((again["autogen"][0]["created"], again["autogen"][0]["changed"]), (False, False), again)

    def test_two_compiles_at_once_after_a_cmake_input_changed_take_turns_in_the_tree(self) -> None:
        """Every cmake and ninja step of the oracle in a tree runs under one
        exclusive lock on the tree (compile_snippet.build_tree_lock). Two
        compiles started together after CMakeLists.txt changed both find the
        tree stale. The one that takes the lock first configures the tree
        again, and the other finds the tree fresh once the lock is free, so the
        tree is configured once and both modules build. Without the lock, both
        would run cmake and ninja in the tree at once, and ninja would fail
        ("failed recompaction")."""
        import os
        import subprocess
        lists = ROOT / "CMakeLists.txt"
        kept = lists.stat()
        database = self.build / "compile_commands.json"
        os.utime(lists, ns=(kept.st_atime_ns, max(kept.st_mtime_ns, database.stat().st_mtime_ns) + 10**9))
        self.addCleanup(os.utime, lists, ns=(kept.st_atime_ns, kept.st_mtime_ns))
        sources = [("tests/drawing_probe_module.cpp", "drawing.so"), ("tests/local_target_module.cpp", "local.so")]
        runs = [subprocess.Popen([sys.executable, str(TOOLS_DIR / "agentctl.py"), "--compact", "compile", str(ROOT / source),
                                  "--build-dir", str(self.build), "--output", str(self.out / name)],
                                 stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) for source, name in sources]
        answers = []
        for run in runs:
            stdout, stderr = run.communicate(timeout=900)
            self.assertEqual(run.returncode, 0, stderr[-3000:])
            answers.append(json.loads(stdout))
        self.assertEqual([("configured" in answer) for answer in answers].count(True), 1,
                         [answer.get("configured") for answer in answers])
        for answer in answers:
            if "buildTreeLock" in answer:
                self.assertGreater(answer["buildTreeLock"]["waitedMs"], 0, answer["buildTreeLock"])
                self.assertEqual(answer["buildTreeLock"]["path"], str(self.build.resolve() / "qtra-build.lock"))
        for _source, name in sources:
            self.assertTrue((self.out / name).is_file(), name)

    def test_the_autogen_step_of_every_module_runs_alone(self) -> None:
        """The oracle runs a module target's autogen step only when the target's
        own cmake_autogen command is the only command in the step's chain
        (ninja_autogen_command). A generated source scanned by AUTOMOC, or a
        dependency on another target, puts more commands into that chain, so
        this test checks the step of every module target in the configured
        tree."""
        import compile_snippet
        targets = sorted(json.loads(record.read_text())["target"]
                         for record in (self.build / "module-links").glob("*.json"))
        self.assertTrue(targets)
        units = {Path(entry["file"]) for entry in json.loads((self.build / "compile_commands.json").read_text())}
        for target in targets:
            # The oracle finds the step from the unit generated by AUTOMOC; a
            # target with AUTOMOC off does not have that unit or a step.
            unit = next((u for u in units if u.name == "mocs_compilation.cpp"
                         and u.parent.name == f"{target}_autogen"), None)
            if unit is None:
                continue
            with self.subTest(target=target):
                compile_snippet.ninja_autogen_command(self.build, compile_snippet.autogen_step(self.build, unit))

    def test_the_autogen_step_is_refused_when_it_would_build_more(self) -> None:
        import compile_snippet
        with tempfile.TemporaryDirectory() as tmp:
            build = Path(tmp)
            (build / "build.ninja").write_text(
                "rule run\n  command = $cmd\n"
                "build lib.o: run\n  cmd = cc -c lib.c -o lib.o\n"
                "build m_autogen/timestamp: run lib.o\n"
                "  cmd = cmake -E cmake_autogen CMakeFiles/m_autogen.dir/AutogenInfo.json Release\n"
                "build m_autogen: phony m_autogen/timestamp\n")
            with self.assertRaisesRegex(BuildOracleError, "would also run 1 other command.*cc -c lib.c"):
                compile_snippet.refresh_autogen(build, "m_autogen", [])
            self.assertFalse((build / "lib.o").exists())
            self.assertIsNone(compile_snippet.autogen_step(build, build / "src" / "m.cpp"))
            self.assertEqual(compile_snippet.autogen_step(build, build / "sub" / "m_autogen" / "mocs_compilation.cpp"),
                             "sub/m_autogen")



# The configure presets of a scratch checkout. The oracle configures with the
# `release` preset, and that preset writes its tree to the same place as this
# repository's preset, so the tests find the tree through preset_tree as the
# oracle does.
SCRATCH_PRESETS = json.dumps({
    "version": 6, "cmakeMinimumRequired": {"major": 3, "minor": 21, "patch": 0},
    "configurePresets": [{"name": "release", "generator": "Ninja", "binaryDir": "${sourceDir}/build/release",
                          "cacheVariables": {"CMAKE_BUILD_TYPE": "Release"}}]})


def git_repository(root: Path) -> Path:
    """Create a repository at root with one commit that holds
    CMakePresets.json, and return its main worktree."""
    import subprocess
    root.mkdir(parents=True)
    (root / "CMakePresets.json").write_text(SCRATCH_PRESETS, encoding="utf-8")
    subprocess.run(["git", "-C", str(root), "init", "--quiet"], check=True)
    subprocess.run(["git", "-C", str(root), "add", "CMakePresets.json"], check=True)
    subprocess.run(["git", "-C", str(root), "-c", "user.name=test", "-c", "user.email=test@invalid",
                    "commit", "--quiet", "-m", "start"], check=True)
    return root.resolve()


class QtOracle(unittest.TestCase):
    def configure_fixture(self, generator: str, *, discovered_header: bool = False,
                          extra_cmake: str = "", config: str = "Release") -> tuple[Path, Path]:
        import subprocess
        import compile_snippet
        scratch = tempfile.TemporaryDirectory(prefix="qtra-qt-oracle-")
        self.addCleanup(scratch.cleanup)
        root = git_repository(Path(scratch.name) / "src")
        build = Path(scratch.name) / "build"
        (root / "include").mkdir()
        (root / "include/widget.h").write_text('''#pragma once
#include <QObject>
#define WIDGET_REVISION "earlier"
class Widget : public QObject {
    Q_OBJECT
    Q_CLASSINFO("revision", WIDGET_REVISION)
    Q_CLASSINFO("config", ORACLE_BUILD_CONFIG)
};
''')
        (root / "main.cpp").write_text('''#include <QMetaClassInfo>
#include <QLibrary>
#include <cstdio>
#include "widget.h"
int main(int argc, char **argv) {
    if (argc == 1) {
        std::puts(Widget::staticMetaObject.classInfo(0).value());
        return 0;
    }
    QLibrary module(QString::fromLocal8Bit(argv[1]));
    auto revision = reinterpret_cast<const char *(*)()>(module.resolve("runtime_agent_snippet_init"));
    if (!revision) {
        std::fprintf(stderr, "%s\\n", qPrintable(module.errorString()));
        return 1;
    }
    std::puts(revision());
}
''')
        (root / "module.cpp").write_text('''#include <QMetaClassInfo>
#include "widget.h"
#include <cstring>
class Local : public QObject {
    Q_OBJECT
    Q_CLASSINFO("revision", WIDGET_REVISION)
};
extern "C" const char *runtime_agent_snippet_init() {
    const char *revision = Widget::staticMetaObject.classInfo(0).value();
    if (std::strcmp(Widget::staticMetaObject.classInfo(1).value(), ORACLE_BUILD_CONFIG) != 0)
        return "moc did not use the build configuration";
    return std::strcmp(revision, Local::staticMetaObject.classInfo(0).value()) == 0
        ? revision : "the two meta-objects disagree";
}
#include "module.moc"
''')
        (root / "CMakeLists.txt").write_text(r'''cmake_minimum_required(VERSION 3.21)
project(QtOracle LANGUAGES CXX)
find_package(Qt6 REQUIRED COMPONENTS Core)
set(CMAKE_AUTOMOC ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
add_compile_definitions(ORACLE_BUILD_CONFIG="$<CONFIG>")
include_directories(include)
add_executable(host main.cpp include/widget.h)
add_library(probe MODULE module.cpp include/widget.h)
target_link_libraries(host PRIVATE Qt6::Core)
target_link_libraries(probe PRIVATE Qt6::Core)
file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/module-links/probe.json" CONTENT
  "{\"target\": \"probe\", \"output\": \"$<TARGET_FILE:probe>\",
    \"sourceDir\": \"${CMAKE_SOURCE_DIR}\", \"hostBinary\": \"$<TARGET_FILE:host>\",
    \"sources\": [\"$<JOIN:$<TARGET_PROPERTY:probe,SOURCES>,\", \">\"],
    \"linkLibraries\": [\"$<TARGET_FILE:Qt6::Core>\"]}")
''')
        if discovered_header:
            # CMake finds this header during autogen, when it reads the moc
            # include, and searches the directory of module.cpp before -I.
            (root / "include/widget.h").rename(root / "widget.h")
            cmake = root / "CMakeLists.txt"
            cmake.write_text(cmake.read_text().replace("include_directories(include)", "include_directories(.)")
                             .replace("host main.cpp include/widget.h", "host main.cpp widget.h")
                             .replace("probe MODULE module.cpp include/widget.h", "probe MODULE module.cpp"))
            source = root / "module.cpp"
            source.write_text(source.read_text().replace('#include "widget.h"', '#include <widget.h>')
                              + '#include "moc_widget.cpp"\n')
        with (root / "CMakeLists.txt").open("a") as cmake:
            cmake.write(extra_cmake)
        subprocess.run(["git", "-C", str(root), "add", "."], check=True)
        subprocess.run(["git", "-C", str(root), "-c", "user.name=test", "-c", "user.email=test@invalid",
                        "commit", "--quiet", "-m", "Qt fixture"], check=True)
        options = compile_snippet.build_settings(ROOT).options
        subprocess.run(["cmake", "-S", str(root), "-B", str(build), "-G", generator,
                        f"-DCMAKE_BUILD_TYPE={config}", *options], check=True, capture_output=True, timeout=120)
        return root, build

    def test_moc_uses_the_header_from_the_target_host(self) -> None:
        self.check_targeted_moc("Ninja", "Release")

    def test_makefiles_uses_its_own_context_for_ordinary_and_targeted_moc(self) -> None:
        self.check_targeted_moc("Unix Makefiles", "Debug")

    def check_targeted_moc(self, generator: str, config: str) -> None:
        import subprocess
        import module_interface
        root, build = self.configure_fixture(generator, config=config)
        self.assertEqual((build / "build.ninja").is_file(), generator == "Ninja")
        subprocess.run(["cmake", "--build", str(build), "--target", "host"], check=True,
                       capture_output=True, timeout=120)
        host = build / "host"
        module_interface.record_target(build, "host", host)
        host_bytes = host.read_bytes()
        header = root / "include/widget.h"
        header.write_text(header.read_text().replace('"earlier"', '"later"'))

        def compile_and_read(name: str, *, against: Path | None = None) -> str:
            output = build.parent / f"{name}.so"
            done = subprocess.run([sys.executable, str(TOOLS_DIR / "agentctl.py"), "--compact", "compile",
                                   str(root / "module.cpp"), "--build-dir", str(build), "--output", str(output),
                                   *(["--host", str(against)] if against is not None else [])],
                                  capture_output=True, text=True, timeout=120)
            self.assertEqual(done.returncode, 0, done.stderr + done.stdout)
            compiled = json.loads(done.stdout)
            self.assertEqual(compiled["autogen"][0]["generator"], generator)
            self.assertIn(f'-DORACLE_BUILD_CONFIG="{config}"', compiled["units"][0]["arguments"])
            return subprocess.check_output([host, output], text=True, timeout=10).strip()

        self.assertEqual(subprocess.check_output([host], text=True, timeout=10).strip(), "earlier")
        self.assertEqual(compile_and_read("ordinary"), "later")
        autogen = build / "probe_autogen"
        generated = {p: p.read_bytes() for p in autogen.rglob("*") if p.is_file()}
        self.assertEqual(compile_and_read("targeted", against=host), "earlier")
        self.assertEqual({p: p.read_bytes() for p in autogen.rglob("*") if p.is_file()}, generated)
        self.assertEqual(compile_and_read("ordinary-again"), "later")
        self.assertEqual(host.read_bytes(), host_bytes)

    def test_makefiles_detects_stale_configure_inputs_and_configures_without_relinking(self) -> None:
        import os
        import subprocess
        from compile_snippet import binary_reading, stale_inputs
        root, build = self.configure_fixture("Unix Makefiles")
        subprocess.run(["cmake", "--build", str(build), "--target", "host"], check=True,
                       capture_output=True, timeout=120)
        host = build / "host"
        before = binary_reading(host)
        cmake = root / "CMakeLists.txt"
        with cmake.open("a") as stream:
            stream.write("\ntarget_compile_definitions(probe PRIVATE RECONFIGURED=1)\n")
        os.utime(cmake)
        db = build / "compile_commands.json"
        out = build.parent / "updated.so"
        self.assertIn(cmake, stale_inputs(db))
        with self.assertRaisesRegex(BuildOracleError, r"older than .*CMakeLists.txt"):
            compile_module(root / "module.cpp", db, output=out, configure=False)
        self.assertFalse(out.exists())
        self.assertFalse((build / "probe_autogen").exists())
        compiled = compile_module(root / "module.cpp", db, output=out)
        self.assertIn(str(cmake), compiled["configured"]["because"])
        self.assertEqual(compiled["configured"]["hostBinaries"][str(host)], {"before": before, "after": before})
        self.assertIn("-DRECONFIGURED=1", compiled["units"][0]["arguments"])
        self.assertEqual(stale_inputs(db), [])
        self.assertEqual(binary_reading(host), before)

    def test_makefiles_refuses_autogen_dependencies_with_recipes(self) -> None:
        cases = {
            "target": (r'''
add_custom_target(unrelated COMMAND "${CMAKE_COMMAND}" -E touch "${CMAKE_BINARY_DIR}/unrelated")
set_property(TARGET probe APPEND PROPERTY AUTOGEN_TARGET_DEPENDS unrelated)
''', r"would also build .*unrelated.dir/all", "unrelated"),
            "file": (r'''
add_custom_command(OUTPUT "${CMAKE_BINARY_DIR}/generated.h"
                   COMMAND "${CMAKE_COMMAND}" -E touch "${CMAKE_BINARY_DIR}/generated.h")
set_property(TARGET probe APPEND PROPERTY AUTOGEN_TARGET_DEPENDS "${CMAKE_BINARY_DIR}/generated.h")
target_sources(probe PRIVATE "${CMAKE_BINARY_DIR}/generated.h")
''', r"would also run .*touch .*generated.h", "generated.h"),
        }
        for case, (extra, error, generated) in cases.items():
            with self.subTest(case=case):
                root, build = self.configure_fixture("Unix Makefiles", extra_cmake=extra)
                output = build.parent / "probe.so"
                with self.assertRaisesRegex(BuildOracleError, error):
                    compile_module(root / "module.cpp", build / "compile_commands.json", output=output)
                self.assertFalse(output.exists())
                self.assertFalse((build / generated).exists())
                self.assertFalse((build / "probe_autogen").exists())

    def test_moc_must_not_fall_back_to_a_different_header_next_to_a_source(self) -> None:
        import subprocess
        import module_interface
        root, build = self.configure_fixture("Ninja", discovered_header=True)
        subprocess.run(["cmake", "--build", str(build), "--target", "host"], check=True,
                       capture_output=True, timeout=120)
        host = build / "host"
        module_interface.record_target(build, "host", host)
        header = root / "widget.h"
        header.write_text(header.read_text().replace('"earlier"', '"later"'))
        output = build.parent / "targeted.so"
        with self.assertRaisesRegex(BuildOracleError, r"moc read .*widget.h instead of the target host's"):
            compile_module(root / "module.cpp", build / "compile_commands.json", output=output, host=str(host))
        self.assertFalse(output.exists())
        self.assertFalse((build / "probe_autogen").exists())


class SubdirectoryContexts(unittest.TestCase):
    def test_the_next_compile_configures_a_changed_subdirectory_before_selecting_a_context(self) -> None:
        import subprocess
        import compile_snippet
        from compile_snippet import binary_reading, stale_inputs

        scratch = tempfile.TemporaryDirectory(prefix="qtra-subdirectory-contexts-")
        self.addCleanup(scratch.cleanup)
        root = git_repository(Path(scratch.name) / "src")
        build = Path(scratch.name) / "build"
        (root / "main.cpp").write_text("int main() {}\n")
        (root / "modules").mkdir()
        source = root / "modules/module.cpp"
        source.write_text('extern "C" int runtime_agent_snippet_init() { return VARIANT; }\n')
        (root / "CMakeLists.txt").write_text(r'''cmake_minimum_required(VERSION 3.21)
project(SubdirectoryContexts LANGUAGES CXX)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
add_executable(host main.cpp)
add_subdirectory(modules)
''')
        cmake = source.parent / "CMakeLists.txt"
        cmake.write_text(r'''function(variant target number)
    add_library(${target} MODULE EXCLUDE_FROM_ALL module.cpp)
    target_compile_definitions(${target} PRIVATE VARIANT=${number})
    file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/module-links/${target}.json" CONTENT
        "{\"target\": \"${target}\", \"sourceDir\": \"${CMAKE_CURRENT_SOURCE_DIR}\",
          \"output\": \"$<TARGET_FILE:${target}>\", \"hostBinary\": \"$<TARGET_FILE:host>\",
          \"sources\": [\"module.cpp\"], \"linkLibraries\": []}")
endfunction()
variant(primary 1)
''')
        subprocess.run(["cmake", "-S", str(root), "-B", str(build), "-G", "Ninja",
                        "-DCMAKE_BUILD_TYPE=Release", *compile_snippet.build_settings(ROOT).options],
                       check=True, capture_output=True, timeout=120)
        subprocess.run(["cmake", "--build", str(build), "--target", "host"], check=True,
                       capture_output=True, timeout=120)
        host = build / "host"
        before = binary_reading(host)
        db = build / "compile_commands.json"
        primary = "modules/CMakeFiles/primary.dir/module.cpp.o"
        secondary = "modules/CMakeFiles/secondary.dir/module.cpp.o"
        old_out = build / "before.so"
        self.assertEqual(select_entry(load_database(db), str(source)).output, primary)
        self.assertEqual(compile_module(source, db, output=old_out, interface=False)["target"], "primary")
        self.assertTrue(old_out.is_file())

        with cmake.open("a") as stream:
            stream.write("variant(secondary 2)\n")
        self.assertEqual(stale_inputs(db), [cmake])
        refused_out = build / "ambiguous.so"
        with self.assertRaisesRegex(BuildOracleError, r"older than .*modules/CMakeLists.txt"):
            compile_module(source, db, output=refused_out, interface=False, configure=False)
        self.assertEqual(select_entry(load_database(db), str(source)).output, primary)
        with self.assertRaisesRegex(BuildOracleError, "ambiguous compilation context") as refused:
            compile_module(source, db, output=refused_out, interface=False)
        for context in (primary, secondary):
            self.assertIn(context, str(refused.exception))
        self.assertFalse(refused_out.exists())
        self.assertEqual(stale_inputs(db), [])
        self.assertEqual(binary_reading(host), before)
        self.assertFalse((build / primary).exists())
        self.assertFalse((build / secondary).exists())

        for context, target, number in ((primary, "primary", 1), (secondary, "secondary", 2)):
            with self.subTest(context=context):
                compiled = compile_module(source, db, context=context, interface=False)
                self.assertEqual(compiled["target"], target)
                self.assertIn(f"-DVARIANT={number}", compiled["arguments"])
                self.assertEqual(Path(compiled["output"]).name, f"lib{target}.so")
                self.assertTrue(Path(compiled["output"]).is_file())


class PresetTree(unittest.TestCase):
    """preset_tree reads the place of a checkout's tree from its
    CMakePresets.json, and the oracle, agentctl and the tests all get the place
    from preset_tree. These tests do not start a host or configure a tree."""

    def checkout(self, presets: list[dict]) -> Path:
        scratch = tempfile.TemporaryDirectory(prefix="qtra-presets-")
        self.addCleanup(scratch.cleanup)
        root = Path(scratch.name).resolve()
        (root / "CMakePresets.json").write_text(json.dumps({"version": 6, "configurePresets": presets}))
        return root

    def test_macros_and_relative_places_are_expanded_as_cmake_expands_them(self) -> None:
        root = self.checkout([{"name": "release", "binaryDir": "${sourceDir}/out/${presetName}"},
                              {"name": "other", "binaryDir": "relative/tree"},
                              {"name": "dollar", "binaryDir": "${sourceParentDir}/${sourceDirName}-${dollar}"}])
        self.assertEqual(preset_tree(root), root / "out" / "release")
        self.assertEqual(preset_tree(root, "other"), root / "relative" / "tree")
        self.assertEqual(preset_tree(root, "dollar"), root.parent / f"{root.name}-$")

    def test_an_inherited_binary_dir_is_followed(self) -> None:
        root = self.checkout([{"name": "base", "hidden": True, "binaryDir": "${sourceDir}/from-base"},
                              {"name": "release", "inherits": ["base"]}])
        self.assertEqual(preset_tree(root), root / "from-base")

    def test_what_cannot_be_read_is_refused_with_the_file_and_the_purpose(self) -> None:
        root = self.checkout([{"name": "release", "binaryDir": "$env{HOME}/tree"},
                              {"name": "loop", "inherits": "loop"}])
        with self.assertRaisesRegex(BuildOracleError, r"uses \$env\{HOME\}"):
            preset_tree(root)
        with self.assertRaisesRegex(BuildOracleError, "does not set a binaryDir"):
            preset_tree(root, "loop")
        with self.assertRaisesRegex(BuildOracleError, "does not have a configure preset 'missing'"):
            preset_tree(root, "missing")
        (root / "CMakePresets.json").unlink()
        with self.assertRaises(BuildOracleError) as refused:
            preset_tree(root)
        self.assertIn(str(root / "CMakePresets.json"), str(refused.exception))
        self.assertIn("where the tools build modules", str(refused.exception))

    def test_agentctl_and_the_oracle_take_this_checkouts_tree_from_its_presets(self) -> None:
        import agentctl
        import compile_snippet
        self.assertEqual(agentctl.default_build_dir(), preset_tree(ROOT))
        source = ROOT / "tests" / "patch_tracer_module.cpp"
        self.assertEqual(compile_snippet.tree_for(source, None, BUILD), preset_tree(ROOT))


class BuildSettingsOfTheHost(unittest.TestCase):
    """build_settings reports each setting of a tree configured by the oracle
    (BUILD_SETTINGS) and where it was read, and configure_tree passes them to
    cmake."""

    def setUp(self) -> None:
        import os
        import subprocess
        import compile_snippet
        scratch = tempfile.TemporaryDirectory(prefix="qtra-build-settings-")
        self.addCleanup(scratch.cleanup)
        self.main = git_repository(Path(scratch.name) / "main")
        self.worktree = Path(scratch.name) / "worktree"
        subprocess.run(["git", "-C", str(self.main), "worktree", "add", "--detach", "--quiet", str(self.worktree)],
                       check=True)
        self.worktree = self.worktree.resolve()
        for setting in compile_snippet.BUILD_SETTINGS:
            saved = os.environ.pop(setting.environment, None)
            if saved is not None:
                self.addCleanup(os.environ.__setitem__, setting.environment, saved)

    def cache(self, *lines: str) -> Path:
        cache = preset_tree(self.main) / "CMakeCache.txt"
        cache.parent.mkdir(parents=True, exist_ok=True)
        cache.write_text("".join(line + "\n" for line in ("CMAKE_BUILD_TYPE:STRING=Release", *lines)))
        return cache

    def test_the_environment_comes_first(self) -> None:
        import os
        import compile_snippet
        self.cache("Qt6_DIR:PATH=/from/the/cache/lib/cmake/Qt6", "CMAKE_CXX_COMPILER:FILEPATH=/from/the/cache/g++")
        for variable, value in (("CMAKE_PREFIX_PATH", "/from/the/environment"), ("CXX", "/from/the/environment/g++")):
            os.environ[variable] = value
            self.addCleanup(os.environ.pop, variable, None)
        settings = compile_snippet.build_settings(self.worktree)
        self.assertEqual(settings.options, [])
        self.assertEqual(settings.report(), {
            "qt": {"from": "the environment", "variable": "CMAKE_PREFIX_PATH", "value": "/from/the/environment"},
            "compiler": {"from": "the environment", "variable": "CXX", "value": "/from/the/environment/g++"}})

    def test_the_main_worktrees_cache_gives_each_setting(self) -> None:
        import compile_snippet
        self.assertEqual(compile_snippet.main_worktree(self.worktree), self.main)
        cache = self.cache("Qt6_DIR:PATH=/qt/lib/cmake/Qt6")
        settings = compile_snippet.build_settings(self.worktree)
        self.assertEqual(settings.options, ["-DQt6_DIR=/qt/lib/cmake/Qt6"])
        self.assertEqual(settings.report()["qt"], {"from": str(cache), "variable": "Qt6_DIR", "value": "/qt/lib/cmake/Qt6"})
        # Without a recorded compiler, cmake chooses its default.
        self.assertEqual(settings.report()["compiler"],
                         {"from": "cmake's default", "variable": "CMAKE_CXX_COMPILER", "value": ""})
        # The first variable of a setting that the cache records counts.
        self.cache("Qt6_DIR:PATH=/qt/lib/cmake/Qt6", "CMAKE_PREFIX_PATH:UNINITIALIZED=/qt",
                   "CMAKE_CXX_COMPILER:FILEPATH=/usr/bin/g++-14")
        self.assertEqual(compile_snippet.build_settings(self.worktree).options,
                         ["-DCMAKE_PREFIX_PATH=/qt", "-DCMAKE_CXX_COMPILER=/usr/bin/g++-14"])

    def test_every_setting_reaches_the_options(self) -> None:
        import compile_snippet
        lines = [f"{setting.variables[0]}:STRING=/value/of/{setting.name}" for setting in compile_snippet.BUILD_SETTINGS]
        self.cache(*lines)
        options = compile_snippet.build_settings(self.worktree).options
        self.assertEqual(options, [f"-D{setting.variables[0]}=/value/of/{setting.name}"
                                   for setting in compile_snippet.BUILD_SETTINGS])

    def test_without_qt_the_tree_is_not_configured(self) -> None:
        import compile_snippet
        tree = preset_tree(self.worktree)
        with self.assertRaises(BuildOracleError) as refused:
            compile_snippet.configure_tree(tree, self.worktree)
        message = str(refused.exception)
        self.assertIn(str(preset_tree(self.main) / "CMakeCache.txt"), message)
        self.assertIn("does not exist", message)
        self.assertIn("Set CMAKE_PREFIX_PATH", message)
        self.assertIn("configure the main worktree's tree", message)
        self.assertFalse(tree.exists())
        # A cache that sets neither CMAKE_PREFIX_PATH nor Qt6_DIR is refused
        # the same way.
        self.cache()
        with self.assertRaisesRegex(BuildOracleError, "sets neither CMAKE_PREFIX_PATH nor Qt6_DIR"):
            compile_snippet.configure_tree(tree, self.worktree)
        self.assertFalse(tree.exists())

    def test_configure_tree_passes_the_settings_of_the_given_tree(self) -> None:
        import subprocess
        from unittest import mock
        import compile_snippet
        other = self.cache("CMAKE_CXX_COMPILER:FILEPATH=/opt/gcc/bin/g++", "Qt6_DIR:PATH=/qt/lib/cmake/Qt6")
        calls = []

        def configured(command, **_kwargs):
            calls.append(command)
            return subprocess.CompletedProcess(command, 0, "", "")

        with mock.patch.object(compile_snippet, "run_in_background", configured):
            result = compile_snippet.configure_tree(preset_tree(self.worktree), self.worktree,
                                                    compile_snippet.settings_of_tree(other))
        self.assertIn("-DCMAKE_CXX_COMPILER=/opt/gcc/bin/g++", calls[0])
        self.assertIn("-DQt6_DIR=/qt/lib/cmake/Qt6", calls[0])
        self.assertEqual(result["compiler"]["value"], "/opt/gcc/bin/g++")
        self.assertEqual(result["qt"]["value"], "/qt/lib/cmake/Qt6")


class EveryConfigureUsesTheBuildSettings(unittest.TestCase):
    """Every cmake configure run by the tools or the tests takes its options
    from build_settings, so a tree configured anywhere uses the host build's
    settings, including a setting added to BUILD_SETTINGS later."""

    def test_each_configure_call_reads_build_settings(self) -> None:
        import ast
        files = sorted(TOOLS_DIR.glob("*.py")) + sorted((ROOT / "tests").glob("*.py")) + \
            sorted((ROOT / "booth").rglob("*.py"))
        found = []
        for path in files:
            tree = ast.parse(path.read_text(), str(path))
            functions = [node for node in ast.walk(tree) if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef))]
            for call in ast.walk(tree):
                if not (isinstance(call, ast.Call) and call.args and isinstance(call.args[0], ast.List)):
                    continue
                words = call.args[0].elts
                if not (len(words) > 1 and all(isinstance(w, ast.Constant) for w in words[:2])
                        and words[0].value == "cmake" and words[1].value in ("-S", "--preset")):
                    continue
                inside = [f for f in functions if f.lineno <= call.lineno <= (f.end_lineno or f.lineno)]
                body = ast.get_source_segment(path.read_text(), min(inside, key=lambda f: f.end_lineno - f.lineno)) \
                    if inside else ""
                found.append(path)
                with self.subTest(path=str(path.relative_to(ROOT)), line=call.lineno):
                    self.assertTrue("build_settings(" in body or "settings.options" in body,
                                    "a cmake configure that does not take its options from build_settings")
        self.assertTrue(found, "the scan found no cmake configure at all; the pattern no longer matches the code")


class SourceCheckout(unittest.TestCase):
    """A source is built with the tree of its own checkout. The test uses a git
    worktree whose copy of a header differs from this checkout's copy.
    CMAKE_PREFIX_PATH is not set, so the oracle finds Qt in the main worktree's
    tree."""

    @classmethod
    def setUpClass(cls) -> None:
        import os
        import subprocess
        cls.scratch = tempfile.TemporaryDirectory(prefix="qtra-worktree-")
        cls.tree = Path(cls.scratch.name) / "tree"
        subprocess.run(["git", "-C", str(ROOT), "worktree", "add", "--detach", "--quiet", str(cls.tree), "HEAD"],
                       check=True)
        cls.mark = f"qtra-worktree-mark-{os.getpid()}"
        header = cls.tree / "src" / "agent" / "elf_object.h"
        header.write_text(header.read_text() + f'\n__attribute__((used)) static const char worktreeMark[] = "{cls.mark}";\n')
        cls.header_text = header.read_text()
        cls.prefix = os.environ.pop("CMAKE_PREFIX_PATH", None)

    @classmethod
    def tearDownClass(cls) -> None:
        import os
        import subprocess
        if cls.prefix is not None:
            os.environ["CMAKE_PREFIX_PATH"] = cls.prefix
        subprocess.run(["git", "-C", str(ROOT), "worktree", "remove", "--force", str(cls.tree)], check=False)
        cls.scratch.cleanup()

    def test_a_worktree_source_is_built_with_its_own_checkouts_tree(self) -> None:
        import subprocess
        import compile_snippet
        import module_interface
        source = self.tree / "tests" / "patch_tracer_module.cpp"
        own = compile_snippet.tree_for(source, None, BUILD)
        self.assertEqual(own, preset_tree(self.tree))
        self.assertFalse((own / "compile_commands.json").exists())
        output = Path(self.scratch.name) / "tracer.so"
        built = compile_module(source, own / "compile_commands.json", output=output)
        self.assertEqual(built["configured"]["preset"], "release", built["configured"])
        # Qt comes from the main worktree's tree, and git identifies the main
        # worktree.
        main_cache = preset_tree(compile_snippet.main_worktree(self.tree)) / "CMakeCache.txt"
        qt = built["configured"]["qt"]
        self.assertEqual(qt["from"], str(main_cache), qt)
        self.assertIn(f"{qt['variable']}:", main_cache.read_text(errors="replace"))
        self.assertIn(f"={qt['value']}\n", main_cache.read_text(errors="replace"))
        self.assertIn(self.mark.encode(), output.read_bytes(), "the worktree's header is in the module")
        record = module_interface.read(output)
        self.assertEqual(record["headers"]["source:src/agent/elf_object.h"]["digest"],
                         module_interface.declarations_digest(self.header_text))
        head = subprocess.run(["git", "-C", str(self.tree), "rev-parse", "HEAD"], capture_output=True, text=True,
                              check=True).stdout.strip()
        self.assertEqual((built["revision"]["atStart"], built["revision"]["checkout"]), (head, str(self.tree.resolve())))
        self.assertTrue(all(unit["contextFile"].startswith(str(self.tree.resolve())) for unit in built["units"]),
                        built["units"])

        # The same source with this checkout's tree is refused, and the error
        # gives both checkouts.
        with self.assertRaisesRegex(BuildOracleError, "belongs to the checkout .*configured for the checkout"):
            compile_module(source, BUILD / "compile_commands.json", output=output)
        try:
            compile_module(source, BUILD / "compile_commands.json", output=output)
        except BuildOracleError as refused:
            self.assertIn(str(self.tree.resolve()), str(refused))
            self.assertIn(str(compile_snippet.configured_for(BUILD)), str(refused))

    def test_a_source_outside_any_checkout_needs_a_context(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / "loose.cpp"
            source.write_text("int loose() { return 1; }\n")
            with self.assertRaisesRegex(BuildOracleError, "not in a git checkout.*give --context"):
                compile_module(source, BUILD / "compile_commands.json", output=Path(tmp) / "m.so")


if __name__ == "__main__":
    unittest.main()
