"""The module check: a host lets a module in when the module's record of the
host interface used for its compilation agrees with the host's own record.

The records are written by tools/module_interface.py and read by
src/agent/module_interface.cpp. These cases run a private host built by the
tests:

  - a CMake module and a build-oracle module are admitted by their interface;
  - a module compiled against a changed copy of a host header is refused from
    its file, before dlopen, so its static constructor does not run;
  - a module compiled against a copy changed only in comments is admitted;
  - a module without a record is refused unless the load accepts it unchecked;
  - a module's record does not depend on the linked host, so a module built
    after the host was relinked without a header change is admitted.

In a worktree whose host headers differ from those used to build the private
host (LaterTree):

  - a module built there the ordinary way is refused, and the refusal gives
    the header and the two ways to get the module admitted; built against the
    host's interface by the build oracle (agentctl.py compile --host), it is
    admitted and runs;
  - a module whose own source needs the newer header fails to compile against
    the host's interface;
  - a header reached by the module through a relative path, outside its
    search directories, is compared with the host's copy;
  - the operator's list of accepted headers lets a module in only when every
    difference is on the list, module.list reports the accepted headers, and a
    layout difference is refused even when its header is on the list;
  - admits() in tools/module_interface.py gives the host's answer in each case.
"""

from __future__ import annotations

import json
import os
import shlex
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_patch_any_function as fixture  # noqa: E402
from test_patch_any_function import BUILD, ROOT, Host  # noqa: E402

sys.path.insert(0, str(ROOT / "tools"))
import module_interface  # noqa: E402
import file_lock  # noqa: E402
from agentctl import ProtocolError  # noqa: E402
from compile_snippet import build_tree_lock  # noqa: E402
from private_display import host_for_tests  # noqa: E402

CONTEXT = "agent_snippet_inspect.dir/snippets/inspect_cube.cpp.o"
PROBE = r"""
#include "agent/agent_abi.h"
#include "cube_widget.h"

#include <cstdio>

namespace {

__attribute__((constructor)) void markConstructed()
{
    if (FILE* file = std::fopen(MARKER, "a")) {
        std::fputs("constructed\n", file);
        std::fclose(file);
    }
}

void run(const RuntimeAgentHost* host)
{
    host->complete_json(host->invocation_context, "{}");
}

const RuntimeAgentSnippet descriptor{RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet),
                                     "interface probe", &run, nullptr};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init()
{
    return &descriptor;
}
"""


# A module that joins a shared class. The class's header includes one header
# read by the host and one header not read by the host.
IDENTITY_PROBE_HEADER = r"""#pragma once
#include "agent/shared_object.h"
#include "cube_widget.h"
#include "demo/text_fit.h"
class IdentityProbe final : public QObject {
    QTRA_SHARED_OBJECT("identityProbe");
public:
    explicit IdentityProbe(QObject* host) : QObject(host) {}
    static IdentityProbe* acquire(QObject* host, QObject* keeper)
    {
        return qtra::join<IdentityProbe>(host, keeper, [host](const QList<QObject*>&) { return new IdentityProbe(host); });
    }
};
"""
IDENTITY_PROBE = r"""#include "agent/agent_abi.h"
#include "identity_probe.h"
namespace {
void run(const RuntimeAgentHost* host)
{
    QObject keeper;
    IdentityProbe::acquire(QCoreApplication::instance(), &keeper);
    host->complete_json(host->invocation_context, "{}");
}
const RuntimeAgentSnippet descriptor{RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), "identity probe", &run, nullptr};
} // namespace
extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init() { return &descriptor; }
"""


def setUpModule() -> None:
    fixture.setUpModule()


def tearDownModule() -> None:
    fixture.tearDownModule()


def record(headers: dict, layout: str = "L") -> dict:
    return {"headers": headers, "layout": layout, "digest": module_interface.DIGEST_METHOD,
            "toolchain": {"compiler": "GCC", "version": "test", "cxxAbi": "1018", "layoutFlags": []}}


class RetainedRuntime(unittest.TestCase):
    def test_only_changes_to_the_drawing_object_keep_the_runtime_identity(self):
        with tempfile.TemporaryDirectory() as tmp:
            directory = Path(tmp)
            state, drawing = directory / "state.c", directory / "drawing.c"
            shared = directory / "drawing.so"

            def build(state_value, draw_value, flags=()):
                state.write_text('__attribute__((section(".qtra_retained"))) char identity[65];\n'
                                 f'int state(void) {{ return {state_value}; }}\n')
                drawing.write_text('__attribute__((used, section(".qtra_drawing"))) static const char marker=1;\n'
                                   f'int draw(void) {{ return {draw_value}; }}\n')
                units = []
                for unit in (state, drawing):
                    args = ["cc", "-fPIC", *flags, "-c", str(unit), "-o", str(unit.with_suffix(".o"))]
                    subprocess.run(args, check=True)
                    units.append((args, directory, unit))
                subprocess.run(["cc", *flags, "-shared", str(state.with_suffix(".o")), str(drawing.with_suffix(".o")),
                                "-o", str(shared)], check=True)
                return module_interface.retained_runtime(bytearray(shared.read_bytes()), units, [])

            original = build(1, 1)
            self.assertTrue(original)
            self.assertEqual(build(1, 2), original)
            self.assertNotEqual(build(2, 1), original)
            self.assertEqual(build(1, 1, ["-flto"]), "")


class Comparison(unittest.TestCase):
    """These tests run admits() on records made by hand, and the tests below
    check the host's answers to the same rule against admits() on a private
    host."""

    HOST = record({"source:src/w.h": {"digest": "a", "as": ["include:w.h"]},
                   "source:include/agent/agent_abi.h": {"digest": "x", "as": ["include:agent/agent_abi.h"],
                                                        "compared": False},
                   "/usr/include/q.h": {"digest": "q"}})

    def test_the_same_file_is_compared_by_its_place_or_a_common_spelling(self) -> None:
        by_place = record({"source:src/w.h": {"digest": "b"}})
        by_spelling = record({"/tmp/copy/w.h": {"digest": "b", "as": ["include:w.h"]}})
        for module in (by_place, by_spelling):
            verdict = module_interface.admits(module, self.HOST)
            self.assertFalse(verdict["admitted"], verdict)
            self.assertTrue(verdict["differing"][0].startswith("source:src/w.h"), verdict)

    def test_headers_only_one_side_read_and_agent_abi_decide_nothing(self) -> None:
        module = record({"source:src/w.h": {"digest": "a"}, "source:snippets/own.h": {"digest": "z"},
                         "source:include/agent/agent_abi.h": {"digest": "y", "compared": False}})
        verdict = module_interface.admits(module, self.HOST)
        self.assertEqual((verdict["admitted"], verdict["by"], verdict["compared"]), (True, "interface", 1))

    def test_accepted_headers_and_layout(self) -> None:
        module = record({"source:src/w.h": {"digest": "b"}, "/usr/include/q.h": {"digest": "r"}})
        partly = module_interface.admits(module, self.HOST, ["source:src/w.h"])
        self.assertFalse(partly["admitted"])
        self.assertEqual(partly["differing"], ["/usr/include/q.h"])
        both = module_interface.admits(module, self.HOST, ["source:src/w.h", "/usr/include/q.h"])
        self.assertEqual((both["admitted"], both["by"]), (True, "accepted"))
        self.assertEqual(sorted(both["accepted"]), ["/usr/include/q.h", "source:src/w.h"])
        other_layout = record(module["headers"])
        other_layout["toolchain"]["layoutFlags"] = ["-fshort-enums"]
        verdict = module_interface.admits(other_layout, self.HOST, ["source:src/w.h", "/usr/include/q.h"])
        self.assertFalse(verdict["admitted"])
        self.assertIn("layout", verdict["reason"])


