"""Read the sections and symbols of an ELF file from its bytes, and find where
a defined symbol's bytes are in the file.

The module reads 64-bit little-endian ELF files. Tools use it to read or write
an object's bytes in a module or host file without loading the file: the join
records of the interface record (tools/module_interface.py) and the delivery
of a host change. It reads the file's own tables, and it does not map or run
the file.
"""

from __future__ import annotations

import os
import struct
import sys
from contextlib import contextmanager
from dataclasses import dataclass
from pathlib import Path
from typing import Callable, Iterable, Iterator

# When this file runs as a script, it registers itself as the module elf_file,
# so a module that imports elf_file gets this module and its classes, not a
# second copy.
if __name__ == "__main__":
    sys.modules.setdefault("elf_file", sys.modules[__name__])

SHT_SYMTAB = 2
SHT_RELA = 4
SHT_NOBITS = 8
SHT_DYNSYM = 11
SHT_RELR = 19
SHF_WRITE = 0x1  # the program writes the section
SHF_ALLOC = 0x2  # the loader maps the section
SHF_EXECINSTR = 0x4  # the section holds instructions
SHF_MERGE = 0x10  # the linker may merge equal entries of entry_size bytes
SHF_STRINGS = 0x20  # the entries are zero-terminated strings
PT_LOAD = 1
PT_NOTE = 4
R_X86_64_RELATIVE = 8
SHN_UNDEF = 0  # the section index of an undefined symbol
SHN_ABS = 0xFFF1  # the section index of an absolute symbol, such as a FILE symbol
# The names that readelf prints for a symbol's type and binding. The tools
# compare symbols by these names.
SYMBOL_TYPES = {0: "NOTYPE", 1: "OBJECT", 2: "FUNC", 3: "SECTION", 4: "FILE", 5: "COMMON", 6: "TLS",
                10: "IFUNC"}
SYMBOL_BINDINGS = {0: "LOCAL", 1: "GLOBAL", 2: "WEAK", 10: "UNIQUE"}
# The x86-64 relocation types, by number, with the names readelf prints.
RELOCATION_TYPES = {
    0: "NONE", 1: "64", 2: "PC32", 3: "GOT32", 4: "PLT32", 5: "COPY", 6: "GLOB_DAT", 7: "JUMP_SLOT",
    8: "RELATIVE", 9: "GOTPCREL", 10: "32", 11: "32S", 12: "16", 13: "PC16", 14: "8", 15: "PC8",
    16: "DTPMOD64", 17: "DTPOFF64", 18: "TPOFF64", 19: "TLSGD", 20: "TLSLD", 21: "DTPOFF32", 22: "GOTTPOFF",
    23: "TPOFF32", 24: "PC64", 25: "GOTOFF64", 26: "GOTPC32", 27: "GOT64", 28: "GOTPCREL64", 29: "GOTPC64",
    30: "GOTPLT64", 31: "PLTOFF64", 32: "SIZE32", 33: "SIZE64", 34: "GOTPC32_TLSDESC", 35: "TLSDESC_CALL",
    36: "TLSDESC", 37: "IRELATIVE", 38: "RELATIVE64", 41: "GOTPCRELX", 42: "REX_GOTPCRELX",
    43: "CODE_4_GOTPCRELX", 44: "CODE_4_GOTTPOFF", 45: "CODE_4_GOTPC32_TLSDESC",
}


class ElfError(RuntimeError):
    pass


class MappingChanged(ElfError):
    pass


@dataclass(frozen=True)
class PinnedMapping:
    # Use `file` for every ELF read, binutils included, and the original
    # pathname only to find other build inputs. `file` is valid until the
    # pinned_mapping block ends.
    file: Path
    ranges: tuple[tuple[int, int], ...]
    device: int
    inode: int


