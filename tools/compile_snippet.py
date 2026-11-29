#!/usr/bin/env python3
"""The build oracle: compile a module with a copy of one translation unit's build context.

It reads CMake's ``compile_commands.json``, keeps the original compiler,
working directory, include order, preprocessor state, language mode,
optimisation level and architecture/ABI flags, replaces the input, output and
dependency flags, and builds a PIC shared object for ``snippet.load`` or
``patch.load``. The compile database records only compile options. For a
module target, the build also writes a link record (write_module_link_record
in CMakeLists.txt) that lists the target's output, its link libraries and the
host binary, and the oracle reads these values from the link record. A
configure step run by the oracle must leave that host binary unchanged.
Every module built by the oracle gets an interface record
(tools/module_interface.py), and a host admits the module by that record. The
oracle's cmake, ninja, compiler and linker runs are background work
(tools/cpu_weight.py), so they yield the CPU to the hosts that run live.

``agentctl compile`` is its command line.
"""

from __future__ import annotations

import json
import os
import re
import shlex
import subprocess
import sys
import tempfile
import time
from contextlib import ExitStack, nullcontext
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Iterable, Mapping, Sequence

# When this file runs as a script, it registers itself as the module
# compile_snippet, so a module that imports compile_snippet gets this module
# and its classes, not a second copy.
if __name__ == "__main__":
    sys.modules.setdefault("compile_snippet", sys.modules[__name__])

import file_lock
from cpu_weight import run_in_background
from read_build_id import BuildIdError, read_build_id


# The version script of this checkout. A module is linked with the version
# script of the checkout that contains its source (module_map).
AGENT_MODULE_MAP = Path(__file__).resolve().parents[1] / "include" / "agent" / "agent_module.map"

