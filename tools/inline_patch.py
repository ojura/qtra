#!/usr/bin/env python3
"""Put a printf, a counter or a timer into a function of the running host that
was inlined by the compiler, and take it out again.

The change goes into the target's body. Every function that holds a copy of
the target (computed by tools/inline_set.py) is compiled again from the host's
own translation unit, with the build oracle's exact compile context
(compile_snippet.derive_unit_command) and with the change in the body. The
oracle's module build (compile_snippet.compile_module) links the rebuilt
functions into one module and records the module's interface, and a host
admits the module by that record. The set's entry members are then bound to
their rebuilt versions together (patch_bind_set). Every fact about the host
(its process, its executable, and the location of its coverage manifest and
inline graph) is read from the host connected to the client. agentctl patch
--inline is the command line of this module.

The references of a rebuilt function go to these places:

  - the other members, and code that exists only in the module (clones made by
    the compiler, functions without an out-of-line copy in the host): the
    module's own copies;
  - every other function and every object with an instance in the host
    (globals, file-local statics, function-local statics, guard variables,
    vtables, typeinfo): the host's own instance, at its address in the host,
    so a rebuilt function reads and writes the host's state and never a copy
    of it;
  - functions and objects of the libraries: resolved by the dynamic loader, as
    the host's own references are;
  - constants made by the compiler (string literals, tables): the module's
    copies, with the same contents as the host's.

Before anything is linked, the unit is also compiled unchanged with the
build's own options, and each member's code from that compile is compared
with the host's copy, instruction by instruction and name by name. A member
that differs is refused: the difference shows that the source or the context
differs from the ones used to build the host, so a rebuilt copy would not be
that function's own code.

The compiler addresses most of the host's functions and data by a 32-bit
distance. So that the rebuilt instructions reach them at their fixed
addresses, the module is linked to be loaded just below the host's executable
in this process, and it refuses to bind when it was loaded anywhere else. A
replacement is therefore built for one process.

When the rebuilt code uses a name that this module does not bind, building the
module fails with the name and the binding it would need. Today these names
are a file-local thread_local of the host, and a host object reached through
a kind of relocation not rewritten here.
"""

from __future__ import annotations

import dataclasses
import os
import pathlib
import re
import shlex
import subprocess
import sys
from typing import Any, Iterable

# When this file runs as a script, it registers itself as the module
# inline_patch, so a module that imports inline_patch gets this module and its
# classes, not a second copy.
if __name__ == "__main__":
    sys.modules.setdefault("inline_patch", sys.modules[__name__])

TOOLS = pathlib.Path(__file__).resolve().parent
ROOT = TOOLS.parent
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))

from compile_snippet import (  # noqa: E402
    BuildOracleError,
    compile_module,
    derive_unit_command,
    entry_for_output,
    load_database,
)
from cpu_weight import background_command, run_in_background  # noqa: E402
import elf_file  # noqa: E402
from inline_set import (  # noqa: E402
    HostImage,
    HostSymbol,
    InlineSet,
    compute_set,
    entry_refusals,
    host_evidence,
)

MODULE_SOURCE = ROOT / "src" / "agent" / "inline_patch_module.cpp"

# The room left for the module below the host's executable: the module is
# linked for the address this far below the executable. The reach of a 32-bit
# distance (2 GiB) limits this value.
MODULE_RESERVE = 64 << 20

# Options added to the unit's own when rebuilding it. Each option changes the
# placement of the code or its assumptions about other code, and leaves the
# results of the code unchanged:
#   -ffunction-sections, -fdata-sections  put every function and object in a
#                                          section of its own, so each can be
#                                          taken alone;
#   -fno-ipa-ra   makes the rebuilt code rely only on the calling convention
#                 when it calls host functions, because the host's copies were
#                 compiled separately and may use other registers;
#   -fno-ipa-icf  keeps the compiler from folding two functions into one;
#   -g0           leaves debug information out of the assembly.
REBUILD_OPTIONS = ["-ffunction-sections", "-fdata-sections", "-fno-ipa-ra", "-fno-ipa-icf",
                   "-g0"]


class PatchRefused(RuntimeError):
    """Raised when the set, or a name used by its rebuilt code, is out of
    reach; `reasons` says why."""

    def __init__(self, reasons: list[dict[str, str]]) -> None:
        self.reasons = reasons
        super().__init__("; ".join(f"{r['name']}: {r['reason']}" for r in reasons))


@dataclasses.dataclass(frozen=True)
class Change:
    """The change put at the start of the target's body.

    printf  prints message, a printf format, with args, C++ expressions in the
            target's scope (its parameters, for instance), and the function
            that contains the copy that ran;
    counter counts the calls in each function that holds a copy;
    timer   measures the time from entry to every return.
    """
    kind: str
    message: str = ""
    args: tuple[str, ...] = ()

    def __post_init__(self) -> None:
        if self.kind not in ("printf", "counter", "timer"):
            raise ValueError(f"unknown change {self.kind!r}")

    def statement(self, probe: int, target: str) -> str:
        """Return the statement to put at the start of the target's body. A
        body that belongs to a class template is shared by every instantiation
        in the unit, so the statement is limited to the instantiation
        identified by `target`."""
        if self.kind == "printf":
            arguments = "".join(f", ({arg})" for arg in self.args)
            text = (f"if (!__builtin_is_constant_evaluated()) __qtra_probe_printf({probe}u, "
                    f"{c_string(self.message)}{arguments});")
        elif self.kind == "counter":
            text = f"if (!__builtin_is_constant_evaluated()) __qtra_probe_count({probe}u);"
        else:
            text = f"__qtra_probe_scope __qtra_scope_{probe}({probe}u);"
        own, scope = instantiation_of(target)
        if scope is None:
            return text
        return f"if constexpr (__is_same({own}, ::{scope})) {{ {text} }}"


PRELUDE = """\
# 1 "<qtra inline patch>"
extern "C" {
void __qtra_probe_printf(unsigned, const char*, ...) noexcept
    __attribute__((visibility("hidden"), format(printf, 2, 3)));
void __qtra_probe_count(unsigned) noexcept __attribute__((visibility("hidden")));
unsigned long long __qtra_probe_now() noexcept __attribute__((visibility("hidden")));
void __qtra_probe_leave(unsigned, unsigned long long) noexcept
    __attribute__((visibility("hidden")));
}
struct __qtra_probe_scope {
    unsigned probe; unsigned long long started;
    __attribute__((always_inline)) constexpr explicit __qtra_probe_scope(unsigned p) noexcept
        : probe(p), started(0)
    { if (!__builtin_is_constant_evaluated()) started = __qtra_probe_now(); }
    __attribute__((always_inline)) constexpr ~__qtra_probe_scope()
    { if (!__builtin_is_constant_evaluated()) __qtra_probe_leave(probe, started); }
};
"""


def c_string(text: str) -> str:
    return '"' + text.encode("unicode_escape").decode("ascii").replace('"', '\\"') + '"'


def demangle(name: str) -> str:
    result = subprocess.run(["c++filt", name], capture_output=True, text=True, check=False)
    return result.stdout.strip() or name


def split_signature(text: str) -> tuple[str, str]:
    """Split a demangled function name before its parameter list."""
    depth = 0
    for index in range(len(text) - 1, -1, -1):
        char = text[index]
        if char == ")":
            depth += 1
        elif char == "(":
            depth -= 1
            if depth == 0:
                return text[:index], text[index:]
    return text, ""


def split_scope(qualified: str) -> tuple[str | None, str]:
    """Return the scope and the last component of a qualified name."""
    depth = 0
    last = None
    for index, char in enumerate(qualified):
        if char in "<(":
            depth += 1
        elif char in ">)":
            depth -= 1
        elif depth == 0 and qualified.startswith("::", index):
            last = index
    if last is None:
        return None, qualified
    return qualified[:last], qualified[last + 2:]


def instantiation_of(target: str) -> tuple[str, str | None]:
    """For a member of a class template instantiation, return the class's
    name as written inside its own body, and the instantiation spelled out in
    full, for a compile-time test that identifies the instantiation being
    compiled. Return ("", None) when the body is not shared, or when the scope
    cannot be spelled in source."""
    head, _ = split_signature(demangle(target))
    scope, _ = split_scope(head)
    if scope is None or "<" not in scope or "(" in scope or "{" in scope or "'" in scope:
        return "", None
    _, own = split_scope(scope)
    own = own.split("<", 1)[0]
    return own, scope


def unqualified_name(name: str) -> str:
    """Return the function's own name as written in its definition."""
    head, _ = split_signature(demangle(name))
    _, own = split_scope(head)
    if own.startswith("operator"):
        return "operator"
    return re.sub(r"<.*$", "", own)


# ---------------------------------------------------------------------------
# The change, put into the preprocessed translation unit.

LINEMARKER = re.compile(r'^# (\d+) "((?:[^"\\]|\\.)*)"')


def _same_file(a: str, b: str) -> bool:
    return os.path.normpath(a) == os.path.normpath(b) or (
        os.path.exists(a) and os.path.exists(b) and os.path.samefile(a, b))


