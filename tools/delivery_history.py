"""Replay the retained build of a delivery without loading its code.

The replay checks whether a historical image can be rebuilt from its recorded
source revision and build context: the rebuilt assembly, objects and linked
image are compared with the retained ones. The replay does not supply a
missing compiledIdentity, and it does not let the planner reuse the image as
today's code.
"""
from __future__ import annotations

import dataclasses
import hashlib
import io
import json
import re
import struct
import subprocess
import tarfile
from pathlib import Path
from typing import Any, Iterable

import elf_file
import module_interface
from compile_snippet import (CompileEntry, compiler_location, compiler_of_tree, configure_tree,
                             derive_shared_object_command, derive_unit_command, load_database, preset_tree,
                             qt_location, qt_of_tree)
from inline_patch import REBUILD_OPTIONS, run_command


@dataclasses.dataclass
class History:
    path: str
    sha256: str = ""
    revision: str = ""
    sources: list[str] = dataclasses.field(default_factory=list)
    headers: list[str] = dataclasses.field(default_factory=list)
    units: dict[str, dict[str, Any]] = dataclasses.field(default_factory=dict)
    sections: list[dict[str, Any]] = dataclasses.field(default_factory=list)
    members: dict[str, dict[str, Any]] = dataclasses.field(default_factory=dict)
    ownedObjects: dict[str, dict[str, Any]] = dataclasses.field(default_factory=dict)
    dependencies: list[dict[str, Any]] = dataclasses.field(default_factory=list)
    missing: list[str] = dataclasses.field(default_factory=list)
    differences: list[str] = dataclasses.field(default_factory=list)
    allocatedSectionsMatch: bool = False
    identical: bool = False
    mapped: bool = False
    recordedDependencies: list[str] | None = None
    adapterObjects: dict[str, list[dict[str, Any]]] = dataclasses.field(default_factory=dict)
    proposed: dict[str, Any] = dataclasses.field(default_factory=dict)
    proposedHeaders: dict[str, str] = dataclasses.field(default_factory=dict)

    @property
    def verified(self) -> bool:
        return self.allocatedSectionsMatch and not (self.missing or self.differences)

    def to_json(self) -> dict[str, Any]:
        return {**dataclasses.asdict(self), "verified": self.verified,
                "selectionEvidence": "replays the retained member assembly, not the historical selection step",
                "dependencyEvidence": "linked branches, RIP operands and relative dynamic relocations; "
                                      "computed or dynamically looked-up addresses are not proved"}


_IDENTITY = re.compile(r"^#define QTRA_DELIVERY_IDENTITY (.+)$", re.M)
_BASE = re.compile(r"^#define QTRA_INLINE_MODULE_BASE (0x[0-9a-fA-F]+)ULL$", re.M)
_MACRO = re.compile(r"^#define ([A-Z_]+)\(X\) \\\n((?:[ \t]+X\([^\n]*\) \\\n)*)", re.M)
_MEMBER = re.compile(r'^\s*X\("([^"\\]+)", (0x[0-9a-fA-F]+)ULL, (true|false), (\w+)\)')
_OWN = re.compile(r'^\s*X\("([^"\\]+)", (\w+), (\d+)(?:, (true|false))?\)')


def table_identity(text: str) -> dict:
    match = _IDENTITY.search(text)
    if match is None:
        raise ValueError("delivery_table.h lacks QTRA_DELIVERY_IDENTITY")
    return json.loads(json.loads(match[1]))


def _blobs(repository: Path, revision: str) -> dict[str, str]:
    output = subprocess.check_output(["git", "-C", str(repository), "ls-tree", "-rz", revision])
    return {path.decode(): fields.split()[2].decode() for item in output.split(b"\0") if item
            for fields, path in [item.split(b"\t", 1)] if fields.split()[1] == b"blob"}


def _archive(repository: Path, revision: str, dest: Path) -> None:
    package = subprocess.check_output(["git", "-C", str(repository), "archive", revision])
    dest.mkdir()
    with tarfile.open(fileobj=io.BytesIO(package), mode="r:") as archive:
        archive.extractall(dest, filter="data")


