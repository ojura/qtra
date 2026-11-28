#!/usr/bin/env python3
"""Compute the set of functions that are patched together to change an
inlined function.

Redirecting a function's entry changes the calls that reach the entry. Where
the compiler inlined the function, the caller holds its own copy of the body
and does not call the entry. A change to the function therefore has to be
compiled into every function that holds a copy, and these functions are bound
together with the function as one set. The module computes the set from two
sources:

  - the inline graph written by the coverage analyzer for each build id
    (analyze_coverage.inline_graph). For each function, it records the
    functions that hold a copy of it and the object of each copy, and it
    records the out-of-line bodies dropped by the compiler;
  - the running executable: its symbols, the functions in its dynamic symbol
    table, the direct calls between functions and every place where a
    function's address is taken.

A member of the set takes one of two roles.

  entry    a function in the dynamic symbol table. The core redirects its entry
           to the replacement (PatchService::bind). The executable is compiled
           with -fPIC, so every caller treats such a function as replaceable
           and relies only on the calling convention.
  rebuilt  a local function (static, in an anonymous namespace, or a clone
           made by the compiler: .part, .isra, .constprop). Its entry is not
           redirected. It is compiled again inside the replacements of its
           callers, and every function that calls it becomes a member in turn,
           until each chain ends at an entry member. Redirecting it at its
           entry instead would break its callers: GCC's -fipa-ra lets a caller
           of a local function keep values in call-clobbered registers when the
           compiler saw that this callee leaves them unchanged, and a
           replacement compiled on its own can change them.

A holder whose out-of-line body was dropped by the compiler is not rebuilt
itself; the set follows the functions that contain its inlined copies instead.

The set is refused in two cases: when the evidence is missing, and when a
local holder's address is taken, because the holder is then reached through a
pointer and rebuilding its callers misses those calls. Each refusal identifies
the member, gives the reason, and says what would make the member reachable.
Whether each entry member can be redirected is decided by the core, and this
module does not repeat the core's rule: the core refuses, for example, an
entry whose first instruction is one byte long, or an entry that starts with
instructions outside the forms handled by its prologue relocation.
entry_refusals asks a running host of the same build through patch.check.

agentctl patch --inline <symbol> --dry-run prints the set for a running host,
and agentctl patch --inline-survey prints the survey of the targets that
have inlined copies (survey()).
"""

from __future__ import annotations

import dataclasses
import json
import pathlib
import re
import subprocess
import sys
from bisect import bisect_right
from collections import defaultdict
from functools import cached_property
from typing import Any, Iterable

# When this file runs as a script, it registers itself as the module
# inline_set, so a module that imports inline_set gets this module and its
# classes, not a second copy.
if __name__ == "__main__":
    sys.modules.setdefault("inline_set", sys.modules[__name__])

TOOLS = pathlib.Path(__file__).resolve().parent
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))

from analyze_coverage import graph_path  # noqa: E402
import elf_file  # noqa: E402

CLONE_SUFFIX = re.compile(r"\.(part|isra|constprop|cold|lto_priv)\.?\d*")


def run(command: list[str]) -> str:
    result = subprocess.run(command, capture_output=True, text=True, check=False)
    if result.returncode != 0:
        raise RuntimeError(f"{command[0]} failed: {result.stderr.strip()}")
    return result.stdout


@dataclasses.dataclass(frozen=True)
class HostSymbol:
    name: str
    address: int
    size: int
    kind: str            # FUNC, OBJECT, TLS, ...
    local: bool          # internal linkage in its translation unit
    weak: bool
    dynamic: bool        # in the dynamic symbol table
    hidden: bool         # external linkage with hidden visibility; the linker
                         # made it a local symbol of the executable
    file: str | None     # for a local symbol, the source file of its object

    def describe(self) -> str:
        return f"{self.name} at {self.address:#x}"


@dataclasses.dataclass(frozen=True)
class Use:
    """A use of a function: a direct call or jump to it, or a place in code or
    data that takes its address."""
    function: str | None   # the function containing the use, when in code
    site: int
    how: str               # "call", "jump" or "address"
    where: str             # the section of a use in data; ".text" for every
                           # use in code
    target_offset: int = 0  # a pointer inside a function does not call its entry


