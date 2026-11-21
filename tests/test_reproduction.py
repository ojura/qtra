"""The reproduction check of tools/inline_patch.py: a unit compiled again with
the build's own context compares equal, function by function, with the code
the linked host has, where the two differ only in what linking does.

Each case below is a difference that refused a set which does reproduce, seen
in host 1298301's build (898ef1c):
  - a function's cold part is in .text.unlikely.<name>, not .text.<name>.cold
    (trap_gateway.cpp's storeByte.cold);
  - a load through the GOT of a symbol a library defines stays a load in the
    host, where one the executable defines becomes lea (trapSite's read of
    __libc_single_threaded);
  - an instruction that reads a word of the executable's own GOT is named
    _GLOBAL_OFFSET_TABLE_ in the host and by the relocation's symbol in the
    object (trapSite's cmp against a _M_dispose address);
  - a destructor's D1 alias has no section of its own (patch_service.cpp's
    PatchingThreadBoundary);
  - objdump names an address by the nearest symbol it knows, which for a
    lambda's local typeinfo was libstdc++'s class_type_info vtable
    (bindSlot's std::function manager);
  - the padding between blocks depends on where the function starts, so a
    nop in the host is a nopl in the object and later branch offsets move
    (PatchService::removeGateway).

The units of the build tree's own host are compiled again and every function
of them that the host has must reproduce; a fault of the comparison shows as a
function that does not.
"""

from __future__ import annotations

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import inline_patch  # noqa: E402
from compile_snippet import derive_unit_command, load_database, preset_tree  # noqa: E402
from inline_set import HostImage  # noqa: E402

BUILD = preset_tree(ROOT)
UNITS = ("src/agent/trap_gateway.cpp", "src/agent/patch_service.cpp", "src/agent/got_site.cpp")


def listing(lines: list[str]) -> str:
    return "\n".join(lines) + "\n"


class Normalizing(unittest.TestCase):
    """_instructions on objdump text written here."""

    def setUp(self) -> None:
        self.image = HostImage.__new__(HostImage)
        self.image.by_name = {}

    def test_padding_is_left_out_and_a_local_branch_is_compared_by_its_target(self) -> None:
        host = listing([
            "   10:\ttest   %rdi,%rdi",
            "   13:\tje     20 <f+0x10>",
            "   15:\tnop",
            "   16:\tmov    %rdi,%rax",
            "   19:\tret",
            "   20:\txor    %eax,%eax",
            "   22:\tret",
        ])
        built = listing([
            "    0:\ttest   %rdi,%rdi",
            "    3:\tje     18 <f+0x18>",
            "    5:\tnopl   0x0(%rax,%rax,1)",
            "    a:\tmov    %rdi,%rax",
            "    d:\tret",
            "    e:\tdata16 cs nopw 0x0(%rax,%rax,1)",
            "   18:\txor    %eax,%eax",
            "   1a:\tret",
        ])
        self.assertEqual(inline_patch._instructions(self.image, host),
                         inline_patch._instructions(self.image, built))

    def test_a_cold_part_is_in_the_unlikely_section(self) -> None:
        self.assertEqual(inline_patch.text_section("f.cold"), ".text.unlikely.f")
        self.assertEqual(inline_patch.text_section("f"), ".text.f")


@unittest.skipUnless((BUILD / "qt_runtime_cube").exists(), "this build tree has no host")
class BuildReproducesItsHost(unittest.TestCase):
    """Every function of the units that the build's own host has reproduces."""

    def test_the_units_reproduce_every_function_the_host_has(self) -> None:
        image = HostImage(BUILD / "qt_runtime_cube")
        entries = load_database(BUILD / "compile_commands.json")
        failures = []
        with tempfile.TemporaryDirectory(prefix="qtra-reproduction-") as scratch:
            for unit in UNITS:
                entry = next(e for e in entries if e.file.resolve() == (ROOT / unit).resolve()
                             and e.output and "qt_runtime_cube.dir" in e.output)
                obj = Path(scratch) / (Path(unit).stem + ".o")
                subprocess.run(derive_unit_command(entry, "compile", obj,
                                                   extra=["-ffunction-sections", "-fdata-sections", "-g0"]),
                               cwd=entry.directory, check=True)
                sections = {}
                for line in subprocess.run(["readelf", "-SW", str(obj)], capture_output=True, text=True,
                                           check=True).stdout.splitlines():
                    parts = line.replace("[", " [ ").split()
                    if len(parts) > 3 and parts[0] == "[" and parts[2] == "]":
                        sections[parts[1]] = parts[3]
                for line in subprocess.run(["readelf", "-sW", str(obj)], capture_output=True, text=True,
                                           check=True).stdout.splitlines():
                    parts = line.split()
                    if (len(parts) < 8 or parts[3] != "FUNC" or parts[4] == "WEAK"
                            or parts[6] in ("UND", "ABS")):
                        continue
                    hosts = [s for s in image.lookup(parts[7]) if s.kind == "FUNC"
                             and (not s.local or s.file == Path(unit).name)]
                    if not hosts:
                        continue
                    difference = inline_patch.reproduction_difference(image, hosts[0], obj,
                                                                      sections.get(parts[6]))
                    if difference is not None:
                        failures.append(f"{unit} {parts[7]}: {difference}")
        self.assertEqual(failures, [])


if __name__ == "__main__":
    unittest.main()
