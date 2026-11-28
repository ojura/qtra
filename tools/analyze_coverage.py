#!/usr/bin/env python3
"""Decide, at build time, whether replacing a function can be complete.

Replacing a function by rewriting its entry reaches only the calls that arrive
at the entry. Where the compiler inlined the function, cloned it, folded it
with another function or optimized a caller around its body, that code keeps
running the original. The optimized binary keeps only traces of these
decisions, such as two names at one address or the symbol of a clone, and the
compiler knows all of them while it builds.

This tool reads the build's records and writes a manifest keyed by the
executable's build id. The runtime checks that its own binary matches the
manifest, and it reports the manifest's findings. The runtime does not try to
rediscover the compiler's decisions from the code in memory.

The tool reads these pieces of evidence, and each one answers one question:

  final ELF symbols        two names at one address, so patching one also
                           patches the other
  patchable entries        whether the function has a reserved area at all
  IPA clone dumps          inlined copies and specialized clones, recorded by
                           the compiler as it made them
  preparation provider     how the build kept callers from depending on the
                           body; this is why DWARF is not needed here
  build id                 that all of the above describes the binary being
                           analyzed
  caller execution domain  which threads the callers run on; the other
                           evidence does not answer this

Coverage is complete only when every piece of evidence that could reveal a
copy (each "modality" in the report) is answered. A target prepared as an
opaque non-LTO translation unit does not need inline evidence from DWARF:
callers in other units could only see the declaration, so they could not have
inlined the body.

A complete call graph shows the callers of a function, but not the threads
that run those callers, so the execution domain of the callers is recorded in
a field of its own. An ELF file does not record the threads.

The field also records how well the domain is known, as one of four
strengths:

  proved     every caller is enumerated and each caller's thread is
             established
  declared   the application that embeds the agent states the domain and
             takes responsibility for the claim
  observed   the callers were seen running on these threads; other threads
             may still reach them
  unknown    the domain was not stated

Only a proved or a declared domain allows the patch service to write the entry
at a request boundary on the patching thread (authorizesRequestBoundary). An
observed domain does not: seeing one thread reach a function does not rule
out a worker that reaches it under a condition that was never exercised. For
every strength other than proved and declared, the patch service writes the
entry with spin-and-drain (src/agent/spin_drain.h), and spin-and-drain does
not need a claim about the callers.
"""

from __future__ import annotations

import argparse
import json
import pathlib
import re
import struct
import subprocess
import sys

# When this file runs as a script, it registers itself as the module
# analyze_coverage, so a module that imports analyze_coverage gets this module,
# not a second copy.
if __name__ == "__main__":
    sys.modules.setdefault("analyze_coverage", sys.modules[__name__])

import elf_file  # noqa: E402

# The errors raised when a file is missing or is not a readable ELF file.
UNREADABLE = (OSError, elf_file.ElfError, struct.error, ValueError, IndexError)


def run(command: list[str]) -> str:
    result = subprocess.run(command, capture_output=True, text=True, check=False)
    return result.stdout if result.returncode == 0 else ""


def build_id(binary: pathlib.Path) -> str | None:
    for line in run(["readelf", "-n", str(binary)]).splitlines():
        if "Build ID:" in line:
            return line.split("Build ID:")[1].strip()
    return None


def function_kind(symbol: elf_file.Symbol, sections: list[elf_file.Section]) -> str | None:
    """Return "global" or "local" for a defined symbol that nm lists as a
    function, and None for any other symbol. nm lists an indirect function as
    i, a weak symbol other than an object as W, and any other symbol in a
    section of instructions as T, or as t when the symbol is local; "local" is
    nm's t."""
    if symbol.kind in ("FILE", "SECTION"):
        return None
    if symbol.kind == "IFUNC":
        return "global"
    if symbol.binding == "WEAK":
        return None if symbol.kind == "OBJECT" else "global"
    if symbol.binding == "UNIQUE" or symbol.section >= len(sections):
        return None
    if not sections[symbol.section].flags & elf_file.SHF_EXECINSTR:
        return None
    return "local" if symbol.binding == "LOCAL" else "global"


