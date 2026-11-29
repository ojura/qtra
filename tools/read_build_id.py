#!/usr/bin/env python3
"""Read the GNU build id out of an ELF file.

The build id identifies one build of an executable. The build oracle
(tools/compile_snippet.py) reads the build id of a host binary before and after
it configures a build tree again, to check that the configure step did not
change the binary. tools/module_interface.py reports the build id of a host
executable beside its interface record, and the running host reports its own
build id in its answer to hello.

tools/elf_file.py reads the note from the program or section headers.
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

# When this file runs as a script, it registers itself as the module
# read_build_id before it imports elf_file, so a module that imports
# read_build_id gets this module and its classes, not a second copy.
if __name__ == "__main__":
    sys.modules.setdefault("read_build_id", sys.modules[__name__])

sys.path.insert(0, str(Path(__file__).resolve().parent))
import elf_file  # noqa: E402

class BuildIdError(RuntimeError):
    pass


def read_build_id(path: Path) -> str:
    """Return the build id of an ELF file as lowercase hex."""
    try:
        identity = elf_file.build_id(path.read_bytes())
    except (OSError, elf_file.ElfError) as exc:
        raise BuildIdError(f"cannot read the build id of {path}: {exc}") from exc
    if identity is not None:
        return identity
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
