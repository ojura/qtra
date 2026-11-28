#!/usr/bin/env python3
"""Bring translation units of a running host to the tree's version, as one set
bound in that host, without restarting it.

A host keeps running while the tree moves on, so a fix to the host's own code
(src/agent, the application) reaches the host as code rebuilt from the tree
and bound over the host's functions. This is the operation of
tools/inline_patch.py with a different change. inline_patch.py compiles the
host's own unit with a statement inserted; this module compiles the unit as it
is in the tree, compares it with the unit as the host was built (the base),
and binds the functions that differ. Every fact about the host is read from
the host connected to the client and from its executable. agentctl patch
--deliver is the command line of this module.

README.md ("Bringing the host's own code to the tree's version") describes the
plan's steps, in the order this module takes them, and the checks made by the
module at bind. The step comments below ("# 3:", "# 8:") use the same
numbers. The module, its table and the delivery's adapters are written to the
work directory, outside the repository.

Limits of the tool today, each with what would remove it:
- A class whose layout differs is refused unless only the set's code creates
  and uses its objects. A conversion run at bind that rewrites each live
  object to the tree's layout would remove that refusal.
- A function that ran at the host's start and is not called again (the
  command table's registration, a unit's initializer) does not change the
  running host when it is rebound. Its change takes effect through a run-once
  function at bind, and the delivery takes that function as an input
  (--at-bind, QTRA_DELIVERY_AT_BIND). The tool lists such functions as
  startOnly and does not write the run-once function itself; the operator
  writes it, as with an adapter.
"""

from __future__ import annotations

import dataclasses
from contextlib import ExitStack
import hashlib
import io
import json
import os
import pathlib
import re
import struct
import subprocess
import sys
import tempfile
from typing import Any, Iterable

from elftools.construct import ConstructError
from elftools.dwarf.dwarf_expr import DW_OP_opcode2name, DWARFExprParser
from elftools.elf.elffile import ELFFile

# When this file runs as a script, it registers itself as the module
# deliver_units, so a module that imports deliver_units gets this module and
# its classes, not a second copy.
if __name__ == "__main__":
    sys.modules.setdefault("deliver_units", sys.modules[__name__])

TOOLS = pathlib.Path(__file__).resolve().parent
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))

import delivery_history  # noqa: E402
import delivery_supersession  # noqa: E402
import elf_file  # noqa: E402
import immutable_readers  # noqa: E402
import module_interface  # noqa: E402
from compile_snippet import (  # noqa: E402
    BuildOracleError,
    CompileEntry,
    compile_module,
    derive_unit_command,
    entry_for_output,
    load_database,
)
from inline_patch import (  # noqa: E402
    MODULE_SOURCE,
    REBUILD_OPTIONS,
    AssemblyUnit,
    Extractor,
    PatchRefused,
    check_module_layout,
    compare_objects,
    choose_module_base,
    host_layout,
    demangle,
    reproduction_difference,
    run_command,
    run_module,
    split_scope,
    split_signature,
    object_file,
)
from inline_set import HostImage, HostSymbol, compute_set, entry_refusals, host_evidence  # noqa: E402

ANALYSIS_OPTIONS = ["-ffunction-sections", "-fdata-sections", "-g0"]
# Options without optimization, for deciding what changed in source (step 3).
# -O0 leaves -fmerge-constants off, and the option puts each literal into a
# section of strings or of constants of one size, as an optimized build does.
# Without it, the literals share one .rodata, and a reference to one literal is
# compared with everything after it, so a function would differ whenever
# another literal of its unit did.
SOURCE_OPTIONS = ["-O0", "-fmerge-constants", "-ffunction-sections", "-fdata-sections", "-g0"]
# Without -femit-class-debug-always, the debug information describes a class
# with a vtable only in the unit that emits the vtable (for a QObject, the moc
# unit), and only declares the class elsewhere.
LAYOUT_OPTIONS = ["-ffunction-sections", "-fdata-sections", "-g", "-gno-split-dwarf", "-femit-class-debug-always"]


def git(repository: pathlib.Path, *args: str, check: bool = True) -> str:
    done = subprocess.run(["git", "-C", str(repository), *args], capture_output=True, text=True)
    if check and done.returncode != 0:
        raise RuntimeError(f"git {' '.join(args[:3])} failed: {done.stderr.strip()}")
    return done.stdout


def refuse(name: str, reason: str, remedy: str) -> PatchRefused:
    return PatchRefused([{"name": name, "reason": reason, "remedy": remedy}])


# ---------------------------------------------------------------------------
# Definitions in an object file.

@dataclasses.dataclass(frozen=True)
class Defined:
    name: str
    kind: str      # FUNC, OBJECT, TLS
    binding: str   # LOCAL, GLOBAL, WEAK
    size: int
    section: str   # the name used by objdump
    section_index: int
    value: int


def defined_in(obj: pathlib.Path) -> dict[str, Defined]:
    """Return the functions and objects defined in an object file, by name."""
    image = elf_file.Image(obj.read_bytes())
    found: dict[str, Defined] = {}
    for symbol in image.table_symbols(".symtab"):
        if symbol.kind not in ("FUNC", "OBJECT", "TLS") or not symbol.name:
            continue
        if not symbol.in_section:
            if symbol.section in (elf_file.SHN_UNDEF, elf_file.SHN_ABS):
                continue
            raise refuse(symbol.name, "the object does not record a section for this definition",
                         "compile the concrete definition into its own section")
        section = image.sections[symbol.section].name
        definition = Defined(symbol.name, symbol.kind, symbol.binding, symbol.size, section, symbol.section, symbol.value)
        if found.setdefault(symbol.name, definition) != definition:
            raise refuse(symbol.name, f"several definitions in {obj} have this name",
                         "identify the definition by its section index and offset")
    return found


def listing_of(obj: pathlib.Path, section: str) -> str:
    return subprocess.run(["objdump", "-d", "-r", "-w", "--no-show-raw-insn", "-j", section,
                           str(obj)], capture_output=True, text=True, check=False).stdout


def same_code(image: HostImage, base: Defined, tree: Defined, base_obj: pathlib.Path,
              tree_obj: pathlib.Path) -> bool:
    """Return whether a function compiles to the same instructions, referring
    to the same places and the same constants, in the base and the tree
    (inline_patch.compare_objects)."""
    return compare_objects(image, listing_of(base_obj, base.section), listing_of(tree_obj, tree.section),
                           base_obj, tree_obj, base.section, tree.section) is None


# ---------------------------------------------------------------------------
# Step 8: class layouts, from DWARF.

@dataclasses.dataclass
class Layout:
    name: str
    size: int | None
    members: list[tuple[str, int | None, str]]
    # Member index -> DWARF attributes of that bit-field. Older DWARF uses an
    # offset relative to a storage unit rather than an offset into the object.
    bit_fields: dict[int, dict[str, str]] = dataclasses.field(default_factory=dict)


@dataclasses.dataclass
class LocalEvidence:
    """The types of the values in each function, by the name of its concrete
    DWARF subprogram."""
    functions: dict[str, list[tuple[str, set[str] | None]]] = dataclasses.field(default_factory=dict)
    # The variables with static or thread storage: each name, with the types
    # held by the variable, or None when they are not resolved.
    statics: list[tuple[str, set[str] | None]] = dataclasses.field(default_factory=list)
    opaque_parameters: set[str] = dataclasses.field(default_factory=set)
    unowned: bool = False


class _Reference(int):
    """The section offset of the debug information entry that an attribute
    refers to."""


# The location operations of a variable with static or thread storage: an
# address (DW_OP_addr, DW_OP_addrx), or a thread-local variable's offset in its
# thread's block (DW_OP_form_tls_address in DWARF 5, and GCC's
# DW_OP_GNU_push_tls_address in DWARF 4).
STORAGE_LOCATIONS = {"DW_OP_addr", "DW_OP_addrx", "DW_OP_form_tls_address", "DW_OP_GNU_push_tls_address"}
_REFERENCE_FORMS = ("DW_FORM_ref1", "DW_FORM_ref2", "DW_FORM_ref4", "DW_FORM_ref8", "DW_FORM_ref_udata")
_EXPRESSION_FORMS = ("DW_FORM_exprloc", "DW_FORM_block", "DW_FORM_block1", "DW_FORM_block2", "DW_FORM_block4")


def debug_entries(obj: pathlib.Path) -> tuple[dict[int, dict[str, Any]], list[int]]:
    """Return the debug information entries of an object by section offset,
    with their offsets in file order. Each entry has its tag, the offset of its
    parent, its attributes and the offsets of its children. An attribute that
    refers to another entry holds a _Reference to that entry's offset, a string
    is decoded, a location (DW_AT_location) given as an expression is the
    tuple of its operations' names, another block is the tuple of its bytes,
    and every other value is the number or flag read by pyelftools."""
    dies: dict[int, dict[str, Any]] = {}
    order: list[int] = []
    data = elf_file.read(obj)
    if any(section.name == ".debug_info.dwo" for section in elf_file.sections(data)):
        raise refuse(str(obj), "it is a split-DWARF .dwo file, and its types are read only from the object "
                     "compiled with complete DWARF", "compile the unit with LAYOUT_OPTIONS, which include "
                     "-gno-split-dwarf, and read that object")
    # pyelftools refuses to apply some relocation types found in DWARF
    # sections, such as the R_X86_64_DTPOFF32 of a thread-local variable. So
    # elf_file applies the debug sections' relocations, and pyelftools reads
    # the result without relocating it.
    elf = ELFFile(io.BytesIO(elf_file.relocated_debug_sections(data)))
    if elf.has_dwarf_info():
        for unit in elf.get_dwarf_info(relocate_dwarf_sections=False).iter_CUs():
            top = unit.get_top_DIE()
            if top.tag == "DW_TAG_skeleton_unit" or {"DW_AT_dwo_name", "DW_AT_GNU_dwo_name"} & top.attributes.keys():
                raise refuse(str(obj), "its debug information is split DWARF: the object has only a skeleton "
                             "unit, and the types are in a .dwo file", "compile the unit with LAYOUT_OPTIONS, "
                             "which include -gno-split-dwarf")
            expressions = DWARFExprParser(unit.structs)

            def value(name: str, form: str, attribute: Any) -> Any:
                if form in _REFERENCE_FORMS:
                    return _Reference(unit.cu_offset + attribute.raw_value)
                if form == "DW_FORM_ref_addr":
                    return _Reference(attribute.raw_value)
                if form in _EXPRESSION_FORMS:
                    if name != "DW_AT_location":
                        return tuple(attribute.value)
                    try:
                        return tuple(operation.op_name for operation in expressions.parse_expr(attribute.value))
                    except (KeyError, ValueError, ConstructError):
                        # An operation whose operands pyelftools cannot
                        # parse: the first operation is still known.
                        return (DW_OP_opcode2name.get(attribute.value[0], "unknown"),) if attribute.value else ()
                if form == "DW_FORM_data16":
                    return int.from_bytes(bytes(attribute.value), "little")
                if isinstance(attribute.value, bytes):
                    return attribute.value.decode("utf-8", "replace")
                return attribute.value

            pending = [(unit.get_top_DIE(), None)]
            while pending:
                die, parent = pending.pop()
                entry = {"tag": die.tag, "parent": parent, "children": [],
                         "attrs": {name: value(name, attribute.form, attribute)
                                   for name, attribute in die.attributes.items()}}
                dies[die.offset] = entry
                order.append(die.offset)
                if parent is not None:
                    dies[parent]["children"].append(die.offset)
                pending.extend((child, die.offset) for child in reversed(list(die.iter_children())))
    return dies, order