def _scan_to_body(text: str, start: int) -> int | None:
    """Return the offset of the '{' that opens the body of the function whose
    parameter list starts at or after `start`, or None for a declaration
    without a body."""
    index = text.find("(", start)
    if index < 0:
        return None
    depth = 0
    in_init_list = False
    previous = ""
    while index < len(text):
        char = text[index]
        if char in "\"'":
            quote = char
            index += 1
            while index < len(text) and text[index] != quote:
                index += 2 if text[index] == "\\" else 1
        elif char in "([":
            depth += 1
        elif char in ")]":
            depth -= 1
        elif depth == 0 and char == ":" and text[index:index + 2] != "::" \
                and text[index - 1:index + 1] != "::":
            in_init_list = True
        elif depth == 0 and char == ";":
            return None
        elif depth == 0 and char == "{":
            if in_init_list and (previous.isalnum() or previous in "_>"):
                # A member initialized with braces.
                level = 0
                while index < len(text):
                    if text[index] == "{":
                        level += 1
                    elif text[index] == "}":
                        level -= 1
                        if level == 0:
                            break
                    index += 1
            else:
                return index
        elif depth == 0 and char == "=" and re.match(r"=\s*(default|delete)\b", text[index:]):
            return None
        if not char.isspace():
            previous = char
        index += 1
    return None


def insert_change(unit: str, location: list[Any], name: str, statement: str) -> str:
    """Return the preprocessed unit with `statement` at the start of the body
    of the function defined at `location` (its file, line and column as
    recorded by the compiler). Raise LookupError when the unit does not contain
    that body."""
    file, line, _column = location
    lines = unit.splitlines(keepends=True)
    offsets = []
    position = 0
    for text in lines:
        offsets.append(position)
        position += len(text)
    current_file = None
    current_line = 0
    own = unqualified_name(name)
    for index, text in enumerate(lines):
        marker = LINEMARKER.match(text)
        if marker:
            current_file = marker.group(2)
            current_line = int(marker.group(1))
            continue
        if current_file is not None and current_line == line and _same_file(current_file, file):
            # Find the name, then the body after its parameter list. Macros
            # expanded on this line move the columns, so the name is searched
            # for instead of being taken from the recorded column.
            pattern = (r"\boperator\b" if own == "operator"
                       else r"(?<![\w~])" + re.escape(own) + r"\b")
            for match in re.finditer(pattern, text):
                body = _scan_to_body(unit, offsets[index] + match.end())
                if body is not None:
                    return unit[:body + 1] + " " + statement + " " + unit[body + 1:]
        current_line += 1
    raise LookupError(f"the unit does not have a body of {name} at {file}:{line}")


# ---------------------------------------------------------------------------
# The assembly of a rebuilt unit, and what to take from it.

SECTION = re.compile(r"^\s*\.section\s+([^\s,]+)\s*(,.*)?$")
PLAIN_SECTION = re.compile(r"^\s*\.(text|data|bss)\s*$")
LABEL = re.compile(r"^([A-Za-z_.$][\w.$]*):")
SYMBOL_TOKEN = re.compile(r"(?<![\w.$%])([A-Za-z_.][\w.$]*)(@[A-Za-z]+)?")
DIRECTIVE = re.compile(r"^\s*(\.[\w]+)\b\s*(.*)$")
BINDING_DIRECTIVES = {".globl", ".global", ".weak", ".hidden", ".local", ".protected",
                      ".internal"}
DATA_DIRECTIVES = {".quad", ".long", ".4byte", ".8byte", ".value", ".word", ".short",
                   ".2byte", ".byte", ".uleb128", ".sleb128", ".dc.a", ".int"}
BRANCHES = re.compile(r"^(call|jmp|j[a-z]+)[a-z]?$")
# Words read by the assembler as prefixes of the instruction that follows on
# the same line ("lock xaddl", "rep stosq", "notrack jmp *%rax"). They belong
# to the mnemonic; the extractor does not read them as operands that refer to a
# symbol.
INSTRUCTION_PREFIXES = {"lock", "rep", "repe", "repz", "repne", "repnz", "notrack", "bnd", "data16",
                        "addr32", "rex64", "xacquire", "xrelease"}
TLS_RELOCATIONS = {"@tlsgd", "@tlsld", "@dtpoff", "@gottpoff", "@tpoff", "@dtpmod",
                   "@tlsdesc", "@indntpoff", "@ntpoff"}
# Names given by the compiler to its own copies and constants. Another
# compilation can give the same name to something else, so these names are
# never looked up in the host.
COMPILER_MADE = re.compile(r"(\.(part|isra|constprop|cold|lto_priv|localalias)(\.\d+)?$)"
                           r"|^CSWTCH\.\d+$|^DW\.ref\.|^__qtra_")
TEXT_FAMILIES = (".text.", ".text.unlikely.", ".text.hot.", ".text.startup.",
                 ".text.exit.", ".gcc_except_table.")


@dataclasses.dataclass
class Chunk:
    section: str
    lines: list[str]


class AssemblyUnit:
    """GCC's assembly of one unit compiled with -ffunction-sections and
    -fdata-sections, split where the section changes."""

    def __init__(self, text: str) -> None:
        self.chunks: list[Chunk] = []
        self.flags: dict[str, str] = {}       # section -> its full directive
        self.defined_in: dict[str, int] = {}  # label -> chunk
        self.bindings: dict[str, set[str]] = {}
        self.aliases: dict[str, str] = {}
        self.types: dict[str, str] = {}
        current = Chunk("", [])
        stack: list[str] = []
        for line in text.splitlines():
            match = SECTION.match(line)
            plain = PLAIN_SECTION.match(line)
            directive = DIRECTIVE.match(line)
            section = None
            if match:
                section = match.group(1)
                if match.group(2) and section not in self.flags:
                    self.flags[section] = line.strip()
            elif plain:
                section = "." + plain.group(1)
            elif directive and directive.group(1) == ".pushsection":
                stack.append(current.section)
                section = directive.group(2).split(",")[0].strip()
                if "," in directive.group(2) and section not in self.flags:
                    self.flags[section] = ".section\t" + directive.group(2)
            elif directive and directive.group(1) in (".popsection", ".previous"):
                section = stack.pop() if stack else current.section
            if section is not None:
                self.chunks.append(current)
                current = Chunk(section, [])
                continue
            current.lines.append(line)
            label = LABEL.match(line)
            if label:
                self.defined_in.setdefault(label.group(1), len(self.chunks))
            elif directive:
                name, rest = directive.group(1), directive.group(2)
                if name in BINDING_DIRECTIVES:
                    for symbol in rest.split(","):
                        self.bindings.setdefault(symbol.strip(), set()).add(name)
                elif name in (".set", ".equ"):
                    alias, _, aliased = rest.partition(",")
                    self.aliases[alias.strip()] = aliased.strip()
                elif name == ".type":
                    symbol, _, kind = rest.partition(",")
                    self.types[symbol.strip()] = kind.strip()
        self.chunks.append(current)

    def is_global(self, symbol: str) -> bool:
        return bool(self.bindings.get(symbol, set()) & {".globl", ".global", ".weak"})

    def defines(self, symbol: str) -> bool:
        return symbol in self.defined_in or symbol in self.aliases

    def function_chunks(self, symbol: str) -> list[int]:
        families = {family + symbol for family in TEXT_FAMILIES}
        return [index for index, chunk in enumerate(self.chunks) if chunk.section in families]

    def object_chunks(self, symbol: str) -> list[int]:
        index = self.defined_in.get(symbol)
        if index is None:
            return []
        section = self.chunks[index].section
        if section.endswith("." + symbol):
            return [i for i, chunk in enumerate(self.chunks) if chunk.section == section]
        return [index]

    def section_directive(self, section: str) -> str:
        return self.flags.get(section, f".section\t{section}")


@dataclasses.dataclass
class Binding:
    symbol: str
    kind: str
    to: str          # "host", "module" or "loader"
    address: int | None = None

    def to_json(self) -> dict[str, Any]:
        result: dict[str, Any] = {"symbol": self.symbol, "kind": self.kind, "to": self.to}
        if self.address is not None:
            result["hostAddress"] = f"{self.address:#x}"
        return result


def kind_of(symbol: str, local: bool, is_function: bool) -> str:
    """Return the kind of a name (vtable, typeinfo, function and so on), for
    the report of its binding."""
    if symbol.startswith("_ZTV"):
        return "vtable"
    if symbol.startswith(("_ZTI", "_ZTS")):
        return "typeinfo"
    if symbol.startswith("_ZGV"):
        return "guard variable"
    if symbol.startswith("_ZZ"):
        return "function-local static"
    if symbol.startswith(".L") or COMPILER_MADE.search(symbol):
        return "compiler-made"
    if is_function:
        return "function"
    return "file-local static" if local else "global"


