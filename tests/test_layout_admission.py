"""Compare the type layouts used by the host and the proposed delivery."""
from __future__ import annotations

from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

import test_deliver_units as fixtures
from test_deliver_units import deliver_units as delivery


class LayoutAdmission(unittest.TestCase):
    def host_fixture(self):
        host = fixtures.DeliveryPlan()
        self.addCleanup(host.doCleanups)
        host.setUp()
        return host

    def test_layout_compiles_read_type_units_and_compressed_host_builds(self):
        source = "struct Holder { unsigned a:1; unsigned b:7; }; int value(const Holder& h) { return h.b; }\n"
        for flags in (("-g", "-gz=zlib"), ("-gdwarf-4", "-fdebug-types-section"),
                      ("-gdwarf-5", "-fdebug-types-section")):
            with self.subTest(flags=flags):
                host = self.host_fixture()
                path = host.repo / host.UNIT
                path.write_text(source)
                binary, _, hello = host.build_host("host", {host.UNIT: "_Z5valueRK6Holder"}, compile_options=flags)
                host.start(binary, hello)
                path.write_text(source.replace("a:1", "a:2").replace("b:7", "b:6"))
                with self.assertRaisesRegex(delivery.PatchRefused, "Holder: its layout differs.*bit-field"):
                    host.plan()

    def test_outputs_of_same_named_units_keep_their_source_paths(self):
        host = self.host_fixture()
        units = ["one/item.cpp", "two/item.cpp"]
        for i, unit in enumerate(units):
            source = host.repo / unit
            source.parent.mkdir()
            source.write_text(f'extern "C" int value{i}() {{ return {i}; }}\n')
        binary, _, hello = host.build_host("host", {unit: f"value{i}" for i, unit in enumerate(units)})
        host.start(binary, hello)
        for i, unit in enumerate(units):
            (host.repo / unit).write_text(f'extern "C" int value{i}() {{ return {i + 10}; }}\n')
        result = host.plan(units)
        self.assertEqual({m["name"] for m in result.members}, {"value0", "value1"})
        work = host.build / "plan"
        for i, unit in enumerate(units):
            for folder, suffixes in (("source", (".base.o", ".tree.o")), ("layout", (".base.o", ".tree.o")),
                                     ("tree", (".o", ".s", ".members.s"))):
                for suffix in suffixes:
                    path = delivery.unit_file(work / folder, unit, suffix)
                    self.assertTrue(path.is_file(), path)
                    if suffix == ".o":
                        self.assertIn(f"value{i}", delivery.defined_in(path))
                        self.assertNotIn(f"value{1 - i}", delivery.defined_in(path))

    def test_short_retained_names_need_one_recorded_unit(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            legacy = folder / "item.tree.o"
            legacy.touch()
            retained = delivery.delivery_history.retained_file
            self.assertEqual(retained(folder, "dir/item.cpp", ".tree.o", ["dir/item.cpp"]), legacy)
            units = ["item.cpp", "dir/item.cpp"]
            for unit in units:
                self.assertFalse(retained(folder, unit, ".tree.o", units).exists())
            for unit in units:
                output = delivery.unit_file(folder, unit, ".tree.o")
                output.parent.mkdir(parents=True, exist_ok=True)
                output.touch()
                self.assertEqual(retained(folder, unit, ".tree.o", units), output)

    def test_a_historical_name_with_two_suffixes_does_not_replace_another_units_evidence(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            units = ["model.cpp", "model.cpp.cc"]
            wanted = folder / "model.tree.o"
            other = folder / "model.cpp.tree.o"
            wanted.touch()
            other.touch()
            retained = delivery.delivery_history.retained_file
            self.assertEqual(retained(folder, units[0], ".tree.o", units), wanted)
            self.assertEqual(retained(folder, units[1], ".tree.o", units), other)

    def test_an_unrelated_unit_cannot_supply_the_changed_private_types_layout(self):
        host = self.host_fixture()
        template = """
namespace {
struct Hidden { unsigned a:1; unsigned b:7; };
static Hidden keptX;
__attribute__((noipa)) int readX(const Hidden& h) { return h.b; }
}
extern "C" int valueX() { return readX(keptX); }
extern "C" void writeX(unsigned n) { keptX.b=n; }
"""
        units = [host.UNIT, host.EXTRA]
        symbols = {}
        for unit, label in zip(units, ("A", "B")):
            (host.repo / unit).write_text(template.replace("X", label))
            symbols[unit] = ["value" + label, "write" + label, "_ZN12_GLOBAL__N_15read" + label + "ERKNS_6HiddenE"]
        binary, _, hello = host.build_host("host", symbols)
        host.start(binary, hello)
        source = host.repo / host.EXTRA
        source.write_text(source.read_text().replace("a:1", "a:2").replace("b:7", "b:6"))
        for i, ordered in enumerate((units, units[::-1], [host.EXTRA])):
            with self.subTest(ordered=ordered), self.assertRaisesRegex(delivery.PatchRefused, "Hidden: its layout differs.*keptB"):
                host.plan(ordered, name=f"plan{i}")

    def test_a_c_linkage_function_cannot_hide_a_changed_parameter_type(self):
        host = self.host_fixture()
        source = host.repo / host.UNIT
        text = ('struct Holder { unsigned first:1; unsigned second:7; }; '
                'extern "C" int value(const Holder& h) { return h.second; }')
        source.write_text(text)
        binary, _, hello = host.build_host("host", {host.UNIT: "value"})
        host.start(binary, hello)
        source.write_text(text.replace("first:1", "first:2").replace("second:7", "second:6"))
        with self.assertRaisesRegex(delivery.PatchRefused, "Holder: its layout differs.*bit-field"):
            host.plan()

    def test_lexical_type_in_a_method_signature_keeps_its_function_scope(self):
        host = self.host_fixture()
        source = host.repo / host.UNIT
        text = """
extern "C" int value() {
    struct Local { unsigned a:1; unsigned b:7; __attribute__((noipa)) int read() const { return b; } };
    static Local kept;
    return kept.read();
}
"""
        source.write_text(text)
        binary, _, hello = host.build_host("host", {host.UNIT: ["value", "_ZZ5valueENK5Local4readEv"]})
        host.start(binary, hello)
        source.write_text(text.replace("return kept.read();", "return kept.read() + 1;"))
        compatible = host.plan(name="compatible")
        self.assertTrue(any(row["compared"] and row["name"].endswith("::Local") for row in compatible.layouts),
                        compatible.layouts)
        source.write_text(text.replace("a:1", "a:2").replace("b:7", "b:6"))
        with self.assertRaisesRegex(delivery.PatchRefused, "Local: its layout differs.*bit-field"):
            host.plan()

    def test_an_ambiguous_function_signature_is_not_evidence_of_compatibility(self):
        host = self.host_fixture()
        binary, _, hello = host.build_host("host", {host.UNIT: "value"})
        host.start(binary, hello)
        (host.repo / host.UNIT).write_text('extern "C" int value() { return 11; }')
        read = delivery.layouts_in

        def ambiguous(path, *, signatures):
            layouts = read(path, signatures=signatures)
            signatures["value"] = None
            return layouts

        with patch.object(delivery, "layouts_in", ambiguous):
            with self.assertRaisesRegex(delivery.PatchRefused, "value:.*ambiguous debug information"):
                host.plan()

    def test_missing_root_member_or_alignment_is_not_a_comparison(self):
        member = delivery.Layout("Leaf", 4, [("x", 0, "int")], dependencies=set())
        outer = delivery.Layout("Outer", 8, [("item", 0, "Leaf*")], dependencies={"Leaf"})
        complete = {"Outer": outer, "Leaf": member}
        for name, a, b in [("Leaf", complete, {}), ("Leaf", {}, complete), ("Outer", complete, {"Outer": outer}),
                           ("Outer", {"Outer": outer}, {"Outer": outer})]:
            with self.subTest(name=name, a=list(a), b=list(b)), self.assertRaisesRegex(delivery.LayoutEvidenceMissing,
                                                                                      "layout of Leaf"):
                delivery.layout_difference(name, a, b)
        explicit = delivery.Layout("Leaf", 4, member.members, alignment=4, dependencies=set())
        with self.assertRaisesRegex(delivery.LayoutEvidenceMissing, "alignment of Leaf"):
            delivery.layout_difference("Outer", complete, {"Outer": outer, "Leaf": explicit})
        incomplete = delivery.Layout("Leaf", 4, member.members, dependencies=set(), incomplete=("unknown field offset",))
        with self.assertRaisesRegex(delivery.LayoutEvidenceMissing, "unknown field offset"):
            delivery.layout_difference("Outer", complete, {"Outer": outer, "Leaf": incomplete})

    def test_a_plan_refuses_an_uncompared_parameter_or_nested_layout(self):
        host = self.host_fixture()
        source = host.repo / host.UNIT
        text = 'struct Leaf { int x; }; struct Holder { Leaf a; }; extern "C" int value(Holder& h) { return h.a.x; }'
        source.write_text(text)
        binary, _, hello = host.build_host("host", {host.UNIT: "value"})
        host.start(binary, hello)
        source.write_text(text.replace("return h.a.x", "return 1 + h.a.x"))
        read = delivery.layouts_in
        for missing in ("Leaf", "Holder"):
            def omit(path, *, signatures):
                layouts = read(path, signatures=signatures)
                if path.name.endswith(".tree.o"):
                    del layouts[missing]
                return layouts

            with self.subTest(missing=missing), patch.object(delivery, "layouts_in", omit):
                with self.assertRaisesRegex(delivery.PatchRefused, f"the tree does not describe the layout of {missing}"):
                    host.plan(name=missing)

    def test_public_definitions_must_agree_including_the_linkage_of_members(self):
        name = "(anonymous namespace)::Hidden"
        hidden = delivery.Layout(name, 4, [], dependencies=set(), unit_local=True)
        pub = delivery.Layout("Public", 4, [("value", 0, name)], dependencies={name})
        a, b = delivery.LayoutBuild("base"), delivery.LayoutBuild("tree")
        for build in (a, b):
            build.add("one.cpp", {name: hidden, "Public": pub})
            build.add("two.cpp", {name: hidden, "Public": pub})
        with self.assertRaisesRegex(delivery.LayoutEvidenceMissing, "conflicting layouts for the public type Public"):
            delivery.LayoutComparison(a, b).difference(delivery.LayoutId("Public"), set())

    def test_public_evidence_can_be_read_from_another_unit(self):
        leaf = delivery.Layout("Public", 4, [], dependencies=set())
        outer = delivery.Layout("Outer", 8, [("p", 0, "Public*")], dependencies={"Public"})
        a, b = delivery.LayoutBuild("base"), delivery.LayoutBuild("tree")
        a.add("one.cpp", {"Outer": outer, "Public": leaf})
        b.add("one.cpp", {"Outer": outer})
        b.add("two.cpp", {"Public": leaf})
        self.assertIsNone(delivery.LayoutComparison(a, b).difference(delivery.LayoutId("Outer"), set()))
        b.add("third.cpp", {"Public": delivery.Layout("Public", 8, [], dependencies=set())})
        with self.assertRaisesRegex(delivery.LayoutEvidenceMissing, "conflicting layouts for the public type Public"):
            delivery.LayoutComparison(a, b).difference(delivery.LayoutId("Outer"), set())

    def test_an_admitted_private_type_does_not_admit_its_namesake(self):
        name = "(anonymous namespace)::Hidden"
        a, b = delivery.LayoutBuild("base"), delivery.LayoutBuild("tree")
        for unit in ("one.cpp", "two.cpp"):
            a.add(unit, {name: delivery.Layout(name, 4, [], dependencies=set(), unit_local=True)})
            b.add(unit, {name: delivery.Layout(name, 8, [], dependencies=set(), unit_local=True)})
        admitted = {delivery.LayoutId(name, "one.cpp")}
        change = delivery.LayoutComparison(a, b).difference(delivery.LayoutId(name, "two.cpp"), admitted)
        self.assertEqual(change.key, delivery.LayoutId(name, "two.cpp"))

    def test_missing_historical_type_and_split_object_are_reported_as_missing_evidence(self):
        host = self.host_fixture()
        source = host.repo / host.UNIT
        base = 'struct Visible { int x; }; struct Gone { int n; }; int read(Visible& v, Gone& g) { return v.x + g.n; }'
        source.write_text(base)
        host.build_host("host", {host.UNIT: "_Z4readR7VisibleR4Gone"})
        work = host.build / "delivery"
        retained = delivery.unit_file(work / "layout", host.UNIT, ".tree.o")
        retained.parent.mkdir(parents=True)
        module = work / "file.so"
        scratch = host.build / "scratch"
        entry = delivery.load_database(host.build / "compile_commands.json")[0]
        graph = {"objects": [{"output": entry.output}]}
        for split, reason in [(False, "does not describe the layout of Gone"), (True, "split DWARF")]:
            with self.subTest(split=split):
                source.write_text(base)
                flags = ["-g", "-gsplit-dwarf" if split else "-gno-split-dwarf"]
                subprocess.run(["c++", *flags, "-c", source, "-o", retained], check=True)
                source.write_text('struct Visible { int x; }; int read(Visible& v) { return v.x; }')
                history = delivery.delivery_history.History(str(module), units={host.UNIT: {}})
                earlier = delivery.EarlierDelivery("1", str(module), {host.UNIT: None}, {}, {}, history=history)
                delivery.compare_proposed_layouts(earlier, [entry], graph, host.repo, scratch)
                self.assertIn(reason, history.proposed[host.UNIT]["layoutEvidenceMissing"])


if __name__ == "__main__":
    unittest.main()