def layouts_in(obj: pathlib.Path, locals: LocalEvidence | None = None) -> dict[str, Layout]:
    """Return every complete class, struct, union and enum defined in an
    object's debug information, by qualified name: its size, and each data
    member's name, offset and type name, plus bit-field widths and positions,
    or each enumerator's name and value. With `locals`, the function also
    reads the variables with static or thread storage and the types of local
    variables, parameters and return values in concrete subprograms."""
    dies, order = debug_entries(obj)

    def ref(value: Any) -> int | None:
        return value if isinstance(value, _Reference) else None

    def shown(value: Any) -> str:
        """The text of a bound or a bit-field attribute: a number in decimal, a
        reference as <0x...> with the entry's offset, and "?" when it is
        missing."""
        if isinstance(value, _Reference):
            return f"<0x{value:x}>"
        return str(value) if isinstance(value, int) and not isinstance(value, bool) else "?"

    def qualified(offset: int) -> str:
        die = dies[offset]
        # An unnamed namespace is spelled as the demangler spells it.
        own = die["attrs"].get("DW_AT_name", "(anonymous namespace)" if die["tag"] == "DW_TAG_namespace" else "")
        parent = die["parent"]
        while parent is not None and dies[parent]["tag"] not in (
                "DW_TAG_namespace", "DW_TAG_class_type", "DW_TAG_structure_type", "DW_TAG_union_type"):
            parent = dies[parent]["parent"]
        if parent is None:
            return own
        return f"{qualified(parent)}::{own}"

    def type_name(offset: int | None, depth: int = 0) -> str:
        if offset is None or offset not in dies or depth > 8:
            return "void"
        die = dies[offset]
        tag = die["tag"]
        inner = ref(die["attrs"].get("DW_AT_type"))
        if tag == "DW_TAG_pointer_type":
            return type_name(inner, depth + 1) + "*"
        if tag in ("DW_TAG_reference_type", "DW_TAG_rvalue_reference_type"):
            return type_name(inner, depth + 1) + "&"
        if tag == "DW_TAG_const_type":
            return "const " + type_name(inner, depth + 1)
        if tag == "DW_TAG_volatile_type":
            return "volatile " + type_name(inner, depth + 1)
        if tag == "DW_TAG_array_type":
            bounds = [shown(dies[c]["attrs"].get("DW_AT_upper_bound", dies[c]["attrs"].get("DW_AT_count")))
                      for c in die["children"] if dies[c]["tag"] == "DW_TAG_subrange_type"]
            return type_name(inner, depth + 1) + "".join(f"[{b}]" for b in bounds)
        if tag in ("DW_TAG_structure_type", "DW_TAG_class_type", "DW_TAG_union_type", "DW_TAG_enumeration_type",
                   "DW_TAG_typedef"):
            return qualified(offset)
        return die["attrs"].get("DW_AT_name", tag)

    if locals is not None:
        def resolved_attrs(offset: int, seen: set[int] | None = None) -> dict[str, Any]:
            seen = set() if seen is None else seen
            if offset in seen or offset not in dies:
                return {}
            seen.add(offset)
            attrs = dies[offset]["attrs"]
            inherited = {}
            for key in ("DW_AT_specification", "DW_AT_abstract_origin"):
                if origin := ref(attrs.get(key)):
                    inherited.update(resolved_attrs(origin, seen))
            return inherited | attrs

        def value_types(offset: int | None, seen: set[int], found: set[str]) -> bool:
            if offset is None or offset not in dies:
                return False
            if offset in seen:
                return True
            seen.add(offset)
            die = dies[offset]
            tag = die["tag"]
            attrs = resolved_attrs(offset)
            if tag in ("DW_TAG_base_type", "DW_TAG_enumeration_type", "DW_TAG_subroutine_type"):
                return True
            if tag in ("DW_TAG_structure_type", "DW_TAG_class_type", "DW_TAG_union_type"):
                found.add(qualified(offset))
                if "DW_AT_declaration" in attrs and "DW_AT_byte_size" not in attrs:
                    return False
                for child in die["children"]:
                    if dies[child]["tag"] in ("DW_TAG_member", "DW_TAG_inheritance", "DW_TAG_template_type_param"):
                        field = resolved_attrs(child)
                        if "DW_AT_external" not in field and not value_types(
                                ref(field.get("DW_AT_type")), seen, found):
                            return False
                return True
            # Follow typedefs, arrays, qualifiers, references and pointers.
            # An untyped pointer or an unresolved type is not evidence of safety.
            return value_types(ref(attrs.get("DW_AT_type")), seen, found)

        concrete = {}
        for offset in order:
            die = dies[offset]
            if die["tag"] == "DW_TAG_subprogram" and ({"DW_AT_low_pc", "DW_AT_ranges"} & die["attrs"].keys()):
                attrs = resolved_attrs(offset)
                function = attrs.get("DW_AT_linkage_name") or attrs.get("DW_AT_name")
                if function is not None:
                    concrete[offset] = function
                    values = locals.functions.setdefault(function, [])
                    if "DW_AT_type" in attrs:
                        types: set[str] = set()
                        values.append(("return value", types if value_types(ref(attrs["DW_AT_type"]), set(), types)
                                       else None))
                else:
                    locals.unowned = True
        for offset in order:
            die = dies[offset]
            if die["tag"] not in ("DW_TAG_variable", "DW_TAG_formal_parameter"):
                continue
            owner = die["parent"]
            while owner is not None and dies[owner]["tag"] != "DW_TAG_subprogram":
                owner = dies[owner]["parent"]
            location = die["attrs"].get("DW_AT_location")
            static = (die["tag"] == "DW_TAG_variable" and isinstance(location, tuple)
                      and any(operation in STORAGE_LOCATIONS for operation in location))
            if "DW_AT_declaration" in die["attrs"] or (owner not in concrete and not static):
                continue
            attrs = resolved_attrs(offset)
            types: set[str] = set()
            kind = types if value_types(ref(attrs.get("DW_AT_type")), set(), types) else None
            name = attrs.get("DW_AT_name", "(unnamed)")
            if static:
                locals.statics.append((name, kind))
            if owner not in concrete:
                continue
            function = concrete[owner]
            locals.functions[function].append((name, kind))
            if kind is None and die["tag"] == "DW_TAG_formal_parameter":
                locals.opaque_parameters.add(function)

    def number(value: Any) -> int | None:
        return value if isinstance(value, int) and not isinstance(value, (bool, _Reference)) else None

    result: dict[str, Layout] = {}
    for offset in order:
        die = dies[offset]
        if "DW_AT_declaration" in die["attrs"] or "DW_AT_name" not in die["attrs"]:
            continue
        if die["tag"] == "DW_TAG_enumeration_type":
            # An enum's layout is its size and each enumerator's value.
            values = [(dies[c]["attrs"].get("DW_AT_name", "?"), number(dies[c]["attrs"].get("DW_AT_const_value")),
                       "enumerator") for c in die["children"] if dies[c]["tag"] == "DW_TAG_enumerator"]
            result.setdefault(qualified(offset), Layout(qualified(offset), number(die["attrs"].get("DW_AT_byte_size")),
                                                        values))
            continue
        if die["tag"] not in ("DW_TAG_class_type", "DW_TAG_structure_type", "DW_TAG_union_type"):
            continue
        members = []
        bit_fields = {}
        for child in die["children"]:
            member = dies[child]
            if member["tag"] not in ("DW_TAG_member", "DW_TAG_inheritance"):
                continue
            if "DW_AT_external" in member["attrs"] or "DW_AT_declaration" in member["attrs"]:
                continue   # a static data member is stored outside the object
            attrs = member["attrs"]
            bit = {key: shown(attrs[key]) for key in ("DW_AT_bit_size", "DW_AT_data_bit_offset", "DW_AT_bit_offset")
                   if key in attrs}
            if bit:
                if "DW_AT_bit_offset" in bit and "DW_AT_byte_size" in attrs:
                    bit["DW_AT_byte_size"] = shown(attrs["DW_AT_byte_size"])
                bit_fields[len(members)] = bit
            members.append((attrs.get("DW_AT_name", "(base)"), number(attrs.get("DW_AT_data_member_location")),
                            type_name(ref(attrs.get("DW_AT_type")))))
        result.setdefault(qualified(offset), Layout(qualified(offset), number(die["attrs"].get("DW_AT_byte_size")),
                                                    members, bit_fields))
    return result


def is_enum(layout: Layout) -> bool:
    return bool(layout.members) and all(kind == "enumerator" for _name, _value, kind in layout.members)


def enumerators_added(name: str, base: dict[str, Layout], tree: dict[str, Layout]) -> list[str]:
    """Return the enumerators of an enum that are in the tree and not in the
    base."""
    if name not in base or name not in tree or not is_enum(tree[name]):
        return []
    known = {m[0] for m in base[name].members}
    return [m[0] for m in tree[name].members if m[0] not in known]


class Difference(str):
    """The text returned by layout_difference, with the class whose layout
    differs in `of`."""
    of: str = ""


def _difference(of: str, text: str) -> Difference:
    found = Difference(text)
    found.of = of
    return found


def layout_difference(name: str, base: dict[str, Layout], tree: dict[str, Layout],
                      seen: set[str] | None = None, admitted: Iterable[str] = ()) -> Difference | None:
    """Return how a class's layout differs between the two builds, or None.
    The comparison follows the classes contained in it as members or as
    template arguments of the members' types. An enum differs when its size changes, an
    enumerator's value changes or an enumerator is removed; an added
    enumerator leaves the meaning of every stored value unchanged
    (enumerators_added lists them). Classes in admitted are skipped: the
    caller has established that only the set's code creates and uses their
    objects."""
    seen = seen if seen is not None else set()
    if name in seen or name not in base or name not in tree or name in admitted:
        return None
    seen.add(name)
    a, b = base[name], tree[name]
    if a.size != b.size:
        return _difference(name, f"{name} is {a.size} bytes in the base and {b.size} in the tree")
    if is_enum(a) and is_enum(b):
        before = {m[0]: m[1] for m in a.members}
        after = {m[0]: m[1] for m in b.members}
        changed = sorted(k for k in before if after.get(k, None) != before[k])
        return _difference(name, f"{name}'s enumerators differ: {', '.join(changed)}") if changed else None
    if a.members != b.members:
        before = {m[0]: m for m in a.members}
        after = {m[0]: m for m in b.members}
        changed = sorted(set(before) ^ set(after)) or sorted(k for k in before if before[k] != after.get(k))
        return _difference(name, f"{name}'s members differ: {', '.join(changed)}")
    changed_bits = [a.members[i][0] for i in sorted(a.bit_fields.keys() | b.bit_fields.keys())
                    if a.bit_fields.get(i) != b.bit_fields.get(i)]
    if changed_bits:
        return _difference(name, f"{name}'s bit-field widths or positions differ: {', '.join(changed_bits)}")
    for _member, _offset, type_name in a.members:
        # The member's own class, and every class that appears as a template
        # argument in the member's type (the elements of a container, stored in
        # memory owned by the container).
        held = type_name.removeprefix("const ").removeprefix("volatile ")
        candidates = set(TYPE_NAME.findall(held))
        if not held.endswith(("*", "&")):
            candidates.add(held.split("[", 1)[0])
        for candidate in sorted(candidates):
            nested = layout_difference(candidate, base, tree, seen, admitted)
            if nested is not None:
                return nested
    return None


def holders_of(name: str, layouts: dict[str, Layout]) -> set[str]:
    """Return the class and every class that contains it: as a member,
    through a pointer member, or as a template argument in a member's type, at
    any depth."""
    mentions = {other: {token for _m, _o, kind in layout.members for token in TYPE_NAME.findall(kind)}
                for other, layout in layouts.items()}
    found = {name}
    grown = True
    while grown:
        grown = False
        for other, tokens in mentions.items():
            if other not in found and tokens & found:
                found.add(other)
                grown = True
    return found


def used_only_by_the_set(name: str, unit: str, functions: Iterable[str], layouts: dict[str, Layout],
                         entered: Any, callers_of: Any, evidence: LocalEvidence, *,
                         public: Any = lambda _: False, reasons: list[str] | None = None) -> list[str] | None:
    """Return the reasons why the layout of a type private to `unit` can
    change, or None when that is not established; the reason that blocks it
    is added to `reasons`."""
    def unproven(reason: str) -> None:
        if reasons is not None:
            reasons.append(reason)
        return None

    if "(anonymous namespace)" not in name:
        return unproven("functions in another translation unit can use that type")
    containing = holders_of(name, layouts)
    functions = set(functions)
    if evidence.unowned:
        return unproven("the debug information does not identify every subprogram")
    for variable, types in evidence.statics:
        if types is None:
            return unproven(f"the debug information did not resolve the type of {variable}, a variable with "
                            "static or thread storage")
        if types & containing:
            return unproven(f"{variable}, a variable with static or thread storage, can hold the changed type")
    for function in sorted(functions | evidence.functions.keys()):
        if not entered(function):
            continue
        values = evidence.functions.get(function, evidence.functions.get(source_name(function)))
        if values is None:
            return unproven(f"the debug information does not describe reachable function {demangle(function)}")
        for variable, types in values:
            if types is None:
                return unproven(f"the type of {variable} in reachable function {demangle(function)} is unknown or opaque")
            if types & containing:
                return unproven(f"reachable host function {demangle(function)} has {variable} of the changed type "
                                "or of a type that can hold it")
    # A caller can also pass a pointer to an object without a typed local,
    # for example by passing the result of `new T` directly to a void* parameter.
    for function in sorted(functions):
        if (function in evidence.opaque_parameters or source_name(function) in evidence.opaque_parameters
                ) and not entered(function) and (public(function) or any(entered(c) for c in callers_of(function))):
            return unproven(f"{demangle(function)} accepts an opaque parameter from outside the set")
    taking = sorted(f for f in functions if type_names(f) & containing)
    for function in taking:
        if entered(function) or any(entered(caller) for caller in callers_of(function)):
            return unproven(f"{demangle(function)} takes the changed type and is reachable outside the set")
    return [f"it is declared in an unnamed namespace of {unit}, so only code in that unit can declare its type",
            "the unit's variables with static or thread storage do not contain an object of it or of a class "
            "that contains it",
            "the available debug information describes local types in each reachable host function; those functions do not use the type",
            "each function that takes it, or a class that contains it, as a parameter is delivered or called "
            "only from delivered code, and so is each caller of such a function: "
            + ", ".join(demangle(f) for f in taking)]


def object_content(path: pathlib.Path, defined: Defined) -> tuple[bytes, list[tuple]]:
    """Return an object's initial content in an object file: its bytes with
    each relocated field zeroed, and each relocation in it by its offset into
    the object, its kind and its target (a constant made by the compiler by
    its value, and any other target by name and addend)."""
    obj = object_file(path)
    index = defined.section_index
    if not 0 < index < len(obj.sections):
        raise refuse(defined.name, "the symbol does not identify a section in the object",
                     "provide an object with the definition in a section")
    section = obj.sections[index]
    start = defined.value
    if not 0 <= start <= section.size - defined.size:
        raise refuse(defined.name, "the symbol range does not fit in its section",
                     "provide the complete object and its symbol table")
    raw = bytearray(defined.size if section.type == elf_file.SHT_NOBITS else
                    obj.data[section.offset + start:section.offset + start + defined.size])
    fields = []
    for at, _width, kind, target, addend in obj.masked_fields(index, start, raw):
        if obj.spelling(target).startswith((".LC", ".rodata")):
            fields.append((at, kind, "constant", obj.constant_key(target, addend)))
        elif isinstance(target, int):
            fields.append((at, kind, obj.named_at(target, addend) or (obj.section_keys[target], addend)))
        else:
            fields.append((at, kind, (target, addend)))
    return bytes(raw), fields


def read_only(path: pathlib.Path, defined: Defined) -> bool:
    """Read the section flags of this definition. The loader also makes
    .data.rel.ro read-only after applying its relocations."""
    obj = object_file(path)
    index = defined.section_index
    return (0 < index < len(obj.sections) and (not obj.sections[index].flags & elf_file.SHF_WRITE
                                               or defined.section.startswith(".data.rel.ro")))



_LOADABLE: dict[str, set[str]] = {}


