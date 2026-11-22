#!/usr/bin/env python3
"""The host interface a module was compiled against, and the one a host was
built from.

A module reads the host's types at offsets fixed when it is compiled, so what
decides whether it may run in a host is whether the declarations it compiled
against are the ones the host was built from. That is recorded on both sides
in the same form, by this file and nothing else:

    {"headers": {path: {"digest": d, "blob": b, "as": [spelled, ...],
                        "compared": false}},
     "layout": digest, "toolchain": {...}, "digest": method, "sources": [path, ...], "sourceDir": dir, "buildDir": dir,
     "context": path, "oracleOptions": {"extra": [...], "optimization": o, "respectAccessControl": b},
     "sourceBlobs": {path: b}, "revision": {"commit": c, "differsFromCommit": [path, ...]},
     "shares": [{"object": name, "header": path, "identity": i}, ...]}

  headers  every header the compiler read, keyed by where it is: its path in
           the source tree ("source:include/agent/patch_manager.h") or the
           build tree ("build:generated/x.h"), and anything else (Qt, the C++
           and C libraries) by absolute path.
    digest   of the header's text with comments removed and whitespace
             collapsed, so editing a comment or reformatting leaves it equal.
             This is what is compared.
    blob     the git blob id of the header's content, for a header in the
             source tree, so the text can be fetched again from the
             repository; recording writes the blob into the object database.
    as       how the source spelled it, when it was found through a -I or
             -iquote directory ("include:agent/patch_manager.h"), so another
             checkout, or a changed copy placed earlier on the search path,
             is compared with the host's.
    compared false for a header the check leaves out:
             include/agent/agent_abi.h, whose structures are versioned by
             their struct_size fields, which the host and the module check.
  layout   the historical digest of the driver's basename and layout options.
           Old readers compare it and shared object identities still use it.
  toolchain  the actual producer compiler family and version, effective C++
             ABI version, and the options that decide type layout.
  sources  the translation units, named like headers. sourceDir and buildDir
           give the actual directories even when the compiler remaps paths in
           debug information and __FILE__. A module the build oracle built also records
           the unit whose flags it took (context, named like a header) and the
           oracle's options (oracleOptions: extra, optimization,
           respectAccessControl), with which agentctl builds it again.
  sourceBlobs  the git blob id of each translation unit in the source tree, written
           into the object database as the headers' are, so the exact text a
           binary was compiled from can be fetched again, also when it was never
           committed.
  revision the source tree's HEAD when the binary was recorded (commit), and
           the recorded files in the source tree whose content is not HEAD's
           (differsFromCommit): empty when the binary was built from that
           commit's files as committed. A host reports it in hello as builtFrom.
           A tool that needs a function's code as the host has it takes the
           unit by its blob; the commit is for reading the history around it.
  shares   the objects the module shares with other modules
           (include/agent/shared_object.h), one per class it joins: the
           object's name, the header that defines the class, and the identity
           of that code as this module compiled it, which write_record also
           writes into the module's join record. Empty when it joins none.
           shared_splits compares identities; admission does not.
  keep     what a change to the running host keeps of the module, as the
           module declares it in its source (QTRA_KEEP,
           include/agent/module_handover.h): {"objects": [name or path of
           names, ...], "requests": [{"request": {...}, "fields": {path:
           rule}}, ...]}, checked by keep_declaration, which names the rules
           (KEEP_RULES). agentctl's checks before and after a change read it
           from each installed generation's file (tools/host_state.py).
           Absent when the module declares nothing.

Two records agree when every header both read has the same digest, and the
layouts agree. sourceBlobs, revision, buildDir, context and oracleOptions
describe where a binary came from and how it was built, and are not compared
(PROVENANCE). Both read a header when they name the same file by either name:
the same path, or a spelling in common, so a file one side reached through a
search directory and the other by a relative path is still compared. A header
only one side read decides nothing about the other's types.

The record is written into the ELF file as a section the loader never maps,
.qtra_interface, so the host reads it from the file without running anything
in the module, and the host reads its own from /proc/self/exe, which a rebuild
cannot replace under a running process. The host's comparison is
src/agent/module_interface.cpp; admits() here is the same rule for tools that
decide before asking the host, and tests/test_module_interface.py checks the
two give the same answers.

What is compared depends on header contents and compile options only. It does
not depend on the host binary, so building a module does not need the host
linked, and relinking the host without changing a header leaves every record's
comparison as it was.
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

# Run as a script, this file is also the module module_interface, so a module that
# imports module_interface gets this one, with the same classes.
if __name__ == "__main__":
    sys.modules.setdefault("module_interface", sys.modules[__name__])

sys.path.insert(0, str(Path(__file__).resolve().parent))
import compile_snippet  # noqa: E402
from cpu_weight import run_in_background  # noqa: E402
import elf_file  # noqa: E402

SECTION = ".qtra_interface"
# The section QTRA_KEEP puts a module's declaration in (keep).
KEEP_SECTION = ".qtra_keep"
# The rules a declared field follows from the reading before a change to the
# one after it (tools/host_state.py compares by them).
KEEP_RULES = {
    "equal": "the value after equals the value before",
    "rising": "a number that is the same or larger after",
    "changes": "the value may change; both values are reported",
}
# How a header's digest is made. A running host keeps the record it was built
# with for as long as it runs, so a record made another way is reported as
# such and not as differing headers.
DIGEST_METHOD = "declarations without comments, whitespace collapsed"
# Left out of the comparison, because struct_size versions its structures.
NOT_COMPARED = frozenset({"source:include/agent/agent_abi.h"})


# Kept unchanged for native readers built before toolchain evidence and for
# existing shared class identities.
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


def trees(build_dir: Path) -> list[tuple[str, Path]]:
    """The build and source trees of a build directory, the build tree first,
    since it sits inside the source tree."""
    cache = (build_dir / "CMakeCache.txt").read_text().splitlines()
    source = next(line.split("=", 1)[1] for line in cache
                  if line.startswith("CMAKE_HOME_DIRECTORY"))
    return [("build", build_dir.resolve()), ("source", Path(source).resolve())]


def search_directories(arguments: Sequence[str]) -> list[Path]:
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


def place_name(path: Path | str, places: Places) -> str:
    """A file named by its place in the source or build tree, or by its
    absolute path outside them."""
    resolved = Path(path).resolve()
    for label, tree in places:
        try:
            return f"{label}:{resolved.relative_to(tree)}"
        except ValueError:
            continue
    return str(resolved)


def spelled_name(path: Path | str, searched: Sequence[Path]) -> str | None:
    """How a source names a header it reaches through a search directory: its
    path below the first such directory that holds it."""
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
    """Ask this unit's compiler for its version and the ABI its options select.

    Run the unit's driver or launcher from its own directory with the same
    compiler options. Use an empty unit and leave out forced headers and
    overrides of the compiler macros this probe reads.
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
    """One compilation's command without what makes it compile, link or write
    a depfile, and without its source: what is left runs the preprocessor with
    the compilation's own options and defines."""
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
    """Every header one compilation reads, by preprocessing it with -M.

    The compiler is asked again rather than read from the build's own depfiles,
    which Ninja consumes into its log while the build runs."""
    with tempfile.NamedTemporaryFile(suffix=".d") as depfile:
        run_in_background(preprocessor_command(arguments, directory, source) + ["-M", "-MF", depfile.name, str(source)],
                          cwd=directory, check=True, stdout=subprocess.DEVNULL)
        text = Path(depfile.name).read_text().replace("\\\n", " ")
    return [p for p in shlex.split(text.partition(":")[2])
            if not p.endswith((".cpp", ".cc", ".c")) and Path(p).resolve() != source.resolve()]