class Extractor:
    """Take the members out of one rebuilt unit, together with the code and
    data needed by them and missing from the host, and bind their other
    references to the host."""

    def __init__(self, unit: AssemblyUnit, image: HostImage, source: str,
                 members: dict[str, str], module_base: int, host_base: int,
                 member_addresses: bool = False, exported: dict[str, str] | None = None,
                 own_names: Iterable[str] = ()) -> None:
        self.unit = unit
        self.image = image
        self.source = source            # the basename in the host's FILE symbol
        self.members = members          # host name -> module symbol, for every member
        # Whether a member's address, taken outside a branch, refers to the
        # module's copy. It does for a delivery, because a delivery's members
        # are different code from the host's. A change keeps the host's
        # address, so the function's address stays its own.
        self.member_addresses = member_addresses
        # Names defined by the unit and reached by other objects of the module,
        # each through the hidden alias it gets (an object of the module's own
        # for the module's table, or a function that exists only in the tree
        # and is called by an adapter).
        self.exported = exported if exported is not None else {}
        # Objects that exist in the host but are taken as the module's own by
        # the rebuilt code: for a delivery, a read-only object with initial
        # content changed in the tree.
        self.own_names = set(own_names)
        self.module_base = module_base
        self.host_base = host_base
        self.taken: set[int] = set()
        self.functions: list[str] = []
        self.host_aliases: dict[str, int] = {}
        self.got_slots: dict[str, str] = {}
        self.bindings: dict[str, Binding] = {}
        self.refusals: list[dict[str, str]] = []
        self.pending: list[int] = []

    # The target of each name ----------------------------------------------

    def host_symbol(self, symbol: str) -> HostSymbol | None:
        """Return the host's instance of the entity that `symbol` refers to in
        this unit: found by name for a name with external linkage, and among
        the local symbols of this unit's object for a name without it."""
        if COMPILER_MADE.search(symbol) or symbol.startswith(".L"):
            return None
        if self.unit.defines(symbol) and not self.unit.is_global(symbol):
            found = [s for s in self.image.lookup(symbol) if s.local and s.file == self.source]
        else:
            found = [s for s in self.image.lookup(symbol) if not s.local]
        if len({s.address for s in found}) > 1:
            self.refusals.append({"name": symbol, "reason": f"the host has {len(found)} "
                                  f"instances of this name for {self.source}",
                                  "remedy": "tell them apart by the object they came from"})
            return None
        return found[0] if found else None

    def alias_for(self, symbol: str, host: HostSymbol) -> str:
        if symbol not in self.host_aliases:
            self.host_aliases[symbol] = self.host_base + host.address
        return f"__qtra_host_{self._key(symbol)}"

    def _key(self, symbol: str) -> str:
        return re.sub(r"[^\w]", "_", symbol)

    def resolve(self, symbol: str, relocation: str, branch: bool) -> str | None:
        """Return the name to write in place of `symbol`, or None to leave
        `symbol` as it is."""
        if symbol in self.members and (branch or self.member_addresses):
            self._record(symbol, "member", "module")
            return self.members[symbol]
        if symbol in ("__ehdr_start", "_GLOBAL_OFFSET_TABLE_") or symbol.startswith("__qtra_"):
            return None
        if symbol in self.own_names and self.unit.defines(symbol):
            self._take(symbol)
            self._record(symbol, kind_of(symbol, not self.unit.is_global(symbol), False), "module")
            return None
        host = self.host_symbol(symbol)
        is_function = self.unit.types.get(symbol) == "@function" or (
            host is not None and host.kind == "FUNC")
        if relocation in TLS_RELOCATIONS:
            if host is not None and host.local:
                self.refusals.append({
                    "name": symbol,
                    "reason": "a file-local thread_local of the host",
                    "remedy": "the module's thread-local block is its own, so the rebuilt "
                              "code reaches the host's only through the executable's offset "
                              "from the thread pointer, fixed when it was linked: rewriting "
                              "the access to %fs-relative with that offset, read from the "
                              "executable's TLS segment, would reach it"})
            elif host is not None:
                self._record(symbol, "thread-local", "loader")
            return None
        if host is not None and host.kind == "TLS":
            self.refusals.append({"name": symbol, "reason": "a thread-local of the host "
                                  f"reached through {relocation or 'a plain reference'}",
                                  "remedy": "bind it through the dynamic loader"})
            return None
        if host is None:
            if self.unit.defines(symbol):
                self._take(symbol)
                self._record(symbol, kind_of(symbol, not self.unit.is_global(symbol),
                                             is_function), "module")
            else:
                self._record(symbol, "library", "loader")
            return None
        if relocation in ("@GOTOFF", "@GOT", "@GOTPLT", "@PLTOFF"):
            self.refusals.append({"name": symbol, "reason": f"reached through {relocation}",
                                  "remedy": "the code model the host was compiled with "
                                            "does not emit it; a slot of the module's own "
                                            "holding the host's address would take it"})
            return None
        self._record(symbol, kind_of(symbol, host.local, is_function), "host",
                     self.host_base + host.address)
        alias = self.alias_for(symbol, host)
        if relocation == "@GOTPCREL":
            slot = f"__qtra_got_{self._key(symbol)}"
            self.got_slots[slot] = alias
            return slot
        return alias

    def _record(self, symbol: str, kind: str, to: str, address: int | None = None) -> None:
        if symbol.startswith(".L"):
            return
        self.bindings.setdefault(symbol, Binding(symbol, kind, to, address))

    def _take(self, symbol: str) -> None:
        if symbol in self.unit.aliases:
            self._take(self.unit.aliases[symbol])
            return
        chunks = self.unit.function_chunks(symbol)
        if chunks:
            if symbol not in self.functions:
                self.functions.append(symbol)
        else:
            chunks = self.unit.object_chunks(symbol)
        for index in chunks:
            if index not in self.taken:
                self.taken.add(index)
                self.pending.append(index)

    def take_member(self, symbol: str) -> bool:
        if not self.unit.function_chunks(symbol):
            return False
        self._take(symbol)
        return True

    # Rewriting -------------------------------------------------------------

    def rewrite(self, line: str) -> str:
        stripped = line.strip()
        directive = DIRECTIVE.match(line)
        if directive:
            name = directive.group(1)
            if name in DATA_DIRECTIVES or name in (".cfi_personality", ".cfi_lsda"):
                return self._rewrite_operands(line, branch=False)
            return line
        if not stripped or LABEL.match(line) or stripped.startswith("#"):
            return line
        words = stripped.split()
        while len(words) > 1 and words[0] in INSTRUCTION_PREFIXES:
            words.pop(0)
        mnemonic, operands = words[0], " ".join(words[1:])
        branch = bool(BRANCHES.match(mnemonic)) and bool(operands) and "*" not in operands
        return self._rewrite_operands(line, branch=branch)

    def _rewrite_operands(self, line: str, branch: bool) -> str:
        # The mnemonic with its prefixes, then the operands.
        prefixes = "|".join(sorted(INSTRUCTION_PREFIXES))
        match = re.match(rf"^(\s*(?:(?:{prefixes})\s+)*\S+)(\s*)(.*)$", line)
        if match is None:
            return line
        head, gap, text = match.group(1), match.group(2), match.group(3)
        result = []
        position = 0
        while position < len(text):
            char = text[position]
            if char == '"':
                end = position + 1
                while end < len(text) and text[end] != '"':
                    end += 2 if text[end] == "\\" else 1
                result.append(text[position:end + 1])
                position = end + 1
                continue
            match = SYMBOL_TOKEN.match(text, position)
            if match and (position == 0 or not (text[position - 1].isalnum()
                                                 or text[position - 1] in "_.$%")):
                symbol, relocation = match.group(1), match.group(2) or ""
                replaced = None
                if symbol != "." and not re.fullmatch(r"\.?[0-9].*", symbol):
                    replaced = self.resolve(symbol, relocation, branch)
                if replaced is not None:
                    keep = "" if relocation in ("@GOTPCREL", "@PLT") else relocation
                    result.append(replaced + keep)
                else:
                    result.append(match.group(0))
                position = match.end()
                continue
            result.append(char)
            position += 1
        return head + gap + "".join(result)

    def run(self) -> None:
        """Take every chunk needed by the taken chunks, until the pending list
        is empty: rewriting a line resolves every name in it, and resolving a
        name defined in the unit takes that name's chunks."""
        while self.pending:
            for line in self.unit.chunks[self.pending.pop(0)].lines:
                self.rewrite(line)

    def assembly(self) -> str:
        """Return the taken chunks, rewritten, in their order in the unit."""
        output = [f'\t.file\t"{self.source}"']
        ranges = []
        names: dict[str, str] = {}
        for index, chunk in enumerate(self.unit.chunks):
            if index not in self.taken:
                continue
            owner = next((f for f in self.functions
                          if chunk.section in {family + f for family in TEXT_FAMILIES}), None)
            directive = self.unit.section_directive(chunk.section)
            # A copy is local to the module, so it leaves its COMDAT group:
            # another unit's copy is a different function, and the linker must
            # keep both.
            if owner is not None:
                directive = re.sub(r'"(\w*)G(\w*)"', r'"\1\2"', directive)
                directive = re.sub(r",[^,]+,comdat\s*$", "", directive)
            output.append("\t" + directive)
            is_code = owner is not None and not chunk.section.startswith(".gcc_except_table")
            if is_code:
                output.append(f".Lqtra_s{index}:")
            for line in chunk.lines:
                directive_match = DIRECTIVE.match(line)
                if directive_match:
                    name, rest = directive_match.group(1), directive_match.group(2)
                    if name in BINDING_DIRECTIVES:
                        continue
                    if name in (".set", ".equ"):
                        continue
                    if name in (".type", ".size"):
                        symbol = rest.split(",")[0].strip()
                        if self.unit.defined_in.get(symbol) not in self.taken:
                            continue
                label = LABEL.match(line)
                if label and self._own_global(label.group(1)):
                    binding = ".weak" if ".weak" in self.unit.bindings[label.group(1)] \
                        else ".globl"
                    output.append(f"\t{binding}\t{label.group(1)}")
                    output.append(f"\t.hidden\t{label.group(1)}")
                if label and owner is not None and label.group(1) in self.members \
                        and label.group(1) == owner:
                    output.append(f"\t.globl\t{self.members[owner]}")
                    output.append(f"\t.hidden\t{self.members[owner]}")
                    output.append(f"{self.members[owner]}:")
                output.append(self.rewrite(line))
            if is_code:
                output.append(f".Lqtra_e{index}:")
                names.setdefault(owner, f".Lqtra_n{len(names)}")
                ranges.append((index, names[owner]))
        if self.got_slots:
            output.append('\t.section\t.data.rel.ro.qtra_got,"aw"')
            output.append("\t.align 8")
            for slot, alias in sorted(self.got_slots.items()):
                output.append(f"{slot}:")
                output.append(f"\t.quad\t{alias}")
        if ranges:
            output.append('\t.section\tqtra_ranges,"aw"')
            output.append("\t.align 8")
            for index, name in ranges:
                output.append(f"\t.quad\t.Lqtra_s{index}, .Lqtra_e{index}, {name}")
            output.append('\t.section\t.rodata.qtra_names,"aMS",@progbits,1')
            for owner, name in names.items():
                output.append(f"{name}:")
                output.append(f'\t.string\t"{owner}"')
        # An alias defined by the unit with .set (GCC's D1 and C1 for the D2 and
        # C2 bodies, a .localalias) is defined again when its target's code is
        # taken, because the taken code may refer to the target by the alias.
        for alias, target in sorted(self.unit.aliases.items()):
            if alias in self.exported or self.unit.defined_in.get(target) not in self.taken:
                continue
            if self.unit.is_global(alias):
                binding = ".weak" if ".weak" in self.unit.bindings.get(alias, set()) else ".globl"
                output.append(f"\t{binding}\t{alias}")
                output.append(f"\t.hidden\t{alias}")
            output.append(f"\t.set\t{alias}, {target}")
        for symbol, alias in sorted(self.exported.items()):
            if self.unit.defined_in.get(symbol) in self.taken:
                output.append(f"\t.globl\t{alias}")
                output.append(f"\t.hidden\t{alias}")
                if alias != symbol:
                    output.append(f"\t.set\t{alias}, {symbol}")
        if self.host_aliases:
            output.append("\t.hidden\t__ehdr_start")
            for symbol, address in sorted(self.host_aliases.items()):
                output.append(f"\t.set\t__qtra_host_{self._key(symbol)}, "
                              f"__ehdr_start + {address - self.module_base:#x}")
        output.append('\t.section\t.note.GNU-stack,"",@progbits')
        return "\n".join(output) + "\n"

    def _own_global(self, symbol: str) -> bool:
        """Return whether `symbol` is data without an instance in the host. Such
        data keeps its global binding, hidden, so that the copies of several
        units, and of the module's own code, are one object."""
        return (symbol not in self.functions and self.unit.is_global(symbol)
                and self.unit.types.get(symbol) == "@object")



