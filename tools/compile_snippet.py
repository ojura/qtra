#!/usr/bin/env python3
"""The build oracle: compile a module by cloning one translation unit's build context.

It reads CMake's ``compile_commands.json``, keeps the original compiler,
working directory, include order, preprocessor state, language mode,
optimisation level and architecture/ABI flags, replaces the input, output and
dependency flags, and builds a PIC shared object for ``snippet.load`` or
``patch.load``. The compile database records compile options only; for a
module target, the build also writes a link record (write_module_link_record
in CMakeLists.txt) that names the target's output, its link libraries and the
host binary whose build id stamps it, and the oracle reads those from there.
Every module it builds gets the interface record a host admits it by
(tools/module_interface.py).

``agentctl compile`` is its command line.
"""

from __future__ import annotations

import json
import os
import re
import shlex
import subprocess
import sys
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Iterable, Mapping, Sequence

# Run as a script, this file is also the module compile_snippet, so a module that
# imports compile_snippet gets this one, with the same classes.
if __name__ == "__main__":
    sys.modules.setdefault("compile_snippet", sys.modules[__name__])

from read_build_id import BuildIdError, read_build_id


# The version script of this checkout; a module is linked with the one of the
# checkout its source belongs to (module_map).
AGENT_MODULE_MAP = Path(__file__).resolve().parents[1] / "include" / "agent" / "agent_module.map"

# The configure preset that owns a tree's options (CMakePresets.json, which
# scripts/build.sh and the README use). Where it writes its tree is read from
# the checkout's CMakePresets.json (preset_tree).
CONFIGURE_PRESET = "release"


class BuildOracleError(RuntimeError):
    pass


@dataclass(frozen=True)
class CompileEntry:
    directory: Path
    file: Path
    output: str | None
    arguments: tuple[str, ...]


_DEPENDENCY_FLAGS = {"-MD", "-MMD", "-MP", "-MG"}
_DEPENDENCY_VALUE_FLAGS = {"-MF", "-MT", "-MQ", "-MJ"}
_DISCARD_EXACT_FLAGS = {
    # Side files beside the output: split debug info, which a module copied to
    # a fresh path no longer finds, and the clone dump the host's coverage
    # analysis reads for the host alone.
    "-gsplit-dwarf",
    "-fdump-ipa-clones",
    "-ffat-lto-objects",
    "-fno-fat-lto-objects",
    "-fuse-linker-plugin",
    "-fprofile",
    "-ftest-coverage",
    "-pg",
}
# The build force-includes this into its own module targets. A reconstructed
# command must not inherit it, because then whether a module carries a build id
# would depend on which translation unit was named as the context. This tool
# stamps explicitly instead, so the outcome is the same for every context.
_BUILD_ID_HEADER = "runtime_agent_build_id.h"

_PROFILE_PREFIXES = (
    "-flto",
    "-fno-lto",
    "-fprofile-",
    "-fauto-profile",
    "-fno-auto-profile",
    "-fcoverage-",
    "-fcondition-coverage",
    "-fpath-coverage",
)


def load_database(path: Path) -> list[CompileEntry]:
    try:
        raw = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise BuildOracleError(f"cannot read compilation database {path}: {exc}") from exc
    if not isinstance(raw, list):
        raise BuildOracleError("compilation database root must be an array")

    entries: list[CompileEntry] = []
    for index, item in enumerate(raw):
        if not isinstance(item, dict):
            raise BuildOracleError(f"entry {index} is not an object")
        try:
            directory = Path(item["directory"]).resolve()
            source = Path(item["file"])
        except (KeyError, TypeError) as exc:
            raise BuildOracleError(f"entry {index} lacks directory/file") from exc
        if not source.is_absolute():
            source = directory / source
        if "arguments" in item:
            arguments = tuple(str(value) for value in item["arguments"])
        elif "command" in item:
            arguments = tuple(shlex.split(str(item["command"]), posix=True))
        else:
            raise BuildOracleError(f"entry {index} lacks command/arguments")
        if not arguments:
            raise BuildOracleError(f"entry {index} has an empty compiler command")
        entries.append(
            CompileEntry(
                directory=directory,
                file=source.resolve(),
                output=str(item["output"]) if item.get("output") is not None else None,
                arguments=arguments,
            )
        )
    return entries


def select_entry(entries: Sequence[CompileEntry], context: str) -> CompileEntry:
    context_path = Path(context)
    exact: list[CompileEntry] = []
    suffix: list[CompileEntry] = []
    output_matches: list[CompileEntry] = []

    for entry in entries:
        if context_path.is_absolute() and entry.file == context_path.resolve():
            exact.append(entry)
        if entry.file.as_posix().endswith(context_path.as_posix()):
            suffix.append(entry)
        if entry.output and context in entry.output:
            output_matches.append(entry)

    candidates = exact or suffix or output_matches
    if len(candidates) == 1:
        return candidates[0]
    if not candidates:
        examples = "\n  ".join(str(entry.file) for entry in entries[:12])
        raise BuildOracleError(
            f"no compilation entry matches {context!r}; examples:\n  {examples}"
        )
    # Candidates matched on the same source path, so printing that path once per
    # candidate says nothing. What tells them apart is the object each produced,
    # and an output fragment is itself a valid context, so these are the answers.
    matches = "\n  ".join(entry.output or str(entry.file) for entry in candidates[:20])
    raise BuildOracleError(
        f"ambiguous compilation context {context!r}; {len(candidates)} compilations "
        f"produced:\n  {matches}\nName one by passing enough of its output path to "
        f"--context to be unique.")


def _same_file_argument(token: str, entry: CompileEntry) -> bool:
    candidate = Path(token)
    if not candidate.is_absolute():
        candidate = entry.directory / candidate
    try:
        return candidate.resolve() == entry.file
    except OSError:
        return False