class Toolchain(unittest.TestCase):
    def setUp(self) -> None:
        scratch = tempfile.TemporaryDirectory(prefix="qtra-toolchain-")
        self.addCleanup(scratch.cleanup)
        self.tree = Path(scratch.name)
        self.source = self.tree / "unit.cpp"
        self.source.write_text('#include "part.h"\nint n;\n')
        (self.tree / "part.h").write_text("struct Part { int n; };\n")
        self.driver = shutil.which("g++")
        if self.driver is None:
            self.skipTest("these tests exercise GCC's ABI options")

    def unit(self, driver, *flags):
        return [str(driver), "-std=gnu++20", *flags, "-c", str(self.source)], self.tree, self.source

    def recorded(self, driver, *flags):
        return module_interface.record_for([self.unit(driver, *flags)], [("source", self.tree)])

    def test_an_alias_of_the_same_compiler_agrees(self) -> None:
        alias = self.tree / "other-driver-name"
        alias.symlink_to(self.driver)
        first = self.recorded(self.driver)
        other = self.recorded(alias)
        self.assertEqual(first["toolchain"], other["toolchain"])
        self.assertNotEqual(first["layout"], other["layout"])
        self.assertTrue(module_interface.admits(other, first)["admitted"])
        together = module_interface.record_for([self.unit(self.driver), self.unit(alias)], [("source", self.tree)])
        self.assertEqual(together["toolchain"], first["toolchain"])
        self.assertEqual(set(together["layout"].split("+")), {first["layout"], other["layout"]})

    def test_switching_the_compiler_behind_one_path_is_detected(self) -> None:
        primary = self.recorded(self.driver)
        other = next((driver for v in range(10, 20) if (driver := shutil.which(f"g++-{v}"))
                      and self.recorded(driver)["toolchain"]["version"] != primary["toolchain"]["version"]), None)
        if other is None:
            self.skipTest("a second GCC release is required")
        alias = self.tree / "same-driver-name"
        alias.symlink_to(self.driver)
        first = self.recorded(alias, "-fabi-version=2")
        alias.unlink()
        alias.symlink_to(other)
        second = self.recorded(alias, "-fabi-version=2")
        self.assertEqual(first["toolchain"]["cxxAbi"], second["toolchain"]["cxxAbi"])
        self.assertNotEqual(first["toolchain"]["version"], second["toolchain"]["version"])
        self.assertEqual(first["layout"], second["layout"])
        self.assertFalse(module_interface.admits(second, first)["admitted"])
        with self.assertRaisesRegex(RuntimeError, "one binary disagree on the compiler"):
            module_interface.record_for([self.unit(self.driver), self.unit(alias)], [("source", self.tree)])

    def test_the_effective_abi_wins_over_the_option_spelling_and_order(self) -> None:
        baseline = self.recorded(self.driver)
        repeated = self.recorded(self.driver, "-fabi-version=2", "-fabi-version=0")
        self.assertEqual(repeated["toolchain"], baseline["toolchain"])
        self.assertTrue(module_interface.admits(repeated, baseline)["admitted"])
        old_abi = self.recorded(self.driver, "-fabi-version=0", "-fabi-version=2",
                                "-D", "__GXX_ABI_VERSION=9999")
        self.assertEqual(old_abi["toolchain"]["cxxAbi"], "1002")
        self.assertFalse(module_interface.admits(old_abi, baseline)["admitted"])
        with self.assertRaisesRegex(RuntimeError, "one binary disagree on the compiler"):
            module_interface.record_for([self.unit(self.driver), self.unit(self.driver, "-fabi-version=2")],
                                        [("source", self.tree)])

    def test_layout_options_report_the_effective_choices(self) -> None:
        previous = self.recorded(self.driver, "-fpack-struct=1", "-fpack-struct=2",
                                 "-fshort-enums", "-fno-short-enums",
                                 "-D_GLIBCXX_USE_CXX11_ABI=0", "-D_GLIBCXX_USE_CXX11_ABI=1")
        effective = self.recorded(self.driver, "-fpack-struct=2", "-fno-short-enums",
                                  "-D_GLIBCXX_USE_CXX11_ABI=1")
        self.assertEqual(previous["toolchain"], effective["toolchain"])
        self.assertNotEqual(previous["layout"], effective["layout"])

    def test_legacy_readers_keep_their_original_check(self) -> None:
        full = self.recorded(self.driver)
        old = {k: v for k, v in full.items() if k != "toolchain"}
        answer = module_interface.admits(full, old)
        self.assertTrue(answer["admitted"])
        self.assertFalse(answer["toolchainCompared"])
        self.assertIn("native reader does not compare", answer["toolchainNote"])
        different = self.recorded(self.driver, "-fshort-enums")
        answer = module_interface.admits(different, old, full["headers"])
        self.assertFalse(answer["admitted"])
        self.assertIn("legacy layout digests differ", answer["reason"])

        answer = module_interface.admits(old, full, full["headers"])
        self.assertFalse(answer["admitted"])
        self.assertIn("module interface record lacks the compiler version", answer["reason"])


class SameCode(unittest.TestCase):
    """These tests run same_code on copies of one built module whose records
    differ in one field each (embedded by hand). A field that records where and
    how the module was built (PROVENANCE) does not make the code differ, and a
    header's digest does. Two builds of one unit by the build oracle that
    differ only in --respect-access-control have equal mapped sections and
    symbol tables, and their records differ only in oracleOptions."""

    def setUp(self) -> None:
        scratch = tempfile.TemporaryDirectory(prefix="qtra-same-code-")
        self.addCleanup(scratch.cleanup)
        self.folder = Path(scratch.name)
        self.built = self.folder / "built.so"
        shutil.copy2(BUILD / "agent_snippet_des.so", self.built)
        self.record = module_interface.read(self.built)
        self.assertIsNotNone(self.record, "the module was built without its interface record")

    def copy_with(self, **fields) -> Path:
        other = self.folder / f"other-{len(list(self.folder.iterdir()))}.so"
        shutil.copy2(self.built, other)
        module_interface.embed(other, {**self.record, **fields})
        return other

    def test_how_and_where_a_module_was_built_is_not_its_code(self) -> None:
        for field, value in (("oracleOptions", {"extra": [], "optimization": None, "respectAccessControl": True}),
                             ("context", "source:snippets/inspect_cube.cpp"), ("buildDir", "/elsewhere/build"),
                             ("revision", {"commit": "0" * 40, "differsFromCommit": []})):
            with self.subTest(field=field):
                compared = module_interface.same_code(self.built, self.copy_with(**{field: value}))
                self.assertTrue(compared["same"], compared)
                self.assertEqual(compared["differs"], [field], compared)

    def test_a_field_an_older_record_lacks_does_not_decide_and_a_differing_one_does(self) -> None:
        # A module recorded before the toolchain field existed is compared with
        # a build of the same code recorded after it.
        self.assertIn("toolchain", self.record)
        older = self.folder / "older.so"
        shutil.copy2(self.built, older)
        module_interface.embed(older, {k: v for k, v in self.record.items() if k != "toolchain"})
        compared = module_interface.same_code(older, self.built)
        self.assertTrue(compared["same"], compared)
        self.assertEqual(compared["differs"], ["record:toolchain only in the built file"])
        # When both records hold the field and its values differ, the field
        # decides.
        changed = self.copy_with(toolchain={**self.record["toolchain"], "version": "0.0.0"})
        compared = module_interface.same_code(self.built, changed)
        self.assertFalse(compared["same"], compared)
        self.assertEqual(compared["deciding"], ["record:toolchain"])

    def test_a_field_written_only_where_it_applies_decides_when_one_record_has_it(self) -> None:
        compared = module_interface.same_code(self.built, self.copy_with(retainedRuntime="a" * 64))
        self.assertFalse(compared["same"], compared)
        self.assertEqual(compared["deciding"], ["record:retainedRuntime"])

    def test_the_fields_written_for_every_module_are_in_a_fresh_record(self) -> None:
        # same_code lets an older record lack the fields in
        # WRITTEN_FOR_EVERY_MODULE, and the record step must write each of
        # those fields for every module.
        for field in module_interface.WRITTEN_FOR_EVERY_MODULE:
            self.assertIn(field, self.record)

    def test_a_record_only_one_file_has_decides(self) -> None:
        bare = self.folder / "bare.so"
        subprocess.run(["objcopy", "--remove-section", module_interface.SECTION, str(self.built), str(bare)],
                       check=True)
        compared = module_interface.same_code(bare, self.built)
        self.assertFalse(compared["same"], compared)
        self.assertEqual(compared["deciding"], ["interface record only in the built file"])

    def test_a_header_that_changed_is_code(self) -> None:
        headers = {name: dict(entry) for name, entry in self.record["headers"].items()}
        name = next(iter(headers))
        headers[name]["digest"] = "changed"
        compared = module_interface.same_code(self.built, self.copy_with(headers=headers))
        self.assertFalse(compared["same"], compared)
        self.assertEqual(compared["deciding"], ["record:headers"])