# ---------------------------------------------------------------------------
# Whether the build's context still produces the host's code.

INSTRUCTION = re.compile(r"^\s*([0-9a-f]+):\t(\S+)[ \t]*([^#\t]*?)[ \t]*"
                         r"(?:#\s*([0-9a-f]+) <([^>]+)>)?"
                         r"(?:\t([0-9a-f]+): (R_X86_64_\w+)\t(\S+))?\s*$")
BRANCH_TARGET = re.compile(r"^([0-9a-f]+) <([^>]+)>$")
# Padding inserted by the assembler between blocks to align them: the nop
# forms, with the prefixes printed by objdump before a long one ("data16 cs
# nopw"). The amount of padding depends on where the function starts, and that
# differs between an object's section and the linked host, so padding is left
# out of a comparison. A prefix before any other instruction ("data16 lea", the
# start of a thread-local access) is compared like any other instruction.
PADDING_PREFIXES = {"data16", "cs", "ds", "es", "ss", "fs", "gs"}
# With -ffunction-sections and -fdata-sections, a relocation against a local
# symbol refers to its section, and the section is named after the symbol.
SECTION_PREFIXES = (".text.unlikely.", ".text.hot.", ".text.startup.", ".text.",
                    ".data.rel.ro.local.", ".data.rel.ro.", ".data.rel.local.", ".data.rel.",
                    ".data.", ".bss.", ".rodata.", ".tbss.", ".tdata.")
PC_RELATIVE = {"R_X86_64_PC32", "R_X86_64_PLT32", "R_X86_64_PC64", "R_X86_64_GOTPCREL",
               "R_X86_64_GOTPCRELX", "R_X86_64_REX_GOTPCRELX"}


def _is_padding(mnemonic: str, operands: str) -> bool:
    words = [mnemonic, *operands.split()]
    while words and words[0] in PADDING_PREFIXES:
        words = words[1:]
    if not words:
        return False
    if words[0] in ("nop", "nopw", "nopl"):
        return True
    return words[0] == "xchg" and words[1:] == ["%ax,%ax"]


def _code_lines(text: str) -> list[tuple[re.Match[str], int | None]]:
    """Return objdump's instruction lines without the padding between blocks,
    each with the address of the next instruction in the listing."""
    matched = [match for match in (INSTRUCTION.match(line) for line in text.splitlines()) if match]
    lines = []
    for index, match in enumerate(matched):
        if _is_padding(match.group(2), match.group(3).strip()):
            continue
        following = int(matched[index + 1].group(1), 16) if index + 1 < len(matched) else None
        lines.append((match, following))
    return lines


def _named(text: str) -> tuple[str, int]:
    """Return the symbol and the offset in objdump's <name+0x10> or
    <name@plt>."""
    name, _, offset = text.partition("+")
    return name.split("@")[0], int(offset, 16) if offset else 0


def _relocated(image: HostImage, symbol: str) -> str | None:
    """Return the name referred to by a relocation in a rebuilt object, in the
    form used by the host, or None for a place without a name of its own (a
    merged constant)."""
    name = re.split(r"[+-]0x", symbol)[0]
    if not name.startswith("."):
        return name
    for prefix in SECTION_PREFIXES:
        if name.startswith(prefix):
            rest = name[len(prefix):]
            if prefix == ".text.unlikely.":
                return rest + ".cold"
            if prefix == ".text.":
                return rest
            found = [s for s in image.lookup(rest) if s.kind in ("OBJECT", "TLS")]
            return rest if found else None
    return None


Instruction = tuple[str, str, tuple[str, "int | None"], str]
address_comment = re.compile(r"#\s*([0-9a-f]+) <_GLOBAL_OFFSET_TABLE_")
_GOT_TARGETS: dict[str, dict[int, set[str]]] = {}


def got_targets(image: HostImage) -> dict[int, set[str]]:
    """Return, by the word's address, the contents of each word of the
    executable's dynamic relocations after relocation: the names of the
    function or object at a relative relocation's addend, or the symbol of an
    absolute or GOT relocation."""
    key = str(image.binary)
    if key in _GOT_TARGETS:
        return _GOT_TARGETS[key]
    targets: dict[int, set[str]] = {}
    by_address: dict[int, set[str]] = {}
    for symbol in image.symbols:
        by_address.setdefault(symbol.address, set()).add(symbol.name)
    for relocation in elf_file.relocations(elf_file.read(image.binary)):
        if relocation.type_name == "R_X86_64_RELATIVE":
            targets[relocation.offset] = by_address.get(relocation.addend, set())
        elif relocation.type_name in ("R_X86_64_GLOB_DAT", "R_X86_64_64") and relocation.symbol_name:
            targets[relocation.offset] = {relocation.symbol_name}
    _GOT_TARGETS[key] = targets
    return targets


@dataclasses.dataclass
class Listing:
    """One function's instructions as read by _parse: each instruction; the
    address pointed at by each, where objdump prints one (linked code); for a
    reference to a constant made by the compiler (a string, a number, a jump
    table), the label or section in the relocation and the offset into it,
    because such a constant does not have a distinguishing name; and the
    instruction at each address."""
    instructions: list[Instruction]
    pointed: list[int | None]
    constants: list[tuple[str | int, int] | None]
    index_at: dict[int, int]


def _parse(image: HostImage, text: str) -> tuple[list[Instruction], list[int | None]]:
    listing = _listing(image, text)
    return listing.instructions, listing.pointed