def symbols(binary: pathlib.Path) -> list[tuple[int, str | None, str]]:
    """Return the address, the function kind (function_kind) and the name of
    every symbol of .symtab that is defined in a section of the file, as
    nm --defined-only lists them: FILE and section symbols are left out. An
    unreadable file has an empty list."""
    try:
        data = elf_file.read(binary)
        sections = elf_file.sections(data)
        table = elf_file.table_symbols(data, ".symtab")
    except UNREADABLE:
        return []
    return [(symbol.value, function_kind(symbol, sections), symbol.name) for symbol in table
            if symbol.section != elf_file.SHN_UNDEF and symbol.section < len(sections)
            and symbol.kind not in ("FILE", "SECTION") and symbol.name]


def dynamic_functions(binary: pathlib.Path) -> set[str]:
    """Return the names of the global functions in the dynamic symbol table
    (nm -D --defined-only lists them as T, W or i)."""
    try:
        data = elf_file.read(binary)
        sections = elf_file.sections(data)
        table = elf_file.table_symbols(data, ".dynsym")
    except UNREADABLE:
        return set()
    return {symbol.name for symbol in table if symbol.section != elf_file.SHN_UNDEF and symbol.name
            and function_kind(symbol, sections) == "global"}


def aliases_at(binary: pathlib.Path, name: str) -> list[str]:
    """Return every other name at this function's address.

    Two names at one address mean that the compiler folded two functions
    together, and patching the entry reaches the callers of both. That is a
    fact about coverage, not a failure, but the caller has to be told.
    """
    table = symbols(binary)
    address = next((a for a, _, n in table if n == name), None)
    if address is None:
        return []
    return sorted(n for a, _, n in table if a == address and n != name)


def patchable_addresses(binary: pathlib.Path) -> list[int]:
    """Return the addresses of the entry areas reserved in this binary
    (__patchable_function_entries).

    Their number only shows that the build prepared some functions. Whether
    this target was prepared is shown by its address in the list, so the
    report is about the function and not about a binary that happens to
    contain it.
    """
    try:
        data = elf_file.read(binary)
        contents = b"".join(elf_file.section_contents(data, section) for section in elf_file.sections(data)
                            if section.name == "__patchable_function_entries")
    except UNREADABLE:
        return []
    return [int.from_bytes(contents[index:index + 8], "little") for index in range(0, len(contents) - 7, 8)]


# A record of one copy of a function made by GCC, with the source position of
# the copied function's definition.
CLONE = re.compile(
    r"^Callgraph clone;(?P<from>[^;]+);[^;]*;(?P<file>[^;]*);(?P<line>\d+);(?P<col>\d+);"
    r"(?P<to>[^;]+);.*;(?P<what>[a-z ]+)$"
)

# A record of a function whose out-of-line body was dropped by the compiler,
# because every call to it was inlined or removed.
REMOVAL = re.compile(
    r"^Callgraph removal;(?P<name>[^;]+);[^;]*;(?P<file>[^;]*);(?P<line>\d+);(?P<col>\d+)$"
)


def inline_graph(binary: pathlib.Path,
                 objects: list[dict[str, object]],
                 dumps: dict[str, pathlib.Path | None],
                 defined_in: dict[str, list[str]]) -> dict[str, object]:
    """Return every copy of every function made by the compiler, for the whole
    binary.

    The coverage reports list copies only for the functions accepted as
    targets by a host. Patching an inlined function means rebuilding every
    function that holds a copy of it, and in turn every function that holds a
    copy of those, so the tooling needs the copies of every function,
    including the local functions and the functions whose out-of-line body was
    dropped. The next build rewrites the dumps, so the graph is kept for each
    build id beside the manifest.

    functions[name] holds the source position of the function's definition
    (at); each copy as [into, kind, object index], where kind is "inlining to"
    for an inlined copy and the clone suffix (part, constprop, isra)
    otherwise; the objects whose compilation dropped its out-of-line body
    (removed); and the objects that define it out of line (definedIn).
    Objects are given as indexes into the objects list.
    """
    listed = []
    functions: dict[str, dict[str, object]] = {}

    def record(name: str, file: str, line: str, col: str) -> dict[str, object]:
        entry = functions.setdefault(name, {"at": None, "copies": [], "removed": []})
        if entry["at"] is None and file and file != "(null)":
            entry["at"] = [file, int(line), int(col)]
        return entry

    for index, entry in enumerate(objects):
        output = str(entry["output"])
        dump = dumps.get(output)
        listed.append({"output": output, "source": entry.get("file"),
                       "dump": dump.name if dump is not None else None})
        if dump is None:
            continue
        for line in dump.read_text(errors="replace").splitlines():
            text = line.strip()
            match = CLONE.match(text)
            if match is not None:
                record(match.group("from"), match.group("file"), match.group("line"),
                       match.group("col"))["copies"].append(
                    [match.group("to"), match.group("what").strip(), index])
                continue
            match = REMOVAL.match(text)
            if match is not None:
                removed = record(match.group("name"), match.group("file"),
                                 match.group("line"), match.group("col"))["removed"]
                if index not in removed:
                    removed.append(index)
    position = {str(entry["output"]): index for index, entry in enumerate(objects)}
    for name, outputs in defined_in.items():
        entry = functions.setdefault(name, {"at": None, "copies": [], "removed": []})
        entry["definedIn"] = sorted({position[output] for output in outputs
                                     if output in position})
    return {"buildId": build_id(binary), "binary": str(binary), "objects": listed,
            "functions": functions}


