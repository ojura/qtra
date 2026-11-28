"""Read ELF files for build identification, object comparison and delivery.

Image owns the file bytes and the tables read from them. Relocation arithmetic
is for x86-64; identifying a build supports either ELF class and byte order.
"""

from __future__ import annotations

import os
import struct
import sys
from contextlib import contextmanager
from dataclasses import dataclass
from functools import cached_property
from io import BytesIO
from pathlib import Path
from typing import Callable, Iterable, Iterator

from elftools.elf import enums
from elftools.elf.constants import SHN_INDICES, SH_FLAGS
from elftools.elf.elffile import ELFFile
from elftools.elf.notes import iter_notes
from elftools.elf.relocation import RelrRelocationSection

# When this file runs as a script, it registers itself as the module elf_file,
# so a module that imports elf_file gets this module and its classes, not a
# second copy.
if __name__ == "__main__":
    sys.modules.setdefault("elf_file", sys.modules[__name__])

SHT_NULL, SHT_SYMTAB, SHT_STRTAB, SHT_RELA, SHT_NOBITS, SHT_REL, SHT_DYNSYM, SHT_SYMTAB_SHNDX, SHT_RELR = (
    enums.ENUM_SH_TYPE_BASE[name] for name in ("SHT_NULL", "SHT_SYMTAB", "SHT_STRTAB", "SHT_RELA", "SHT_NOBITS",
                                              "SHT_REL", "SHT_DYNSYM", "SHT_SYMTAB_SHNDX", "SHT_RELR"))
SHF_WRITE, SHF_ALLOC, SHF_EXECINSTR = SH_FLAGS.SHF_WRITE, SH_FLAGS.SHF_ALLOC, SH_FLAGS.SHF_EXECINSTR
SHF_MERGE, SHF_STRINGS = SH_FLAGS.SHF_MERGE, SH_FLAGS.SHF_STRINGS
PT_LOAD, PT_NOTE = (enums.ENUM_P_TYPE_BASE[name] for name in ("PT_LOAD", "PT_NOTE"))
SHN_UNDEF, SHN_ABS = SHN_INDICES.SHN_UNDEF, SHN_INDICES.SHN_ABS

# Some x86-64 relocation names in the psABI are missing from pyelftools.
_X64_TYPES = {"R_X86_64_SIZE32": 32, "R_X86_64_SIZE64": 33, "R_X86_64_RELATIVE64": 38,
              "R_X86_64_GOTPCRELX": 41, "R_X86_64_CODE_4_GOTPCRELX": 43, "R_X86_64_CODE_4_GOTTPOFF": 44,
              "R_X86_64_CODE_4_GOTPC32_TLSDESC": 45} | enums.ENUM_RELOC_TYPE_x64
_X64_NAMES = {value: name for name, value in _X64_TYPES.items() if isinstance(value, int)}
R_X86_64_RELATIVE = _X64_TYPES["R_X86_64_RELATIVE"]

# Number of bytes occupied by the field at r_offset, from the AMD64 psABI.
# COPY has a symbol-dependent size; TLSDESC_CALL marks code, not a data field.
_WIDTHS = {"R_X86_64_" + name: width for width, names in (
    (1, "8 PC8"), (2, "16 PC16"),
    (4, "32 32S PC32 PLT32 GOT32 GOTPCREL TLSGD TLSLD DTPOFF32 GOTTPOFF TPOFF32 GOTPC32 SIZE32 "
        "GOTPC32_TLSDESC GOTPCRELX REX_GOTPCRELX CODE_4_GOTPCRELX CODE_4_GOTTPOFF CODE_4_GOTPC32_TLSDESC"),
    (8, "64 PC64 GLOB_DAT JUMP_SLOT RELATIVE RELATIVE64 DTPMOD64 DTPOFF64 TPOFF64 GOTOFF64 GOT64 "
        "GOTPCREL64 GOTPC64 GOTPLT64 PLTOFF64 SIZE64 IRELATIVE"), (16, "TLSDESC"),
) for name in names.split()}
_RELA64 = struct.Struct("<QQq")


def relocation_width(type_name: str) -> int:
    try:
        return _WIDTHS[type_name]
    except KeyError:
        raise ElfError(f"{type_name} does not have a supported fixed field width") from None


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
    kind: str
    binding: str
    in_section: bool  # st_shndx identifies a section, possibly through SHT_SYMTAB_SHNDX


