"""The module check: a host lets a module in when the module's record of the
host interface it was compiled against agrees with the host's own record.

The records are written by tools/module_interface.py and read by
src/agent/module_interface.cpp. These cases drive a private host built here:

  - a CMake module and a build-oracle module are admitted by their interface;
  - a module compiled against a changed copy of a host header is refused from
    its file, before dlopen, so its static constructor never runs;
  - a module compiled against a copy changed only in comments is admitted;
  - a module without a record is refused unless the load accepts it unchecked;
  - a module stamped with another build's id but with a matching record is
    admitted, which is the case after the host relinks with no header changed;
  - the record a module gets does not depend on the linked host.

And, in a worktree whose host headers have moved on from the ones the private
host was built from (LaterTree):

  - a module built there the ordinary way is refused, the refusal naming the
    header and the two ways in; built against the host's interface by the build
    oracle (agentctl.py compile --host), it is admitted and runs;
  - a module whose own source needs the newer header fails to compile against
    the host's interface;
  - a header the module reaches by a relative path, outside its search
    directories, is compared with the host's;
  - the operator's list of accepted headers lets a module in only when every
    difference is on it, module.list says so, and a layout difference is never
    accepted;
  - admits() in tools/module_interface.py gives the host's answer in each case.
"""

from __future__ import annotations

import json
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
from read_build_id import read_build_id  # noqa: E402
from agentctl import ProtocolError  # noqa: E402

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


def setUpModule() -> None:
    fixture.setUpModule()


def tearDownModule() -> None:
    fixture.tearDownModule()


def record(headers: dict, layout: str = "L") -> dict:
    return {"headers": headers, "layout": layout, "digest": module_interface.DIGEST_METHOD}


class Comparison(unittest.TestCase):
    """admits() on records made by hand; the host's answers to the same rule
    are checked against it on a private host below."""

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
        other_layout = dict(record(module["headers"], layout="M"))
        verdict = module_interface.admits(other_layout, self.HOST, ["source:src/w.h", "/usr/include/q.h"])
        self.assertFalse(verdict["admitted"])
        self.assertIn("layout", verdict["reason"])


class BuiltFrom(unittest.TestCase):
    """What a record says its binary was built from: each translation unit's
    blob, the checkout's HEAD, and the files that were not HEAD's, in a scratch
    repository compiled by hand."""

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
        # The blob was written into the object database, so the text the binary
        # was compiled from can be read back after the file changes again.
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


@unittest.skipUnless(fixture.CAN_DRAW, "no display can be had on this machine")
class ModuleCheck(unittest.TestCase):
    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.folder = Path(directory.name)
        self.host = Host(self.folder)
        self.addCleanup(self.host.close)

    def build(self, name: str, header_text: str | None = None, *extra: str) -> tuple[Path, Path]:
        """A probe compiled by the build oracle, optionally against a copy of
        cube_widget.h placed first on the quoted search path."""
        source = self.folder / f"{name}.cpp"
        source.write_text(PROBE)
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

    def mapped(self, path: Path) -> bool:
        return str(path) in Path(f"/proc/{self.host.process.pid}/maps").read_text()

    def test_hello_reports_what_the_host_was_built_from(self) -> None:
        """hello's builtFrom is the revision in the host's own record, read from
        its file, and the record holds the blob of every unit it compiled from
        the source tree."""
        embedded = module_interface.read(BUILD / "qt_runtime_cube")
        self.assertEqual(self.host.ok("hello")["builtFrom"], embedded["revision"])
        self.assertIn("source:src/agent/runtime_agent.cpp", embedded["sourceBlobs"])

    def test_a_cmake_module_is_admitted_by_its_interface(self) -> None:
        loaded = self.host.ok("snippet.load", path=str(BUILD / "agent_snippet_protocol_probe.so"))
        self.assertEqual(loaded["admittedBy"], "interface", loaded)
        self.assertGreater(loaded["interfaceHeadersCompared"], 100)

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
        self.assertIn("contains no interface record", str(refused.exception))
        self.assertFalse(marker.exists())
        loaded = self.host.ok("snippet.load", path=str(module), acceptUnchecked=True)
        self.assertEqual(loaded["admittedBy"], "unchecked")
        self.assertFalse(loaded["stamped"])

    def test_another_builds_stamp_with_a_matching_record_is_admitted(self) -> None:
        """What a module built after the host relinked with no header changed
        looks like: its build-id stamp names another build, its record agrees."""
        other = BUILD / "patch_service_selftest"
        module, _marker = self.build("other-build", None, f"--host-binary={other}")
        loaded = self.host.ok("snippet.load", path=str(module))
        self.assertEqual(loaded["admittedBy"], "interface", loaded)
        self.assertNotEqual(loaded["targetBuildId"], self.host.ok("hello")["buildId"])

    def test_the_record_does_not_depend_on_the_linked_host(self) -> None:
        """The host's record recomputed from the compile database alone equals
        the one in its binary, so a relink that changes no header or option
        leaves it, and every module's, as it was. The commit it names is the
        checkout's HEAD when it was recorded, which a later commit moves."""
        embedded = module_interface.read(BUILD / "qt_runtime_cube")
        recomputed = module_interface.record_target(BUILD, "qt_runtime_cube", None)
        self.assertEqual({k: v for k, v in embedded.items() if k != "revision"},
                         {k: v for k, v in recomputed.items() if k != "revision"})
        self.assertEqual(embedded["revision"]["differsFromCommit"],
                         recomputed["revision"]["differsFromCommit"])

    def test_building_a_module_does_not_build_the_host(self) -> None:
        inputs = subprocess.run(["ninja", "-C", str(BUILD), "-t", "inputs",
                                 "agent_snippet_protocol_probe.so"],
                                capture_output=True, text=True, check=True).stdout.split()
        self.assertNotIn("qt_runtime_cube", inputs)