# The builtin macros whose value depends on where a file is, how deep or how
# often it is included, or when it is compiled, and not on what it declares.
# preprocessed_digests holds each constant, so a checkout in another folder, a
# header read from a host's overlay, a comment that moves lines or another
# include order leaves a digest equal.
PLACE_MACROS = {"__FILE__": '""', "__BASE_FILE__": '""', "__FILE_NAME__": '""', "__LINE__": "0",
                "__INCLUDE_LEVEL__": "0", "__COUNTER__": "0", "__DATE__": '""', "__TIME__": '""',
                "__TIMESTAMP__": '""'}
_LINE_MARKER = re.compile(rb'# \d+ "((?:[^"\\]|\\.)*)"')
_MARKER_ESCAPE = re.compile(rb'\\([0-7]{1,3}|.)')


def preprocessed_digests(arguments: Sequence[str], directory: Path, source: Path) -> dict[Path, str]:
    """For one compilation, what the compiler saw from each file it read: the
    digest of the text the preprocessor made of that file, by the file's
    resolved path. That text has every macro expanded and every conditional
    section decided as this compilation defines them, on its command line, in
    the headers read before and in the unit itself, so a define that changes a
    class changes the digest of the header that declares it, and a define no
    line of the file reads leaves it as it was. Each run of whitespace counts
    as one space, string literals stay as they are, and the macros in
    PLACE_MACROS are held constant. The preprocessor's line markers say which
    file each line came from."""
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
    """The git blob id of each file's content, written into the repository's
    object database so the content can be fetched again by that id. None for
    every file when the tree is not a git repository."""
    if not files:
        return []
    done = subprocess.run(["git", "-C", str(repository), "hash-object", "-w", "--stdin-paths"],
                          input="".join(f"{f}\n" for f in files), capture_output=True, text=True)
    if done.returncode != 0:
        return [None] * len(files)
    ids = done.stdout.split()
    return ids if len(ids) == len(files) else [None] * len(files)


