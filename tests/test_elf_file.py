"""tools/elf_file.py reads relocations, program headers and the build id the
way readelf shows them.

The tools read these through elf_file and do not parse readelf's text. readelf
is used here as an independent reading of the same files: every relocation,
LOAD segment and build id must agree with it. readelf shortens long symbol and
section names in its relocation listing, so a name only has to begin with the
name readelf prints; the object test checks that the relocations of a section
with such a long name are still found.
"""
from __future__ import annotations

import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import analyze_coverage  # noqa: E402
import elf_file  # noqa: E402
import inline_patch  # noqa: E402
from read_build_id import read_build_id  # noqa: E402

BUILD = Path(os.environ.get("RUNTIME_AGENT_TEST_BUILD_DIR", ROOT / "build" / "release"))
HOST = BUILD / "qt_runtime_cube"
PACKED = BUILD / "librelr_words.so"
RELOCATION_LINE = re.compile(r"^([0-9a-f]{16})\s+[0-9a-f]{16}\s+(R_X86_64_\w+)\s+(?:[0-9a-f]{16}\s+(\S+)\s+([+-])\s+([0-9a-f]+)|([0-9a-f]+))?\s*$")


def readelf(*arguments: str) -> str:
    return subprocess.run(["readelf", *arguments], capture_output=True, text=True, check=True).stdout


def listed_relocations(path: Path) -> dict[str, list[tuple[int, str, str, int]]]:
    """Return the RELA entries of readelf -rW by table: offset, type, the
    symbol name as printed (without a version), and the addend."""
    tables: dict[str, list[tuple[int, str, str, int]]] = {}
    current = None
    for line in readelf("-rW", str(path)).splitlines():
        header = re.match(r"Relocation section '([^']+)'", line)
        if header:
            current = tables.setdefault(header.group(1), []) if header.group(1).startswith(".rela") else None
            continue
        found = RELOCATION_LINE.match(line.strip())
        if current is None or not found:
            continue
        offset, kind, name, sign, magnitude, plain = found.groups()
        addend = int(magnitude, 16) * (-1 if sign == "-" else 1) if name is not None else int(plain or "0", 16)
        current.append((int(offset, 16), kind, (name or "").split("@")[0], addend))
    return tables


@unittest.skipUnless(shutil.which("readelf"), "readelf is not installed")
@unittest.skipUnless(HOST.exists() and PACKED.exists(), f"this build has no host or librelr_words.so at {BUILD}")
class LinkedFiles(unittest.TestCase):
    def test_every_rela_entry_is_read_as_readelf_shows_it(self) -> None:
        for path in (HOST, PACKED):
            with self.subTest(file=path.name):
                read = elf_file.relocations(elf_file.read(path))
                for table, listed in listed_relocations(path).items():
                    mine = [r for r in read if r.table == table]
                    self.assertEqual(len(mine), len(listed), table)
                    for relocation, (offset, kind, name, addend) in zip(mine, listed):
                        self.assertEqual((relocation.offset, relocation.type_name, relocation.addend),
                                         (offset, kind, addend), table)
                        self.assertTrue(relocation.symbol_name.startswith(name), (relocation.symbol_name, name))

    def test_packed_relative_relocations_are_the_words_readelf_lists(self) -> None:
        data = elf_file.read(PACKED)
        packed = [r for r in elf_file.relocations(data) if r.table == ".relr.dyn"]
        listing = readelf("-rW", str(PACKED))
        listed = sorted({int(address, 16) for address in
                         re.findall(r"^\s*([0-9a-f]{16})\s*$", listing[listing.index(".relr.dyn"):], re.M)})
        self.assertEqual(sorted(r.offset for r in packed), listed)
        self.assertTrue(packed)
        sections = elf_file.sections(data)
        for relocation in packed:
            self.assertEqual(relocation.type_name, "R_X86_64_RELATIVE")
            holder = next(s for s in sections if s.flags & elf_file.SHF_ALLOC and s.type != elf_file.SHT_NOBITS
                          and s.address <= relocation.offset < s.address + s.size)
            at = holder.offset + relocation.offset - holder.address
            self.assertEqual(relocation.addend, int.from_bytes(data[at:at + 8], "little"))

    def test_the_load_segments_are_the_ones_readelf_lists(self) -> None:
        for path in (HOST, PACKED):
            with self.subTest(file=path.name):
                listed = [(int(parts[2], 16), int(parts[5], 16)) for parts in
                          (line.split() for line in readelf("-lW", str(path)).splitlines()) if parts[:1] == ["LOAD"]]
                read = [(h.address, h.memory_size) for h in elf_file.program_headers(elf_file.read(path))
                        if h.type == elf_file.PT_LOAD]
                self.assertEqual(read, listed)
                self.assertTrue(read)

    def test_the_build_id_is_the_one_readelf_shows(self) -> None:
        shown = re.search(r"Build ID: ([0-9a-f]+)", readelf("-n", str(HOST))).group(1)
        self.assertEqual(read_build_id(HOST), shown)
        self.assertEqual(analyze_coverage.build_id(HOST), shown)

    def test_a_file_that_is_not_elf_has_no_build_id(self) -> None:
        self.assertIsNone(analyze_coverage.build_id(Path(__file__)))


@unittest.skipUnless(shutil.which("readelf") and shutil.which("c++"), "readelf or c++ is not installed")
class LongSectionNames(unittest.TestCase):
    def test_the_relocations_of_a_section_with_a_long_name_are_read(self) -> None:
        # A function template instantiated over a long type gets a section of
        # its own (-ffunction-sections) whose name is longer than readelf's
        # relocation listing prints.
        source = ("template <class T> struct "
                  + "A" * 400 + " { static int* f(); };\n"
                  "int g;\n"
                  "template <class T> int* " + "A" * 400 + "<T>::f() { return &g; }\n"
                  "template struct " + "A" * 400 + "<int>;\n")
        with tempfile.TemporaryDirectory() as tmp:
            unit, obj = Path(tmp) / "long.cpp", Path(tmp) / "long.o"
            unit.write_text(source)
            subprocess.run(["c++", "-c", "-O1", "-fPIC", "-ffunction-sections", str(unit), "-o", str(obj)],
                           check=True)
            data = elf_file.read(obj)
            sections = elf_file.sections(data)
            longest = max((s for s in sections if s.name.startswith(".text.")), key=lambda s: len(s.name))
            self.assertGreater(len(longest.name), 400)
            listing = readelf("-rW", str(obj))
            self.assertNotIn(f"'.rela{longest.name}'", listing, "readelf printed the whole name")
            read = [r for r in elf_file.relocations(data) if r.applies_to == longest.index]
            self.assertTrue(read, "the long section's relocations were not read")
            self.assertIn("g", {r.symbol_name for r in read})
            self.assertTrue(inline_patch.object_file(obj).relocations.get(longest.index))


if __name__ == "__main__":
    unittest.main()