def oracle(compile_db: Path, context: str, source: Path, output: Path, *options: str,
           check: bool = True, stamp: bool = False) -> subprocess.CompletedProcess:
    """agentctl compile in the context of another translation unit. The test
    hosts decide by interface records, so the module carries no build-id stamp
    unless `stamp` asks for one."""
    done = subprocess.run([sys.executable, str(ROOT / "tools" / "agentctl.py"), "--compact", "compile", str(source),
                           "--compile-db", str(compile_db), "--context", context, "--output", str(output),
                           *([] if stamp else ["--no-build-id"]), *options],
                          capture_output=True, text=True, timeout=240)
    if check and done.returncode != 0:
        raise AssertionError(done.stdout + done.stderr)
    return done


@unittest.skipUnless(fixture.CAN_DRAW, "no display can be had on this machine")
class LaterTree(unittest.TestCase):
    """A git worktree of this repository whose host headers start equal to the
    ones the private host was built from and then move on, with a build
    directory of its own whose compile database is this build's, moved there."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.scratch = tempfile.TemporaryDirectory(prefix="qtra-later-")
        cls.tree = Path(cls.scratch.name) / "tree"
        subprocess.run(["git", "-C", str(ROOT), "worktree", "add", "--detach", "--quiet", str(cls.tree), "HEAD"],
                       check=True)
        # The host was built from this checkout's working tree, which may hold
        # edits HEAD does not.
        host = module_interface.read(BUILD / "qt_runtime_cube")
        for name in host["headers"]:
            if name.startswith("source:"):
                relative = name.partition(":")[2]
                (cls.tree / relative).parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(ROOT / relative, cls.tree / relative)
        cls.build = cls.tree / "build"
        cls.build.mkdir()
        (cls.build / "CMakeCache.txt").write_text(f"CMAKE_HOME_DIRECTORY:INTERNAL={cls.tree}\n")
        entries = json.loads((BUILD / "compile_commands.json").read_text())

        def moved(token: str) -> str:
            return token if str(BUILD) in token else token.replace(f"{ROOT}/", f"{cls.tree}/")
        for entry in entries:
            entry["directory"] = str(cls.build)
            entry["file"] = moved(entry["file"])
            arguments = entry.pop("arguments", None) or shlex.split(entry.pop("command"))
            entry["arguments"] = [moved(a) for a in arguments]
        cls.database = cls.build / "compile_commands.json"
        cls.database.write_text(json.dumps(entries))

    @classmethod
    def tearDownClass(cls) -> None:
        subprocess.run(["git", "-C", str(ROOT), "worktree", "remove", "--force", str(cls.tree)], check=False)
        cls.scratch.cleanup()

    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.folder = Path(directory.name)
        self.host = Host(self.folder)
        self.addCleanup(self.host.close)
        self.host_record = module_interface.read(BUILD / "qt_runtime_cube")

    def change(self, relative: str, old: str, new: str) -> None:
        path = self.tree / relative
        text = path.read_text()
        self.assertIn(old, text)
        path.write_text(text.replace(old, new, 1))
        self.addCleanup(path.write_text, text)

    def later_widget(self) -> None:
        """A non-virtual method added to CubeWidget: no member moves."""
        self.change("src/cube_widget.h", "    float m_angleDegrees = 24.0F;",
                    "    float m_angleDegrees = 24.0F;\n\npublic:\n    int laterHelper() const { return 7; }\n\n"
                    "private:")

    def probe(self, name: str, text: str = PROBE) -> tuple[Path, Path]:
        source = self.folder / f"{name}.cpp"
        source.write_text(text)
        return source, self.folder / f"{name}.constructed"

    def load(self, module: Path, **params: object) -> dict:
        """snippet.load, checked against admits() on the two records."""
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
        self.assertIn("acceptHeaders naming source:src/cube_widget.h", message)
        self.assertFalse(marker.exists())

        against = self.folder / "against.so"
        built = oracle(self.database, CONTEXT, source, against, f'--extra=-DMARKER="{marker}"',
                       f"--host={self.host.socket}")
        overlay = Path(json.loads(built.stdout)["hostInterface"]["overlay"])
        self.assertEqual((overlay / "src" / "cube_widget.h").read_text(), (ROOT / "src" / "cube_widget.h").read_text())
        loaded = self.load(against)
        self.assertEqual(loaded["admittedBy"], "interface", loaded)
        self.assertEqual(self.host.run(loaded["moduleId"], {}), {})
        self.assertTrue(marker.exists())
        self.assertEqual(module_interface.read(against)["headers"]["source:src/cube_widget.h"]["digest"],
                         self.host_record["headers"]["source:src/cube_widget.h"]["digest"])

    def test_an_executable_named_by_host_gives_the_stamp(self) -> None:
        """--host <executable> takes the build id from that file's note, as
        --host <pid> takes it from the running host, and never from the host
        binary the link record names. The executable here is a small program
        with a build id of its own and the host's record embedded, so the two
        build ids differ."""
        source, marker = self.probe("stamped")
        program = self.folder / "other-build.c"
        program.write_text("int main(void) { return 0; }\n")
        build_id = "0123456789abcdef0123456789abcdef01234567"
        executable = self.folder / "other-build"
        subprocess.run(["cc", str(program), "-o", str(executable), f"-Wl,--build-id=0x{build_id}"], check=True)
        module_interface.embed(executable, self.host_record)
        output = self.folder / "stamped.so"
        built = json.loads(oracle(self.database, CONTEXT, source, output, f'--extra=-DMARKER="{marker}"',
                                  f"--host={executable}", stamp=True).stdout)
        self.assertEqual(built["buildId"], build_id, built)
        self.assertNotEqual(build_id, read_build_id(BUILD / "qt_runtime_cube"))
        self.assertIn(build_id.encode(), output.read_bytes())

        # An executable without a build-id note gives nothing to stamp with,
        # and the module is not stamped with another binary's instead.
        bare = self.folder / "no-build-id"
        subprocess.run(["cc", str(program), "-o", str(bare), "-Wl,--build-id=none"], check=True)
        module_interface.embed(bare, self.host_record)
        refused = oracle(self.database, CONTEXT, source, self.folder / "unstamped.so",
                         f'--extra=-DMARKER="{marker}"', f"--host={bare}", stamp=True, check=False)
        self.assertNotEqual(refused.returncode, 0)
        self.assertIn("gives no build id", refused.stdout + refused.stderr)
        self.assertIn("--no-build-id", refused.stdout + refused.stderr)

    def test_a_module_that_needs_the_newer_header_does_not_compile_against_the_host(self) -> None:
        self.later_widget()
        source, marker = self.probe("needs-later", PROBE.replace(
            '#include <cstdio>', '#include <cstdio>\nstatic_assert(sizeof(&CubeWidget::laterHelper) > 0);'))
        done = oracle(self.database, CONTEXT, source, self.folder / "needs-later.so",
                      f'--extra=-DMARKER="{marker}"', f"--host={self.host.process.pid}", check=False)
        self.assertNotEqual(done.returncode, 0)
        self.assertIn("laterHelper", done.stderr)

    def test_a_header_reached_by_a_relative_path_is_compared(self) -> None:
        """The des module's context searches include/ only, so the module
        reaches src/cube_protocol.h by a relative path, and names it by its
        place alone; the host found it through -I src."""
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