def built_from(repository: Path, blobs: dict[str, str]) -> dict | None:
    """The repository's HEAD, and which of the named source-tree files
    ("source:<path>" with their blob ids) differ from HEAD's: added, changed,
    or absent there. None when the tree is not a git repository."""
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
# object carries a join record, qtra::detail::JoinRecordOf<Class>::record, for
# each class it joins; write_record finds them by their symbols, computes each
# object's identity from what this module's compilation saw of the headers
# (shared_identity), writes it into the record's placeholder and lists the
# object under "shares". The one comparison of identities is shared_splits,
# and the one comparison of two builds' headers is header_differences.

JOIN_MAGIC = b"qtrajoin"
JOIN_SYMBOL = "JoinRecordOf"
IDENTITY_LENGTH = 16
# The define on a compile command that gives a test build a second identity
# (include/agent/shared_object.h).
IDENTITY_VARIANT = "QTRA_SHARED_IDENTITY_VARIANT"
UNWRITTEN_IDENTITY = b"?" * IDENTITY_LENGTH


def join_records(data: bytes) -> list[dict]:
    """The join records in a linked module's bytes: for each, its file offset,
    its object's name, its defining header's path as the compilation found it,
    and its identity bytes. The records are found by their symbols (a template's
    static member is placed in a section of its own, so it is found by symbol and
    not by section), and each must begin with its magic at its file offset, which
    proves the placeholder is in the file and not filled in at load time."""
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
    """The identity of the code a shared object is made from, as one module's
    compilation saw it: the layout digest of the options that decide type
    layout, and for the defining header and every project header it includes,
    sorted by the key the interface record the same step has just made names
    it by (`record`, with `keys` from record_and_keys), the key and the digest
    of what this compilation's preprocessor made of it (preprocessed_digests,
    passed as `seen` when the caller has it). So a define that adds a field,
    on the command line or in the unit before the include, gives another
    identity, and a define none of those headers reads, such as the ones a
    build adds per target, does not. One -M run on the header with the
    compilation's own command finds the headers. The record names a header
    read from a host's overlay by its source name, as admission compares it,
    and the preprocessor's text is digested with the place macros held
    constant, so the identity does not depend on the folder a header was read
    from: a build against a host, a plain build and a build in another
    checkout of the same declarations agree. A compilation that defines
    QTRA_SHARED_IDENTITY_VARIANT on its command line adds that name, for a test
    build of a second identity from the same code."""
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
    # The defining header counts wherever it is; of the headers it includes,
    # those of the project's trees, as the record's comparison does.
    defining = Path(header).resolve()
    named: dict[str, str] = {}
    for path in {defining, *(Path(p).resolve() for p in read)}:
        key = keys.get(path)
        if key is None:
            raise RuntimeError(f"{path}, which {defining} includes, is not among the headers the module's "
                               "compilations read, so the record holds no digest for it")
        if path == defining or key.startswith(("source:", "build:")):
            # A header this unit never reached, while its others did, adds
            # nothing to what the compiler saw.
            named[key] = seen.get(path, "not read")
    parts += [f"{key}:{digest}" for key, digest in sorted(named.items())]
    return hashlib.sha256("\n".join(parts).encode()).hexdigest()[:IDENTITY_LENGTH]


