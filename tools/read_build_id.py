#!/usr/bin/env python3
"""Read the GNU build id out of an ELF file.

The build id identifies one build of an executable. The build oracle reads a
host binary's before and after it configures a build tree again, to tell that
the configure left the binary alone (tools/compile_snippet.py), and
tools/module_interface.py reports a host executable's beside its interface
record. The running host reports its own in hello.

This parses the note directly so the tools do not depend on readelf or
objcopy being installed.
"""

from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

# Run as a script, this file is also the module read_build_id, so a module that
# imports read_build_id gets this one, with the same classes.
if __name__ == "__main__":
    sys.modules.setdefault("read_build_id", sys.modules[__name__])

PT_NOTE = 4
NT_GNU_BUILD_ID = 3


class BuildIdError(RuntimeError):
    pass


def read_build_id(path: Path) -> str:
    """Return the build id of an ELF file as lowercase hex."""
    try:
        data = path.read_bytes()
    except OSError as exc:
        raise BuildIdError(f"cannot read {path}: {exc}") from exc

    if len(data) < 64 or data[:4] != b"\x7fELF":
        raise BuildIdError(f"{path} is not an ELF file")

    elf_class = data[4]
    endian = "<" if data[5] == 1 else ">"
    if elf_class == 2:
        phoff, = struct.unpack_from(endian + "Q", data, 0x20)
        phentsize, phnum = struct.unpack_from(endian + "HH", data, 0x36)
        note_header = endian + "IIQQQQQQ"
        type_offset, offset_offset, filesz_offset = 0, 8, 32
    elif elf_class == 1:
        phoff, = struct.unpack_from(endian + "I", data, 0x1C)
        phentsize, phnum = struct.unpack_from(endian + "HH", data, 0x2A)
        note_header = endian + "IIIIIIII"
        type_offset, offset_offset, filesz_offset = 0, 4, 16
    else:
        raise BuildIdError(f"{path} has an unknown ELF class {elf_class}")

    for index in range(phnum):
        base = phoff + index * phentsize
        if base + phentsize > len(data):
            break
        fields = struct.unpack_from(note_header, data, base)
        if elf_class == 2:
            p_type, p_offset, p_filesz = fields[0], fields[2], fields[5]
        else:
            p_type, p_offset, p_filesz = fields[0], fields[1], fields[4]
        if p_type != PT_NOTE:
            continue

        cursor = p_offset
        end = p_offset + p_filesz
        while cursor + 12 <= end:
            namesz, descsz, ntype = struct.unpack_from(endian + "III", data, cursor)
            cursor += 12
            name = data[cursor:cursor + namesz]
            cursor += (namesz + 3) & ~3
            desc = data[cursor:cursor + descsz]
            cursor += (descsz + 3) & ~3
            if ntype == NT_GNU_BUILD_ID and name.rstrip(b"\0") == b"GNU":
                return desc.hex()

    raise BuildIdError(
        f"{path} carries no GNU build id note; link with --build-id to produce one"
    )


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path, help="ELF file to read")
    args = parser.parse_args(argv)
    try:
        print(read_build_id(args.binary.resolve()))
        return 0
    except BuildIdError as exc:
        print(f"read_build_id: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
