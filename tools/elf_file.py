"""The tools' one reader of ELF symbols and their bytes in the file.

A 64-bit little-endian ELF file's sections and symbols, and where a defined
symbol's bytes are in the file, for a tool that reads or writes an object's
bytes in a module or host file without loading it: the interface record's
join records (tools/module_interface.py) and the delivery of a host change.
It reads the file's own tables; nothing is mapped or run.
"""

from __future__ import annotations

import struct
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import Callable, Iterator

# Run as a script, this file is also the module elf_file, so a module that
# imports elf_file gets this one, with the same classes.
if __name__ == "__main__":
    sys.modules.setdefault("elf_file", sys.modules[__name__])

SHT_SYMTAB = 2
SHT_NOBITS = 8
SHT_DYNSYM = 11
SHF_ALLOC = 0x2  # the loader maps the section


class ElfError(RuntimeError):
    pass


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


@dataclass(frozen=True)
class Symbol:
    name: str
    value: int
    size: int
    section: int
    table: str  # ".symtab" or ".dynsym"


def sections(data: bytes) -> list[Section]:
    """The section headers, with their names."""
    if data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
        raise ElfError("not a 64-bit little-endian ELF file")
    header_offset, = struct.unpack_from("<Q", data, 0x28)
    entry_size, count, names_index = struct.unpack_from("<HHH", data, 0x3A)
    raw = [struct.unpack_from("<IIQQQQIIQQ", data, header_offset + i * entry_size) for i in range(count)]
    names_at = raw[names_index][4] if names_index < count else 0
    found = []
    for index, (name, kind, flags, address, offset, size, link, _info, _align, entry) in enumerate(raw):
        end = data.index(b"\0", names_at + name) if names_at else names_at
        found.append(Section(index, data[names_at + name:end].decode("ascii", "replace") if names_at else "",
                             kind, flags, address, offset, size, link, entry))
    return found


def symbols(data: bytes, wanted: Callable[[str], bool] = lambda _name: True) -> Iterator[Symbol]:
    """The defined symbols of .symtab and .dynsym whose names `wanted` accepts."""
    table = sections(data)
    for symtab in (s for s in table if s.type in (SHT_SYMTAB, SHT_DYNSYM) and s.entry_size):
        strings = table[symtab.link]
        for index in range(symtab.size // symtab.entry_size):
            name_at, _info, _other, section, value, size = struct.unpack_from(
                "<IBBHQQ", data, symtab.offset + index * symtab.entry_size)
            if section == 0 or section >= len(table):
                continue
            start = strings.offset + name_at
            name = data[start:data.index(b"\0", start)].decode("ascii", "replace")
            if wanted(name):
                yield Symbol(name, value, size, section, ".symtab" if symtab.type == SHT_SYMTAB else ".dynsym")


def file_offset(data: bytes, symbol: Symbol) -> int:
    """Where a defined symbol's bytes begin in the file. A symbol in a section
    with no bytes in the file (.bss) is refused, since its value is made at load
    time and nothing written into the file would reach it."""
    section = sections(data)[symbol.section]
    if section.type == SHT_NOBITS:
        raise ElfError(f"{symbol.name} is in {section.name or 'a section'} that has no bytes in the file: "
                       "its value is made at load time")
    return section.offset + symbol.value - section.address


def read(path: Path) -> bytes:
    return Path(path).read_bytes()