def owning_object(compile_db: pathlib.Path,
                  binary: pathlib.Path,
                  source_hint: str) -> str | None:
    """Return the object file compiled from the target's source for this
    binary.

    More than one CMake target can compile the same source file, as an
    application and its self-test do when both build the file that defines
    the function, and each produces its own object and its own dump. Matching
    on the source name alone would pick the first entry, so the answer could
    describe a translation unit that is not in the binary being analyzed.
    """
    try:
        entries = json.loads(compile_db.read_text())
    except (OSError, ValueError):
        return None
    # CMake puts each target's objects under CMakeFiles/<target>.dir.
    marker = f"CMakeFiles/{binary.name}.dir/"
    for entry in entries:
        output = entry.get("output", "")
        if source_hint in entry.get("file", "") and marker in output:
            return output
    return None


def clone_dump_for(build_dir: pathlib.Path, object_path: str) -> pathlib.Path | None:
    """Return the clone dump written by GCC beside that object.

    The dump's file name is the object's output path with the object suffix
    replaced, so the dump is found by its location and not by searching for
    any file that looks like a dump.
    """
    obj = build_dir / object_path
    stem = obj.with_suffix("")
    matches = sorted(stem.parent.glob(stem.name + "*.ipa-clones"))
    return matches[0] if matches else None


def clone_records_in(dump: pathlib.Path, name: str) -> list[dict[str, str]]:
    """Return the records in this one dump of the copies that the compiler
    made of this function.

    An inlined copy or a clone does not run through the function's entry, so
    replacing the entry does not reach it.
    """
    records = []
    for line in dump.read_text(errors="replace").splitlines():
        match = CLONE.match(line.strip())
        if match is None or match.group("from") != name:
            continue
        records.append({
            "into": match.group("to"),
            "kind": match.group("what").strip(),
            "recordedIn": dump.name,
        })
    return records


def preparation(compile_db: pathlib.Path,
                source_hint: str,
                owning: str | None) -> dict[str, object]:
    """Return how the build kept callers from depending on the function's
    body, read from the compile command of this binary's object.

    Two CMake targets that compile the same source can compile it differently,
    and taking the first matching entry would answer for one of them at
    random.
    """
    flags: list[str] = []
    try:
        entries = json.loads(compile_db.read_text())
    except (OSError, ValueError):
        return {"provider": "unknown", "flags": []}
    for entry in entries:
        if source_hint not in entry.get("file", ""):
            continue
        if owning is not None and entry.get("output") != owning:
            continue
        command = entry.get("command") or " ".join(entry.get("arguments", []))
        flags = [f for f in command.split() if f.startswith("-f") or f.startswith("-g")]
        break

    opaque = "-fno-lto" in flags
    unfolded = "-fno-ipa-icf" in flags
    prepared = any(f.startswith("-fpatchable-function-entry") for f in flags)
    if opaque and unfolded and prepared:
        provider = "opaque non-LTO TU"
    elif prepared:
        provider = "prepared entry only"
    else:
        provider = "none"
    return {
        "provider": provider,
        "flags": sorted(flags),
        "opaqueToCallers": opaque,
        "foldingDisabled": unfolded,
        "entryReserved": prepared,
    }