def shared_splits(modules: Iterable[tuple[str, Sequence[dict]]]) -> list[dict]:
    """Where modules that would be in one host together disagree about the code
    of an object they share: the rule is equality of one identity per object
    name, here and in the host. `modules` holds a label and the shares of each
    (the interface record's "shares", or the joins read in the host). Returns
    {"object", "identities": {identity: [labels]}} for each object name whose
    modules hold more than one identity."""
    seen: dict[str, dict[str, list[str]]] = {}
    for label, shares in modules:
        for share in shares or []:
            seen.setdefault(share["object"], {}).setdefault(share["identity"], []).append(label)
    return [{"object": name, "identities": by} for name, by in sorted(seen.items()) if len(by) > 1]


def header_differences(first: dict | None, second: dict | None, names: Iterable[str] | None = None) -> list[str]:
    """The headers whose declarations differ between two records, among `names`
    or among those both hold: the one comparison of two builds' headers."""
    a = (first or {}).get("headers", {})
    b = (second or {}).get("headers", {})
    wanted = names if names is not None else sorted(set(a) & set(b))
    return [name for name in wanted if a.get(name, {}).get("digest") != b.get(name, {}).get("digest")]


def retained_runtime(data: bytearray, compilations: Sequence[tuple[Sequence[str], Path, Path]],
                     shares: list[dict]) -> str | None:
    """Write the compiled identity used by a renderer adopting an existing runtime.

    The drawing translation unit supplies the new callback. Compare the actual
    relocatable objects for everything that stays in use, including their code,
    constants, initializers, relocations and symbols. Debug info does not execute.
    Link-time optimization can put drawing code into a retained caller after
    compilation; leave that build without a transferable identity.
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
    """Resolve the join record's __FILE__ among the headers this unit read.

    The compiler can write a different prefix into __FILE__ without changing
    which file it opens. Use its compile command to recover the physical name;
    two headers with the same recorded name would make the join ambiguous.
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
    """A module's declaration of what a change keeps of it (the record's
    "keep"), checked and in its one form: {"objects": [...], "requests":
    [{"request": {...}, "fields": {path: rule}}]}. Raises ValueError for one
    that does not follow it."""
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
    """What a linked module declares a change keeps of it: the JSON text
    QTRA_KEEP put in its .qtra_keep section, one per translation unit that
    declares, merged and checked (keep_declaration). None without the
    section. Raises RuntimeError for a declaration that does not follow the
    form, so the build that records it fails."""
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
            raise RuntimeError(f"the module's QTRA_KEEP does not declare what a change keeps of it: {exc}") from exc
        merged["objects"] += one["objects"]
        merged["requests"] += one["requests"]
    try:
        return keep_declaration(merged, "QTRA_KEEP")
    except ValueError as exc:
        raise RuntimeError(f"the module's QTRA_KEEP declarations together are not one declaration: {exc}") from exc