@dataclass(frozen=True)
class Relocation:
    table: str  # the relocation section, such as ".rela.dyn", ".rela.plt", ".rela.text" or ".relr.dyn"
    applies_to: int  # sh_info of a relocation section, or zero for a table read through PT_DYNAMIC
    offset: int  # r_offset: the relocated word's address in a linked file, its offset in its section in an object
    type: int
    symbol: Symbol | None  # None when the relocation does not refer to a symbol
    symbol_name: str  # as readelf prints it: a section symbol's section name, "" without a symbol
    addend: int  # for a packed relative relocation, the address held by the word in the file

    @property
    def type_name(self) -> str:
        """The type as readelf prints it, such as R_X86_64_GLOB_DAT."""
        return _X64_NAMES.get(self.type, f"R_X86_64_{self.type}")

    @property
    def pointer_target(self) -> tuple[str | None, int] | None:
        """A load-base-relative pointer, or a symbol and its effective addend.
        A PLT slot can still refer to the loader's lazy resolver."""
        if self.type_name in ("R_X86_64_RELATIVE", "R_X86_64_RELATIVE64"):
            return None, self.addend
        if self.symbol_name and self.type_name in ("R_X86_64_64", "R_X86_64_GLOB_DAT"):
            return self.symbol_name, self.addend if self.type_name == "R_X86_64_64" else 0
        return None

    @property
    def link_address(self) -> int | None:
        """The pointer's link-time target in this image. Interposition and
        indirect function resolution take place at run time."""
        target = self.pointer_target
        if target is None:
            return None
        name, addend = target
        if name is None:
            return addend
        if self.symbol and (self.symbol.in_section or self.symbol.section == SHN_ABS) and self.symbol.kind != "IFUNC":
            return self.symbol.value + addend
        return None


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


@contextmanager
def _parsing(what: str):
    """Translate errors from the ELF library at the boundary of the reader."""
    try:
        yield
    except ElfError:
        raise
    except Exception as exc:
        raise ElfError(f"could not read {what}: {exc}") from exc


def _range(offset: int, size: int, limit: int, what: str) -> None:
    if offset < 0 or size < 0 or offset + size > limit:
        raise ElfError(f"{what} extends past its containing range ({offset:#x}+{size:#x}, size {limit:#x})")


def _number(value, names) -> int:
    return value if isinstance(value, int) else names[value]


_SECTION_TYPES = (enums.ENUM_SH_TYPE_AMD64 | enums.ENUM_SH_TYPE_ARM | enums.ENUM_SH_TYPE_MIPS
                  | enums.ENUM_SH_TYPE_RISCV)
_SEGMENT_TYPES = (enums.ENUM_P_TYPE_BASE | enums.ENUM_P_TYPE_ARM | enums.ENUM_P_TYPE_MIPS
                  | enums.ENUM_P_TYPE_AARCH64 | enums.ENUM_P_TYPE_RISCV)