def loader_names(binary: pathlib.Path) -> set[str]:
    """Return the names resolved by the dynamic loader for a module loaded
    into the host: the executable's dynamic symbols and those of every library
    it needs."""
    key = str(binary)
    if key not in _LOADABLE:
        names: set[str] = set()
        objects = [str(binary)] + [line.split("=>")[1].split("(")[0].strip()
                                   for line in subprocess.run(["ldd", str(binary)], capture_output=True, text=True,
                                                              check=False).stdout.splitlines()
                                   if "=>" in line and "/" in line.split("=>")[1]]
        for path in objects:
            try:
                dynamic = elf_file.table_symbols(elf_file.read(pathlib.Path(path)), ".dynsym")
            except (OSError, elf_file.ElfError, struct.error, ValueError, IndexError):
                continue
            names |= {symbol.name.split("@")[0] for symbol in dynamic
                      if symbol.section != elf_file.SHN_UNDEF and symbol.name}
        _LOADABLE[key] = names
    return _LOADABLE[key]


TYPE_NAME = re.compile(r"(?:(?:[A-Za-z_]\w*|\(anonymous namespace\))::)*[A-Za-z_]\w*")
NOT_TYPES = {"const", "volatile", "unsigned", "signed", "long", "short", "int", "char", "bool", "void",
             "float", "double", "operator", "std", "decltype", "auto", "char16_t", "char32_t", "wchar_t",
             "anonymous", "namespace"}


def type_names(symbol: str) -> set[str]:
    """Return the qualified names of the types in a function's demangled name:
    the function's class (or its namespace, although a namespace does not
    have a layout) with that class's template arguments, the function's own
    template arguments, and its parameter types. The function's own name is
    excluded, and so is the return type shown before the name of a demangled
    template function."""
    text = re.sub(r"\s*\[clone [^\]]*\]", "", demangle(symbol))
    head, parameters = split_signature(text)
    depth = 0
    start = 0
    for index, char in enumerate(head):
        if char in "<({":
            depth += 1
        elif char in ">)}":
            depth -= 1
        elif char == " " and depth == 0 and not head.startswith("operator", max(0, index - 8)):
            start = index + 1
    scope, own = split_scope(head[start:])
    texts = [parameters, scope or ""]
    if "<" in own:
        texts.append(own[own.index("<"):])
    return {name for text in texts for name in TYPE_NAME.findall(text) if name not in NOT_TYPES}


def held_types(name: str, layouts: dict[str, "Layout"]) -> set[str]:
    """Return the classes contained in a class, as members or as template
    arguments in members' types, at any depth, in the way layout_difference
    follows them."""
    found: set[str] = set()
    work = [name]
    while work:
        current = work.pop()
        for _member, _offset, type_name in layouts.get(current, Layout(current, None, [])).members:
            for held in TYPE_NAME.findall(type_name):
                if held in layouts and held not in found and held != name:
                    found.add(held)
                    work.append(held)
    return found


def declared_in_project(name: str, repository: pathlib.Path) -> bool:
    """Return whether a qualified name is a class, struct, union or enum
    declared in the source tree (its last component, found in a header or a
    unit), so that the tree can change its layout. Namespaces and library
    types are excluded."""
    scope, last = split_scope(name)
    if not re.fullmatch(r"[A-Za-z_]\w*", last) or last in NOT_TYPES:
        return False

    def declares(pattern: str) -> bool:
        found = subprocess.run(["git", "-C", str(repository), "grep", "-l", "-E", pattern, "--", "*.h", "*.cpp"],
                               capture_output=True, text=True, check=False)
        return bool(found.stdout.strip())

    # A library type whose last component matches a project type
    # (QHashPrivate::Node) is excluded by requiring the outermost scope to be
    # declared in the project too.
    outer = name.split("::", 1)[0] if scope else None
    if outer is not None and outer != "(anonymous namespace)" \
            and not declares(rf"\b(namespace|class|struct)\s+{re.escape(outer)}\b"):
        return False
    return declares(rf"\b(class|struct|union|enum)(\s+class)?\s+{re.escape(last)}\b")


def named_not_delivered(named: Iterable[str], members: dict[str, Any], adapters: dict[str, str],
                        optimized_only: list[str], tree_only: list[str], base_only: list[str],
                        left: list[str], delivered_earlier: dict[str, str]) -> list[dict[str, str]]:
    """Return each function given by symbol by the operator and not bound by
    the delivery, with the reason."""
    found = []
    for name in sorted(n for n in named if not n.startswith("@")):
        if name in members or name in adapters:
            continue
        if name in delivered_earlier:
            why = f"earlier delivery {delivered_earlier[name]} already runs the verified code"
        elif name in optimized_only:
            why = "its optimized code differs, and the source comparison does not explain why"
        elif name in tree_only:
            why = "only the tree has it: the module takes it as its own code where the delivered code calls it"
        elif name in left:
            why = "left at the host's version"
        elif name in base_only:
            why = "only the base has it, and it is unreachable once the set is bound"
        else:
            why = "its source is unchanged and it does not contain an inlined copy of any function changed in source"
        found.append({"name": name, "why": why})
    return found


def source_name(name: str) -> str:
    """Return a function's name without the suffixes given by GCC to its
    clones and parts (.isra.0, .constprop.0, .part.0, .cold); an unoptimized
    object does not contain such names."""
    while True:
        stripped = re.sub(r"\.(part|isra|constprop|cold|lto_priv|localalias)(\.\d+)?$", "", name)
        if stripped == name:
            return name
        name = stripped


def base_only_outcome(reached: list[str], is_chosen: bool, has_adapter: bool) -> str:
    """Return the delivery's outcome for a function that exists in the base
    and not in the tree, given the code that can still call it once the set
    is bound (`reached`): "unreachable" when `reached` is empty; "left" when
    the operator did not choose it, so it stays at the host's version together
    with its callers, as an unchosen changed function does; "adapter" when an
    adapter is given; otherwise "refused". A chosen base-only function called
    by a "left" one is decided by its own outcome, with the left one among its
    callers."""
    if not reached:
        return "unreachable"
    if not (is_chosen or has_adapter):
        return "left"
    return "adapter" if has_adapter else "refused"


def scope_of(symbol: str) -> str | None:
    """Return the class of a member function, from its demangled name."""
    head, _ = split_signature(demangle(symbol))
    scope, _ = split_scope(head)
    return scope


# ---------------------------------------------------------------------------
# The executable's data words and the functions that read them.

_DISASSEMBLY: dict[str, str] = {}


def disassembly(image: HostImage) -> str:
    """Return the executable's disassembly; it is read once."""
    key = str(image.binary)
    if key not in _DISASSEMBLY:
        _DISASSEMBLY[key] = subprocess.run(["objdump", "-d", "-w", "--no-show-raw-insn", key],
                                           capture_output=True, text=True, check=True).stdout
    return _DISASSEMBLY[key]

def words_holding(image: HostImage, symbol: HostSymbol) -> list[int]:
    """Return the link-time addresses of the executable's data words relocated
    by the loader to hold the function's address."""
    return sorted(use.site for use in image.uses_of(symbol) if use.how == "address" and use.function is None
                  and use.target_offset == 0)


def planned_address_words(image: HostImage, member: HostSymbol) -> list[dict[str, Any]]:
    """Return the selected function and its relocated words, as offsets in
    the executable."""
    held = words_holding(image, member)
    readers = readers_of(image, held)
    coordinates = {"member": member.name, "caller": "", "functionOffset": f"{member.address:#x}"}
    # The resolver needs a name for relocations that refer to a dynamic
    # symbol. Use one only when it identifies the selected address in the
    # executable; a local function can share a name with another definition.
    dynamic = {s.address for s in image.lookup(member.name) if s.kind == "FUNC" and s.dynamic}
    if member.dynamic and dynamic == {member.address}:
        coordinates["functionSymbol"] = member.name
    return [dict(coordinates, offset=f"{address:#x}", readBy=readers.get(address, [])) for address in held]


def word_table_rows(words: Iterable[dict[str, Any]], symbols: dict[str, str], host_base: int) -> list[str]:
    """Return the table rows of the address words as X(...) operands; the
    shell formats them for the host's slot resolver."""
    rows = []
    for word in words:
        function = host_base + int(word["functionOffset"], 16)
        dynamic = json.dumps(word.get("functionSymbol", ""))
        rows.append(f'    X({json.dumps(word["caller"])}, {json.dumps(word["member"])}, {dynamic}, '
                    f'{symbols[word["member"]]}, {host_base:#x}ULL, {word["offset"]}ULL, {function:#x}ULL)')
    return rows


def readers_of(image: HostImage, addresses: Iterable[int]) -> dict[int, list[str]]:
    """Return, for each word, the functions whose instructions read it, from
    the disassembly's RIP-relative references."""
    wanted = {f"{address:x}": address for address in addresses}
    readers: dict[int, set[str]] = {address: set() for address in wanted.values()}
    if not wanted:
        return {}
    header = re.compile(r"^([0-9a-f]+) <(.+)>:$")
    comment = re.compile(r"#\s+([0-9a-f]+) <")
    current = None
    for line in disassembly(image).splitlines():
        match = header.match(line)
        if match:
            current = image.owner_of(match.group(2).split("@")[0])
            continue
        match = comment.search(line)
        if match and match.group(1) in wanted and current is not None:
            readers[wanted[match.group(1)]].add(current)
    return {address: sorted(names) for address, names in readers.items()}


# ---------------------------------------------------------------------------
# Delivery modules already bound in the host.

DELIVERY_PREFIX = "inline patch: delivery"


@dataclasses.dataclass
class EarlierDelivery:
    """A bound delivery, with the inputs and assembly of its units and the
    addresses of its code and state."""
    module_id: str
    path: str
    units: dict[str, str | None]                # unit path -> compiled identity, if recorded
    members: dict[str, dict[str, Any]]          # host name -> role and replacement address
    definitions: dict[str, tuple[int, str, bool, str | None]]  # name -> (address, kind, local, source file)
    dependencies: tuple[str, ...] = ()          # earlier modules it reached directly
    changed_objects: tuple[str, ...] = ()      # the module's own state that differs from its initial bytes
    identity: dict[str, Any] = dataclasses.field(default_factory=dict)
    mapped: tuple[int, int] | None = None
    history: delivery_history.History | None = None
    # An offline fixture reads its own file. Live planning supplies a
    # PinnedMapping, an open descriptor that stays valid for every ELF read of
    # this plan.
    pin: elf_file.PinnedMapping | None = None
    binding_ids: tuple[str, ...] = ()
    words: tuple[dict[str, Any], ...] = ()

    @property
    def image_file(self) -> pathlib.Path:
        return self.pin.file if self.pin else pathlib.Path(self.path)


def file_definitions(path: str) -> dict[str, tuple[int, str, bool, str | None]]:
    """Return the functions and objects defined in a module's .symtab, by
    name: the value (the address, for a module mapped at its link address),
    the kind, whether the symbol is local, and the source of the FILE symbol
    before it. The symbols are read as HostImage reads them, so a symbol with
    hidden visibility, which the linker places after an unnamed FILE symbol,
    is not local and has no source."""
    found: dict[str, tuple[int, str, bool, str | None]] = {}
    for symbol in HostImage(pathlib.Path(path)).symbols:
        if symbol.kind in ("FUNC", "OBJECT") and not symbol.name.startswith("__qtra_"):
            found.setdefault(symbol.name, (symbol.address, symbol.kind, symbol.local, symbol.file))
    return found


def earlier_deliveries(client: Any, pid: int, opened: ExitStack) -> list[EarlierDelivery]:
    """Return every bound delivery module of the host, read from its status
    (run under its declared executor) and from its file. A module that is not
    mapped at its link address makes the plan refuse, because the symbol
    values in its file would not be its addresses."""
    found = []
    for module in client.request("module.list"):
        if not str(module.get("name", "")).startswith(DELIVERY_PREFIX):
            continue
        status = run_module(client, str(module["id"]), {"action": "status"})
        if not status.get("bound"):
            continue
        path = str(module.get("path"))
        if not status.get("placed"):
            raise refuse(f"module {module['id']}", "an earlier delivery is bound but is not mapped at the address "
                         "it was linked for", "release it, or deliver without its defined names")
        addresses = {int(row["replacement"], 16) for group in ("members", "words")
                     for row in status.get(group, ()) if row.get("replacement")}
        if not addresses:
            raise refuse(f"module {module['id']}", "its status does not identify a replacement address in the module",
                         "report a mapped address from the running module")
        try:
            pinned = opened.enter_context(elf_file.pinned_mapping(pid, pathlib.Path(path), addresses=addresses))
        except (OSError, elf_file.ElfError) as exc:
            raise refuse(f"module {module['id']}", str(exc), "use the actual mapped delivery file") from exc
        identity = status.get("identity") or {}
        found.append(EarlierDelivery(
            module_id=str(module["id"]), path=path,
            units={u["unit"]: u.get("compiledIdentity") for u in identity.get("units", [])},
            members={m["name"]: {"role": (identity.get("members") or {}).get(m["name"], m["role"]),
                                 "replacement": int(m["replacement"], 16),
                                 "host": int(m["host"], 16) if m.get("host") else None}
                     for m in status.get("members", [])},
            definitions=file_definitions(str(pinned.file)), dependencies=tuple(identity.get("usesDeliveries", [])),
            changed_objects=tuple(status.get("ownChanged", [])), identity=identity, mapped=(pinned.ranges[0][0], pinned.ranges[-1][1]),
            pin=pinned, binding_ids=tuple(str(i) for i in status.get("bindingIds", [])),
            words=tuple(status.get("words", []))))
    return found


def current_deliveries(earlier: list[EarlierDelivery], identities: dict[str, str]) -> set[str]:
    current = {d.module_id for d in earlier if d.units and all(
        identity is not None and identities.get(unit) == identity for unit, identity in d.units.items())}
    while True:
        verified = {d.module_id for d in earlier if d.module_id in current and set(d.dependencies) <= current}
        if verified == current:
            return current
        current = verified


class EarlierDeliveryRefused(PatchRefused):
    def __init__(self, reasons: list[dict[str, str]], earlier: Iterable[EarlierDelivery]) -> None:
        super().__init__(reasons)
        self.earlier_deliveries = earlier_history(earlier)
        self.supersession: dict[str, Any] | None = None