def write_record(binary: Path, compilations: Sequence[tuple[Sequence[str], Path, Path]], places: Places,
                 build_dir: Path | None = None, extra: Mapping[str, Any] | None = None) -> dict:
    """The one step that writes a linked module's interface record, for a CMake
    build and the build oracle alike: the record of its compilations
    (record_for), the identity of each shared object it joins written into the
    join record's placeholder in the file and listed under "shares", and the
    record embedded. The file is rewritten by copy and rename, never in place."""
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
    """The names the host's index of shared objects is made of, read from the
    header that defines them, so the tools keep no copy: the index's object
    name, the prefixes of its entries and of their joins, and the prefix of an
    identity that was never written."""
    found = dict(re.findall(r'inline constexpr const char\* (\w+) = "([^"]*)";', header.read_text()))
    missing = [name for name in INDEX_NAMES if name not in found]
    if missing:
        raise RuntimeError(f"{header} does not define {', '.join(missing)} as an inline constexpr string")
    return {name: found[name] for name in INDEX_NAMES}


def index_joins(tree: Mapping[str, Any], names: Mapping[str, str]) -> list[dict]:
    """The shared objects of an object.tree answer for the index (depth 2), one
    per entry: its name, its identity and the paths of the modules joined to
    it, in the form include/agent/shared_object.h writes them."""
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
    """The record for one binary from the compilations that make it up.

    `places` names the trees, in the order a file is looked up in them; a
    directory that holds a copy of the source tree's headers, such as the
    overlay a module is built against a host's interface with, is named
    "source" too, so its files are recorded as the source tree's files."""
    return record_and_keys(compilations, places, build_dir)[0]


def record_and_keys(compilations: Sequence[tuple[Sequence[str], Path, Path]], places: Places,
                    build_dir: Path | None = None) -> tuple[dict, dict[Path, str]]:
    """record_for's record, and for each header file the compilations read, by
    its resolved path, the key the record names it by."""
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
    # A binary built through multiple aliases may have one real toolchain but
    # no single digest a legacy reader would have accepted. Record the actual
    # digests so an old host refuses rather than trusting one of them.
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


# The record's fields that say where a binary came from and how it was built:
# the tree and commit, the units' blobs, the build directory, the unit whose
# flags the build oracle took (context) and the oracle's options
# (oracleOptions). agentctl reads the last three to build a module again the
# same way (rebuild_joiner). What they decide about the module's behaviour, its
# flags, optimization and access control and its build tree's configuration,
# is in the compiled code and in the headers' digests, which same_code and
# admission compare themselves; so admission does not compare these fields,
# and neither does same_code, and two builds of one code by the oracle with
# different options, or by the oracle and by CMake, are the same code.
PROVENANCE = ("revision", "sourceBlobs", "sourceDir", "buildDir", "context", "oracleOptions")
# The fields outside PROVENANCE that the record step writes for every module
# (record_and_keys, write_record). A record without one of them was written by
# a step older than the field, as a module recorded before toolchain was is;
# same_code compares such a field only when both records hold it.
WRITTEN_FOR_EVERY_MODULE = ("headers", "layout", "toolchain", "digest", "sources", "shares")
# The note that names a build by a hash of the whole linked file, debug
# information included, so a unit compiled again after a header edit that
# moved only line numbers gets another one with the same code.
BUILD_ID_NOTE = ".note.gnu.build-id"


