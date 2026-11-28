"""Read class layouts and the evidence for variable lifetimes from a delivery's object file."""
from __future__ import annotations

import dataclasses
import io
import pathlib
import re
import struct
from contextlib import contextmanager
from enum import Enum, auto
from typing import Any, Iterator

from elftools.common.exceptions import DWARFError, ELFError
from elftools.common.utils import struct_parse
from elftools.dwarf.die import DIE
from elftools.dwarf.dwarf_expr import DWARFExprParser
from elftools.dwarf.enums import ENUM_DW_ATE
from elftools.dwarf.locationlists import LocationEntry, LocationExpr, LocationParser

import elf_file
from cxx_symbols import demangle
from inline_patch import PatchRefused


@dataclasses.dataclass
class Layout:
    name: str
    size: int | None
    # A member's byte offset, or the vtable slot that locates a virtual base.
    members: list[tuple[str, int | str | None, str]]
    # A DWARF 2/3 bit offset is relative to a storage unit, not to the object.
    bit_fields: dict[int, dict[str, str]] = dataclasses.field(default_factory=dict)
    alignment: int | None = None
    dependencies: set[str] | None = None
    incomplete: tuple[str, ...] = ()
    unit_local: bool = False


@dataclasses.dataclass
class LocalEvidence:
    """Types held by each concrete function and by storage that can outlive a call."""
    functions: dict[str, list[tuple[str, set[str] | None]]] = dataclasses.field(default_factory=dict)
    statics: list[tuple[str, set[str] | None]] = dataclasses.field(default_factory=list)
    opaque_parameters: set[str] = dataclasses.field(default_factory=set)
    unowned: bool = False
    uncertain_storage: list[tuple[str, set[str] | None, str]] = dataclasses.field(default_factory=list)

    def extend(self, other: LocalEvidence) -> None:
        for name, values in other.functions.items():
            self.functions.setdefault(name, []).extend(values)
        self.statics.extend(other.statics)
        self.uncertain_storage.extend(other.uncertain_storage)
        self.opaque_parameters.update(other.opaque_parameters)
        self.unowned |= other.unowned


class IncompleteDWARF(ValueError):
    """The file does not identify a type, a definition or a location unambiguously."""


@contextmanager
def _reading(obj: pathlib.Path) -> Iterator[None]:
    # DIEs, references and location lists are read lazily, after the ELF has opened.
    try:
        yield
    except (elf_file.ElfError, DWARFError, ELFError, OSError, ValueError, LookupError, ArithmeticError,
            AttributeError, TypeError, NotImplementedError, RecursionError, AssertionError, struct.error) as exc:
        detail = str(exc) or type(exc).__name__
        raise PatchRefused([{"name": str(obj), "reason": f"could not read the layout evidence: {detail}",
                             "remedy": "supply an intact object with complete DWARF from this unit; compile the "
                                       "layout evidence with LAYOUT_OPTIONS, including -gno-split-dwarf"}]) from exc


_CLASSES = {"DW_TAG_structure_type", "DW_TAG_class_type", "DW_TAG_union_type"}
_LAYOUTS = _CLASSES | {"DW_TAG_enumeration_type"}
_QUALIFIERS = {"DW_TAG_const_type": "const ", "DW_TAG_volatile_type": "volatile ",
               "DW_TAG_restrict_type": "restrict ", "DW_TAG_atomic_type": "atomic "}
_INDIRECT = {"DW_TAG_pointer_type": "*", "DW_TAG_reference_type": "&", "DW_TAG_rvalue_reference_type": "&&"}
_WRAPPED = _QUALIFIERS.keys() | _INDIRECT.keys()
_INHERITED = ("DW_AT_specification", "DW_AT_abstract_origin")


class _Place(Enum):
    MEMORY = auto()    # A fixed address in the image or in a thread's storage.
    FRAME = auto()     # An address in this invocation's frame.
    REGISTER = auto()  # A register can also hold a namespace-scope register variable.
    UNDEFINED = auto()  # An empty description: the compiler did not keep this part.
    VALUE = auto()     # Describes the value, not the variable's storage.
    UNKNOWN = auto()


# Some pyelftools releases do not parse these operations. The first three take
# one ULEB128 operand; DW_OP_GNU_uninit takes none and only marks the value as
# uninitialized. Decode only these operations here; other instructions and
# their boundaries are read by DWARFExprParser.
_INDEX_OPERATIONS = {0xa2: "DW_OP_constx", 0xfb: "DW_OP_GNU_addr_index", 0xfc: "DW_OP_GNU_const_index"}
_MARKER_OPERATIONS = {0xf0: "DW_OP_GNU_uninit"}
_ADDRESS_OPS = {"DW_OP_addr", "DW_OP_addrx", "DW_OP_GNU_addr_index"}
_TLS_OPS = {"DW_OP_form_tls_address", "DW_OP_GNU_push_tls_address"}
_VALUE_OPS = {"DW_OP_stack_value", "DW_OP_implicit_value", "DW_OP_implicit_pointer", "DW_OP_GNU_implicit_pointer"}
_CONSTANT_OPS = {"DW_OP_const1u", "DW_OP_const1s", "DW_OP_const2u", "DW_OP_const2s",
                 "DW_OP_const4u", "DW_OP_const4s", "DW_OP_const8u", "DW_OP_const8s",
                 "DW_OP_constu", "DW_OP_consts", "DW_OP_constx", "DW_OP_GNU_const_index"}
_PIECES = {"DW_OP_piece", "DW_OP_bit_piece"}
_BRANCHES = {"DW_OP_bra", "DW_OP_skip"}
# Operations that read a register, the frame or a value at the function's entry.
_REGISTER_OPS = {"DW_OP_fbreg", "DW_OP_call_frame_cfa", "DW_OP_regx", "DW_OP_bregx", "DW_OP_entry_value",
                 "DW_OP_GNU_entry_value", "DW_OP_regval_type", "DW_OP_GNU_regval_type", "DW_OP_GNU_parameter_ref"}


@dataclasses.dataclass(frozen=True)
class _Op:
    name: str
    args: tuple[Any, ...]
    offset: int = 0  # the operation's first byte in the expression