def _under(path: Path, root: Path) -> Path | None:
    return path.relative_to(root) if path.is_relative_to(root) else None


def _file_for(name: str, source: Path, build: Path, old_source: Path, old_build: Path) -> Path:
    if name.startswith("source:"):
        return source / name.removeprefix("source:")
    if name.startswith("build:"):
        return build / name.removeprefix("build:")
    path = Path(name)
    for old, new in ((old_build, build), (old_source, source)):
        if (sub := _under(path, old)) is not None:
            return new / sub
    return path


def unit_file(folder: Path, unit: str, suffix: str) -> Path:
    """Keep the full source path, including its extension, in each unit's output name."""
    source = Path(unit)
    if source.is_absolute() or ".." in source.parts or not source.name:
        raise ValueError(f"expected a source path relative to the repository: {unit!r}")
    # The source path is a directory here. A shortened filename retained by
    # another unit (for example x.cpp.tree.o from x.cpp.cc) then cannot be
    # mistaken for this unit's output (x.cpp/x.tree.o).
    return folder / source / source.with_suffix(suffix).name


def retained_file(folder: Path, unit: str, suffix: str, units: Iterable[str]) -> Path:
    """Find a retained file. A shorter historical name is evidence only when
    it identifies one of the recorded units."""
    exact = unit_file(folder, unit, suffix)
    if exact.is_file():
        return exact
    def previous(u: str) -> tuple[Path, ...]:
        names = (Path(u).with_suffix(suffix), Path(Path(u).stem + suffix))
        # Whole-unit assembly used the full source filename, including its
        # extension. Selected assembly and layout evidence used shorter names.
        return (Path(u + suffix), *names) if suffix == ".s" else names

    others = {name for u in units if u != unit for name in previous(u)}
    for name in previous(unit):
        if name not in others and (folder / name).is_file():
            return folder / name
    return exact


def retained_assembly(module: Path, unit: str, units: Iterable[str]) -> tuple[Path, Path]:
    root = module.parent / "tree"
    units = tuple(units)
    return retained_file(root, unit, ".s", units), retained_file(root, unit, ".members.s", units)


def _entry(entries: list[CompileEntry], source: Path, output: str | None) -> CompileEntry:
    candidates = [entry for entry in entries if entry.file.resolve() == source.resolve()]
    if output:
        matched = [entry for entry in candidates if entry.output == output]
        if matched:
            candidates = matched
    if len(candidates) != 1:
        raise ValueError(f"{source}: expected one historical compilation, found {len(candidates)}")
    return candidates[0]


def _inventory(history: History, text: str, data: bytes, live: dict[str, dict[str, Any]],
               changed_objects: tuple[str, ...]) -> None:
    sections = elf_file.sections(data)
    symbols = {sym.name: sym for sym in elf_file.symbols(data) if sym.table == ".symtab"}
    macros = dict(_MACRO.findall(text))
    for macro, expression in (("QTRA_INLINE_MEMBERS", _MEMBER), ("QTRA_DELIVERY_OWN", _OWN)):
        if macro not in macros:
            history.missing.append(f"{macro} in delivery_table.h")
            continue
        for row in macros[macro].splitlines():
            if (match := expression.match(row)) is None:
                history.differences.append(f"unrecognized {macro} row: {row.strip()}")
                continue
            if macro == "QTRA_INLINE_MEMBERS":
                name, target, entry, alias = match.groups()
                symbol = symbols.get(alias)
                if symbol is None or not sections[symbol.section].flags & 4:
                    history.differences.append(f"{name}: {alias} does not refer to executable code")
                    continue
                actual = live.get(name)
                if live and (actual is None or actual["replacement"] != symbol.value
                             or actual.get("host") != int(target, 16)):
                    history.differences.append(f"{name}: bound addresses do not match the linked member table")
                    continue
                history.members[name] = {"host": target, "replacement": hex(symbol.value),
                                         "role": actual["role"] if actual else
                                         ("entry" if entry == "true" else "rebuilt")}
            else:
                name, alias, size, blocks = match.groups()
                symbol = symbols.get(alias)
                if symbol is None:
                    history.differences.append(f"{name}: linked object alias {alias} is absent")
                    continue
                section = sections[symbol.section]
                if (not section.flags & elf_file.SHF_ALLOC
                        or not section.address <= symbol.value <= symbol.value + int(size) <= section.address + section.size
                        or (symbol.size and symbol.size != int(size))):
                    history.differences.append(f"{name}: linked object does not fit its recorded section or size")
                    continue
                history.ownedObjects[name] = {"address": hex(symbol.value), "size": int(size),
                                              "section": section.name, "changed": name in changed_objects,
                                              "blocksRelease": blocks != "false"}
    if incomplete := (set(live) - history.members.keys()):
        history.differences.append("bound members missing from table: " + ", ".join(sorted(incomplete)))
    if incomplete := (set(changed_objects) - history.ownedObjects.keys()):
        history.differences.append("changed objects missing from table: " + ", ".join(sorted(incomplete)))