def earlier_refusal(delivery: EarlierDelivery, name: str,
                    earlier: Iterable[EarlierDelivery] | None = None) -> EarlierDeliveryRefused:
    state = (f"; it holds changed state in {', '.join(delivery.changed_objects)}"
             if delivery.changed_objects else "")
    return EarlierDeliveryRefused([{
        "name": name,
        "reason": f"earlier delivery {delivery.module_id} is still bound and its compiled code and inputs "
                  f"have not been verified against the tree{state}",
        "remedy": "verify its inputs or arrange to replace the earlier delivery while preserving its state",
    }], [delivery] if earlier is None else earlier)


def earlier_history(earlier: Iterable[EarlierDelivery]) -> list[dict[str, Any]]:
    return [{"moduleId": d.module_id, "sameTree": False, "historical": d.history.to_json()}
            for d in earlier if d.history is not None]


def historical_dependencies(earlier: list[EarlierDelivery]) -> None:
    """Check linked references against the verified sections of the earlier
    modules and against the host entries reported as bound by them. A
    reference to a host entry is an observation about today's bindings, not a
    direct link."""
    ranges = {d.module_id: delivery_history.allocated_ranges(d.image_file) for d in earlier}
    local_proof = {d.module_id: bool(d.history and d.history.verified and d.history.mapped) for d in earlier}
    # Check all local replays before propagating a dependency's issue, so the
    # results do not depend on the order of the modules in the host's list.
    outgoing: dict[str, set[str]] = {}
    for delivery in earlier:
        history = delivery.history
        if history is None:
            continue
        recorded = delivery.identity.get("usesDeliveries")
        history.recordedDependencies = list(recorded) if recorded is not None else None
        calls = delivery_history.references(delivery.image_file)
        own_calls_to_changed_definitions(delivery, calls)
        linked: set[str] = set()
        for other in earlier:
            if other is delivery:
                continue
            entries = {m["host"]: n for n, m in other.members.items() if m.get("host") and m["role"] == "entry"}
            direct, host_entries = [], []
            for at, target, kind in sorted(calls):
                if any(lo <= target < hi for lo, hi in ranges[other.module_id]):
                    direct.append({"at": hex(at), "target": hex(target), "kind": kind})
                if target in entries and kind == "branch":
                    host_entries.append({"at": hex(at), "target": hex(target), "member": entries[target]})
            if direct or host_entries:
                history.dependencies.append({"moduleId": other.module_id, "linkedReferences": direct,
                                             "currentHostEntryCalls": host_entries})
            if direct:
                linked.add(other.module_id)
        outgoing[delivery.module_id] = linked | set(recorded or ())
    verified = {key for key, proven in local_proof.items() if proven}
    while True:
        remaining = {key for key in verified if outgoing.get(key, set()) <= verified}
        if verified == remaining:
            break
        verified = remaining
    for delivery in earlier:
        if delivery.history is not None:
            for dependency in sorted(outgoing[delivery.module_id] - verified):
                delivery.history.missing.append(f"verified mapped image for earlier dependency {dependency}")


def own_calls_to_changed_definitions(delivery: EarlierDelivery, calls: set[tuple[int, int, str]]) -> None:
    """Record, for each changed definition of the earlier image, the calls to
    it from that image, including the calls to its local helpers. A new
    binding at a host entry would not redirect these calls."""
    rows = delivery.history.proposed.values()
    changed = {delivery.definitions[name][0]: (name, row)
               for row in rows for name in row.get("changedLinkedDefinitions", {})}
    assembly = elf_file.read(delivery.image_file)
    defined = [(s.value, s.value + s.size, s.name) for s in elf_file.symbols(assembly)
               if s.table == ".symtab" and s.size and s.name in delivery.definitions
               and delivery.definitions[s.name][1] == "FUNC"]
    for at, target, kind in sorted(calls):
        if target not in changed:
            continue
        name, row = changed[target]
        owner = next(((start, symbol) for start, end, symbol in defined if start <= at < end), None)
        row.setdefault("referencesToChangedDefinitions", []).append({
            "at": hex(at), "caller": owner[1] if owner else None,
            "callerAddress": hex(owner[0]) if owner else None,
            "target": name, "targetAddress": hex(target), "kind": kind})


def verify_earlier_history(earlier: list[EarlierDelivery], image: HostImage,
                           build_dir: pathlib.Path, workdir: pathlib.Path, repository: pathlib.Path,
                           graph: dict[str, Any], assembly_paths: dict[str, pathlib.Path],
                           entries: list[CompileEntry] | None = None) -> None:
    """Verify an independently checked historical baseline for each earlier
    delivery that does not record a compiled identity for every unit. The
    result is never passed to current_deliveries as a compiled identity."""
    legacy = [d for d in earlier if not d.units or not all(d.units.values())]
    if not legacy:
        return
    outputs = {o["output"].split(".dir/", 1)[-1].removesuffix(".o"): o["output"]
               for o in graph["objects"] if o.get("output")}
    with tempfile.TemporaryDirectory(prefix="history-", dir=workdir) as temp:
        for index, delivery in enumerate(legacy):
            scratch = pathlib.Path(temp) / str(index)
            scratch.mkdir()
            path = pathlib.Path(delivery.path)
            delivery.history = delivery_history.verify(path, delivery.identity, delivery.members,
                                                        delivery.changed_objects, repository, build_dir,
                                                        scratch, outputs, mapped=delivery.mapped is not None,
                                                        image_file=delivery.image_file)
            try:
                compare_proposed_delivery(delivery, image, assembly_paths, scratch)
            except (OSError, ValueError, BuildOracleError, subprocess.SubprocessError) as exc:
                delivery.history.proposed["comparisonError"] = {"reason": str(exc)}
            if entries is not None:
                compare_proposed_layouts(delivery, entries, graph, repository, scratch)
        historical_dependencies(earlier)


def compare_proposed_delivery(delivery: EarlierDelivery, image: HostImage,
                              assembly_paths: dict[str, pathlib.Path], scratch: pathlib.Path) -> None:
    history = delivery.history
    for unit, checks in history.units.items():
        current = assembly_paths.get(unit)
        if current is None:
            history.proposed[unit] = {"missing": "the proposed build did not supply this unit's assembly"}
            continue
        older, selected = delivery_history.retained_assembly(pathlib.Path(delivery.path), unit)
        if not older.is_file() or not selected.is_file():
            history.proposed[unit] = {"missing": "the historical full or selected assembly is absent"}
            continue
        previous, proposed = older.read_bytes(), current.read_bytes()
        report: dict[str, Any] = {"assemblyMatches": previous == proposed}
        history.proposed[unit] = report
        if previous == proposed:
            continue
        objects = [scratch / (pathlib.Path(unit).stem + suffix) for suffix in (".old.o", ".proposed.o")]
        for source, output in zip((older, current), objects):
            run_command([checks["compiler"], "-c", str(source), "-o", str(output)], scratch)
        left, right = map(defined_in, objects)
        extraction = AssemblyUnit(selected.read_text())
        changed = {}
        for name in sorted(extraction.types.keys() & delivery.definitions.keys()):
            a, b = left.get(name), right.get(name)
            if not a:
                continue
            if not b or a.kind != b.kind:
                changed[name] = "not emitted as the same kind of symbol"
            elif a.kind == "FUNC" and not same_code(image, a, b, *objects):
                changed[name] = "instructions or their references differ"
            elif a.kind == "OBJECT" and (a.size != b.size or object_content(objects[0], a) != object_content(objects[1], b)):
                changed[name] = "object size, initial data or relocations differ"
        report["changedLinkedDefinitions"] = changed


def compare_proposed_layouts(delivery: EarlierDelivery, entries: list[CompileEntry],
                             graph: dict[str, Any], repository: pathlib.Path, scratch: pathlib.Path) -> None:
    """Compare the retained layout analysis with DWARF from the proposed
    build. Unlike the linked object sizes, the retained debug analysis is not
    a measurement of a live object."""
    history = delivery.history
    for unit in history.units:
        report = history.proposed.setdefault(unit, {})
        layout_name = pathlib.Path(unit).stem + ".tree.o"
        path = pathlib.Path(delivery.path).parent / "layout" / layout_name
        if not path.is_file():
            report["layoutEvidenceMissing"] = str(path)
            continue
        try:
            entry, _ = unit_entry(entries, graph, repository, unit)
            out = scratch / layout_name
            compile_unit(entry, repository / unit, out, LAYOUT_OPTIONS, None, repository)
            old, new = layouts_in(path), layouts_in(out)
        except (OSError, ValueError, BuildOracleError, PatchRefused) as exc:
            report["layoutEvidenceMissing"] = str(exc)
            continue
        if not old or not new:
            report["layoutEvidenceMissing"] = f"complete type layouts in {path if not old else out}"
            continue
        report["layoutDifferences"] = {
            name: str(difference) for name in sorted(old.keys() & new.keys())
            if (difference := layout_difference(name, {name: old[name]}, {name: new[name]})) is not None}


class ImageWithDeliveries:
    """A view of the HostImage that resolves names to the code and state of
    verified earlier deliveries, and refuses a name that would depend on a
    bound delivery that was not verified."""

    def __init__(self, image: HostImage, host_base: int, earlier: list[EarlierDelivery],
                 current: set[str]) -> None:
        self.image = image
        self.host_base = host_base
        self.earlier = earlier
        self.current = current
        self.taken: dict[str, str] = {}      # name -> id of the earlier delivery that supplied it

    def __getattr__(self, attribute: str) -> Any:
        return getattr(self.image, attribute)

    def lookup(self, name: str, file: str | None = None) -> list[HostSymbol]:
        found = self.image.lookup(name, file)
        for delivery in self.earlier:
            member = delivery.members.get(name)
            if member is None:
                continue
            if delivery.module_id not in self.current:
                raise earlier_refusal(delivery, name)
            self.taken[name] = delivery.module_id
            if member["role"] in ("rebuilt", "word"):
                own = next((s for s in found if s.kind == "FUNC"), None)
                return [HostSymbol(name, member["replacement"] - self.host_base, 0, "FUNC",
                                   own.local if own else False, False, False, False, own.file if own else None)]
        if found:
            return found
        for delivery in self.earlier:
            if name in delivery.definitions:
                address, kind, local, source = delivery.definitions[name]
                if local and file is not None and source != file:
                    continue
                if delivery.module_id not in self.current:
                    raise earlier_refusal(delivery, name)
                self.taken[name] = delivery.module_id
                return [HostSymbol(name, address - self.host_base, 0, kind, local, False, False, False, source)]
        return []


def module_imports(client: Any, pid: int, earlier: list[EarlierDelivery]) -> dict[str, list[str]]:
    """Return the undefined symbols of each loaded module, read from the
    mapped files and not from files rebuilt at the same paths."""
    held = {d.module_id: d.image_file for d in earlier}
    imports: dict[str, list[str]] = {}
    for module in client.request("module.list"):
        path = module.get("path")
        module_id = str(module["id"])
        try:
            with ExitStack() as opened:
                image = held.get(module_id)
                if image is None:
                    image = opened.enter_context(elf_file.pinned_mapping(pid, pathlib.Path(path), addresses=())).file
                dynamic = elf_file.table_symbols(elf_file.read(pathlib.Path(image)), ".dynsym")
        except (OSError, TypeError, elf_file.ElfError, struct.error, ValueError, IndexError) as exc:
            raise refuse(f"module {module_id}", f"could not verify imports of {path}: {exc}",
                         "provide the file mapped by that module before checking its imports") from exc
        imports[path] = [symbol.name.split("@")[0] for symbol in dynamic
                         if symbol.section == elf_file.SHN_UNDEF and symbol.name]
    return imports


def data_readers(image: HostImage, symbol: HostSymbol) -> list[str]:
    """Return the functions that refer to an object at any offset into it,
    from the disassembly's RIP-relative references; objdump labels these
    references <object> or <object+0x..>."""
    pattern = re.compile(rf"<{re.escape(symbol.name)}(\+0x[0-9a-f]+)?>")
    header = re.compile(r"^([0-9a-f]+) <(.+)>:$")
    current = None
    readers: set[str] = set()
    for line in disassembly(image).splitlines():
        match = header.match(line)
        if match:
            current = image.owner_of(match.group(2).split("@")[0])
            continue
        if current is not None and "#" in line and pattern.search(line.split("#", 1)[1]):
            readers.add(current)
    return sorted(readers)


# ---------------------------------------------------------------------------
# The base.

def base_candidates(repository: pathlib.Path, record: dict, executable: pathlib.Path,
                    units: list[str]) -> list[str]:
    """Return the commits the host may have been built from, newest first: the
    newest commit not younger than its executable, then each earlier commit
    that changed a unit. Only the commits where every header blob of the
    host's record matches are kept. The search serves a host whose hello does
    not report builtFrom."""
    before = f"@{int(executable.stat().st_mtime)}"
    newest = git(repository, "rev-list", "-1", f"--before={before}", "HEAD").split()
    touching = git(repository, "rev-list", f"--before={before}", "HEAD", "--", *units).split()
    ordered = list(dict.fromkeys(newest + touching))
    headers = {name.removeprefix("source:"): entry["blob"] for name, entry in record.get("headers", {}).items()
               if name.startswith("source:") and entry.get("blob")}
    kept = []
    for commit in ordered:
        listed = git(repository, "ls-tree", "-r", commit, "--", *sorted(headers), check=False)
        at = {}
        for line in listed.splitlines():
            meta, _, path = line.partition("\t")
            parts = meta.split()
            if len(parts) == 3:
                at[path] = parts[2]
        if all(at.get(path) == blob for path, blob in headers.items()):
            kept.append(commit)
    return kept


def base_unit(repository: pathlib.Path, record: dict, commit: str, unit: str) -> tuple[str, bytes]:
    """Return the blob id and the exact source recorded for `unit`, even for
    an uncommitted unit."""
    if "sourceBlobs" in record or "revision" in record:
        blob = record.get("sourceBlobs", {}).get(f"source:{unit}")
        if not isinstance(blob, str) or not re.fullmatch(r"[0-9a-f]{40}(?:[0-9a-f]{24})?", blob):
            raise refuse(unit, "the running executable's interface record does not give a valid source blob",
                         "supply an interface record that identifies the exact source used by this build")
    else:
        # A record without sourceBlobs or revision: the candidate commit's unit
        # is tested.
        blob = git(repository, "rev-parse", "--verify", f"{commit}:{unit}", check=False).strip()
    done = subprocess.run(["git", "-C", str(repository), "cat-file", "blob", blob], capture_output=True)
    if done.returncode != 0:
        raise refuse(unit, f"the base source blob {blob or f'{commit}:{unit}'} is unavailable in {repository}",
                     "restore the exact recorded blob from the repository used to build the running host")
    return blob, done.stdout