class _Expressions:
    def __init__(self, unit: Any):
        self.parser = DWARFExprParser(unit.structs)
        self.uleb = unit.structs.Dwarf_uleb128("index")

    def parse(self, raw: bytes) -> list[_Op]:
        def ordinary(data: bytes, base: int = 0) -> list[_Op]:
            return [_Op(op.op_name, tuple(op.args), base + op.offset) for op in self.parser.parse_expr(data)]

        try:
            return ordinary(raw)
        except KeyError:
            pass
        found = []
        start = 0
        for index, byte in enumerate(raw):
            if index < start or byte not in _INDEX_OPERATIONS.keys() | _MARKER_OPERATIONS.keys():
                continue
            # A byte with this value can also occur inside another instruction's
            # operands. Consume it only after a sequence of complete instructions.
            try:
                prefix = ordinary(raw[start:index], start)
            except (ELFError, KeyError):
                continue
            found.extend(prefix)
            if byte in _MARKER_OPERATIONS:
                found.append(_Op(_MARKER_OPERATIONS[byte], (), index))
                start = index + 1
                continue
            operand = io.BytesIO(raw[index + 1:])
            value = struct_parse(self.uleb, operand)
            found.append(_Op(_INDEX_OPERATIONS[byte], (value,), index))
            start = index + 1 + operand.tell()
        found.extend(ordinary(raw[start:], start))
        return found


def _piece(ops: list[_Op]) -> _Place:
    """An address at the end denotes memory. With DW_OP_stack_value it denotes the value itself."""
    if not ops or any(op.name in _BRANCHES for op in ops):
        return _Place.UNKNOWN
    names = [op.name for op in ops if op.name not in ("DW_OP_nop", "DW_OP_GNU_uninit")]
    if not names:
        return _Place.UNKNOWN
    if names[-1] in _VALUE_OPS:
        return _Place.VALUE
    if names[-1] in _TLS_OPS:
        return _Place.MEMORY
    # Adding a constant to an address preserves the kind of address. A
    # dereference or a register-relative address need not be in the same storage.
    while names and names[-1] == "DW_OP_plus_uconst":
        names.pop()
    if len(names) == 1:
        op = names[0]
        constant = op.startswith("DW_OP_lit") or op in _CONSTANT_OPS
        if constant or op in _ADDRESS_OPS or op in _TLS_OPS:
            return _Place.MEMORY
        if op in ("DW_OP_fbreg", "DW_OP_call_frame_cfa"):
            return _Place.FRAME
        if op == "DW_OP_regx" or op.removeprefix("DW_OP_reg").isdecimal():
            return _Place.REGISTER
    return _Place.UNKNOWN


def _reads_register(op: _Op) -> bool:
    return (op.name in _REGISTER_OPS or op.name.removeprefix("DW_OP_reg").isdecimal()
            or op.name.removeprefix("DW_OP_breg").isdecimal())


def _variable_names(demangled: str) -> set[str]:
    """The source names that a demangled object or TLS symbol can belong to:
    its last scope component without ABI tags, each name bound by a
    structured binding declaration, whose hidden object is spelled "[a, b]",
    and the name of a C function's static variable, which GCC spells "name.N"."""
    last = re.sub(r"\[abi:[^\]]*\]", "", demangled).rsplit("::", 1)[-1].strip()
    if last.startswith("[") and last.endswith("]"):
        return {part.strip() for part in last[1:-1].split(",")} | {last}
    if "::" not in demangled and (c := re.fullmatch(r"([^.]+)\.\d+", demangled)):
        return {last, c.group(1)}
    return {last}


def _without_template_arguments(name: str) -> str | None:
    """A qualified name without its template argument lists and ABI tags, or
    None when its angle brackets do not balance."""
    name = re.sub(r"\[abi:[^\]]*\]", "", name)
    kept = []
    depth = 0
    for char in name:
        if char == "<":
            depth += 1
        elif char == ">":
            depth -= 1
            if depth < 0:
                return None
        elif depth == 0 and not char.isspace():
            kept.append(char)
    return "".join(kept) if depth == 0 else None


def _template_argument_count(name: str) -> int | None:
    """The number of template arguments in the first argument list of a
    name that GCC wrote, or None when its brackets do not balance."""
    count = depth = 0
    for char in name[name.index("<"):]:
        if char in "<([":
            depth += 1
            if depth == 1:
                count = 1
        elif char in ">)]":
            depth -= 1
            if depth == 0:
                return count if name[name.index("<") + 1:].strip()[:1] != ">" else 0
        elif char == "," and depth == 1:
            count += 1
    return None


def _local_entity(symbol: str, demangled: str) -> bool:
    """Whether a symbol can hold a function's variable with static storage.

    The Itanium C++ ABI mangles such a variable as a local entity of its
    function, _ZZ<function>E<name>. GCC 13 mangles a static structured binding
    in a function as _ZNDC...E, without its function, and spells a C
    function's static variable "name.N"."""
    return (symbol.startswith("_ZZ") or demangled.rsplit("::", 1)[-1].startswith("[")
            or re.fullmatch(r"[^.]+\.\d+", symbol) is not None)


def _computes_value(ops: list[_Op]) -> bool:
    """Whether every path through an expression with branches ends at its
    final DW_OP_stack_value. A branch's two-byte operand counts from the end
    of the branch operation, which is three bytes long."""
    last = ops[-1]
    if last.name != "DW_OP_stack_value" or any(op.name in _PIECES for op in ops):
        return False
    return all(0 <= op.offset + 3 + op.args[0] <= last.offset for op in ops if op.name in _BRANCHES)


def _places(ops: list[_Op]) -> set[_Place]:
    if any(op.name in _BRANCHES for op in ops):
        return {_Place.VALUE if _computes_value(ops) else _Place.UNKNOWN}
    pieces = set()
    begin = 0
    for index, op in enumerate(ops):
        if op.name in _PIECES:
            pieces.add(_piece(ops[begin:index]) if begin < index else _Place.UNDEFINED)
            begin = index + 1
    if begin < len(ops):
        pieces.add(_piece(ops[begin:]))
    return pieces or {_Place.UNDEFINED}