def derive_shared_object_command(
    entry: CompileEntry,
    source: Path | Sequence[Path],
    output: Path,
    *,
    optimization: str | None = None,
    disable_access_control: bool = True,
    extra: Iterable[str] = (),
    link: Iterable[str] = (),
    compile_only: bool = False,
    module_map: Path = AGENT_MODULE_MAP,
) -> list[str]:
    """The compile-and-link command. `optimization` None keeps the context's
    own level, so a module built for a running host is the module its tests
    ran; `link` follows the source, where the linker resolves it.

    With `compile_only` the command compiles the one source to the object
    `output`; without it, `source` may also be several inputs (the objects of a
    module of several translation units), which it links into the module."""
    if optimization is not None and optimization not in {"O0", "Og", "O1", "O2", "O3", "Os", "Oz"}:
        raise BuildOracleError(f"unsupported optimization setting: {optimization}")

    retained: list[str] = []
    tokens = list(entry.arguments)
    index = 0
    while index < len(tokens):
        token = tokens[index]

        if (token == "-c" or token in _DEPENDENCY_FLAGS
                or token in _DISCARD_EXACT_FLAGS or token == "--coverage"):
            index += 1
            continue
        if token in {"-o", *_DEPENDENCY_VALUE_FLAGS}:
            index += 2
            continue
        if (token == "-include" and index + 1 < len(tokens)
                and Path(tokens[index + 1]).name == _BUILD_ID_HEADER):
            index += 2
            continue
        if token.startswith("-o") and token != "-openmp" and len(token) > 2:
            index += 1
            continue
        if any(token.startswith(flag) and token != flag for flag in _DEPENDENCY_VALUE_FLAGS):
            index += 1
            continue
        if optimization is not None and token.startswith("-O") and len(token) >= 2:
            index += 1
            continue
        if token == "-fPIE" or token == "-fpie" or token == "-pie":
            index += 1
            continue
        if token.startswith(_PROFILE_PREFIXES):
            index += 1
            continue
        if _same_file_argument(token, entry):
            index += 1
            continue

        retained.append(token)
        index += 1

    # Preserve the compiler/launcher ordering from the original command. GCC's
    # driver accepts these mode options after the ordinary compile options.
    if optimization is not None:
        retained.append(f"-{optimization}")
    if "-fPIC" not in retained and "-fpic" not in retained:
        retained.append("-fPIC")
    if disable_access_control and "-fno-access-control" not in retained:
        retained.append("-fno-access-control")
    retained.extend(str(value) for value in extra)
    # A context compiled with hidden visibility is a module the agent loads
    # (limit_module_exports in CMakeLists.txt), which is also linked with the
    # agent's version script so that it exports the agent's entry points and
    # nothing else. compile_commands.json records compile options only, so the
    # link option is added here. The last -fvisibility option is the one that
    # counts, so an --extra one decides.
    visibility = [token for token in retained if token.startswith("-fvisibility=")]
    if visibility and visibility[-1] == "-fvisibility=hidden":
        retained.append(f"-Wl,--version-script={module_map}")
    inputs = [source] if isinstance(source, Path) else list(source)
    if compile_only:
        retained.extend(["-c", str(inputs[0].resolve()), "-o", str(output.resolve())])
    else:
        retained.extend(["-shared", *(str(item.resolve()) for item in inputs), *link, "-o", str(output.resolve())])
    return retained


# The suffixes of a translation unit in a target's list of sources; the rest
# of that list is headers.
UNIT_SUFFIXES = {".c", ".cc", ".cpp", ".cxx", ".c++", ".C"}


def companion_entries(database: Sequence[CompileEntry], entry: CompileEntry,
                      record: dict[str, Any] | None) -> list[CompileEntry]:
    """The other translation units of the module target the context belongs
    to, as the database compiles them. A module of several units is built from
    all of them, with the source being built in the context's place."""
    if record is None or not record.get("target"):
        return []
    marker = f"CMakeFiles/{record['target']}.dir/"
    if not entry.output or marker not in entry.output:
        return []
    base = Path(record.get("sourceDir", ""))
    units = {(base / item).resolve() for item in record.get("sources", [])
             if item and Path(item).suffix in UNIT_SUFFIXES}
    return [candidate for candidate in database
            if candidate.output and marker in candidate.output and candidate.file != entry.file
            and candidate.file.resolve() in units]


def derive_unit_command(
    entry: CompileEntry,
    mode: str,
    output: Path,
    *,
    source: Path | None = None,
    extra: Iterable[str] = (),
) -> list[str]:
    """One host translation unit's compile command as the build ran it, with
    only what it reads, what it writes and when it stops replaced.

    mode "preprocess" writes the unit preprocessed (-E), from its own source.
    mode "assemble" compiles source, a preprocessed unit, to assembly (-S),
    and mode "compile" to an object (-c), with every option the build gave the
    unit, so the code is what the build would have produced from that text.
    extra comes last, so it decides where it repeats an option.
    """
    flags = {"preprocess": "-E", "assemble": "-S", "compile": "-c"}
    if mode not in flags:
        raise BuildOracleError(f"unknown mode {mode!r}")
    retained: list[str] = []
    tokens = list(entry.arguments)
    index = 0
    while index < len(tokens):
        token = tokens[index]
        if token == "-c" or token in _DEPENDENCY_FLAGS:
            index += 1
            continue
        if token in {"-o", *_DEPENDENCY_VALUE_FLAGS}:
            index += 2
            continue
        if token.startswith("-o") and token != "-openmp" and len(token) > 2:
            index += 1
            continue
        if any(token.startswith(flag) and token != flag for flag in _DEPENDENCY_VALUE_FLAGS):
            index += 1
            continue
        if _same_file_argument(token, entry):
            index += 1
            continue
        retained.append(token)
        index += 1
    retained.append(flags[mode])
    retained.extend(str(value) for value in extra)
    retained.extend([str((source or entry.file).resolve()), "-o", str(output.resolve())])
    return retained