class KeepDeclaration(unittest.TestCase):
    """A module declares the parts of its state that must survive a change
    (QTRA_KEEP). The record step reads the JSON texts in the module's
    .qtra_keep section, one for each translation unit that declares them,
    merges them, and fails the build for a text that does not follow the format
    checked by module_interface.keep_declaration."""

    def declared(self, *texts: bytes) -> dict | None:
        with tempfile.TemporaryDirectory(prefix="qtra-keep-") as folder:
            module = Path(folder) / "module.so"
            shutil.copy2(BUILD / "agent_snippet_bind_probe.so", module)
            if texts:
                section = Path(folder) / "keep"
                section.write_bytes(b"".join(text + b"\0" for text in texts))
                subprocess.run(["objcopy", "--add-section", f"{module_interface.KEEP_SECTION}={section}",
                                str(module)], check=True)
            return module_interface.declared_keep(module.read_bytes())

    def test_a_module_without_the_section_declares_nothing(self) -> None:
        self.assertIsNone(self.declared())

    def test_the_declarations_of_two_units_are_merged(self) -> None:
        found = self.declared(b'{"objects": ["port"]}',
                              b'{"requests": [{"request": {"status": true}, "fields": {"a.b": "rising"}}]}')
        self.assertEqual(found, {"objects": ["port"],
                                 "requests": [{"request": {"status": True}, "fields": {"a.b": "rising"}}]})

    def test_a_declaration_that_does_not_follow_the_form_fails_the_record(self) -> None:
        for text in (b"{not json", b'{"requests": [{"request": {}, "fields": {"a": "kept"}}]}'):
            with self.subTest(text=text), self.assertRaises(RuntimeError):
                self.declared(text)
        with self.assertRaises(RuntimeError):
            self.declared(b'{"requests": [{"request": {}, "fields": {"a": "equal"}}]}',
                          b'{"requests": [{"request": {"status": true}, "fields": {"a": "equal"}}]}')

    def test_the_built_party_modules_record_what_they_declare(self) -> None:
        stage = module_interface.read(BUILD / "agent_snippet_party_stage.so") or {}
        self.assertIn({"handover": True}, [spec["request"] for spec in stage.get("keep", {}).get("requests", [])])
        endpoint = module_interface.read(BUILD / "agent_snippet_des.so") or {}
        self.assertIn("qtraDes/qtraDesEngine", endpoint.get("keep", {}).get("objects", []))


class BuiltFrom(unittest.TestCase):
    """A record states the sources of its binary: each translation unit's blob,
    the checkout's HEAD, and the files that differed from HEAD. These tests
    compile a scratch repository by hand."""

    def setUp(self) -> None:
        scratch = tempfile.TemporaryDirectory(prefix="qtra-built-from-")
        self.addCleanup(scratch.cleanup)
        self.tree = Path(scratch.name)
        (self.tree / "include").mkdir()
        (self.tree / "include" / "shape.h").write_text("struct Shape { int side; };\n")
        (self.tree / "unit.cpp").write_text('#include "shape.h"\nint area(Shape s) { return s.side * s.side; }\n')
        (self.tree / "other.cpp").write_text('#include "shape.h"\nint side(Shape s) { return s.side; }\n')
        git = ["git", "-C", str(self.tree), "-c", "user.name=t", "-c", "user.email=t@t"]
        subprocess.run(git[:3] + ["init", "-q"], check=True)
        subprocess.run(git + ["add", "."], check=True)
        subprocess.run(git + ["commit", "-q", "-m", "scratch"], check=True)
        self.head = subprocess.run(git[:3] + ["rev-parse", "HEAD"], capture_output=True, text=True,
                                   check=True).stdout.strip()

    def record(self) -> dict:
        arguments = ["c++", "-I", str(self.tree / "include"), "-c"]
        compilations = [(arguments + [str(self.tree / name)], self.tree, self.tree / name)
                        for name in ("unit.cpp", "other.cpp")]
        return module_interface.record_for(compilations, [("source", self.tree)])

    def blob_at_head(self, path: str) -> str:
        return subprocess.run(["git", "-C", str(self.tree), "rev-parse", f"HEAD:{path}"],
                              capture_output=True, text=True, check=True).stdout.strip()

    def test_a_binary_built_from_a_commit_as_committed(self) -> None:
        recorded = self.record()
        self.assertEqual(recorded["revision"], {"commit": self.head, "differsFromCommit": []})
        self.assertEqual(recorded["sourceBlobs"], {"source:unit.cpp": self.blob_at_head("unit.cpp"),
                                                   "source:other.cpp": self.blob_at_head("other.cpp")})

    def test_a_changed_unit_and_header_are_named_and_the_text_is_kept_by_blob(self) -> None:
        changed = 'int area(Shape s) { return s.side * s.side + 0; }\n'
        (self.tree / "unit.cpp").write_text('#include "shape.h"\n' + changed)
        (self.tree / "include" / "shape.h").write_text("struct Shape { int side; int unused; };\n")
        recorded = self.record()
        self.assertEqual(recorded["revision"]["commit"], self.head)
        self.assertEqual(recorded["revision"]["differsFromCommit"],
                         ["source:include/shape.h", "source:unit.cpp"])
        # The blob was written into the object database, so the source text of
        # the binary can be read back after the file changes again.
        (self.tree / "unit.cpp").write_text("int gone;\n")
        kept = subprocess.run(["git", "-C", str(self.tree), "cat-file", "blob",
                               recorded["sourceBlobs"]["source:unit.cpp"]],
                              capture_output=True, text=True, check=True).stdout
        self.assertIn(changed, kept)

    def test_outside_a_checkout_there_is_no_revision(self) -> None:
        shutil.rmtree(self.tree / ".git")
        recorded = self.record()
        self.assertNotIn("revision", recorded)
        self.assertNotIn("sourceBlobs", recorded)


