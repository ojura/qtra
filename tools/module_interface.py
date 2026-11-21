#!/usr/bin/env python3
"""The host interface a module was compiled against, and the one a host was
built from.

A module reads the host's types at offsets fixed when it is compiled, so what
decides whether it may run in a host is whether the declarations it compiled
against are the ones the host was built from. That is recorded on both sides
in the same form, by this file and nothing else:

    {"headers": {path: {"digest": d, "blob": b, "as": [spelled, ...],
                        "compared": false}},
     "layout": digest, "digest": method, "sources": [path, ...], "buildDir": dir}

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
  layout   the compiler and the options that decide type layout.
  sources  the translation units, named like headers, and buildDir the build
           directory they were compiled in: what a refusal needs to say how to
           rebuild the module.

Two records agree when every header both read has the same digest, and the
layouts agree. Both read a header when they name the same file by either name:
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

The record depends on header contents and compile options only. It does not
depend on the host binary, so building a module does not need the host linked,
and relinking the host without changing a header leaves every record equal.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any, Iterable, Sequence

# Run as a script, this file is also the module module_interface, so a module that
# imports module_interface gets this one, with the same classes.
if __name__ == "__main__":
    sys.modules.setdefault("module_interface", sys.modules[__name__])

sys.path.insert(0, str(Path(__file__).resolve().parent))
import compile_snippet  # noqa: E402

SECTION = ".qtra_interface"
# How a header's digest is made. A running host keeps the record it was built
# with for as long as it runs, so a record made another way is reported as
# such and not as differing headers.
DIGEST_METHOD = "declarations without comments, whitespace collapsed"
# Left out of the comparison, because struct_size versions its structures.
NOT_COMPARED = frozenset({"source:include/agent/agent_abi.h"})


_CONSTANT = re.compile(r'inline\s+constexpr\s+const\s+char\s*\*\s*(\w+)\s*=\s*"([^"\\]*)"\s*;')


def header_constants(header: Path) -> dict[str, str]:
    """The string constants a C++ header defines in the form
    `inline constexpr const char* name = "text";`, by name. Tools and tests read
    a name the core defines this way from its header instead of writing it a
    second time."""
    return dict(_CONSTANT.findall(header.read_text(encoding="utf-8")))


def core_constant(header: str, name: str, purpose: str) -> str:
    """The constant `name` that `header` (a path in this checkout, such as
    "src/agent/module_admission.h", or an absolute path) defines, for a reader that needs it
    `purpose`. A header that moved, or a constant written in another form,
    fails with the header, the constant and the purpose named, at the import
    of whatever reads it, instead of as an unrelated error later."""
    path = Path(__file__).resolve().parents[1] / header
    try:
        constants = header_constants(path)
    except OSError as error:
        raise RuntimeError(f"reading {path} failed ({error.strerror}); the tools read the constant {name} "
                           f"there {purpose}") from error
    if name not in constants:
        raise RuntimeError(f'{path} does not define {name} in the form `inline constexpr const char* {name} '
                           f'= "...";`; the tools read it there {purpose}')
    return constants[name]


# The patch-service module's name (src/agent/patch_bind_bridge.cpp and the
# admission report take it from the same constant), by which tools find its
# generations in module.list, and where it puts the record of a host built
# before records existed, by the stash's <module name>/<what> convention.
BRIDGE_NAME = core_constant(
    "src/agent/module_admission.h", "checkModuleName",
    "to find the patch-service module's generations in module.list and to name the stash key of a "
    "host's interface record")
BRIDGE_RECORD_KEY = f"{BRIDGE_NAME}/interface"
LAYOUT_FLAG_PREFIXES = (
    "-std=", "-m", "-fabi-version", "-fpack-struct", "-fshort-enums", "-fshort-wchar",
    "-D_GLIBCXX", "-U_GLIBCXX", "-D_FILE_OFFSET_BITS", "-D_TIME_BITS", "-frtti", "-fno-rtti",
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


def layout_digest(arguments: Sequence[str]) -> str:
    flags = sorted({t for t in arguments[1:] if t.startswith(LAYOUT_FLAG_PREFIXES)})
    return hashlib.sha256(json.dumps([Path(arguments[0]).name, flags]).encode()).hexdigest()[:16]


def headers_read(arguments: Sequence[str], directory: Path, source: Path) -> list[str]:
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


def record_for(compilations: Sequence[tuple[Sequence[str], Path, Path]], places: Places,
               build_dir: Path | None = None) -> dict:
    """The record for one binary from the compilations that make it up.

    `places` names the trees, in the order a file is looked up in them; a
    directory that holds a copy of the source tree's headers, such as the
    overlay a module is built against a host's interface with, is named
    "source" too, so its files are recorded as the source tree's files."""
    headers: dict[str, dict[str, Any]] = {}
    files: dict[str, Path] = {}
    layouts: set[str] = set()
    with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
        found = list(pool.map(lambda c: headers_read(*c), compilations))
    for (arguments, _directory, _source), paths in zip(compilations, found):
        layouts.add(layout_digest(arguments))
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
            spelled = spelled_name(path, searched)
            if spelled is not None and spelled not in entry.setdefault("as", []):
                entry["as"].append(spelled)
    if len(layouts) != 1:
        raise RuntimeError("the compilations of one binary disagree on the options that "
                           "decide type layout")
    repository = next((tree for label, tree in reversed(places) if label == "source"), None)
    project = sorted(name for name in headers if name.startswith("source:"))
    if repository is not None:
        for name, blob in zip(project, blob_ids(repository, [files[n] for n in project])):
            if blob is not None:
                headers[name]["blob"] = blob
    for name, entry in headers.items():
        if "as" in entry:
            entry["as"].sort()
        if name in NOT_COMPARED:
            entry["compared"] = False
    record: dict[str, Any] = {
        "headers": headers, "layout": layouts.pop(), "digest": DIGEST_METHOD,
        "sources": sorted({place_name(source, places) for _a, _d, source in compilations}),
    }
    if build_dir is not None:
        record["buildDir"] = str(build_dir.resolve())
    return record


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


