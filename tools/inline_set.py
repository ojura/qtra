#!/usr/bin/env python3
"""The set a function the compiler inlined is patched as.

Redirecting a function's entry reaches the calls that arrive there. Where the
compiler inlined the function, the caller holds its own copy of the body and
never arrives, so a change to the function has to be compiled into every
function holding a copy, and those are bound together with the function as one
set. This works out the set from what the build recorded and what the binary
contains:

  - the inline graph the coverage analyzer keeps per build id
    (analyze_coverage.inline_graph): which function holds a copy of which, in
    which object, and which out-of-line bodies the compiler dropped;
  - the running executable: its symbols, which functions are in its dynamic
    symbol table, the direct calls between functions and every place a
    function's address is taken.

A member of the set takes one of two roles.

  entry    a function in the dynamic symbol table. The core redirects its entry
           to the replacement (PatchService::bind). The executable is compiled
           with -fPIC, so every caller treats such a function as replaceable:
           none of them relies on more than the calling convention.
  rebuilt  a local function (static, in an anonymous namespace, or a clone the
           compiler made: .part, .isra, .constprop). Its entry is left alone. It
           is compiled afresh inside the replacements of its callers, and every
           function that calls it becomes a member in turn, until each chain
           ends at an entry member. Redirecting it at its entry instead would
           break its callers: GCC's -fipa-ra lets a caller of a local function
           keep values in registers the calling convention says the call may
           change, because the compiler saw that this callee does not change
           them, and a replacement compiled on its own does.

A holder whose out-of-line body the compiler dropped has nothing to rebuild; the
functions it was inlined into are followed instead.

The set is refused, with the member named, why, and what would make it
reachable, when a local holder's address is taken (it is reached through a
pointer, so rebuilding its callers misses those calls), or when the evidence
is missing. Whether the core can redirect each entry member (a first
instruction one byte long, opening instructions it cannot move) is the core's
rule; entry_refusals asks a running host of the same build with patch.check.

agentctl patch --inline <symbol> --dry-run prints the set for a running host,
and agentctl patch --inline-survey the survey.
"""

from __future__ import annotations

import dataclasses
import json
import pathlib
import re
import subprocess
import sys
from collections import defaultdict
from typing import Any, Iterable

# Run as a script, this file is also the module inline_set, so a module that
# imports inline_set gets this one, with the same classes.
if __name__ == "__main__":
    sys.modules.setdefault("inline_set", sys.modules[__name__])

TOOLS = pathlib.Path(__file__).resolve().parent
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))

from analyze_coverage import build_id as read_build_id, graph_path  # noqa: E402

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
    hidden: bool         # external linkage with hidden visibility, which the
                         # link turned into a local symbol of the executable
    file: str | None     # the source a local symbol's object was compiled from

    def describe(self) -> str:
        return f"{self.name} at {self.address:#x}"


@dataclasses.dataclass(frozen=True)
class Use:
    """A place a function is reached from: a direct call or jump, or a place
    its address is taken."""
    function: str | None   # the function containing the use, when in code
    site: int
    how: str               # "call", "jump" or "address"
    where: str             # the section, for a use in data