def _allocated_differences(sections: list[dict[str, Any]]) -> list[str]:
    return [s["section"] for s in sections if s["allocated"] and s["differences"]
            and not (s["section"] == module_interface.BUILD_ID_NOTE and s["differences"] == ["bytes"])]


def verify(path: Path, identity: dict, live: dict[str, dict[str, Any]], changed_objects: tuple[str, ...],
           repository: Path, current_build: Path, scratch: Path, outputs: dict[str, str],
           mapped: bool = False, image_file: Path | None = None) -> History:
    """Recreate the recorded source tree and try the recorded build context.

    Every command writes into `scratch`; the retained work directory and the
    host are only read. A build context that was not recorded is only a
    candidate. It is verified by the retained headers, assembly, objects and
    link, each compared on its own, and its preset name is not evidence.
    """
    history = History(str(path), mapped=mapped)
    try:
        _verify(history, path, image_file or path, identity, live, changed_objects, repository, current_build, scratch, outputs)
    except (OSError, ValueError, RuntimeError, KeyError, struct.error, subprocess.SubprocessError) as exc:
        history.missing.append(f"replay could not finish: {exc}")
    return history


def _verify(history: History, path: Path, image_file: Path, identity: dict, live: dict[str, dict[str, Any]],
            changed_objects: tuple[str, ...], repository: Path, current_build: Path,
            scratch: Path, outputs: dict[str, str]) -> None:
    original = elf_file.read(image_file)
    history.sha256 = hashlib.sha256(original).hexdigest()
    kept = path.parent
    table = kept / "delivery_table.h"
    if not table.is_file():
        history.missing.append(str(table))
        return
    text = table.read_text()
    if table_identity(text) != identity:
        history.differences.append("delivery table identity differs from the bound module's identity")
        return
    literal = json.loads(_IDENTITY.search(text)[1]).encode() + b"\0"
    if not any(literal in elf_file.section_contents(original, s) for s in elf_file.sections(original)
               if s.flags & elf_file.SHF_ALLOC):
        history.differences.append("delivery table identity is not embedded in the linked image")
        return
    _inventory(history, text, original, live, changed_objects)
    record = module_interface.read(image_file)
    if not record:
        history.missing.append("embedded module interface record")
        return
    revision = history.revision = identity.get("tree", "")
    if (not re.fullmatch(r"[0-9a-f]{40}(?:[0-9a-f]{24})?", revision)
            or record.get("revision", {}).get("commit") != revision):
        history.differences.append("interface and delivery table do not record the same source revision")
        return
    if record["revision"].get("differsFromCommit"):
        history.missing.append("source revision has recorded local edits; historical checkout alone lacks those bytes")
    rows = identity.get("units", [])
    if not rows or not record.get("buildDir") or not record.get("headers"):
        history.missing.append("recorded units, build directory or header inputs")
        return
    blobs = _blobs(repository, revision)
    wanted = dict(record.get("sourceBlobs", {}))
    for row in rows:
        key = "source:" + row["unit"]
        if not row.get("treeBlob") or wanted.get(key) != row["treeBlob"]:
            history.differences.append(f"{row['unit']}: interface and delivery table disagree on its source blob")
        wanted[key] = row.get("treeBlob")
    missing_sources = False
    for key, blob in sorted(wanted.items()):
        name = key.removeprefix("source:")
        if not blob or blobs.get(name) != blob:
            history.differences.append(f"{name}: recorded source blob is not at {revision}")
            missing_sources = True
        else:
            history.sources.append(name)
    if missing_sources:
        return
    source = scratch / "checkout"
    _archive(repository, revision, source)
    build = preset_tree(source)
    old_build = Path(record["buildDir"])
    suffix = build.relative_to(source).parts
    if old_build.parts[-len(suffix):] != suffix:
        history.missing.append(f"build context for {old_build} (recorded directory does not match the release preset)")
        return
    old_source = Path(record["sourceDir"]) if record.get("sourceDir") else old_build.parents[len(suffix) - 1]
    current_cache = current_build / "CMakeCache.txt"
    configure_tree(build, source, qt_of_tree(current_cache) or qt_location(repository),
                   compiler_of_tree(current_cache) or compiler_location(repository))
    entries = load_database(build / "compile_commands.json")
    for header, reported in sorted(record["headers"].items()):
        present = _file_for(header, source, build, old_source, old_build)
        if not present.is_file():
            history.missing.append(f"header {header}")
        elif module_interface.declarations_digest(present.read_text(errors="replace")) != reported.get("digest"):
            history.differences.append(f"header {header}: declaration digest differs")
        else:
            history.headers.append(header)
        proposed = _file_for(header, repository, current_build, old_source, old_build)
        if not proposed.is_file():
            history.proposedHeaders[header] = "absent"
        elif module_interface.declarations_digest(proposed.read_text(errors="replace")) != reported.get("digest"):
            history.proposedHeaders[header] = "declaration digest differs"

    def replay_entry(unit: str) -> CompileEntry:
        entry = _entry(entries, source / unit, outputs.get(unit))
        # The values of these defines are compiled into the host functions as
        # data, so the replay passes the original paths, taken from the
        # build's retained interface record.
        old_arguments = tuple(
            option.replace(str(build), str(old_build)).replace(str(source), str(old_source))
            if option.startswith(("-DDEMO_BUILD_DIR=", "-DDEMO_SOURCE_DIR=")) else option
            for option in entry.arguments)
        return dataclasses.replace(entry, arguments=old_arguments)

    objects = []
    for row in rows:
        unit = row["unit"]
        entry = replay_entry(unit)
        if (module_interface.layout_flags(entry.arguments, entry.directory, entry.file)
                != (record.get("toolchain") or {}).get("layoutFlags")):
            history.differences.append(f"{unit}: layout options differ from the interface record")
        whole, selected = retained_assembly(path, unit, (r["unit"] for r in rows))
        obj = selected.with_suffix(".o")
        product = history.units.setdefault(unit, {"compiler": entry.arguments[0]})
        for artifact in (whole, selected, obj):
            if not artifact.is_file():
                history.missing.append(str(artifact))
        if whole.is_file():
            replay_s = unit_file(scratch / "units", unit, ".s")
            replay_s.parent.mkdir(parents=True, exist_ok=True)
            run_command(derive_unit_command(entry, "assemble", replay_s, extra=REBUILD_OPTIONS), entry.directory)
            product["assemblyMatches"] = replay_s.read_bytes() == whole.read_bytes()
            if not product["assemblyMatches"]:
                history.differences.append(f"{unit}: whole-unit assembly differs")
        if selected.is_file() and obj.is_file():
            replay_o = unit_file(scratch / "units", unit, ".members.o")
            replay_o.parent.mkdir(parents=True, exist_ok=True)
            run_command([entry.arguments[0], "-c", str(selected), "-o", str(replay_o)], entry.directory)
            product["objectMatches"] = replay_o.read_bytes() == obj.read_bytes()
            if not product["objectMatches"]:
                product["objectSections"] = elf_file.compare_sections(obj.read_bytes(), replay_o.read_bytes())
                history.differences.append(f"{unit}: selected object differs")
            objects.append(replay_o)

    # The shell source, the version script and the adapter compiler come from
    # the historical checkout, not from today's version of the shell.
    context = replay_entry(rows[0]["unit"])
    assembly_inputs_complete = len(objects) == len(rows)
    for adapter in sorted((kept / "adapters").glob("*.o")):
        candidates = [Path(s) for s in record.get("sources", []) if Path(s).stem == adapter.stem]
        if len(candidates) != 1:
            history.missing.append(f"source of adapter object {adapter}")
        else:
            path_from_record = _file_for(str(candidates[0]), source, build, old_source, old_build)
            if not path_from_record.is_file():
                history.missing.append(f"adapter source {path_from_record}")
            else:
                out = scratch / adapter.name
                run_command(derive_unit_command(context, "compile", out, source=path_from_record,
                                               extra=["-fvisibility=hidden"]), context.directory)
                sections = elf_file.compare_sections(adapter.read_bytes(), out.read_bytes())
                history.adapterObjects[adapter.name] = sections
                changed = [s["section"] for s in sections if s["differences"]
                           and (s["allocated"] or s["relocatesAllocated"])]
                if changed:
                    history.differences.append(f"{adapter.name}: adapter compilation differs in {', '.join(changed)}")
                else:
                    history.sources.append(str(path_from_record))
        # The historical link uses the retained adapter object unchanged,
        # including its debug information, even where that information refers
        # to paths that are gone.
        objects.append(adapter)
    if not assembly_inputs_complete:
        return
    module_base = _BASE.search(text)
    if module_base is None:
        history.missing.append("QTRA_INLINE_MODULE_BASE in delivery_table.h")
        return
    replay = scratch / path.name
    flags = ["-include", str(table), "-fvisibility=hidden", f"-Wl,-Ttext-segment={module_base[1]}",
             "-Wl,-z,max-page-size=4096", *(f"-Wl,{obj}" for obj in objects)]
    command = derive_shared_object_command(context, source / "src/agent/inline_patch_module.cpp", replay,
                                           disable_access_control=False, extra=flags,
                                           module_map=source / "include/agent/agent_module.map")
    run_command(command, context.directory)
    built = replay.read_bytes()
    history.identical = original == built
    history.sections = elf_file.compare_sections(original, built)
    history.allocatedSectionsMatch = not _allocated_differences(history.sections)
    for compared in history.sections:
        if compared["section"] in (".symtab", ".strtab") and compared["differences"]:
            history.differences.append(f"{compared['section']}: linked names or their addresses differ")