def same_code(installed: Path, built: Path) -> dict:
    """Whether a module built again runs the same code as the one installed,
    so bringing it up may keep the installed generation. Two files run the
    same code when every section the loader maps has the same name, type,
    flags, address and bytes, except the build ID note; their symbol tables
    (.symtab and its strings, which name the functions the patch service
    reaches) are equal; and their interface records are equal outside
    PROVENANCE, where a field the record step writes for every module and one
    record lacks, because the step that wrote it predates the field, does not
    decide (WRITTEN_FOR_EVERY_MODULE). A build from a later commit of unchanged code, or of a unit
    compiled again after a header edit that changed no code, differs only in
    the record's provenance, the build ID and the debug information.

    Answers "same", "identical" (the files are byte for byte equal),
    "differs": what differs between the files, each part named once
    (a PROVENANCE field by its name, "record:<field> only in the installed
    file" or "... built file" for a field one record lacks, "record:<field>"
    for its other fields, "build ID", "mapped section <name>", "symbol table"
    and "unmapped sections", the debug information and the like), and
    "deciding": the parts of "differs" that make the code differ."""
    a, b = elf_file.read(installed), elf_file.read(built)
    if a == b:
        return {"same": True, "identical": True, "differs": [], "deciding": []}
    # A file that is not an ELF object, such as a build output a failed link
    # left, runs no code that could be the same; loading it is the host's to
    # refuse.
    for data, which in ((a, "the installed file"), (b, "the built file")):
        try:
            elf_file.sections(data)
        except (elf_file.ElfError, struct.error, ValueError, IndexError) as error:
            return {"same": False, "identical": False, "differs": [f"{which} is not an ELF object: {error}"],
                    "deciding": [f"{which} is not an ELF object: {error}"]}
    differs: list[str] = []
    mapped = lambda data: {s.name: s for s in elf_file.sections(data) if s.flags & elf_file.SHF_ALLOC}
    def contents(data: bytes, section: elf_file.Section) -> bytes:
        return b"" if section.type == elf_file.SHT_NOBITS else data[section.offset:section.offset + section.size]
    def shape(section: elf_file.Section) -> tuple:
        return section.type, section.flags, section.address, section.size
    ma, mb = mapped(a), mapped(b)
    for name in sorted(set(ma) | set(mb)):
        sa, sb = ma.get(name), mb.get(name)
        if sa is None or sb is None or shape(sa) != shape(sb) or contents(a, sa) != contents(b, sb):
            differs.append("build ID" if name == BUILD_ID_NOTE else f"mapped section {name}")
    tables = lambda data: [(s.name, contents(data, s)) for s in elf_file.sections(data) if s.name in (".symtab", ".strtab")]
    if tables(a) != tables(b):
        differs.append("symbol table")
    # A field the record step writes for every module (WRITTEN_FOR_EVERY_MODULE)
    # that only one record holds was not written by the step that made the
    # other, which is older than the field: whether such a record suffices
    # for a host is admission's to judge, so it does not decide here. Any
    # other field only one record holds is one the step writes where it
    # applies (a retained runtime, a declaration), and decides; so does a
    # field both hold that differs, and a record only one file has.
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
    """The record in a binary, or None. The section is not loaded, so it is
    dumped as it is in the file."""
    with tempfile.TemporaryDirectory() as directory:
        out = Path(directory) / "record.json"
        done = subprocess.run(["objcopy", "--dump-section", f"{SECTION}={out}", str(binary),
                               str(Path(directory) / "copy")], capture_output=True)
        text = out.read_bytes().rstrip(b"\0") if done.returncode == 0 and out.exists() else b""
    return json.loads(text) if text else None


# The comparison. src/agent/module_interface.cpp is the host's; this is the same
# rule, for a tool that decides before it asks the host.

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
    """Whether a host whose record is `host` admits a module whose record is
    `module`, given the headers whose difference the load accepts.

    Returns {"admitted": bool or None, "by": "interface" | "accepted" | None,
    "compared": n, "differing": [...], "accepted": [...], "reason": text};
    toolchainCompared reports whether producer evidence was checked, and
    toolchainNote explains what a legacy reader does not check.
    admitted is None when the records do not settle it: a host without a record
    decides by its own check, and a module without one is refused unless the
    load accepts it unchecked."""
    verdict: dict[str, Any] = {"admitted": None, "by": None, "compared": 0, "differing": [],
                               "accepted": [], "reason": ""}
    if host is None:
        verdict["reason"] = "the host has no interface record, so its own check decides"
        return verdict
    if module is None:
        verdict["reason"] = "the module has no interface record"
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
                         + (f", except {', '.join(verdict['accepted'])}, whose difference the load accepts"
                            if verdict["accepted"] else ""))
    return verdict