def unit_entry(entries: list[CompileEntry], graph: dict[str, Any], repository: pathlib.Path,
               unit: str) -> tuple[CompileEntry, str]:
    """Return the host build's compilation of a unit, and the path of the
    unit's object as listed in the inline graph."""
    # Matched by the object's name, the unit's path in its tree, because the
    # host may have been built from another checkout than the tree's.
    for item in graph["objects"]:
        if item.get("output", "").endswith(f"/{unit}.o"):
            return entry_for_output(entries, item["output"]), item["output"]
    raise refuse(unit, "the host's build did not compile this unit", "give a unit of the host's own target")


def compile_unit(entry: CompileEntry, source: pathlib.Path, output: pathlib.Path,
                 options: list[str], overlay: pathlib.Path | None, repository: pathlib.Path,
                 mode: str = "compile", unit: str | None = None) -> list[str]:
    """Compile `source` with the build's context for `entry`, and return the
    command. With `overlay`, the host's headers are found first: a base unit
    written elsewhere finds the headers beside it in its own directory as they
    were in the host's build, then the tree's."""
    extra = list(options)
    if overlay is not None and unit is not None:
        directory = pathlib.Path(unit).parent
        extra += ["-iquote", str(overlay / directory), "-iquote", str(repository / directory)]
    command = derive_unit_command(entry, mode, output, source=source, extra=extra)
    if overlay is not None:
        command = module_interface.search_path_with(command, overlay, repository, entry.directory)
    run_command(command, entry.directory)
    return command


PREPROCESSED_CXX = ["-x", "c++-cpp-output"]


# glibc's checked wrappers (_FORTIFY_SOURCE, on by default for an optimized
# build with toolchains such as Ubuntu's) count a call's arguments in a branch
# removed only by optimization. Compiled without optimization, as the
# comparison is, every open() call then fails to compile with
# __open_too_many_args. Both sides of a comparison are preprocessed the same
# way, and the wrappers belong to glibc, so leaving them out does not change
# any result of a comparison.
COMPARISON_PREPROCESS_OPTIONS = ANALYSIS_OPTIONS + ["-U_FORTIFY_SOURCE"]


def compile_for_source_comparison(entry: CompileEntry, source: pathlib.Path, output: pathlib.Path,
                                  overlay: pathlib.Path | None, repository: pathlib.Path, unit: str,
                                  options: list[str] = SOURCE_OPTIONS) -> None:
    """Compile a unit for the source comparison: without optimization, so
    out-of-line bodies are exposed, and from the same preprocessed source as
    the build, apart from glibc's checked wrappers
    (COMPARISON_PREPROCESS_OPTIONS)."""
    preprocessed = output.with_suffix(".ii")
    try:
        compile_unit(entry, source, preprocessed, COMPARISON_PREPROCESS_OPTIONS, overlay, repository,
                     mode="preprocess", unit=unit)
        compile_unit(entry, preprocessed, output, options + PREPROCESSED_CXX, None, repository)
    finally:
        preprocessed.unlink(missing_ok=True)


def delivery_assembly(entry: CompileEntry, source: pathlib.Path, output: pathlib.Path,
                      repository: pathlib.Path) -> str:
    """Compile the unit to the assembly used by extraction, and return a
    digest that identifies the assembly, its preprocessed input and its layout
    options.

    Type declarations and layout options can change how another unit uses
    this unit's objects, even when the instructions in this unit stay the
    same.
    """
    preprocessed = output.with_suffix(".ii")
    try:
        compile_unit(entry, source, preprocessed, REBUILD_OPTIONS, None, repository, mode="preprocess")
        compile_unit(entry, preprocessed, output, REBUILD_OPTIONS + PREPROCESSED_CXX, None, repository,
                     mode="assemble")
        with preprocessed.open("rb") as text, output.open("rb") as asm:
            return hashlib.sha256(hashlib.file_digest(text, "sha256").digest()
                                  + hashlib.file_digest(asm, "sha256").digest()
                                  + module_interface.layout_digest(entry.arguments).encode()).hexdigest()
    finally:
        preprocessed.unlink(missing_ok=True)


# ---------------------------------------------------------------------------
# The plan.

@dataclasses.dataclass
class Delivery:
    # The commit used by the proof, and every candidate kept by the search. The
    # commits between them did not change the text of the units compiled into
    # the host, so each reproduces the host equally and any of them is a
    # correct base.
    base: str
    baseFrom: str
    baseCandidates: list[str]
    units: list[dict[str, Any]]
    members: list[dict[str, Any]]
    words: list[dict[str, Any]]
    adapters: list[dict[str, Any]]
    left: list[str]
    startOnly: list[str]
    # Unselected host functions with optimized differences not explained by
    # the source comparison or the inline graph. They stay at the host's version.
    optimizedOnlyDifferences: list[str]
    unreachable: list[dict[str, Any]]
    retired: list[dict[str, Any]]
    # Objects missing from the tree that are read only by host code not
    # replaced by this delivery.
    retiredElsewhere: list[dict[str, Any]]
    changedObjects: list[dict[str, Any]]
    own: list[dict[str, Any]]
    layouts: list[dict[str, Any]]
    acceptHeaders: list[str]
    notReached: list[str]
    # Functions given by the operator that are not members, each with the
    # reason.
    namedNotDelivered: list[dict[str, str]] = dataclasses.field(default_factory=list)
    # Delivery modules already bound in the host, each with the functions of
    # this plan already run by it at the tree's version (these are not taken
    # again), and the names resolved into it by the new code.
    earlierDeliveries: list[dict[str, Any]] = dataclasses.field(default_factory=list)
    module: str | None = None

    def to_json(self) -> dict[str, Any]:
        return dataclasses.asdict(self)


def plan_delivery(client: Any, *, units: list[str], build_dir: pathlib.Path, workdir: pathlib.Path,
                  functions: Iterable[str] = (), adapters: dict[str, str] | None = None,
                  adapter_sources: Iterable[pathlib.Path] = (), precondition: str | None = None,
                  at_bind: str | None = None, dry_run: bool = True) -> Delivery:
    """Plan the delivery of `units` into the host connected to `client`, and
    with dry_run false build its module, without changing the host."""
    try:
        image, graph, _manifest, hello = host_evidence(client)
        with ExitStack() as opened:
            earlier = earlier_deliveries(client, int(hello["pid"]), opened)
            return _plan_units(client, image, graph, hello, earlier, units, build_dir, workdir,
                               set(functions), dict(adapters or {}), adapter_sources, precondition, at_bind, dry_run)
    except elf_file.MappingChanged as exc:
        raise refuse("ELF input", str(exc), "repeat verification with a stable file") from exc
    except elf_file.ElfError as exc:
        raise refuse("ELF evidence", str(exc), "provide the intact, supported objects from the host build") from exc


