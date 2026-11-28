"""Compare definitions of the types shared by a running host and a delivery."""
from __future__ import annotations

import dataclasses
from typing import AbstractSet, Iterable

from delivery_dwarf import Layout


def is_enum(layout: Layout) -> bool:
    return bool(layout.members) and all(kind == "enumerator" for _name, _value, kind in layout.members)


def enumerators_added(before: Layout, after: Layout) -> list[str]:
    if not is_enum(after):
        return []
    known = {m[0] for m in before.members}
    return [m[0] for m in after.members if m[0] not in known]


@dataclasses.dataclass(frozen=True, order=True)
class LayoutId:
    name: str
    # An empty unit denotes an externally linked type. A local class's name
    # includes its function and lexical scope, as identified by the reader.
    unit: str = ""

    def describe(self) -> str:
        return f"{self.name} in {self.unit}" if self.unit else self.name


class LayoutEvidenceMissing(ValueError):
    def __init__(self, key: LayoutId, reason: str):
        self.key = key
        super().__init__(reason)


class Difference(str):
    """A difference in a known layout, with the identity of the changed type."""
    key: LayoutId

    @property
    def of(self) -> str:
        return self.key.name


def _difference(key: LayoutId, text: str) -> Difference:
    found = Difference(text)
    found.key = key
    return found


class LayoutBuild:
    """Definitions from one build. Look up an internal type only in the unit
    that supplied its reference. Keep each unit's evidence for a public type
    so the comparison can check their agreement."""
    def __init__(self, label: str):
        self.label = label
        self.definitions: dict[LayoutId, dict[str, Layout]] = {}
        self.units: dict[str, dict[str, Layout]] = {}

    def add(self, unit: str, layouts: dict[str, Layout]) -> None:
        self.units[unit] = layouts
        for name, layout in layouts.items():
            key = LayoutId(name, unit if layout.unit_local else "")
            self.definitions.setdefault(key, {})[unit] = layout

    def find(self, unit: str, name: str) -> LayoutId | None:
        private = LayoutId(name, unit)
        if private in self.definitions:
            return private
        public = LayoutId(name)
        return public if public in self.definitions else None