class HostImage:
    """An executable as the patch tooling reads it.

    Symbols come from .symtab, so local functions and data are included. Each
    local symbol records the source file of its object, taken from the FILE
    symbol placed by the linker ahead of every object's local symbols, in link
    order. Symbols with hidden visibility follow an unnamed FILE symbol at the
    end. Uses come from the disassembly of the code and from the dynamic
    relocations of the data.
    """

    def __init__(self, binary: pathlib.Path) -> None:
        self.binary = binary
        self.elf = elf_file.Image(elf_file.read(binary))
        self.build_id = self.elf.build_id()
        self.symbols: list[HostSymbol] = []
        self.by_name: dict[str, list[HostSymbol]] = defaultdict(list)
        self.functions_at: dict[int, HostSymbol] = {}
        self.link_order: list[str] = []
        self._read_symbols()
        self._uses: dict[int, list[Use]] | None = None
        self._sections: list[tuple[int, int, str]] = []

    def _read_symbols(self) -> None:
        dynamic = {entry.name.split("@")[0] for entry in self.elf.table_symbols(".dynsym")
                   if entry.section != elf_file.SHN_UNDEF and entry.name}
        current_file = None
        for entry in self.elf.table_symbols(".symtab"):
            name = entry.name
            if entry.kind == "FILE":
                current_file = name
                if name:
                    self.link_order.append(name)
                continue
            if not entry.in_section or not name:
                continue
            hidden = entry.binding == "LOCAL" and current_file == ""
            local = entry.binding == "LOCAL" and not hidden
            symbol = HostSymbol(
                name=name if local else name.split("@")[0],
                address=entry.value,
                size=entry.size,
                kind=entry.kind,
                local=local,
                weak=entry.binding == "WEAK",
                dynamic=(not local) and name.split("@")[0] in dynamic,
                hidden=hidden,
                file=current_file if local else None,
            )
            self.symbols.append(symbol)
            self.by_name[symbol.name].append(symbol)
            if symbol.kind == "FUNC" and symbol.address not in self.functions_at:
                self.functions_at[symbol.address] = symbol

    @cached_property
    def pointer_words(self) -> dict[int, elf_file.Relocation]:
        """Pointers initialized by the loader, including their symbols and addends."""
        words = {}
        for relocation in self.elf.loader_relocations():
            if relocation.pointer_target is not None:
                if relocation.offset in words:
                    raise elf_file.ElfError(f"two loader relocations initialize the word at {relocation.offset:#x}")
                words[relocation.offset] = relocation
        return words

    def pointer_refers_to(self, word: int, name: str, addend: int) -> bool:
        relocation = self.pointer_words.get(word)
        if relocation is None:
            return False
        symbol, offset = relocation.pointer_target
        if symbol is not None:
            # Two names can share a link-time address and be interposed separately.
            return (symbol, offset) == (name, addend)
        address = relocation.link_address
        return address is not None and any(s.address + addend == address for s in self.lookup(name))

    def lookup(self, name: str, file: str | None = None) -> list[HostSymbol]:
        """Return the symbols with this name; when `file` is given, local
        symbols only from that source file."""
        found = self.by_name.get(name, [])
        if file is not None:
            found = [s for s in found if not s.local or s.file == file]
        return found

    def function(self, name: str, file: str | None = None) -> HostSymbol | None:
        found = [s for s in self.lookup(name, file) if s.kind == "FUNC"]
        if len(found) > 1:
            globals_ = [s for s in found if not s.local]
            found = globals_ or found
        return found[0] if len(found) == 1 else None

    def _section_of(self, address: int) -> str:
        if not self._sections:
            self._sections = [(section.address, section.address + section.size, section.name)
                              for section in self.elf.sections if section.flags & elf_file.SHF_ALLOC]
        for start, end, name in self._sections:
            if start <= address < end:
                return name
        return "?"

    @cached_property
    def _function_starts(self) -> list[int]:
        return sorted(self.functions_at)

    def _containing_function(self, address: int) -> HostSymbol | None:
        if address in self.functions_at:
            return self.functions_at[address]
        pos = bisect_right(self._function_starts, address)
        if pos:
            symbol = self.functions_at[self._function_starts[pos - 1]]
            if address < symbol.address + symbol.size:
                return symbol
        return None

    def owner_of(self, name: str) -> str:
        """For a .cold part, return the name of its parent function; return
        any other name unchanged."""
        return name[:-5] if name.endswith(".cold") else name

    @cached_property
    def disassembly(self) -> str:
        """One listing supplies instructions and their operands to every check on this host image."""
        return run(["objdump", "-d", "-w", "--no-show-raw-insn", str(self.binary)])

    def _scan(self) -> None:
        if self._uses is not None:
            return
        uses: dict[int, list[Use]] = defaultdict(list)
        header = re.compile(r"^([0-9a-f]+) <(.+)>:$")
        line_re = re.compile(r"^\s*([0-9a-f]+):\s+(\S+)\s*(.*)$")
        target_re = re.compile(r"^([0-9a-f]+) <([^>]+)>$")
        comment_re = re.compile(r"#\s+([0-9a-f]+) <([^>]+)>")
        current = None
        for line in self.disassembly.splitlines():
            match = header.match(line)
            if match:
                current = match.group(2)
                continue
            match = line_re.match(line)
            if not match or current is None:
                continue
            site = int(match.group(1), 16)
            mnemonic, operands = match.group(2), match.group(3)
            owner = self.owner_of(current.split("@")[0])
            if mnemonic in ("call", "jmp") or (mnemonic.startswith("j") and mnemonic != "jmp"):
                target = target_re.match(operands.strip())
                if target:
                    address = int(target.group(1), 16)
                    if address in self.functions_at:
                        how = "call" if mnemonic == "call" else "jump"
                        uses[address].append(Use(owner, site, how, ".text"))
                    continue
            comment = comment_re.search(operands)
            if comment:
                address = int(comment.group(1), 16)
                if address in self.functions_at and not mnemonic.startswith(("call", "jmp")):
                    uses[address].append(Use(owner, site, "address", ".text"))
        for word, relocation in self.pointer_words.items():
            address = relocation.link_address
            target = self._containing_function(address) if address is not None else None
            if target is not None:
                section = self._section_of(word)
                if section != "__patchable_function_entries":
                    uses[target.address].append(Use(None, word, "address", section, address - target.address))
        self._uses = uses

    def uses_of(self, symbol: HostSymbol) -> list[Use]:
        self._scan()
        assert self._uses is not None
        own = {symbol.name, symbol.name + ".cold"}
        return [use for use in self._uses.get(symbol.address, []) if use.function not in own]