def _listing(image: HostImage, text: str, obj: ObjectFile | None = None, section: str | None = None) -> Listing:
    """Return objdump's instructions as (mnemonic, operands, the referenced
    name and the offset into it, the relocation), with the addresses taken
    out, so code linked at two addresses compares equal; and beside each
    instruction the address pointed at by it, where objdump prints one for
    linked code.

    A relocation's offset is the position of its result relative to its
    symbol: the addend, plus, for a relocation relative to the instruction
    pointer, the bytes from the relocated field to the end of the
    instruction. An object's reference to obj+8 and the host's reference to
    the address of obj+8 therefore have the same offset."""
    result: list[Instruction] = []
    pointed: list[int | None] = []
    constants: list[tuple[str | int, int] | None] = []
    lines = _code_lines(text)
    start = obj.position(section) if obj is not None and section is not None else None
    relocated = obj.relocations.get(start[0], {}) if start is not None else {}
    # A branch to an instruction of the same listing is compared by the index
    # of its target instruction, because padding moves the bytes between them.
    index_at = {int(match.group(1), 16): index for index, (match, _following) in enumerate(lines)}
    for match, following in lines:
        line = match.group(0)
        (_, mnemonic, operands, comment_at, comment, reloc_at, reloc, reloc_symbol) = match.groups()
        operands = operands.strip()
        reference: tuple[str, int | None] = ("", None)
        points: int | None = int(comment_at, 16) if comment_at else None
        branch = BRANCH_TARGET.match(operands)
        if branch:
            operands = ""
            target = int(branch.group(1), 16)
            points = target
            reference = (("this listing", index_at[target]) if target in index_at and not reloc
                         else _named(branch.group(2)))
        elif comment:
            named, offset = _named(comment)
            if named == "_GLOBAL_OFFSET_TABLE_" and address_comment.search(line):
                # A word of the executable's own GOT, without a symbol name of
                # its own: its contents come from the relocation (got_targets).
                named, offset = "GOT@" + address_comment.search(line).group(1), 0
            reference = (named, offset)
        operands = re.sub(r"-?0x[0-9a-f]+\(%rip\)", "X(%rip)", operands)
        if reloc:
            if obj is not None:
                field = relocated.get(int(reloc_at, 16))
                if field is None:
                    raise PatchRefused([{"name": section or "object", "reason": f"the listing has a relocation at "
                                         f"{reloc_at} without a corresponding ELF symbol",
                                         "remedy": "use the matching object and its relocation table"}])
                reloc, label, addend = field
                spelling = obj.spelling(label)
            else:
                label = spelling = re.split(r"[+-]0x", reloc_symbol)[0]
                sign = re.search(r"([+-])0x([0-9a-f]+)$", reloc_symbol)
                addend = (int(sign.group(2), 16) * (-1 if sign.group(1) == "-" else 1)) if sign else 0
            name = _relocated(image, spelling)
            if reloc in PC_RELATIVE and reloc_at and following is not None:
                addend += following - int(reloc_at, 16)
            elif reloc in PC_RELATIVE and "$" not in operands:
                # The listing's last instruction: objdump does not print its
                # end, and without an immediate after the 32-bit field, the
                # field ends the instruction.
                addend += 4
            # A complete cold function and a split-out cold part both use an
            # unlikely section. The symbol table, not the section prefix,
            # identifies the function and the offset reached by the relocation.
            if obj is not None and spelling.startswith(".text."):
                named = obj.named_at(label, addend)
                if named is not None:
                    name, addend = named
            if name is not None and re.fullmatch(r"CSWTCH\.\d+", name):
                # A lookup table made by the compiler from a switch (CSWTCH.<n>)
                # is numbered per unit, so it is compared by its bytes, like any
                # constant made by the compiler.
                name = None
            reference = (name or "*", addend if name else None)
            constant = None if name else (label, addend)
            points = None
        else:
            constant = None
        if mnemonic in ("mov", "lea") and "X(%rip)" in operands and (
                mnemonic == "lea" or ((reloc or "").endswith("GOTPCRELX")
                                      and any(s.kind != "NOTYPE" for s in image.lookup(reference[0])))):
            # The linker turns a load of an address from the GOT into lea when
            # the executable defines the symbol. A load of a symbol defined by
            # a library stays a load from the GOT, in the host as in the object.
            mnemonic = "address of"
        result.append((mnemonic, operands, reference, reloc or ""))
        pointed.append(points)
        constants.append(constant if reloc else None)
    return Listing(result, pointed, constants, index_at)


# ---------------------------------------------------------------------------
# Constants referenced by a function: strings, numbers, jump tables.

@dataclasses.dataclass
class ObjectFile:
    """The parts of an object file needed to read the constants referenced by
    its code."""
    data: bytes
    sections: list[elf_file.Section]
    labels: dict[str, tuple[int, int] | None]
    # A relocation against a section symbol keeps its section index. Several
    # sections of one object can have exactly the same name.
    relocations: dict[int, dict[int, tuple[str, str | int, int]]]
    # The named objects and functions of each section, by start: (start, size,
    # name). A compiler writes a relocation against a section for a local
    # object, and such a relocation reaches the named entry that covers its
    # offset.
    named: dict[int, list[tuple[int, int, str]]] = dataclasses.field(default_factory=dict)

    def position(self, label: str | int) -> tuple[int, int] | None:
        if isinstance(label, int):
            return label, 0
        if label in self.labels and self.labels[label] is None:
            raise PatchRefused([{"name": label, "reason": "the name refers to several positions in the object",
                                 "remedy": "identify the reference by its section index and offset"}])
        return self.labels.get(label)

    def spelling(self, label: str | int) -> str:
        return self.sections[label].name if isinstance(label, int) else label

    def section_key(self, section: int) -> tuple[str, int]:
        name = self.sections[section].name
        return name, sum(s.name == name for s in self.sections[:section])

    def masked_fields(self, index: int, start: int, raw: bytearray) -> list:
        """Zero the relocated fields in these bytes and return their references."""
        fields = []
        for position, (kind, target, addend) in sorted(self.relocations.get(index, {}).items()):
            at = position - start
            if 0 <= at < len(raw):
                width = 8 if kind in ("R_X86_64_64", "R_X86_64_PC64") else 4
                if at + width > len(raw):
                    raise PatchRefused([{"name": self.sections[index].name, "reason": "a relocation extends beyond "
                                         "the bytes being compared", "remedy": "compare the complete field"}])
                raw[at:at + width] = bytes(width)
                fields.append((at, width, kind, target, addend))
        return fields

    def constant_key(self, label: str | int, offset: int) -> tuple | None:
        """Describe an unnamed constant across builds, where a section's index can change."""
        def stable(target: str | int) -> str | tuple:
            return self.section_key(target) if isinstance(target, int) else target
        value = object_constant(self, label, offset)
        if value and value[0] == "table":
            return "table", [(stable(target), addend) for target, addend in value[1]]
        if value and value[0] == "data":
            return "data", value[1], [(at, width, kind, stable(target), addend)
                                      for at, width, kind, target, addend in value[2]]
        return value

    def named_at(self, label: str | int, offset: int) -> tuple[str, int] | None:
        """Return the named object reached by a reference to label+offset, and
        the offset into it, or None."""
        location = self.position(label)
        if location is None:
            return None
        index, value = location
        at = value + offset
        for start, size, name in self.named.get(index, []):
            if not name.startswith(".L") and start <= at < start + max(size, 1):
                return name, at - start
        return None


_OBJECTS: dict[pathlib.Path, tuple[tuple[int, ...], ObjectFile]] = {}
_HOST_FILES: dict[str, bytes] = {}


def object_file(path: pathlib.Path) -> ObjectFile:
    """Return an object file's sections, their flags, its labels (local ones
    such as .LC5 included) and its relocations by section and offset. Each
    unchanged file is read once, even when many functions refer to it."""
    with path.open("rb") as stream:
        def identity() -> tuple[int, ...]:
            stat = os.fstat(stream.fileno())
            return stat.st_dev, stat.st_ino, stat.st_size, stat.st_ctime_ns, stat.st_mtime_ns
        stamp = identity()
        if (cached := _OBJECTS.get(path)) is not None and cached[0] == stamp:
            return cached[1]
        data = stream.read()
        if identity() != stamp:
            raise elf_file.MappingChanged(f"{path} changed while its object code was being read")
    sections = elf_file.sections(data)
    labels: dict[str, tuple[int, int] | None] = {}

    def record(name: str, position: tuple[int, int]) -> None:
        if labels.setdefault(name, position) != position:
            labels[name] = None

    for section in sections:
        if section.name:
            record(section.name, (section.index, 0))
    named: dict[int, list[tuple[int, int, str]]] = {}
    for symbol in elf_file.symbols(data):
        if symbol.name:
            record(symbol.name, (symbol.section, symbol.value))
            named.setdefault(symbol.section, []).append((symbol.value, symbol.size, symbol.name))
    relocations: dict[int, dict[int, tuple[str, str | int, int]]] = {}
    for relocation in elf_file.relocations(data):
        symbol = relocation.symbol
        if symbol is not None:
            label = symbol.section if symbol.kind == "SECTION" else symbol.name
            addend = relocation.addend + (symbol.value if symbol.kind == "SECTION" else 0)
            relocations.setdefault(relocation.applies_to, {})[relocation.offset] = relocation.type_name, label, addend
    result = ObjectFile(data, sections, labels, relocations, named)
    _OBJECTS[path] = stamp, result
    return result


