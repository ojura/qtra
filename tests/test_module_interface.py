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
"""

from __future__ import annotations

import json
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
        self.assertIn("include:cube_widget.h", str(refused.exception))
        self.assertIn("Rebuild it from the headers this process was built from", str(refused.exception))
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
        recomputed = module_interface.record_for(
            module_interface.compilations_of(BUILD, "qt_runtime_cube"),
            module_interface.trees(BUILD))
        self.assertEqual(embedded, recomputed)

    def test_building_a_module_does_not_build_the_host(self) -> None:
        inputs = subprocess.run(["ninja", "-C", str(BUILD), "-t", "inputs",
                                 "agent_snippet_protocol_probe.so"],
                                capture_output=True, text=True, check=True).stdout.split()
        self.assertNotIn("qt_runtime_cube", inputs)


if __name__ == "__main__":
    unittest.main()
