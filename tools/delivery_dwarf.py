"""Read type layouts and the evidence for variable lifetimes from DWARF."""
from __future__ import annotations

import dataclasses
import io
import pathlib
from typing import Any

from elftools.construct import ConstructError
from elftools.dwarf.dwarf_expr import DW_OP_opcode2name, DWARFExprParser
from elftools.elf.elffile import ELFFile

import elf_file
from inline_patch import PatchRefused


def _refuse(name: str, reason: str, remedy: str) -> PatchRefused:
    return PatchRefused([{"name": name, "reason": reason, "remedy": remedy}])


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
        raise _refuse(str(obj), "it is a split-DWARF .dwo file, and its types are read only from the object "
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
                raise _refuse(str(obj), "its debug information is split DWARF: the object has only a skeleton "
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