def entry_for_output(entries: Sequence[CompileEntry], output: str) -> CompileEntry:
    """The compilation that produced this object, named as the build names it."""
    matches = [entry for entry in entries if entry.output == output]
    if len(matches) != 1:
        raise BuildOracleError(
            f"{len(matches)} compilations in the database produced {output!r}")
    return matches[0]


def load_link_record(compile_db: Path, source: Path) -> dict[str, Any] | None:
    """The link record of the module target that builds `source`, written by
    the build beside the compile database, or None when no module target
    builds it."""
    folder = compile_db.parent / "module-links"
    for path in sorted(folder.glob("*.json")) if folder.is_dir() else ():
        try:
            record = json.loads(path.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as exc:
            raise BuildOracleError(f"cannot read link record {path}: {exc}") from exc
        base = Path(record.get("sourceDir", ""))
        for item in record.get("sources", []):
            if item and (base / item).resolve() == source.resolve():
                return record
    return None


def link_arguments(record: dict[str, Any] | None) -> list[str]:
    """The record's link libraries as linker arguments. A CMake target (a name
    with "::") is a library the build resolves itself, such as Qt; the host
    process links those and a module resolves them from it at load, so only
    libraries named by file or by plain name are linked here."""
    arguments: list[str] = []
    for item in (record or {}).get("linkLibraries", []):
        if not item or "::" in item or item.startswith("$<"):
            continue
        arguments.append(item if item.startswith("-") or Path(item).is_absolute() else f"-l{item}")
    return arguments


def find_host_binary(explicit: Path | None, record: dict[str, Any] | None) -> Path | None:
    """The executable whose build id a module should be stamped with: the one
    named, or else the host binary the build's link record names.

    A module compiled here reaches into the application's types, so it belongs
    to one build of that application, and the build that compiled the context
    knows which executable that is.
    """
    candidate = explicit or (Path(record["hostBinary"]) if record and record.get("hostBinary") else None)
    if candidate is not None and not candidate.is_file():
        raise BuildOracleError(f"host binary is not a regular file: {candidate}")
    return candidate


def build_id_definition(host_binary: Path | None) -> str | None:
    """The define that makes the module report a host's build id.

    For a host that checks build ids, which hosts built before the interface
    record do. A host with the record decides by the record, and reports this
    only."""
    if host_binary is None:
        return None
    if not host_binary.is_file():
        raise BuildOracleError(f"host binary is not a regular file: {host_binary}")
    try:
        return f'-DRUNTIME_AGENT_TARGET_BUILD_ID="{read_build_id(host_binary)}"'
    except BuildIdError as exc:
        raise BuildOracleError(str(exc)) from exc


def record_interface(entry: CompileEntry, command: Sequence[str], source: Path, output: Path,
                     overlay: Path | None = None,
                     units: Sequence[tuple[Sequence[str], Path, Path]] = (),
                     options: Mapping[str, Any] | None = None) -> dict:
    """Writes the module's interface record into `output`, the file the
    compile made. The record (tools/module_interface.py) is what a host decides
    by whether the module may load. Headers read from `overlay`, a host's
    headers placed as in the source tree, are recorded as the source tree's.
    `units` are the compilations of a module of several translation units
    (command, directory, source), whose headers the record covers together.
    `options` are the oracle's options the module was built with, recorded so
    that agentctl can build the module again the same way (oracleOptions).
    Returns the record."""
    import module_interface
    build_dir = find_build_dir(entry)
    places = module_interface.trees(build_dir)
    if overlay is not None:
        places = [("source", overlay), *places]
    compilations = [(list(unit), directory, unit_source) for unit, directory, unit_source in units] \
        or [(list(command), entry.directory, source)]
    try:
        extra: dict[str, Any] = {"context": module_interface.place_name(entry.file, places)} \
            if entry.file != source else {}
        if options:
            extra["oracleOptions"] = dict(options)
        interface = module_interface.write_record(output, compilations, places, build_dir, extra)
    except (RuntimeError, OSError, subprocess.CalledProcessError) as exc:
        raise BuildOracleError(f"recording the module's interface failed: {exc}") from exc
    return interface


def host_overlay(entry: CompileEntry, host: str) -> tuple[dict, dict, Path]:
    """The record of the host named by `host` (a running host's PID or socket,
    or an executable), where it was found, and the directory its project
    headers are placed in, below the build directory."""
    import module_interface
    try:
        record, found = module_interface.host_record(host)
    except (RuntimeError, OSError, ValueError) as exc:
        raise BuildOracleError(f"reading the host's interface record failed: {exc}") from exc
    if record is None:
        raise BuildOracleError(
            f"host {host} has no interface record: it was built before records existed, so it checks "
            "build ids; build for it without --host, stamped with its build id")
    build_dir = find_build_dir(entry)
    source_tree = dict(module_interface.trees(build_dir))["source"]
    try:
        directory = module_interface.overlay(record, source_tree, build_dir / "host-interface")
    except (RuntimeError, subprocess.CalledProcessError) as exc:
        raise BuildOracleError(f"placing the host's headers failed: {exc}") from exc
    return record, found, directory


def find_build_dir(entry: CompileEntry) -> Path:
    """The build directory a compile entry belongs to, which holds CMakeCache.txt."""
    for directory in (entry.directory, *entry.directory.parents):
        if (directory / "CMakeCache.txt").is_file():
            return directory
    raise BuildOracleError(f"no CMakeCache.txt above {entry.directory}")


def command_record(entry: CompileEntry, command: Sequence[str], output: Path) -> dict[str, Any]:
    return {
        "contextFile": str(entry.file),
        "workingDirectory": str(entry.directory),
        "output": str(output.resolve()),
        "arguments": list(command),
        "shell": shlex.join(command),
    }


def cmake_inputs(build_dir: Path) -> list[Path]:
    """The files whose change makes CMake configure the build again, as the
    Ninja build's own RERUN_CMAKE statement lists them; empty for a build
    without build.ninja."""
    ninja = build_dir / "build.ninja"
    if not ninja.is_file():
        return []
    lines: list[str] = []
    with ninja.open(encoding="utf-8", errors="replace") as stream:
        for line in stream:
            if not lines and not (line.startswith("build build.ninja") and "RERUN_CMAKE" in line):
                continue
            lines.append(line.rstrip("\n"))
            if not line.rstrip("\n").endswith("$"):
                break
    text = " ".join(line[:-1] if line.endswith("$") else line for line in lines)
    if "|" not in text:
        return []
    # Ninja escapes a space as "$ ", a colon as "$:" and a dollar as "$$".
    tokens, word, i, rest = [], "", 0, text.split("|", 1)[1].split("||", 1)[0]
    while i < len(rest):
        if rest[i] == "$" and i + 1 < len(rest):
            word += rest[i + 1]; i += 2; continue
        if rest[i].isspace():
            if word:
                tokens.append(word)
            word = ""
        else:
            word += rest[i]
        i += 1
    if word:
        tokens.append(word)
    return [Path(token) if Path(token).is_absolute() else build_dir / token for token in tokens]


def stale_inputs(compile_db: Path) -> list[Path]:
    """The CMake inputs changed after the compile database was written: the
    database and the link and interface records beside it are stale until the
    build is configured again."""
    written = compile_db.stat().st_mtime_ns
    return [path for path in cmake_inputs(compile_db.parent) if path.exists() and path.stat().st_mtime_ns > written]


def autogen_step(build_dir: Path, unit: Path) -> str | None:
    """The build tool's target that writes `unit`, when it is the unit CMake's
    AUTOMOC generates for a target (<dir>/<target>_autogen/mocs_compilation.cpp
    below the build directory), or None for any other unit. A target with
    AUTOMOC off has no such unit."""
    try:
        relative = unit.resolve().relative_to(build_dir.resolve())
    except ValueError:
        return None
    return relative.parent.as_posix() if relative.parent.name.endswith("_autogen") else None


def refresh_autogen(build_dir: Path, step: str, guarded: Sequence[Path]) -> dict[str, Any]:
    """Brings one target's AUTOMOC output up to date by building its autogen
    step, the one producer of that output, every time: the step is
    incremental, and output that exists can be older than the sources.

    Nothing else may be built, because a host relinked in this tree is what a
    crashed host is started again from. So the build tool is asked first for
    every command the step's dependency chain consists of (ninja -t commands,
    the build file's own commands, whatever is up to date), and the step is
    refused when one of them is not that target's own autogen command. Then
    the step runs with the host binaries read before and after, as around the
    oracle's own configure, and a change stops the build."""
    if not (build_dir / "build.ninja").is_file():
        raise BuildOracleError(f"{build_dir} is not a Ninja build, so its autogen step {step} cannot be "
                               "checked before it runs; build that step by hand, or configure with -G Ninja")
    listed = subprocess.run(["ninja", "-C", str(build_dir), "-t", "commands", step],
                            capture_output=True, text=True, check=False)
    if listed.returncode != 0:
        raise BuildOracleError(f"ninja does not know the autogen step {step}: {listed.stderr.strip()[-500:]}")
    own = f"{Path(step).name}.dir/AutogenInfo.json"
    others = [line for line in listed.stdout.splitlines()
              if line.strip() and not (" -E cmake_autogen " in line and own in line)]
    if others:
        raise BuildOracleError(f"building the autogen step {step} would also run {len(others)} other command(s), "
                               "so nothing was built: " + "; ".join(line[:240] for line in others[:5]))
    generated = build_dir / step / "mocs_compilation.cpp"
    earlier = generated.read_bytes() if generated.is_file() else None
    before = {str(path): binary_reading(path) for path in guarded}
    done = subprocess.run(["ninja", "-C", str(build_dir), step], capture_output=True, text=True, check=False)
    after = {str(path): binary_reading(path) for path in guarded}
    changed = [name for name in before if before[name] != after[name]]
    if changed:
        raise BuildOracleError(f"building the autogen step {step} changed the host binary {changed[0]} "
                               f"(before {before[changed[0]]}, after {after[changed[0]]}); nothing was compiled")
    if done.returncode != 0:
        raise BuildOracleError(f"the autogen step {step} failed: {(done.stdout + done.stderr).strip()[-2000:]}")
    now = generated.read_bytes() if generated.is_file() else None
    return {"step": step, "ran": True, "created": earlier is None, "changed": now != earlier,
            "hostBinaries": {name: {"before": before[name], "after": after[name]} for name in before}}


def host_binaries(build_dir: Path, explicit: Path | None) -> list[Path]:
    """The host binaries a configure of `build_dir` must leave alone: every
    one the build's link records name, and `explicit`."""
    found = {Path(explicit).resolve()} if explicit else set()
    for record in sorted((build_dir / "module-links").glob("*.json")):
        try:
            host = json.loads(record.read_text(encoding="utf-8")).get("hostBinary")
        except (OSError, ValueError):
            continue
        if host:
            found.add(Path(host).resolve())
    return sorted(found)


def binary_reading(path: Path) -> dict[str, Any]:
    """A host binary's modification time, size and build id."""
    if not path.is_file():
        return {"missing": True}
    status = path.stat()
    try:
        build_id = read_build_id(path)
    except BuildIdError:
        build_id = None
    return {"mtimeNs": status.st_mtime_ns, "size": status.st_size, "buildId": build_id}


def checkout_of(path: Path) -> Path | None:
    """The git top level of the checkout a file belongs to, or None outside git."""
    directory = path if path.is_dir() else path.parent
    done = subprocess.run(["git", "-C", str(directory), "rev-parse", "--show-toplevel"],
                          capture_output=True, text=True, check=False)
    return Path(done.stdout.strip()).resolve() if done.returncode == 0 and done.stdout.strip() else None


def configured_for(build_dir: Path) -> Path | None:
    """The source directory a build tree was configured for
    (CMAKE_HOME_DIRECTORY in its CMakeCache.txt), or None without a cache."""
    cache = build_dir / "CMakeCache.txt"
    if not cache.is_file():
        return None
    for line in cache.read_text(encoding="utf-8", errors="replace").splitlines():
        if line.startswith("CMAKE_HOME_DIRECTORY:"):
            return Path(line.partition("=")[2]).resolve()
    return None


# The macros of a preset's binaryDir that depend on the checkout and the
# preset only (cmake-presets(7), "Macro Expansion").
_PRESET_MACRO = re.compile(r"\$(?:\{(\w+)\}|(env|penv|vendor)\{[^}]*\})")


def preset_tree(checkout: Path, preset: str = CONFIGURE_PRESET) -> Path:
    """The tree a configure preset of a checkout writes: its binaryDir in the
    checkout's CMakePresets.json, following "inherits", with ${sourceDir},
    ${sourceParentDir}, ${sourceDirName}, ${presetName}, ${fileDir} and
    ${dollar} expanded as cmake expands them. That file is the one owner of
    where a checkout's tree is, and every tool and test reads it here."""
    checkout = checkout.resolve()
    presets_file = checkout / "CMakePresets.json"
    purpose = f"the place of the tree the {preset!r} configure preset writes, which the tools build modules in"
    try:
        presets = {entry.get("name"): entry
                   for entry in json.loads(presets_file.read_text(encoding="utf-8")).get("configurePresets", [])}
    except (OSError, ValueError) as error:
        raise BuildOracleError(f"reading {presets_file} failed ({error}); it gives {purpose}") from error
    seen: list[str] = []
    name = preset
    while True:
        entry = presets.get(name)
        if entry is None:
            raise BuildOracleError(f"{presets_file} has no configure preset {name!r}"
                                   + (f" (inherited by {seen[-1]!r})" if seen else "") + f"; it gives {purpose}")
        if "binaryDir" in entry:
            binary_dir = entry["binaryDir"]
            break
        seen.append(name)
        inherits = entry.get("inherits", [])
        inherits = [inherits] if isinstance(inherits, str) else inherits
        if not inherits or inherits[0] in seen:
            raise BuildOracleError(f"the configure preset {preset!r} in {presets_file} sets no binaryDir"
                                   f"{' through ' + ' -> '.join(seen) if len(seen) > 1 else ''}; it gives {purpose}")
        name = inherits[0]
    values = {"sourceDir": str(checkout), "sourceParentDir": str(checkout.parent),
              "sourceDirName": checkout.name, "presetName": preset, "fileDir": str(checkout), "dollar": "$"}

    def expand(found: re.Match[str]) -> str:
        if found.group(1) in values:
            return values[found.group(1)]
        raise BuildOracleError(f"the binaryDir {binary_dir!r} of the configure preset {preset!r} in {presets_file} "
                               f"uses {found.group(0)}, which the tools do not expand; write the tree's place with "
                               "${sourceDir} or a path relative to the checkout")

    tree = Path(_PRESET_MACRO.sub(expand, binary_dir))
    return tree if tree.is_absolute() else checkout / tree


def tree_for(source: Path, context: str | None, fallback: Path) -> Path:
    """The build tree a source is built with when none is named: the one the
    `release` preset writes in the checkout the source belongs to
    (preset_tree). A source outside any checkout belongs to its context's
    checkout, which is the checkout of `fallback`, the tree the context is
    named in; without a context it has no tree."""
    checkout = checkout_of(source)
    if checkout is not None:
        return preset_tree(checkout)
    if context is None:
        raise BuildOracleError(f"{source} is in no git checkout, so no build tree is its own; name --context, the "
                               "compilation whose tree and flags it takes")
    return fallback


def main_worktree(checkout: Path) -> Path | None:
    """The main worktree of the repository a checkout belongs to (the first
    that `git worktree list` names), or None outside git."""
    done = subprocess.run(["git", "-C", str(checkout), "worktree", "list", "--porcelain"],
                          capture_output=True, text=True, check=False)
    for line in done.stdout.splitlines() if done.returncode == 0 else []:
        if line.startswith("worktree "):
            return Path(line.partition(" ")[2]).resolve()
    return None


def qt_of_tree(cache: Path) -> tuple[list[str], dict[str, str]] | None:
    """The Qt a configured tree was configured with, as cmake options for
    another configure, and where it was read: the CMAKE_PREFIX_PATH in its
    CMakeCache.txt, else its Qt6_DIR. None when the cache does not exist or
    names neither."""
    if not cache.is_file():
        return None
    values: dict[str, str] = {}
    for line in cache.read_text(encoding="utf-8", errors="replace").splitlines():
        name, _, value = line.partition("=")
        variable = name.partition(":")[0]
        if variable in ("CMAKE_PREFIX_PATH", "Qt6_DIR") and value and not value.endswith("-NOTFOUND"):
            values[variable] = value
    for variable in ("CMAKE_PREFIX_PATH", "Qt6_DIR"):
        if variable in values:
            return [f"-D{variable}={values[variable]}"], {"from": str(cache), "variable": variable,
                                                          "value": values[variable]}
    return None


def qt_location(checkout: Path) -> tuple[list[str], dict[str, str]]:
    """Where a tree the oracle configures finds Qt, as cmake options, and where
    that was read. The environment's CMAKE_PREFIX_PATH when it is set, which
    cmake reads itself; otherwise the main worktree's own tree (the one its
    `release` preset writes, found through git), whose CMakeCache.txt holds the Qt the main
    checkout's host was built against (qt_of_tree). A module must be built
    against the host's Qt, so without either the oracle does not configure."""
    prefix = os.environ.get("CMAKE_PREFIX_PATH")
    if prefix:
        return [], {"from": "the environment", "variable": "CMAKE_PREFIX_PATH", "value": prefix}
    main = main_worktree(checkout)
    cache = preset_tree(main) / "CMakeCache.txt" if main is not None else None
    found = qt_of_tree(cache) if cache is not None else None
    if found is not None:
        return found
    where = (f"{cache}, which " + ("names neither CMAKE_PREFIX_PATH nor Qt6_DIR" if cache.is_file()
                                   else "does not exist")) if cache is not None else \
        f"the main worktree of {checkout}, which git does not name"
    raise BuildOracleError(f"the oracle does not know which Qt to configure {preset_tree(checkout)} with: "
                           f"CMAKE_PREFIX_PATH is not set, and the main worktree's tree gives none ({where}). "
                           "Set CMAKE_PREFIX_PATH to the Qt installation the host was built against, or configure "
                           "the main worktree's tree (cmake --preset release there, with Qt6_DIR or "
                           "CMAKE_PREFIX_PATH), whose cache the oracle reads")


def configure_tree(build_dir: Path, checkout: Path,
                   qt_found: tuple[list[str], dict[str, str]] | None = None) -> dict[str, Any]:
    """Configures a tree that does not exist yet with the preset that owns the
    options. The preset writes one tree (preset_tree); Qt is
    `qt_found` when given (qt_of_tree), else the one qt_location names, and
    the answer reports which. Configuring builds nothing, and no host binary
    exists in a tree that was never configured."""
    if build_dir.resolve() != preset_tree(checkout).resolve():
        raise BuildOracleError(f"{build_dir} has no compile database, and the oracle configures only the tree the "
                               f"{CONFIGURE_PRESET!r} preset writes ({preset_tree(checkout)}); configure {build_dir} "
                               "yourself or name that tree")
    options, qt = qt_found if qt_found is not None else qt_location(checkout)
    done = subprocess.run(["cmake", "--preset", CONFIGURE_PRESET, "-S", str(checkout), *options], cwd=checkout,
                          capture_output=True, text=True, check=False)
    if done.returncode != 0:
        raise BuildOracleError(f"configuring {build_dir} with the {CONFIGURE_PRESET!r} preset and Qt from "
                               f"{qt['variable']} in {qt['from']} ({qt['value']}) failed: "
                               f"{(done.stdout + done.stderr).strip()[-2000:]}")
    return {"preset": CONFIGURE_PRESET, "tree": str(build_dir), "created": True, "qt": qt}


def source_revision(directory: Path) -> str | None:
    """The commit checked out where the source is, or None outside git."""
    done = subprocess.run(["git", "-C", str(directory), "rev-parse", "HEAD"], capture_output=True, text=True, check=False)
    return done.stdout.strip() if done.returncode == 0 else None


def dependencies(listing: Path, directory: Path) -> list[Path]:
    """The files a compiler's -MD listing names, the source and every header."""
    text = listing.read_text(errors="replace").replace("\\\n", " ")
    text = text.split(":", 1)[1] if ":" in text else ""
    files, word, i = [], "", 0
    while i < len(text):
        if text[i] == "\\" and i + 1 < len(text) and text[i + 1] == " ":
            word += " "; i += 2; continue
        if text[i].isspace():
            if word:
                files.append(word)
            word = ""
        else:
            word += text[i]
        i += 1
    if word:
        files.append(word)
    return [Path(name) if Path(name).is_absolute() else directory / name for name in files]


def compile_module(source: Path, compile_db: Path, *, context: str | None = None, output: Path | None = None,
                   optimization: str | None = None, extra: Iterable[str] = (), host_binary: Path | None = None,
                   stamp: bool = True, interface: bool = True, host: str | None = None,
                   respect_access_control: bool = False, dry_run: bool = False,
                   configure: bool = True) -> dict[str, Any]:
    """Builds `source` with the flags of `context` (by default the source's own
    compilation) and returns the command record.

    The compile database and the records beside it are written when CMake
    configures the build. When a CMake input is newer than the database, the
    build is configured again first (`configure`, a configure-only cmake run
    that builds nothing), or the call refuses and names the input. The host
    binaries the link records name, and `host_binary`, are read before and
    after that configure (time, size and build id, under "configured"); a
    change stops the build, and with no host binary to read the oracle does
    not configure. A header
    or the source that changes while the compiler reads it, as when another
    checkout lands in the same tree, makes the call refuse: the module could
    hold two commits' sources. The result names the commit checked out at the
    start and at the end.

    A source that a module target builds goes to that target's output, linked
    with its libraries and stamped for its host, so the call needs no flags.
    Any other source needs `output`. The object is written beside its output
    and renamed onto it, so a host that has the previous file mapped keeps it.
    Every module gets the interface record a host decides by (record_interface)
    unless `interface` is false; the build-id stamp is for a host built before
    records existed.

    With `host` (a running host's PID or socket, or an executable) the module
    is built against that host's interface: the host's project headers,
    fetched from git by the blob ids of its record, are placed below the build
    directory, and each search directory's counterpart there comes right before
    it, so the module reads exactly the headers the host was built from. The
    module's record is then checked against the host's, and a source that needs
    a header newer than the host's fails to compile.

    The source is built with the tree of the checkout it belongs to (its git
    top level, compared with the tree's CMAKE_HOME_DIRECTORY): a tree
    configured for another checkout is refused, since its include paths,
    generated files and records describe that checkout. A source outside any
    checkout takes its context's tree. A missing tree at the place the
    `release` preset writes (preset_tree) is configured with
    that preset and the Qt qt_location finds, reported under "configured". The
    reported revision is the source's checkout's commit, and
    the module is linked with that checkout's version script. Under `host` the
    stamp is the build id of the host `host` names, as the running host reports
    it or as the named executable holds it, so a tree without a host binary is
    enough; a host whose build id cannot be had is refused rather than stamped
    with another binary's.

    A module target of several units is built from all of them
    (companion_entries). When one of them is the mocs_compilation.cpp CMake's
    AUTOMOC writes, the target's autogen step is built first (refresh_autogen,
    which refuses when that would build anything else), so a tree that is
    configured and never built works. moc reads the working tree's headers, as
    AUTOMOC's settings for the target name them, while under `host` the units
    compile against the host's headers. A header with Q_OBJECT that differs
    between the two would be compiled from the host's text and moc'ed from the
    working tree's, and the oracle does not detect that today; the module's
    record covers the headers the units read.
    """
    compile_db = compile_db.resolve()
    source = source.resolve()
    if not source.is_file():
        raise BuildOracleError(f"source is not a regular file: {source}")
    # A module is built with the tree of the checkout its source belongs to:
    # that tree's include paths, generated files and records describe that
    # checkout. A source outside any checkout takes its context's tree.
    tree = compile_db.parent
    source_checkout = checkout_of(source)
    configured: dict[str, Any] = {}
    if not compile_db.is_file() and source_checkout is not None and not dry_run and configure:
        configured = configure_tree(tree, source_checkout)
    tree_checkout = configured_for(tree)
    if source_checkout is not None and tree_checkout is not None and tree_checkout != source_checkout:
        raise BuildOracleError(f"{source} belongs to the checkout {source_checkout}, and the build tree {tree} was "
                               f"configured for the checkout {tree_checkout}, whose include paths, generated files "
                               "and records describe that checkout and not this source's. Build it with its own "
                               f"checkout's tree: the same command without --build-dir and --compile-db uses "
                               f"{preset_tree(source_checkout)}, configuring it when it does not exist")
    checkout = source_checkout or tree_checkout
    module_map = checkout / "include" / "agent" / "agent_module.map" if checkout is not None else AGENT_MODULE_MAP
    if not module_map.is_file():
        module_map = AGENT_MODULE_MAP
    if compile_db.is_file() and not configured:
        stale = stale_inputs(compile_db)
        if stale and (dry_run or not configure):
            raise BuildOracleError(f"{compile_db} is older than {stale[0]}" + (f" and {len(stale) - 1} more CMake inputs" if len(stale) > 1 else "")
                                   + f"; configure the build again (cmake {compile_db.parent}), which builds nothing")
        if stale:
            # A configure builds nothing; the host binaries it must leave alone
            # are read before and after, and a change stops the build. Without
            # a host binary to read, the oracle does not configure.
            guarded = host_binaries(compile_db.parent, host_binary)
            if not guarded:
                raise BuildOracleError(f"{compile_db} is older than {stale[0]}, and no link record names a host binary "
                                       "that configuring must leave alone; name it with --host-binary, or configure "
                                       f"by hand (cmake {compile_db.parent}) and compare it yourself")
            before = {str(path): binary_reading(path) for path in guarded}
            done = subprocess.run(["cmake", str(compile_db.parent)], capture_output=True, text=True, check=False)
            if done.returncode != 0:
                raise BuildOracleError(f"configuring {compile_db.parent} again failed: {done.stderr.strip()[-2000:]}")
            after = {str(path): binary_reading(path) for path in guarded}
            configured = {"because": [str(path) for path in stale],
                          "hostBinaries": {name: {"before": before[name], "after": after[name]} for name in before}}
            changed = [name for name in before if before[name] != after[name]]
            if changed:
                raise BuildOracleError(f"configuring {compile_db.parent} changed the host binary {changed[0]} "
                                       f"(before {before[changed[0]]}, after {after[changed[0]]}); nothing was built")
    database = load_database(compile_db)
    if source_checkout is None and context is None and not any(item.file == source for item in database):
        # Outside any checkout, a source the tree does not compile itself
        # belongs to no tree until a context names one.
        raise BuildOracleError(f"{source} is in no git checkout and is not a source this tree compiles, so no "
                               "build tree is its own; name --context, the compilation whose tree and flags it takes")
    entry = select_entry(database, context or str(source))
    record = load_link_record(compile_db, entry.file)
    if output is None:
        # Only the target's own source goes to the target's output; another
        # source compiled in its context would overwrite the module.
        if record is None or not record.get("output") or source != entry.file:
            raise BuildOracleError(f"{source} is not built by a module target of this build; name --output")
        output = Path(record["output"])
    output = output.resolve()
    output.parent.mkdir(parents=True, exist_ok=True)
    requested = list(extra)
    tokens = list(requested)
    built_for = None
    host_record = overlay = None
    found: dict[str, Any] = {}
    if host is not None:
        host_record, found, overlay = host_overlay(entry, host)
    if stamp:
        if host is not None and host_binary is None:
            # The build id of the host the module is built for: the running
            # host's, or the named executable's (module_interface.host_record),
            # so a tree that was configured and never built, without a host
            # binary, is enough. The link record's host is another binary and
            # is not read for it.
            built_for = found.get("buildId")
            if not built_for:
                raise BuildOracleError(f"the host {host} ({found.get('from')}) gives no build id, so nothing "
                                       "says which build to stamp the module for: name the executable whose "
                                       "build id it is with --host-binary, or pass --no-build-id for an "
                                       "unstamped module")
            tokens.append(f'-DRUNTIME_AGENT_TARGET_BUILD_ID="{built_for}"')
        else:
            binary = find_host_binary(host_binary, record)
            if binary is None:
                # An unstamped module loads into any host, so it is built only on request.
                raise BuildOracleError("no host binary is named for this module: the build has no link record for "
                                       "its context; name --host-binary, build against a running host with "
                                       "--host <pid>, which supplies the interface and the stamp, or pass "
                                       "--no-build-id for an unstamped module")
            tokens.append(build_id_definition(binary))
            built_for = read_build_id(binary)
    staging = output.with_name(output.name + ".new")
    options = dict(optimization=optimization, disable_access_control=not respect_access_control, extra=tokens,
                   module_map=module_map)
    # A module of several translation units: each is compiled to an object of
    # its own, with its own flags and its own dependency listing, and the
    # objects are linked. A module of one is compiled and linked in one step.
    units = [(entry, source), *((companion, companion.file) for companion in companion_entries(database, entry, record))]
    # The compile database is written into the build directory it describes.
    steps = [step for step in (autogen_step(compile_db.parent, unit_source) for _unit, unit_source in units[1:]) if step]
    objects = [staging.with_name(f"{staging.name}.{index}.o") for index in range(len(units))] if len(units) > 1 else []
    compiles = [derive_shared_object_command(unit, unit_source, unit_object, compile_only=True, **options)
                for (unit, unit_source), unit_object in zip(units, objects)]
    command = derive_shared_object_command(entry, objects or source, staging, link=link_arguments(record), **options)
    if host is not None:
        import module_interface
        source_tree = dict(module_interface.trees(find_build_dir(entry)))["source"]
        command = module_interface.search_path_with(command, overlay, source_tree, entry.directory)
        compiles = [module_interface.search_path_with(unit_command, overlay, source_tree, unit.directory)
                    for unit_command, (unit, _unit_source) in zip(compiles, units)]
    result = command_record(entry, command, output)
    result.update(target=(record or {}).get("target"), buildId=built_for)
    if compiles:
        result["units"] = [command_record(unit, unit_command, unit_object)
                           for unit_command, (unit, _unit_source), unit_object in zip(compiles, units, objects)]
    if overlay is not None:
        result["hostInterface"] = {**found, "overlay": str(overlay)}
    if configured:
        result["configured"] = configured
    if dry_run:
        if steps:
            result["autogen"] = [{"step": step, "ran": False} for step in steps]
        return result
    if steps:
        result["autogen"] = [refresh_autogen(compile_db.parent, step, host_binaries(compile_db.parent, host_binary))
                             for step in steps]
    revision_at = source.parent if source_checkout is not None else entry.file.parent
    head = source_revision(revision_at)
    started = time.time_ns()
    listings: list[tuple[Path, Path]] = []
    steps = [(unit_command, unit.directory) for unit_command, (unit, _unit_source) in zip(compiles, units)] \
        or [(command, entry.directory)]
    for index, (step, directory) in enumerate(steps):
        listing = staging.with_name(f"{staging.name}.{index}.d")
        listings.append((listing, directory))
        completed = subprocess.run([*step, "-MD", "-MF", str(listing)], cwd=directory, check=False)
        if completed.returncode != 0:
            raise BuildOracleError(f"compiler exited with status {completed.returncode}"
                                   + (f" compiling {units[index][1]}" if compiles else ""))
    if compiles:
        completed = subprocess.run(command, cwd=entry.directory, check=False)
        for unit_object in objects:
            unit_object.unlink(missing_ok=True)
        if completed.returncode != 0:
            raise BuildOracleError(f"linking the {len(objects)} objects exited with status {completed.returncode}")
    if not staging.is_file():
        raise BuildOracleError(f"compiler succeeded but did not create {staging}")
    if interface or host_record is not None:
        written = record_interface(entry, command, source, staging, overlay,
                                   units=[(unit_command, unit.directory, unit_source)
                                          for unit_command, (unit, unit_source) in zip(compiles, units)],
                                   options={"extra": requested, "optimization": optimization,
                                            "respectAccessControl": respect_access_control})
        result["interfaceHeaders"] = len(written["headers"])
        if host_record is not None:
            import module_interface
            verdict = module_interface.admits(written, host_record)
            if not verdict["admitted"]:
                # A header read from the working tree instead of the overlay,
                # by a relative path from a file outside it, still differs.
                staging.unlink()
                raise BuildOracleError(f"built {source} against the host's interface, and the host would "
                                       f"refuse it: {verdict['reason']}")
    # A file the compiler read that changed after the compile started may be
    # in the module in either version, and the record may describe the other.
    changed = [path for listing, directory in listings for path in dependencies(listing, directory)
               if path.exists() and path.stat().st_mtime_ns > started]
    for listing, _directory in listings:
        listing.unlink(missing_ok=True)
    if changed:
        staging.unlink(missing_ok=True)
        raise BuildOracleError(f"{changed[0]} changed while {source.name} was compiled" + (f", and {len(changed) - 1} more files" if len(changed) > 1 else "")
                               + "; build it again")
    result["revision"] = {"atStart": head, "atEnd": source_revision(revision_at), "checkout": str(checkout)}
    os.replace(staging, output)
    return result


if __name__ == "__main__":
    # Its command line is agentctl's; run as a script, it only says so, so an
    # old command fails instead of appearing to build a module.
    print("compile_snippet.py is a library, the build oracle that agentctl runs. "
          "The command is: python3 tools/agentctl.py compile <source>", file=sys.stderr)
    raise SystemExit(2)