def object_constant(obj: ObjectFile, label: str | int, offset: int) -> tuple[str, Any] | None:
    """Return the target of a reference to label+offset in an object:
    ("table", [(section, offset) reached by each entry]) for a jump table,
    whose entries are relocations relative to the table against code;
    ("string", the bytes up to and with the terminator) in a section of
    strings; ("bytes", the bytes from the reference to the end of its entry)
    in a section of merged constants, and empty bytes in a section without
    file contents; and ("data", the bytes up to the next named object of the
    section, the relocated fields) for other data, with each relocated field
    zeroed in the bytes. Return None when the label does not belong to the
    object."""
    location = obj.position(label)
    if location is None:
        return None
    index, value = location
    section = obj.sections[index]
    at = value + offset
    relocated = obj.relocations.get(index, {})
    if relocated.get(at, ("",))[0] == "R_X86_64_PC32" and obj.spelling(relocated[at][1]).startswith(".text"):
        entries = []
        position = at
        while relocated.get(position, ("",))[0] == "R_X86_64_PC32" and obj.spelling(relocated[position][1]).startswith(".text"):
            _kind, target, addend = relocated[position]
            # An entry holds target - table, so the relocation's addend is the
            # target's offset plus the entry's distance from the table's start.
            entries.append((target, addend - (position - at)))
            position += 4
        return ("table", entries)
    if section.type == elf_file.SHT_NOBITS:
        return ("bytes", b"")
    start = section.offset + at
    end = section.offset + section.size
    if section.flags & elf_file.SHF_STRINGS:
        # The string runs up to and with its terminator, a zero character of
        # the section's character width (2 for the UTF-16 text of a
        # QStringLiteral).
        return ("string", _terminated(obj.data[start:end], max(section.entry_size, 1)))
    if section.flags & elf_file.SHF_MERGE and section.entry_size:
        # The bytes run from the referenced position to the end of its entry:
        # an access into the second half of a 16-byte constant reads only that
        # half, and the linker may merge entries differently around it.
        return ("bytes", obj.data[start:start + section.entry_size - at % section.entry_size])
    # Other data does not have a name that bounds it, so the bytes run up to
    # the next named object of the section. Each relocated field is zeroed in
    # the bytes and compared by its target.
    following = [first for first, _size, name in obj.named.get(index, []) if first > at and not name.startswith(".L")]
    stop = section.offset + min(following) if following else end
    raw = bytearray(obj.data[start:stop])
    fields = obj.masked_fields(index, at, raw)
    return ("data", bytes(raw), fields)


def host_relocations(image: HostImage) -> dict[int, tuple[str, Any]]:
    """Return the executable's dynamic relocations, keyed by the relocated
    word: a relative relocation as ("address", its link-time target address),
    and an absolute or GOT relocation as ("symbol", the name of its
    symbol)."""
    key = "relocations:" + str(image.binary)
    if key not in _GOT_TARGETS:
        found: dict[int, tuple[str, Any]] = {}
        for relocation in elf_file.relocations(elf_file.read(image.binary)):
            if relocation.type_name in ("R_X86_64_RELATIVE", "R_X86_64_RELATIVE64"):
                found[relocation.offset] = ("address", relocation.addend)
            elif relocation.type_name in ("R_X86_64_GLOB_DAT", "R_X86_64_64") and relocation.symbol_name:
                found[relocation.offset] = ("symbol", relocation.symbol_name)
        _GOT_TARGETS[key] = found     # type: ignore[assignment]
    return _GOT_TARGETS[key]          # type: ignore[return-value]


def same_data(image: HostImage, obj: ObjectFile, at: int, raw: bytes,
              fields: list[tuple[int, int, str, str | int, int]]) -> bool:
    """Return whether the host's file contains, at the link-time address `at`,
    the same data as the object: the same bytes outside the relocated fields,
    and each field relocated to the same place (the object's target, a named
    object or a constant, at the address given by the host's relocation)."""
    held = host_bytes(image, at, len(raw))
    if held is None:
        return False
    plain = bytearray(held)
    for offset, width, _kind, _target, _addend in fields:
        plain[offset:offset + width] = bytes(width)
    if bytes(plain) != raw:
        return False
    relocations = host_relocations(image)
    for offset, width, kind, target, addend in fields:
        if width != 8 or kind != "R_X86_64_64":
            return False      # this function does not read a relative field in data
        found = relocations.get(at + offset)
        if found is None:
            return False
        named = (target, addend) if isinstance(target, str) and not target.startswith(".") else obj.named_at(target, addend)
        if found[0] == "symbol":
            if named is None or found[1] != named[0] or named[1] != 0:
                return False
            continue
        if named is not None and image.lookup(named[0]):
            if found[1] not in {s.address + named[1] for s in image.lookup(named[0])}:
                return False
            continue
        constant = object_constant(obj, target, addend)
        if constant is None or constant[0] != "string" or host_string(
                image, found[1], _string_width(obj, (target, addend))) != constant[1]:
            return False
    return True


def _string_width(obj: ObjectFile, label: tuple[str | int, int]) -> int:
    """Return the character width of the strings in a label's section."""
    index = (obj.position(label[0]) or (None, 0))[0]
    return max(obj.sections[index].entry_size, 1) if index is not None else 1


def host_bytes(image: HostImage, address: int, length: int) -> bytes | None:
    """Return `length` bytes of the executable's file at a link-time address,
    or None when the address is outside every section with file contents."""
    key = str(image.binary)
    if key not in _HOST_FILES:
        _HOST_FILES[key] = elf_file.read(image.binary)
    data = _HOST_FILES[key]
    for section in elf_file.sections(data):
        if section.type != 8 and section.address and section.address <= address < section.address + section.size:
            start = section.offset + address - section.address
            return data[start:start + length]
    return None


def _terminated(data: bytes, width: int) -> bytes:
    """Return `data` up to and with its first zero character of `width`
    bytes."""
    for at in range(0, len(data) - width + 1, width):
        if data[at:at + width] == bytes(width):
            return data[:at + width]
    return data


def host_string(image: HostImage, address: int, width: int = 1) -> bytes | None:
    found = host_bytes(image, address, 1 << 16)
    return None if found is None else _terminated(found, width)


def _instructions(image: HostImage, text: str) -> list[Instruction]:
    """Return only the instructions from _parse; two objects are compared by
    these."""
    return _parse(image, text)[0]


def text_section(name: str) -> str:
    """Return the section that holds a function's code under
    -ffunction-sections: .text.<name>, or .text.unlikely.<name> for a cold part
    (name.cold)."""
    return f".text.unlikely.{name[:-5]}" if name.endswith(".cold") else f".text.{name}"


def compare_code(image: HostImage, host_text: str, object_text: str, what: str,
                 object_path: pathlib.Path | None = None) -> str | None:
    """Return how an object's code (objdump -d -r of its section) differs from
    the host's code (objdump -d of the linked range), or None when every
    instruction is the same and refers to the same place.

    A reference is the same when the host's instruction points at the target
    of the object's relocation in the host (its symbol's address plus the
    relocation's offset), wherever the host has that symbol. Where the host
    does not have the symbol (a library's symbol, reached through the GOT),
    the names and offsets are compared. A host instruction that reads a word
    of its own GOT is the same as the object's GOT relocation when the word
    holds that symbol. A branch inside the function must reach the same
    instruction.

    A constant made by the compiler does not have a distinguishing name, so it
    is compared by its contents, read from the object (object_path) and from
    the executable's file: a string or a number by its bytes, wherever each
    build put it, and a jump table by the instruction reached by each entry,
    as a local branch is. Without object_path, such a reference is not
    compared."""
    obj = object_file(object_path) if object_path is not None else None
    mine = _listing(image, object_text, obj, what)
    host = _listing(image, host_text)
    ours, theirs, pointed = mine.instructions, host.instructions, host.pointed
    if not ours:
        return f"the rebuilt object has no {what}"
    if any(item[3] in ("R_X86_64_TLSGD", "R_X86_64_TLSLD") for item in ours):
        # The linker rewrites these TLS sequences into fewer instructions, so
        # they are not compared.
        return None

    def same_place(a: str, b: str) -> bool:
        # objdump labels an address with one of its names, such as one of a
        # destructor's variants, so two names are the same place when their
        # symbols share an address.
        return bool({s.address for s in image.lookup(a)} & {s.address for s in image.lookup(b)})

    def same_constant(index: int) -> bool:
        if obj is None:
            return True
        constant = mine.constants[index] if index < len(mine.constants) else None
        at = pointed[index]
        if constant is None or at is None:
            return False
        # A local object reached by the relocation through its section is the
        # same when the host points at that object's address plus the offset.
        named = obj.named_at(*constant)
        if named is not None and image.lookup(named[0]):
            return at in {s.address + named[1] for s in image.lookup(named[0])}
        found = object_constant(obj, *constant)
        if found is None:
            return False
        kind, value = found[0], found[1]
        if kind == "string":
            return host_string(image, at, _string_width(obj, constant)) == value
        if kind == "bytes":
            return host_bytes(image, at, len(value)) == value if value else True
        if kind == "data":
            return same_data(image, obj, at, value, found[2])
        for number, (section, offset) in enumerate(value):
            raw = host_bytes(image, at + 4 * number, 4)
            if raw is None:
                return False
            target = at + int.from_bytes(raw, "little", signed=True)
            if obj.spelling(section) == what:
                if mine.index_at.get(offset) is None or host.index_at.get(target) != mine.index_at.get(offset):
                    return False
            else:
                name = _relocated(image, obj.spelling(section))
                if name is None or target not in {s.address + offset for s in image.lookup(name)}:
                    return False
        return True

    def agree(index: int, a: Instruction, b: Instruction) -> bool:
        (name_a, offset_a), (name_b, offset_b) = a[2], b[2]
        if name_b == "*":
            return same_constant(index)
        if name_a == "this listing" or name_b == "this listing":
            return a[2] == b[2]
        if name_a.startswith("GOT@"):
            held = got_targets(image).get(int(name_a[4:], 16), set())
            return "GOTPCREL" in b[3] and (offset_b or 0) == 0 and (
                name_b in held or any(same_place(name, name_b) for name in held))
        places = {s.address for s in image.lookup(name_b)}
        if pointed[index] is not None and places:
            return pointed[index] in {address + (offset_b or 0) for address in places}
        if not name_a and not name_b:
            return True
        return (name_a == name_b or same_place(name_a, name_b)) and (offset_a or 0) == (offset_b or 0)

    for index, (a, b) in enumerate(zip(theirs, ours)):
        if b[3] == "R_X86_64_GOTTPOFF" and a[0] == "mov" \
                and a[1].split(",")[-1] == b[1].split(",")[-1]:
            # The linker turns a load of a thread-local's offset into the offset.
            continue
        if a[0] != b[0] or a[1] != b[1] or not agree(index, a, b):
            def show(item: Instruction) -> str:
                return " ".join(part for part in (item[0], item[1], item[2][0],
                                                  f"+{item[2][1]:#x}" if item[2][1] else "") if part)
            return (f"instruction {index} is '{show(a)}' in the host and '{show(b)}' "
                    "when rebuilt")
    if len(theirs) != len(ours):
        return f"the host has {len(theirs)} instructions and the rebuilt code {len(ours)}"
    return None