class _Reader:
    """Interpret the library's DIEs directly; references stay attached to their owning CU."""

    def __init__(self, obj: pathlib.Path, *, storage: bool):
        data = elf_file.read(obj)
        image = elf_file.Image(data)
        info = image.debug_info()
        self.dies: dict[int, DIE] = {}
        self.expressions: dict[int, _Expressions] = {}
        self.locations = LocationParser(info.location_lists())
        for unit in info.iter_CUs():
            top = unit.get_top_DIE()
            if top.tag == "DW_TAG_skeleton_unit" or {"DW_AT_dwo_name", "DW_AT_GNU_dwo_name"} & top.attributes.keys():
                raise IncompleteDWARF("split DWARF: the object has only a skeleton unit; the types are in its .dwo file")
            if top.tag not in ("DW_TAG_compile_unit", "DW_TAG_partial_unit"):
                raise IncompleteDWARF(f"unsupported DWARF unit {top.tag}")
            self.expressions[unit.cu_offset] = _Expressions(unit)
            self.dies.update((die.offset, die) for die in unit.iter_DIEs() if not die.is_null())
        if not self.dies:
            raise IncompleteDWARF("the object does not contain a compilation unit with debug information")
        symbols = image.table_symbols(".symtab")
        self.pc_symbols, self.duplicate_symbols = self._function_symbols(image, symbols)
        self.complete_symbols = any(section.type == elf_file.SHT_SYMTAB for section in image.sections)
        common = elf_file.SHN_INDICES.SHN_COMMON
        self.objects = ({s.name for s in symbols if s.name and s.kind in ("OBJECT", "TLS")
                         and (s.in_section or s.section == common)} if storage else set())
        # An undefined symbol is a variable or a function in another object
        # that this object refers to; its type is usually NOTYPE.
        self.references = ({s.name for s in symbols if s.name and s.section == elf_file.SHN_UNDEF
                            and s.kind in ("NOTYPE", "OBJECT", "TLS")} if storage else set())
        self.object_names: dict[str, set[tuple[str, str]]] | None = None
        self.local_scopes: set[str] = set()
        self.concrete_symbols: dict[int, set[str]] | None = None
        self.names: dict[DIE, str] = {}
        self.naming: set[DIE] = set()
        self.private: dict[DIE, bool] = {}
        self.value_cache: dict[DIE, set[str] | None] = {}
        self.scope_numbers: dict[int, str] = {}

    def _function_symbols(self, image, symbols) -> tuple[dict[int, set[str]], set[str]]:
        """Match code addresses in DWARF to their symbols in the same input section.

        In a relocatable object the first instruction of many functions has
        offset zero. The relocation of DW_AT_low_pc, not its numeric value,
        identifies the code section. An indexed PC is relocated in .debug_addr.
        """
        by_address: dict[tuple[int, int], set[str]] = {}
        by_name: dict[str, set[tuple[int, int]]] = {}
        for symbol in symbols:
            if symbol.kind == "FUNC" and symbol.in_section and symbol.name:
                key = symbol.section, symbol.value
                by_address.setdefault(key, set()).add(symbol.name)
                by_name.setdefault(symbol.name, set()).add(key)
        fields: dict[str, dict[int, list[int]]] = {}
        for die in self.dies.values():
            if die.tag != "DW_TAG_subprogram" or "DW_AT_low_pc" not in die.attributes:
                continue
            pc = die.attributes["DW_AT_low_pc"]
            if pc.form == "DW_FORM_addr":
                section = ".debug_info"
                # Each DW_FORM_indirect in a chain and the final DW_FORM_addr
                # fit in one ULEB128 byte, before the relocated address.
                offset = pc.offset + pc.indirection_length
            elif pc.form.startswith("DW_FORM_addrx") or pc.form == "DW_FORM_GNU_addr_index":
                section = ".debug_addr"
                key = "DW_AT_GNU_addr_base" if pc.form == "DW_FORM_GNU_addr_index" else "DW_AT_addr_base"
                base = die.cu.get_top_DIE().attributes.get(key)
                if base is None:
                    raise IncompleteDWARF(f"{pc.form} at DIE {die.offset:#x} lacks {key}")
                offset = base.value + pc.raw_value * die.cu["address_size"]
            else:
                continue
            fields.setdefault(section, {}).setdefault(offset, []).append(die.offset)
        found: dict[int, set[str]] = {}
        relocated = {t.info for t in image.sections if t.type in (elf_file.SHT_RELA, elf_file.SHT_REL)}
        for section in image.sections:
            wanted = fields.get(section.name)
            if wanted is None or section.index not in relocated:
                continue
            for r in image.relocations_at(section.index, set(wanted)):
                sym = r.symbol
                if sym is None or not sym.in_section or r.type_name not in ("R_X86_64_64", "R_X86_64_32", "R_X86_64_32S"):
                    continue
                names = ({sym.name} if sym.kind == "FUNC" and not r.addend else
                         by_address.get((sym.section, sym.value + r.addend), set()))
                for die_offset in wanted[r.offset]:
                    found.setdefault(die_offset, set()).update(names)
        return found, {name for name, sites in by_name.items() if len(sites) != 1}

    def reference(self, die: DIE, attr: str) -> DIE:
        target = die.get_DIE_from_attribute(attr)
        if target is None or target.cu.dwarfinfo is not die.cu.dwarfinfo or target.offset not in self.dies:
            raise IncompleteDWARF(f"{attr} at DIE {die.offset:#x} refers outside this object's debug entries")
        return self.dies[target.offset]

    def sources(self, die: DIE) -> Iterator[DIE]:
        """The definition first, then the declaration or abstract instance it refers to."""
        work = [die]
        seen = set()
        while work:
            source = work.pop()
            if source not in seen:
                seen.add(source)
                yield source
                work.extend(self.reference(source, key) for key in reversed(_INHERITED) if key in source.attributes)

    def source(self, die: DIE, attr: str) -> DIE | None:
        if attr in die.attributes:
            return die
        return next((source for source in self.sources(die) if attr in source.attributes), None)

    def value(self, die: DIE, attr: str) -> Any:
        source = self.source(die, attr)
        if source is None:
            return None
        v = source.attributes[attr].value
        return v.decode("utf-8") if isinstance(v, bytes) else v

    def typ(self, die: DIE) -> DIE | None:
        source = self.source(die, "DW_AT_type")
        return self.reference(source, "DW_AT_type") if source is not None else None

    @staticmethod
    def parent(die: DIE) -> DIE | None:
        return None if die.offset == die.cu.get_top_DIE().offset else die.get_parent()

    def declaration(self, die: DIE) -> DIE:
        if not any(k in die.attributes for k in _INHERITED):
            return die
        sources = list(self.sources(die))
        return sources[-1]

    def linkage(self, die: DIE) -> str | None:
        return self.value(die, "DW_AT_linkage_name") or self.value(die, "DW_AT_MIPS_linkage_name")

    def function(self, die: DIE) -> str | None:
        pc = self.pc_symbols.get(die.offset, set())
        explicit = self.linkage(die)
        if len(pc) == 1:
            name, = pc
        elif pc and explicit not in pc:
            return None
        else:
            name = explicit or self.value(die, "DW_AT_name")
        return name if name not in self.duplicate_symbols else None

    def scope_component(self, die: DIE) -> str:
        cached = self.scope_numbers.get(die.offset)
        if cached is not None:
            return cached
        parent = self.parent(die)
        if parent is None:
            return ""
        # GCC may put distinct types from sibling blocks directly under the
        # subprogram. The declaration order distinguishes those types even
        # when a change moves their DIE offsets and source line numbers.
        groups: dict[tuple, list[DIE]] = {}
        for child in parent.iter_children():
            if child.tag in _LAYOUTS | {"DW_TAG_typedef", "DW_TAG_lexical_block", "DW_TAG_inlined_subroutine"}:
                key = (child.tag, self.value(child, "DW_AT_name"))
                groups.setdefault(key, []).append(child)
        for (tag, name), children in groups.items():
            children.sort(key=lambda c: tuple(self.value(c, k) or 0 for k in (
                "DW_AT_decl_file", "DW_AT_decl_line", "DW_AT_decl_column")))
            for n, child in enumerate(children, 1):
                label = name or {"DW_TAG_lexical_block": "block", "DW_TAG_inlined_subroutine": "inline"}.get(
                    tag, "unnamed " + tag.removeprefix("DW_TAG_"))
                self.scope_numbers[child.offset] = (label if len(children) == 1 and name else f"{label}#{n}")
        return self.scope_numbers[die.offset]

    def qualified(self, die: DIE) -> str:
        decl = self.declaration(die)
        if decl in self.names:
            return self.names[decl]
        if decl in self.naming:
            # A template argument that is declared inside this type's own scope.
            return self.value(decl, "DW_AT_name") or "?"
        self.naming.add(decl)
        try:
            name = self._qualified(decl)
        finally:
            self.naming.discard(decl)
        self.names[decl] = name
        return name

    def specialization(self, die: DIE, name: str) -> str:
        """Spell a class template specialization with the identity of each
        template argument.

        GCC writes the arguments into the name as source text, so each lambda
        becomes "<lambda()>" and a local class becomes its function and name;
        specializations over different lambdas of one function share a name.
        GCC does not describe an unnamed template parameter. When the
        specialization lists fewer parameters than the arguments in its name,
        the identities of the listed ones follow GCC's name ("[with _Tp =
        ...]"). An argument that the reader does not identify keeps GCC's
        spelling."""
        args = []
        for arg in self.template_args(die):
            if arg.tag == "DW_TAG_template_type_param":
                try:
                    args.append((self.value(arg, "DW_AT_name"), self.type_name(self.typ(arg), set())))
                except IncompleteDWARF:
                    return name
            elif arg.tag == "DW_TAG_template_value_param" and "DW_AT_const_value" in arg.attributes:
                args.append((self.value(arg, "DW_AT_name"), str(self.value(arg, "DW_AT_const_value"))))
            else:
                return name
        if not args:
            return name
        if len(args) == _template_argument_count(name):
            return name[:name.index("<")] + "<" + ", ".join(value for _, value in args) + ">"
        return name + " [with " + ", ".join(f"{param or '?'} = {value}" for param, value in args) + "]"

    def _qualified(self, decl: DIE) -> str:
        path = []
        within_function = False
        chain = []
        node = decl
        while node is not None:
            chain.append(node)
            node = self.parent(node)
        for node in reversed(chain):
            tag = node.tag
            if tag == "DW_TAG_namespace":
                path.append(self.value(node, "DW_AT_name") or "(anonymous namespace)")
            elif tag in ("DW_TAG_subprogram", "DW_TAG_inlined_subroutine"):
                function = self.declaration(node)
                linkage = self.linkage(function)
                if not linkage:
                    actual = self.function(node)
                    if actual and actual.startswith("_Z"):
                        linkage = actual
                if linkage:
                    path = [linkage]
                else:
                    # GCC writes DW_AT_linkage_name only for a function with
                    # external linkage. Keep an internal function's formal
                    # parameter types as part of its scope, and its class,
                    # which is not among the DIE's parents when the member
                    # function is defined outside the class.
                    owner = self.parent(function)
                    if owner is not None and owner.tag in _CLASSES:
                        path = [self.qualified(owner)]
                    params = [self.type_name(self.typ(c), set()) if self.typ(c) else "?" for c in function.iter_children()
                              if c.tag == "DW_TAG_formal_parameter"]
                    path.append((self.value(function, "DW_AT_name") or "(unnamed function)") + "(" + ",".join(params) + ")")
                within_function = True
            elif tag == "DW_TAG_lexical_block":
                path.append(self.scope_component(node))
            elif tag in _LAYOUTS | {"DW_TAG_typedef"}:
                name = self.value(node, "DW_AT_name")
                if name and "<" in name and tag in _CLASSES:
                    name = self.specialization(node, name)
                path.append(self.scope_component(node) if within_function or not name else name)
        return "::".join(path)

    def scope_function(self, die: DIE) -> DIE | None:
        node = self.parent(die)
        while node is not None and node.tag != "DW_TAG_subprogram":
            node = self.parent(node)
        return node

    def template_args(self, die: DIE) -> Iterator[DIE]:
        for child in die.iter_children():
            if child.tag in ("DW_TAG_template_type_param", "DW_TAG_template_value_param"):
                yield child
            elif child.tag == "DW_TAG_GNU_template_parameter_pack":
                yield from self.template_args(child)

    def unit_local(self, die: DIE, seen: set[DIE]) -> bool:
        if die in self.private:
            return self.private[die]
        if die in seen:
            return False
        seen.add(die)
        node = self.declaration(die)
        local = False
        while node is not None:
            if node.tag == "DW_TAG_namespace" and not self.value(node, "DW_AT_name"):
                local = True
                break
            if node.tag == "DW_TAG_subprogram" and not self.value(node, "DW_AT_external"):
                local = True
                break
            node = self.parent(node)
        if not local:
            refs = (self.typ(c) for c in self.template_args(die)) if die.tag in _LAYOUTS else (self.typ(die),)
            local = any(ref is not None and self.unit_local(ref, seen) for ref in refs)
        seen.remove(die)
        self.private[die] = local
        return local

    def type_name(self, die: DIE | None, seen: set[DIE]) -> str:
        if die is None:
            return "void"
        if die in seen:
            raise IncompleteDWARF(f"recursive type without a declaration at DIE {die.offset:#x}")
        tag = die.tag
        if tag in _LAYOUTS | {"DW_TAG_typedef"}:
            return self.qualified(die)
        seen = seen | {die}
        if tag in _WRAPPED or tag == "DW_TAG_array_type":
            inner = self.typ(die)
            if inner is None and tag != "DW_TAG_pointer_type" and tag not in _QUALIFIERS:
                raise IncompleteDWARF(f"{tag} at DIE {die.offset:#x} lacks its type")
            name = self.type_name(inner, seen)
            if tag in _INDIRECT:
                return name + _INDIRECT[tag]
            if tag in _QUALIFIERS:
                return _QUALIFIERS[tag] + name
            for child in die.iter_children():
                if child.tag == "DW_TAG_subrange_type":
                    bounds = child.attributes
                    if "DW_AT_upper_bound" in bounds:
                        name += "[" + str(self.integer(child, "DW_AT_upper_bound")) + "]"
                    elif "DW_AT_count" in bounds:
                        name += "[count=" + str(self.integer(child, "DW_AT_count")) + "]"
                    else:
                        name += "[]"
            return name
        if tag == "DW_TAG_ptr_to_member_type":
            owner = self.reference(die, "DW_AT_containing_type")
            return self.type_name(self.typ(die), seen) + " " + self.type_name(owner, seen) + "::*"
        if tag == "DW_TAG_subroutine_type":
            params = [self.type_name(self.typ(c), seen) for c in die.iter_children() if c.tag == "DW_TAG_formal_parameter"]
            if any(c.tag == "DW_TAG_unspecified_parameters" for c in die.iter_children()):
                params.append("...")
            return self.type_name(self.typ(die), seen) + "(" + ",".join(params) + ")"
        if tag in ("DW_TAG_base_type", "DW_TAG_unspecified_type"):
            return self.value(die, "DW_AT_name") or tag
        raise IncompleteDWARF(f"unsupported type {tag} at DIE {die.offset:#x}")

    def integer(self, die: DIE, attr: str) -> int:
        a = die.attributes[attr]
        if (not isinstance(a.value, int) or isinstance(a.value, bool) or not (
                a.form.startswith("DW_FORM_data") or a.form in ("DW_FORM_implicit_const", "DW_FORM_udata", "DW_FORM_sdata"))):
            raise IncompleteDWARF(f"{attr} uses {a.form} instead of a constant at DIE {die.offset:#x}")
        return a.value

    def dependencies(self, die: DIE | None, found: set[str]) -> None:
        work = [die] if die is not None else []
        seen = set()
        while work:
            current = work.pop()
            if current.offset in seen:
                continue
            seen.add(current.offset)
            if current.tag in _LAYOUTS:
                found.add(self.qualified(current))
                continue
            if current.tag == "DW_TAG_ptr_to_member_type":
                work.append(self.reference(current, "DW_AT_containing_type"))
            if current.tag == "DW_TAG_subroutine_type":
                work.extend(t for c in current.iter_children() if c.tag == "DW_TAG_formal_parameter" and (t := self.typ(c)))
            if inner := self.typ(current):
                work.append(inner)

    def enumerator(self, child: DIE, enum: DIE) -> int:
        a = child.attributes["DW_AT_const_value"]
        if a.form == "DW_FORM_data16" or a.form.startswith("DW_FORM_block"):
            underlying = self.typ(enum)
            while underlying is not None and underlying.tag in _QUALIFIERS.keys() | {"DW_TAG_typedef"}:
                underlying = self.typ(underlying)
            encoding = self.value(underlying, "DW_AT_encoding") if underlying is not None else None
            if encoding not in {ENUM_DW_ATE[k] for k in ("DW_ATE_signed", "DW_ATE_unsigned", "DW_ATE_signed_char", "DW_ATE_unsigned_char")}:
                raise IncompleteDWARF(f"the byte constant at DIE {child.offset:#x} lacks an integer encoding")
            return int.from_bytes(bytes(a.value), "little" if child.cu.structs.little_endian else "big",
                                  signed=encoding in (ENUM_DW_ATE["DW_ATE_signed"], ENUM_DW_ATE["DW_ATE_signed_char"]))
        return self.integer(child, "DW_AT_const_value")

    def member_offset(self, die: DIE) -> int | str | None:
        key = "DW_AT_data_member_location"
        if key not in die.attributes:
            # DW_AT_data_bit_offset already locates a bit-field in the object.
            return None if "DW_AT_data_bit_offset" in die.attributes else 0
        attr = die.attributes[key]
        if not (attr.form.startswith("DW_FORM_block") or attr.form == "DW_FORM_exprloc"):
            return self.integer(die, key)
        ops = self.expressions[die.cu.cu_offset].parse(bytes(attr.value))
        # The initial stack holds the containing object's address. GCC's DWARF
        # 2 describes an ordinary field by adding its constant byte offset.
        if all(op.name in ("DW_OP_plus_uconst", "DW_OP_nop") for op in ops):
            return sum(op.args[0] for op in ops if op.name == "DW_OP_plus_uconst")
        # The Itanium C++ ABI places a virtual base where the object's vtable
        # says: the vtable pointer, less the base's slot distance, holds the
        # offset to add. The slot and the class's own layout determine the
        # place, so the slot identifies it for a comparison between builds.
        names = [op.name for op in ops]
        if (names[:2] == ["DW_OP_dup", "DW_OP_deref"] and names[3:] == ["DW_OP_minus", "DW_OP_deref", "DW_OP_plus"]
                and len(names) == 6):
            slot = ops[2]
            distance = (int(slot.name.removeprefix("DW_OP_lit")) if slot.name.removeprefix("DW_OP_lit").isdecimal()
                        else slot.args[0] if slot.name in _CONSTANT_OPS - {"DW_OP_constx", "DW_OP_GNU_const_index"}
                        else None)
            if distance is not None:
                return f"virtual base at vtable slot -{distance}"
        raise IncompleteDWARF("the byte offset depends on the object: " + ", ".join(op.name for op in ops))

    def layouts(self) -> dict[str, Layout]:
        result: dict[str, Layout] = {}
        for die in self.dies.values():
            if die.tag not in _LAYOUTS or self.value(die, "DW_AT_name") is None and "DW_AT_byte_size" not in die.attributes:
                continue
            if (decl := die.attributes.get("DW_AT_declaration")) and decl.value:
                continue
            name = self.qualified(die)
            layout = Layout(name, None, [], dependencies=set(), unit_local=self.unit_local(die, set()))
            issues = []
            for key, field in (("DW_AT_byte_size", "size"), ("DW_AT_alignment", "alignment")):
                if key in die.attributes:
                    try:
                        setattr(layout, field, self.integer(die, key))
                    except IncompleteDWARF as exc:
                        issues.append(str(exc))
                elif field == "size":
                    issues.append("the definition does not give its size")
            for arg in self.template_args(die):
                self.dependencies(self.typ(arg), layout.dependencies)
            for child in die.iter_children():
                if child.tag == "DW_TAG_enumerator":
                    try:
                        value = self.enumerator(child, die)
                    except (IncompleteDWARF, KeyError) as exc:
                        value = None
                        issues.append(f"enumerator at DIE {child.offset:#x}: {exc}")
                    layout.members.append((self.value(child, "DW_AT_name") or "?", value, "enumerator"))
                if child.tag not in ("DW_TAG_member", "DW_TAG_inheritance") or self.value(child, "DW_AT_external") or self.value(child, "DW_AT_declaration"):
                    continue
                member = self.value(child, "DW_AT_name") or ("(base)" if child.tag == "DW_TAG_inheritance" else "(anonymous member)")
                try:
                    offset = self.member_offset(child)
                except (IncompleteDWARF, KeyError) as exc:
                    offset = None
                    issues.append(f"{member}: {exc}")
                typ = self.typ(child)
                try:
                    if typ is None:
                        raise IncompleteDWARF("the member's type is missing")
                    kind = self.type_name(typ, set())
                    self.dependencies(typ, layout.dependencies)
                except IncompleteDWARF as exc:
                    kind = "?"
                    issues.append(f"{member}: {exc}")
                bits = {}
                keys = ["DW_AT_bit_size", "DW_AT_data_bit_offset", "DW_AT_bit_offset"]
                if "DW_AT_bit_offset" in child.attributes:
                    keys.append("DW_AT_byte_size")
                for key in keys:
                    if key in child.attributes:
                        try:
                            bits[key] = str(self.integer(child, key))
                        except IncompleteDWARF as exc:
                            issues.append(f"{member}: {exc}")
                if bits:
                    layout.bit_fields[len(layout.members)] = bits
                layout.members.append((member, offset, kind))
            layout.incomplete = tuple(issues)
            previous = result.setdefault(name, layout)
            if previous != layout:
                reason = "the object gives different definitions for this type identity"
                if reason not in previous.incomplete:
                    previous.incomplete += (reason,)
        return result

    def descriptions(self, die: DIE) -> Iterator[list[_Op]]:
        yield from self.location(die)[0]

    def location(self, die: DIE) -> tuple[list[list[_Op]], bool]:
        """The expressions of a variable's location, and whether they form a location list."""
        source = self.source(die, "DW_AT_location")
        if source is None:
            return [], False
        attr = source.attributes["DW_AT_location"]
        loc = self.locations.parse_from_attribute(attr, source.cu["version"], source)
        entries = (loc,) if isinstance(loc, LocationExpr) else loc
        parse = self.expressions[source.cu.cu_offset].parse
        return ([parse(bytes(entry.loc_expr)) for entry in entries if isinstance(entry, (LocationEntry, LocationExpr))],
                not isinstance(loc, LocationExpr))

    def value_types(self, root: DIE | None) -> set[str] | None:
        if root is None:
            return None
        if root not in self.value_cache:
            seen = set()
            found = set()
            work = [root]
            while work:
                die = work.pop()
                if die is None:
                    break
                if die in seen:
                    continue
                seen.add(die)
                if die.tag == "DW_TAG_enumeration_type":
                    if "DW_AT_byte_size" not in die.attributes:
                        break
                    found.add(self.qualified(die))
                    continue
                if die.tag in ("DW_TAG_base_type", "DW_TAG_subroutine_type"):
                    continue
                if die.tag in _CLASSES:
                    found.add(self.qualified(die))
                    if "DW_AT_byte_size" not in die.attributes:
                        break
                    work.extend(self.typ(c) for c in self.template_args(die))
                    work.extend(self.typ(c) for c in die.iter_children() if c.tag in ("DW_TAG_member", "DW_TAG_inheritance")
                                and not self.value(c, "DW_AT_external") and not self.value(c, "DW_AT_declaration"))
                elif die.tag in _WRAPPED or die.tag in ("DW_TAG_array_type", "DW_TAG_typedef"):
                    work.append(self.typ(die))
                elif die.tag == "DW_TAG_ptr_to_member_type":
                    # A pointer to a member reaches no object, but its value
                    # depends on the layout of the member's class.
                    found.add(self.qualified(self.reference(die, "DW_AT_containing_type")))
                else:
                    break
            else:
                self.value_cache[root] = found
            if root not in self.value_cache:
                self.value_cache[root] = None
        return self.value_cache[root]

    def symbol_names(self) -> dict[str, set[tuple[str, str]]]:
        """Each object or TLS symbol that this object defines or refers to, with
        its demangled name, by the source names it can belong to."""
        if self.object_names is None:
            self.object_names = {}
            for symbol in self.objects | self.references:
                try:
                    full = demangle(symbol)
                except (OSError, ValueError, AttributeError):
                    self.complete_symbols = False
                    continue
                for base in _variable_names(full):
                    self.object_names.setdefault(base, set()).add((symbol, full))
                if _local_entity(symbol, full):
                    self.local_scopes.add(full.rsplit("::", 1)[0] if symbol.startswith("_ZZ") else "")
        return self.object_names

    def function_names(self, function: DIE) -> set[str]:
        """The demangled names of a function: its linkage name, and the
        symbols at the code of each of its concrete instances, without the
        suffix of a clone (" [clone .constprop.0]")."""
        if self.concrete_symbols is None:
            self.concrete_symbols = {}
            for offset, symbols in self.pc_symbols.items():
                for source in self.sources(self.dies[offset]):
                    self.concrete_symbols.setdefault(source.offset, set()).update(symbols)
        symbols = set(self.concrete_symbols.get(function.offset, ()))
        symbols.update(linkage for source in self.sources(function) if (linkage := self.linkage(source)))
        names = set()
        for symbol in symbols:
            try:
                names.add(re.sub(r"( \[clone [^\]]*\])+$", "", demangle(symbol)))
            except (OSError, ValueError, AttributeError):
                pass
        return names

    def symbol_storage(self, die: DIE, decl: DIE) -> bool | None:
        """Whether an object or TLS symbol that this object defines or refers
        to belongs to this variable.

        GCC can describe both an address-taken constexpr and a constant it
        folded away by DW_AT_const_value alone. A namespace-scope variable
        without DW_AT_linkage_name can still have a mangled ELF symbol.
        """
        linkage = self.linkage(die)
        if linkage:
            if linkage in self.objects or linkage in self.references:
                return True
            return False if self.complete_symbols else None
        names = self.symbol_names()
        name = self.value(die, "DW_AT_name")
        owner = self.scope_function(decl)
        if owner is not None:
            functions = self.function_names(owner)
            if not name:
                # An unnamed variable, such as the object of a structured
                # binding. A function's variable with static storage has a
                # symbol of the function's local entities, or one that omits
                # the function: GCC 13's static structured binding, or a C
                # static variable. "" in local_scopes stands for the latter.
                if self.complete_symbols and functions and not (functions | {""}) & self.local_scopes:
                    return False
                return None
            local = {(symbol, full) for symbol, full in names.get(name, ()) if _local_entity(symbol, full)}
            if not local:
                # The test is the name alone, so it does not depend on how the
                # demangler and the DWARF producer spell scopes and types.
                return False if self.complete_symbols else None
            spellings = set(functions)
            parent = self.parent(decl)
            if parent is not None and parent.tag == "DW_TAG_subprogram":
                spellings.add(self.qualified(parent))
            if any(function + "::" + name == full for function in spellings for _, full in local):
                return True
            # _ZZ<function>E<name> demangles to "<function>::<name>", without
            # a block's discriminator, so these symbols belong to other
            # functions. An internal function without an out-of-line copy has
            # neither a linkage name nor a symbol to compare with.
            if functions and self.complete_symbols and all(symbol.startswith("_ZZ") for symbol, _ in local):
                return False
            return None
        matches = {full for _, full in names.get(name, ())}
        if not matches:
            return False if self.complete_symbols and name else None
        parent = self.parent(decl)
        if parent is None:
            return None
        scope = self.qualified(parent)
        full = scope + "::" + name if scope else name
        if full in matches:
            return True
        # The demangler and the DWARF producer can spell a template argument
        # differently ("long" and "long int"), so only a symbol in another
        # scope, apart from template arguments, belongs to another variable.
        key = _without_template_arguments(full)
        if key is not None and all(_without_template_arguments(m) not in (key, None) for m in matches):
            return False if self.complete_symbols else None
        return None

    def storage(self, die: DIE) -> tuple[str, str]:
        decl = self.declaration(die)
        global_scope = self.scope_function(decl) is None
        linkage = self.linkage(die)
        if linkage and linkage in self.objects:
            return "persistent", ""
        places = set()
        if self.source(die, "DW_AT_location") is not None:
            try:
                descriptions, listed = self.location(die)
                places = {place for ops in descriptions for place in _places(ops)} - {_Place.UNDEFINED}
            except (KeyError, NotImplementedError, ValueError) as exc:
                return "unknown", f"the location description is not understood ({exc})"
            # GCC writes a location list only from its variable tracking, which
            # does not track a variable with static storage (track_expr_p in
            # var-tracking.cc), and Clang writes one only for a local variable.
            # Both describe a variable with static storage by its address, its
            # TLS offset or its constant value, never relative to a register
            # or to the frame.
            if not global_scope and (listed or any(_reads_register(op) for ops in descriptions for op in ops)):
                return "automatic", ""
        if places:
            if places == {_Place.MEMORY} or (global_scope and places <= {_Place.MEMORY, _Place.REGISTER}):
                return "persistent", ""
            if places != {_Place.VALUE}:
                return "unknown", "the location descriptions do not establish the variable's storage duration"
            value_only = True
        else:
            value_only = self.source(die, "DW_AT_const_value") is not None
        backed = self.symbol_storage(die, decl)
        if backed:
            return "persistent", ""
        # A variable with static or thread storage that the object stores or
        # refers to has a defined or an undefined symbol. Without one that can
        # belong to it, the object neither stores the variable nor refers to it.
        if backed is False:
            return ("value" if value_only else "absent"), ""
        if value_only:
            return "unknown", "the debug entry gives a value, but its backing storage could not be identified"
        return "unknown", "the definition does not describe its storage"

    def signature_types(self) -> dict[str, set[str] | None]:
        """Return each signature by linkage or verified code symbol. None marks an ambiguous name."""
        exact: dict[str, set[str]] = {}
        by_source_name: dict[str, dict[int, set[str]]] = {}
        ambiguous = set(self.duplicate_symbols)
        for die in self.dies.values():
            if die.tag != "DW_TAG_subprogram":
                continue
            types: set[str] = set()
            for source in self.sources(die):
                self.dependencies(self.typ(source), types)
                if "DW_AT_containing_type" in source.attributes:
                    self.dependencies(self.reference(source, "DW_AT_containing_type"), types)
                owner = self.parent(source)
                if owner is not None and owner.tag in _CLASSES:
                    types.add(self.qualified(owner))
                for param in source.iter_children():
                    if param.tag == "DW_TAG_formal_parameter":
                        self.dependencies(self.typ(param), types)
                for param in self.template_args(source):
                    self.dependencies(self.typ(param), types)
            linkage = self.linkage(die)
            if linkage:
                exact.setdefault(linkage, set()).update(types)
            pc = self.pc_symbols.get(die.offset, set())
            if len(pc) == 1:
                name, = pc
                exact.setdefault(name, set()).update(types)
            elif pc:
                # An explicit linkage name identifies that member of an alias
                # group. The address alone does not identify its other names.
                ambiguous.update(pc - {linkage})
            elif not linkage and (name := self.value(die, "DW_AT_name")):
                groups = by_source_name.setdefault(name, {})
                groups.setdefault(self.declaration(die).offset, set()).update(types)
        found: dict[str, set[str] | None] = {
            name: next(iter(groups.values())) if len(groups) == 1 else None for name, groups in by_source_name.items()}
        found.update(dict.fromkeys(ambiguous))
        found.update(exact)
        found.update(dict.fromkeys(self.duplicate_symbols))
        return found

    def code_names(self, die: DIE) -> set[str]:
        """Every symbol whose code is this concrete subprogram.

        Symbols at one address in one section run the same instructions: the
        complete and base object variants of a constructor or destructor, and
        functions merged by identical code folding. Each of them runs the
        variables that this DIE describes. A name defined in several places
        also collects the variables of each of its bodies."""
        names = self.pc_symbols.get(die.offset)
        if names:
            return set(names)
        name = self.linkage(die) or self.value(die, "DW_AT_name")
        return {name} if name else set()

    def evidence(self) -> LocalEvidence:
        result = LocalEvidence()
        functions: dict[int, set[str]] = {}
        for die in self.dies.values():
            if die.tag == "DW_TAG_subprogram" and ("DW_AT_low_pc" in die.attributes or "DW_AT_ranges" in die.attributes):
                names = self.code_names(die)
                if not names:
                    result.unowned = True
                    continue
                functions[die.offset] = names
                returned = self.value_types(typ) if (typ := self.typ(die)) else None
                for name in names:
                    values = result.functions.setdefault(name, [])
                    if typ:
                        values.append(("return value", returned))
        for die in self.dies.values():
            if die.tag not in ("DW_TAG_variable", "DW_TAG_formal_parameter"):
                continue
            if (decl := die.attributes.get("DW_AT_declaration")) and decl.value:
                continue
            owner = self.scope_function(die)
            name = self.value(die, "DW_AT_name") or "(unnamed)"
            if die.tag == "DW_TAG_variable":
                duration, why = self.storage(die)
                if duration == "persistent":
                    result.statics.append((name, self.value_types(self.typ(die))))
                elif duration == "unknown":
                    # Abstract subprograms describe source declarations. A concrete
                    # instance supplies their locations. A static with an address
                    # on the abstract DIE is still counted above.
                    if owner is None or owner.offset in functions or self.source(die, "DW_AT_location") is not None:
                        result.uncertain_storage.append((name, self.value_types(self.typ(die)), why))
            if owner is not None and owner.offset in functions:
                types = self.value_types(self.typ(die))
                for function in functions[owner.offset]:
                    result.functions[function].append((name, types))
                    if types is None and die.tag == "DW_TAG_formal_parameter":
                        result.opaque_parameters.add(function)
        return result


