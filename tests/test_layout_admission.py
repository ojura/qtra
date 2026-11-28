"""Compare the type layouts used by the host and the proposed delivery."""
from __future__ import annotations

from pathlib import Path
import tempfile
import unittest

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
                output.parent.mkdir(exist_ok=True)
                output.touch()
                self.assertEqual(retained(folder, unit, ".tree.o", units), output)


if __name__ == "__main__":
    unittest.main()