def load_graph(coverage_dir: pathlib.Path, build: str) -> dict[str, Any]:
    path = graph_path(coverage_dir, build)
    try:
        return json.loads(path.read_text())
    except (OSError, ValueError) as exc:
        raise FileNotFoundError(
            f"there is no inline graph for build {build} at {path}: a build analysed with "
            f"PATCH_READY writes one beside its coverage manifest ({exc})") from exc


@dataclasses.dataclass
class Member:
    name: str
    role: str            # "entry" or "rebuilt"
    object: str          # the compile output (object file) of its unit
    symbol: HostSymbol
    reason: str          # how it came into the set

    def to_json(self) -> dict[str, Any]:
        return {"name": self.name, "role": self.role, "object": self.object,
                "address": f"{self.symbol.address:#x}", "reason": self.reason}


@dataclasses.dataclass
class Refusal:
    name: str
    reason: str
    remedy: str

    def to_json(self) -> dict[str, str]:
        return {"name": self.name, "reason": self.reason, "remedy": self.remedy}


@dataclasses.dataclass
class InlineSet:
    target: str
    build_id: str
    members: list[Member]
    dropped: list[str]
    refusals: list[Refusal]
    location: list[Any] | None

    @property
    def ok(self) -> bool:
        return not self.refusals

    def entries(self) -> list[Member]:
        return [m for m in self.members if m.role == "entry"]

    def objects(self) -> list[str]:
        return sorted({m.object for m in self.members})

    def to_json(self) -> dict[str, Any]:
        return {"target": self.target, "buildId": self.build_id, "ok": self.ok,
                "definedAt": self.location,
                "members": [m.to_json() for m in self.members],
                "dropped": self.dropped,
                "refusals": [r.to_json() for r in self.refusals]}


