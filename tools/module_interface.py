#!/usr/bin/env python3
"""The host interface a module was compiled against, and the one a host was
built from.

A module reads the host's types at offsets fixed when it is compiled, so what
decides whether it may run in a host is whether the declarations it compiled
against are the ones the host was built from. That is recorded on both sides
in the same form, by this file and nothing else:

    {"headers": {name: digest}, "layout": digest, "digest": method}

  headers  every header the compiler read, named as the source spelled it
           when it was found through a -I or -iquote directory
           ("include:widget.h", "include:agent/patch_manager.h"), so another
           checkout, or a changed copy placed earlier on the search path, gives
           the same name; otherwise by its place in the source or build tree
           ("source:snippets/x.h"), and everything else (Qt, the C++ and C
           libraries) by absolute path. The digest is of the header's text with
           comments removed and whitespace collapsed, so editing a comment or
           reformatting leaves it equal.
  layout   the compiler and the options that decide type layout.

The host checks, before loading a module, that every header in the module's
record that is also in its own has the same digest, and that the layouts agree.
A header only the module read (its own, another module's) decides nothing
about the host's types. include/agent/agent_abi.h is not compared: its
structures are versioned by their struct_size fields, which the host and the
module check.

The record is written into the ELF file as a section the loader never maps,
.qtra_interface, so the host reads it from the file without running anything
in the module, and the host reads its own from /proc/self/exe, which a rebuild
cannot replace under a running process.

The record depends on header contents and compile options only. It does not
depend on the host binary, so building a module does not need the host linked,
and relinking the host without changing a header leaves every record equal.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import re
import shlex
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import compile_snippet  # noqa: E402

SECTION = ".qtra_interface"
# How a header's digest is made. A running host keeps the record it was built
# with for as long as it runs, so a record made another way is reported as
# such and not as differing headers.
DIGEST_METHOD = "declarations without comments, whitespace collapsed"
LAYOUT_FLAG_PREFIXES = (
    "-std=", "-m", "-fabi-version", "-fpack-struct", "-fshort-enums", "-fshort-wchar",
    "-D_GLIBCXX", "-U_GLIBCXX", "-D_FILE_OFFSET_BITS", "-D_TIME_BITS", "-frtti", "-fno-rtti",
)
_TOKENS = re.compile(
    r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'|\s+|[^\s"\'/]+|/',
    re.S)


def declarations_digest(text: str) -> str:
    """The digest of a header's text without its comments and with its
    whitespace collapsed, so only a change to what the compiler reads changes it.
    String and character literals are kept as they are."""
    parts: list[str] = []
    for token in _TOKENS.findall(text):
        if token.startswith(("//", "/*")) or token.isspace():
            # A comment counts as whitespace; a run of whitespace counts as one
            # space, or one line break where it contains one, since line
            # structure matters to the preprocessor.
            gap = "\n" if "\n" in token else " "
            if parts and parts[-1] in (" ", "\n"):
                if gap == "\n":
                    parts[-1] = "\n"
                continue
            parts.append(gap)
        else:
            parts.append(token)
    normalized = "".join(parts).strip()
    return hashlib.sha256(normalized.encode()).hexdigest()[:16]


def trees(build_dir: Path) -> dict[str, Path]:
    cache = (build_dir / "CMakeCache.txt").read_text().splitlines()
    source = next(line.split("=", 1)[1] for line in cache
                  if line.startswith("CMAKE_HOME_DIRECTORY"))
    # The build tree first, since it sits inside the source tree.
    return {"build": build_dir.resolve(), "source": Path(source).resolve()}


def search_directories(arguments: list[str]) -> list[Path]:
    """The -I and -iquote directories of one compilation, in the order searched
    for a quoted include. -isystem directories are left out: what is found there
    is the same file for every checkout and is named by its absolute path."""
    quote: list[str] = []
    plain: list[str] = []
    index = 0
    while index < len(arguments):
        token = arguments[index]
        for flag, into in (("-iquote", quote), ("-I", plain)):
            if token == flag and index + 1 < len(arguments):
                into.append(arguments[index + 1])
                index += 1
                break
            if token.startswith(flag) and len(token) > len(flag):
                into.append(token[len(flag):])
                break
        index += 1
    return [Path(d).resolve() for d in quote + plain]


def name_for(header: str, searched: list[Path], places: dict[str, Path]) -> str:
    """A header found through a search directory is named by its path below it,
    which is how the source spelled it, so a copy of a host header placed
    earlier on the search path is compared with the host's. Otherwise the
    project's own files are named by their place in the tree and the rest by
    absolute path."""
    resolved = Path(header).resolve()
    for directory in searched:
        try:
            return f"include:{resolved.relative_to(directory)}"
        except ValueError:
            continue
    for label, tree in places.items():
        try:
            return f"{label}:{resolved.relative_to(tree)}"
        except ValueError:
            continue
    return str(resolved)


def layout_digest(arguments: list[str]) -> str:
    flags = sorted({t for t in arguments[1:] if t.startswith(LAYOUT_FLAG_PREFIXES)})
    return hashlib.sha256(json.dumps([Path(arguments[0]).name, flags]).encode()).hexdigest()[:16]


def headers_read(arguments: list[str], directory: Path, source: Path) -> list[str]:
    """Every header one compilation reads, by preprocessing it with -M.

    The compiler is asked again rather than read from the build's own depfiles,
    which Ninja consumes into its log while the build runs."""
    kept: list[str] = []
    skip = False
    for token in arguments:
        if skip:
            skip = False
            continue
        if token in ("-o", "-MF", "-MT", "-MQ"):
            skip = True
            continue
        if token in ("-c", "-MD", "-MMD", "-MP", "-shared") or token.startswith("-Wl,"):
            continue
        kept.append(token)
    with tempfile.NamedTemporaryFile(suffix=".d") as depfile:
        command = [t for t in kept if not compile_snippet._same_file_argument(
            t, compile_snippet.CompileEntry(directory, source, None, ()))]
        subprocess.run(command + ["-M", "-MF", depfile.name, str(source)], cwd=directory,
                       check=True, stdout=subprocess.DEVNULL)
        text = Path(depfile.name).read_text().replace("\\\n", " ")
    return [p for p in shlex.split(text.partition(":")[2])
            if not p.endswith((".cpp", ".cc", ".c")) and Path(p).resolve() != source.resolve()]


def record_for(compilations: list[tuple[list[str], Path, Path]], places: dict[str, Path]) -> dict:
    """The record for one binary from the compilations that make it up."""
    headers: dict[str, str] = {}
    layouts: set[str] = set()
    with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
        found = list(pool.map(lambda c: headers_read(*c), compilations))
    for (arguments, _directory, _source), paths in zip(compilations, found):
        layouts.add(layout_digest(arguments))
        searched = search_directories(arguments)
        for path in paths:
            name = name_for(path, searched, places)
            digest = declarations_digest(Path(path).read_text(errors="replace"))
            if headers.setdefault(name, digest) != digest:
                raise RuntimeError(f"{name} was read with two different contents while recording one "
                                   "binary; was it edited during the build?")
    if len(layouts) != 1:
        raise RuntimeError("the compilations of one binary disagree on the options that "
                           "decide type layout")
    return {"headers": headers, "layout": layouts.pop(), "digest": DIGEST_METHOD}


def compilations_of(build_dir: Path, target: str) -> list[tuple[list[str], Path, Path]]:
    marker = f"CMakeFiles/{target}.dir/"
    entries = [e for e in compile_snippet.load_database(build_dir / "compile_commands.json")
               if e.output and marker in e.output]
    if not entries:
        raise RuntimeError(f"no compilation of target {target} in the database")
    return [(list(e.arguments), e.directory, e.file) for e in entries]


def embed(binary: Path, record: dict) -> None:
    """Writes the record into the binary as a section the loader never maps."""
    with tempfile.NamedTemporaryFile("w", suffix=".json") as data:
        json.dump(record, data, sort_keys=True, separators=(",", ":"))
        data.flush()
        subprocess.run(["objcopy", "--remove-section", SECTION, "--add-section",
                        f"{SECTION}={data.name}", "--set-section-flags",
                        f"{SECTION}=readonly,contents", str(binary)], check=True)


def read(binary: Path) -> dict | None:
    """The record in a binary, or None. The section is not loaded, so it is
    dumped as it is in the file."""
    with tempfile.TemporaryDirectory() as directory:
        out = Path(directory) / "record.json"
        done = subprocess.run(["objcopy", "--dump-section", f"{SECTION}={out}", str(binary),
                               str(Path(directory) / "copy")], capture_output=True)
        text = out.read_bytes().rstrip(b"\0") if done.returncode == 0 and out.exists() else b""
    return json.loads(text) if text else None


def record_target(build_dir: Path, target: str, binary: Path | None) -> dict:
    record = record_for(compilations_of(build_dir, target), trees(build_dir))
    if binary is not None:
        embed(binary, record)
    return record


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)
    target = sub.add_parser("target", help="record a CMake target's binary, after it links")
    target.add_argument("--build-dir", type=Path, required=True)
    target.add_argument("--target", required=True)
    target.add_argument("--binary", type=Path,
                        help="the target's linked file, which the record is written into")
    target.add_argument("--header", type=Path,
                        help="also write the record as a C++ header, for a module that "
                             "brings a host's record into it")
    target.add_argument("--build-id-of", type=Path,
                        help="with --header: the host binary whose build id the header names")
    show = sub.add_parser("show", help="print the record in a binary")
    show.add_argument("binary", type=Path)
    args = parser.parse_args()
    try:
        if args.command == "target":
            record = record_target(args.build_dir.resolve(), args.target,
                                   args.binary.resolve() if args.binary else None)
            if args.header:
                from read_build_id import read_build_id
                build_id = read_build_id(args.build_id_of) if args.build_id_of else ""
                text = ("#pragma once\nstatic const char hostInterfaceRecord[] = R\"QTRA("
                        + json.dumps(record, sort_keys=True) + ")QTRA\";\n"
                        + f'#define RUNTIME_AGENT_BRIDGE_HOST_BUILD_ID "{build_id}"\n')
                if not args.header.is_file() or args.header.read_text() != text:
                    args.header.write_text(text)
            return 0
        record = read(args.binary)
        if record is None:
            print(f"{args.binary} contains no interface record", file=sys.stderr)
            return 1
        print(json.dumps(record, indent=1, sort_keys=True))
        return 0
    except (RuntimeError, subprocess.CalledProcessError, OSError) as exc:
        print(f"module_interface: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