# The configure preset that sets a tree's options (CMakePresets.json, also
# used by scripts/build.sh and the README). The location of the tree it writes
# is read from the checkout's CMakePresets.json (preset_tree).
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
    # The first two write side files beside the output. A module copied to a
    # fresh path does not find its split debug info, and the clone dump is
    # read only by the coverage analysis of the host.
    "-gsplit-dwarf",
    "-fdump-ipa-clones",
    "-ffat-lto-objects",
    "-fno-fat-lto-objects",
    "-fuse-linker-plugin",
    "-fprofile",
    "-ftest-coverage",
    "-pg",
}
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
        output = item.get("output")
        if output is None and "-o" in arguments:
            # CMake versions that predate the database's optional output field
            # give the object only in the compiler command.
            index = arguments.index("-o") + 1
            if index < len(arguments):
                output = arguments[index]
        entries.append(
            CompileEntry(
                directory=directory,
                file=source.resolve(),
                output=str(output) if output is not None else None,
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
            f"there is no compilation entry matching {context!r}; examples:\n  {examples}"
        )
    # The candidates matched on the same source path, so printing that path for
    # each candidate would not tell them apart. Their objects do, and a fragment
    # of an output path is itself a valid context, so the message lists the
    # objects.
    matches = "\n  ".join(entry.output or str(entry.file) for entry in candidates[:20])
    raise BuildOracleError(
        f"ambiguous compilation context {context!r}; {len(candidates)} compilations "
        f"produced:\n  {matches}\nChoose one by passing enough of its output path to "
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
    """Return the compile-and-link command. With `optimization` None, the
    context's own level is kept, so a module built for a running host is built
    at the same level as the module run by its tests. The `link` arguments
    follow the inputs, so the linker resolves the inputs' references in them.

    With `compile_only`, the command compiles the one source to the object
    `output`. Without it, `source` may also be several inputs (the objects of
    a module of several translation units), and the command links them into
    the module."""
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
    # A context compiled with hidden visibility belongs to a module loaded by
    # the agent (limit_module_exports in CMakeLists.txt). Such a module is also
    # linked with the agent's version script, so that it exports only the
    # agent's entry points. compile_commands.json records only compile
    # options, so the link option is added here. The last -fvisibility option
    # takes effect, so one given with --extra decides.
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


def module_entries(database: Sequence[CompileEntry], entry: CompileEntry,
                   record: dict[str, Any] | None) -> list[CompileEntry]:
    """Return the target's units in compile-database order, as record_for
    receives them for a CMake build. Keep that order when linking and
    recording the objects, even if a generated unit precedes the one that
    supplied the context."""
    if record is None or not record.get("target"):
        return [entry]
    marker = f"CMakeFiles/{record['target']}.dir/"
    if not entry.output or marker not in entry.output:
        return [entry]
    base = Path(record.get("sourceDir", ""))
    units = {(base / item).resolve() for item in record.get("sources", [])
             if item and Path(item).suffix in UNIT_SUFFIXES}
    return [candidate for candidate in database
            if candidate == entry or (candidate.output and marker in candidate.output
                                      and candidate.file != entry.file and candidate.file.resolve() in units)]


def derive_unit_command(
    entry: CompileEntry,
    mode: str,
    output: Path,
    *,
    source: Path | None = None,
    extra: Iterable[str] = (),
) -> list[str]:
    """Return one host translation unit's compile command as the build ran it,
    with only its input, its output and its stopping point (-E, -S or -c)
    replaced.

    Mode "preprocess" writes the unit preprocessed (-E), from its own source.
    Mode "assemble" compiles `source`, a preprocessed unit, to assembly (-S),
    and mode "compile" compiles it to an object (-c), with every option given
    to the unit by the build, so the result matches the build's own output for
    that text. `extra` comes last, so it takes effect where it repeats an
    option.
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
    """Return the compilation that produced this object, given by its output
    path as recorded by the build."""
    matches = [entry for entry in entries if entry.output == output]
    if len(matches) != 1:
        raise BuildOracleError(
            f"{len(matches)} compilations in the database produced {output!r}")
    return matches[0]


def load_link_record(compile_db: Path, source: Path, output: str | None = None) -> dict[str, Any] | None:
    """Return the link record of the module target that builds `source`,
    written by the build beside the compile database, or None when `source` is
    not built by a module target."""
    matches = []
    for path in sorted((compile_db.parent / "module-links").glob("*.json")):
        try:
            record = json.loads(path.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as exc:
            raise BuildOracleError(f"cannot read link record {path}: {exc}") from exc
        base = Path(record.get("sourceDir", ""))
        if any(item and (base / item).resolve() == source for item in record.get("sources", [])):
            if output and f"CMakeFiles/{record['target']}.dir/" in output:
                return record
            matches.append(record)
    if len(matches) > 1:
        raise BuildOracleError(f"{source} belongs to several module targets; {output} does not identify one")
    return matches[0] if matches else None


def link_arguments(record: dict[str, Any] | None) -> list[str]:
    """Return the record's link libraries as linker arguments. A CMake target
    (a name with "::") is a library resolved by the build itself, such as Qt.
    The host process links those libraries, and a module resolves them from
    the host at load, so only libraries given by file or by plain name are
    linked here."""
    arguments: list[str] = []
    for item in (record or {}).get("linkLibraries", []):
        if not item or "::" in item or item.startswith("$<"):
            continue
        arguments.append(item if item.startswith("-") or Path(item).is_absolute() else f"-l{item}")
    return arguments


def record_interface(entry: CompileEntry, command: Sequence[str], source: Path, output: Path,
                     overlay: Path | None = None,
                     units: Sequence[tuple[Sequence[str], Path, Path]] = (),
                     options: Mapping[str, Any] | None = None,
                     autogen_root: Path | None = None) -> dict:
    """Write the module's interface record into `output`, the file made by the
    compile. A host decides from the record (tools/module_interface.py)
    whether the module may load. Headers read from `overlay`, a host's headers
    placed as in the source tree, are recorded as the source tree's headers.
    `units` are the compilations of a module of several translation units
    (command, directory, source), and the record covers their headers
    together. `options` are the oracle options used to build the module,
    recorded so that agentctl can build it again the same way
    (oracleOptions). Return the record."""
    import module_interface
    build_dir = find_build_dir(entry)
    places = module_interface.trees(build_dir)
    if overlay is not None:
        places = [("source", overlay), *places]
    if autogen_root is not None:
        places = [("build", autogen_root), *places]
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
    """Return the interface record of the host identified by `host` (a running
    host's PID or socket, or an executable), where the record was found, and
    the directory below the build directory that holds the host's project
    headers."""
    import module_interface
    try:
        record, found = module_interface.host_record(host)
    except (RuntimeError, OSError, ValueError) as exc:
        raise BuildOracleError(f"reading the host's interface record failed: {exc}") from exc
    if record is None:
        raise BuildOracleError(
            f"host {host} does not have an interface record to build against: CMake did not find "
            "Python to record it when the host was built, and such a host loads a module only when the load "
            "takes it unchecked (snippet.load acceptUnchecked); build without --host")
    build_dir = find_build_dir(entry)
    source_tree = dict(module_interface.trees(build_dir))["source"]
    try:
        directory = module_interface.overlay(record, source_tree, build_dir / "host-interface")
    except (RuntimeError, subprocess.CalledProcessError) as exc:
        raise BuildOracleError(f"placing the host's headers failed: {exc}") from exc
    return record, found, directory


def find_build_dir(entry: CompileEntry) -> Path:
    """Return the build directory of a compile entry: the entry's directory, or
    the nearest parent of it, that holds CMakeCache.txt."""
    for directory in (entry.directory, *entry.directory.parents):
        if (directory / "CMakeCache.txt").is_file():
            return directory
    raise BuildOracleError(f"there is no CMakeCache.txt above {entry.directory}")


def command_record(entry: CompileEntry, command: Sequence[str], output: Path) -> dict[str, Any]:
    return {
        "contextFile": str(entry.file),
        "workingDirectory": str(entry.directory),
        "output": str(output.resolve()),
        "arguments": list(command),
        "shell": shlex.join(command),
    }


def cmake_inputs(build_dir: Path) -> list[Path]:
    """Return the files listed by CMake as prerequisites for regenerating the
    build."""
    ninja = build_dir / "build.ninja"
    if not ninja.is_file():
        make = build_dir / "CMakeFiles/Makefile.cmake"
        if not make.is_file():
            return []
        match = re.search(r"^set\(CMAKE_MAKEFILE_DEPENDS\s+(.*?)^\s*\)",
                          make.read_text(), re.MULTILINE | re.DOTALL)
        if match is None:
            raise BuildOracleError(f"{make} does not list the CMake configure inputs")
        return [build_dir / name for name in shlex.split(match[1])]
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
    """Return the CMake inputs changed after the compile database was written.
    The database and the link and interface records beside it are stale until
    the build is configured again."""
    written = compile_db.stat().st_mtime_ns
    return [path for path in cmake_inputs(compile_db.parent) if path.exists() and path.stat().st_mtime_ns > written]


def autogen_step(build_dir: Path, unit: Path) -> str | None:
    """Return the build tool's target that writes `unit`, when `unit` is the
    unit generated by CMake's AUTOMOC for a target
    (<dir>/<target>_autogen/mocs_compilation.cpp below the build directory),
    or None for any other unit. A target with AUTOMOC off does not have such a
    unit."""
    try:
        relative = unit.resolve().relative_to(build_dir.resolve())
    except ValueError:
        return None
    if relative.name == "mocs_compilation.cpp" and relative.parent.name.endswith("_autogen"):
        return relative.parent.as_posix()
    return None


def autogen_recipe(line: str, build_dir: Path) -> tuple[list[str], Path]:
    """Return a recipe's arguments and working directory. CMake may prefix a
    recipe with cd to the target's binary directory."""
    args = shlex.split(line)
    if args[:1] == ["cd"] and args[2:3] == ["&&"]:
        return args[3:], build_dir / args[1]
    return args, build_dir


def ninja_autogen_command(build_dir: Path, step: str) -> tuple[list[str], Path]:
    listed = subprocess.run(["ninja", "-C", str(build_dir), "-t", "commands", step],
                            capture_output=True, text=True, check=False)
    if listed.returncode != 0:
        raise BuildOracleError(f"ninja does not know the autogen step {step}: {listed.stderr.strip()[-500:]}")
    own = f"{Path(step).name}.dir/AutogenInfo.json"
    commands = [line for line in listed.stdout.splitlines() if line.strip()]
    autogen = [line for line in commands if " -E cmake_autogen " in line and own in line]
    others = [line for line in commands if line not in autogen]
    if others:
        raise BuildOracleError(f"building the autogen step {step} would also run {len(others)} other command(s), "
                               "so the oracle did not build it: " + "; ".join(line[:240] for line in others[:5]))
    if len(autogen) == 1:
        args, cwd = autogen_recipe(autogen[0], build_dir)
        # Ninja may append timestamp and depfile commands.
        args = args[:args.index("&&")] if "&&" in args else args
        if len(args) == 5 and args[1:3] == ["-E", "cmake_autogen"]:
            return args, cwd
    raise BuildOracleError(f"expected one CMake autogen invocation for {step} in {build_dir}")


def make_autogen_command(build_dir: Path, step: str) -> tuple[list[str], Path]:
    """Return the autogen invocation from CMake's Unix Makefiles output. make
    can execute recursive and '+' recipes even with -n, so this function reads
    the generated target graph and recipes instead, and the caller runs only
    cmake_autogen.
    """
    target = Path(step)
    rules = target.parent / "CMakeFiles"
    own = rules / f"{target.name}.dir"
    stamps = rules / f"{target.name}_timestamp_deps.dir"
    graph = (build_dir / "CMakeFiles/Makefile2").read_text().splitlines()

    def prerequisites(folder: Path) -> set[str]:
        paths = [line.partition(":")[2] for line in graph if line.startswith(f"{folder}/all:")]
        if not paths:
            raise BuildOracleError(f"CMake's Makefile2 does not describe {folder}/all for autogen step {step}")
        return {name for path in paths for name in shlex.split(path)}

    folders = [own]
    other = prerequisites(own)
    if str(stamps / "all") in other:
        other.remove(str(stamps / "all"))
        other.update(prerequisites(stamps))
        folders.append(stamps)
    if other:
        raise BuildOracleError(f"building the autogen step {step} would also build " + ", ".join(sorted(other)))

    commands = []
    for folder in folders:
        makefile = build_dir / folder / "build.make"
        text = makefile.read_text(encoding="utf-8").replace("\\\n", " ")
        cmake = next((line.partition("=")[2].strip() for line in text.splitlines()
                      if line.startswith("CMAKE_COMMAND =")), None)
        rule = ""
        for line in text.splitlines():
            if not line.startswith("\t"):
                rule = line.partition(":")[0].strip()
                continue
            # The clean and depend rules are separate Make targets, and neither
            # is run.
            if rule in (str(folder / "clean"), str(folder / "depend")):
                continue
            args, cwd = autogen_recipe(line.strip().lstrip("@"), build_dir)
            if not args:
                continue
            if args[0] == "$(CMAKE_COMMAND)" and cmake is not None:
                args[0] = cmake
            if args[0] == cmake and args[1:3] == ["-E", "cmake_echo_color"]:
                continue
            if (args[0] == cmake and args[1:3] == ["-E", "touch"] and len(args) == 4
                    and (cwd / args[3]).resolve() == build_dir / step / "timestamp"):
                continue
            if (folder == own and args[0] == cmake and args[1:3] == ["-E", "cmake_autogen"]
                    and len(args) == 5 and (cwd / args[3]).resolve() == build_dir / own / "AutogenInfo.json"):
                commands.append((args, cwd))
                continue
            raise BuildOracleError(f"building the autogen step {step} would also run {line.strip()} in {makefile}")
    if len(commands) != 1:
        raise BuildOracleError(f"expected one CMake autogen invocation for {step} in {build_dir}")
    return commands[0]


def refresh_autogen(build_dir: Path, step: str, guarded: Sequence[Path], *,
                    private: Path | None = None, overlay: Path | None = None,
                    replacement: tuple[Path, Path] | None = None,
                    moc_inputs: set[Path] | None = None) -> dict[str, Any]:
    """Generate the target's Qt sources without building its dependencies.

    For an ordinary build, Ninja runs the autogen step after its commands were
    checked (ninja_autogen_command); with Unix Makefiles, the checked CMake
    invocation runs directly. For a host overlay, both generators run CMake
    with private inputs and outputs and leave the ordinary cache unchanged.
    """
    if (build_dir / "build.ninja").is_file():
        generator = "Ninja"
        invocation, cwd = ninja_autogen_command(build_dir, step)
        command = ["ninja", "-C", str(build_dir), step]
    elif (build_dir / "CMakeFiles/Makefile2").is_file():
        generator = "Unix Makefiles"
        invocation, cwd = make_autogen_command(build_dir, step)
        command = invocation
    else:
        raise BuildOracleError(f"{build_dir} does not have Ninja or Unix Makefiles autogen rules for {step}")
    if private is not None:
        assert overlay is not None
        info = read_autogen_info(invocation, cwd)
        command = overlay_autogen(invocation, cwd, info, private, overlay, replacement)
    generated = (private or build_dir) / step / "mocs_compilation.cpp"
    earlier = generated.read_bytes() if generated.is_file() else None
    before = {str(path): binary_reading(path) for path in guarded}
    done = run_in_background(command, cwd=cwd, capture_output=True, text=True, check=False)
    after = {str(path): binary_reading(path) for path in guarded}
    changed = [name for name in before if before[name] != after[name]]
    if changed:
        raise BuildOracleError(f"building the autogen step {step} changed the host binary {changed[0]} "
                               f"(before {before[changed[0]]}, after {after[changed[0]]}); the oracle stopped before compiling")
    if done.returncode != 0:
        raise BuildOracleError(f"the autogen step {step} failed: {(done.stdout + done.stderr).strip()[-2000:]}")
    if not generated.is_file():
        raise BuildOracleError(f"the autogen step {step} did not produce {generated}")
    result = {"step": step, "generator": generator, "ran": True,
              "created": earlier is None, "changed": generated.read_bytes() != earlier,
              "hostBinaries": {name: {"before": before[name], "after": after[name]} for name in before}}
    if private is not None:
        assert overlay is not None and moc_inputs is not None
        moc_inputs.update(check_moc_inputs(generated.parent, info, cwd, overlay, private))
        result["directory"] = str(generated.parent)
    return result


def read_autogen_info(invocation: Sequence[str], cwd: Path) -> dict[str, Any]:
    original = cwd / invocation[3]
    try:
        return json.loads(original.read_text())
    except (OSError, ValueError) as exc:
        raise BuildOracleError(f"reading CMake autogen settings {original}: {exc}") from exc


def overlay_autogen(invocation: Sequence[str], cwd: Path, info: dict[str, Any], private: Path, overlay: Path,
                    replacement: tuple[Path, Path] | None) -> list[str]:
    """Adapt CMake's target metadata to the host's project headers, and return
    the autogen command that reads the adapted metadata. CMake still decides
    how to scan the inputs, run moc and uic, and emit the units.
    """
    import module_interface
    original = (cwd / invocation[3]).resolve()
    build_dir = Path(info["CMAKE_BINARY_DIR"])
    source_tree = Path(info["CMAKE_SOURCE_DIR"])

    def mapped(name: str) -> str:
        path = Path(name)
        if not path.is_relative_to(build_dir):
            return str(module_interface.overlay_path(path, overlay, source_tree) or path)
        return name

    if info.get("MULTI_CONFIG"):
        raise BuildOracleError(f"host-targeted autogen requires a single configuration in {original}")
    generated_dir = Path(info["BUILD_DIR"])
    # CMake stores these as absolute paths. Move its outputs together so
    # generated #includes keep resolving relative to the generated units.
    for key in ("BUILD_DIR", "INCLUDE_DIR", "MOC_COMPILATION_FILE", "MOC_PREDEFS_FILE",
                "PARSE_CACHE_FILE", "SETTINGS_FILE", "DEP_FILE"):
        if info.get(key):
            info[key] = str(private / Path(info[key]).relative_to(build_dir))
    for row in info["HEADERS"]:
        row[0] = mapped(row[0])
    if replacement is not None:
        for row in info["SOURCES"]:
            if Path(row[0]) == replacement[0]:
                row[0] = str(replacement[1])
    info["MOC_SKIP"] = [mapped(name) for name in info.get("MOC_SKIP", [])]
    # The compiler and moc search the same overlay directories in the same
    # order. moc's configured includes are paths, not command-line options.
    includes = []
    for name in info["MOC_INCLUDES"]:
        if Path(name).is_relative_to(generated_dir):
            includes.append(str(private / Path(name).relative_to(build_dir)))
            continue
        counterpart = mapped(name)
        if counterpart != name:
            includes.append(counterpart)
        includes.append(name)
    info["MOC_INCLUDES"] = includes
    private_info = private / original.relative_to(build_dir)
    private_info.parent.mkdir(parents=True, exist_ok=True)
    private_info.write_text(json.dumps(info))
    return [*invocation[:3], str(private_info), invocation[4]]


def check_moc_inputs(generated: Path, info: Mapping[str, Any], cwd: Path, overlay: Path,
                     private: Path) -> set[Path]:
    """Check the dependencies actually read by moc, and return them. CMake can
    find a header next to a source that includes moc_*.cpp before moc's
    include paths are searched, so the check refuses when moc read a
    working-tree header that differs from the host's.
    """
    import module_interface
    source_tree = Path(info["CMAKE_SOURCE_DIR"])
    build_dir = Path(info["CMAKE_BINARY_DIR"])
    inputs = set()
    for listing in generated.rglob("*.d"):
        for path in dependencies(listing, cwd):
            path = path.resolve()
            if path.is_relative_to(private):
                continue
            inputs.add(path)
            if path.is_relative_to(build_dir):
                continue
            counterpart = module_interface.overlay_path(path, overlay, source_tree)
            if counterpart is not None and path.read_bytes() != counterpart.read_bytes():
                raise BuildOracleError(f"moc read {path} instead of the target host's {counterpart}; "
                                       "list the header in the CMake target's sources so AUTOMOC can use its overlay")
    return inputs


def private_autogen_includes(arguments: Sequence[str], cwd: Path, build_dir: Path, private: Path,
                             steps: Sequence[str]) -> list[str]:
    """Replace the generated include directories, including for sources
    that include a .moc or ui_*.h rather than using mocs_compilation.cpp."""
    originals = {build_dir / step / "include": private / step / "include" for step in steps}
    rewritten = []
    args = iter(arguments)
    for arg in args:
        if not arg.startswith("-I"):
            rewritten.append(arg)
            continue
        path = next(args, "") if arg == "-I" else arg[2:]
        replacement = originals.get((cwd / path).resolve())
        rewritten.extend(["-I", str(replacement) if replacement is not None else path])
    return rewritten


def host_binaries(build_dir: Path, explicit: Path | None) -> list[Path]:
    """Return the host binaries to be left unchanged by a configure of
    `build_dir`: every host binary listed in the build's link records, and
    `explicit`."""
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
    """Return a host binary's modification time, size and build id."""
    if not path.is_file():
        return {"missing": True}
    status = path.stat()
    try:
        build_id = read_build_id(path)
    except BuildIdError:
        build_id = None
    return {"mtimeNs": status.st_mtime_ns, "size": status.st_size, "buildId": build_id}


def checkout_of(path: Path) -> Path | None:
    """Return the git top level of the checkout that contains a file, or None
    outside git."""
    directory = path if path.is_dir() else path.parent
    done = subprocess.run(["git", "-C", str(directory), "rev-parse", "--show-toplevel"],
                          capture_output=True, text=True, check=False)
    return Path(done.stdout.strip()).resolve() if done.returncode == 0 and done.stdout.strip() else None


def configured_for(build_dir: Path) -> Path | None:
    """Return the source directory of a configured build tree
    (CMAKE_HOME_DIRECTORY in its CMakeCache.txt), or None without a cache."""
    cache = build_dir / "CMakeCache.txt"
    if not cache.is_file():
        return None
    for line in cache.read_text(encoding="utf-8", errors="replace").splitlines():
        if line.startswith("CMAKE_HOME_DIRECTORY:"):
            return Path(line.partition("=")[2]).resolve()
    return None


# Every macro form in a preset's binaryDir (cmake-presets(7), "Macro
# Expansion"). preset_tree expands only the macros that depend on the checkout
# and the preset alone, and refuses the others.
_PRESET_MACRO = re.compile(r"\$(?:\{(\w+)\}|(env|penv|vendor)\{[^}]*\})")


def preset_tree(checkout: Path, preset: str = CONFIGURE_PRESET) -> Path:
    """Return the tree written by a configure preset of a checkout: its
    binaryDir in the checkout's CMakePresets.json, following "inherits", with
    ${sourceDir}, ${sourceParentDir}, ${sourceDirName}, ${presetName},
    ${fileDir} and ${dollar} expanded as cmake expands them. That file is the
    single source of truth for the location of a checkout's tree, and every
    tool and test reads the location through this function."""
    checkout = checkout.resolve()
    presets_file = checkout / "CMakePresets.json"
    purpose = f"the location of the tree written by the {preset!r} configure preset, where the tools build modules"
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
            raise BuildOracleError(f"{presets_file} does not have a configure preset {name!r}"
                                   + (f" (inherited by {seen[-1]!r})" if seen else "") + f"; it gives {purpose}")
        if "binaryDir" in entry:
            binary_dir = entry["binaryDir"]
            break
        seen.append(name)
        inherits = entry.get("inherits", [])
        inherits = [inherits] if isinstance(inherits, str) else inherits
        if not inherits or inherits[0] in seen:
            raise BuildOracleError(f"the configure preset {preset!r} in {presets_file} does not set a binaryDir"
                                   f"{' through ' + ' -> '.join(seen) if len(seen) > 1 else ''}; it gives {purpose}")
        name = inherits[0]
    values = {"sourceDir": str(checkout), "sourceParentDir": str(checkout.parent),
              "sourceDirName": checkout.name, "presetName": preset, "fileDir": str(checkout), "dollar": "$"}

    def expand(found: re.Match[str]) -> str:
        if found.group(1) in values:
            return values[found.group(1)]
        raise BuildOracleError(f"the binaryDir {binary_dir!r} of the configure preset {preset!r} in {presets_file} "
                               f"uses {found.group(0)}, and the tools do not expand it; write the tree's location with "
                               "${sourceDir} or a path relative to the checkout")

    tree = Path(_PRESET_MACRO.sub(expand, binary_dir))
    return tree if tree.is_absolute() else checkout / tree


def tree_for(source: Path, context: str | None, fallback: Path) -> Path:
    """Return the build tree for a source when the caller does not give one:
    the tree written by the `release` preset in the checkout that contains the
    source (preset_tree). A source outside any checkout belongs to its
    context's checkout, the checkout of `fallback` (the tree whose compile
    database contains the context); without a context, the source does not
    have a tree."""
    checkout = checkout_of(source)
    if checkout is not None:
        return preset_tree(checkout)
    if context is None:
        raise BuildOracleError(f"{source} is not in a git checkout, so it does not have a build tree of its own; give --context, the "
                               "compilation that supplies its tree and flags")
    return fallback


def main_worktree(checkout: Path) -> Path | None:
    """Return the main worktree of the repository that contains a checkout
    (the first one listed by `git worktree list`), or None outside git."""
    done = subprocess.run(["git", "-C", str(checkout), "worktree", "list", "--porcelain"],
                          capture_output=True, text=True, check=False)
    for line in done.stdout.splitlines() if done.returncode == 0 else []:
        if line.startswith("worktree "):
            return Path(line.partition(" ")[2]).resolve()
    return None


@dataclass(frozen=True)
class BuildSetting:
    """One setting that a tree configured by the tools shares with the build
    of the host, so that code compiled in that tree matches the host's code.

    The setting is read from the first of `variables` that the host build's
    CMakeCache.txt records. cmake reads `environment` itself when that
    variable is set, and the tools then pass nothing for the setting. A
    `required` setting stops the configure when neither gives it; for any
    other setting cmake chooses its default."""
    name: str
    description: str
    variables: tuple[str, ...]
    environment: str
    required: bool


# The settings that the host's build decides for every tree configured by the
# tools. configure_tree and each test that configures a tree of its own take
# their cmake options from build_settings, so a setting added here reaches all
# of them.
BUILD_SETTINGS = (
    BuildSetting("qt", "Qt installation", ("CMAKE_PREFIX_PATH", "Qt6_DIR"), "CMAKE_PREFIX_PATH", True),
    BuildSetting("compiler", "C++ compiler", ("CMAKE_CXX_COMPILER",), "CXX", False),
)


@dataclass(frozen=True)
class BuildSettings:
    """The cmake options of each setting and where each was read, keyed by
    the setting's name."""
    found: Mapping[str, tuple[list[str], dict[str, str]]]

    @property
    def options(self) -> list[str]:
        return [option for options, _where in self.found.values() for option in options]

    def report(self) -> dict[str, dict[str, str]]:
        return {name: where for name, (_options, where) in self.found.items()}


def settings_of_tree(cache: Path) -> BuildSettings:
    """Return the settings recorded in a tree's CMakeCache.txt, as cmake
    options for another configure and where each was read. A setting that the
    cache does not record, or a cache that does not exist, leaves the setting
    out."""
    values: dict[str, str] = {}
    if cache.is_file():
        for line in cache.read_text(encoding="utf-8", errors="replace").splitlines():
            name, _, value = line.partition("=")
            values[name.partition(":")[0]] = value
    found: dict[str, tuple[list[str], dict[str, str]]] = {}
    for setting in BUILD_SETTINGS:
        for variable in setting.variables:
            value = values.get(variable, "")
            if value and not value.endswith("-NOTFOUND"):
                found[setting.name] = ([f"-D{variable}={value}"], {"from": str(cache), "variable": variable,
                                                                     "value": value})
                break
    return BuildSettings(found)


def build_settings(checkout: Path) -> BuildSettings:
    """Return the settings of a tree configured by the tools for `checkout`.

    For each setting this is its environment variable when it is set, and
    cmake reads that variable itself. Otherwise it is the value recorded in
    the main worktree's own tree (the tree written by its `release` preset,
    found through git), the tree that built the main checkout's host. Code
    compiled for a host must use the host's settings, so a required setting
    that neither source gives stops with BuildOracleError. Any other setting
    is then left to cmake's default, and the report says so."""
    main = main_worktree(checkout)
    cache = preset_tree(main) / "CMakeCache.txt" if main is not None else None
    recorded = settings_of_tree(cache) if cache is not None else BuildSettings({})
    found: dict[str, tuple[list[str], dict[str, str]]] = {}
    for setting in BUILD_SETTINGS:
        environment = os.environ.get(setting.environment)
        if environment:
            found[setting.name] = ([], {"from": "the environment", "variable": setting.environment,
                                        "value": environment})
        elif setting.name in recorded.found:
            found[setting.name] = recorded.found[setting.name]
        elif setting.required:
            variables = " nor ".join(setting.variables)
            where = (f"{cache}: it " + (f"sets neither {variables}" if len(setting.variables) > 1 else
                                         f"does not set {variables}")
                     if cache.is_file() else f"{cache}: it does not exist") if cache is not None else \
                f"the main worktree of {checkout}, not reported by git"
            raise BuildOracleError(
                f"the oracle does not know the {setting.description} for configuring {preset_tree(checkout)}: "
                f"{setting.environment} is not set, and the main worktree's tree does not give one ({where}). "
                f"Set {setting.environment} to the {setting.description} used to build the host, or configure "
                f"the main worktree's tree (cmake --preset {CONFIGURE_PRESET} there, with {variables.replace(' nor ', ' or ')}); "
                "the oracle reads that tree's cache")
        else:
            found[setting.name] = ([], {"from": "cmake's default", "variable": setting.variables[0], "value": ""})
    return BuildSettings(found)


def build_tree_lock(build_dir: Path) -> Path:
    """Return the lock file in `build_dir`. Every cmake and ninja step of the
    oracle in that tree holds the file's exclusive lock
    (file_lock.exclusive)."""
    return build_dir.resolve() / "qtra-build.lock"


def configure_tree(build_dir: Path, checkout: Path, settings: BuildSettings | None = None) -> dict[str, Any]:
    """Configure a tree that does not exist yet with the preset that sets the
    options. The preset writes one tree (preset_tree). The settings are
    `settings` when given (settings_of_tree), else build_settings(checkout),
    and the result reports each of them. Configuring does not build
    anything, and a tree that was never configured does not contain a host
    binary."""
    if build_dir.resolve() != preset_tree(checkout).resolve():
        raise BuildOracleError(f"{build_dir} does not have a compile database, and the oracle configures only the tree written by the "
                               f"{CONFIGURE_PRESET!r} preset ({preset_tree(checkout)}); configure {build_dir} "
                               "yourself or give that tree")
    settings = settings if settings is not None else build_settings(checkout)
    done = run_in_background(["cmake", "--preset", CONFIGURE_PRESET, "-S", str(checkout), *settings.options],
                             cwd=checkout, capture_output=True, text=True, check=False)
    if done.returncode != 0:
        used = "; ".join(f"{name} from {where['variable']} in {where['from']} ({where['value']})"
                         for name, where in settings.report().items())
        raise BuildOracleError(f"configuring {build_dir} with the {CONFIGURE_PRESET!r} preset ({used}) failed: "
                               f"{(done.stdout + done.stderr).strip()[-2000:]}")
    return {"preset": CONFIGURE_PRESET, "tree": str(build_dir), "created": True, **settings.report()}


def source_revision(directory: Path) -> str | None:
    """Return the commit checked out in the source's directory, or None
    outside git."""
    done = subprocess.run(["git", "-C", str(directory), "rev-parse", "HEAD"], capture_output=True, text=True, check=False)
    return done.stdout.strip() if done.returncode == 0 else None


def dependencies(listing: Path, directory: Path) -> list[Path]:
    """Return the files in a compiler's -MD listing: the source and every
    header."""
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
                   interface: bool = True, host: str | None = None,
                   respect_access_control: bool = False, dry_run: bool = False,
                   configure: bool = True) -> dict[str, Any]:
    """Build `source` with the flags of `context` (by default the source's own
    compilation) and return the command record.

    The compile database and the records beside it are written when CMake
    configures the build. When a CMake input is newer than the database, the
    build is configured again first (`configure`, a cmake run that only
    configures), or the call refuses and reports the input. The host binaries
    listed in the link records, and `host_binary`, are read before and after
    that configure (time, size and build id, under "configured"). A change
    stops the build, and without a host binary to read, the oracle does not
    configure. A header or the source that changes while the compiler reads
    it, for example because another commit is checked out in the same
    checkout, makes the call refuse: the module could contain the sources of
    two commits. The result reports the commit checked out at the start and
    at the end.

    A source built by a module target goes to that target's output, linked
    with its libraries, so the call does not need flags. Any other source
    needs `output`. The shared object is written beside its output and
    renamed onto it, so a host that has the previous file mapped keeps that
    file. Unless `interface` is false, every module gets an interface record
    (record_interface), and a host decides by that record whether to load the
    module.

    With `host` (a running host's PID or socket, or an executable), the module
    is built against that host's interface. The host's project headers are
    fetched from git by the blob ids in its record and placed below the build
    directory, and each search directory's counterpart there comes right
    before it, so the module reads exactly the headers used to build the
    host. The module's record is then checked against the host's, and a
    source that needs a header newer than the host's fails to compile.

    The source is built with the tree of the checkout that contains it (its
    git top level, compared with the tree's CMAKE_HOME_DIRECTORY). A tree
    configured for another checkout is refused, because its include paths,
    generated files and records describe that checkout. A source outside any
    checkout takes its context's tree. A missing tree at the location written
    by the `release` preset (preset_tree) is configured with that preset and
    with the host build's settings (build_settings), and the result reports
    this under "configured". The reported revision is the commit of the
    source's checkout, and the module is linked with that checkout's version
    script.

    A module target of several units is built from all of them
    (module_entries). When one of them is the mocs_compilation.cpp written by
    CMake's AUTOMOC, the target's autogen step is built first
    (refresh_autogen refuses when that step would build anything else), so
    the call also works in a tree that is configured but was never built.
    Under `host`, moc uses the same overlay as the compiler and writes only to
    a private autogen directory.
    """
    compile_db = compile_db.resolve()
    source = source.resolve()
    if not source.is_file():
        raise BuildOracleError(f"source is not a regular file: {source}")
    # Every step that reads, regenerates or builds the tree, from its
    # configure to the autogen steps and the reading of the compile database
    # and link records they write, runs under one exclusive lock on the tree
    # (build_tree_lock), because ninja fails ("failed recompaction") when two
    # oracles run cmake and ninja in one tree at once. The compile and link of
    # the module itself run outside the lock, so modules still build in
    # parallel. The directory of a tree about to be configured by the oracle
    # is created first, so the lock file has a place. A missing tree that will
    # not be configured is not locked.
    if (not compile_db.is_file() and not dry_run and configure and checkout_of(source) is not None
            and compile_db.parent.resolve() == preset_tree(checkout_of(source)).resolve()):
        compile_db.parent.mkdir(parents=True, exist_ok=True)
    held = file_lock.exclusive(build_tree_lock(compile_db.parent)) if compile_db.parent.is_dir() else nullcontext(0.0)
    with ExitStack() as lifetime, ExitStack() as locked:
        # Private autogen files stay until compilation and interface recording
        # finish, even after the build tree lock is released.
        waited = locked.enter_context(held)
        # A module is built with the tree of the checkout that contains its
        # source, because that tree's include paths, generated files and
        # records describe that checkout. A source outside any checkout takes
        # its context's tree.
        tree = compile_db.parent
        source_checkout = checkout_of(source)
        configured: dict[str, Any] = {}
        if not compile_db.is_file() and source_checkout is not None and not dry_run and configure:
            configured = configure_tree(tree, source_checkout)
        tree_checkout = configured_for(tree)
        if source_checkout is not None and tree_checkout is not None and tree_checkout != source_checkout:
            raise BuildOracleError(f"{source} belongs to the checkout {source_checkout}, and the build tree {tree} was "
                                   f"configured for the checkout {tree_checkout}; its include paths, generated files "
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
                                       + f"; configure the build again (cmake {compile_db.parent}); a configure does not build anything")
            if stale:
                # A configure does not build anything. The host binaries to be
                # left unchanged by the configure are read before and after it,
                # and a change stops the build. Without a host binary to read, the
                # oracle does not configure.
                guarded = host_binaries(compile_db.parent, host_binary)
                if not guarded:
                    raise BuildOracleError(f"{compile_db} is older than {stale[0]}, and the link records do not give a host binary "
                                           "that configuring must leave alone; give it with --host-binary, or configure "
                                           f"by hand (cmake {compile_db.parent}) and compare it yourself")
                before = {str(path): binary_reading(path) for path in guarded}
                done = run_in_background(["cmake", str(compile_db.parent)], capture_output=True, text=True,
                                         check=False)
                if done.returncode != 0:
                    raise BuildOracleError(f"configuring {compile_db.parent} again failed: {done.stderr.strip()[-2000:]}")
                after = {str(path): binary_reading(path) for path in guarded}
                configured = {"because": [str(path) for path in stale],
                              "hostBinaries": {name: {"before": before[name], "after": after[name]} for name in before}}
                changed = [name for name in before if before[name] != after[name]]
                if changed:
                    raise BuildOracleError(f"configuring {compile_db.parent} changed the host binary {changed[0]} "
                                           f"(before {before[changed[0]]}, after {after[changed[0]]}); the oracle stopped before building")
        database = load_database(compile_db)
        if source_checkout is None and context is None and not any(item.file == source for item in database):
            # A source outside any checkout, and not compiled by the tree
            # itself, does not belong to a tree until a context identifies one.
            raise BuildOracleError(f"{source} is not in a git checkout and is not compiled by this tree, so it does not have "
                                   "a build tree of its own; give --context, the compilation that supplies its tree and flags")
        entry = select_entry(database, context or str(source))
        record = load_link_record(compile_db, entry.file, entry.output)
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
        host_record = overlay = None
        found: dict[str, Any] = {}
        if host is not None:
            host_record, found, overlay = host_overlay(entry, host)
        staging = output.with_name(output.name + ".new")
        options = dict(optimization=optimization, disable_access_control=not respect_access_control, extra=tokens,
                       module_map=module_map)
        # In a module of several translation units, each unit is compiled to an
        # object of its own, with its own flags and its own dependency listing,
        # and the objects are linked. A module of one unit is compiled and
        # linked in one step.
        units = [(unit, source if unit == entry else unit.file) for unit in module_entries(database, entry, record)]
        # The compile database is written into the build directory described by
        # it.
        steps = [step for step in (autogen_step(compile_db.parent, unit_source) for _unit, unit_source in units) if step]
        private = None
        if overlay is not None and steps:
            private = Path(lifetime.enter_context(tempfile.TemporaryDirectory(prefix="qtra-autogen-", dir=tree)))
            units = [(unit, private / unit_source.relative_to(tree) if autogen_step(tree, unit_source) else unit_source)
                     for unit, unit_source in units]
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
        if private is not None:
            compiles = [private_autogen_includes(unit_command, unit.directory, tree, private, steps)
                        for unit_command, (unit, _unit_source) in zip(compiles, units)]
        result = command_record(entry, command, output)
        result.update(target=(record or {}).get("target"))
        if waited:
            result["buildTreeLock"] = {"path": str(build_tree_lock(compile_db.parent)), "waitedMs": round(waited)}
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
        moc_inputs: set[Path] = set()
        autogen_started = time.time_ns()
        if steps:
            result["autogen"] = [refresh_autogen(tree, step, host_binaries(tree, host_binary),
                                                private=private, overlay=overlay, replacement=(entry.file, source),
                                                moc_inputs=moc_inputs)
                                 for step in steps]
        locked.close()
        revision_at = source.parent if source_checkout is not None else entry.file.parent
        head = source_revision(revision_at)
        started = time.time_ns()
        listings: list[tuple[Path, Path]] = []
        steps = [(unit_command, unit.directory) for unit_command, (unit, _unit_source) in zip(compiles, units)] \
            or [(command, entry.directory)]
        for index, (step, directory) in enumerate(steps):
            listing = staging.with_name(f"{staging.name}.{index}.d")
            listings.append((listing, directory))
            completed = run_in_background([*step, "-MD", "-MF", str(listing)], cwd=directory, check=False)
            if completed.returncode != 0:
                raise BuildOracleError(f"compiler exited with status {completed.returncode}"
                                       + (f" compiling {units[index][1]}" if compiles else ""))
        try:
            if compiles:
                completed = run_in_background(command, cwd=entry.directory, check=False)
                if completed.returncode != 0:
                    raise BuildOracleError(f"linking the {len(objects)} objects exited with status {completed.returncode}")
            if not staging.is_file():
                raise BuildOracleError(f"compiler succeeded but did not create {staging}")
            if interface or host_record is not None:
                written = record_interface(entry, command, source, staging, overlay,
                                           units=[(unit_command, unit.directory, unit_source)
                                                  for unit_command, (unit, unit_source) in zip(compiles, units)],
                                           options={"extra": requested, "optimization": optimization,
                                                    "respectAccessControl": respect_access_control},
                                           autogen_root=private)
                result["interfaceHeaders"] = len(written["headers"])
                if host_record is not None:
                    import module_interface
                    verdict = module_interface.admits(written, host_record)
                    result["interfaceAdmission"] = verdict
                    if not verdict["admitted"]:
                        # A header read from the working tree instead of the
                        # overlay, through a relative path from a file outside the
                        # overlay, still differs from the host's header.
                        staging.unlink()
                        raise BuildOracleError(f"built {source} against the host's interface, and the host would "
                                               f"refuse it: {verdict['reason']}")
        finally:
            for unit_object in objects:
                unit_object.unlink(missing_ok=True)
        # A file read by the compiler that changed after the compile started may
        # be in the module in either version, and the record may describe the
        # other version.
        changed = [path for listing, directory in listings for path in dependencies(listing, directory)
                   if path.exists() and path.stat().st_mtime_ns > started]
        changed.extend(path for path in sorted(moc_inputs)
                       if not path.exists() or path.stat().st_mtime_ns > autogen_started)
        for listing, _directory in listings:
            listing.unlink(missing_ok=True)
        if changed:
            staging.unlink(missing_ok=True)
            raise BuildOracleError(f"{changed[0]} changed while {source.name} was being built" + (f", and {len(changed) - 1} more files" if len(changed) > 1 else "")
                                   + "; build it again")
        result["revision"] = {"atStart": head, "atEnd": source_revision(revision_at), "checkout": str(checkout)}
        os.replace(staging, output)
        return result


if __name__ == "__main__":
    # The oracle's command line is agentctl's. Run as a script, this file only
    # prints that and exits with status 2, so an old command fails instead of
    # appearing to build a module.
    print("compile_snippet.py is a library, the build oracle that agentctl runs. "
          "The command is: python3 tools/agentctl.py compile <source>", file=sys.stderr)
    raise SystemExit(2)