class Image:
    """One ELF file. Cached tables belong to these bytes, not to a pathname."""

    def __init__(self, data: bytes) -> None:
        self.data = bytes(data)
        with _parsing("the ELF header"):
            self._elf = ELFFile(BytesIO(self.data))
            if not self._elf['e_shoff'] and (self._elf['e_shnum'] or self._elf['e_shstrndx']):
                raise ElfError("the file header refers to sections but does not locate their table")
            for label, count, offset, stride, record in (
                    ("section", self._elf.num_sections(), self._elf['e_shoff'], self._elf['e_shentsize'],
                     self._elf.structs.Elf_Shdr),
                    ("program", self._elf.num_segments(), self._elf['e_phoff'], self._elf['e_phentsize'],
                     self._elf.structs.Elf_Phdr)):
                if count:
                    if not offset or stride < record.sizeof():
                        raise ElfError(f"invalid {label} header table offset or entry size")
                    _range(offset, count * stride, len(self.data), f"the {label} header table")
            if self._elf.get_shstrndx() and self._elf.get_shstrndx() >= self._elf.num_sections():
                raise ElfError("the section-name string table index is outside the section table")
        self._symbol_tables: dict[int, list[Symbol | None]] = {}

    def _require_x64(self) -> None:
        if self._elf.elfclass != 64 or not self._elf.little_endian or self._elf['e_machine'] != 'EM_X86_64':
            raise ElfError("relocation interpretation requires a 64-bit little-endian x86-64 ELF file")

    @cached_property
    def sections(self) -> list[Section]:
        with _parsing("the ELF section headers"):
            strings_index = self._elf.get_shstrndx()
            if strings_index:
                strings = self._elf.get_section(strings_index)
                if strings['sh_type'] != 'SHT_STRTAB':
                    raise ElfError("the section names must refer to a string table")
                string_at, string_size = strings['sh_offset'], strings['sh_size']
                _range(string_at, string_size, len(self.data), "the section-name string table")
            found = []
            for i, s in enumerate(self._elf.iter_sections()):
                if strings_index:
                    self._check_string(s['sh_name'], string_at, string_size, "section name")
                found.append(Section(i, s.name if strings_index else '', _number(s['sh_type'], _SECTION_TYPES),
                                     s['sh_flags'], s['sh_addr'], s['sh_offset'], s['sh_size'], s['sh_link'],
                                     s['sh_entsize'], s['sh_info'], s['sh_addralign']))
        for s in found:
            if s.size and s.type not in (SHT_NULL, SHT_NOBITS):
                _range(s.offset, s.size, len(self.data), s.name or f"section {s.index}")
            if s.link >= len(found):
                raise ElfError(f"{s.name} refers outside the section table")
            if s.type in (SHT_RELA, SHT_REL) and s.size:
                if s.info >= len(found) or self._elf['e_type'] == 'ET_REL' and not s.info:
                    raise ElfError(f"{s.name} does not identify its target section")
                if found[s.link].type not in (SHT_SYMTAB, SHT_DYNSYM):
                    raise ElfError(f"{s.name} does not identify its symbol table")
        return found

    @cached_property
    def _segments(self):
        with _parsing("the ELF program headers"):
            result = list(self._elf.iter_segments())
        for seg in result:
            if seg['p_filesz']:
                _range(seg['p_offset'], seg['p_filesz'], len(self.data), str(seg['p_type']))
            if seg['p_type'] == 'PT_LOAD' and seg['p_filesz'] > seg['p_memsz']:
                raise ElfError("a PT_LOAD file extent is larger than its memory extent")
        return result

    @cached_property
    def program_headers(self) -> list[ProgramHeader]:
        return [ProgramHeader(_number(s['p_type'], _SEGMENT_TYPES), s['p_flags'], s['p_offset'], s['p_vaddr'],
                              s['p_paddr'], s['p_filesz'], s['p_memsz'], s['p_align']) for s in self._segments]

    @cached_property
    def _loads(self) -> list[ProgramHeader]:
        loads = sorted((h for h in self.program_headers if h.type == PT_LOAD and h.memory_size),
                       key=lambda h: h.address)
        if any(a.address + a.memory_size > b.address for a, b in zip(loads, loads[1:])):
            raise ElfError("overlapping PT_LOAD byte ranges make the load image ambiguous")
        return loads

    def _extents(self, address: int, length: int):
        """Yield (file offset or None for zero-fill, size) to the first gap."""
        if address < 0 or length < 0:
            raise ElfError("a load-image address and length must be nonnegative")
        end = address + length
        for seg in self._loads:
            if address < seg.address or address >= end:
                break
            if address >= seg.address + seg.memory_size:
                continue
            stored_end = min(end, seg.address + seg.file_size)
            if address < stored_end:
                yield seg.offset + address - seg.address, stored_end - address
                address = stored_end
            memory_end = min(end, seg.address + seg.memory_size)
            if address < memory_end:
                yield None, memory_end - address
                address = memory_end

    def virtual_bytes(self, address: int, length: int, *, partial: bool = False) -> bytes | None:
        """Read the initial PT_LOAD memory image, including bytes filled with
        zeros by the loader. A partial read can end at the first unmapped byte."""
        parts = [bytes(n) if at is None else self.data[at:at + n] for at, n in self._extents(address, length)]
        result = b''.join(parts)
        return result if len(result) == length or partial and result else None

    def _table_offset(self, address: int, size: int, what: str) -> int:
        spans = list(self._extents(address, size))
        if (not spans or any(at is None for at, _ in spans) or sum(n for _, n in spans) != size
                or any(a + n != b for (a, n), (b, _) in zip(spans, spans[1:]))):
            raise ElfError(f"{what} at {address:#x} is not a contiguous file-backed table of {size} bytes")
        return spans[0][0]

    def build_id(self) -> str | None:
        """Read a GNU build ID from a note segment or section in either ELF class."""
        def note_ranges():
            yield from ((s['p_offset'], s['p_filesz']) for s in self._segments if s['p_type'] == 'PT_NOTE')
            yield from ((s.offset, s.size) for s in self.sections if s.type == enums.ENUM_SH_TYPE_BASE['SHT_NOTE'])

        seen = set()
        with _parsing("ELF notes"):
            for offset, size in note_ranges():
                if (offset, size) in seen:
                    continue
                seen.add((offset, size))
                for note in iter_notes(self._elf, offset, size):
                    _range(note['n_offset'] - offset, note['n_size'], size, "ELF note")
                    if note['n_type'] == 'NT_GNU_BUILD_ID' and note['n_namesz'] == 4 and note['n_name'] == 'GNU':
                        if not note['n_descsz'] or len(note['n_descdata']) != note['n_descsz']:
                            raise ElfError("the GNU build ID descriptor is empty or incomplete")
                        return note['n_descdata'].hex()
        return None

    def _check_string(self, index: int, start: int, size: int, what: str) -> None:
        if index >= size or self.data.find(b'\0', start + index, start + size) == -1:
            raise ElfError(f"{what} is outside its string table or is not terminated")

    def _symbol(self, raw, table: str, number: int, string_offset: int, string_size: int, extended=None) -> Symbol:
        self._check_string(raw['st_name'], string_offset, string_size, f"{table} symbol {number}")
        idx = _number(raw['st_shndx'], enums.ENUM_ST_SHNDX)
        in_section = 0 < idx < SHN_INDICES.SHN_LORESERVE
        if idx == SHN_INDICES.SHN_XINDEX:
            if extended is None:
                raise ElfError(f"{table} symbol {number} needs a SHT_SYMTAB_SHNDX table")
            idx = extended.get_section_index(number)
            if idx == 0:
                raise ElfError(f"{table} symbol {number} has an empty extended section index")
            in_section = True
        if in_section and self.sections and idx >= len(self.sections):
            raise ElfError(f"{table} symbol {number} refers outside the section table")
        info = raw['st_info']
        # GNU ELF uses the OS-specific type and binding for IFUNC and UNIQUE.
        kind = str(info['type']).removeprefix('STT_'); binding = str(info['bind']).removeprefix('STB_')
        return Symbol(raw.name, raw['st_value'], raw['st_size'], idx, table,
                      'IFUNC' if kind in ('LOOS', 'GNU_IFUNC') else kind,
                      'UNIQUE' if binding in ('LOOS', 'GNU_UNIQUE') else binding, in_section)

    def _symbol_table(self, index: int) -> list[Symbol | None]:
        if index not in self._symbol_tables:
            sections = self.sections
            if not 0 < index < len(sections) or sections[index].type not in (SHT_SYMTAB, SHT_DYNSYM):
                raise ElfError(f"section {index} is not a symbol table")
            st = sections[index]
            strings = sections[st.link]
            if strings.type != SHT_STRTAB or st.entry_size != self._elf.structs.Elf_Sym.sizeof():
                raise ElfError(f"{st.name} has an invalid string table or entry size")
            n = st.size // st.entry_size
            if not n or n * st.entry_size != st.size:
                raise ElfError(f"{st.name} must contain complete symbol entries including the null entry")
            extended = [s for s in sections if s.type == SHT_SYMTAB_SHNDX and s.link == index]
            word_size = self._elf.structs.Elf_word('').sizeof()
            if len(extended) > 1 or any(s.size != word_size * n or s.entry_size != word_size for s in extended):
                raise ElfError(f"invalid extended section indexes for {st.name}")
            with _parsing(st.name):
                tab = self._elf.get_section(index)
                ext = self._elf.get_section(extended[0].index) if extended else None
                label = '.symtab' if st.type == SHT_SYMTAB else '.dynsym'
                self._symbol_tables[index] = [None, *(self._symbol(tab.get_symbol(i), label, i,
                                                                   strings.offset, strings.size, ext)
                                                       for i in range(1, n))]
        return self._symbol_tables[index]

    def table_symbols(self, name: str) -> list[Symbol]:
        kind = {'.symtab': SHT_SYMTAB, '.dynsym': SHT_DYNSYM}[name]
        return [entry for s in self.sections if s.type == kind for entry in self._symbol_table(s.index)[1:]]

    def _resolve_rela(self, at: int, info: int, addend: int, table: str, target: int,
                      symbol_at: Callable[[int], Symbol]) -> Relocation:
        index, kind = info >> 32, info & 0xffffffff
        symbol = symbol_at(index) if index else None
        name = symbol.name if symbol else ''
        if symbol and symbol.kind == 'SECTION':
            if not symbol.in_section or symbol.section >= len(self.sections):
                raise ElfError(f"{table}: a section symbol needs its section header")
            name = self.sections[symbol.section].name
        return Relocation(table, target, at, kind, symbol, name, addend)

    @staticmethod
    def _resolve(entries: list[Symbol | None], index: int) -> Symbol:
        if not 0 < index < len(entries):
            raise ElfError(f"relocation refers outside its symbol table (index {index})")
        return entries[index]

    def _rela(self, offset: int, size: int, stride: int, table: str):
        # struct.iter_unpack decodes the fixed-size psABI records in bulk. A
        # DWARF relocation table can hold hundreds of thousands of entries.
        if stride != _RELA64.size or size % _RELA64.size:
            raise ElfError(f"{table} contains a partial or incorrectly sized ELF64 RELA entry")
        _range(offset, size, len(self.data), table)
        return _RELA64.iter_unpack(memoryview(self.data)[offset:offset + size])

    def _packed(self, offset: int, size: int, stride: int, table: str) -> Iterator[Relocation]:
        word = self._elf.structs.Elf_Relr.sizeof()
        if stride != word or size % word:
            raise ElfError(f"{table} contains a partial or incorrectly sized RELR entry")
        _range(offset, size, len(self.data), table)
        # PT_DYNAMIC identifies the table even if its section header was stripped.
        header = dict(sh_type='SHT_RELR', sh_offset=offset, sh_size=size, sh_entsize=word, sh_addralign=word, sh_flags=0)
        with _parsing(table):
            for record in RelrRelocationSection(header, table, self._elf).iter_relocations():
                address = record['r_offset']
                raw = self.virtual_bytes(address, word)
                if raw is None:
                    raise ElfError(f"{table}: the word at {address:#x} does not fit in PT_LOAD memory")
                yield Relocation(table, 0, address, R_X86_64_RELATIVE, None, '', int.from_bytes(raw, 'little'))

    def _section_rela(self, table: Section, offsets: set[int] | None = None) -> Iterator[Relocation]:
        syms = self._symbol_table(table.link)
        def symbol_at(i: int) -> Symbol:
            return self._resolve(syms, i)
        for at, info, add in self._rela(table.offset, table.size, table.entry_size, table.name):
            if offsets is None or at in offsets:
                yield self._resolve_rela(at, info, add, table.name, table.info, symbol_at)

    def relocations_at(self, section_index: int, offsets: set[int]) -> list[Relocation]:
        """Read relocations of the requested fields in one ET_REL section.
        r_offset counts uncompressed bytes, including in compressed DWARF.
        Filtering before creating records bounds storage by the number of hits."""
        self._require_x64()
        if self._elf['e_type'] != 'ET_REL' or not 0 < section_index < len(self.sections):
            raise ElfError("section-relative relocation offsets need a target section of a relocatable object")
        result = []
        for table in self.sections:
            if table.info != section_index or not offsets:
                continue
            if table.type == SHT_RELA:
                result.extend(self._section_rela(table, offsets))
            elif table.type == SHT_REL and table.size:
                raise ElfError(f"{table.name}: implicit-addend REL relocations are not implemented for x86-64 objects")
        return result

    def relocations(self) -> list[Relocation]:
        """Read relocation sections in file order, including link-time records."""
        self._require_x64()
        found = []
        for s in self.sections:
            if s.type == SHT_RELA:
                found.extend(self._section_rela(s))
            elif s.type == SHT_RELR:
                found.extend(self._packed(s.offset, s.size, s.entry_size, s.name))
            elif s.type == SHT_REL and s.size:
                raise ElfError(f"{s.name}: implicit-addend REL relocations are not implemented for x86-64 objects")
        return found

    def loader_relocations(self) -> list[Relocation]:
        """Read just the tables listed by PT_DYNAMIC. Retained relocations
        from the static link can describe the same address and do not run again."""
        self._require_x64()
        dyns = [s for s in self._segments if s['p_type'] == 'PT_DYNAMIC']
        if not dyns:
            return []
        if len(dyns) != 1:
            raise ElfError("expected one PT_DYNAMIC segment")
        dynamic, = dyns
        tags = {}
        with _parsing('PT_DYNAMIC'):
            for i in range(dynamic['p_filesz'] // self._elf.structs.Elf_Dyn.sizeof()):
                tag = dynamic.get_tag(i)
                key = tag['d_tag']
                if key == 'DT_NULL':
                    break
                tags[key] = tag['d_val']
            else:
                raise ElfError("PT_DYNAMIC ends without DT_NULL")
        if tags.get('DT_RELSZ', 0):
            raise ElfError("DT_REL implicit-addend relocations are not implemented for x86-64 images")
        if tags.get('DT_PLTRELSZ', 0) and tags.get('DT_PLTREL') != enums.ENUM_D_TAG['DT_RELA']:
            raise ElfError("the x86-64 DT_JMPREL table requires a RELA encoding")

        symbol_cache: dict[int, Symbol] = {}
        def symbol_at(index: int) -> Symbol:
            if index in symbol_cache:
                return symbol_cache[index]
            if 'DT_SYMTAB' not in tags or 'DT_STRTAB' not in tags or not tags.get('DT_STRSZ'):
                raise ElfError("a loader relocation names a symbol but its dynamic tables are missing")
            stride = self._elf.structs.Elf_Sym.sizeof()
            if tags.get('DT_SYMENT') != stride:
                raise ElfError("DT_SYMENT disagrees with the ELF symbol size")
            table = next((s for s in self.sections if s.type == SHT_DYNSYM and s.address == tags['DT_SYMTAB']), None)
            strings = self._table_offset(tags['DT_STRTAB'], tags['DT_STRSZ'], 'DT_STRTAB')
            if table is not None:
                if (table.offset != self._table_offset(table.address, table.size, 'DT_SYMTAB')
                        or strings != self.sections[table.link].offset or tags['DT_STRSZ'] != self.sections[table.link].size):
                    raise ElfError("the dynamic symbol section and the loader's tables disagree")
                symbol = self._resolve(self._symbol_table(table.index), index)
            else:
                self._table_offset(tags['DT_SYMTAB'], (index + 1) * stride, 'DT_SYMTAB')
                with _parsing('DT_SYMTAB'):
                    if index >= dynamic.num_symbols():
                        raise ElfError(f"dynamic relocation refers outside DT_SYMTAB (index {index})")
                    symbol = self._symbol(dynamic.get_symbol(index), '.dynsym', index, strings, tags['DT_STRSZ'])
            symbol_cache[index] = symbol
            return symbol

        with _parsing("the loader's relocation tables"):
            dynamic_tables = dynamic.get_relocation_tables()
        found = []
        seen: set[int] = set()
        for table, size_tag, entry_tag in (('DT_RELA', 'DT_RELASZ', 'DT_RELAENT'),
                                           ('DT_JMPREL', 'DT_PLTRELSZ', 'DT_RELAENT'),
                                           ('DT_RELR', 'DT_RELRSZ', 'DT_RELRENT')):
            if table in tags and size_tag not in tags or tags.get(size_tag, 0) and table not in tags:
                raise ElfError(f"incomplete {table} address and size")
            size = tags.get(size_tag, 0)
            if not size:
                continue
            offset = self._table_offset(tags[table], size, table)
            if table == 'DT_RELR':
                found.extend(self._packed(offset, size, tags.get(entry_tag, 0), table))
            else:
                # A JMPREL-only image need not publish DT_RELAENT. DT_PLTREL
                # specifies the encoding. Part of DT_RELA may also be in JMPREL.
                stride = tags.get(entry_tag, _RELA64.size if table == 'DT_JMPREL' else 0)
                if stride != _RELA64.size or size % stride:
                    raise ElfError(f"{table} contains a partial or incorrectly sized ELF64 RELA entry")
                with _parsing(table):
                    for i, r in enumerate(dynamic_tables[table.removeprefix('DT_')].iter_relocations()):
                        pos = offset + i * stride
                        if pos not in seen:
                            found.append(self._resolve_rela(r['r_offset'], r['r_info'], r['r_addend'], table, 0, symbol_at))
                            seen.add(pos)
        return found


    def _check_debug_format(self) -> None:
        self._require_x64()
        names = [s.name for s in self.sections]
        if any(n in {'.debug_info.dwo', '.zdebug_info.dwo', '.debug_types.dwo', '.debug_cu_index', '.debug_tu_index'}
               for n in names):
            raise ElfError("split-DWARF .dwo file or package: the layout reader needs the unit with complete DWARF")
        if any(n.startswith('.zdebug') for n in names):
            # GNU compression can mix .zdebug_* and ordinary .debug_* sections.
            # A reader selecting just the prefix of .debug_info loses some tables.
            raise ElfError("GNU .zdebug sections need decompression (objcopy --decompress-debug-sections)")
        if '.debug_types' in names or names.count('.debug_info') > 1:
            raise ElfError("separate DWARF type units need signature and section-group resolution; "
                           "compile with -fno-debug-types-section")
        if not any(s.name == '.debug_info' and s.size for s in self.sections):
            raise ElfError("the file does not contain .debug_info with any entries; compile the unit with complete DWARF")
        if '.debug_sup' in names or '.gnu_debugaltlink' in names:
            raise ElfError("the unit refers to supplementary debug information; provide self-contained DWARF")


    def _apply_debug_table(self, table: Section, target: Section, dest, size: int) -> None:
        """Apply ET_REL debug relocations within the *logical* target section.

        Resolving symbols once per table matters here: a unit can have hundreds
        of thousands of debug relocations, most referring to the same sections.
        DTPOFF relocations encode a TLS offset, not a process address. In an
        unlinked unit the offset is relative to the symbol's TLS section.
        """
        if table.type != SHT_RELA:
            raise ElfError(f"{table.name}: expected explicit-addend ELF64 RELA relocations")
        syms = self._symbol_table(table.link)
        for at, info, addend in self._rela(table.offset, table.size, table.entry_size, table.name):
            idx, kind = info >> 32, info & 0xffffffff
            name = _X64_NAMES.get(kind)
            if name == 'R_X86_64_NONE':
                continue
            if name not in ('R_X86_64_64', 'R_X86_64_32', 'R_X86_64_32S', 'R_X86_64_DTPOFF32', 'R_X86_64_DTPOFF64',
                            'R_X86_64_PC32', 'R_X86_64_PC64'):
                raise ElfError(f"{table.name} has an unsupported DWARF relocation {name or kind}")
            width = relocation_width(name)
            _range(at, width, size, table.name)
            value = addend + (self._resolve(syms, idx).value if idx else 0)
            if name in ('R_X86_64_PC32', 'R_X86_64_PC64'):
                value -= target.address + at
            bits = value % (1 << 64)
            if name == 'R_X86_64_32' and bits >= (1 << 32):
                raise ElfError(f"{table.name}: {value} does not fit an unsigned 32-bit field")
            if name in ('R_X86_64_32S', 'R_X86_64_PC32') and (1 << 31) <= bits < (1 << 64) - (1 << 31):
                raise ElfError(f"{table.name}: {value} does not fit a signed 32-bit field")
            struct.pack_into('<Q' if width == 8 else '<I', dest, at, value % (1 << (8 * width)))


    def debug_info(self):
        """Return self-contained DWARF with its section references resolved.

        pyelftools decodes ELF compression and supplies a stream for each logical
        DWARF section. Relocation offsets refer to that stream, not to offsets in
        the compressed file. sh_info selects the exact target section.
        """
        self._check_debug_format()
        with _parsing('DWARF section data'):
            dwarf = self._elf.get_dwarf_info(relocate_dwarf_sections=False, follow_links=False)
            seen = set()
            for s in self.sections:
                if getattr(dwarf, s.name[1:] + '_sec', None) is not None and s.name.startswith(('.debug_', '.eh_frame')):
                    if s.name in seen:
                        raise ElfError(f"several sections named {s.name} need section-group resolution")
                    seen.add(s.name)
            for t in self.sections:
                if self._elf['e_type'] != 'ET_REL' or t.type not in (SHT_RELA, SHT_REL):
                    continue  # retained relocations in a linked file were already applied
                target = self.sections[t.info]
                if target.name not in seen:
                    continue  # this section is not part of the returned DWARFInfo
                descriptor = getattr(dwarf, target.name[1:] + '_sec')
                stream = descriptor.stream
                if isinstance(stream, BytesIO):
                    with stream.getbuffer() as buf:
                        self._apply_debug_table(t, target, buf, len(buf))
                else:
                    stream.seek(0)
                    buf = bytearray(stream.read())
                    self._apply_debug_table(t, target, buf, len(buf))
                    stream.seek(0)
                    stream.write(buf)
                stream.seek(0)
            for unit in dwarf.iter_CUs():
                # A linked .debug_info can contain several units in one section,
                # including DWARF 5 types referenced by signature.
                form = unit.header.get('unit_type')
                if form in ('DW_UT_type', 'DW_UT_split_type'):
                    raise ElfError("DWARF type units need signature resolution; compile with -fno-debug-types-section")
                if form == 'DW_UT_split_compile':
                    raise ElfError("split DWARF compilation unit: provide its complete non-split object")
            return dwarf


def sections(data: bytes) -> list[Section]:
    return Image(data).sections


def table_symbols(data: bytes, table_name: str) -> list[Symbol]:
    return Image(data).table_symbols(table_name)


def symbols(data: bytes, wanted: Callable[[str], bool] = lambda _name: True) -> Iterator[Symbol]:
    image = Image(data)
    for s in image.sections:
        if s.type in (SHT_SYMTAB, SHT_DYNSYM):
            yield from (sym for sym in image._symbol_table(s.index)[1:] if sym.in_section and wanted(sym.name))


def file_offset(data: bytes, symbol: Symbol) -> int:
    if not symbol.in_section:
        raise ElfError(f"{symbol.name} does not have a section in this file")
    section = sections(data)[symbol.section]
    if section.type == SHT_NOBITS:
        raise ElfError(f"{symbol.name} is in {section.name}, whose bytes are filled at load time")
    relative = symbol.value - section.address
    _range(relative, symbol.size, section.size, symbol.name)
    return section.offset + relative


def program_headers(data: bytes) -> list[ProgramHeader]:
    return Image(data).program_headers


def virtual_bytes(data: bytes, address: int, length: int, *, partial: bool = False) -> bytes | None:
    return Image(data).virtual_bytes(address, length, partial=partial)


def build_id(data: bytes) -> str | None:
    return Image(data).build_id()


def relocations(data: bytes) -> list[Relocation]:
    return Image(data).relocations()


def loader_relocations(data: bytes) -> list[Relocation]:
    return Image(data).loader_relocations()


def debug_info(data: bytes):
    return Image(data).debug_info()


def section_contents(data: bytes, section: Section) -> bytes:
    if section.type in (SHT_NULL, SHT_NOBITS):
        return b""
    if section.offset + section.size > len(data):
        raise ElfError(f"{section.name} extends past the end of the file")
    return data[section.offset:section.offset + section.size]


def section_keys(entries: Iterable[Section]) -> list[tuple[str, int]]:
    """Identify a section across object files by its name and occurrence."""
    found = []
    counts: dict[str, int] = {}
    for entry in entries:
        ordinal = counts.get(entry.name, 0)
        found.append((entry.name, ordinal))
        counts[entry.name] = ordinal + 1
    return found


def compare_sections(original: bytes, replay: bytes) -> list[dict]:
    """Compare the sections of `original` and `replay` by name, layout and file
    bytes. Sections are matched by name and occurrence, and their index and
    file offset are not compared, so a section that only moved is not reported
    as changed."""
    a, b = sections(original), sections(replay)
    ak, bk = section_keys(a), section_keys(b)
    a_by_name = dict(zip(ak[1:], a[1:]))
    b_by_name = dict(zip(bk[1:], b[1:]))
    report = []
    # SHT_RELA and SHT_REL store the relocated section's index in sh_info.
    def info(entry: Section, keys: list[tuple[str, int]]) -> tuple[str, int] | int:
        return keys[entry.info] if entry.type in (SHT_RELA, SHT_REL) else entry.info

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
            if ak[first.link] != bk[second.link]:
                differences.append("linked section")
            if info(first, ak) != info(second, bk):
                differences.append("section info")
            if section_contents(original, first) != section_contents(replay, second):
                differences.append("bytes")
        report.append({"section": key[0], "occurrence": key[1],
                       "allocated": any(s and s.flags & SHF_ALLOC for s in (first, second)),
                       "relocatesAllocated": any(s and s.type in (SHT_RELA, SHT_REL) and table[s.info].flags & SHF_ALLOC
                                                 for s, table in ((first, a), (second, b))),
                       "differences": differences})
    return report


def read(path: Path) -> bytes:
    return Path(path).read_bytes()