def address_of(binary: pathlib.Path, name: str) -> int | None:
    return next((a for a, _, n in symbols(binary) if n == name), None)


def analyze(binary: pathlib.Path,
            build_dir: pathlib.Path,
            compile_db: pathlib.Path,
            target: str,
            source_hint: str,
            caller_domain: str | None,
            domain_strength: str,
            domain_caveat: str | None,
            accept_aliases: bool) -> dict[str, object]:
    # A target that is not in the binary is refused. Without this check, its
    # absence would look like the absence of aliases and clones, and a function
    # that was never compiled would be allowed.
    target_address = address_of(binary, target)
    if target_address is None:
        return {
            "target": target,
            "buildId": build_id(binary),
            "binary": str(binary),
            "coverage": "unknown",
            "decision": "refuse",
            "patched": [],
            "skipped": [],
            "unknown": ["target symbol"],
            "evidence": [{"modality": "target symbol", "answered": False,
                          "finding": "no symbol of this name is defined in this binary"}],
            "aliases": [],
            "clones": [],
        }

    # The dump and the flags come from the object built for this binary, so the
    # dump or the flags of another CMake target do not answer for this one.
    owning = owning_object(compile_db, binary, source_hint)
    prepared = preparation(compile_db, source_hint, owning)
    found_aliases = aliases_at(binary, target)
    dump = clone_dump_for(build_dir, owning) if owning else None
    clones = clone_records_in(dump, target) if dump else []

    # Only this target's own reserved area counts, not an area of some other
    # function. The compiler records the function's own address, or four bytes
    # past it where a CET landing pad comes first. The runtime accepts exactly
    # these two addresses, so a wider window here would approve a site refused
    # by the runtime.
    recorded = [a for a in patchable_addresses(binary)
                if a in (target_address, target_address + 4)]

    evidence: list[dict[str, object]] = [
        {"modality": "final ELF symbols", "answered": True,
         "finding": f"{len(found_aliases)} other name(s) at this address"},
        {"modality": "prepared entry for this target", "answered": bool(recorded),
         "finding": f"reserved at +{recorded[0] - target_address}" if recorded
                    else "this target has no reserved area, so its entry cannot be "
                         "rewritten without relocating real instructions"},
        {"modality": "IPA clone dumps for the owning object",
         "answered": dump is not None,
         "finding": f"{len(clones)} record(s) naming this function in {dump.name}"
                    if dump is not None
                    else ("the object this binary compiled the target from has no clone "
                          "dump, so inlining and specialization were never recorded for "
                          "it; build with PATCH_READY" if owning
                          else "no object in this binary's build compiled the target's "
                               "source, so there is nothing to have recorded")},
        {"modality": "preparation", "answered": prepared["provider"] != "none",
         "finding": prepared["provider"]},
    ]

    # Callers in other translation units saw only the declaration, so they
    # could not inline the body, and DWARF does not contain an inline instance
    # of it. This is why the running binary does not need debug information.
    dwarf_required = not prepared.get("opaqueToCallers", False)
    evidence.append({
        "modality": "split DWARF inline instances",
        "answered": not dwarf_required,
        "finding": "not required: the body was opaque to callers in other units"
                   if not dwarf_required
                   else "required: callers could see this body and may hold copies",
    })

    # The caller domain comes from a declaration and is not derived from the
    # build. A build system can see every call site and still not know which
    # threads reach them, so the domain is recorded as a claim with its caveat.
    # It is kept out of the coverage verdict on purpose: the domain answers
    # whether the target's entry can be written safely at a given moment, and
    # coverage answers whether replacing the target reaches every call.
    # Only a declared claim, whose author takes responsibility for it, or a
    # claim proved for every caller allows the write at a request boundary.
    # Seeing one thread reach a function is weaker evidence.
    strength = domain_strength if caller_domain else "unknown"
    domain = {
        "strength": strength,
        "claim": caller_domain,
        "authorizesRequestBoundary": strength in ("proved", "declared"),
        "caveat": domain_caveat,
    }

    unknown = [e["modality"] for e in evidence if not e["answered"]]
    skipped = [{"what": c["into"], "why": c["kind"]} for c in clones]

    # Two names at one address mean that the compiler folded two functions
    # together, and rewriting the entry changes both of them. Allowing the write
    # while only reporting this would change a function not requested by the
    # caller, so each alias is listed as skipped and the target is refused,
    # unless the request accepts every name at that address (--accept-aliases).
    if found_aliases and not accept_aliases:
        skipped.extend({"what": alias, "why": "shares this address, so replacing "
                                              "this target replaces it too"}
                       for alias in found_aliases)

    if unknown:
        coverage = "unknown"
    elif skipped:
        coverage = "incomplete"
    else:
        coverage = "complete"

    return {
        "target": target,
        "buildId": build_id(binary),
        "binary": str(binary),
        "coverage": coverage,
        "decision": "allow" if coverage == "complete" else "refuse",
        "patched": [target] if coverage == "complete" else [],
        "skipped": skipped,
        "unknown": unknown,
        "evidence": evidence,
        "compileOutput": owning,
        "cloneDump": str(dump) if dump is not None else None,
        "callerExecutionDomain": domain,
        "aliases": found_aliases,
        "clones": clones,
        "preparation": prepared,
    }