def layouts_in(obj: pathlib.Path, locals: LocalEvidence | None = None, *,
               signatures: dict[str, set[str] | None] | None = None) -> dict[str, Layout]:
    """Read a unit's layouts and, when requested, add its variable and function evidence."""
    with _reading(obj):
        reader = _Reader(obj, storage=locals is not None)
        layouts = reader.layouts()
        evidence = reader.evidence() if locals is not None else None
        if signatures is not None:
            for name, types in reader.signature_types().items():
                previous = signatures.setdefault(name, types)
                if previous != types:
                    signatures[name] = None
        if locals is not None:
            locals.extend(evidence)
        return layouts


def debug_entries(obj: pathlib.Path) -> tuple[dict[int, dict[str, Any]], list[int]]:
    """Show DIEs by offset for inspection, including the operations in each location description."""
    with _reading(obj):
        reader = _Reader(obj, storage=False)
        shown = {}
        for offset, die in reader.dies.items():
            attrs = {}
            for key, attr in die.attributes.items():
                if key == "DW_AT_location":
                    try:
                        attrs[key] = tuple(op.name for expr in reader.descriptions(die) for op in expr)
                    except (KeyError, NotImplementedError, ValueError) as exc:
                        attrs[key] = (f"unresolved location: {exc}",)
                elif attr.form.startswith("DW_FORM_ref") or attr.form == "DW_FORM_GNU_ref_alt":
                    attrs[key] = reader.reference(die, key).offset
                else:
                    v = attr.value
                    attrs[key] = v.decode("utf-8") if isinstance(v, bytes) else tuple(v) if isinstance(v, list) else v
            parent = reader.parent(die)
            shown[offset] = {"tag": die.tag, "parent": parent.offset if parent is not None else None,
                             "children": [child.offset for child in die.iter_children()], "attrs": attrs}
        return shown, list(shown)