def compare_objects(image: HostImage, base_text: str, tree_text: str, base_object: pathlib.Path,
                    tree_object: pathlib.Path, base_section: str, tree_section: str) -> str | None:
    """Return how one function compiled in two objects (the delivery's base
    and tree) differs, or None when every instruction is the same with the
    same references and offsets, and every constant made by the compiler has
    the same contents: a string or a number the same bytes, and a jump table
    entries that reach the same instructions."""
    base_file, tree_file = object_file(base_object), object_file(tree_object)
    base = _listing(image, base_text, base_file, base_section)
    tree = _listing(image, tree_text, tree_file, tree_section)
    if base.instructions != tree.instructions:
        for index, (a, b) in enumerate(zip(base.instructions, tree.instructions)):
            if a != b:
                return f"instruction {index} is {a} in the base and {b} in the tree"
        return f"the base has {len(base.instructions)} instructions and the tree {len(tree.instructions)}"
    for index, (a, b) in enumerate(zip(base.constants, tree.constants)):
        if a is None and b is None:
            continue
        left_named = base_file.named_at(*a) if a else None
        right_named = tree_file.named_at(*b) if b else None
        if left_named is not None or right_named is not None:
            if left_named != right_named:
                return f"instruction {index} reaches {left_named} in the base and {right_named} in the tree"
            continue
        left = object_constant(base_file, *a) if a else None
        right = object_constant(tree_file, *b) if b else None
        if left is None or right is None or left[0] != right[0]:
            return f"instruction {index} refers to {a} in the base and {b} in the tree"
        if left[0] == "table":
            def table_targets(obj: ObjectFile, listing: Listing, section: str, entries: list) -> list:
                return [listing.index_at.get(o) if obj.spelling(s) == section else
                        (obj.section_key(s) if isinstance(s, int) else s, o) for s, o in entries]
            reach_a = table_targets(base_file, base, base_section, left[1])
            reach_b = table_targets(tree_file, tree, tree_section, right[1])
            if reach_a != reach_b:
                return f"the jump table at instruction {index} reaches other instructions in the tree"
        elif left[0] == "data":
            def reached(obj: ObjectFile, fields: list) -> list:
                result = []
                for offset, width, kind, target, addend in fields:
                    named = (target, addend) if isinstance(target, str) and not target.startswith(".") else obj.named_at(target, addend)
                    result.append((offset, width, kind, named if named is not None
                                   else obj.constant_key(target, addend)))
                return result
            if left[1] != right[1] or reached(base_file, left[2]) != reached(tree_file, right[2]):
                return f"the data instruction {index} refers to differs between the base and the tree"
        elif left[1] != right[1]:
            return f"the constant at instruction {index} is {left[1]!r} in the base and {right[1]!r} in the tree"
    return None


def reproduction_difference(image: HostImage, member: HostSymbol,
                            unit_object: pathlib.Path, section: str | None = None) -> str | None:
    """Return how the code for `member` in `unit_object` differs from the
    host's copy of it, or None when every instruction is the same and refers
    to the same place (compare_code). unit_object was compiled with the
    build's own context from the unchanged unit, so a difference means that
    the source or the context differs from the ones used to build the host.
    `section` is the object's section that holds the code. By default it is
    the section that -ffunction-sections named after the function, and an
    alias (a destructor's D1 of its D2) is in its target's section."""
    section = section or text_section(member.name)
    built = subprocess.run(["objdump", "-d", "-r", "-w", "--no-show-raw-insn", "-j", section,
                            str(unit_object)], capture_output=True, text=True, check=False)
    host = subprocess.run(["objdump", "-d", "-w", "--no-show-raw-insn",
                           f"--start-address={member.address:#x}",
                           f"--stop-address={member.address + member.size:#x}",
                           str(image.binary)], capture_output=True, text=True, check=False)
    return compare_code(image, host.stdout, built.stdout, section, unit_object)


# ---------------------------------------------------------------------------
# Where the module goes.

def host_layout(pid: int) -> tuple[int, int, list[tuple[int, int]]]:
    """Return the executable's lowest and highest mapped address in the
    process, and every mapping of the process."""
    exe = pathlib.Path(f"/proc/{pid}/exe")
    running = exe.stat()
    device = os.major(running.st_dev), os.minor(running.st_dev)
    mappings = []
    low = high = None
    for line in pathlib.Path(f"/proc/{pid}/maps").read_text().splitlines():
        parts = line.split(maxsplit=5)
        start, end = (int(value, 16) for value in parts[0].split("-"))
        mappings.append((start, end))
        if int(parts[4]) == running.st_ino and tuple(int(n, 16) for n in parts[3].split(":")) == device:
            low = start if low is None else min(low, start)
            high = end if high is None else max(high, end)
    if low is None or high is None:
        raise PatchRefused([{"name": str(exe), "reason": "the executable is not mapped in the "
                             "process", "remedy": "give the process running it"}])
    return low, high, mappings


def choose_module_base(pid: int) -> tuple[int, int]:
    """Return the host's base and an address below it with MODULE_RESERVE
    bytes free."""
    low, high, mappings = host_layout(pid)
    candidate = (low - MODULE_RESERVE - (1 << 20)) & ~0xFFFF
    while candidate > 0 and high - candidate < (1 << 31) - (1 << 24):
        end = candidate + MODULE_RESERVE
        if all(e <= candidate or s >= end for s, e in mappings):
            return low, candidate
        candidate -= MODULE_RESERVE
    raise PatchRefused([{"name": "module", "reason": "there is no free range within reach of the "
                         "executable's code", "remedy": "free address space below the "
                         "executable"}])


# ---------------------------------------------------------------------------
# Building and binding.

@dataclasses.dataclass
class Plan:
    target: str
    change: Change
    found: InlineSet
    module: pathlib.Path
    module_base: int
    host_base: int
    pid: int
    bindings: list[Binding]
    units: list[dict[str, Any]]
    inlined_into: dict[str, list[str]]

    def to_json(self) -> dict[str, Any]:
        return {
            "target": self.target,
            "change": dataclasses.asdict(self.change),
            "set": self.found.to_json(),
            "module": str(self.module),
            "moduleBase": f"{self.module_base:#x}",
            "hostBase": f"{self.host_base:#x}",
            "pid": self.pid,
            "bindings": [b.to_json() for b in self.bindings],
            "units": self.units,
            "rebuiltWithChangeInlined": self.inlined_into,
        }


def run_command(command: list[str], cwd: pathlib.Path) -> None:
    """Run a build step (a preprocessor, compiler or assembler run) as
    background work (cpu_weight), and raise BuildOracleError with its errors
    when it fails."""
    result = run_in_background(command, cwd=cwd, capture_output=True, text=True, check=False)
    if result.returncode != 0:
        raise BuildOracleError(f"{shlex.join(command[:3])} ... failed:\n{result.stderr[-4000:]}")