def objects_and_dumps(binary: pathlib.Path,
                      build_dir: pathlib.Path,
                      compile_db: pathlib.Path
                      ) -> tuple[list[dict[str, object]], dict[str, pathlib.Path | None]]:
    """Return the compile database entries of this binary's objects, in the
    database's order, and the clone dump written by GCC beside each object."""
    marker = f"CMakeFiles/{binary.name}.dir/"
    try:
        database = json.loads(compile_db.read_text())
    except (OSError, ValueError):
        database = []
    objects = [entry for entry in database if marker in entry.get("output", "")]
    return objects, {str(entry["output"]): clone_dump_for(build_dir, str(entry["output"]))
                     for entry in objects}


def defined_functions(objects: list[dict[str, object]],
                      build_dir: pathlib.Path) -> dict[str, list[str]]:
    """Return, for each function name, the objects that define a function of
    that name, local functions included."""
    defined_in: dict[str, list[str]] = {}
    for entry in objects:
        output = str(entry["output"])
        path = pathlib.Path(str(entry.get("directory", build_dir))) / output
        try:
            data = elf_file.read(path)
            sections = elf_file.sections(data)
            table = elf_file.table_symbols(data, ".symtab")
        except UNREADABLE:
            continue
        for symbol in table:
            # nm's T, t, W and w: a function, an indirect function excepted.
            if (symbol.section != elf_file.SHN_UNDEF and symbol.name and symbol.kind != "IFUNC"
                    and function_kind(symbol, sections) is not None):
                defined_in.setdefault(symbol.name, []).append(output)
    return defined_in


def local_key(name: str, offset: int) -> str:
    """Return the key of a local function's report: its name and its value in
    the file, in the form used by the runtime for a function found in .symtab
    (PatchService::coverageFor, with hexText's form of the offset)."""
    return f"{name}@0x{offset:x}"


def graph_path(output_dir: pathlib.Path, build: str) -> pathlib.Path:
    """Return the path of the inline graph of one build, beside its
    manifest."""
    return output_dir / f"{build}.inline-graph.json"