class HostImage:
    """An executable as the patch tooling reads it.

    Symbols come from .symtab, so local functions and data are included, each
    local one with the source its object was compiled from (the FILE symbol
    the linker keeps ahead of every object's locals, in link order). Symbols
    with hidden visibility follow an unnamed FILE symbol at the end. Uses come
    from the disassembly of the code and from the dynamic relocations of the
    data.
    """

    def __init__(self, binary: pathlib.Path) -> None:
        self.binary = binary
        self.build_id = read_build_id(binary)
        self.symbols: list[HostSymbol] = []
        self.by_name: dict[str, list[HostSymbol]] = defaultdict(list)
        self.functions_at: dict[int, HostSymbol] = {}
        self.link_order: list[str] = []
        self._read_symbols()
        self._uses: dict[int, list[Use]] | None = None
        self._sections: list[tuple[int, int, str]] = []

    def _read_symbols(self) -> None:
        dynamic = set()
        for line in run(["readelf", "--dyn-syms", "-W", str(self.binary)]).splitlines():
            parts = line.split()
            if (len(parts) >= 8 and parts[6] != "UND" and parts[0].endswith(":")
                    and parts[0] != "Num:"):
                dynamic.add(parts[7].split("@")[0])
        current_file = None
        in_symtab = False
        for line in run(["readelf", "-sW", "--syms", str(self.binary)]).splitlines():
            if line.startswith("Symbol table '.symtab'"):
                in_symtab = True
                continue
            if line.startswith("Symbol table '.dynsym'"):
                in_symtab = False
                continue
            parts = line.split()
            if (not in_symtab or len(parts) < 7 or not parts[0].endswith(":")
                    or parts[0] == "Num:"):
                continue
            kind, bind, ndx = parts[3], parts[4], parts[6]
            name = parts[7] if len(parts) > 7 else ""
            if kind == "FILE":
                current_file = name
                if name:
                    self.link_order.append(name)
                continue
            if ndx in ("UND", "ABS") or not name:
                continue
            hidden = bind == "LOCAL" and current_file == ""
            local = bind == "LOCAL" and not hidden
            symbol = HostSymbol(
                name=name if local else name.split("@")[0],
                address=int(parts[1], 16),
                size=int(parts[2], 0) if not parts[2].startswith("0x") else int(parts[2], 16),
                kind=kind,
                local=local,
                weak=bind == "WEAK",
                dynamic=(not local) and name.split("@")[0] in dynamic,
                hidden=hidden,
                file=current_file if local else None,
            )
            self.symbols.append(symbol)
            self.by_name[symbol.name].append(symbol)
            if kind == "FUNC" and symbol.address not in self.functions_at:
                self.functions_at[symbol.address] = symbol

    def lookup(self, name: str, file: str | None = None) -> list[HostSymbol]:
        """Symbols of this name; for a local name, those of the given source."""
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
            for line in run(["readelf", "-SW", str(self.binary)]).splitlines():
                match = re.match(r"\s*\[\s*\d+\]\s+(\S+)\s+\S+\s+([0-9a-f]+)\s+[0-9a-f]+\s+"
                                 r"([0-9a-f]+)", line)
                if match:
                    start = int(match.group(2), 16)
                    if start:
                        self._sections.append((start, start + int(match.group(3), 16),
                                               match.group(1)))
        for start, end, name in self._sections:
            if start <= address < end:
                return name
        return "?"

    def owner_of(self, name: str) -> str:
        """The function a cold or split part belongs to, by name."""
        return name[:-5] if name.endswith(".cold") else name

    def _scan(self) -> None:
        if self._uses is not None:
            return
        uses: dict[int, list[Use]] = defaultdict(list)
        header = re.compile(r"^([0-9a-f]+) <(.+)>:$")
        line_re = re.compile(r"^\s+([0-9a-f]+):\t((?:[0-9a-f]{2} )+)\s*\t(\S+)\s*(.*)$")
        target_re = re.compile(r"^([0-9a-f]+) <([^>]+)>$")
        comment_re = re.compile(r"#\s+([0-9a-f]+) <([^>]+)>")
        current = None
        for line in run(["objdump", "-d", "-w", str(self.binary)]).splitlines():
            match = header.match(line)
            if match:
                current = match.group(2)
                continue
            match = line_re.match(line)
            if not match or current is None:
                continue
            site = int(match.group(1), 16)
            mnemonic, operands = match.group(3), match.group(4)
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
        for line in run(["readelf", "-rW", str(self.binary)]).splitlines():
            parts = line.split()
            if len(parts) >= 4 and parts[2] == "R_X86_64_RELATIVE":
                address = int(parts[3], 16)
                if address in self.functions_at:
                    offset = int(parts[0], 16)
                    section = self._section_of(offset)
                    if section != "__patchable_function_entries":
                        uses[address].append(Use(None, offset, "address", section))
            elif len(parts) >= 6 and parts[2] in ("R_X86_64_64", "R_X86_64_GLOB_DAT"):
                for symbol in self.lookup(parts[4].split("@")[0]):
                    if symbol.kind == "FUNC" and not symbol.local:
                        uses[symbol.address].append(
                            Use(None, int(parts[0], 16), "address",
                                self._section_of(int(parts[0], 16))))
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
            f"no inline graph for build {build} at {path}: the build analysed with "
            f"PATCH_READY writes one beside its coverage manifest ({exc})") from exc


@dataclasses.dataclass
class Member:
    name: str
    role: str            # "entry" or "rebuilt"
    object: str          # the compile output it is rebuilt from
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
    "calls. Redirecting its entry would, once the core reads a local function's "
    "extent from .symtab instead of the dynamic symbol table, and once its "
    "replacement keeps every register the original leaves untouched, because its "
    "direct callers compiled with -fipa-ra rely on that")