def build_patch(client: Any, *, target: str, change: Change, workdir: pathlib.Path,
                build_dir: pathlib.Path, check_entries: bool = True) -> Plan:
    """Compute the set for `target` in the host connected to `client`, rebuild
    it with the change from the build in `build_dir`, and link the module,
    without changing the host. The core first reports whether it would
    redirect every entry member (patch.check), so a set refused by the core is
    refused before anything is compiled. With check_entries false, that check
    is left to binding."""
    image, graph, _manifest, hello = host_evidence(client)
    pid = int(hello["pid"])
    exe = pathlib.Path(f"/proc/{pid}/exe")
    build = build_dir
    found = compute_set(image, graph, target)
    if check_entries:
        found.refusals.extend(entry_refusals(client, found.members))
    if not found.ok:
        raise PatchRefused([r.to_json() for r in found.refusals])
    if not found.entries():
        raise PatchRefused([{"name": target, "reason": "the core does not redirect the entry of any "
                             "member of the set, so the rebuilt code is not reached",
                             "remedy": "patch a function that calls it"}])
    if found.location is None:
        raise PatchRefused([{"name": target, "reason": "the build did not record where it is "
                             "defined", "remedy": "build with PATCH_READY"}])

    host_base, module_base = choose_module_base(pid)
    entries = load_database(build / "compile_commands.json")
    workdir.mkdir(parents=True, exist_ok=True)
    member_symbols = {m.name: f"__qtra_member_{i}" for i, m in enumerate(found.members)}

    sources: list[pathlib.Path] = []
    units: list[dict[str, Any]] = []
    # Local members inlined into every caller by a changed unit: they are
    # built and bound without a body of their own.
    inlined_everywhere: set[str] = set()
    bindings: dict[str, Binding] = {}
    inlined_into: dict[str, list[str]] = {}
    refusals: list[dict[str, str]] = []
    context = None
    for unit_index, output in enumerate(found.objects()):
        entry = entry_for_output(entries, output)
        context = context or entry
        stem = workdir / f"unit{unit_index}"
        preprocessed = stem.with_suffix(".ii")
        run_command(derive_unit_command(entry, "preprocess", preprocessed), entry.directory)
        text = preprocessed.read_text(errors="surrogateescape")
        holders = [m for m in found.members if m.object == output]
        # The unit is also compiled unchanged, the way the build compiled it,
        # beside the changed one, to show that the context still produces the
        # host's code.
        unchanged = stem.with_suffix(".unchanged.o")
        reproduce = subprocess.Popen(
            background_command(derive_unit_command(entry, "compile", unchanged, source=preprocessed,
                                                   extra=["-ffunction-sections", "-fdata-sections", "-g0"])),
            cwd=entry.directory, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            text = insert_change(text, found.location, target, change.statement(0, target))
            changed = True
        except LookupError:
            changed = False
            if any("copy" in m.reason or m.name == target for m in holders):
                raise PatchRefused([{"name": target, "reason": "the rebuilt unit "
                                     f"{entry.file.name} does not have a body of it at "
                                     f"{found.location[0]}:{found.location[1]}",
                                     "remedy": "the source changed since the host was built; "
                                               "rebuild the patch against the host's own "
                                               "sources"}])
        assembly_path = stem.with_suffix(".s")
        changed_unit = stem.with_suffix(".changed.ii")
        changed_unit.write_text(PRELUDE + text, errors="surrogateescape")
        command = derive_unit_command(entry, "assemble", assembly_path, source=changed_unit,
                                      extra=REBUILD_OPTIONS + ["-dumpdir", f"{stem}."])
        try:
            run_command(command, entry.directory)
        finally:
            _, errors = reproduce.communicate()
        if reproduce.returncode != 0:
            raise BuildOracleError(f"compiling {entry.file.name} unchanged failed:\n"
                                   f"{errors[-4000:]}")
        for member in holders:
            difference = reproduction_difference(image, member.symbol, unchanged)
            if difference is not None:
                refusals.append({
                    "name": member.name,
                    "reason": f"compiling {entry.file.name} with the build's context does "
                              f"not reproduce it as the host has it: {difference}",
                    "remedy": "the source or the compile context changed since the host was "
                              "built, so a rebuilt copy would not be this function's own "
                              "code; build the patch from the tree the host was built from"})
        assembly = assembly_path.read_text()

        unit = AssemblyUnit(assembly)
        extractor = Extractor(unit, image, entry.file.name, member_symbols, module_base,
                              host_base)
        for member in holders:
            if extractor.take_member(member.name):
                continue
            # A local member rebuilt by the set is reached only through its
            # callers, and those callers are members of the same unit and are
            # rebuilt with it. When the changed unit inlines the member into
            # every one of them (GCC may stop making an .isra or .constprop
            # clone once the change makes the target bigger), those callers
            # hold its code, and it does not need a body of its own.
            if member.role == "rebuilt" and member.symbol.local:
                inlined_everywhere.add(member.name)
                continue
            refusals.append({"name": member.name, "reason": f"rebuilding "
                             f"{entry.file.name} did not produce it out of line",
                             "remedy": "the rebuilt unit inlined it everywhere; mark it "
                                       "used or noinline in the source"})
        extractor.run()
        refusals.extend(extractor.refusals)
        extracted = stem.with_suffix(".members.s")
        extracted.write_text(extractor.assembly())
        sources.append(extracted)
        for binding in extractor.bindings.values():
            bindings.setdefault(binding.symbol, binding)
        # Record, for each member, the functions inlined into it by the rebuilt
        # unit. When the target, or a function that held a copy of it, is among
        # them, the change is in the member's own code; a member without such
        # a function calls the module's copy of the target.
        carriers = {target, *found.dropped}
        for dump in sorted(workdir.glob(f"unit{unit_index}.unit{unit_index}.changed.*ipa-clones")):
            for line in dump.read_text(errors="replace").splitlines():
                parts = line.split(";")
                if (len(parts) > 6 and parts[0] == "Callgraph clone"
                        and parts[-1] == "inlining to" and parts[1] in carriers
                        and parts[6] in member_symbols):
                    held = inlined_into.setdefault(parts[6], [])
                    if parts[1] not in held:
                        held.append(parts[1])
        units.append({"object": output, "source": str(entry.file), "changed": changed,
                      "members": [m.name for m in holders],
                      "inlinedEverywhere": sorted(m.name for m in holders if m.name in inlined_everywhere),
                      "reproducedFromTheBuildContext": [
                          m.name for m in holders
                          if not any(r["name"] == m.name for r in refusals)],
                      "assemble": shlex.join(command)})
    if refusals:
        raise PatchRefused(refusals)

    table = workdir / "inline_patch_table.h"
    ranges = sum(s.read_text().count(".Lqtra_s") for s in sources) // 2
    lines = [
        f'#define QTRA_INLINE_TARGET "{target}"',
        f"#define QTRA_INLINE_MODULE_BASE {module_base:#x}ULL",
        f"#define QTRA_INLINE_RANGE_COUNT {max(ranges, 1)}",
        "#define QTRA_INLINE_MEMBERS(X) \\",
    ]
    for member in found.members:
        if member.name in inlined_everywhere:
            continue
        entry_flag = "true" if member.role == "entry" else "false"
        lines.append(f'    X("{member.name}", {host_base + member.symbol.address:#x}ULL, '
                     f"{entry_flag}, {member_symbols[member.name]}) \\")
    lines.append("")
    lines.append(f'#define QTRA_INLINE_PROBES(X) X("{change.kind}", '
                 f"{c_string(change.message)})")
    table.write_text("\n".join(lines) + "\n")

    module = workdir / f"inline_patch_{os.getpid()}_{pid}.so"
    assert context is not None
    # The rebuilt code goes to the linker as objects, so the interface record
    # written by the oracle's module build covers only the headers of the shell
    # source (src/agent/inline_patch_module.cpp). A host admits the module by
    # that record.
    objects = []
    for extracted in sources:
        built = extracted.with_suffix(".o")
        run_command([context.arguments[0], "-c", str(extracted), "-o", str(built)],
                    context.directory)
        objects.append(built)
    extra = ["-include", str(table), "-fvisibility=hidden",
             f"-Wl,-Ttext-segment={module_base:#x}", "-Wl,-z,max-page-size=4096",
             *(f"-Wl,{built}" for built in objects)]
    record = compile_module(MODULE_SOURCE, build / "compile_commands.json",
                            context=str(context.output), output=module, extra=extra,
                            host_binary=exe, respect_access_control=True)
    check_module_layout(module, module_base, host_base)
    units.append({"module": record.get("shell")})
    return Plan(target, change, found, module, module_base, host_base, pid,
                sorted(bindings.values(), key=lambda b: (b.to, b.kind, b.symbol)), units,
                inlined_into)


def check_module_layout(module: pathlib.Path, base: int, host_base: int) -> None:
    loads = [header for header in elf_file.program_headers(elf_file.read(module))
             if header.type == elf_file.PT_LOAD]
    low = min((header.address for header in loads), default=None)
    high = max((header.address + header.memory_size for header in loads), default=None)
    if low != base or high is None or high > host_base or high - base > MODULE_RESERVE:
        raise PatchRefused([{"name": str(module), "reason": f"linked at {low:#x}..{high:#x}, "
                             f"outside the range kept for it below {host_base:#x}",
                             "remedy": "a smaller change, or a larger MODULE_RESERVE"}])


def run_module(client: Any, module_id: str, request: dict[str, Any],
               timeout: float = 30) -> dict[str, Any]:
    """Run the request on the module under the executor chosen by agentctl's
    rule (run_generation): the executor declared in its descriptor, else the
    executor of its own last run. When neither exists, the request does not
    name an executor, and the host decides. The client has to be subscribed to
    operation events."""
    from agentctl import loaded_snippet_modules, run_generation  # noqa: PLC0415
    module = next((m for m in loaded_snippet_modules(client) if str(m.get("id")) == str(module_id)), None)
    ran = run_generation(client, module_id, module, None, None, request, timeout)
    data = (ran.get("finished") or {}).get("data") or {}
    if data.get("outcome") != "completed":
        raise RuntimeError(f"the module failed: {data}")
    return data["result"]


def bind(client: Any, plan: Plan) -> tuple[str, dict[str, Any]]:
    """Load the module and bind the set; return the module id and the module's
    report."""
    loaded = client.request("snippet.load", {"path": str(plan.module)})
    module_id = str(loaded["moduleId"])
    return module_id, run_module(client, module_id, {"action": "bind"})


def unbind(client: Any, module_id: str) -> dict[str, Any]:
    return run_module(client, module_id, {"action": "unbind"})


def status(client: Any, module_id: str) -> dict[str, Any]:
    return run_module(client, module_id, {"action": "status"})


if __name__ == "__main__":
    # agentctl provides the command line for this module.
    print("inline_patch.py is a library. The command is: python3 tools/agentctl.py patch "
          "--inline <symbol> (--printf FORMAT [--arg EXPR]... | --counter | --timer)",
          file=sys.stderr)
    raise SystemExit(2)
