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
    find_host_binary,
    link_arguments,
    load_database,
    load_link_record,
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
            # The context's own optimisation level, as the build compiled it.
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
            # CMake targets resolve from the host; files and plain names are linked.
            self.assertEqual(link_arguments(record), ["-lpulse-simple", "/usr/lib/libextra.so", "-pthread"])
            (root / "host").write_bytes(b"")
            self.assertEqual(find_host_binary(None, record), root / "host")
            self.assertEqual(find_host_binary(root / "host", None), root / "host")
            self.assertIsNone(find_host_binary(None, None))

    def test_a_module_targets_source_builds_to_its_output_with_its_libraries_after_the_source(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            database = self.make_database(root)
            self.write_link_record(root, hostBinary="")
            built = compile_module(root / "src" / "widget.cpp", database, stamp=False, dry_run=True)
            self.assertEqual(built["output"], str((root / "app_module.so").resolve()))
            arguments = built["arguments"]
            source = arguments.index(str((root / "src" / "widget.cpp").resolve()))
            self.assertLess(source, arguments.index("-lpulse-simple"))
            # Written beside the output and renamed onto it.
            self.assertEqual(arguments[-1], str((root / "app_module.so.new").resolve()))
            # A source no module target builds needs an output.
            (root / "snippet.cpp").write_text("int y() { return 3; }\n", encoding="utf-8")
            with self.assertRaisesRegex(BuildOracleError, "name --output"):
                compile_module(root / "snippet.cpp", database, context="src/widget.cpp", dry_run=True)

    def test_a_module_of_several_units_compiles_each_and_links_them(self) -> None:
        """Every translation unit of the context's module target is compiled
        with its own flags to an object of its own, and the objects are
        linked; the source built takes the context's place."""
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
            built = compile_module(root / "src" / "widget.cpp", database, stamp=False, dry_run=True)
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

    def test_agentctl_compile_stamps_with_the_host_binary_it_names(self) -> None:
        # The command line gives --host-binary as text; the oracle reads it as
        # the file whose build id stamps the module, over the link record's.
        import agentctl
        from contextlib import redirect_stdout
        from io import StringIO
        from read_build_id import read_build_id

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
            self.assertEqual(built["buildId"], read_build_id(host))
            self.assertIn(f'-DRUNTIME_AGENT_TARGET_BUILD_ID="{read_build_id(host)}"', built["arguments"])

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
            with self.assertRaisesRegex(BuildOracleError, "no link record names a host binary"):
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
            # Any other context, such as a host translation unit a patch is
            # built against, keeps its exports.
            self.assertNotIn(link, derive_shared_object_command(entry, snippet, output))
            # The last visibility option counts.
            self.assertNotIn(link, derive_shared_object_command(module, snippet, output, extra=["-fvisibility=default"]))


if __name__ == "__main__":
    unittest.main()