def references(path: Path) -> set[tuple[int, int, str]]:
    """Return the references made by linked branches, RIP-relative operands
    and relative dynamic relocations, as (site, target address, kind) tuples.
    The set shows that those references exist. It does not find addresses
    that are computed or looked up at run time."""
    disassembly = subprocess.check_output(["objdump", "-dwr", str(path)], text=True)
    references = set()
    for row in disassembly.splitlines():
        at = re.match(r"\s*([0-9a-f]+):\s", row)
        if not at:
            continue
        # The part after # is objdump's resolved address for a RIP operand.
        operand = re.search(r"#\s*([0-9a-f]+)\s+<", row)
        if operand:
            references.add((int(at[1], 16), int(operand[1], 16), "RIP operand"))
        elif branch := re.search(r"\b(?:callq?|j[a-z]+)\s+([0-9a-f]+)\s+<", row):
            references.add((int(at[1], 16), int(branch[1], 16), "branch"))
    for relocation in elf_file.loader_relocations(elf_file.read(path)):
        target = relocation.pointer_target
        if target is not None and target[0] is None:
            references.add((relocation.offset, target[1], "dynamic relative relocation"))
    return references


def allocated_ranges(path: Path) -> list[tuple[int, int]]:
    return [(s.address, s.address + s.size) for s in elf_file.sections(elf_file.read(path))
            if s.flags & elf_file.SHF_ALLOC and s.size]