def qt_compile_arguments() -> list[str]:
    """Return the compiler and the options of a core unit of the build, without
    its source and output, so a scratch unit compiles against Qt and the core's
    headers as the build's units do."""
    entries = json.loads((BUILD / "compile_commands.json").read_text())
    entry = next(e for e in entries if e["file"].endswith("src/agent/runtime_agent.cpp"))
    tokens = entry["arguments"] if "arguments" in entry else shlex.split(entry["command"])
    kept: list[str] = []
    skip = False
    for token in tokens:
        if skip:
            skip = False
            continue
        if token in ("-o", "-c", "-MF", "-MT", "-MQ"):
            skip = True
            continue
        if token in ("-MD", "-MMD") or token.endswith("runtime_agent.cpp"):
            continue
        kept.append(token)
    return kept


SHARED_HEADER = """#pragma once
#include "agent/shared_object.h"
#include <shape_part.h>
class Shape final : public QObject {
    QTRA_SHARED_OBJECT("scratchShape");
public:
    explicit Shape(QObject* host) : QObject(host) {}
    static Shape* acquire(QObject* host, QObject* keeper)
    {
        return qtra::join<Shape>(host, keeper, [host](const QList<QObject*>&) { return new Shape(host); });
    }
    Part part;
};
"""
JOINING_UNIT = """#include "shape.h"
extern "C" void* scratch_join(QObject* host, QObject* keeper) { return Shape::acquire(host, keeper); }
"""
READING_UNIT = """#include "shape.h"
extern "C" int scratch_side() { return sizeof(Shape); }
"""


class SharedIdentities(unittest.TestCase):
    """The record step writes the identity of a shared class
    (include/agent/shared_object.h) into the module's join record and under
    "shares" in its interface record. The identity comes from the class's
    header and the project headers included by that header. These tests compile
    a scratch tree with the build's options."""

    def setUp(self) -> None:
        scratch = tempfile.TemporaryDirectory(prefix="qtra-shared-identity-")
        self.addCleanup(scratch.cleanup)
        self.tree = Path(scratch.name)
        (self.tree / "include").mkdir()
        (self.tree / "include" / "shape.h").write_text(SHARED_HEADER)
        (self.tree / "include" / "shape_part.h").write_text("#pragma once\nstruct Part { int side = 0; };\n")
        (self.tree / "join.cpp").write_text(JOINING_UNIT)
        (self.tree / "read.cpp").write_text(READING_UNIT)
        self.arguments = qt_compile_arguments() + ["-I", str(self.tree / "include")]

    def build(self, unit: str = "join.cpp", extra: tuple[str, ...] = ()) -> tuple[Path, dict]:
        source = self.tree / unit
        binary = self.tree / f"{Path(unit).stem}-{time.time_ns()}.so"
        command = [*self.arguments, *extra, "-fPIC", "-c", str(source)]
        subprocess.run([*self.arguments, *extra, "-fPIC", "-shared", str(source), "-o", str(binary)],
                       cwd=self.tree, check=True)
        written = module_interface.write_record(binary, [(command, self.tree, source)], [("source", self.tree)])
        return binary, written

    def test_the_identity_is_written_into_the_module_and_listed_in_its_record(self) -> None:
        binary, written = self.build()
        [share] = written["shares"]
        self.assertEqual((share["object"], share["header"]), ("scratchShape", "source:include/shape.h"))
        self.assertRegex(share["identity"], r"^[0-9a-f]{16}$")
        [join] = module_interface.join_records(binary.read_bytes())
        self.assertEqual(join["object"], "scratchShape")
        self.assertEqual(join["identity"], share["identity"].encode())
        self.assertEqual(module_interface.read(binary)["shares"], written["shares"])

    def test_a_module_that_only_reads_the_header_joins_nothing(self) -> None:
        binary, written = self.build("read.cpp")
        self.assertEqual(written["shares"], [])
        self.assertEqual(module_interface.join_records(binary.read_bytes()), [])

    def test_the_identity_follows_the_header_and_the_headers_it_includes(self) -> None:
        first = self.build()[1]["shares"][0]["identity"]
        header = self.tree / "include" / "shape.h"
        header.write_text(header.read_text().replace("Part part;", "Part part; // the part\n"))
        self.assertEqual(self.build()[1]["shares"][0]["identity"], first)
        part = self.tree / "include" / "shape_part.h"
        part.write_text(part.read_text().replace("int side = 0;", "int side = 0; int depth = 0;"))
        second = self.build()[1]["shares"][0]["identity"]
        self.assertNotEqual(second, first)
        header.write_text(header.read_text().replace("Part part;", "Part part; int extra = 0;"))
        self.assertNotEqual(self.build()[1]["shares"][0]["identity"], second)

    def test_the_identity_follows_the_declarations_the_compilation_saw(self) -> None:
        # The class gains a field only under -DWIDE, so the same header text
        # gives two layouts.
        header = self.tree / "include" / "shape.h"
        header.write_text(header.read_text().replace(
            "Part part;", "Part part;\n#ifdef WIDE\n    double wide[2] = {};\n#endif"))
        narrow = self.build()[1]["shares"][0]["identity"]
        wide = self.build(extra=("-DWIDE",))[1]["shares"][0]["identity"]
        self.assertNotEqual(wide, narrow)
        # A define that is not read by the class's headers, such as the defines
        # added by a build for each target, leaves the identity equal.
        self.assertEqual(self.build(extra=("-Dscratch_target_EXPORTS", "-DQT_NETWORK_LIB"))[1]["shares"][0]["identity"],
                         narrow)
        # A define made by the unit before it includes the header counts like a
        # define on the command line.
        (self.tree / "join_wide.cpp").write_text("#define WIDE\n" + JOINING_UNIT)
        self.assertEqual(self.build("join_wide.cpp")[1]["shares"][0]["identity"], wide)

    def test_a_checkout_in_another_folder_gives_the_same_identity(self) -> None:
        # The class states its header's path through __FILE__, and that path
        # differs between the two folders.
        first = self.build()[1]["shares"][0]["identity"]
        other = Path(tempfile.mkdtemp(prefix="qtra-shared-identity-other-"))
        self.addCleanup(shutil.rmtree, other)
        shutil.copytree(self.tree / "include", other / "include")
        shutil.copy2(self.tree / "join.cpp", other / "join.cpp")
        source = other / "join.cpp"
        binary = other / "join.so"
        arguments = [*qt_compile_arguments(), "-I", str(other / "include")]
        subprocess.run([*arguments, "-fPIC", "-shared", str(source), "-o", str(binary)], cwd=other, check=True)
        written = module_interface.write_record(binary, [([*arguments, "-fPIC", "-c", str(source)], other, source)],
                                                [("source", other)])
        self.assertEqual(written["shares"][0]["identity"], first)

    def test_a_variant_define_gives_a_second_identity_and_a_layout_option_a_third(self) -> None:
        normal = self.build()[1]["shares"][0]["identity"]
        variant = self.build(extra=(f"-D{module_interface.IDENTITY_VARIANT}=shift",))[1]["shares"][0]["identity"]
        # Another standard is among the options that decide type layout.
        standard = self.build(extra=("-std=gnu++23",))[1]["shares"][0]["identity"]
        self.assertEqual(len({normal, variant, standard}), 3)

    def test_a_header_from_a_hosts_overlay_gives_the_identity_of_the_source_trees_copy(self) -> None:
        # In a build against a host, the headers read by the host come from an
        # overlay inside the build tree, under the same paths as in the source
        # tree. Here the included header is in the overlay and the defining one
        # is not, so ordering the headers by path would give another order than
        # a plain build gives.
        plain = self.build()[1]["shares"][0]["identity"]
        build = self.tree / "build"
        overlay = build / "host-interface" / "0123456789abcdef"
        (overlay / "include").mkdir(parents=True)
        shutil.copy2(self.tree / "include" / "shape_part.h", overlay / "include" / "shape_part.h")
        source = self.tree / "join.cpp"
        binary = self.tree / "against-host.so"
        arguments = [*qt_compile_arguments(), "-I", str(overlay / "include"), "-I", str(self.tree / "include")]
        subprocess.run([*arguments, "-fPIC", "-shared", str(source), "-o", str(binary)], cwd=self.tree, check=True)
        places = [("source", overlay), ("build", build), ("source", self.tree)]
        written = module_interface.write_record(binary, [([*arguments, "-fPIC", "-c", str(source)], self.tree, source)],
                                                places)
        self.assertIn("source:include/shape_part.h", written["headers"])
        self.assertEqual(written["shares"][0]["identity"], plain)
        # A host whose version of that header declares something else gives
        # another identity.
        (overlay / "include" / "shape_part.h").write_text("#pragma once\nstruct Part { int side = 0; int depth = 0; };\n")
        subprocess.run([*arguments, "-fPIC", "-shared", str(source), "-o", str(binary)], cwd=self.tree, check=True)
        other = module_interface.write_record(binary, [([*arguments, "-fPIC", "-c", str(source)], self.tree, source)],
                                              places)
        self.assertNotEqual(other["shares"][0]["identity"], plain)

    def test_units_of_one_module_that_compile_the_class_differently_are_refused(self) -> None:
        binary = self.tree / "both.so"
        units = [self.tree / "join.cpp", self.tree / "read.cpp"]
        subprocess.run([*self.arguments, "-fPIC", "-shared", *map(str, units), "-o", str(binary)],
                       cwd=self.tree, check=True)
        compilations = [([*self.arguments, "-fPIC", "-c", str(units[0])], self.tree, units[0]),
                        ([*self.arguments, f"-D{module_interface.IDENTITY_VARIANT}=shift", "-fPIC", "-c",
                          str(units[1])], self.tree, units[1])]
        with self.assertRaises(RuntimeError) as refused:
            module_interface.write_record(binary, compilations, [("source", self.tree)])
        self.assertIn("one shared class would have two definitions", str(refused.exception))