def compute_set(image: HostImage,
                graph: dict[str, Any],
                target: str,
                *,
                local_entries: bool = False,
                climb: bool = True,
                address_inside: Iterable[str] = ()) -> InlineSet:
    """The functions that hold a copy of target, followed through callers that
    were themselves inlined, down to functions with an entry of their own.

    local_entries and climb change the policy for local holders, for measuring
    what each would reach: local_entries makes a local function an entry member
    like a global one (which needs the core to redirect local entries and is
    sound only for one reached solely through pointers), and climb=False
    refuses a local holder instead of rebuilding its callers.

    address_inside names functions that are themselves rebuilt with the set
    (tools/deliver_units.py): a local member whose address is taken only in
    their code is not refused, since their rebuilt code takes the module's
    copy's address.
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
                                "names this function", "name a function by its "
                                "symbol as the binary has it"))
        return InlineSet(target, image.build_id or "", [], [], refusals, None)

    order = {file: position for position, file in enumerate(image.link_order)}

    def kept_object(name: str, hint: int | None) -> int | None:
        defined = functions.get(name, {}).get("definedIn", [])
        if not defined:
            return hint
        # An inline function is emitted in every object that uses it out of
        # line, and the linker keeps the copy of the first in link order.
        return min(defined, key=lambda index: order.get(sources[index], len(order)))

    work: list[tuple[str, int | None, str]] = [(target, None, "the target")]
    while work:
        name, hint, reason = work.pop(0)
        if (name, hint) in seen:
            continue
        seen.add((name, hint))
        record = functions.get(name, {})
        # What holds a copy of this function, wherever its own body ended up.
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
                refusals.append(Refusal(name, "no object of this build defines it, so "
                                        "there is no compile context to rebuild it from",
                                        "build with PATCH_READY so the inline graph "
                                        "records the objects"))
                continue
            role = "entry" if symbol.dynamic or local_entries else "rebuilt"
            key = (name, objects[index])
            if key in members:
                continue
            if role == "entry":
                # Whether the core can redirect this entry is the core's to
                # say: entry_refusals asks it.
                members[key] = Member(name, "entry", objects[index], symbol, reason)
                continue
            # A global function outside the dynamic symbol table: hidden
            # visibility. Its callers may rely on -fipa-ra like a local's.
            members[key] = Member(name, "rebuilt", objects[index], symbol, reason)
        else:
            index = hint if hint is not None else kept_object(name, None)
            file = sources[index] if index is not None else None
            matching = [s for s in candidates if s.file == file] if file else candidates
            if not matching and index in record.get("removed", []):
                # This object's copy was dropped; another object's local of the
                # same name is a different function.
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
                refusals.append(Refusal(name, "a local function holds a copy, and the core "
                                        "redirects only functions in the dynamic symbol "
                                        "table", "rebuild its callers instead"))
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
            work.append((caller, index, f"calls {name}, which is rebuilt"))

    location = functions.get(target, {}).get("at")
    unique: list[Refusal] = []
    for refusal in refusals:
        if refusal not in unique:
            unique.append(refusal)
    return InlineSet(target, image.build_id or "", list(members.values()), dropped,
                     unique, location)


def entry_refusals(client: Any, members: Iterable[Member]) -> list[Refusal]:
    """What a running host of the same build says about redirecting each entry
    member, from patch.check, as refusals for the ones it would refuse."""
    names = sorted({m.name for m in members if m.role == "entry"})
    refusals = []
    for answer in client.request("patch.check", {"symbols": names}) if names else []:
        if answer.get("code", 0) != 0:
            refusals.append(Refusal(answer.get("symbol") or "?", answer.get("error", ""),
                                    "the core names what would reach it in the reason"))
    return refusals


def refusal_class(refusal: Refusal) -> str:
    """A short name for a refusal, for counting refusals of one kind."""
    reason = refusal.reason
    if "address is taken" in reason:
        return "a local holder's address is taken"
    if "one byte long" in reason:
        return "an entry's first instruction is one byte long"
    if "branches somewhere named as a distance" in reason:
        return "an entry's opening instructions include a relative branch with no four-byte form"
    if "cannot be moved" in reason:
        match = re.search(r"cannot be moved \((.*?)\)\. Compiling", reason)
        return "an entry's opening instructions cannot be moved: " + (
            re.sub(r"\d+", "N", match.group(1))[:90] if match else "?")
    return re.sub(r"\d+", "N", reason)[:90]


def survey(image: HostImage, graph: dict[str, Any], manifest: dict[str, Any],
           client: Any = None) -> dict[str, Any]:
    """For every target the manifest says replacing alone does not reach every
    call because the compiler made copies of it: whether its set can be
    patched under each policy for local holders, and why not.

    With a client of a running host of the same build, the core decides about
    every entry member (patch.check); without one, only the set's own
    refusals count. Local functions are not in the dynamic symbol table, so
    under localEntries the core cannot answer for them and they are counted
    as reachable: that policy is what reaching local entries would add."""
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
    """The running host's executable, its build's inline graph and coverage
    manifest, and its hello. Where the manifest is, and the graph beside it,
    is the host's to say (coverageManifest in hello, from the runtime's
    coverageManifestPath), so this reads it there."""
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
        raise FileNotFoundError(f"no coverage manifest at {manifest_path}: {exc}") from exc
    return image, graph, manifest, hello


if __name__ == "__main__":
    # Its command line is agentctl's.
    print("inline_set.py is a library. The commands are: python3 tools/agentctl.py patch "
          "--inline <symbol> --dry-run, and python3 tools/agentctl.py patch --inline-survey",
          file=sys.stderr)
    raise SystemExit(2)