ADDRESS_REMEDY = (
    "it is reached through a pointer, so rebuilding its callers does not reach those "
    "calls. Redirecting its entry through .symtab (local_entries) would reach them, "
    "provided that its replacement modifies only the registers modified by the "
    "original, because its direct callers compiled with -fipa-ra rely on that")


def compute_set(image: HostImage,
                graph: dict[str, Any],
                target: str,
                *,
                local_entries: bool = False,
                climb: bool = True,
                address_inside: Iterable[str] = ()) -> InlineSet:
    """Compute the set for `target`: the functions that hold a copy of it,
    followed through callers that were themselves inlined, until each chain
    reaches a function with an entry of its own.

    local_entries and climb choose how local holders are handled, and survey()
    uses them to measure how many targets each choice reaches. local_entries
    makes a local function an entry member like a global one. That choice
    relies on the core's redirection of local entries through the object's
    .symtab, and it is sound only for a local function reached solely through
    pointers. climb=False refuses a local holder instead of rebuilding its
    callers.

    address_inside lists functions that are themselves rebuilt with the set
    (tools/deliver_units.py). A local member whose address is taken only in
    their code is not refused, because their rebuilt code takes the address of
    the module's copy.
    """
    inside = set(address_inside)
    functions: dict[str, Any] = graph["functions"]
    objects = [o["output"] for o in graph["objects"]]
    sources = [pathlib.Path(o["source"] or "").name for o in graph["objects"]]

    members: dict[tuple[str, str], Member] = {}
    dropped: list[str] = []
    refusals: list[Refusal] = []
    seen: set[tuple[str, int | None]] = set()

    if target not in functions and not image.lookup(target):
        refusals.append(Refusal(target, "neither the build's inline graph nor the binary "
                                "refers to this function", "give a function by its "
                                "symbol in the binary"))
        return InlineSet(target, image.build_id or "", [], [], refusals, None)

    order = {file: position for position, file in enumerate(image.link_order)}

    def kept_object(name: str, hint: int | None) -> int | None:
        defined = functions.get(name, {}).get("definedIn", [])
        if not defined:
            return hint
        # An inline function is emitted in every object that uses it out of
        # line, and the linker keeps the copy from the first object in link
        # order.
        return min(defined, key=lambda index: order.get(sources[index], len(order)))

    work: list[tuple[str, int | None, str]] = [(target, None, "the target")]
    while work:
        name, hint, reason = work.pop(0)
        if (name, hint) in seen:
            continue
        seen.add((name, hint))
        record = functions.get(name, {})
        # Every function that holds a copy of this function, and every clone
        # of it, joins the work list, wherever this function's own body ended
        # up.
        for into, kind, index in record.get("copies", []):
            why = (f"holds an inlined copy of {name}" if kind == "inlining to"
                   else f"is a {kind} clone of {name}")
            work.append((into, index, why))

        candidates = [s for s in image.lookup(name) if s.kind == "FUNC"]
        if not candidates:
            if name not in dropped:
                dropped.append(name)
            continue
        globals_ = [s for s in candidates if not s.local]
        if globals_:
            symbol = globals_[0]
            index = kept_object(name, hint)
            if index is None:
                refusals.append(Refusal(name, "the objects of this build do not define it, so "
                                        "there is no compile context to rebuild it from",
                                        "build with PATCH_READY so the inline graph "
                                        "records the objects"))
                continue
            role = "entry" if symbol.dynamic or local_entries else "rebuilt"
            key = (name, objects[index])
            if key in members:
                continue
            if role == "entry":
                # The core decides whether it can redirect this entry, and
                # entry_refusals asks it.
                members[key] = Member(name, "entry", objects[index], symbol, reason)
                continue
            # A global function outside the dynamic symbol table has hidden
            # visibility, and its callers may rely on -fipa-ra as the callers
            # of a local function do.
            members[key] = Member(name, "rebuilt", objects[index], symbol, reason)
        else:
            index = hint if hint is not None else kept_object(name, None)
            file = sources[index] if index is not None else None
            matching = [s for s in candidates if s.file == file] if file else candidates
            if not matching and index in record.get("removed", []):
                # This object's copy was dropped. A local function with the
                # same name in another object is a different function.
                if name not in dropped:
                    dropped.append(name)
                continue
            if len(matching) != 1:
                refusals.append(Refusal(name, f"{len(matching)} local functions of this "
                                        f"name belong to {file or 'an unknown object'}, so "
                                        "which one holds the copy is not settled",
                                        "give the functions distinct names"))
                continue
            symbol = matching[0]
            key = (name, objects[index] if index is not None else "")
            if key in members:
                continue
            if local_entries:
                members[key] = Member(name, "entry", key[1], symbol, reason)
                continue
            if not climb:
                refusals.append(Refusal(name, "a local function holds a copy, and with "
                                        "climb=False only functions of the dynamic symbol "
                                        "table become entries", "rebuild its callers "
                                        "(climb=True), or redirect its entry through .symtab "
                                        "(local_entries=True)"))
                continue
            members[key] = Member(name, "rebuilt", key[1], symbol, reason)

        # A rebuilt member is reached only through the functions that call it,
        # so each of them is rebuilt with it.
        member = members[key]
        if member.role != "rebuilt":
            continue
        for use in image.uses_of(symbol):
            if use.how == "address" and use.function in inside:
                continue
            if use.how == "address":
                where = (f"in {use.function} at {use.site:#x}" if use.function
                         else f"in {use.where} at {use.site:#x}")
                refusals.append(Refusal(name, f"its address is taken {where}",
                                        ADDRESS_REMEDY))
                continue
            caller = use.function
            if caller is None:
                continue
            work.append((caller, index, f"calls {name}, a function being rebuilt"))

    for member in members.values():
        if member.role == "entry":
            for use in image.uses_of(member.symbol):
                if use.target_offset:
                    refusals.append(Refusal(member.name, f"the word at {use.site:#x} points {use.target_offset} bytes "
                                            "inside this function, not at its entry",
                                            "account for calls through that interior address before binding the entry"))
    location = functions.get(target, {}).get("at")
    unique: list[Refusal] = []
    for refusal in refusals:
        if refusal not in unique:
            unique.append(refusal)
    return InlineSet(target, image.build_id or "", list(members.values()), dropped,
                     unique, location)


