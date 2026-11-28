#!/usr/bin/env python3
"""Read the GNU build id out of an ELF file.

The build id identifies one build of an executable. The build oracle
(tools/compile_snippet.py) reads the build id of a host binary before and after
it configures a build tree again, to check that the configure step did not
change the binary. tools/module_interface.py reports the build id of a host
executable beside its interface record, and the running host reports its own
build id in its answer to hello.

This module parses the build id note itself, from the note segments listed in
the program headers read by tools/elf_file.py, so the tools do not depend on
readelf or objcopy being installed.
"""

from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import elf_file  # noqa: E402

# When this file runs as a script, it registers itself as the module
# read_build_id, so a module that imports read_build_id gets this module and
# its classes, not a second copy.
if __name__ == "__main__":
    sys.modules.setdefault("read_build_id", sys.modules[__name__])

NT_GNU_BUILD_ID = 3


class BuildIdError(RuntimeError):
    pass


def read_build_id(path: Path) -> str:
    """Return the build id of an ELF file as lowercase hex."""
    try:
        data = path.read_bytes()
    except OSError as exc:
        raise BuildIdError(f"cannot read {path}: {exc}") from exc

    try:
        headers = elf_file.program_headers(data)
    except (elf_file.ElfError, struct.error) as exc:
        raise BuildIdError(f"{path} is not a 64-bit little-endian ELF file") from exc

    for header in headers:
        if header.type != elf_file.PT_NOTE:
            continue
        cursor = header.offset
        end = header.offset + header.file_size
        while cursor + 12 <= end:
            namesz, descsz, ntype = struct.unpack_from("<III", data, cursor)
            cursor += 12
            name = data[cursor:cursor + namesz]
            cursor += (namesz + 3) & ~3
            desc = data[cursor:cursor + descsz]
            cursor += (descsz + 3) & ~3
            if ntype == NT_GNU_BUILD_ID and name.rstrip(b"\0") == b"GNU":
                return desc.hex()

    raise BuildIdError(
        f"{path} does not contain a GNU build id note; link with --build-id to produce one"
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