def _plan_units(client: Any, image: HostImage, graph: dict[str, Any], hello: dict[str, Any],
                earlier: list[EarlierDelivery], units: list[str], build_dir: pathlib.Path, workdir: pathlib.Path,
                named: set[str], adapters: dict[str, str], adapter_sources: Iterable[pathlib.Path],
                precondition: str | None, at_bind: str | None, dry_run: bool) -> Delivery:
    pid = int(hello["pid"])
    record = module_interface.read(image.binary)
    if record is None:
        raise refuse("host", "the host's executable does not have an interface record",
                     "a host built with the module check records one")
    repository = dict(module_interface.trees(build_dir))["source"]
    entries = load_database(build_dir / "compile_commands.json")
    workdir.mkdir(parents=True, exist_ok=True)
    overlay = module_interface.overlay(record, repository, workdir / "host-headers", historical=True)

    # 1 and 2: the base, proved by reproducing the host's code.
    reported_commit = (hello.get("builtFrom") or {}).get("commit")
    recorded_commit = (record.get("revision") or {}).get("commit")
    if recorded_commit and reported_commit and recorded_commit != reported_commit:
        raise refuse("base", "hello and the running executable's record report different revisions",
                     "use the interface record and hello from the same running build")
    built_from = recorded_commit or reported_commit
    # The search serves a host whose hello does not report builtFrom
    # (base_candidates).
    candidates = [built_from] if built_from else base_candidates(repository, record, image.binary, units)
    base_from = "hello.builtFrom" if reported_commit else "record.revision" if recorded_commit else "searched"
    compiled: dict[str, dict[str, Any]] = {}
    base = None
    trials: list[str] = []
    for commit in candidates:
        proved = True
        for unit in units:
            entry, output = unit_entry(entries, graph, repository, unit)
            blob, source = base_unit(repository, record, commit, unit)
            place = workdir / "base" / commit[:12] / unit
            place.parent.mkdir(parents=True, exist_ok=True)
            place.write_bytes(source)
            obj = place.with_suffix(".o")
            compile_unit(entry, place, obj, ANALYSIS_OPTIONS, overlay, repository, unit=unit)
            file = pathlib.Path(unit).name
            for name, defined in defined_in(obj).items():
                if defined.kind != "FUNC" or defined.binding == "WEAK":
                    continue
                hosts = [s for s in image.lookup(name) if s.kind == "FUNC" and (not s.local or s.file == file)]
                if not hosts:
                    continue
                difference = reproduction_difference(image, hosts[0], obj, defined.section)
                if difference is not None:
                    trials.append(f"{commit[:12]} {unit} {name}: {difference}")
                    proved = False
                    break
            if not proved:
                break
            compiled[unit] = {"entry": entry, "output": output, "base": obj, "baseSource": place,
                              "baseBlob": blob}
        if proved:
            base = commit
            break
    if base is None:
        raise refuse("base", "the base did not reproduce the host's code "
                     f"(tried {len(candidates)} revisions: {'; '.join(trials[:6])})",
                     "supply the source, headers, and compiler settings used for the running executable")

    # 3: what changed in source, and the set.
    #
    # Compiling without optimization exposes changes in bodies inlined or
    # cloned by the optimizer. Preprocess with the build's own options so
    # branches selected by __OPTIMIZE__ and similar macros are compared too.
    # Changes found this way and the host copies in the inline graph explain
    # some optimized differences. The others may change behavior or be a
    # consequence of optimization; the planner does not assume that they are
    # equivalent.
    optimized_differs: set[str] = set()
    source_changed: set[str] = set()
    tree_only: list[str] = []
    base_only: list[str] = []
    # The names defined by the tree's unoptimized units. A function changed in
    # source that is not among them was removed, and its host copies are
    # decided in step 5, like the other functions missing from the tree, and
    # not taken from the tree.
    tree_source_names: set[str] = set()
    unit_reports = []
    unit_of: dict[str, str] = {}
    assembly_paths: dict[str, pathlib.Path] = {}
    identities: dict[str, str] = {}

    def rebuild_assembly(unit: str, entry: CompileEntry) -> None:
        assembly = workdir / "tree" / f"{unit}.s"
        assembly.parent.mkdir(parents=True, exist_ok=True)
        identities[unit] = delivery_assembly(entry, repository / unit, assembly, repository)
        assembly_paths[unit] = assembly

    for unit in units:
        work = compiled[unit]
        stem = pathlib.Path(unit).stem
        tree_obj = workdir / "tree" / (stem + ".o")
        tree_obj.parent.mkdir(parents=True, exist_ok=True)
        work["treeCommand"] = compile_unit(work["entry"], repository / unit, tree_obj, ANALYSIS_OPTIONS,
                                           None, repository)
        work["tree"] = tree_obj
        before, after = defined_in(work["base"]), defined_in(tree_obj)
        file = pathlib.Path(unit).name
        work["file"] = file
        for name in (*before, *after):
            unit_of.setdefault(name, unit)
        for name, defined in after.items():
            if defined.kind != "FUNC":
                continue
            if name not in before:
                tree_only.append(name)
            elif not same_code(image, before[name], defined, work["base"], tree_obj):
                optimized_differs.add(name)
        missing_from_tree = [name for name, defined in before.items()
                             if defined.kind == "FUNC" and name not in after and image.lookup(name)]
        source_base = workdir / "source" / (stem + ".base.o")
        source_tree = workdir / "source" / (stem + ".tree.o")
        source_base.parent.mkdir(parents=True, exist_ok=True)
        compile_for_source_comparison(work["entry"], work["baseSource"], source_base, overlay, repository, unit)
        compile_for_source_comparison(work["entry"], repository / unit, source_tree, None, repository, unit)
        unoptimized_base, unoptimized_tree = defined_in(source_base), defined_in(source_tree)
        tree_source_names |= set(unoptimized_tree)
        # A function in the base's optimized object and missing from the
        # tree's is removed only when the tree's unoptimized object lacks it
        # too. Otherwise the tree's optimizer inlined it or cloned it
        # differently, and the host's copy is the same source compiled
        # differently.
        for name in missing_from_tree:
            if source_name(name) in unoptimized_tree:
                optimized_differs.add(name)
            else:
                base_only.append(name)
        for name in {*unoptimized_base, *unoptimized_tree}:
            a, b = unoptimized_base.get(name), unoptimized_tree.get(name)
            if (a or b).kind != "FUNC":
                continue
            unit_of.setdefault(name, unit)
            if a is None or b is None:
                # Only one side has the function. For an inline function or a
                # template's instance (weak), this shows that the unit began or
                # stopped using it, and the code of its users shows that change;
                # it does not show that the definition changed.
                if (a or b).binding != "WEAK":
                    source_changed.add(name)
            elif not same_code(image, a, b, source_base, source_tree):
                source_changed.add(name)
        work["retiredObjects"] = [name for name, d in before.items()
                                  if d.kind == "OBJECT" and name not in after and image.lookup(name)]
        # Objects in the base, the tree and the host, with initial content
        # changed in the tree. A delivered function would otherwise read the
        # host's copy, and that copy holds the base's content or the data
        # written by the host since.
        work["changedObjects"] = []
        for name, defined in after.items():
            if defined.kind != "OBJECT" or name not in before or not image.lookup(name):
                continue
            if object_content(work["base"], before[name]) != object_content(tree_obj, defined):
                work["changedObjects"].append({"name": name, "readOnly": read_only(tree_obj, defined)
                                               and read_only(work["base"], before[name]), "section": defined.section})
        rebuild_assembly(unit, work["entry"])
        unit_reports.append({"unit": unit, "baseBlob": work["baseBlob"],
                             "treeBlob": git(repository, "hash-object", unit).strip(),
                             "compiledIdentity": identities[unit]})
    unit_record = module_interface.record_for(
        [(compiled[u]["treeCommand"], compiled[u]["entry"].directory, repository / u) for u in units],
        module_interface.trees(build_dir), build_dir)
    differing_headers = sorted({shown.split(" (read by")[0]
                                for shown in module_interface.admits(unit_record, record, []).get("differing", [])})

    def host_function(name: str) -> bool:
        return any(s.kind == "FUNC" for s in image.lookup(name))

    # A cold part is code of its function, so a change in it is a change of
    # the function.
    parent = image.owner_of
    source_changed = {parent(name) for name in source_changed}
    optimized_differs = {parent(name) for name in optimized_differs}
    immutable_objects: dict[tuple[str, str], HostSymbol] = {}
    immutable_readers_of: dict[str, set[str]] = {}
    for unit, work in compiled.items():
        for obj in work["changedObjects"]:
            if not obj["readOnly"]:
                continue
            hosts = [s for s in image.lookup(obj["name"], work["file"]) if s.kind == "OBJECT"]
            if len(hosts) != 1:
                raise refuse(obj["name"], "the host's read-only object does not have a unique symbol in this unit",
                             "identify the object in the linked executable")
            symbol = hosts[0]
            readers, unknown = immutable_readers.evidence(image, symbol, disassembly(image))
            if unknown:
                raise refuse(obj["name"], "the readers of this changed read-only object are not established: "
                             + "; ".join(unknown), "prove where each reference to the object's address can reach")
            obj["usedBy"] = readers
            immutable_objects[unit, obj["name"]] = symbol
            for name in readers:
                if not name.startswith("_GLOBAL__sub_I_") and name not in base_only:
                    immutable_readers_of.setdefault(name, set()).add(obj["name"])
    # A unit's initializer runs only at start, so rebinding it does not change
    # the running host; a different setup by the initializer needs a step that
    # runs once at bind.
    start_only = sorted(name for name in source_changed | optimized_differs
                        if name.startswith("_GLOBAL__sub_I_") and host_function(name))
    seeds = {name for name in source_changed if not name.startswith("_GLOBAL__sub_I_")
             and name not in base_only and name in tree_source_names
             and (host_function(name) or name in graph["functions"])}
    removed = set(base_only)

    def chosen(name: str) -> bool:
        return (not named or name in named or f"@{unit_of.get(name, '')}" in named
                or demangle(name).split("(")[0] in named)

    # Verify a bound delivery as a whole before reusing its code or state.
    extra_units = {u for d in earlier for u in d.units
                   if dry_run or all(d.units.values())} - identities.keys()
    for unit in sorted(extra_units):
        try:
            entry, _ = unit_entry(entries, graph, repository, unit)
            rebuild_assembly(unit, entry)
        except (PatchRefused, BuildOracleError):
            # If the plan needs this delivery, it refuses below or at lookup.
            continue
    same_tree = current_deliveries(earlier, identities)
    if dry_run:
        verify_earlier_history(earlier, image, build_dir, workdir, repository, graph, assembly_paths, entries)
    for delivery in earlier:
        overlap = sorted(delivery.units.keys() & compiled.keys())
        if delivery.module_id not in same_tree and (overlap or not delivery.units):
            error = earlier_refusal(delivery, ", ".join(overlap) or delivery.path, earlier)
            if dry_run:
                affected = set(source_changed) | set(optimized_differs) | named
                for old in earlier:
                    if old.history:
                        for report in old.history.proposed.values():
                            affected.update(report.get("changedLinkedDefinitions", {}))
                            affected.update(call["caller"].removesuffix(".cold")
                                            for call in report.get("referencesToChangedDefinitions", ())
                                            if call.get("caller"))
                observed_base, _, _ = host_layout(pid)
                candidates = {(name, observed_base + symbol.address)
                              for name in affected if chosen(name) and name in tree_source_names
                              for symbol in image.lookup(name) if symbol.kind == "FUNC"}
                error.supersession = delivery_supersession.propose(earlier, candidates,
                                                                  client.request("patch.entries"), same_tree)
            raise error
        if duplicate_adapters := sorted(delivery.members.keys() & adapters.keys()):
            raise refuse(", ".join(duplicate_adapters), f"earlier delivery {delivery.module_id} already binds them",
                         "keep those bindings or arrange to replace that delivery while preserving its state")
    delivered_earlier = {name: d.module_id for d in earlier if d.module_id in same_tree for name in d.members}
    already: dict[str, set[str]] = {}
    members: dict[str, dict[str, Any]] = {}
    refusals: list[dict[str, str]] = []
    # Code rebuilt with the set, left unreachable by the delivery or bound to
    # an adapter (base-only functions; step 5 refuses one that stays reachable
    # without an adapter): when such code takes a member's address, the
    # address does not reach the host's copy. A function given by symbol by
    # the operator is rebuilt with the set too, so a member's address taken by
    # it is the address of the new copy (below).
    named_host = {n for n in named if not n.startswith("@") and host_function(n)}
    inside = {name for name in seeds | {n for n in immutable_readers_of if chosen(n)} if host_function(name)} \
        | set(base_only) | named_host
    affected: set[str] = set()
    for name in sorted(seeds | immutable_readers_of.keys()):
        found = compute_set(image, graph, name, address_inside=inside)
        # A unit's initializer that holds a copy ran at start and does not run
        # again, so it is listed as start-only, and it is neither a member nor a
        # refusal.
        initializers = {m.name for m in found.members if m.name.startswith("_GLOBAL__sub_I_")}
        initializers |= {r.name for r in found.refusals if r.name.startswith("_GLOBAL__sub_I_")}
        start_only = sorted(set(start_only) | initializers)
        # A host copy of a function missing from the tree (a clone of a removed
        # function) is decided in step 5, with the base's other functions
        # missing from the tree.
        skipped = initializers | {m.name for m in found.members if parent(m.name) in removed} \
            | {r.name for r in found.refusals if parent(r.name) in removed}
        names = {parent(m.name) for m in found.members} - skipped
        affected |= names
        if not (chosen(name) or any(chosen(n) for n in names)):
            continue
        tables = sorted(immutable_readers_of.get(name, ()))
        cause = {"changedReadOnlyObjects": tables} if tables and name not in seeds else {"changedInSource": name}
        refusals += [dict(r.to_json(), **cause,
                          chain=next((m.reason for m in found.members if m.name == r.name), ""))
                     for r in found.refusals if r.name not in skipped]
        for member in found.members:
            if member.name in skipped:
                continue
            if member.name in delivered_earlier:
                # An earlier delivery of the same tree already runs it.
                already.setdefault(delivered_earlier[member.name], set()).add(member.name)
                continue
            if member.name.endswith(".cold"):
                # The cold part is taken with its function, and the function
                # becomes the member.
                whole = next((s for s in image.lookup(member.name[:-5]) if s.kind == "FUNC"), None)
                if whole is not None and whole.name in delivered_earlier:
                    already.setdefault(delivered_earlier[whole.name], set()).add(whole.name)
                elif whole is not None:
                    members.setdefault(whole.name, {"name": whole.name,
                                                    "role": "entry" if whole.dynamic else "rebuilt",
                                                    "object": member.object, "address": whole.address,
                                                    "reason": f"its cold part {member.reason}"})
                continue
            reason = member.reason
            if tables and member.name == name:
                reason = "reads changed read-only data: " + ", ".join(tables)
            members.setdefault(member.name, {"name": member.name, "role": member.role,
                                             "object": member.object, "address": member.symbol.address,
                                             "reason": reason})
    # A function given by the operator that takes a member's address (for
    # example a lambda's invoker, stored by the function in a std::function)
    # joins the set, so that a pointer stored by it after the bind reaches the
    # new copy. A pointer stored before the bind still reaches the host's copy
    # (notReached).
    address_takers: list[dict[str, Any]] = []
    for name in sorted(named_host - set(members) - set(delivered_earlier)):
        taken = []
        for member_name in members:
            symbol = next((s for s in image.lookup(member_name) if s.kind == "FUNC"), None)
            if symbol is not None and any(u.how == "address" and u.function == name for u in image.uses_of(symbol)):
                taken.append(member_name)
        if not taken:
            continue
        symbol = next(s for s in image.lookup(name) if s.kind == "FUNC")
        owner_unit = unit_of.get(name)
        if owner_unit is None:
            refusals.append({"name": name, "reason": "it takes the address of " + ", ".join(taken) + ", and "
                             "the delivered units do not define it", "remedy": "deliver its unit too"})
            continue
        members[name] = {"name": name, "role": "entry" if symbol.dynamic else "rebuilt",
                         "object": compiled[owner_unit]["output"], "address": symbol.address,
                         "reason": "it takes the address of " + ", ".join(taken)}
        address_takers.append({"function": name, "takesTheAddressOf": taken})
    if refusals:
        raise PatchRefused(refusals)
    for delivery in earlier:
        if stale_members := sorted(members.keys() & delivery.members.keys()):
            raise earlier_refusal(delivery, ", ".join(stale_members))
    left = sorted(name for name in affected if host_function(name) and name not in members
                  and name not in delivered_earlier and not name.startswith("_GLOBAL__sub_I_"))
    optimized_only = sorted(name for name in optimized_differs
                            if host_function(name) and name not in affected and name not in start_only)
    unexplained = [name for name in optimized_only if (chosen(name) or chosen(source_name(name)))
                   and name not in delivered_earlier]
    if unexplained:
        raise PatchRefused([{"name": name, "reason": "its optimized code differs, and the source comparison "
                             "and the inline graph do not explain why",
                             "remedy": "establish whether the optimized difference changes behavior before "
                             "delivering it, or select other functions if they do not reach it"}
                            for name in unexplained])
    # A new delivery must not call an unchosen host function with a change
    # found in source or an unexplained optimized difference.
    changed = affected | set(optimized_only)

    # 4: the planner on every entry, and the words of each entry refused by the
    # planner.
    words: list[dict[str, Any]] = []
    # The planner's answer for every entry member and adapter target, kept in
    # the plan beside each.
    entry_names = sorted({n for n, m in members.items() if m["role"] == "entry"} | set(adapters))
    answers = {a.get("symbol"): a for a in client.request("patch.check", {"symbols": entry_names})} \
        if entry_names else {}
    for name, member in members.items():
        answer = answers.get(name)
        if answer is not None:
            member["planner"] = {"code": answer.get("code"), "redirect": answer.get("redirect"),
                                 "coverage": (answer.get("coverage") or {}).get("coverage")}
    for refusal in entry_refusals(client, [m for m in _members_for_check(members, image)]):
        member = members[refusal.name]
        symbol = next(s for s in image.lookup(member["name"]) if s.kind == "FUNC"
                      and s.address == member["address"])
        uses = image.uses_of(symbol)
        held = words_holding(image, symbol)
        outcome = refused_entry_outcome(uses, set(members), bool(held))
        if outcome == "rebuilt":
            member["role"] = "rebuilt"
            member["plannerRefusal"] = refusal.reason
            member["reason"] += "; its entry stays the host's, since every caller is in the set"
            continue
        if outcome is None:
            raise refuse(member["name"], f"the planner refuses its entry ({refusal.reason}), and it is "
                         "reached otherwise than through words that hold its address: "
                         + ", ".join(f"{u.how} from {u.function or u.where}" for u in uses),
                         "a prepared entry, a trap gateway once one is live, or its callers in the set")
        member["role"] = "word"
        member["plannerRefusal"] = refusal.reason
        words.extend(planned_address_words(image, symbol))

    # 5: functions in the base that are missing from the tree.
    imports = module_imports(client, pid, earlier) if base_only else {}
    bound_names = {n for n, m in members.items() if m["role"] in ("entry", "rebuilt")}
    word_names = {n for n, m in members.items() if m["role"] == "word"}
    adapter_list = []
    unreachable = []
    callers_cache: dict[str, list[str]] = {}

    def callers(name: str) -> list[str]:
        if name not in callers_cache:
            symbol = next((s for s in image.lookup(name) if s.kind == "FUNC"), None)
            callers_cache[name] = sorted({u.function or u.where for u in image.uses_of(symbol)}) if symbol else []
        return callers_cache[name]

    def reachable(name: str, seen: set[str]) -> list[str]:
        """Return the callers and loaded modules that still reach a base-only
        function once the set is bound."""
        if name in seen:
            return []
        seen.add(name)
        reached = [path for path, names in imports.items() if name in names]
        for caller in callers(name):
            if caller in word_names:
                reached.append(f"{caller} (the host's own copy, still reached through values read from "
                               "its words before the delivery)")
            elif caller in bound_names or caller in adapters or caller in delivered_earlier:
                # Bound by this set, adapted, or bound by an earlier delivery of
                # the same tree: the host's copy of the caller is not entered.
                continue
            elif caller in base_only:
                if reachable(caller, seen):
                    reached.append(caller)
            else:
                reached.append(caller)
        return reached

    for name in base_only:
        if name in delivered_earlier:
            # An earlier delivery binds it (an adapter of the base's signature).
            already.setdefault(delivered_earlier[name], set()).add(name)
            continue
        reached = reachable(name, set())
        outcome = base_only_outcome(reached, chosen(name), name in adapters)
        if outcome == "unreachable":
            unreachable.append({"name": name, "callers": callers(name)})
            continue
        if outcome == "left":
            left.append(name)
            continue
        if outcome == "refused":
            raise refuse(name, "this function of the base is no longer in the tree, and it stays reachable "
                         "from " + "; ".join(reached),
                         "an adapter of the delivery's inputs: a function of the base's signature that calls "
                         "the tree's code (--adapter BASE_SYMBOL=FUNCTION with --adapter-source)")
        symbol = next(s for s in image.lookup(name) if s.kind == "FUNC")
        adapter_list.append({"base": name, "adapter": adapters[name], "address": symbol.address,
                             "reachedFrom": reached})
    entry_answers = entry_refusals(client, [_Checked(a["base"]) for a in adapter_list])
    if entry_answers:
        raise PatchRefused([r.to_json() for r in entry_answers])

    # 6 and 7: extraction from the tree's assembly.
    host_base, module_base = choose_module_base(pid)
    # The delivered code finds names in the host and in the earlier deliveries.
    resolving = ImageWithDeliveries(image, host_base, earlier, same_tree)
    symbols = {name: f"__qtra_member_{i}" for i, name in enumerate(sorted(members))}
    adapter_imports: set[str] = set()
    adapter_objects = []
    context = compiled[units[0]]["entry"]
    for source in adapter_sources:
        obj = workdir / "adapters" / (source.stem + ".o")
        obj.parent.mkdir(parents=True, exist_ok=True)
        compile_unit(context, source, obj, ["-fvisibility=hidden"], None, repository)
        adapter_objects.append(obj)
        adapter_imports |= {symbol.name for symbol in elf_file.table_symbols(obj.read_bytes(), ".symtab")
                            if symbol.section == elf_file.SHN_UNDEF and symbol.name}
    for name in sorted(adapter_imports):
        resolving.lookup(name)
    extracted_sources = []
    changed_objects: list[dict[str, Any]] = []
    retired_elsewhere: list[dict[str, Any]] = []
    own: list[dict[str, Any]] = []
    retired: list[dict[str, Any]] = []
    layouts: list[dict[str, Any]] = []
    all_before: dict[str, Layout] = {}
    all_after: dict[str, Layout] = {}
    crossing: dict[str, set[str]] = {}
    called_from_delivery: set[str] = set()
    unit_of_layout: dict[str, str] = {}
    not_reached: list[str] = [f"a pointer to {', '.join(t['takesTheAddressOf'])} that {t['function']} stored "
                              "before the bind still reaches the host's copy" for t in address_takers]
    file_cache: list[bytes] = []

    def host_file_bytes() -> bytes:
        if not file_cache:
            file_cache.append(elf_file.read(image.binary))
        return file_cache[0]

    # Parse every unit's assembly, and find the functions and objects that
    # exist only in the tree and are called from the rebuilt code of other
    # units. The module has the only copy of those, so the extraction of the
    # defining unit takes them and gives them a hidden global name. The loop
    # repeats until every name needed by rebuilt code is defined by the module
    # or resolved by the host's loader.
    assemblies = {unit: AssemblyUnit(assembly_paths[unit].read_text()) for unit in units}
    loadable = loader_names(image.binary)
    exports = {unit: {name: name for name in adapter_imports if assemblies[unit].defines(name)} for unit in units}
    while True:
        wanted: set[str] = set()
        for unit in units:
            work = compiled[unit]
            trial = Extractor(assemblies[unit], resolving, work["file"], symbols, module_base, host_base,
                              member_addresses=True, exported=dict(exports[unit]))
            for member in members.values():
                if member["object"] == work["output"]:
                    trial.take_member(member["name"])
            for name in exports[unit]:
                trial._take(name)
            trial.run()
            wanted |= {b.symbol for b in trial.bindings.values() if b.to == "loader" and b.symbol not in loadable}
        grown = False
        for name in sorted(wanted):
            owner = next((u for u in units if assemblies[u].defines(name) and assemblies[u].is_global(name)), None)
            if owner is not None and name not in exports[owner]:
                exports[owner][name] = name
                grown = True
        if not grown:
            break
    missing = sorted(name for name in wanted if not any(assemblies[u].defines(name) for u in units))
    if missing:
        raise refuse(", ".join(missing), "the delivered code calls these functions; only the tree has them, the "
                     "delivered units do not define them, and so the dynamic loader could not resolve them",
                     "deliver the unit that defines each too (--deliver), listing only the units needed by the set")

    compiled_outputs = {work["output"] for work in compiled.values()}
    unreachable_names = {row["name"] for row in unreachable}

    def keeps_old_table_effect(reader: str) -> bool:
        pending = [reader]
        seen = set()
        while pending:
            name = pending.pop()
            if name in seen:
                continue
            seen.add(name)
            if name.startswith("_GLOBAL__sub_I_"):
                return True  # re-extracting a reader does not redo startup
            member = members.get(name, {})
            if member and member["object"] not in compiled_outputs:
                return True
            role = member.get("role")
            if role == "entry":
                continue
            if role == "word":
                return True
            if name not in members and name not in unreachable_names:
                return True
            symbol = image.function(name)
            if symbol is None:
                return True
            for use in image.uses_of(symbol):
                if use.how == "address" or use.function is None:
                    return True  # a saved pointer can still enter the old function
                pending.append(use.function)
        return False

    immutable_addresses = {host_base + s.address: s.name for s in immutable_objects.values()}
    earlier_references: dict[str, set[tuple[int, int, str]]] = {}
    for unit in units:
        work = compiled[unit]
        holders = [m for m in members.values() if m["object"] == work["output"]]
        unit_asm = assemblies[unit]
        exported = dict(exports[unit])
        # A first extraction binds every symbol defined by the host to the
        # host's definition, to find the host objects read by the delivered
        # code.
        probe = Extractor(unit_asm, resolving, work["file"], symbols, module_base, host_base,
                          member_addresses=True, exported=dict(exported))
        for member in holders:
            probe.take_member(member["name"])
        for name in exported:
            probe._take(name)
        probe.run()
        read_by_delivery = {b.symbol for b in probe.bindings.values() if b.to == "host"}
        for changed_object in work["changedObjects"]:
            name = changed_object["name"]
            changed_objects.append(changed_object)
            symbol = immutable_objects.get((unit, name))
            if symbol is None:
                hosts = image.lookup(name, work["file"])
                changed_object["usedBy"] = data_readers(image, hosts[0]) if hosts else []
                changed_object["readByTheDelivery"] = name in read_by_delivery
                if name in read_by_delivery:
                    raise refuse(name, "the tree changed the initial content of this writable object, and the "
                                 "host's copy holds the base's initial content or the values written by the host "
                                 "since; the delivered code would read that copy",
                                 "a conversion written for the delivery, applied at bind")
                continue
            address = host_base + symbol.address
            reads = any(b.symbol == name and b.to == "host" and b.address == address
                        for b in probe.bindings.values())
            changed_object["readByTheDelivery"] = reads
            outside = [f for f in changed_object["usedBy"] if keeps_old_table_effect(f)]
            changed_object["leftUsingOldData"] = outside
            if not reads:
                if (outside and not named) or members.keys() & set(changed_object["usedBy"]):
                    raise refuse(name, "the extraction did not take the changed read-only object for its readers: "
                                 + ", ".join(changed_object["usedBy"]),
                                 "deliver its readers together and verify that they use the new object")
                continue
            if outside:
                raise refuse(name, "the tree changed this read-only object, and the delivered code takes it as its own, "
                             "but the plan leaves these readers using the old data: " + ", ".join(outside),
                             "deliver every reader without leaving calls to the old copies")
            for previous in earlier:
                if previous.module_id not in earlier_references:
                    earlier_references[previous.module_id] = delivery_history.references(previous.image_file)
                if any(address <= target < address + symbol.size
                       for _, target, _ in earlier_references[previous.module_id]):
                    raise refuse(name, f"earlier delivery {previous.module_id} still references the host's copy",
                                 "account for the earlier delivery's readers before replacing the object")
        extractor = Extractor(unit_asm, resolving, work["file"], symbols, module_base, host_base,
                              member_addresses=True, exported=exported,
                              own_names={c["name"] for c in work["changedObjects"] if c.get("readByTheDelivery")})
        for member in holders:
            if not extractor.take_member(member["name"]):
                raise refuse(member["name"], f"the tree's {unit} does not produce it out of line",
                             "mark it noinline, or deliver its callers")
        for name in exported:
            extractor._take(name)
        extractor.run()
        if extractor.refusals:
            raise PatchRefused(extractor.refusals)
        for binding in extractor.bindings.values():
            if binding.to == "host" and binding.address in immutable_addresses:
                raise refuse(immutable_addresses[binding.address], f"rebuilt code in {unit} still reads the host's "
                             "copy of this changed read-only object",
                             "make the rebuilt readers use the delivered object across units")
        for obj in work["changedObjects"]:
            if obj["readOnly"] and obj["readByTheDelivery"] and not any(
                    b.symbol == obj["name"] and b.to == "module" and unit_asm.types.get(b.symbol) == "@object"
                    for b in extractor.bindings.values()):
                raise refuse(obj["name"], "the final extraction did not include a copy of the changed read-only object",
                             "verify the object definition and its references in the rebuilt unit")
        # 6: a changed function outside the set, reached by the rebuilt code,
        # would run the host's old copy, unless an earlier delivery of the same
        # tree already runs it (its entry is redirected, or the name resolves
        # into that module).
        stale = [b.symbol for b in extractor.bindings.values()
                 if b.to == "host" and b.symbol in changed and b.symbol not in members
                 and b.symbol not in delivered_earlier]
        if stale:
            raise refuse(", ".join(stale), "the delivered code calls these functions; they differ in the tree and "
                         "are not delivered, so it would call the host's old copies",
                         "deliver them too (list them)")
        # 7: an object of the module's own that is written by the unit's
        # initializer.
        initializers = [c for c in unit_asm.chunks if c.section.startswith(".text.startup")]
        own_objects = [b.symbol for b in extractor.bindings.values()
                       if b.to == "module" and b.kind in ("global", "file-local static",
                                                          "function-local static", "guard variable")]
        written = sorted({name for chunk in initializers for line in chunk.lines for name in own_objects
                          if re.search(rf"\b{re.escape(name)}\b", line)})
        if written:
            raise refuse(", ".join(written), "the tree's unit constructs these before main, and a delivery "
                         "takes functions and not the unit's initializer (GCC emits one for the whole unit), "
                         "so they would keep the initial bytes stored in the module's file",
                         "an initializer per object (Clang emits those), or the object as a function-local "
                         "static, with its guard in the function that uses it")
        sizes = {}
        for chunk in unit_asm.chunks:
            for line in chunk.lines:
                found = re.match(r"^\s*\.size\s+([^,\s]+),\s*(\d+)\s*$", line)
                if found:
                    sizes[found.group(1)] = int(found.group(2))
        # For each object of the module's own, the taken functions that refer to
        # it: the object holds state needed by the host's code after a release
        # when one of those functions has a copy in the host
        # (own_blocks_release).
        taken_texts = {function: "\n".join("\n".join(unit_asm.chunks[i].lines)
                                           for i in unit_asm.function_chunks(function))
                       for function in extractor.functions}
        for name in own_objects:
            if unit_asm.types.get(name) != "@object":
                continue    # an alias of a function does not have state of its own
            alias = f"__qtra_own_{len(own)}"
            extractor.exported[name] = alias
            users = sorted(function for function, text in taken_texts.items()
                           if re.search(rf"(?<![\w.$]){re.escape(name)}(?![\w.$])", text))
            own.append({"name": name, "symbol": alias, "size": sizes.get(name, 0), "usedBy": users,
                        "blocksRelease": own_blocks_release(users, host_function)})
        source = workdir / "tree" / (pathlib.Path(unit).stem + ".members.s")
        source.write_text(extractor.assembly())
        extracted_sources.append((work["entry"], source))
        # 7: host objects missing from the tree.
        for name in work["retiredObjects"]:
            hosts = [s for s in image.lookup(name) if not s.local or s.file == work["file"]]
            if not hosts:
                continue
            symbol = hosts[0]
            referencing = data_readers(image, symbol)
            replaced = {*members, *(u["name"] for u in unreachable), *(a["base"] for a in adapter_list)}
            if not set(referencing) & replaced:
                # Code left unchanged by the delivery reads the object as
                # before: the object is missing from the tree, but this
                # delivery does not retire it.
                retired_elsewhere.append({"name": name, "usedBy": referencing})
                continue
            # A unit's initializer ran at start and does not run again.
            outside = [f for f in referencing if f not in replaced and not f.startswith("_GLOBAL__sub_I_")]
            if outside:
                raise refuse(name, "this object is no longer in the tree, and host functions outside the set "
                             "use it: " + ", ".join(outside), "deliver those functions too")
            # The object's initial bytes as stored in the executable file, read
            # with elf_file: zeros for a section without bytes in the file
            # (filled at load), else the stored bytes. At bind, the module
            # compares the live bytes with them.
            data = host_file_bytes()
            found = next((e for e in elf_file.symbols(data, lambda n: n == name)
                          if e.value == symbol.address), None)
            section = next((t for t in elf_file.sections(data) if found and t.index == found.section), None)
            if (section is None or not section.flags & elf_file.SHF_ALLOC or found is None
                    or found.size != symbol.size or not symbol.size or not section.address <= symbol.address <= section.address + section.size - symbol.size):
                raise refuse(name, "the running ELF does not verify the object's initial image",
                             "supply the running executable with its object symbol and section intact")
            zero = section.type == elf_file.SHT_NOBITS
            file_bytes = b"" if zero else data[elf_file.file_offset(data, found):][:symbol.size]
            if not zero and len(file_bytes) != symbol.size:
                raise refuse(name, "the running ELF is missing bytes of the object's initial image",
                             "supply the intact executable the running host was built from")
            retired.append({"name": name, "host": host_base + symbol.address, "size": symbol.size,
                            "image": 0 if zero else 1, "section": section.name if section else "?",
                            "fileBytes": file_bytes.hex() if not zero else "zero-filled at load",
                            "usedBy": referencing})
        # 8: class layouts reached by the members.
        base_g = workdir / "layout" / (pathlib.Path(unit).stem + ".base.o")
        tree_g = workdir / "layout" / (pathlib.Path(unit).stem + ".tree.o")
        base_g.parent.mkdir(parents=True, exist_ok=True)
        compile_unit(work["entry"], work["baseSource"], base_g, LAYOUT_OPTIONS, overlay, repository, unit=unit)
        compile_unit(work["entry"], repository / unit, tree_g, LAYOUT_OPTIONS, None, repository)
        for name, layout in layouts_in(base_g).items():
            all_before.setdefault(name, layout)
            unit_of_layout.setdefault(name, unit)
        for name, layout in layouts_in(tree_g).items():
            all_after.setdefault(name, layout)
        # The classes whose objects pass between the delivered code and the
        # host's code: the members' own classes and parameter types, and, for
        # each host function called by the delivered code, its class, its
        # parameter types and the template arguments of its instantiation,
        # each with the members that call it.
        for member in holders:
            for name in type_names(member["name"]):
                crossing.setdefault(name, set()).add(member["name"])
        texts = {member["name"]: "\n".join("\n".join(unit_asm.chunks[i].lines)
                                           for i in unit_asm.function_chunks(member["name"]))
                 for member in holders}
        for binding in extractor.bindings.values():
            if binding.to != "host" or binding.kind != "function":
                continue
            called_from_delivery.add(binding.symbol)
            reached_by = {m for m, text in texts.items() if binding.symbol in text} or {"(the module's code)"}
            for name in type_names(binding.symbol):
                crossing.setdefault(name, set()).update(reached_by)
    # 8: each of those classes must compare equal, together with the classes
    # contained in it as members or as template arguments of members' types. A
    # project class described by neither build's debug information is listed
    # as not compared. A class that differs is admitted only when
    # used_only_by_the_set establishes that only the set's code creates and
    # uses its objects.
    admitted: dict[str, dict[str, Any]] = {}
    inside_after_bind = {n for n, member in members.items() if member["role"] == "entry"} | {
        u["name"] for u in unreachable}

    def still_entered(name: str, seen: set[str] | None = None) -> bool:
        """Return whether code outside the set can still call a function once
        the set is bound: true when the delivered code calls the host's copy,
        when the function is exported, when its address is stored somewhere
        other than in a function's code, or when one of its callers outside the
        set can still be called."""
        if name in inside_after_bind:
            return False
        if name in called_from_delivery:
            return True
        seen = seen if seen is not None else set()
        if name in seen:
            return False
        seen.add(name)
        symbol = next((s for s in image.lookup(name) if s.kind == "FUNC"), None)
        if symbol is None:
            return any(still_entered(holder, seen) for holder, _, _ in graph["functions"].get(name, {}).get("copies", []))
        if symbol.dynamic:
            return True
        return any(use.function is None or still_entered(use.function, seen) for use in image.uses_of(symbol))
    local_evidence: dict[str, LocalEvidence] = {}
    for name in sorted(crossing):
        if name not in all_before and name not in all_after:
            if declared_in_project(name, repository):
                layouts.append({"name": name, "compared": False, "reachedBy": sorted(crossing[name]),
                                "reason": "neither build's debug information describes it"})
            continue
        while (difference := layout_difference(name, all_before, all_after, admitted=admitted)) is not None:
            owner = unit_of_layout.get(difference.of)
            why = None
            reasons: list[str] = []
            if owner and "(anonymous namespace)" in difference.of:
                if owner not in local_evidence:
                    local_obj = workdir / "layout" / f"{pathlib.Path(owner).stem}.locals.o"
                    owner_build = compiled[owner]
                    compile_for_source_comparison(owner_build["entry"], owner_build["baseSource"], local_obj,
                                                  overlay, repository, owner, ["-O0", *LAYOUT_OPTIONS])
                    evidence = local_evidence[owner] = LocalEvidence()
                    layouts_in(local_obj, locals=evidence)
                    layouts_in(workdir / "layout" / f"{pathlib.Path(owner).stem}.base.o", locals=evidence)
                why = used_only_by_the_set(
                    difference.of, owner,
                    [n for n, d in defined_in(compiled[owner]["base"]).items() if d.kind == "FUNC"],
                    all_before, still_entered, callers, local_evidence[owner],
                    public=lambda n: any(s.dynamic for s in image.lookup(n)), reasons=reasons)
            if why is None:
                detail = f"; {reasons[0]}" if reasons else ""
                raise refuse(difference.of, f"its layout differs between the base and the tree: {difference}{detail}",
                             "a conversion run at bind that rewrites each live object to the tree's layout, "
                             "with every function that uses its objects in the set; this version refuses")
            admitted[difference.of] = {"difference": str(difference), "admittedBecause": why}
        entry = {"name": name, "compared": True, "reachedBy": sorted(crossing[name]),
                 "holds": sorted(held_types(name, all_before))}
        differing = {held: admitted[held] for held in sorted(admitted) if held == name or held in entry["holds"]}
        if differing:
            entry["differs"] = differing
        if added := enumerators_added(name, all_before, all_after):
            # Base code outside the set that branches on the enum could receive a
            # value unknown to it, so the plan lists the new values for that
            # check.
            entry["enumeratorsAdded"] = added
        layouts.append(entry)
    # 9: the headers to be accepted by the load, from the units as compiled
    # from the tree (the shell and the adapters add their headers when the
    # module is built).
    accept_now = differing_headers
    for word in words:
        not_reached.append(f"a value read from the word at {word['offset']} before the delivery still holds the address of "
                           f"the host's own {word['member']}; read by " + ", ".join(word["readBy"]))

    delivery = Delivery(base=base, baseFrom=base_from, baseCandidates=list(candidates), units=unit_reports,
                        members=[dict(m, address=f"{m['address']:#x}") for m in members.values()],
                        words=words, adapters=[dict(a, address=f"{a['address']:#x}") for a in adapter_list],
                        left=sorted(left), startOnly=start_only,
                        optimizedOnlyDifferences=[n for n in optimized_only if n not in delivered_earlier],
                        unreachable=unreachable, retired=[dict(r, host=f"{r['host']:#x}") for r in retired],
                        retiredElsewhere=retired_elsewhere, changedObjects=changed_objects,
                        own=own, layouts=layouts, acceptHeaders=accept_now, notReached=not_reached,
                        namedNotDelivered=named_not_delivered(named, members, adapters, optimized_only,
                                                              tree_only, base_only, left, delivered_earlier),
                        earlierDeliveries=[{"moduleId": d.module_id, "path": d.path,
                                            **({"mappedFile": {"device": d.pin.device, "inode": d.pin.inode}}
                                               if d.pin else {}),
                                            "sameTree": d.module_id in same_tree,
                                            "alreadyDelivered": sorted(already.get(d.module_id, set())),
                                            "namesResolvedIntoIt": sorted(n for n, m in resolving.taken.items()
                                                                          if m == d.module_id),
                                            **({"historical": d.history.to_json()} if d.history else {})}
                                           for d in earlier])
    if dry_run or (not members and not adapter_list and not at_bind and not precondition):
        return delivery

    # 10: build the module: the extracted units, the adapters, the shell.
    objects = []
    for entry, source in extracted_sources:
        built = source.with_suffix(".o")
        run_command([entry.arguments[0], "-c", str(source), "-o", str(built)], entry.directory)
        objects.append(built)
    objects += adapter_objects
    reader = workdir / "elf_object.o"
    reader_source = MODULE_SOURCE.with_name("elf_object.cpp")
    reader_command = compile_unit(context, reader_source, reader, ["-fvisibility=hidden"], None, repository)
    objects.append(reader)
    table = workdir / "delivery_table.h"
    ranges = sum(s.read_text().count(".Lqtra_s") for _e, s in extracted_sources) // 2
    lines = [f'#define QTRA_INLINE_TARGET "delivery: {", ".join(units)}"',
             f"#define QTRA_INLINE_MODULE_BASE {module_base:#x}ULL",
             f"#define QTRA_INLINE_RANGE_COUNT {max(ranges, 1)}",
             "#define QTRA_INLINE_MEMBERS(X) \\"]
    for name, member in sorted(members.items()):
        lines.append(f'    X("{name}", {host_base + member["address"]:#x}ULL, '
                     f'{"true" if member["role"] == "entry" else "false"}, {symbols[name]}) \\')
    for adapter in adapter_list:
        lines.append(f'    X("{adapter["base"]}", {host_base + adapter["address"]:#x}ULL, true, {adapter["adapter"]}) \\')
    lines.append("")
    lines.append("#define QTRA_DELIVERY_WORDS(X) \\")
    for row in word_table_rows(words, symbols, host_base):
        lines.append(row + " \\")
    lines.append("")
    lines.append("#define QTRA_DELIVERY_RETIRED(X) \\")
    for item in retired:
        initial = json.dumps(item["fileBytes"]) if item["image"] == 1 else "nullptr"
        lines.append(f'    X("{item["name"]}", {item["host"]:#x}ULL, {item["size"]}, {initial}) \\')
    lines.append("")
    lines.append("#define QTRA_DELIVERY_OWN(X) \\")
    for item in own:
        lines.append(f'    X("{item["name"]}", {item["symbol"]}, {item["size"]}, '
                     f'{"true" if item["blocksRelease"] else "false"}) \\')
    lines.append("")
    if precondition:
        lines.append(f"#define QTRA_DELIVERY_PRECONDITION {precondition}")
    if at_bind:
        lines.append(f"#define QTRA_DELIVERY_AT_BIND {at_bind}")
    identity = {"base": base, "baseFrom": base_from, "tree": git(repository, "rev-parse", "HEAD").strip(),
                "units": unit_reports,
                "usesDeliveries": sorted(set(resolving.taken.values())),
                "members": {n: m["role"] for n, m in members.items()},
                "adapters": {a["base"]: a["adapter"] for a in adapter_list}}
    lines.append(f"#define QTRA_DELIVERY_IDENTITY {json.dumps(json.dumps(identity))}")
    table.write_text("\n".join(lines) + "\n")
    module = workdir / f"delivery_{os.getpid()}_{pid}.so"
    extra = ["-include", str(table), "-fvisibility=hidden", f"-Wl,-Ttext-segment={module_base:#x}",
             "-Wl,-z,max-page-size=4096", *(f"-Wl,{built}" for built in objects)]
    compile_module(MODULE_SOURCE, build_dir / "compile_commands.json", context=str(context.output),
                   output=module, extra=extra, host_binary=image.binary, respect_access_control=True)
    check_module_layout(module, module_base, host_base)
    # Every name left by the module to the loader must be defined by the host
    # or its libraries; a weak name may stay unresolved.
    unresolved = sorted(symbol.name.split("@")[0]
                        for symbol in elf_file.table_symbols(elf_file.read(module), ".dynsym")
                        if symbol.section == elf_file.SHN_UNDEF and symbol.name and symbol.binding != "WEAK"
                        and symbol.name.split("@")[0] not in loader_names(image.binary))
    if unresolved:
        raise refuse(str(module), "the module needs symbols that it does not define and that the host's "
                     "loader cannot resolve: "
                     + ", ".join(unresolved), "deliver the units that define them")
    # 9: the module's record covers the sources read by its code: the shell,
    # the units as they are in the tree, and the adapters.
    shell = derive_unit_command(context, "compile", workdir / "shell.o", source=MODULE_SOURCE,
                                extra=["-include", str(table)])
    compilations = [(shell, context.directory, MODULE_SOURCE), (reader_command, context.directory, reader_source)]
    compilations += [(compiled[u]["treeCommand"], compiled[u]["entry"].directory, repository / u) for u in units]
    compilations += [(derive_unit_command(context, "compile", workdir / "x.o", source=s), context.directory, s)
                     for s in adapter_sources]
    module_record = module_interface.record_for(compilations, module_interface.trees(build_dir), build_dir)
    module_interface.embed(module, module_record)
    verdict = module_interface.admits(module_record, record, [])
    delivery.acceptHeaders = sorted({shown.split(" (read by")[0] for shown in verdict.get("differing", [])})
    delivery.module = str(module)
    return delivery