# A running host's record, and the headers it names.

def listening_sockets(pid: int) -> list[str]:
    """The paths of the Unix sockets a process listens on, from /proc. A host
    can listen on more than its agent's, such as an accessibility bus."""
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
        # has __SO_ACCEPTCON (0x10000) in its flags. An abstract one has no path
        # this client can connect to.
        if len(fields) >= 8 and fields[6] in inodes and int(fields[3], 16) & 0x10000 \
                and not fields[7].startswith("@"):
            found.append(fields[7])
    return found


def agent_client_of(pid: int) -> Any:
    """A connected agentctl client of the agent running in process `pid`: the
    socket among those it listens on that answers hello with that PID."""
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
    raise RuntimeError(f"process {pid} runs no agent this user can reach on a Unix socket")


def host_record(host: str | Path | None = None, client: Any = None) -> tuple[dict | None, dict]:
    """The record of the interface a host was built from, and where it was found.

    `host` is a running host's PID or socket, or an executable. A running host's
    record is read from the file its process was started from (/proc/<pid>/exe),
    which is the one it checks against; a host built where CMake found no
    Python to record it has none. `client` is a connected agentctl client of
    that host, when the caller has one. Where it was found includes the host's
    build id: the one a running
    host reports, or the one the executable's build-id note holds (None when
    it has none)."""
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
    """A directory holding the source tree's headers a host's record names, each
    at its place in the tree, fetched from the repository by blob id: the host's
    project headers as it was built from them.

    For new snippets, omit headers excluded from admission so they compile
    against the tree's own agent_abi.h and check struct_size. Historical builds
    instead use every recorded source header to reproduce the host's code.
    Directories are shared between compiles against the same headers."""
    wanted = {name.partition(":")[2]: entry for name, entry in record.get("headers", {}).items()
              if name.startswith("source:") and (historical or entry.get("compared") is not False)}
    missing = sorted(name for name, entry in wanted.items() if not entry.get("blob"))
    if missing:
        raise RuntimeError("the host's record gives no git blob id for " + ", ".join(missing)
                           + ", so their text cannot be fetched; a record made in a tree that is not a git "
                             "repository has none")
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
    """The same source-tree path in the overlay, if it exists there."""
    try:
        counterpart = overlay_root / path.resolve().relative_to(source_tree)
    except ValueError:
        return None
    return counterpart if counterpart.exists() else None


def search_path_with(arguments: Sequence[str], overlay_root: Path, source_tree: Path,
                     directory: Path | None = None) -> list[str]:
    """A compile command whose search directories inside the source tree each
    have the overlay's counterpart right before them, so a header the overlay
    holds is found there and any other where it was before. A relative
    directory is taken from `directory`, where the compile runs."""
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
    """The record of a CMake target, from the source tree as it is."""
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
                        help="the target's linked file, which the record is written into")
    show = sub.add_parser("show", help="print the record of a binary, or of a running host given "
                                       "by its PID or socket")
    show.add_argument("binary")
    check = sub.add_parser("check", help="say whether a host would admit a module, from their records")
    check.add_argument("module", type=Path)
    check.add_argument("--host", required=True, help="a running host's PID or socket, or an executable")
    check.add_argument("--accept-header", action="append", default=[],
                       help="a header whose difference the load accepts (snippet.load acceptHeaders)")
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
            print(f"{args.binary} has no interface record", file=sys.stderr)
            return 1
        print(json.dumps(record, indent=1, sort_keys=True))
        return 0
    except (RuntimeError, subprocess.CalledProcessError, OSError) as exc:
        print(f"module_interface: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
