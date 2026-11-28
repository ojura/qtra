"""Compare the ELF reader with readelf on relocations, LOAD segments and build IDs.

The relocation listing may abbreviate names. Its file offsets identify the
tables, and its symbol indexes identify each target: the full symbol name or,
for a section symbol, the section index.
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
from compile_snippet import preset_tree  # noqa: E402
from read_build_id import read_build_id  # noqa: E402

BUILD = Path(os.environ.get("RUNTIME_AGENT_TEST_BUILD_DIR", preset_tree(ROOT)))
HOST = BUILD / "qt_runtime_cube"
PACKED = BUILD / "librelr_words.so"
RELOCATION_LINE = re.compile(r"^([0-9a-f]{16})\s+([0-9a-f]{16})\s+(R_X86_64_\w+)\s+"
                             r"(?:[0-9a-f]{16}\s+\S+\s+([+-])\s+([0-9a-f]+)|(-?[0-9a-f]+))?\s*$")


def readelf(*arguments: str) -> str:
    return subprocess.check_output(["readelf", *arguments], text=True, env={**os.environ, "LC_ALL": "C"})


def listed_relocations(path: Path) -> list[tuple[int, int, str, str | int, int]]:
    """Return each RELA entry: relocated section index, offset, type, target and addend."""
    sections = {int(m[1]): m[2].split() for line in readelf("-SW", str(path)).splitlines()
                if (m := re.match(r"\s*\[\s*(\d+)\]\s+(.*)", line))}
    # Off identifies the table in readelf -rW. The last three columns are Lk
    # (symbol table index), Inf (relocated section index), and alignment.
    rela = {int(s[3], 16): (int(s[-2]), sections[int(s[-3])][0]) for s in sections.values() if s[1] == "RELA"}
    symbols = {}
    for line in readelf("-sW", str(path)).splitlines():
        if m := re.match(r"Symbol table '([^']+)'", line):
            table = m[1]
        elif m := re.match(r"\s*(\d+):", line):
            fields = line.split(maxsplit=7)
            name = fields[7] if len(fields) == 8 else ""
            if table == ".dynsym":
                name = name.partition("@")[0]
            symbols[table, int(m[1])] = int(fields[6]) if fields[3] == "SECTION" else name

    entries = []
    current = None
    for line in readelf("-rW", str(path)).splitlines():
        if m := re.match(r"Relocation section '.*' at offset (0x[0-9a-f]+)", line):
            current = rela.get(int(m[1], 16))
        elif current and (found := RELOCATION_LINE.match(line.strip())):
            offset, info, kind, sign, magnitude, plain = found.groups()
            index = int(info, 16) >> 32
            target = symbols[current[1], index] if index else ""
            addend = int(magnitude, 16) * (-1 if sign == "-" else 1) if sign else int(plain or "0", 16)
            entries.append((current[0], int(offset, 16), kind, target, addend))
    return entries


@unittest.skipUnless(shutil.which("readelf"), "readelf is not installed")
@unittest.skipUnless(HOST.exists() and PACKED.exists(), f"this build has no host or librelr_words.so at {BUILD}")
class LinkedFiles(unittest.TestCase):
    def test_every_rela_entry_is_read_as_readelf_shows_it(self) -> None:
        for path in (HOST, PACKED):
            with self.subTest(file=path.name):
                data = elf_file.read(path)
                rela = {s.name for s in elf_file.sections(data) if s.type == elf_file.SHT_RELA}
                rows = []
                for r in elf_file.relocations(data):
                    if r.table in rela:
                        target = r.symbol.section if r.symbol and r.symbol.kind == "SECTION" else r.symbol_name
                        rows.append((r.applies_to, r.offset, r.type_name, target, r.addend))
                self.assertEqual(rows, listed_relocations(path))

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
class ObjectFiles(unittest.TestCase):
    def test_the_relocations_of_a_section_with_a_long_name_are_read(self) -> None:
        # Exercise a long section name and two distinct symbol names that
        # have the same first 400 characters.
        cls = "A" * 400
        first, second = ("g" * 400 + suffix for suffix in ("_first", "_second"))
        source = (f"template <class T> struct {cls} {{ static int* f(bool); }};\n"
                  f'extern "C" {{ int {first}, {second}; }}\n'
                  f"template <class T> int* {cls}<T>::f(bool b) {{ return b ? &{first} : &{second}; }}\n"
                  f"template struct {cls}<int>;\n")
        with tempfile.TemporaryDirectory() as tmp:
            unit, obj = Path(tmp) / "long.cpp", Path(tmp) / "long.o"
            unit.write_text(source)
            subprocess.run(["c++", "-c", "-O1", "-fPIC", "-ffunction-sections", str(unit), "-o", str(obj)],
                           check=True)
            data = elf_file.read(obj)
            sections = elf_file.sections(data)
            longest = max((s for s in sections if s.name.startswith(".text.")), key=lambda s: len(s.name))
            self.assertGreater(len(longest.name), 400)
            read = [r for r in elf_file.relocations(data) if r.applies_to == longest.index]
            self.assertEqual({r.symbol_name for r in read}, {first, second})
            self.assertEqual([(r.applies_to, r.offset, r.type_name, r.symbol_name, r.addend) for r in read],
                             [row for row in listed_relocations(obj) if row[0] == longest.index])
            self.assertTrue(inline_patch.object_file(obj).relocations.get(longest.index))

    def test_same_named_sections_keep_their_own_relocations(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            source, obj = Path(tmp) / "same.s", Path(tmp) / "same.o"
            source.write_text('.section values,"aw",@progbits,unique,1\n.quad first\n'
                              '.section values,"aw",@progbits,unique,2\n.quad second\n')
            subprocess.run(["c++", "-c", str(source), "-o", str(obj)], check=True)
            data = elf_file.read(obj)
            a, b = [s.index for s in elf_file.sections(data) if s.name == "values"]
            self.assertEqual([(r.applies_to, r.offset, r.symbol_name) for r in elf_file.relocations(data)],
                             [(a, 0, "first"), (b, 0, "second")])
            self.assertEqual(set(inline_patch.object_file(obj).relocations), {a, b})


if __name__ == "__main__":
    unittest.main()