class SharedComparisons(unittest.TestCase):
    """These tests check the single comparison of identities (shared_splits),
    the single comparison of two builds' headers (header_differences), and the
    reading of the host's index of joins. The names in the index, its object
    name and the prefixes of its entries, come from
    include/agent/shared_object.h."""

    def test_an_object_joined_at_two_identities_is_split(self) -> None:
        a = {"object": "scene", "identity": "a"}
        b = {"object": "scene", "identity": "b"}
        commands = {"object": "commands", "identity": "c"}
        self.assertEqual(module_interface.shared_splits([("stage", [a, commands]), ("dance", [a, commands])]), [])
        self.assertEqual(module_interface.shared_splits([("stage", [a]), ("dance", [b]), ("audio", [a])]),
                         [{"object": "scene", "identities": {"a": ["stage", "audio"], "b": ["dance"]}}])

    def test_header_differences_compares_the_headers_both_read(self) -> None:
        first = record({"source:a.h": {"digest": "1"}, "source:b.h": {"digest": "2"}, "source:c.h": {"digest": "3"}})
        second = record({"source:a.h": {"digest": "1"}, "source:b.h": {"digest": "9"}})
        self.assertEqual(module_interface.header_differences(first, second), ["source:b.h"])
        self.assertEqual(module_interface.header_differences(first, second, ["source:c.h"]), ["source:c.h"])

    def test_the_index_names_come_from_the_header_and_its_entries_parse(self) -> None:
        names = module_interface.index_names()
        header = (ROOT / "include" / "agent" / "shared_object.h").read_text()
        for value in names.values():
            self.assertIn(f'"{value}"', header)
        tree = {"objectName": names["sharedIndexName"], "children": [
            {"objectName": f"{names['sharedEntryPrefix']}0123456789abcdef party scene",
             "children": [{"objectName": f"{names['joinerPrefix']}/m/stage.so"},
                          {"objectName": f"{names['joinerPrefix']}/m/dance.so"}]},
            {"objectName": f"{names['sharedEntryPrefix']}{names['unrecordedPrefix']}7f00 partyCommands",
             "children": []},
            {"objectName": "unrelated"}]}
        self.assertEqual(module_interface.index_joins(tree, names), [
            {"object": "party scene", "identity": "0123456789abcdef", "joiners": ["/m/stage.so", "/m/dance.so"],
             "unrecorded": False},
            {"object": "partyCommands", "identity": f"{names['unrecordedPrefix']}7f00", "joiners": [],
             "unrecorded": True}])


class Digest(unittest.TestCase):
    def test_comments_and_spacing_leave_it_equal(self) -> None:
        base = "class A {\n    int x; // the x\n    /* the y */ int y;\n};\n"
        self.assertEqual(module_interface.declarations_digest(base),
                         module_interface.declarations_digest(
                             "class A {\n  int x;  // another note\n int y;\n};"))

    def test_a_declaration_changes_it(self) -> None:
        self.assertNotEqual(module_interface.declarations_digest("struct A { int x; };"),
                            module_interface.declarations_digest("struct A { int x; int y; };"))

    def test_string_contents_count(self) -> None:
        self.assertNotEqual(module_interface.declarations_digest('auto s = "a  // b";'),
                            module_interface.declarations_digest('auto s = "a // b";'))