def entry_refusals(client: Any, members: Iterable[Member]) -> list[Refusal]:
    """Ask a running host of the same build, through patch.check, whether it
    can redirect each entry member, and return a Refusal for each member
    refused by the host."""
    names = sorted({m.name for m in members if m.role == "entry"})
    refusals = []
    for answer in client.request("patch.check", {"symbols": names}) if names else []:
        if answer.get("code", 0) != 0:
            refusals.append(Refusal(answer.get("symbol") or "?", answer.get("error", ""),
                                    "the core's reason gives the route that would reach it"))
    return refusals


def refusal_class(refusal: Refusal) -> str:
    """Return a short description of the refusal's kind, used to count the
    refusals of each kind."""
    reason = refusal.reason
    if "address is taken" in reason:
        return "a local holder's address is taken"
    if "one byte long" in reason:
        return "an entry's first instruction is one byte long"
    if "branches to a target given as a distance" in reason:
        return "an entry's opening instructions include a relative branch without a four-byte form"
    if "cannot be moved" in reason:
        match = re.search(r"cannot be moved \((.*?)\)\. Compiling", reason)
        return "an entry's opening instructions cannot be moved: " + (
            re.sub(r"\d+", "N", match.group(1))[:90] if match else "?")
    return re.sub(r"\d+", "N", reason)[:90]