def analyze_all(binary: pathlib.Path,
                build_dir: pathlib.Path,
                compile_db: pathlib.Path,
                domains: dict[str, tuple[str, str, str | None]],
                accept_aliases: bool) -> dict[str, object]:
    """Return one report for every function accepted as a target by a running
    host.

    Every function in the dynamic symbol table is a target, and so is every
    function with a prepared area; each of these is reported under its name.
    The runtime also accepts a function with local binding from the binary's
    .symtab (src/agent/elf_object.h). A local name can belong to several
    functions in different translation units, so each local function is
    reported under "<name>@0x<offset>", with its value in the file. The
    runtime's decision looks up this key first for a function found in .symtab
    (PatchService::coverageFor). The objects that define a local function and
    its clone records are found by name, so for a local name defined in
    several translation units they cover all of those functions together.
    This can only make the answer more cautious. Each report answers the
    coverage question for that function alone: whether the compiler left
    copies of it, inlined into a caller or specialized into a clone, that are
    not reached by a redirect of its entry. The answer comes from every
    object's clone dump, because a function defined in a header can be
    inlined in any translation unit that includes it.

    This function does not decide whether the entry can be redirected. A
    prepared area is recorded as a fact; without one, the runtime relocates
    the prologue and checks the relocation against the live bytes.
    """
    objects, dumps = objects_and_dumps(binary, build_dir, compile_db)

    table = symbols(binary)
    function_symbols = [(address, kind, name) for address, kind, name in table if kind is not None]
    # A global name refers to one function; a local name may refer to
    # several, one per translation unit, so only the global names are kept in
    # this map.
    functions = {name: address for address, kind, name in function_symbols if kind != "local"}
    by_address: dict[int, list[str]] = {}
    for address, _, name in function_symbols:
        by_address.setdefault(address, []).append(name)
    dynamic = dynamic_functions(binary)
    prepared_addresses = set(patchable_addresses(binary))

    defined_in = defined_functions(objects, build_dir)
    flags_of: dict[str, list[str]] = {}
    for entry in objects:
        command = entry.get("command") or " ".join(entry.get("arguments", []))
        flags_of[str(entry["output"])] = [f for f in command.split()
                                          if f.startswith(("-f", "-g"))]

    copies: dict[str, list[dict[str, str]]] = {}
    for dump in dumps.values():
        if dump is None:
            continue
        for line in dump.read_text(errors="replace").splitlines():
            match = CLONE.match(line.strip())
            if match is not None:
                copies.setdefault(match.group("from"), []).append({
                    "into": match.group("to"),
                    "kind": match.group("what").strip(),
                    "recordedIn": dump.name,
                })

    named = sorted(name for name in functions
                   if name in dynamic
                   or functions[name] in prepared_addresses
                   or functions[name] + 4 in prepared_addresses)
    entries: list[tuple[str, str, int, bool]] = [
        (name, name, functions[name], False) for name in named]
    # Every local function is reported under its name and value, a prepared
    # one too, because a prepared area does not make a local name refer to only
    # one function.
    entries.extend(sorted(
        (local_key(name, address), name, address, True)
        for address, kind, name in function_symbols
        if kind == "local" and ".cold" not in name))
    targets: dict[str, object] = {}
    for key, name, address, local in entries:
        owners = defined_in.get(name, [])
        aliases = sorted(other for other in by_address.get(address, []) if other != name)
        undumped = [owner for owner in owners if dumps.get(owner) is None]
        lto = any(flag.startswith("-flto") for owner in owners for flag in flags_of[owner])
        evidence: list[dict[str, object]] = [
            {"modality": "final ELF symbols", "answered": True,
             "finding": f"{len(aliases)} other name(s) at this address"},
            {"modality": "owning object", "answered": bool(owners),
             "finding": ", ".join(owners) if owners
                        else "no object of this binary's build defines it"},
            {"modality": "IPA clone dumps for the owning object",
             "answered": bool(owners) and not undumped,
             "finding": "every object defining it has a clone dump" if owners and not undumped
                        else f"no clone dump for {', '.join(undumped) or 'any object'}; "
                             "build with PATCH_READY"},
            {"modality": "split DWARF inline instances", "answered": not lto,
             "finding": "not required: compiled without LTO, so only its own translation "
                        "units could inline it, and their dumps record that"
                        if not lto else "required: LTO can inline it anywhere"},
        ]
        unknown = [e["modality"] for e in evidence if not e["answered"]]
        found = copies.get(name, [])
        skipped = [{"what": c["into"], "why": c["kind"]} for c in found]
        if aliases and not accept_aliases:
            skipped.extend({"what": alias, "why": "shares this address, so replacing this "
                                                  "target replaces it too"}
                           for alias in aliases)
        coverage = "unknown" if unknown else "incomplete" if skipped else "complete"
        claim, strength, caveat = domains.get(key, (None, "unknown", None))
        targets[key] = {
            "target": key,
            "name": name,
            "offset": f"0x{address:x}",
            "local": local,
            "coverage": coverage,
            "decision": "allow" if coverage == "complete" else "refuse",
            "skipped": skipped,
            "unknown": unknown,
            "evidence": evidence,
            "aliases": aliases,
            "clones": found,
            "entryReserved": address in prepared_addresses or address + 4 in prepared_addresses,
            "callerExecutionDomain": {
                "strength": strength,
                "claim": claim,
                "authorizesRequestBoundary": strength in ("proved", "declared"),
                "caveat": caveat,
            },
        }
    return {"buildId": build_id(binary), "binary": str(binary), "targets": targets}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, type=pathlib.Path)
    parser.add_argument("--build-dir", required=True, type=pathlib.Path)
    parser.add_argument("--compile-db", type=pathlib.Path)
    parser.add_argument("--all", action="store_true",
                        help="report on every function the binary can name as a target, "
                             "written to OUTPUT_DIR/<build id>.json")
    parser.add_argument("--output-dir", type=pathlib.Path,
                        help="with --all: the directory of manifests, one per build id")
    parser.add_argument("--declare-domain", nargs=4, action="append", default=[],
                        metavar=("SYMBOL", "STRENGTH", "CLAIM", "CAVEAT"),
                        help="with --all: which threads call SYMBOL, how well that is known "
                             "(proved, declared, observed, unknown), and what would make it "
                             "untrue")
    parser.add_argument("--keep", type=int, default=20,
                        help="with --all: how many manifests of earlier builds to keep")
    parser.add_argument("--target", help="the function to analyze, as the application names it")
    parser.add_argument("--source-hint", help="the file name of the source that defines it")
    parser.add_argument("--caller-domain",
                        help="which threads the callers of this target run on, if the "
                             "embedding knows. Recorded as a claim, never derived")
    parser.add_argument("--caller-domain-strength",
                        choices=("proved", "declared", "observed", "unknown"),
                        default="unknown",
                        help="how well that is known. Only proved and declared let the "
                             "patch service write the entry at a request boundary on the "
                             "patching thread; for the other strengths it writes the entry "
                             "with spin-and-drain")
    parser.add_argument("--caller-domain-caveat",
                        help="what would make the declaration untrue")
    parser.add_argument("--accept-aliases", action="store_true",
                        help="allow a target that shares its address with other names, "
                             "accepting that replacing it replaces all of them")
    parser.add_argument("--output", type=pathlib.Path)
    args = parser.parse_args()

    compile_db = args.compile_db or (args.build_dir / "compile_commands.json")
    if args.all:
        if args.output_dir is None:
            parser.error("--all needs --output-dir")
        domains = {symbol: (claim, strength, caveat)
                   for symbol, strength, claim, caveat in args.declare_domain}
        report = analyze_all(args.binary, args.build_dir, compile_db, domains,
                             args.accept_aliases)
        if report["buildId"] is None:
            print("the binary carries no build id, so a manifest could not be tied to it",
                  file=sys.stderr)
            return 1
        args.output_dir.mkdir(parents=True, exist_ok=True)
        (args.output_dir / f"{report['buildId']}.json").write_text(
            json.dumps(report, indent=1) + "\n")
        objects, dumps = objects_and_dumps(args.binary, args.build_dir, compile_db)
        graph_path(args.output_dir, str(report["buildId"])).write_text(
            json.dumps(inline_graph(args.binary, objects, dumps,
                                    defined_functions(objects, args.build_dir)),
                       separators=(",", ":"))
            + "\n")
        # A running host reads the manifest of its own build, so a rebuild
        # leaves the older manifests in place. Only the manifests older than
        # the newest --keep are deleted, each with its inline graph.
        manifests = sorted((p for p in args.output_dir.glob("*.json")
                            if not p.name.endswith(".inline-graph.json")),
                           key=lambda p: p.stat().st_mtime)
        for old in manifests[:-args.keep] if args.keep > 0 else []:
            old.unlink()
            graph_path(args.output_dir, old.stem).unlink(missing_ok=True)
        if args.output:
            args.output.write_text(report["buildId"] + "\n")
        return 0

    if args.target is None or args.source_hint is None:
        parser.error("name a --target and its --source-hint, or ask for --all")
    report = analyze(args.binary, args.build_dir, compile_db, args.target,
                     args.source_hint, args.caller_domain,
                     args.caller_domain_strength, args.caller_domain_caveat,
                     args.accept_aliases)
    if report["buildId"] is None:
        print("the binary carries no build id, so a manifest could not be tied to it",
              file=sys.stderr)
        return 1

    text = json.dumps(report, indent=2)
    if args.output:
        args.output.write_text(text + "\n")
    else:
        print(text)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