@contextmanager
def pinned_mapping(pid: int, path: Path, *, addresses: Iterable[int]) -> Iterator[PinnedMapping]:
    """Keep the file mapped by process `pid` at the reported addresses open for
    the whole verification, and yield a PinnedMapping for it.

    Opening the pathname after reading /proc/<pid>/maps could open a
    replacement inode, so the file is opened first, and the device and inode
    of the open descriptor are compared with the mappings. Each mapped range is
    checked on its own, because the interval between an object's first and
    last mapping can contain gaps. MappingChanged is raised when the end of the
    block finds the file's modification time or size changed.
    """
    with Path(path).open('rb') as opened:
        before = os.fstat(opened.fileno())
        device = (os.major(before.st_dev), os.minor(before.st_dev))
        addresses = tuple(addresses)
        expected_path = str(Path(path).resolve())
        ranges = []
        with open(f'/proc/{pid}/maps') as maps:
            for line in maps:
                span, _, _, dev, ino, *names = line.split(maxsplit=5)
                same_file = int(ino) == before.st_ino and tuple(int(v, 16) for v in dev.split(':')) == device
                if not addresses and not same_file and names:
                    # Without an address from the module, two inodes mapped
                    # from this pathname would leave the module's generation
                    # ambiguous, so the function refuses.
                    mapped_name = names[0].rstrip('\n').removesuffix(' (deleted)')
                    if mapped_name == expected_path:
                        raise ElfError(f'{path} also refers to another mapped inode in process {pid}')
                if same_file:
                    start, end = span.split('-')
                    ranges.append((int(start, 16), int(end, 16)))
        if not ranges:
            raise ElfError(f'{path} is not the inode mapped in process {pid}')
        for address in addresses:
            if not any(start <= address < end for start, end in ranges):
                raise ElfError(f'process {pid} does not map {path} at reported address {address:#x}')
        try:
            yield PinnedMapping(Path(f"/proc/{os.getpid()}/fd/{opened.fileno()}"), tuple(ranges),
                                before.st_dev, before.st_ino)
        finally:
            after = os.fstat(opened.fileno())
            if (after.st_mtime_ns, after.st_size) != (before.st_mtime_ns, before.st_size):
                raise MappingChanged(f"{path} changed in place while its image was being verified")


@dataclass(frozen=True)
class Section:
    index: int
    name: str
    type: int
    flags: int
    address: int
    offset: int
    size: int
    link: int
    entry_size: int
    info: int = 0
    alignment: int = 0


@dataclass(frozen=True)
class Symbol:
    name: str
    value: int
    size: int
    section: int  # the section index, or SHN_UNDEF, SHN_ABS and the other special indexes
    table: str  # ".symtab" or ".dynsym"
    info: int = 0  # st_info: the type in the low four bits, the binding in the high four
    other: int = 0  # st_other: the visibility in the low two bits

    @property
    def kind(self) -> str:
        """The type as readelf prints it: FUNC, OBJECT, TLS, FILE and so on."""
        return SYMBOL_TYPES.get(self.info & 0xF, f"type {self.info & 0xF}")

    @property
    def binding(self) -> str:
        """The binding as readelf prints it: LOCAL, GLOBAL, WEAK or UNIQUE."""
        return SYMBOL_BINDINGS.get(self.info >> 4, f"binding {self.info >> 4}")


@dataclass(frozen=True)
class Relocation:
    table: str  # the relocation section, such as ".rela.dyn", ".rela.plt", ".rela.text" or ".relr.dyn"
    applies_to: int  # the index of the section relocated by the table (sh_info), 0 for a linked file's tables
    offset: int  # r_offset: the relocated word's address in a linked file, its offset in its section in an object
    type: int
    symbol: Symbol | None  # None when the relocation does not refer to a symbol
    symbol_name: str  # as readelf prints it: a section symbol's section name, "" without a symbol
    addend: int  # for a packed relative relocation, the address held by the word in the file

    @property
    def type_name(self) -> str:
        """The type as readelf prints it, such as R_X86_64_GLOB_DAT."""
        return "R_X86_64_" + RELOCATION_TYPES.get(self.type, str(self.type))


@dataclass(frozen=True)
class ProgramHeader:
    type: int
    flags: int
    offset: int
    address: int  # p_vaddr
    physical_address: int
    file_size: int
    memory_size: int
    alignment: int


def _check_header(data: bytes) -> None:
    if data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
        raise ElfError("not a 64-bit little-endian ELF file")


def sections(data: bytes) -> list[Section]:
    """Return the section headers, with their names."""
    _check_header(data)
    header_offset, = struct.unpack_from("<Q", data, 0x28)
    entry_size, count, names_index = struct.unpack_from("<HHH", data, 0x3A)
    raw = [struct.unpack_from("<IIQQQQIIQQ", data, header_offset + i * entry_size) for i in range(count)]
    names_at = raw[names_index][4] if names_index < count else 0
    found = []
    for index, (name, kind, flags, address, offset, size, link, info, alignment, entry) in enumerate(raw):
        end = data.index(b"\0", names_at + name) if names_at else names_at
        found.append(Section(index, data[names_at + name:end].decode("ascii", "replace") if names_at else "",
                             kind, flags, address, offset, size, link, entry, info, alignment))
    return found


