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


class CoreConstants(unittest.TestCase):
    """The tools read a name the core defines from its header, and a header
    that moved or a constant written in another form stops them with what is
    missing and what it was needed for. No host runs."""

    def test_the_patch_service_modules_name_comes_from_its_header(self) -> None:
        defined = module_interface.header_constants(ROOT / "src" / "agent" / "module_admission.h")
        self.assertEqual(module_interface.BRIDGE_NAME, defined["checkModuleName"])
        self.assertEqual(module_interface.BRIDGE_RECORD_KEY, f"{defined['checkModuleName']}/interface")

    def test_a_missing_header_names_the_header_the_constant_and_the_purpose(self) -> None:
        with self.assertRaises(RuntimeError) as raised:
            module_interface.core_constant("src/agent/no_such_header.h", "someName", "for this test")
        message = str(raised.exception)
        for part in ("src/agent/no_such_header.h", "someName", "for this test"):
            self.assertIn(part, message)

    def test_a_constant_written_another_way_names_the_header_the_constant_and_the_purpose(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            header = Path(directory) / "moved.h"
            header.write_text('static const char* checkModuleName = "general patch_bind bridge";\n')
            self.assertEqual(module_interface.header_constants(header), {})
            with self.assertRaises(RuntimeError) as raised:
                # An absolute path is taken as it is.
                module_interface.core_constant(str(header), "checkModuleName", "for this test")
        message = str(raised.exception)
        for part in (str(header), "checkModuleName", "for this test", "inline constexpr const char*"):
            self.assertIn(part, message)


SCRATCH_PROJECT = {
    ".gitignore": "build/\n",
    "CMakeLists.txt": "cmake_minimum_required(VERSION 3.21)\nproject(scratch CXX)\n"
                      "set(CMAKE_CXX_STANDARD 20)\n"
                      "add_executable(host src/host.cpp${EXTRA})\n"
                      "target_include_directories(host PRIVATE include)\n",
    "CMakePresets.json": json.dumps({
        "version": 6, "cmakeMinimumRequired": {"major": 3, "minor": 21, "patch": 0},
        "configurePresets": [{"name": "release", "generator": "Ninja",
                              "binaryDir": "${sourceDir}/build/release",
                              "cacheVariables": {"CMAKE_BUILD_TYPE": "Release",
                                                 "CMAKE_EXPORT_COMPILE_COMMANDS": "ON"}}]}),
    "src/host.cpp": '#include "api.h"\nint main() { return answer(); }\n',
}


class RevisionRecord(unittest.TestCase):
    """The record of a host built from a commit its build directory has moved
    on from. The build directory is configured again after a later commit adds
    a source file and changes a header, so its compile database names a file
    the earlier commit lacks; the record at the earlier commit comes from that
    commit's own configured tree. No host runs."""

    def git(self, *arguments: str) -> str:
        return subprocess.run(["git", "-C", str(self.repository), "-c", "user.name=test",
                               "-c", "user.email=test@invalid", *arguments],
                              capture_output=True, text=True, check=True).stdout.strip()

    def test_the_record_at_a_revision_comes_from_that_revisions_own_tree(self) -> None:
        scratch = tempfile.TemporaryDirectory(prefix="qtra-revision-record-")
        self.addCleanup(scratch.cleanup)
        self.repository = Path(scratch.name).resolve() / "repository"
        for name, text in SCRATCH_PROJECT.items():
            (self.repository / name).parent.mkdir(parents=True, exist_ok=True)
            (self.repository / name).write_text(text.replace("${EXTRA}", ""))
        built_from = "inline int answer() { return 0; }\n"
        (self.repository / "include").mkdir()
        (self.repository / "include" / "api.h").write_text(built_from)
        subprocess.run(["git", "init", "--quiet", str(self.repository)], check=True)
        self.git("add", "-A")
        self.git("commit", "--quiet", "-m", "the host's commit")
        earlier = self.git("rev-parse", "HEAD")

        # The host's build directory, configured with the Qt the test names,
        # which the configure of the earlier commit's tree is given too.
        build = module_interface.compile_snippet.preset_tree(self.repository)
        subprocess.run(["cmake", "--preset", "release", "-S", str(self.repository),
                        "-DQt6_DIR=/the/hosts/qt/lib/cmake/Qt6"], cwd=self.repository,
                       capture_output=True, check=True)
        self.assertEqual(module_interface.record_target(build, "host", None)["headers"]["source:include/api.h"]
                         ["digest"], module_interface.declarations_digest(built_from))

        # A later commit; the build directory is configured again for it.
        (self.repository / "CMakeLists.txt").write_text(
            SCRATCH_PROJECT["CMakeLists.txt"].replace("${EXTRA}", " src/extra.cpp"))
        (self.repository / "src" / "extra.cpp").write_text('#include "api.h"\nint extra() { return answer(); }\n')
        (self.repository / "include" / "api.h").write_text("inline int answer() { return 1; }\n")
        self.git("add", "-A")
        self.git("commit", "--quiet", "-m", "later")
        subprocess.run(["cmake", str(build)], capture_output=True, check=True)
        self.assertIn("src/extra.cpp", (build / "compile_commands.json").read_text())

        record = module_interface.record_target(build, "host", None, earlier)
        self.assertEqual(record["revision"], earlier)
        self.assertEqual(record["sources"], ["source:src/host.cpp"])
        self.assertEqual(record["buildDir"], str(build))
        api = record["headers"]["source:include/api.h"]
        self.assertEqual(api["digest"], module_interface.declarations_digest(built_from))
        self.assertEqual(api["as"], ["include:api.h"])
        # The blob is in the repository, where a module's overlay fetches it.
        self.assertEqual(self.git("cat-file", "-p", api["blob"]), built_from.strip())
        # The same record as one made in place at that commit.
        self.git("checkout", "--quiet", earlier)
        subprocess.run(["cmake", str(build)], capture_output=True, check=True)
        in_place = module_interface.record_target(build, "host", None)
        self.assertEqual({k: v for k, v in record.items() if k != "revision"}, in_place)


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
        leaves it, and every module's, as it was."""
        embedded = module_interface.read(BUILD / "qt_runtime_cube")
        recomputed = module_interface.record_target(BUILD, "qt_runtime_cube", None)
        self.assertEqual(embedded, recomputed)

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