# The comparison. src/agent/module_interface.cpp is the host's; this is the same
# rule, for a tool that decides before it asks the host.

def _spellings(record: dict) -> dict[str, list[str]]:
    index: dict[str, list[str]] = {}
    for name, entry in record.get("headers", {}).items():
        for spelled in entry.get("as", []):
            index.setdefault(spelled, []).append(name)
    return index


def admits(module: dict | None, host: dict | None, accept: Iterable[str] = ()) -> dict:
    """Whether a host whose record is `host` admits a module whose record is
    `module`, given the headers whose difference the load accepts.

    Returns {"admitted": bool or None, "by": "interface" | "accepted" | None,
    "compared": n, "differing": [...], "accepted": [...], "reason": text};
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
    if module.get("digest") != host.get("digest"):
        verdict["reason"] = (f"the two records were made by different versions of tools/module_interface.py "
                             f"(\"{module.get('digest')}\" and \"{host.get('digest')}\"), so their digests "
                             "do not compare")
        return verdict
    if module.get("layout") != host.get("layout"):
        verdict["reason"] = (f"the compiler or the options that decide type layout differ (module "
                             f"{module.get('layout')}, host {host.get('layout')})")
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
    which is the one it checks against; a host built before records existed
    has one only when the patch_bind bridge has installed the check in it, and
    the bridge keeps the record in the host's stash under BRIDGE_RECORD_KEY.
    `client` is a connected agentctl client of that host, when the caller has
    one. Where it was found includes the host's build id: the one a running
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
    from agentctl import AgentClient, ProtocolError  # noqa: PLC0415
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
        if record is not None:
            return record, {"from": str(exe), "pid": hello["pid"], "buildId": hello.get("buildId")}
        try:
            entry = client.request("stash.get", {"key": BRIDGE_RECORD_KEY})
        except ProtocolError:
            return None, {"from": None, "pid": hello["pid"], "buildId": hello.get("buildId")}
        import base64  # noqa: PLC0415
        record = json.loads(base64.b64decode(entry["base64"]))
        return record, {"from": "stash", "bridge": str(entry.get("moduleId")), "pid": hello["pid"],
                        "buildId": hello.get("buildId")}
    finally:
        if own_client is not None:
            own_client.close()


def overlay(record: dict, repository: Path, under: Path) -> Path:
    """A directory holding the source tree's headers a host's record names, each
    at its place in the tree, fetched from the repository by blob id: the host's
    project headers as it was built from them.

    The headers the comparison leaves out are not placed, so a module compiles
    against the tree's own agent_abi.h and checks struct_size as always.
    Directories are shared between compiles against the same headers."""
    wanted = {name.partition(":")[2]: entry for name, entry in record.get("headers", {}).items()
              if name.startswith("source:") and entry.get("compared") is not False}
    missing = sorted(name for name, entry in wanted.items() if not entry.get("blob"))
    if missing:
        raise RuntimeError("the host's record gives no git blob id for " + ", ".join(missing)
                           + ", so their text cannot be fetched; a record made before blob ids were "
                             "recorded, or in a tree that is not a git repository, has none")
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
            try:
                counterpart = overlay_root / (where / searched).resolve().relative_to(source_tree)
            except ValueError:
                break
            if counterpart.is_dir():
                out += [flag, str(counterpart)]
            break
        out.append(token)
        index += 1
    return out


def record_target(build_dir: Path, target: str, binary: Path | None,
                  revision: str | None = None) -> dict:
    """The record of a CMake target, from the source tree as it is, or as it was
    at a git revision (record_at_revision)."""
    if revision is None:
        record = record_for(compilations_of(build_dir, target), trees(build_dir), build_dir)
    else:
        record = record_at_revision(build_dir, target, revision)
    if binary is not None:
        embed(binary, record)
    return record


def record_at_revision(build_dir: Path, target: str, revision: str) -> dict:
    """The record of a target as built from a git revision, for a host linked
    from a commit its build directory has moved on from: that directory may
    have been configured again since, so its compile database describes
    today's sources.

    The revision's tree is extracted and configured with its own preset into
    its own tree (compile_snippet.configure_tree), with the Qt `build_dir` was
    configured with (else the one qt_location finds), and every compilation of the target in that tree's
    database is run against it; the target's AUTOMOC output is generated there
    first (compile_snippet.refresh_autogen, which runs nothing else). So the
    record names the headers the target read at that revision and their
    content then. Header names are the same as for a record made in place,
    and buildDir is `build_dir`, the host's build directory; the blob ids are
    written into `build_dir`'s repository."""
    source = dict(trees(build_dir))["source"]
    found_qt = compile_snippet.qt_of_tree(build_dir / "CMakeCache.txt") or compile_snippet.qt_location(source)
    with tempfile.TemporaryDirectory(prefix="qtra-revision-") as directory:
        extracted = Path(directory)
        archive = subprocess.run(["git", "-C", str(source), "archive", revision],
                                 capture_output=True, check=True).stdout
        subprocess.run(["tar", "-x", "-C", str(extracted)], input=archive, check=True)
        own = compile_snippet.preset_tree(extracted)
        compile_snippet.configure_tree(own, extracted, found_qt)
        compilations = compilations_of(own, target)
        steps = sorted({step for _a, _d, file in compilations
                        if (step := compile_snippet.autogen_step(own, file)) is not None})
        for step in steps:
            compile_snippet.refresh_autogen(own, step, [])
        # The repository comes last among the source trees, so record_for
        # writes the blob ids there, where overlay() fetches them. A header
        # read from the repository's working tree instead of the extracted one
        # gets the same name as its extracted copy, and record_for refuses a
        # name read with two contents.
        record = record_for(compilations, [("build", own), ("source", extracted), ("source", source)], build_dir)
    record["revision"] = subprocess.run(["git", "-C", str(source), "rev-parse", revision],
                                        capture_output=True, text=True, check=True).stdout.strip()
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
    target.add_argument("--revision",
                        help="record the target as built from this git revision's tree, not the "
                             "working tree: for a host linked from a commit the tree has moved on from")
    bridge = sub.add_parser("bridge-header",
                            help="write the C++ header that brings a host's record into the patch_bind "
                                 "bridge; without --build-dir, a header for a bridge with no module check")
    bridge.add_argument("--header", type=Path, required=True)
    bridge.add_argument("--build-dir", type=Path, help="the host's build directory, which is only read")
    bridge.add_argument("--target", default=None, help="the host's CMake target")
    bridge.add_argument("--revision", help="the git revision the host was built from (see target)")
    bridge.add_argument("--build-id-of", type=Path, help="the host binary whose build id the header names")
    bridge.add_argument("--record-of",
                        help="a running host's PID or socket, or an executable that holds a record: the "
                             "header takes the record its check uses (host_record) and its build id, in "
                             "place of --build-dir and --build-id-of. For a successor bridge, whose host's "
                             "build directory may have been configured again since the host was built")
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
                          args.binary.resolve() if args.binary else None, args.revision)
            return 0
        if args.command == "bridge-header":
            record: dict = {}
            build_id = ""
            if args.record_of is not None:
                if args.build_dir is not None or args.build_id_of is not None:
                    raise RuntimeError("--record-of takes the place of --build-dir and --build-id-of")
                found_record, found = host_record(args.record_of)
                if found_record is None or not found.get("buildId"):
                    raise RuntimeError(f"the host {args.record_of} has no interface record to take: {found}")
                record, build_id = found_record, found["buildId"]
            elif args.build_dir is not None:
                if not args.target:
                    raise RuntimeError("--build-dir needs --target")
                record = record_target(args.build_dir.resolve(), args.target, None, args.revision)
            if args.build_id_of is not None:
                from read_build_id import read_build_id
                build_id = read_build_id(args.build_id_of)
            text = ("#pragma once\nstatic const char hostInterfaceRecord[] = R\"QTRA("
                    + json.dumps(record, sort_keys=True) + ")QTRA\";\n"
                    + f'static const char hostInterfaceRecordKey[] = "{BRIDGE_RECORD_KEY}";\n'
                    + f'#define RUNTIME_AGENT_BRIDGE_HOST_BUILD_ID "{build_id}"\n')
            if not args.header.is_file() or args.header.read_text() != text:
                args.header.write_text(text)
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
