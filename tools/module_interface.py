#!/usr/bin/env python3
"""Record and compare the host interface used to compile a module and the
interface used to build a host.

A module reads the host's types at offsets fixed when it is compiled, so it
may run in a host only when it was compiled against the declarations used to
build the host. Both sides are recorded in the same form, and this module is
the only code that writes the record:

    {"headers": {path: {"digest": d, "blob": b, "as": [spelled, ...],
                        "compared": false}},
     "layout": digest, "toolchain": {...}, "digest": method, "sources": [path, ...], "sourceDir": dir, "buildDir": dir,
     "context": path, "oracleOptions": {"extra": [...], "optimization": o, "respectAccessControl": b},
     "sourceBlobs": {path: b}, "revision": {"commit": c, "differsFromCommit": [path, ...]},
     "shares": [{"object": name, "header": path, "identity": i}, ...]}

  headers  every header read by the compiler, keyed by its location: its path
           in the source tree ("source:include/agent/patch_manager.h") or the
           build tree ("build:generated/x.h"), and any other header (Qt, the
           C++ and C libraries) by absolute path.
    digest   the digest of the header's text with comments removed and
             whitespace collapsed, so editing a comment or reformatting leaves
             it equal. The comparison uses this field.
    blob     the git blob id of the header's content, for a header in the
             source tree, so the text can be fetched again from the
             repository; recording writes the blob into the object database.
    as       the name written in the source, when the header was found
             through a -I or -iquote directory
             ("include:agent/patch_manager.h"), so a header from another
             checkout, or a changed copy placed earlier on the search path, is
             compared with the host's.
    compared false for a header left out of the check:
             include/agent/agent_abi.h, whose structures are versioned by
             their struct_size fields, and the host and the module check those
             fields.
  layout   the digest of the driver's basename and of the layout options in
           their historical form (LEGACY_LAYOUT_FLAG_PREFIXES). Readers built
           before the toolchain field compare it, and the identities of shared
           objects use it.
  toolchain  the compiler family and version that produced the binary, the
             effective C++ ABI version, and the options that decide type
             layout.
  sources  the translation units, keyed like headers. sourceDir and buildDir
           give the actual directories even when the compiler remaps paths in
           debug information and __FILE__. A module built by the build oracle
           also records the unit whose flags were taken by the oracle
           (context, keyed like a header) and the oracle's options
           (oracleOptions: extra, optimization, respectAccessControl), and
           agentctl uses them to build the module again.
  sourceBlobs  the git blob id of each translation unit in the source tree,
           written into the object database as the headers' blobs are, so the
           exact source text of a binary can be fetched again, also when it was
           never committed.
  revision the source tree's HEAD when the binary was recorded (commit), and
           the recorded files in the source tree whose content differs from
           HEAD's (differsFromCommit): empty when the binary was built from
           that commit's files as committed. A host reports it in hello as
           builtFrom. A tool that needs a function's code as built into the
           host takes the unit by its blob; the commit serves for reading the
           history around it.
  shares   the objects shared by the module with other modules
           (include/agent/shared_object.h), one for each class it joins: the
           object's name, the header that defines the class, and the identity
           of the class's code as compiled by this module. write_record also
           writes the identity into the module's join record. The list is
           empty when the module does not join a shared object. shared_splits
           compares identities; admission does not.
  keep     the module's declaration, in its source (QTRA_KEEP,
           include/agent/module_handover.h), of the state to be kept by a
           change to the running host: {"objects": [name or path of names,
           ...], "requests": [{"request": {...}, "fields": {path: rule}},
           ...]}. keep_declaration checks it against the rules in KEEP_RULES.
           agentctl's checks before and after a change read it from each
           installed generation's file (tools/host_state.py). The field is
           absent when the module does not declare a keep.

Two records agree when every header read by both has the same digest, and
their toolchains agree; for a host record without a toolchain field, the
legacy layout digests must agree instead. sourceBlobs, revision, buildDir,
context and oracleOptions describe the origin of a binary and how it was
built, and are not compared (PROVENANCE). Both records read a header when
they refer to the same file by either key: the same path, or a spelling in
common, so a file reached by one side through a search directory and by the
other through a relative path is still compared. A header read by only one
side is not compared, because the other side's types do not depend on it.

The record is written into the ELF file as the section .qtra_interface. The
loader does not map that section, so the host reads the record from the file
without running any code of the module, and it reads its own record from
/proc/self/exe; a rebuild cannot replace that file under a running process.
The host's comparison is in src/agent/module_interface.cpp, and admits() here
implements the same rule for tools that decide before asking the host;
tests/test_module_interface.py checks that the two give the same answers.

The compared fields depend only on header contents and compile options, and
not on the host binary. Building a module therefore does not need a linked
host, and relinking the host without changing a header leaves the result of
every comparison as it was.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
import struct
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any, Iterable, Mapping, Sequence

# When this file runs as a script, it registers itself as the module
# module_interface, so a module that imports module_interface gets this module
# and its classes, not a second copy.
if __name__ == "__main__":
    sys.modules.setdefault("module_interface", sys.modules[__name__])

sys.path.insert(0, str(Path(__file__).resolve().parent))
import compile_snippet  # noqa: E402
from cpu_weight import run_in_background  # noqa: E402
import elf_file  # noqa: E402

SECTION = ".qtra_interface"
# The section that holds a module's QTRA_KEEP declaration (keep).
KEEP_SECTION = ".qtra_keep"
# The rules for a declared field, from the reading before a change to the
# reading after it (tools/host_state.py compares by them).
KEEP_RULES = {
    "equal": "the value after equals the value before",
    "rising": "a number that is the same or larger after",
    "changes": "the value may change; both values are reported",
}
# How a header's digest is made. A running host keeps its build's record for
# as long as it runs, so a record made with another method is reported as such
# and not as differing headers.
DIGEST_METHOD = "declarations without comments, whitespace collapsed"
# agent_abi.h is left out of the comparison, because struct_size versions its
# structures.
NOT_COMPARED = frozenset({"source:include/agent/agent_abi.h"})


# These prefixes stay unchanged for native readers built before the toolchain
# field, and for the identities of existing shared classes.
LEGACY_LAYOUT_FLAG_PREFIXES = (
    "-std=", "-m", "-fabi-version", "-fpack-struct", "-fshort-enums", "-fshort-wchar",
    "-D_GLIBCXX", "-U_GLIBCXX", "-D_FILE_OFFSET_BITS", "-D_TIME_BITS", "-frtti", "-fno-rtti",
)

LAYOUT_FLAG_PREFIXES = (
    "-std=", "-stdlib=", "-m", "--target=", "-target=", "-fabi-compat-version",
    "-fclang-abi-compat=", "-fpack-struct",
    "-fno-pack-struct", "-fshort-enums", "-fno-short-enums", "-fshort-wchar", "-fno-short-wchar",
    "-D_GLIBCXX", "-U_GLIBCXX", "-D_FILE_OFFSET_BITS", "-U_FILE_OFFSET_BITS",
    "-D_TIME_BITS", "-U_TIME_BITS", "-frtti", "-fno-rtti", "-fsigned-char", "-funsigned-char",
    "-fno-signed-char", "-fno-unsigned-char",
    "-freg-struct-return", "-fpcc-struct-return",
)
_TOKENS = re.compile(
    r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'|\s+|[^\s"\'/]+|/',
    re.S)

Places = Sequence[tuple[str, Path]]


def declarations_digest(text: str) -> str:
    """Return the digest of a header's text without its comments and with its
    whitespace collapsed, so only a change to the text read by the compiler
    changes it. String and character literals are kept as they are."""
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


def trees(build_dir: Path) -> list[tuple[str, Path]]:
    """Return the build and source trees of a build directory, the build tree
    first, because it is inside the source tree."""
    cache = (build_dir / "CMakeCache.txt").read_text().splitlines()
    source = next(line.split("=", 1)[1] for line in cache
                  if line.startswith("CMAKE_HOME_DIRECTORY"))
    return [("build", build_dir.resolve()), ("source", Path(source).resolve())]


def search_directories(arguments: Sequence[str]) -> list[Path]:
    """Return the -I and -iquote directories of one compilation, in the order
    searched for a quoted include. -isystem directories are left out: a file
    found there is the same file for every checkout and is keyed by its
    absolute path."""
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


def place_name(path: Path | str, places: Places) -> str:
    """Return the key of a file: its place in the source or build tree, or its
    absolute path outside them."""
    resolved = Path(path).resolve()
    for label, tree in places:
        try:
            return f"{label}:{resolved.relative_to(tree)}"
        except ValueError:
            continue
    return str(resolved)


def spelled_name(path: Path | str, searched: Sequence[Path]) -> str | None:
    """Return the name used by a source for a header found through a search
    directory: its path below the first such directory that holds it."""
    resolved = Path(path).resolve()
    for directory in searched:
        try:
            return f"include:{resolved.relative_to(directory)}"
        except ValueError:
            continue
    return None


def effective_layout_flags(flags: Sequence[str]) -> list[str]:
    """Drop options superseded by later options in the same family.

    Keep the order of architecture options: a flag such as -march can change
    several defaults, and treating it as independent of other -m options
    could make different layouts agree.
    """
    families: dict[str, str] = {}
    for index, token in enumerate(flags):
        option = token.partition("=")[0]
        if option.startswith(("-D", "-U")):
            key = f"macro:{option[2:]}"
        elif option in ("-fsigned-char", "-funsigned-char", "-fno-signed-char", "-fno-unsigned-char"):
            key = "char-signedness"
            token = "-fsigned-char" if option in ("-fsigned-char", "-fno-unsigned-char") else "-funsigned-char"
        elif option in ("-freg-struct-return", "-fpcc-struct-return"):
            key = "struct-return"
        elif option.startswith("-m"):
            # An architecture option may reset a preceding option in a
            # different family. Retain these in their original order.
            key = f"architecture-option:{index}"
        else:
            key = option.removeprefix("-fno-") if option.startswith("-fno-") else option.removeprefix("-f")
        families.pop(key, None)
        families[key] = token
    return list(families.values())


def toolchain_record(arguments: Sequence[str], directory: Path, source: Path) -> dict[str, Any]:
    """Ask this unit's compiler for its version and the ABI selected by its
    options.

    Run the unit's driver or launcher from its own directory with the same
    compiler options. Use an empty unit and leave out forced headers and
    overrides of the compiler macros read by this probe.
    Keep layout-affecting options in order: the last of conflicting options
    wins. The compiler's ABI macro already accounts for -fabi-version, including
    its default and repeated values.
    """
    command = preprocessor_command(arguments, directory, source)
    probe, flags = command[:1], []
    i = 1
    while i < len(command):
        token = command[i]
        i += 1
        if token in ("-D", "-U", "-include", "-imacros", "-include-pch", "-x", "-target", "--target"):
            value = command[i]
            i += 1
            if token in ("-target", "--target"):
                probe.extend((token, value))
                flags.append(f"--target={value}")
                continue
            if token not in ("-D", "-U"):
                continue
            token += value
        builtin = token.startswith(("-D", "-U")) and token[2:].partition("=")[0] in {
            "__clang__", "__GNUC__", "__VERSION__", "__GXX_ABI_VERSION",
        }
        if not builtin and not token.startswith(("-imacros", "-include")):
            probe.append(token)
        if token.startswith(LAYOUT_FLAG_PREFIXES):
            flags.append(token)
    done = subprocess.run([*probe, "-E", "-dM", "-x", "c++", "-"], cwd=directory, input=b"", capture_output=True)
    if done.returncode != 0:
        raise RuntimeError(f"probing the compiler of {source} failed: " + done.stderr.decode(errors="replace").strip()[-1500:])
    macros = dict(re.findall(r"^#define ([A-Za-z_][A-Za-z0-9_]*) (.*)$", done.stdout.decode(errors="replace"), re.M))
    family = "Clang" if "__clang__" in macros else "GCC" if "__GNUC__" in macros else ""
    version = macros.get("__VERSION__", "").strip('"')
    abi = macros.get("__GXX_ABI_VERSION", "")
    if not family or not version or not abi.isdecimal():
        raise RuntimeError(f"the compiler of {source} did not report its family, version and C++ ABI version")
    return {"compiler": family, "version": version, "cxxAbi": abi, "layoutFlags": effective_layout_flags(flags)}


def layout_digest(arguments: Sequence[str]) -> str:
    flags = sorted({t for t in arguments[1:] if t.startswith(LEGACY_LAYOUT_FLAG_PREFIXES)})
    return hashlib.sha256(json.dumps([Path(arguments[0]).name, flags]).encode()).hexdigest()[:16]


def preprocessor_command(arguments: Sequence[str], directory: Path, source: Path) -> list[str]:
    """Return one compilation's command without the options that make it
    compile, link or write a depfile, and without its source; the remaining
    command runs the preprocessor with the compilation's own options and
    defines."""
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
    return [t for t in kept if not compile_snippet._same_file_argument(
        t, compile_snippet.CompileEntry(directory, source, None, ()))]


def headers_read(arguments: Sequence[str], directory: Path, source: Path) -> list[str]:
    """Return every header read by one compilation, by preprocessing it with
    -M.

    The compiler is asked again instead of reading the build's own depfiles,
    because Ninja reads each depfile into its deps log and deletes it while
    the build runs."""
    with tempfile.NamedTemporaryFile(suffix=".d") as depfile:
        run_in_background(preprocessor_command(arguments, directory, source) + ["-M", "-MF", depfile.name, str(source)],
                          cwd=directory, check=True, stdout=subprocess.DEVNULL)
        text = Path(depfile.name).read_text().replace("\\\n", " ")
    return [p for p in shlex.split(text.partition(":")[2])
            if not p.endswith((".cpp", ".cc", ".c")) and Path(p).resolve() != source.resolve()]


# The builtin macros whose value depends on where a file is, how deep or how
# often it is included, or when it is compiled, and not on its declarations.
# preprocessed_digests holds each one constant, so a checkout in another
# folder, a header read from a host's overlay, a comment that moves lines or
# another include order leaves a digest equal.
PLACE_MACROS = {"__FILE__": '""', "__BASE_FILE__": '""', "__FILE_NAME__": '""', "__LINE__": "0",
                "__INCLUDE_LEVEL__": "0", "__COUNTER__": "0", "__DATE__": '""', "__TIME__": '""',
                "__TIMESTAMP__": '""'}
_LINE_MARKER = re.compile(rb'# \d+ "((?:[^"\\]|\\.)*)"')
_MARKER_ESCAPE = re.compile(rb'\\([0-7]{1,3}|.)')


def preprocessed_digests(arguments: Sequence[str], directory: Path, source: Path) -> dict[Path, str]:
    """Return, for one compilation, the digest of the preprocessed text of
    each file read by the compiler, by the file's resolved path. In that text,
    every macro is expanded and every conditional section decided as this
    compilation defines them (on its command line, in the headers read before,
    and in the unit itself), so a define that changes a class changes the
    digest of the header that declares the class, and a define not read by any
    line of the file leaves the digest as it was. Each run of whitespace
    counts as one space, string literals stay as they are, and the macros in
    PLACE_MACROS are held constant. The preprocessor's line markers give the
    source file of each line."""
    command = [*preprocessor_command(arguments, directory, source),
               *(f"-D{name}={value}" for name, value in PLACE_MACROS.items()), "-w", "-E", str(source)]
    done = run_in_background(command, cwd=directory, capture_output=True)
    if done.returncode != 0:
        raise RuntimeError(f"preprocessing {source} for the identity of its shared classes failed: "
                           + done.stderr.decode(errors="replace").strip()[-1500:])
    texts: dict[Path, list[bytes]] = {}
    by_name: dict[bytes, list[bytes] | None] = {}
    current: list[bytes] | None = None
    for line in done.stdout.splitlines():
        marker = _LINE_MARKER.match(line)
        if marker is None:
            if current is not None:
                current.append(line)
            continue
        if marker.group(1) not in by_name:
            # The file's name with the preprocessor's backslash and octal
            # escapes undone; "<built-in>" and "<command-line>" are not files.
            name = _MARKER_ESCAPE.sub(lambda m: bytes([int(m.group(1), 8) & 0xFF]) if m.group(1)[:1].isdigit()
                                      else m.group(1), marker.group(1))
            by_name[marker.group(1)] = None if name.startswith(b"<") else texts.setdefault(
                (Path(directory) / os.fsdecode(name)).resolve(), [])
        current = by_name[marker.group(1)]
    return {path: hashlib.sha256(" ".join(t for t in _TOKENS.findall(b"\n".join(lines).decode(errors="replace"))
                                          if not t.isspace()).encode()).hexdigest()[:16]
            for path, lines in texts.items()}


def blob_ids(repository: Path, files: Sequence[Path]) -> list[str | None]:
    """Return the git blob id of each file's content, and write the content
    into the repository's object database so it can be fetched again by that
    id. Return None for every file when the tree is not a git repository."""
    if not files:
        return []
    done = subprocess.run(["git", "-C", str(repository), "hash-object", "-w", "--stdin-paths"],
                          input="".join(f"{f}\n" for f in files), capture_output=True, text=True)
    if done.returncode != 0:
        return [None] * len(files)
    ids = done.stdout.split()
    return ids if len(ids) == len(files) else [None] * len(files)


def built_from(repository: Path, blobs: dict[str, str]) -> dict | None:
    """Return the repository's HEAD, and the given source-tree files
    ("source:<path>" with their blob ids) that differ from HEAD's: added,
    changed, or absent there. Return None when the tree is not a git
    repository."""
    head = subprocess.run(["git", "-C", str(repository), "rev-parse", "--verify", "HEAD"],
                          capture_output=True, text=True)
    if head.returncode != 0:
        return None
    paths = {name: name.removeprefix("source:") for name in blobs}
    at_head: dict[str, str] = {}
    if paths:
        listed = subprocess.run(["git", "-C", str(repository), "ls-tree", "-r", "-z", "HEAD", "--",
                                 *sorted(set(paths.values()))], capture_output=True, text=True)
        for item in listed.stdout.split("\0"):
            meta, _, path = item.partition("\t")
            parts = meta.split()
            if len(parts) == 3 and parts[1] == "blob":
                at_head[path] = parts[2]
    differs = sorted(name for name, blob in blobs.items() if at_head.get(paths[name]) != blob)
    return {"commit": head.stdout.strip(), "differsFromCommit": differs}


# Shared objects (include/agent/shared_object.h). A module that joins a shared
# object contains a join record, qtra::detail::JoinRecordOf<Class>::record, for
# each class it joins. write_record finds the records by their symbols,
# computes each object's identity from the headers as seen by this module's
# compilation (shared_identity), writes the identity into the record's
# placeholder and lists the object under "shares". shared_splits is the single
# comparison of identities, and header_differences is the single comparison of
# two builds' headers.

JOIN_MAGIC = b"qtrajoin"
JOIN_SYMBOL = "JoinRecordOf"
IDENTITY_LENGTH = 16
# The define on a compile command that gives a test build a second identity
# (include/agent/shared_object.h).
IDENTITY_VARIANT = "QTRA_SHARED_IDENTITY_VARIANT"
UNWRITTEN_IDENTITY = b"?" * IDENTITY_LENGTH


def join_records(data: bytes) -> list[dict]:
    """Return the join records in a linked module's bytes: for each, its file
    offset, its object's name, its defining header's path as found by the
    compilation, and its identity bytes. The records are found by their
    symbols (a template's static member is placed in a section of its own, so
    it is found by symbol and not by section), and each must begin with its
    magic at its file offset; the magic proves that the placeholder is in the
    file and not filled in at load time."""
    found = []
    for symbol in elf_file.symbols(data, lambda name: JOIN_SYMBOL in name and name.endswith("6recordE")):
        if symbol.table != ".symtab":
            continue
        offset = elf_file.file_offset(data, symbol)
        if data[offset:offset + len(JOIN_MAGIC)] != JOIN_MAGIC:
            raise RuntimeError(f"the join record {symbol.name} does not begin with its magic in the file, so its "
                               "placeholder is not there to be written: the record must be constinit")
        _size, name_length, header_length = struct.unpack_from("<III", data, offset + 8)
        identity_at = offset + 20
        name_at = identity_at + IDENTITY_LENGTH
        header_at = name_at + name_length + 1
        found.append({
            "symbol": symbol.name, "offset": offset, "identityAt": identity_at,
            "object": data[name_at:name_at + name_length].decode("utf-8"),
            "header": data[header_at:header_at + header_length].decode("utf-8"),
            "identity": data[identity_at:identity_at + IDENTITY_LENGTH],
        })
    return found


def shared_identity(header: Path, compilation: tuple[Sequence[str], Path, Path], record: Mapping[str, Any],
                    keys: Mapping[Path, str], seen: Mapping[Path, str] | None = None) -> str:
    """Return the identity of a shared object's code, as seen by one module's
    compilation: the layout digest of the options that decide type layout,
    and, for the defining header and every project header it includes, the
    key and the digest of the header's preprocessed text in this compilation
    (preprocessed_digests, passed as `seen` when the caller has it). The
    headers are sorted by their keys in the interface record just made by the
    same step (`record`, with `keys` from record_and_keys). A define that adds
    a field, on the command line or in the unit before the include, therefore
    gives another identity, and a define not read by any of those headers,
    such as the defines a build adds per target, does not. One -M run on the
    header with the compilation's own command finds the headers. The record
    keys a header read from a host's overlay by its source name, as admission
    compares it, and the preprocessed text is digested with the place macros
    held constant, so the identity does not depend on the folder of a header:
    a build against a host, a plain build and a build in another checkout of
    the same declarations agree. A compilation that defines
    QTRA_SHARED_IDENTITY_VARIANT on its command line adds that name, for a
    test build of a second identity from the same code."""
    arguments, directory, source = compilation
    unit = compile_snippet.CompileEntry(directory, source, None, ())
    own = [token for token in arguments if not compile_snippet._same_file_argument(token, unit)]
    read = headers_read([*own, "-x", "c++"], directory, header)
    if seen is None:
        seen = preprocessed_digests(*compilation)
    parts = [record["layout"]]
    variant = next((token.partition("=")[2] for token in arguments if token.startswith(f"-D{IDENTITY_VARIANT}=")), "")
    if variant:
        parts.append(f"variant:{variant}")
    # The defining header counts wherever it is. Of the headers it includes,
    # only those in the project's trees count, as in the record's comparison.
    defining = Path(header).resolve()
    named: dict[str, str] = {}
    for path in {defining, *(Path(p).resolve() for p in read)}:
        key = keys.get(path)
        if key is None:
            raise RuntimeError(f"{path} is included by {defining} but is not among the headers read by the module's "
                               "compilations, so the record does not hold a digest for it")
        if path == defining or key.startswith(("source:", "build:")):
            # A header not reached by this unit, although other units of the
            # module reached it, does not change the text seen by this unit's
            # compiler, so it is recorded as "not read".
            named[key] = seen.get(path, "not read")
    parts += [f"{key}:{digest}" for key, digest in sorted(named.items())]
    return hashlib.sha256("\n".join(parts).encode()).hexdigest()[:IDENTITY_LENGTH]


def shared_splits(modules: Iterable[tuple[str, Sequence[dict]]]) -> list[dict]:
    """Return the shared objects whose code differs between modules that would
    be in one host together. The rule, here and in the host, is one identity
    per object name. `modules` holds a label and the shares of each module
    (the interface record's "shares", or the joins read in the host). Return
    {"object", "identities": {identity: [labels]}} for each object name whose
    modules hold more than one identity."""
    seen: dict[str, dict[str, list[str]]] = {}
    for label, shares in modules:
        for share in shares or []:
            seen.setdefault(share["object"], {}).setdefault(share["identity"], []).append(label)
    return [{"object": name, "identities": by} for name, by in sorted(seen.items()) if len(by) > 1]


def header_differences(first: dict | None, second: dict | None, names: Iterable[str] | None = None) -> list[str]:
    """Return the headers whose declarations differ between two records, among
    `names` or among the headers in both records. This is the single
    comparison of two builds' headers."""
    a = (first or {}).get("headers", {})
    b = (second or {}).get("headers", {})
    wanted = names if names is not None else sorted(set(a) & set(b))
    return [name for name in wanted if a.get(name, {}).get("digest") != b.get(name, {}).get("digest")]


def retained_runtime(data: bytearray, compilations: Sequence[tuple[Sequence[str], Path, Path]],
                     shares: list[dict]) -> str | None:
    """Write the compiled identity used by a renderer that adopts an existing
    runtime, and return it.

    The drawing translation unit supplies the new callback. The identity
    covers the relocatable objects of everything that stays in use: their
    code, constants, initializers, relocations and symbols, without debug
    information, because debug information does not execute. Link-time
    optimization can put drawing code into a retained caller after
    compilation, so such a build gets an empty identity, and its runtime is not
    transferable. A module without a .qtra_retained section gets None.
    """
    section = next((s for s in elf_file.sections(data) if s.name == ".qtra_retained"), None)
    if section is None:
        return None
    if section.size != 65:
        raise RuntimeError("expected one replacement runtime identity in the linked module")
    data[section.offset:section.offset + section.size] = bytes(section.size)
    parts = []
    drawings = 0
    for args, directory, _source in compilations:
        if "-c" not in args or "-o" not in args:
            return ""
        obj = directory / args[args.index("-o") + 1]
        sections = {s.name for s in elf_file.sections(obj.read_bytes())}
        if any(name.startswith(".gnu.lto_") for name in sections):
            return ""
        if ".qtra_drawing" in sections:
            drawings += 1
            continue
        with tempfile.TemporaryDirectory() as tmp:
            stripped = Path(tmp) / "runtime.o"
            subprocess.run(["objcopy", "--strip-debug", str(obj), str(stripped)], check=True)
            parts.append(hashlib.sha256(stripped.read_bytes()).digest())
    if drawings != 1 or not parts:
        return ""
    digest = hashlib.sha256(b"".join(parts) + json.dumps(shares, sort_keys=True).encode()).hexdigest()
    data[section.offset:section.offset + section.size] = digest.encode("ascii") + b"\0"
    return digest


def joined_header(spelling: str, compilation: tuple[Sequence[str], Path, Path],
                  read: set[Path]) -> Path | None:
    """Resolve the join record's __FILE__ among the headers read by this unit.

    The compiler can write a different prefix into __FILE__ without opening a
    different file. Use its compile command to recover the physical name; two
    headers with the same recorded name would make the join ambiguous.
    """
    arguments, directory, source = compilation
    candidates = {(directory / spelling).resolve()}
    for flag in arguments:
        if flag.startswith(("-ffile-prefix-map=", "-fmacro-prefix-map=")):
            old, sep, new = flag.split("=", 1)[1].partition("=")
            if sep and spelling.startswith(new):
                candidates.add((directory / (old + spelling[len(new):])).resolve())
    matches = candidates & read
    if len(matches) > 1:
        raise RuntimeError(f"several headers read by {source} map to the join header {spelling}: "
                           + ", ".join(str(p) for p in sorted(matches)))
    return next(iter(matches), None)


def keep_declaration(value: Any, where: str = "the declaration") -> dict:
    """Check a module's keep declaration (the record's "keep"), and return it
    in its one form: {"objects": [...], "requests": [{"request": {...},
    "fields": {path: rule}}]}. Raise ValueError for a declaration that does
    not have this form."""
    if not isinstance(value, Mapping):
        raise ValueError(f'{where} must be a JSON object with "objects" and "requests"')
    unknown = sorted(set(value) - {"objects", "requests"})
    if unknown:
        raise ValueError(f"{where} has fields it does not define: {', '.join(unknown)}")
    objects = value.get("objects") or []
    if not isinstance(objects, list) or not all(isinstance(o, str) and o.strip("/") for o in objects):
        raise ValueError(f'{where}: "objects" must be a list of object names or paths of names')
    requests = value.get("requests") or []
    if not isinstance(requests, list):
        raise ValueError(f'{where}: "requests" must be a list')
    seen: set[str] = set()
    for spec in requests:
        if (not isinstance(spec, Mapping) or set(spec) != {"request", "fields"}
                or not isinstance(spec["request"], Mapping) or not isinstance(spec["fields"], Mapping)
                or not spec["fields"]):
            raise ValueError(f'{where}: each request is {{"request": {{...}}, "fields": {{field: rule}}}}')
        for field, rule in spec["fields"].items():
            if rule not in KEEP_RULES:
                raise ValueError(f"{where}: {field}: the rule must be one of {', '.join(KEEP_RULES)}, not {rule!r}")
            if field in seen:
                raise ValueError(f"{where}: {field} is listed twice")
            seen.add(field)
    return {"objects": list(dict.fromkeys(objects)),
            "requests": [{"request": dict(spec["request"]), "fields": dict(spec["fields"])} for spec in requests]}


def declared_keep(data: bytes) -> dict | None:
    """Return the keep declaration of a linked module: the JSON texts written
    by QTRA_KEEP into its .qtra_keep section, one for each translation unit
    with a declaration, merged and checked (keep_declaration). Return None
    without the section. Raise RuntimeError for a declaration that does not
    have the form, so the build that records it fails."""
    section = next((s for s in elf_file.sections(data) if s.name == KEEP_SECTION), None)
    if section is None:
        return None
    merged: dict = {"objects": [], "requests": []}
    for text in bytes(data[section.offset:section.offset + section.size]).split(b"\0"):
        if not text.strip():
            continue
        try:
            one = keep_declaration(json.loads(text), "QTRA_KEEP")
        except ValueError as exc:
            raise RuntimeError(f"the module's QTRA_KEEP does not declare the state kept by a change: {exc}") from exc
        merged["objects"] += one["objects"]
        merged["requests"] += one["requests"]
    try:
        return keep_declaration(merged, "QTRA_KEEP")
    except ValueError as exc:
        raise RuntimeError(f"the module's QTRA_KEEP declarations together are not one declaration: {exc}") from exc


def write_record(binary: Path, compilations: Sequence[tuple[Sequence[str], Path, Path]], places: Places,
                 build_dir: Path | None = None, extra: Mapping[str, Any] | None = None) -> dict:
    """Write a linked module's interface record. This is the single step that
    does so, for a CMake build and for the build oracle: it makes the record
    of the module's compilations (record_for), writes the identity of each
    shared object joined by the module into the join record's placeholder in
    the file and lists the object under "shares", and embeds the record. The
    file is rewritten through a new file and a rename, never in place."""
    record, keys = record_and_keys(compilations, places, build_dir)
    record.update(extra or {})
    data = bytearray(binary.read_bytes())
    joins = join_records(bytes(data))
    shares = []
    seen: dict[int, dict[Path, str]] = {}
    if joins:
        unit_headers = [set(keys) if len(compilations) == 1 else
                        {(c[1] / p).resolve() for p in headers_read(*c)} for c in compilations]
        for join in joins:
            identities = {}
            for c, read in zip(compilations, unit_headers):
                header = joined_header(join["header"], c, read)
                if header is None:
                    continue
                if id(c) not in seen:
                    seen[id(c)] = preprocessed_digests(*c)
                identities[shared_identity(header, c, record, keys, seen[id(c)])] = (c, keys[header])
            if not identities:
                raise RuntimeError(f"join header {join['header']} does not match any header the compilations read")
            if len(identities) > 1:
                raise RuntimeError(f"the units of one module read {join['header']} as different code, "
                                   "so one shared class would have two definitions in it: "
                                   + "; ".join(f"{place_name(c[2], places)} gives {i}" for i, (c, _) in identities.items()))
            identity, (_, header_key) = next(iter(identities.items()))
            data[join["identityAt"]:join["identityAt"] + IDENTITY_LENGTH] = identity.encode("ascii")
            shares.append({"object": join["object"], "header": header_key, "identity": identity})
    shares.sort(key=lambda share: share["object"])
    identity = retained_runtime(data, compilations, shares)
    if identity is not None:
        record["retainedRuntime"] = identity
    if joins or identity is not None:
        scratch = binary.with_name(binary.name + ".shares")
        scratch.write_bytes(bytes(data))
        os.chmod(scratch, binary.stat().st_mode)
        os.replace(scratch, binary)
    record["shares"] = shares
    keep = declared_keep(bytes(data))
    if keep is not None:
        record["keep"] = keep
    embed(binary, record)
    return record


SHARED_OBJECT_HEADER = Path(__file__).resolve().parents[1] / "include" / "agent" / "shared_object.h"
INDEX_NAMES = ("sharedIndexName", "sharedEntryPrefix", "joinerPrefix", "unrecordedPrefix")


def index_names(header: Path = SHARED_OBJECT_HEADER) -> dict[str, str]:
    """Return the names used in the host's index of shared objects, read from
    the header that defines them, so the tools do not keep a copy: the
    index's object name, the prefixes of its entries and of their joins, and
    the prefix of an identity that was never written."""
    found = dict(re.findall(r'inline constexpr const char\* (\w+) = "([^"]*)";', header.read_text()))
    missing = [name for name in INDEX_NAMES if name not in found]
    if missing:
        raise RuntimeError(f"{header} does not define {', '.join(missing)} as an inline constexpr string")
    return {name: found[name] for name in INDEX_NAMES}


def index_joins(tree: Mapping[str, Any], names: Mapping[str, str]) -> list[dict]:
    """Return the shared objects in an object.tree answer for the index (depth
    2), one for each entry: its name, its identity and the paths of the
    modules joined to it, in the form written by include/agent/shared_object.h."""
    found = []
    for entry in tree.get("children") or []:
        name = entry.get("objectName", "")
        if not name.startswith(names["sharedEntryPrefix"]):
            continue
        identity, _space, object_name = name[len(names["sharedEntryPrefix"]):].partition(" ")
        if not identity or not object_name:
            continue
        joiners = [child.get("objectName", "")[len(names["joinerPrefix"]):] for child in entry.get("children") or []
                   if child.get("objectName", "").startswith(names["joinerPrefix"])]
        found.append({"object": object_name, "identity": identity, "joiners": joiners,
                      "unrecorded": identity.startswith(names["unrecordedPrefix"])})
    return found


def record_for(compilations: Sequence[tuple[Sequence[str], Path, Path]], places: Places,
               build_dir: Path | None = None) -> dict:
    """Return the record for one binary, from the compilations that make it
    up.

    `places` lists the trees with their labels, in lookup order. A directory
    that holds a copy of the source tree's headers, such as the overlay used
    to build a module against a host's interface, is labelled "source" too, so
    its files are recorded as the source tree's files."""
    return record_and_keys(compilations, places, build_dir)[0]


def record_and_keys(compilations: Sequence[tuple[Sequence[str], Path, Path]], places: Places,
                    build_dir: Path | None = None) -> tuple[dict, dict[Path, str]]:
    """Return record_for's record and, for each header file read by the
    compilations, its key in the record, by the file's resolved path."""
    headers: dict[str, dict[str, Any]] = {}
    files: dict[str, Path] = {}
    keys: dict[Path, str] = {}
    toolchains: dict[str, tuple[dict, Path]] = {}
    legacy_layouts = set()
    with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
        found = list(pool.map(lambda c: (headers_read(*c), toolchain_record(*c)), compilations))
    for (arguments, _directory, source), (paths, toolchain) in zip(compilations, found):
        toolchains[json.dumps(toolchain, sort_keys=True)] = (toolchain, source)
        legacy_layouts.add(layout_digest(arguments))
        searched = search_directories(arguments)
        for path in paths:
            name = place_name(path, places)
            digest = declarations_digest(Path(path).read_text(errors="replace"))
            entry = headers.setdefault(name, {"digest": digest})
            if entry["digest"] != digest:
                raise RuntimeError(f"{name} was read with two different contents while recording one "
                                   "binary: from the source tree and from a copy of it, or edited "
                                   "during the build")
            files.setdefault(name, Path(path).resolve())
            keys[Path(path).resolve()] = name
            spelled = spelled_name(path, searched)
            if spelled is not None and spelled not in entry.setdefault("as", []):
                entry["as"].append(spelled)
    if len(toolchains) != 1:
        raise RuntimeError("the compilations of one binary disagree on the compiler, C++ ABI or layout options: "
                           + "; ".join(f"{source}: {record}" for record, source in toolchains.values()))
    toolchain, _ = next(iter(toolchains.values()))
    # A binary built through several compiler aliases may have one real
    # toolchain and still several legacy layout digests, one for each driver
    # name. The record keeps all of them joined, so a host with a legacy reader
    # refuses the module instead of trusting one of them.
    legacy_layout = "+".join(sorted(legacy_layouts))
    repository = next((tree for label, tree in reversed(places) if label == "source"), None)
    project = sorted(name for name in headers if name.startswith("source:"))
    units = {place_name(source, places): Path(source).resolve() for _a, _d, source in compilations}
    project_units = sorted(name for name in units if name.startswith("source:"))
    source_blobs: dict[str, str] = {}
    if repository is not None:
        for name, blob in zip(project, blob_ids(repository, [files[n] for n in project])):
            if blob is not None:
                headers[name]["blob"] = blob
        for name, blob in zip(project_units, blob_ids(repository, [units[n] for n in project_units])):
            if blob is not None:
                source_blobs[name] = blob
    for name, entry in headers.items():
        if "as" in entry:
            entry["as"].sort()
        if name in NOT_COMPARED:
            entry["compared"] = False
    record: dict[str, Any] = {
        "headers": headers, "layout": legacy_layout, "toolchain": toolchain, "digest": DIGEST_METHOD,
        "sources": sorted(units),
    }
    if build_dir is not None:
        record["buildDir"] = str(build_dir.resolve())
        if repository is not None:
            record["sourceDir"] = str(repository)
    if source_blobs:
        record["sourceBlobs"] = source_blobs
    if repository is not None:
        revision = built_from(repository, {**{n: headers[n]["blob"] for n in project if "blob" in headers[n]},
                                           **source_blobs})
        if revision is not None:
            record["revision"] = revision
    return record, keys


def compilations_of(build_dir: Path, target: str) -> list[tuple[list[str], Path, Path]]:
    marker = f"CMakeFiles/{target}.dir/"
    entries = [e for e in compile_snippet.load_database(build_dir / "compile_commands.json")
               if e.output and marker in e.output]
    if not entries:
        raise RuntimeError(f"the database does not have a compilation of target {target}")
    return [(list(e.arguments), e.directory, e.file) for e in entries]


def embed(binary: Path, record: dict) -> None:
    """Write the record into the binary as the section SECTION; the loader
    does not map that section."""
    with tempfile.NamedTemporaryFile("w", suffix=".json") as data:
        json.dump(record, data, sort_keys=True, separators=(",", ":"))
        data.flush()
        subprocess.run(["objcopy", "--remove-section", SECTION, "--add-section",
                        f"{SECTION}={data.name}", "--set-section-flags",
                        f"{SECTION}=readonly,contents", str(binary)], check=True)


# The record's fields about the origin of a binary and how it was built: the
# tree and commit, the units' blobs, the build directory, the unit whose flags
# were taken by the build oracle (context) and the oracle's options
# (oracleOptions). agentctl reads the last three to build a module again the
# same way (rebuild_joiner). Their effect on the module's behaviour (its
# flags, optimization, access control and the configuration of its build
# tree) is in the compiled code and in the headers' digests, and same_code and
# admission compare those directly. Admission and same_code therefore do not
# compare these fields, so two builds of the same code by the oracle with
# different options, or by the oracle and by CMake, count as the same code.
PROVENANCE = ("revision", "sourceBlobs", "sourceDir", "buildDir", "context", "oracleOptions")
# The fields outside PROVENANCE written by the record step for every module
# (record_and_keys, write_record). A record without one of them was written by
# a version of the step older than the field, such as a module recorded before
# the toolchain field existed; same_code compares such a field only when both
# records have it.
WRITTEN_FOR_EVERY_MODULE = ("headers", "layout", "toolchain", "digest", "sources", "shares")
# The note that identifies a build by a hash of the whole linked file, debug
# information included, so a unit compiled again after a header edit that only
# moved line numbers gets a different build ID with the same code.
BUILD_ID_NOTE = ".note.gnu.build-id"


def same_code(installed: Path, built: Path) -> dict:
    """Return whether a module built again runs the same code as the installed
    one, so that bringing it up may keep the installed generation. Two files
    run the same code when every section mapped by the loader has the same
    name, type, flags, address and bytes, except the build ID note; when their
    symbol tables (.symtab and its strings, with the names of the functions
    reached by the patch service) are equal; and when their
    interface records are equal outside PROVENANCE. A field written by the
    record step for every module (WRITTEN_FOR_EVERY_MODULE) and missing from
    one record does not decide, because the step that wrote that record
    predates the field. A build of unchanged code from a later commit, or of a
    unit compiled again after a header edit that did not change any code,
    differs only in the record's provenance, the build ID and the debug
    information.

    The result has "same", "identical" (the files are equal byte for byte),
    "differs" (each difference between the files, listed once: a PROVENANCE
    field by its name, "record:<field> only in the installed file" or "...
    built file" for a field missing from one record, "record:<field>" for its
    other fields, "build ID", "mapped section <name>", "symbol table", and
    "unmapped sections" for the debug information and the like), and
    "deciding" (the entries of "differs" that make the code differ)."""
    a, b = elf_file.read(installed), elf_file.read(built)
    if a == b:
        return {"same": True, "identical": True, "differs": [], "deciding": []}
    # A file that is not an ELF object, such as the output left by a failed
    # link, does not run the same code, so the result is not "same"; refusing
    # to load it is the host's decision.
    for data, which in ((a, "the installed file"), (b, "the built file")):
        try:
            for section in elf_file.sections(data):
                elf_file.section_contents(data, section)
        except (elf_file.ElfError, struct.error, ValueError, IndexError) as error:
            return {"same": False, "identical": False, "differs": [f"{which} is not an ELF object: {error}"],
                    "deciding": [f"{which} is not an ELF object: {error}"]}
    differs: list[str] = []
    contents = elf_file.section_contents

    def mapped(data: bytes) -> dict[str, list[tuple]]:
        # The linker can retain several allocated sections with the same name.
        # Compare each one at the address where the loader maps it.
        by_name: dict[str, list[tuple]] = {}
        for section in elf_file.sections(data):
            if section.flags & elf_file.SHF_ALLOC:
                by_name.setdefault(section.name, []).append((section.address, section.size, section.type,
                                                            section.flags, contents(data, section)))
        return {name: sorted(entries) for name, entries in by_name.items()}

    ma, mb = mapped(a), mapped(b)
    for name in sorted(set(ma) | set(mb)):
        if ma.get(name) != mb.get(name):
            differs.append("build ID" if name == BUILD_ID_NOTE else f"mapped section {name}")
    tables = lambda data: [(s.name, contents(data, s)) for s in elf_file.sections(data) if s.name in (".symtab", ".strtab")]
    if tables(a) != tables(b):
        differs.append("symbol table")
    # When a field written by the record step for every module
    # (WRITTEN_FOR_EVERY_MODULE) is in only one record, the step that made the
    # other record is older than the field. Admission judges whether such a
    # record is enough for a host, so the field does not decide here. Any other
    # field in only one record is written by the step only where it applies (a
    # retained runtime, a declaration), and it decides; so does a field in both
    # records that differs, and a record present in only one file.
    ra, rb = read(installed), read(built)
    if (ra is None) != (rb is None):
        differs.append(f"interface record only in the {'installed' if ra is not None else 'built'} file")
        ra = rb = None
    ra, rb = ra or {}, rb or {}
    for field in sorted(set(ra) | set(rb)):
        if ra.get(field) == rb.get(field):
            continue
        if field in PROVENANCE:
            differs.append(field)
        elif (field in ra) != (field in rb) and field in WRITTEN_FOR_EVERY_MODULE:
            differs.append(f"record:{field} only in the {'installed' if field in ra else 'built'} file")
        else:
            differs.append(f"record:{field}")
    unmapped = lambda data: [(s.name, contents(data, s)) for s in elf_file.sections(data)
                             if not s.flags & elf_file.SHF_ALLOC and s.name not in (".symtab", ".strtab", SECTION, ".shstrtab")]
    if unmapped(a) != unmapped(b):
        differs.append("unmapped sections")
    deciding = [d for d in differs if d.startswith(("mapped section", "interface record only")) or d == "symbol table"
                or (d.startswith("record:") and " only in the " not in d)]
    return {"same": not deciding, "identical": False, "differs": differs, "deciding": deciding}


def read(binary: Path) -> dict | None:
    """Return the record in a binary, or None. The loader does not map the
    section, so the record is dumped from the file."""
    with tempfile.TemporaryDirectory() as directory:
        out = Path(directory) / "record.json"
        done = subprocess.run(["objcopy", "--dump-section", f"{SECTION}={out}", str(binary),
                               str(Path(directory) / "copy")], capture_output=True)
        text = out.read_bytes().rstrip(b"\0") if done.returncode == 0 and out.exists() else b""
    return json.loads(text) if text else None


# The comparison. The host's comparison is in src/agent/module_interface.cpp;
# admits() implements the same rule for a tool that decides before it asks the
# host.

def _spellings(record: dict) -> dict[str, list[str]]:
    index: dict[str, list[str]] = {}
    for name, entry in record.get("headers", {}).items():
        for spelled in entry.get("as", []):
            index.setdefault(spelled, []).append(name)
    return index


def has_toolchain(record: Mapping[str, Any]) -> bool:
    t = record.get("toolchain")
    return (isinstance(t, dict) and isinstance(t.get("layoutFlags"), list)
            and all(isinstance(f, str) for f in t["layoutFlags"])
            and all(isinstance(t.get(k), str) and t[k] for k in ("compiler", "version", "cxxAbi")))


def admits(module: dict | None, host: dict | None, accept: Iterable[str] = ()) -> dict:
    """Return whether a host whose record is `host` admits a module whose
    record is `module`, given the headers whose differences are accepted by
    the load.

    Return {"admitted": bool or None, "by": "interface" | "accepted" | None,
    "compared": n, "differing": [...], "accepted": [...], "reason": text};
    toolchainCompared reports whether the producer's compiler, version and
    ABI were checked, and toolchainNote reports the checks missing from a
    legacy reader.
    admitted is None when the records do not settle it: a host without a record
    decides by its own check, and a module without one is refused unless the
    load accepts it unchecked."""
    verdict: dict[str, Any] = {"admitted": None, "by": None, "compared": 0, "differing": [],
                               "accepted": [], "reason": ""}
    if host is None:
        verdict["reason"] = "the host does not have an interface record, so its own check decides"
        return verdict
    if module is None:
        verdict["reason"] = "the module does not have an interface record"
        return verdict
    verdict["admitted"] = False
    verdict["toolchainCompared"] = False
    if "toolchain" not in host:
        verdict["toolchainNote"] = ("the host's native reader does not compare the producer compiler family, "
                                    "version or effective C++ ABI")
    if module.get("digest") != host.get("digest"):
        verdict["reason"] = (f"the two records were made by different versions of tools/module_interface.py "
                             f"(\"{module.get('digest')}\" and \"{host.get('digest')}\"), so their digests "
                             "do not compare")
        return verdict
    if "toolchain" in host:
        for role, record in (("module", module), ("host", host)):
            if not has_toolchain(record):
                verdict["reason"] = f"the {role} interface record lacks the compiler version, C++ ABI version or layout options"
                return verdict
        verdict["toolchainCompared"] = True
        if module["toolchain"] != host["toolchain"]:
            verdict["reason"] = (f"the compiler, C++ ABI or options that decide type layout differ (module "
                                 f"{module['toolchain']}, host {host['toolchain']})")
            return verdict
    elif module.get("layout") != host.get("layout"):
        verdict["reason"] = "the legacy layout digests differ"
        return verdict
    accepted = set(accept)
    own = host.get("headers", {})
    spellings = _spellings(host)
    for name, entry in sorted(module.get("headers", {}).items()):
        if entry.get("compared") is False:
            continue
        matches = sorted({name} & own.keys() | {h for s in entry.get("as", []) for h in spellings.get(s, [])})
        matches = [h for h in matches if own[h].get("compared") is not False]
        if not matches:
            continue
        verdict["compared"] += 1
        for match in matches:
            if own[match]["digest"] == entry["digest"]:
                continue
            shown = match if match == name else f"{match} (read by the module as {name})"
            if match in accepted or name in accepted:
                verdict["accepted"].append(shown)
            else:
                verdict["differing"].append(shown)
    if verdict["differing"]:
        verdict["reason"] = (f"{len(verdict['differing'])} of the {verdict['compared']} headers both were "
                             f"compiled with differ: {', '.join(verdict['differing'])}")
        return verdict
    verdict["admitted"] = True
    verdict["by"] = "accepted" if verdict["accepted"] else "interface"
    verdict["reason"] = (f"the {verdict['compared']} headers both were compiled with agree"
                         + (f", except {', '.join(verdict['accepted'])}, a difference accepted by the load"
                            if verdict["accepted"] else ""))
    return verdict


# A running host's record, and the headers listed in it.

def listening_sockets(pid: int) -> list[str]:
    """Return the paths of a process's listening Unix sockets, read from
    /proc. A host can listen on more sockets than its agent's, such as an
    accessibility bus."""
    inodes = set()
    for fd in Path(f"/proc/{pid}/fd").iterdir():
        try:
            target = os.readlink(fd)
        except OSError:
            continue
        if target.startswith("socket:["):
            inodes.add(target[8:-1])
    found = []
    for line in Path("/proc/net/unix").read_text().splitlines()[1:]:
        fields = line.split()
        # Num RefCount Protocol Flags Type St Inode Path; a listening socket
        # has __SO_ACCEPTCON (0x10000) in its flags. An abstract socket does not
        # have a path for this client to connect to.
        if len(fields) >= 8 and fields[6] in inodes and int(fields[3], 16) & 0x10000 \
                and not fields[7].startswith("@"):
            found.append(fields[7])
    return found


def agent_client_of(pid: int) -> Any:
    """Return a connected agentctl client of the agent running in process
    `pid`: the client of the listening socket that answers hello with that
    PID."""
    from agentctl import AgentClient, ProtocolError  # noqa: PLC0415
    for path in listening_sockets(pid):
        client = AgentClient(path, timeout=20)
        try:
            client.connect()
            if client.request("hello", {}).get("pid") == pid:
                return client
        except (OSError, ProtocolError, ValueError, TimeoutError):
            pass
        client.close()
    raise RuntimeError(f"process {pid} does not run an agent reachable by this user on a Unix socket")


def host_record(host: str | Path | None = None, client: Any = None) -> tuple[dict | None, dict]:
    """Return the interface record of a host, and where it was found.

    `host` is a running host's PID or socket, or an executable. A running
    host's record is read from its process's executable (/proc/<pid>/exe);
    the host checks modules against this same record. A host built where
    CMake did not find Python does not have a record. `client` is a connected
    agentctl client of that host, when the caller has one. The location
    includes the host's build id: the one reported by a running host, or the
    one in the executable's build-id note (None when the note is missing)."""
    text = str(host) if host is not None else ""
    pid: int | None = int(text) if text.isdigit() else None
    path = Path(text)
    if client is None and pid is None and path.is_file():
        from read_build_id import BuildIdError, read_build_id  # noqa: PLC0415
        try:
            build_id: str | None = read_build_id(path)
        except BuildIdError:
            build_id = None
        return read(path), {"from": str(path.resolve()), "buildId": build_id}
    from agentctl import AgentClient  # noqa: PLC0415
    own_client = None
    if client is None:
        if pid is not None:
            client = own_client = agent_client_of(pid)
        else:
            client = own_client = AgentClient(text, timeout=20)
            client.connect()
    try:
        hello = client.request("hello", {})
        if hello.get("uid") != os.getuid():
            raise RuntimeError("the host does not run as this user")
        exe = Path(f"/proc/{hello['pid']}/exe")
        record = read(exe)
        return record, {"from": str(exe) if record is not None else None, "pid": hello["pid"],
                         "buildId": hello.get("buildId")}
    finally:
        if own_client is not None:
            own_client.close()


def overlay(record: dict, repository: Path, under: Path, *, historical: bool = False) -> Path:
    """Return a directory that holds the source-tree headers listed in a
    host's record, each at its place in the tree and fetched from the
    repository by blob id: the host's project headers as they were when the
    host was built.

    For new snippets, the headers excluded from admission are left out, so the
    snippets compile against the tree's own agent_abi.h and check
    struct_size. A historical build (historical=True) uses every recorded
    source header, to reproduce the host's code. Compiles against the same
    headers share one directory."""
    wanted = {name.partition(":")[2]: entry for name, entry in record.get("headers", {}).items()
              if name.startswith("source:") and (historical or entry.get("compared") is not False)}
    missing = sorted(name for name, entry in wanted.items() if not entry.get("blob"))
    if missing:
        raise RuntimeError("the host's record does not give a git blob id for " + ", ".join(missing)
                           + ", so their text cannot be fetched; a record made outside a git repository "
                             "does not have blob ids")
    key = hashlib.sha256(json.dumps(sorted((n, e["blob"]) for n, e in wanted.items())).encode()).hexdigest()[:16]
    root = under / key
    if root.is_dir():
        return root
    under.mkdir(parents=True, exist_ok=True)
    staging = Path(tempfile.mkdtemp(prefix=f".{key}-", dir=under))
    try:
        names = sorted(wanted)
        done = subprocess.run(["git", "-C", str(repository), "cat-file", "--batch"],
                              input="".join(f"{wanted[n]['blob']}\n" for n in names).encode(),
                              capture_output=True, check=True)
        data = done.stdout
        absent: list[str] = []
        for name in names:
            header, _, data = data.partition(b"\n")
            fields = header.split()
            if len(fields) == 2 and fields[1] == b"missing":
                absent.append(f"{name} ({wanted[name]['blob']})")
                continue
            size = int(fields[2])
            target = staging / name
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(data[:size])
            data = data[size + 1:]
        if absent:
            raise RuntimeError(f"{repository} does not hold the blobs of " + ", ".join(absent)
                               + ". A header that was never committed is kept in the object database "
                                 "only until git gc prunes unreachable objects")
        try:
            staging.rename(root)
        except OSError:
            if not root.is_dir():
                raise
    finally:
        if staging.exists():
            shutil.rmtree(staging)
    return root


def overlay_path(path: Path, overlay_root: Path, source_tree: Path) -> Path | None:
    """Return the same source-tree path in the overlay, or None when it does
    not exist there."""
    try:
        counterpart = overlay_root / path.resolve().relative_to(source_tree)
    except ValueError:
        return None
    return counterpart if counterpart.exists() else None


def search_path_with(arguments: Sequence[str], overlay_root: Path, source_tree: Path,
                     directory: Path | None = None) -> list[str]:
    """Return the compile command with the overlay's counterpart of each
    search directory inside the source tree placed right before that
    directory, so a header held by the overlay is found there and any other
    header is found where it was before. A relative directory is resolved
    against `directory`, where the compile runs."""
    where = directory if directory is not None else Path.cwd()
    out: list[str] = []
    index = 0
    while index < len(arguments):
        token = arguments[index]
        for flag in ("-iquote", "-I"):
            searched = None
            if token == flag and index + 1 < len(arguments):
                searched = arguments[index + 1]
            elif token.startswith(flag) and len(token) > len(flag):
                searched = token[len(flag):]
            if searched is None:
                continue
            counterpart = overlay_path(where / searched, overlay_root, source_tree)
            if counterpart is not None and counterpart.is_dir():
                out += [flag, str(counterpart)]
            break
        out.append(token)
        index += 1
    return out


def record_target(build_dir: Path, target: str, binary: Path | None) -> dict:
    """Return the record of a CMake target, from the source tree as it is, and
    write it into `binary` when one is given."""
    if binary is not None:
        return write_record(binary, compilations_of(build_dir, target), trees(build_dir), build_dir)
    return record_for(compilations_of(build_dir, target), trees(build_dir), build_dir)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)
    target = sub.add_parser("target", help="record a CMake target's binary, after it links")
    target.add_argument("--build-dir", type=Path, required=True)
    target.add_argument("--target", required=True)
    target.add_argument("--binary", type=Path,
                        help="the target's linked file, where the record is written")
    show = sub.add_parser("show", help="print the record of a binary, or of a running host given "
                                       "by its PID or socket")
    show.add_argument("binary")
    check = sub.add_parser("check", help="say whether a host would admit a module, from their records")
    check.add_argument("module", type=Path)
    check.add_argument("--host", required=True, help="a running host's PID or socket, or an executable")
    check.add_argument("--accept-header", action="append", default=[],
                       help="a header with a difference accepted by the load (snippet.load acceptHeaders)")
    args = parser.parse_args()
    try:
        if args.command == "target":
            record_target(args.build_dir.resolve(), args.target,
                          args.binary.resolve() if args.binary else None)
            return 0
        if args.command == "check":
            host, found = host_record(args.host)
            verdict = admits(read(args.module), host, args.accept_header)
            print(json.dumps({**verdict, "hostRecord": found}, indent=1))
            return 0 if verdict["admitted"] else 1
        record, _found = host_record(args.binary)
        if record is None:
            print(f"{args.binary} does not have an interface record", file=sys.stderr)
            return 1
        print(json.dumps(record, indent=1, sort_keys=True))
        return 0
    except (RuntimeError, subprocess.CalledProcessError, OSError) as exc:
        print(f"module_interface: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