def survey(image: HostImage, graph: dict[str, Any], manifest: dict[str, Any],
           client: Any = None) -> dict[str, Any]:
    """Count, for each way of handling local holders, the targets whose set
    can be patched, and the refusals that block the others. The targets are
    those reported in the manifest with incomplete coverage because the
    compiler made copies of them.

    With a client of a running host of the same build, the core decides about
    every entry member in the dynamic symbol table (patch.check); without a
    client, only the set's own refusals count. The core is not asked about
    local entry members, and under localEntries they are counted as
    reachable, so that choice measures the most that redirecting local
    entries could add. patch.check resolves local functions through the
    object's .symtab as patch_bind does, so the core could also be asked about
    them."""
    policies = {
        "dynamicEntriesOnly": {"climb": False},
        "rebuildLocalHolders": {},
        "localEntries": {"local_entries": True},
    }
    with_copies = sorted(
        name for name, report in manifest["targets"].items()
        if report["coverage"] == "incomplete"
        and any(not s["why"].startswith("shares") for s in report["skipped"]))
    verdicts: dict[str, Refusal | None] = {}

    def core(members: list[Member]) -> list[Refusal]:
        if client is None:
            return []
        wanted = [m for m in members if m.role == "entry" and m.symbol.dynamic
                  and m.name not in verdicts]
        for member in wanted:
            verdicts[member.name] = None
        for refusal in entry_refusals(client, wanted):
            verdicts[refusal.name] = refusal
        return [verdicts[m.name] for m in members
                if m.name in verdicts and verdicts[m.name] is not None]

    result: dict[str, Any] = {"buildId": image.build_id,
                              "incomplete": sum(1 for r in manifest["targets"].values()
                                                if r["coverage"] == "incomplete"),
                              "incompleteWithCopies": len(with_copies),
                              "coreConsulted": client is not None, "policies": {}}
    for policy, options in policies.items():
        patchable = 0
        blocked: dict[str, int] = defaultdict(int)
        sizes = []
        for name in with_copies:
            found = compute_set(image, graph, name, **options)
            refusals = found.refusals + core(found.members)
            if not refusals:
                patchable += 1
                sizes.append(len(found.members))
                continue
            for kind in sorted({refusal_class(r) for r in refusals}):
                blocked[kind] += 1
        result["policies"][policy] = {
            "patchable": patchable,
            "targetsBlockedBy": dict(sorted(blocked.items(), key=lambda kv: -kv[1])),
            "largestSet": max(sizes) if sizes else 0,
            "medianSet": sorted(sizes)[len(sizes) // 2] if sizes else 0,
        }
    return result


def host_evidence(client: Any) -> tuple[HostImage, dict[str, Any], dict[str, Any], dict[str, Any]]:
    """Return the running host's executable, its build's inline graph and
    coverage manifest, and its hello. The host reports the location of the
    manifest and of the graph beside it (coverageManifest in hello, from the
    runtime's coverageManifestPath), so the function reads the location from
    the host."""
    hello = client.request("hello")
    manifest_path = pathlib.Path(hello["coverageManifest"])
    image = HostImage(pathlib.Path(f"/proc/{hello['pid']}/exe"))
    if image.build_id != hello.get("buildId"):
        raise RuntimeError(f"the host reports build {hello.get('buildId')} and its executable "
                           f"has build id {image.build_id}")
    graph = load_graph(manifest_path.parent, image.build_id or "")
    try:
        manifest = json.loads(manifest_path.read_text())
    except (OSError, ValueError) as exc:
        raise FileNotFoundError(f"there is no coverage manifest at {manifest_path}: {exc}") from exc
    return image, graph, manifest, hello


if __name__ == "__main__":
    # agentctl provides the command line for this module.
    print("inline_set.py is a library. The commands are: python3 tools/agentctl.py patch "
          "--inline <symbol> --dry-run, and python3 tools/agentctl.py patch --inline-survey",
          file=sys.stderr)
    raise SystemExit(2)