@unittest.skipUnless(fixture.CAN_DRAW, "this machine does not provide a display")
class ModuleCheck(unittest.TestCase):
    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.folder = Path(directory.name)
        self.host = Host(self.folder)
        self.addCleanup(self.host.close)

    def build(self, name: str, header_text: str | None = None, *extra: str,
              uses_host_type: bool = True) -> tuple[Path, Path]:
        """Compile a probe with the build oracle, optionally against a copy of
        cube_widget.h placed first on the quoted search path."""
        source = self.folder / f"{name}.cpp"
        source.write_text(PROBE if uses_host_type else PROBE.replace('#include "cube_widget.h"\n', ""))
        marker = self.folder / f"{name}.constructed"
        options = [f'--extra=-DMARKER="{marker}"', *extra]
        if header_text is not None:
            shadow = self.folder / f"{name}-headers"
            shadow.mkdir()
            (shadow / "cube_widget.h").write_text(header_text)
            options += ["--extra=-iquote", f"--extra={shadow}"]
        output = self.folder / f"{name}.so"
        subprocess.run([sys.executable, str(ROOT / "tools" / "agentctl.py"), "--compact", "compile", str(source),
                        "--compile-db", str(BUILD / "compile_commands.json"),
                        "--context", CONTEXT, "--output", str(output), *options],
                       check=True, stdout=subprocess.DEVNULL)
        return output, marker

    def test_a_module_built_against_the_host_shares_at_the_identity_of_a_plain_build(self) -> None:
        # The shared class's header includes one header read by the host
        # (cube_widget.h) and one header not read by the host (text_fit.h). A
        # build against the host takes cube_widget.h from the host's overlay
        # inside the build tree, and text_fit.h comes from the source tree in
        # both builds.
        host_headers_record = module_interface.read(host_for_tests(BUILD / "qt_runtime_cube"))
        host_headers = host_headers_record["headers"]
        self.assertIn("source:src/cube_widget.h", host_headers)
        self.assertNotIn("source:include/demo/text_fit.h", host_headers)
        (self.folder / "identity_probe.h").write_text(IDENTITY_PROBE_HEADER)
        source = self.folder / "identity_probe.cpp"
        source.write_text(IDENTITY_PROBE)
        shares = []
        for name, against in (("plain", []), ("against-host", ["--host", str(self.host.socket)])):
            output = self.folder / f"identity-{name}.so"
            built = subprocess.run([sys.executable, str(ROOT / "tools" / "agentctl.py"), "--compact", "compile",
                                    str(source), "--compile-db", str(BUILD / "compile_commands.json"),
                                    "--context", CONTEXT, "--output", str(output), *against],
                                   capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            if against:
                self.assertIn("hostInterface", json.loads(built.stdout))
            shares.append(module_interface.read(output)["shares"])
            if not against:
                # The identities may agree only if the host was built from this
                # checkout's declarations of the headers read by both builds.
                self.assertEqual(module_interface.header_differences(module_interface.read(output), host_headers_record), [],
                                 "the test host was built from other headers than this checkout's")
        self.assertEqual([s["object"] for s in shares[0]], ["identityProbe"])
        self.assertEqual(shares[1], shares[0])

    def test_cmake_and_host_oracle_keep_shared_and_retained_identities(self) -> None:
        cmake = BUILD / "agent_snippet_party_stage.so"
        if not cmake.is_file():
            self.skipTest("build agent_snippet_party_stage to compare its recorded identities")
        output = self.folder / "stage-oracle.so"
        oracle(BUILD / "compile_commands.json", "agent_snippet_party_stage.dir/stage/stage.cpp.o",
               ROOT / "booth" / "stage" / "stage.cpp", output, "--host", str(self.host.socket))
        original, rebuilt = module_interface.read(cmake), module_interface.read(output)
        for field in ("layout", "toolchain", "shares", "retainedRuntime"):
            self.assertTrue(original[field], field)
            self.assertEqual(original[field], rebuilt[field], field)

    def mapped(self, path: Path) -> bool:
        return str(path) in Path(f"/proc/{self.host.process.pid}/maps").read_text()

    def test_hello_reports_what_the_host_was_built_from(self) -> None:
        """hello's builtFrom is the revision in the host's own record, read
        from its file, and the record holds the blob of every unit compiled
        from the source tree for the host."""
        embedded = module_interface.read(host_for_tests(BUILD / "qt_runtime_cube"))
        hello = self.host.ok("hello")
        self.assertEqual(hello["builtFrom"], embedded["revision"])
        self.assertEqual(hello["sourceDir"], str(ROOT))
        self.assertEqual(hello["buildDir"], str(BUILD))
        self.assertIn("source:src/agent/runtime_agent.cpp", embedded["sourceBlobs"])

    def test_a_cmake_module_is_admitted_by_its_interface(self) -> None:
        loaded = self.host.ok("snippet.load", path=str(BUILD / "agent_snippet_protocol_probe.so"))
        self.assertEqual(loaded["admittedBy"], "interface", loaded)
        self.assertGreater(loaded["interfaceHeadersCompared"], 100)

    def test_the_host_accepts_an_alias_of_its_compiler(self) -> None:
        arguments = qt_compile_arguments()
        compiler = shutil.which(arguments[0])
        self.assertIsNotNone(compiler)
        alias = self.folder / "compiler-alias"
        alias.symlink_to(compiler)
        marker = self.folder / "alias.constructed"
        source = self.folder / "alias.cpp"
        source.write_text(PROBE)
        output = self.folder / "alias.so"
        arguments[0] = str(alias)
        arguments.append(f'-DMARKER="{marker}"')
        subprocess.run([*arguments, "-shared", str(source), "-o", str(output)], cwd=self.folder, check=True)
        recorded = module_interface.write_record(output, [(arguments, self.folder, source)], module_interface.trees(BUILD))
        host = module_interface.read(Path(f"/proc/{self.host.process.pid}/exe"))
        self.assertEqual(recorded["toolchain"], host["toolchain"])
        self.assertTrue(module_interface.admits(recorded, host)["admitted"])
        self.assertEqual(self.host.ok("snippet.load", path=str(output))["admittedBy"], "interface")
        self.assertTrue(marker.exists())

    @unittest.skipUnless(os.environ.get("QTRA_LEGACY_TEST_HOST"), "provide a legacy host executable")
    def test_the_legacy_host_loads_a_module_built_against_its_target_file(self) -> None:
        old = Path(os.environ["QTRA_LEGACY_TEST_HOST"]).resolve()
        old_record = module_interface.read(old)
        self.assertNotIn("toolchain", old_record)
        legacy_dir = self.folder / "legacy"
        legacy_dir.mkdir()
        legacy = Host(legacy_dir, old)
        self.addCleanup(legacy.close)
        marker = self.folder / "legacy-host.constructed"
        source = self.folder / "legacy-host.cpp"
        source.write_text(PROBE.replace('#include "cube_widget.h"\n', ""))
        output = self.folder / "legacy-host.so"
        result = oracle(BUILD / "compile_commands.json", CONTEXT, source, output,
                        f'--extra=-DMARKER="{marker}"', "--host", str(old))
        verdict = json.loads(result.stdout)["interfaceAdmission"]
        self.assertTrue(verdict["admitted"])
        self.assertFalse(verdict["toolchainCompared"])
        self.assertIn("native reader does not compare", verdict["toolchainNote"])
        produced = module_interface.read(output)
        self.assertTrue(module_interface.has_toolchain(produced))
        self.assertEqual(produced["layout"], old_record["layout"])
        self.assertEqual(legacy.ok("snippet.load", path=str(output))["admittedBy"], "interface")
        self.assertTrue(marker.exists())

        changed, unexpected = self.build("legacy-layout-change", None, "--extra=-fshort-enums",
                                         uses_host_type=False)
        changed_record = module_interface.read(changed)
        self.assertNotEqual(changed_record["layout"], old_record["layout"])
        self.assertIn("-fshort-enums", changed_record["toolchain"]["layoutFlags"])
        self.assertFalse(module_interface.admits(changed_record, old_record)["admitted"])
        with self.assertRaisesRegex(ProtocolError, "type layout"):
            legacy.ok("snippet.load", path=str(changed))
        self.assertFalse(unexpected.exists())

    def test_the_host_refuses_a_different_effective_abi_before_mapping(self) -> None:
        host = module_interface.read(Path(f"/proc/{self.host.process.pid}/exe"))
        if host["toolchain"]["compiler"] != "GCC":
            self.skipTest("this case exercises GCC's ABI override")
        # The probe uses only the C ABI, so it compiles even in the old ABI
        # mode. That mode does not handle the template features used by the Qt
        # headers.
        changed, marker = self.build("other_abi", None, "--extra=-fabi-version=0", "--extra=-fabi-version=2",
                                     uses_host_type=False)
        record = module_interface.read(changed)
        self.assertEqual(record["toolchain"]["cxxAbi"], "1002")
        verdict = module_interface.admits(record, host, record["headers"])
        self.assertFalse(verdict["admitted"])
        with self.assertRaisesRegex(ProtocolError, r"compiler, C\+\+ ABI or options that decide type layout"):
            self.host.ok("snippet.load", path=str(changed), acceptHeaders=list(record["headers"]), acceptUnchecked=True)
        self.assertFalse(marker.exists())
        self.assertFalse(self.mapped(changed))

    def test_the_host_refuses_a_legacy_record_even_with_an_equal_layout_field(self) -> None:
        module, marker = self.build("legacy")
        recorded = module_interface.read(module)
        del recorded["toolchain"]
        module_interface.embed(module, recorded)
        with self.assertRaisesRegex(ProtocolError, "module interface record lacks the compiler version"):
            self.host.ok("snippet.load", path=str(module), acceptUnchecked=True)
        self.assertFalse(marker.exists())
        self.assertFalse(self.mapped(module))

    def test_a_changed_host_header_is_refused_before_anything_in_the_module_runs(self) -> None:
        original = (ROOT / "src" / "cube_widget.h").read_text()
        moved = original.replace("    float m_angleDegrees = 24.0F;",
                                 "    float m_inserted = 0.0F;\n    float m_angleDegrees = 24.0F;")
        self.assertNotEqual(moved, original)
        module, marker = self.build("moved", moved)
        with self.assertRaises(ProtocolError) as refused:
            self.host.ok("snippet.load", path=str(module))
        self.assertIn("source:src/cube_widget.h (read by the module as", str(refused.exception))
        self.assertIn("agentctl.py compile", str(refused.exception))
        self.assertIn(f"--host {self.host.process.pid}", str(refused.exception))
        self.assertIn("acceptHeaders", str(refused.exception))
        self.assertNotIn("restart", str(refused.exception))
        self.assertFalse(marker.exists(), "the refused module's constructor ran")
        self.assertFalse(self.mapped(module))

    def test_a_comment_edit_in_a_host_header_is_admitted(self) -> None:
        original = (ROOT / "src" / "cube_widget.h").read_text()
        commented = original.replace("    float m_angleDegrees = 24.0F;",
                                     "    // edited comment\n    float m_angleDegrees = 24.0F;")
        module, marker = self.build("commented", commented)
        loaded = self.host.ok("snippet.load", path=str(module))
        self.assertEqual(loaded["admittedBy"], "interface", loaded)
        self.assertTrue(marker.exists())

    def test_a_module_without_a_record_needs_to_be_accepted_unchecked(self) -> None:
        module, marker = self.build("unrecorded", None, "--no-record")
        with self.assertRaises(ProtocolError) as refused:
            self.host.ok("snippet.load", path=str(module))
        self.assertIn("does not contain an interface record", str(refused.exception))
        self.assertFalse(marker.exists())
        loaded = self.host.ok("snippet.load", path=str(module), acceptUnchecked=True)
        self.assertEqual(loaded["admittedBy"], "unchecked")
        self.assertNotIn("stamped", loaded)

    def test_the_record_does_not_depend_on_the_linked_host(self) -> None:
        """The host's record recomputed from the compile database alone equals
        the record in its binary in every field compared by admission, so a
        relink that does not change a header or an option leaves the host's
        record, and every module's, as it was. sourceBlobs, revision and each
        header's blob record the source of the binary and are not compared
        (module_interface.PROVENANCE): the working tree's files and HEAD move
        after a build without a relink, so a recomputation reads them as they
        are now, and a comment edited since then changes a header's blob and
        not its digest. The binary's "shares" list comes from the join records
        in the linked binary (write_record), so it is read from there, and it
        is empty for the host."""
        embedded = module_interface.read(BUILD / "qt_runtime_cube")
        recomputed = module_interface.record_target(BUILD, "qt_runtime_cube", None)
        self.assertEqual(embedded["shares"], [])
        where_from = (*module_interface.PROVENANCE, "shares")

        def compared(record: dict) -> dict:
            kept = {k: v for k, v in record.items() if k not in where_from}
            kept["headers"] = {name: {k: v for k, v in entry.items() if k != "blob"}
                               for name, entry in record["headers"].items()}
            return kept
        self.assertEqual(compared(embedded), compared(recomputed))

    def test_building_a_module_does_not_build_the_host(self) -> None:
        # ninja reads the tree's build file, and an oracle in the same tree may
        # be writing that file at the same time; the tree's lock serializes the
        # two.
        with file_lock.exclusive(build_tree_lock(BUILD)):
            inputs = subprocess.run(["ninja", "-C", str(BUILD), "-t", "inputs",
                                     "agent_snippet_protocol_probe.so"],
                                    capture_output=True, text=True, check=True).stdout.split()
        self.assertNotIn("qt_runtime_cube", inputs)


def oracle(compile_db: Path, context: str, source: Path, output: Path, *options: str,
           check: bool = True) -> subprocess.CompletedProcess:
    """Run agentctl compile in the context of another translation unit."""
    done = subprocess.run([sys.executable, str(ROOT / "tools" / "agentctl.py"), "--compact", "compile", str(source),
                           "--compile-db", str(compile_db), "--context", context, "--output", str(output),
                           *options],
                          capture_output=True, text=True, timeout=240)
    if check and done.returncode != 0:
        raise AssertionError(done.stdout + done.stderr)
    return done


@unittest.skipUnless(fixture.CAN_DRAW, "this machine does not provide a display")
class LaterTree(unittest.TestCase):
    """A git worktree of this repository whose host headers start equal to
    those used to build the private host and then change, with a build
    directory of its own that holds this build's compile database, moved to the
    worktree."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.scratch = tempfile.TemporaryDirectory(prefix="qtra-later-")
        cls.tree = Path(cls.scratch.name) / "tree"
        # The build's configured checkout. It differs from this checkout when
        # the tests run from a worktree against another checkout's build.
        cls.source = dict(module_interface.trees(BUILD))["source"]
        subprocess.run(["git", "-C", str(cls.source), "worktree", "add", "--detach", "--quiet", str(cls.tree),
                        "HEAD"], check=True)
        # The host was built from that checkout's working tree, and the working
        # tree may hold edits that are not in HEAD. The host's record is read
        # from the copy run by the tests' hosts
        # (private_display.host_for_tests).
        host = module_interface.read(host_for_tests(BUILD / "qt_runtime_cube"))
        for name in host["headers"]:
            if name.startswith("source:"):
                relative = name.partition(":")[2]
                (cls.tree / relative).parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(cls.source / relative, cls.tree / relative)
        cls.build = cls.tree / "build"
        cls.build.mkdir()
        (cls.build / "CMakeCache.txt").write_text(f"CMAKE_HOME_DIRECTORY:INTERNAL={cls.tree}\n")
        entries = json.loads((BUILD / "compile_commands.json").read_text())

        def moved(token: str) -> str:
            return token if str(BUILD) in token else token.replace(f"{cls.source}/", f"{cls.tree}/")
        for entry in entries:
            entry["directory"] = str(cls.build)
            entry["file"] = moved(entry["file"])
            arguments = entry.pop("arguments", None) or shlex.split(entry.pop("command"))
            entry["arguments"] = [moved(a) for a in arguments]
        cls.database = cls.build / "compile_commands.json"
        cls.database.write_text(json.dumps(entries))

    @classmethod
    def tearDownClass(cls) -> None:
        subprocess.run(["git", "-C", str(cls.source), "worktree", "remove", "--force", str(cls.tree)], check=False)
        cls.scratch.cleanup()

    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.folder = Path(directory.name)
        self.host = Host(self.folder)
        self.addCleanup(self.host.close)
        self.host_record = module_interface.read(host_for_tests(BUILD / "qt_runtime_cube"))

    def change(self, relative: str, old: str, new: str) -> None:
        path = self.tree / relative
        text = path.read_text()
        self.assertIn(old, text)
        path.write_text(text.replace(old, new, 1))
        self.addCleanup(path.write_text, text)

    def later_widget(self) -> None:
        """A non-virtual method is added to CubeWidget, so every member keeps
        its offset."""
        self.change("src/cube_widget.h", "    float m_angleDegrees = 24.0F;",
                    "    float m_angleDegrees = 24.0F;\n\npublic:\n    int laterHelper() const { return 7; }\n\n"
                    "private:")

    def probe(self, name: str, text: str = PROBE) -> tuple[Path, Path]:
        source = self.folder / f"{name}.cpp"
        source.write_text(text)
        return source, self.folder / f"{name}.constructed"

    def load(self, module: Path, **params: object) -> dict:
        """Run snippet.load and check its answer against admits() on the two
        records."""
        expected = module_interface.admits(module_interface.read(module), self.host_record,
                                           params.get("acceptHeaders", []))
        try:
            loaded = self.host.ok("snippet.load", path=str(module), **params)
        except ProtocolError as refused:
            self.assertFalse(expected["admitted"], f"admits() said {expected}, the host refused: {refused}")
            raise
        self.assertTrue(expected["admitted"], f"admits() said {expected}, the host admitted: {loaded}")
        self.assertEqual(loaded["admittedBy"], expected["by"])
        return loaded

    def test_built_against_the_hosts_interface_a_refused_module_is_admitted_and_runs(self) -> None:
        self.later_widget()
        source, marker = self.probe("later")
        ordinary = self.folder / "ordinary.so"
        oracle(self.database, CONTEXT, source, ordinary, f'--extra=-DMARKER="{marker}"')
        with self.assertRaises(ProtocolError) as refused:
            self.load(ordinary)
        message = str(refused.exception)
        self.assertIn("1 of the", message)
        self.assertIn("differ: source:src/cube_widget.h", message)
        self.assertIn(f"agentctl.py compile {source} --host {self.host.process.pid}", message)
        self.assertIn("acceptHeaders listing source:src/cube_widget.h", message)
        self.assertFalse(marker.exists())

        against = self.folder / "against.so"
        built = oracle(self.database, CONTEXT, source, against, f'--extra=-DMARKER="{marker}"',
                       f"--host={self.host.socket}")
        overlay = Path(json.loads(built.stdout)["hostInterface"]["overlay"])
        self.assertEqual((overlay / "src" / "cube_widget.h").read_text(), (self.source / "src" / "cube_widget.h").read_text())
        loaded = self.load(against)
        self.assertEqual(loaded["admittedBy"], "interface", loaded)
        self.assertEqual(self.host.run(loaded["moduleId"], {}), {})
        self.assertTrue(marker.exists())
        self.assertEqual(module_interface.read(against)["headers"]["source:src/cube_widget.h"]["digest"],
                         self.host_record["headers"]["source:src/cube_widget.h"]["digest"])

    def test_an_executable_named_by_host_gives_the_interface(self) -> None:
        """--host <executable> builds against the record embedded in that file,
        as --host <pid> does with the running host's record. The executable
        here is a small program with the host's record embedded and without a
        build-id note, because the oracle does not need one."""
        source, marker = self.probe("from-executable")
        program = self.folder / "other-build.c"
        program.write_text("int main(void) { return 0; }\n")
        executable = self.folder / "other-build"
        subprocess.run(["cc", str(program), "-o", str(executable), "-Wl,--build-id=none"], check=True)
        module_interface.embed(executable, self.host_record)
        output = self.folder / "from-executable.so"
        built = json.loads(oracle(self.database, CONTEXT, source, output, f'--extra=-DMARKER="{marker}"',
                                  f"--host={executable}").stdout)
        self.assertEqual(built["hostInterface"]["from"], str(executable.resolve()), built)
        self.assertEqual(module_interface.read(output)["headers"]["source:src/cube_widget.h"]["digest"],
                         self.host_record["headers"]["source:src/cube_widget.h"]["digest"])

    def test_a_module_that_needs_the_newer_header_does_not_compile_against_the_host(self) -> None:
        self.later_widget()
        source, marker = self.probe("needs-later", PROBE.replace(
            '#include <cstdio>', '#include <cstdio>\nstatic_assert(sizeof(&CubeWidget::laterHelper) > 0);'))
        done = oracle(self.database, CONTEXT, source, self.folder / "needs-later.so",
                      f'--extra=-DMARKER="{marker}"', f"--host={self.host.process.pid}", check=False)
        self.assertNotEqual(done.returncode, 0)
        self.assertIn("laterHelper", done.stderr)

    def test_a_header_reached_by_a_relative_path_is_compared(self) -> None:
        """The des module's context searches only include/, so the module
        reaches src/cube_protocol.h by a relative path, and its record
        identifies the header by its path alone. The host found the header
        through -I src."""
        self.assertIn("include:cube_protocol.h", self.host_record["headers"]["source:src/cube_protocol.h"]["as"])
        directory = self.tree / "snippets"
        source = directory / "relative_probe.cpp"
        source.write_text(PROBE.replace('#include "cube_widget.h"', '#include "../src/cube_protocol.h"'))
        self.addCleanup(source.unlink)
        marker = self.folder / "relative.constructed"
        context = "agent_snippet_des.dir/src/agent/modules/des_endpoint.cpp.o"
        same = self.folder / "relative-same.so"
        oracle(self.database, context, source, same, f'--extra=-DMARKER="{marker}"')
        entry = module_interface.read(same)["headers"]["source:src/cube_protocol.h"]
        self.assertNotIn("as", entry)
        self.assertEqual(self.load(same)["admittedBy"], "interface")

        self.change("src/cube_protocol.h", "class RuntimeAgent;", "class RuntimeAgent;\nbool cubeProtocolLater();")
        changed = self.folder / "relative-changed.so"
        oracle(self.database, context, source, changed, f'--extra=-DMARKER="{marker}"')
        with self.assertRaises(ProtocolError) as refused:
            self.load(changed)
        self.assertIn("differ: source:src/cube_protocol.h", str(refused.exception))

    def test_the_operator_accepts_named_headers_and_never_a_layout_difference(self) -> None:
        self.later_widget()
        source, marker = self.probe("accepted")
        module = self.folder / "accepted.so"
        oracle(self.database, CONTEXT, source, module, f'--extra=-DMARKER="{marker}"')
        with self.assertRaises(ProtocolError):
            self.load(module, acceptHeaders=["source:src/main_window.h"])
        loaded = self.load(module, acceptHeaders=["source:src/cube_widget.h"])
        self.assertEqual(loaded["admittedBy"], "accepted")
        self.assertEqual(loaded["acceptedHeaders"], ["source:src/cube_widget.h"])
        listed = next(m for m in self.host.ok("module.list") if m["id"] == loaded["moduleId"])
        self.assertEqual((listed["admittedBy"], listed["acceptedHeaders"]),
                         ("accepted", ["source:src/cube_widget.h"]))

        layout = self.folder / "layout.so"
        oracle(self.database, CONTEXT, source, layout, f'--extra=-DMARKER="{marker}"', "--extra=-fshort-enums")
        everything = sorted(module_interface.read(layout)["headers"])
        with self.assertRaises(ProtocolError) as refused:
            self.load(layout, acceptHeaders=everything)
        self.assertIn("does not accept a difference in the layout options", str(refused.exception))


if __name__ == "__main__":
    unittest.main()