@dataclasses.dataclass
class _Checked:
    """The fields of a member read by entry_refusals."""
    name: str
    role: str = "entry"


def own_blocks_release(users: Iterable[str], host_function: Any) -> bool:
    """Return whether an object of the module holds state needed by the host's
    code after a release. It does when a function that uses the object has a
    copy in the host (by its name, or by its name without a clone's suffix):
    the host's copy runs again once the set is released, and it does not see
    the state written by the module's copy. An object used only by functions
    that exist only in the tree (a cache of data read from the process) is
    private to the module."""
    return any(host_function(user) or host_function(source_name(user)) for user in users)


def refused_entry_outcome(uses: list[Any], members: set[str], held_by_words: bool) -> str | None:
    """Return the delivery's outcome for a member with an entry refused by the
    planner: "rebuilt" when every use is a call or jump from a member (or a
    member's cold part), so the rebuilt callers reach the new copy and the
    entry is left as it is; "word" when every use is an address held in a
    data word, and the delivery rebinds those words; otherwise None, for a
    refusal."""
    if uses and all(use.how in ("call", "jump") and (use.function or "").removesuffix(".cold") in members
                    for use in uses):
        return "rebuilt"
    if held_by_words and all(use.how == "address" and use.function is None and not use.target_offset for use in uses):
        return "word"
    return None


def _members_for_check(members: dict[str, dict[str, Any]], image: HostImage) -> list[_Checked]:
    return [_Checked(name) for name, member in members.items() if member["role"] == "entry"]


def holders_names(holders: list[dict[str, Any]]) -> list[str]:
    return [h["name"] for h in holders]


def load_and_bind(client: Any, delivery: Delivery) -> tuple[str, dict[str, Any]]:
    """Load the module, accepting exactly the headers that differ, and bind
    the set and its words."""
    if delivery.module is None:
        raise ValueError("a dry run does not build a module")
    loaded = client.request("snippet.load", {"path": delivery.module, "acceptHeaders": delivery.acceptHeaders})
    module_id = str(loaded["moduleId"])
    return module_id, run_module(client, module_id, {"action": "bind"})


if __name__ == "__main__":
    print("deliver_units.py is a library. The command is: python3 tools/agentctl.py patch --deliver UNIT "
          "[--deliver UNIT ...] [--function SYMBOL ...] [--adapter BASE=FUNCTION --adapter-source FILE] "
          "[--precondition FUNCTION] [--dry-run]", file=sys.stderr)
    raise SystemExit(2)