class LayoutComparison:
    def __init__(self, base: LayoutBuild, tree: LayoutBuild):
        self.base, self.tree = base, tree
        self._parents: dict[LayoutId, set[LayoutId]] | None = None
        self._records: dict[tuple[LayoutBuild, LayoutId], tuple[Layout, set[LayoutId]]] = {}

    def identities(self, unit: str, name: str) -> set[LayoutId]:
        return {key for build in (self.base, self.tree) if (key := build.find(unit, name)) is not None}

    def _references(self, build: LayoutBuild, unit: str, layout: Layout) -> set[LayoutId]:
        other = self.tree if build is self.base else self.base
        if layout.dependencies is None:
            key = build.find(unit, layout.name)
            assert key is not None
            raise LayoutEvidenceMissing(key, f"the {build.label} does not identify the member types of {key.describe()}")
        return {build.find(unit, n) or other.find(unit, n) or LayoutId(n) for n in layout.dependencies}

    def definition(self, build: LayoutBuild, key: LayoutId) -> tuple[Layout, set[LayoutId]]:
        if (build, key) in self._records:
            return self._records[build, key]
        definitions = build.definitions.get(key)
        if not definitions:
            raise LayoutEvidenceMissing(key, f"the {build.label} does not describe the layout of {key.describe()}")
        first = min(definitions)
        agreed = definitions[first]
        refs = self._references(build, first, agreed)
        for unit, layout in definitions.items():
            if layout.incomplete or layout.size is None:
                why = "; ".join(layout.incomplete) or "missing byte size"
                raise LayoutEvidenceMissing(key, f"the {build.label} layout of {key.name} in {unit} is incomplete: {why}")
            if unit != first and (layout != agreed or self._references(build, unit, layout) != refs):
                raise LayoutEvidenceMissing(key, f"the {build.label} gives conflicting layouts for the public type "
                                            f"{key.name} in {first} and {unit}")
        self._records[build, key] = agreed, refs
        return agreed, refs

    def direct_difference(self, key: LayoutId) -> Difference | None:
        a, before_refs = self.definition(self.base, key)
        b, after_refs = self.definition(self.tree, key)
        name = key.name
        if a.size != b.size:
            return _difference(key, f"{name} is {a.size} bytes in the base and {b.size} in the tree")
        if a.alignment != b.alignment:
            if a.alignment is None or b.alignment is None:
                missing = "base" if a.alignment is None else "tree"
                raise LayoutEvidenceMissing(key, f"the {missing} does not give the alignment of {key.describe()} "
                                            "recorded by the other build")
            return _difference(key, f"{name} has alignment {a.alignment} in the base and {b.alignment} in the tree")
        if is_enum(a) and is_enum(b):
            before = {m[0]: m[1] for m in a.members}
            after = {m[0]: m[1] for m in b.members}
            changed = sorted(k for k in before if k not in after or after[k] != before[k])
            if changed:
                return _difference(key, f"{name}'s enumerators differ: {', '.join(changed)}")
        elif a.members != b.members:
            before = {m[0]: m for m in a.members}
            after = {m[0]: m for m in b.members}
            changed = sorted(set(before) ^ set(after)) or sorted(k for k in before if before[k] != after.get(k))
            return _difference(key, f"{name}'s members differ: {', '.join(changed)}" if changed
                               else f"{name}'s member order differs")
        changed_bits = [a.members[i][0] for i in sorted(a.bit_fields.keys() | b.bit_fields.keys())
                        if a.bit_fields.get(i) != b.bit_fields.get(i)]
        if changed_bits:
            return _difference(key, f"{name}'s bit-field widths or positions differ: {', '.join(changed_bits)}")
        if before_refs != after_refs:
            changed = ", ".join(dep.describe() for dep in sorted(before_refs ^ after_refs))
            return _difference(key, f"{name} refers to different types in the two builds: {changed}")
        return None

    def difference(self, root: LayoutId, admitted: AbstractSet[LayoutId]) -> Difference | None:
        seen = set()
        todo = [root]
        while todo:
            key = todo.pop()
            if key in seen or key in admitted:
                continue
            seen.add(key)
            if changed := self.direct_difference(key):
                return changed
            todo.extend(sorted(self.definition(self.base, key)[1], reverse=True))
        return None

    def held(self, root: LayoutId) -> set[LayoutId]:
        seen = {root}
        todo = [root]
        while todo:
            refs = self.definition(self.base, todo.pop())[1] - seen
            seen.update(refs)
            todo.extend(refs)
        return seen - {root}

    def holders(self, root: LayoutId) -> set[LayoutId]:
        """Include a public holder only after checking that the units agree
        on its definition and on the identity of its private dependencies."""
        if self._parents is None:
            parents: dict[LayoutId, set[LayoutId]] = {}
            for key, defs in self.base.definitions.items():
                for unit, layout in defs.items():
                    for child in self._references(self.base, unit, layout):
                        parents.setdefault(child, set()).add(key)
            self._parents = parents
        found = {root}
        todo = [root]
        while todo:
            for key in self._parents.get(todo.pop(), set()) - found:
                self.definition(self.base, key)
                found.add(key)
                todo.append(key)
        return found


def comparison_of(base: dict[str, Layout], tree: dict[str, Layout], unit: str) -> LayoutComparison:
    before, after = LayoutBuild("base"), LayoutBuild("tree")
    before.add(unit, base)
    after.add(unit, tree)
    return LayoutComparison(before, after)


def layout_difference(name: str, base: dict[str, Layout], tree: dict[str, Layout], *,
                      admitted: Iterable[str] = ()) -> Difference | None:
    """Compare a type and its dependencies in a single unit. Missing evidence
    raises LayoutEvidenceMissing, separately from a known difference."""
    comparison = comparison_of(base, tree, "unit")
    skipped = {key for n in admitted for key in comparison.identities("unit", n)}
    roots = comparison.identities("unit", name) or {LayoutId(name)}
    return next((d for k in sorted(roots) if (d := comparison.difference(k, skipped))), None)