def _entries(data: bytes, table: list[Section], symtab: Section) -> Iterator[Symbol]:
    """Yield the entries of one symbol table in table order, without the null
    entry at index 0."""
    strings = table[symtab.link]
    label = ".symtab" if symtab.type == SHT_SYMTAB else ".dynsym"
    for index in range(1, symtab.size // symtab.entry_size):
        name_at, info, other, section, value, size = struct.unpack_from(
            "<IBBHQQ", data, symtab.offset + index * symtab.entry_size)
        start = strings.offset + name_at
        name = data[start:data.index(b"\0", start)].decode("ascii", "replace")
        yield Symbol(name, value, size, section, label, info, other)


def table_symbols(data: bytes, table_name: str) -> list[Symbol]:
    """Return every entry of the symbol table `table_name` (".symtab" or
    ".dynsym") in table order, without the null entry: undefined symbols,
    absolute symbols and FILE symbols are included. A file without that table
    returns an empty list."""
    kind = {".symtab": SHT_SYMTAB, ".dynsym": SHT_DYNSYM}[table_name]
    table = sections(data)
    return [symbol for symtab in table if symtab.type == kind and symtab.entry_size
            for symbol in _entries(data, table, symtab)]


def symbols(data: bytes, wanted: Callable[[str], bool] = lambda _name: True) -> Iterator[Symbol]:
    """Yield the symbols of .symtab and .dynsym that are defined in a section
    of the file and whose names are accepted by `wanted`."""
    table = sections(data)
    for symtab in (s for s in table if s.type in (SHT_SYMTAB, SHT_DYNSYM) and s.entry_size):
        for symbol in _entries(data, table, symtab):
            if symbol.section != SHN_UNDEF and symbol.section < len(table) and wanted(symbol.name):
                yield symbol


def file_offset(data: bytes, symbol: Symbol) -> int:
    """Return the file offset of a defined symbol's first byte. A symbol in a
    section that has no bytes in the file (.bss) is refused with ElfError: its
    value is created at load time, so a write into the file would not reach
    it."""
    section = sections(data)[symbol.section]
    if section.type == SHT_NOBITS:
        raise ElfError(f"{symbol.name} is in {section.name or 'a section'} that does not have bytes in the file: "
                       "its value is made at load time")
    return section.offset + symbol.value - section.address


def program_headers(data: bytes) -> list[ProgramHeader]:
    """Return the program headers in table order. An object file has none."""
    _check_header(data)
    table_offset, = struct.unpack_from("<Q", data, 0x20)
    entry_size, count = struct.unpack_from("<HH", data, 0x36)
    return [ProgramHeader(*struct.unpack_from("<IIQQQQQQ", data, table_offset + i * entry_size))
            for i in range(count)]


def _relr_addresses(raw: bytes) -> Iterator[int]:
    """Yield the addresses relocated by a packed relative relocation table. An
    even entry is an address, and it sets the base to the word after it. Bit n
    of an odd entry, for n from 1 to 63, relocates the word n - 1 words after
    the base, and the entry then moves the base 63 words on."""
    where = 0
    for entry, in struct.iter_unpack("<Q", raw):
        if not entry & 1:
            yield entry
            where = entry + 8
        else:
            bits = entry >> 1
            for word in range(63):
                if bits >> word & 1:
                    yield where + word * 8
            where += 63 * 8


def _word_at(data: bytes, table: list[Section], address: int) -> int:
    """Return the eight-byte word stored in the file at a linked address."""
    for section in table:
        if (section.flags & SHF_ALLOC and section.type != SHT_NOBITS
                and section.address <= address < section.address + section.size):
            return struct.unpack_from("<Q", data, section.offset + address - section.address)[0]
    raise ElfError(f"no section of the file holds the address {address:#x}")


def _rela_entries(data: bytes, section: Section) -> Iterator[tuple[int, int, int, int]]:
    """Yield each entry of an SHT_RELA table as (offset, symbol index, type,
    addend)."""
    end = section.offset + section.size
    for offset, info, addend in struct.iter_unpack("<QQq", data[section.offset:end - (end - section.offset) % 24]):
        yield offset, info >> 32, info & 0xFFFFFFFF, addend


# The relocation types written into DWARF sections, with the number of bytes
# each writes: the symbol's value plus the addend.
_DEBUG_RELOCATION_SIZES = {1: 8, 10: 4, 11: 4, 17: 8, 21: 4}   # 64, 32, 32S, DTPOFF64, DTPOFF32


def relocated_debug_sections(data: bytes) -> bytes:
    """Return the file's bytes with the relocations of its debug sections
    (.debug_*) applied, so that a DWARF reader can read those sections without
    relocating them. An object file's DWARF refers to strings, other debug
    sections and code through these relocations. A linked file has none, and
    its bytes are returned unchanged. A relocation of another type raises
    ElfError."""
    table = sections(data)
    debug = [s for s in table if s.type == SHT_RELA and s.entry_size and 0 < s.info < len(table)
             and table[s.info].name.startswith(".debug")]
    if not debug:
        return data
    patched = bytearray(data)
    values: dict[int, list[int]] = {}
    for section in debug:
        if section.link not in values:
            linked = table[section.link]
            values[section.link] = [0, *(symbol.value for symbol in _entries(data, table, linked))]
        known = values[section.link]
        target = table[section.info]
        for offset, index, kind, addend in _rela_entries(data, section):
            size = _DEBUG_RELOCATION_SIZES.get(kind)
            if size is None:
                raise ElfError(f"{section.name} has a relocation of type {RELOCATION_TYPES.get(kind, kind)}, "
                               "which is not applied to debug sections")
            value = (known[index] if index < len(known) else 0) + addend
            struct.pack_into("<Q" if size == 8 else "<I", patched, target.offset + offset,
                             value & (0xFFFFFFFFFFFFFFFF if size == 8 else 0xFFFFFFFF))
    return bytes(patched)


def relocations(data: bytes) -> list[Relocation]:
    """Return the relocations of every SHT_RELA and SHT_RELR table, table by
    table in file order. A packed relative relocation (SHT_RELR) is returned as
    an R_X86_64_RELATIVE relocation whose addend is the address held by the
    word in the file, since the table keeps its addends there."""
    table = sections(data)
    symbol_tables: dict[int, list[Symbol | None]] = {}
    found = []
    for section in table:
        if section.type == SHT_RELA and section.entry_size:
            entries = symbol_tables.get(section.link)
            if entries is None:
                linked = table[section.link] if 0 < section.link < len(table) else None
                entries = ([None, *_entries(data, table, linked)]
                           if linked is not None and linked.type in (SHT_SYMTAB, SHT_DYNSYM) and linked.entry_size
                           else [None])
                symbol_tables[section.link] = entries
            for offset, index, kind, addend in _rela_entries(data, section):
                symbol = entries[index] if 0 < index < len(entries) else None
                name = ""
                if symbol is not None:
                    name = (table[symbol.section].name if symbol.kind == "SECTION" and symbol.section < len(table)
                            else symbol.name)
                found.append(Relocation(section.name, section.info, offset, kind, symbol, name, addend))
        elif section.type == SHT_RELR:
            for address in _relr_addresses(section_contents(data, section)):
                found.append(Relocation(section.name, 0, address, R_X86_64_RELATIVE, None, "",
                                        _word_at(data, table, address)))
    return found


def section_contents(data: bytes, section: Section) -> bytes:
    if section.type == SHT_NOBITS:
        return b""
    if section.offset + section.size > len(data):
        raise ElfError(f"{section.name} extends past the end of the file")
    return data[section.offset:section.offset + section.size]


def compare_sections(original: bytes, replay: bytes) -> list[dict]:
    """Compare the sections of `original` and `replay` by name, layout and file
    bytes. Sections are matched by name and occurrence, and their index and
    file offset are not compared, so a section that only moved is not reported
    as changed."""
    def indexed(data: bytes) -> tuple[list[Section], dict[tuple[str, int], Section]]:
        entries = sections(data)
        counts: dict[str, int] = {}
        by_name = {}
        for entry in entries:
            if entry.index:
                occurrence = counts.get(entry.name, 0)
                counts[entry.name] = occurrence + 1
                by_name[entry.name, occurrence] = entry
        return entries, by_name

    a, a_by_name = indexed(original)
    b, b_by_name = indexed(replay)
    report = []
    # SHT_RELA and SHT_REL store the relocated section's index in sh_info.
    def info(entry: Section, entries: list[Section]) -> str | int:
        return entries[entry.info].name if entry.type in (4, 9) else entry.info

    for key in sorted(a_by_name.keys() | b_by_name.keys()):
        first, second = a_by_name.get(key), b_by_name.get(key)
        differences = []
        if first is None:
            differences.append("added in replay")
        elif second is None:
            differences.append("missing from replay")
        else:
            for field in ("type", "flags", "address", "size", "alignment", "entry_size"):
                if getattr(first, field) != getattr(second, field):
                    differences.append(field)
            if a[first.link].name != b[second.link].name:
                differences.append("linked section")
            if info(first, a) != info(second, b):
                differences.append("section info")
            if section_contents(original, first) != section_contents(replay, second):
                differences.append("bytes")
        report.append({"section": key[0], "occurrence": key[1],
                       "allocated": any(s and s.flags & SHF_ALLOC for s in (first, second)),
                       "relocatesAllocated": any(s and s.type in (4, 9) and table[s.info].flags & SHF_ALLOC
                                                 for s, table in ((first, a), (second, b))),
                       "differences": differences})
    return report


def read(path: Path) -> bytes:
    return Path(path).read_bytes()
