"""These tests check the parts of tools/deliver_units.py that decide from files
alone, on objects and repositories made by the tests: which functions differ
between two builds of a unit, the symbols defined by an object, how a class's
layout is read from DWARF and compared, when a differing class is admitted,
which types are contained in a function's name, what happens to functions that
exist only in the base, and the commits that may be the source of a host's
build.

The delivery into a running host is checked by the procedure that performs it.
"""

from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import deliver_units  # noqa: E402
import elf_file  # noqa: E402
from inline_set import Use  # noqa: E402

BASE = r"""
struct Shape { int side; int depth; };
struct Holder { Shape shape; long count; };
int area(const Shape& s) { return s.side * s.side; }
int volume(const Shape& s) { return area(s) * s.depth; }
int retiredTotal = 0;
int counted(Holder& h) { return static_cast<int>(++h.count) + retiredTotal; }
"""

TREE = r"""
struct Shape { int side; int depth; };
struct Holder { Shape shape; long count; long more; };
int area(const Shape& s) { return s.side * s.side; }
int volume(const Shape& s) { return area(s) * s.depth + 1; }
int counted(Holder& h) { return static_cast<int>(++h.count); }
int fresh(int x) { return x * 3; }
"""


def compile_object(directory: Path, name: str, text: str, *options: str) -> Path:
    source = directory / f"{name}.cpp"
    source.write_text(text)
    output = directory / f"{name}.o"
    subprocess.run(["c++", "-O2", "-ffunction-sections", "-fdata-sections", *options, "-c", str(source),
                    "-o", str(output)], check=True)
    return output


class TwoBuilds(unittest.TestCase):
    def setUp(self) -> None:
        scratch = tempfile.TemporaryDirectory(prefix="qtra-deliver-")
        self.addCleanup(scratch.cleanup)
        self.directory = Path(scratch.name)

    def test_what_each_build_defines(self) -> None:
        base = deliver_units.defined_in(compile_object(self.directory, "base", BASE, "-g0"))
        tree = deliver_units.defined_in(compile_object(self.directory, "tree", TREE, "-g0"))
        self.assertIn("_Z4areaRK5Shape", base)
        self.assertEqual(base["retiredTotal"].kind, "OBJECT")
        self.assertNotIn("retiredTotal", tree, "the tree no longer has the object")
        self.assertIn("_Z5freshi", tree)
        self.assertNotIn("_Z5freshi", base)

    def test_object_reader_keeps_full_function_section_names(self) -> None:
        name = "long_function_" + "x" * 320
        source = f'extern "C" int {name}(int x) {{ return x + 1; }}'
        obj = compile_object(self.directory, "long-section", source, "-g0")
        defined = deliver_units.defined_in(obj)[name]
        self.assertEqual(defined.section, f".text.{name}")
        self.assertIn(f"<{name}>:", deliver_units.listing_of(obj, defined.section))

    def test_a_layout_that_grew_is_named_and_one_that_did_not_is_equal(self) -> None:
        base = deliver_units.layouts_in(compile_object(self.directory, "base", BASE, "-g", "-gno-split-dwarf"))
        tree = deliver_units.layouts_in(compile_object(self.directory, "tree", TREE, "-g", "-gno-split-dwarf"))
        self.assertEqual(base["Shape"].size, 8)
        self.assertEqual([m[:2] for m in base["Shape"].members], [("side", 0), ("depth", 4)])
        self.assertIsNone(deliver_units.layout_difference("Shape", base, tree))
        difference = deliver_units.layout_difference("Holder", base, tree)
        self.assertIsNotNone(difference)
        self.assertIn("Holder", difference)

    def test_debug_information_is_read_without_readelf(self) -> None:
        # The reader parses the object's DWARF itself, so it needs no program
        # on PATH. The static variable is found through its DW_OP_addr
        # location, and an array's type name shows the subrange's upper bound.
        text = """
struct Cell { int values[3]; const char* label; };
int counted(int x) { static Cell cell{}; cell.values[0] += x; return cell.values[0]; }
"""
        obj = compile_object(self.directory, "cell", text, *deliver_units.LAYOUT_OPTIONS)
        evidence = deliver_units.LocalEvidence()
        with patch.dict(os.environ, {"PATH": ""}):
            layouts = deliver_units.layouts_in(obj, locals=evidence)
        self.assertEqual(layouts["Cell"].size, 24)
        self.assertEqual(layouts["Cell"].members, [("values", 0, "int[2]"), ("label", 16, "const char*")])
        self.assertIn(("cell", {"Cell"}), evidence.statics)
        self.assertIn("_Z7countedi", evidence.functions)

    def test_split_dwarf_is_refused(self) -> None:
        # pyelftools reads only complete DWARF: in a split-DWARF object it
        # sees a skeleton unit, and in a .dwo file no unit at all. The reader
        # refuses both instead of returning no layouts.
        obj = compile_object(self.directory, "split", "struct Kept { int a; }; int f(Kept k) { return k.a; }\n",
                             "-g", "-gsplit-dwarf")
        for path, reason in ((obj, "split DWARF: the object has only a skeleton unit"),
                             (obj.with_suffix(".dwo"), "split-DWARF .dwo file")):
            with self.subTest(file=path.name):
                with self.assertRaises(deliver_units.PatchRefused) as refused:
                    deliver_units.layouts_in(path)
                self.assertIn(reason, refused.exception.reasons[0]["reason"])
                self.assertIn("-gno-split-dwarf", refused.exception.reasons[0]["remedy"])

    def test_a_unit_with_a_thread_local_variable_is_read(self) -> None:
        # The DWARF of a thread-local variable is relocated by
        # R_X86_64_DTPOFF32, a type pyelftools does not apply.
        text = "struct Counter { long n; };\nthread_local Counter counter;\nlong bump() { return ++counter.n; }\n"
        obj = compile_object(self.directory, "tls", text, *deliver_units.LAYOUT_OPTIONS)
        data = elf_file.read(obj)
        sections = elf_file.sections(data)
        self.assertIn("R_X86_64_DTPOFF32", {r.type_name for r in elf_file.relocations(data)
                                            if sections[r.applies_to].name.startswith(".debug")})
        evidence = deliver_units.LocalEvidence()
        layouts = deliver_units.layouts_in(obj, locals=evidence)
        self.assertEqual(layouts["Counter"].members, [("n", 0, "long int")])
        self.assertIn("_Z4bumpv", evidence.functions)

    def test_bit_field_width_and_position_in_a_held_class(self) -> None:
        text = """
struct Flags { unsigned first: WIDTH; unsigned second: REST; };
struct Holder { Flags flags; };
int second(const Holder& h) { return h.flags.second; }
"""
        for dwarf in ("-gdwarf-4", "-gdwarf-5"):
            with self.subTest(dwarf=dwarf):
                def layout(name, width, rest):
                    return deliver_units.layouts_in(compile_object(
                        self.directory, name, text.replace("WIDTH", str(width)).replace("REST", str(rest)), dwarf))

                base = layout("base", 1, 7)
                tree = layout("tree", 2, 6)
                moved = layout("moved", 2, 7)
                self.assertEqual(base["Flags"].size, tree["Flags"].size)
                self.assertEqual(base["Flags"].members, tree["Flags"].members)
                self.assertEqual(base["Flags"].size, moved["Flags"].size)
                difference = deliver_units.layout_difference("Holder", base, tree)
                self.assertEqual(difference.of, "Flags")
                self.assertIn("first, second", difference)
                self.assertIn("second", deliver_units.layout_difference("Holder", base, moved))

    def test_an_enum_by_its_values_and_a_class_in_an_unnamed_namespace_by_the_demanglers_name(self) -> None:
        text = r"""
namespace outer { enum class Kind { First, Second }; namespace { struct Inner { int a; }; } }
outer::Kind kindOf(int x) { return static_cast<outer::Kind>(x); }
int inner() { static outer::Inner held{1}; return held.a; }
"""
        base = deliver_units.layouts_in(compile_object(self.directory, "enum_base", text, "-g", "-gno-split-dwarf",
                                                       "-femit-class-debug-always"))
        added = deliver_units.layouts_in(compile_object(
            self.directory, "enum_added", text.replace("Second }", "Second, Third }"), "-g", "-gno-split-dwarf",
            "-femit-class-debug-always"))
        moved = deliver_units.layouts_in(compile_object(
            self.directory, "enum_moved", text.replace("First, Second", "Zeroth, First, Second"), "-g",
            "-gno-split-dwarf", "-femit-class-debug-always"))
        self.assertEqual([m[:2] for m in base["outer::Kind"].members], [("First", 0), ("Second", 1)])
        self.assertIn("outer::(anonymous namespace)::Inner", base)
        self.assertIsNone(deliver_units.layout_difference("outer::Kind", base, added),
                          "an added enumerator leaves the meaning of every stored value unchanged")
        self.assertEqual(deliver_units.enumerators_added(base["outer::Kind"], added["outer::Kind"]), ["Third"])
        self.assertIn("First", deliver_units.layout_difference("outer::Kind", base, moved))

    def test_a_held_class_that_changed_is_found_through_its_holder(self) -> None:
        base = {"Outer": deliver_units.Layout("Outer", 16, [("inner", 0, "Inner")], dependencies={"Inner"}),
                "Inner": deliver_units.Layout("Inner", 16, [("a", 0, "long"), ("b", 8, "long")], dependencies=set())}
        tree = {"Outer": deliver_units.Layout("Outer", 16, [("inner", 0, "Inner")], dependencies={"Inner"}),
                "Inner": deliver_units.Layout("Inner", 16, [("a", 0, "long"), ("c", 8, "long")], dependencies=set())}
        self.assertIn("Inner", deliver_units.layout_difference("Outer", base, tree))


LITERALS = r"""
void use(const char*);
void kept() { use("the same in both"); }
void changed() { use("BASE"); }
"""


class ChangedInSource(unittest.TestCase):
    """The planner decides whether a function changed from unoptimized compiles
    (SOURCE_OPTIONS), and there it has to compare each literal on its own: when
    one function's literal changes, the other function of the unit stays
    unchanged."""

    def setUp(self) -> None:
        scratch = tempfile.TemporaryDirectory(prefix="qtra-deliver-source-")
        self.addCleanup(scratch.cleanup)
        self.directory = Path(scratch.name)

    def compile(self, name: str, text: str) -> Path:
        source = self.directory / f"{name}.cpp"
        source.write_text(text)
        output = self.directory / f"{name}.o"
        subprocess.run(["c++", *deliver_units.SOURCE_OPTIONS, "-c", str(source), "-o", str(output)], check=True)
        return output

    def test_only_the_function_whose_literal_changed_differs(self) -> None:
        base = self.compile("base", LITERALS)
        tree = self.compile("tree", LITERALS.replace("BASE", "TREE, longer"))
        image = deliver_units.HostImage.__new__(deliver_units.HostImage)
        image.by_name = {}
        defined_base, defined_tree = deliver_units.defined_in(base), deliver_units.defined_in(tree)
        self.assertTrue(deliver_units.same_code(image, defined_base["_Z4keptv"], defined_tree["_Z4keptv"],
                                                base, tree))
        self.assertFalse(deliver_units.same_code(image, defined_base["_Z7changedv"], defined_tree["_Z7changedv"],
                                                 base, tree))


PREFIXED = r"""
#include <atomic>
std::atomic<int> counter;
int add() { return counter.fetch_add(1); }
void clear(long* p) { for (int i = 0; i < 64; ++i) p[i] = 0; }
"""


class PrefixedInstructions(unittest.TestCase):
    """An instruction after a prefix on the same line ("lock xaddl", "rep
    stosl") is part of the mnemonic. The extractor records only the operands'
    symbols, so the check for symbols that cannot be resolved by the loader
    does not list the mnemonic."""

    def test_the_names_are_the_operands_symbols(self) -> None:
        scratch = tempfile.TemporaryDirectory(prefix="qtra-deliver-prefix-")
        self.addCleanup(scratch.cleanup)
        directory = Path(scratch.name)
        source = directory / "prefixed.cpp"
        source.write_text(PREFIXED)
        assembly = directory / "prefixed.s"
        subprocess.run(["c++", "-Os", "-ffunction-sections", "-fdata-sections", "-S", str(source),
                        "-o", str(assembly)], check=True)
        text = assembly.read_text()
        self.assertIn("lock xadd", text, "the compiler emits the prefixed instruction this test reads")
        self.assertIn("rep stos", text)
        image = deliver_units.HostImage.__new__(deliver_units.HostImage)
        image.by_name = {}
        image.lookup = lambda name, file=None: []
        extractor = deliver_units.Extractor(deliver_units.AssemblyUnit(text), image, "prefixed.cpp", {}, 0, 0)
        for name in ("_Z3addv", "_Z5clearPl"):
            self.assertTrue(extractor.take_member(name), name)
        extractor.run()
        names = set(extractor.bindings)
        self.assertIn("counter", names)
        self.assertFalse(names & {"xaddl", "stosl", "stosq", "lock", "rep"}, sorted(names))


class UsedOnlyByTheSet(unittest.TestCase):
    """A class of an unnamed namespace whose layout differs is admitted when
    only the set's code creates and uses its objects."""

    LOCAL = "ns::(anonymous namespace)::Tables"
    # The mangled names of ns::(anonymous namespace)::consider(Tables const&)
    # and of its caller visit.
    CONSIDER = "_ZN2ns12_GLOBAL__N_18considerERKNS0_6TablesE"
    VISIT = "_ZN2ns12_GLOBAL__N_15visitEv"
    LAYOUTS = {LOCAL: deliver_units.Layout(LOCAL, 8, [("a", 0, "long")], dependencies=set(), unit_local=True)}

    def callers(self, name: str) -> list[str]:
        return [self.VISIT] if name == self.CONSIDER else []

    @staticmethod
    def called_from_outside(delivered: set[str]):
        return lambda name: name not in delivered

    def check(self, name: str, statics: list, functions: list, entered, callers=None):
        evidence = deliver_units.LocalEvidence({f: [] for f in functions}, [(n, {kind}) for n, kind in statics])
        return deliver_units.used_only_by_the_set(name, "unit.cpp", functions, self.LAYOUTS, entered,
                                                  callers or self.callers, evidence)

    def test_admitted_when_the_functions_taking_it_and_their_callers_are_delivered(self) -> None:
        why = self.check(self.LOCAL, [], [self.CONSIDER, self.VISIT],
                         self.called_from_outside({self.CONSIDER, self.VISIT}))
        self.assertIsNotNone(why)
        self.assertIn("consider", why[-1])

    def test_refused_when_a_caller_stays_at_the_hosts_version(self) -> None:
        self.assertIsNone(self.check(self.LOCAL, [], [self.CONSIDER, self.VISIT],
                                     self.called_from_outside({self.CONSIDER})))

    def test_admitted_when_a_copy_outside_the_set_is_called_only_from_it(self) -> None:
        # The host's other copy of consider, called only by the delivered one.
        other = "_ZN2ns12_GLOBAL__N_18considerERKNS0_6TablesE.part.0"
        why = self.check(self.LOCAL, [], [self.CONSIDER, other], lambda name: False,
                         lambda name: [self.CONSIDER] if name == other else [])
        self.assertIsNotNone(why)

    def test_refused_when_a_static_variable_contains_it(self) -> None:
        self.assertIsNone(self.check(self.LOCAL, [("held", self.LOCAL)], [self.CONSIDER],
                                     self.called_from_outside({self.CONSIDER, self.VISIT})))

    def test_refused_when_a_thread_local_variable_contains_it(self) -> None:
        # A thread-local variable's location is a DW_OP_form_tls_address, or
        # GCC's DW_OP_GNU_push_tls_address in DWARF 4, not a DW_OP_addr. It
        # counts as a variable with static storage does. Without it the type
        # would be admitted, because every function using it is in the set.
        text = """
namespace ns { namespace { struct Tables { long a; }; thread_local Tables held; } }
extern "C" long visit() { return ns::held.a; }
"""
        for dwarf, operation in (("-gdwarf-4", "DW_OP_GNU_push_tls_address"), ("-gdwarf-5", "DW_OP_form_tls_address")):
            with self.subTest(dwarf=dwarf), tempfile.TemporaryDirectory() as raw:
                obj = compile_object(Path(raw), "tls", text, "-O0", *deliver_units.LAYOUT_OPTIONS, dwarf)
                dies, order = deliver_units.debug_entries(obj)
                self.assertIn(operation, {op for offset in order for op in dies[offset]["attrs"].get("DW_AT_location", ())
                                          if dies[offset]["tag"] == "DW_TAG_variable"})
                evidence = deliver_units.LocalEvidence()
                layouts = deliver_units.layouts_in(obj, locals=evidence)
                self.assertIn(("held", {self.LOCAL}), evidence.statics)
                reasons: list[str] = []
                self.assertIsNone(deliver_units.used_only_by_the_set(
                    self.LOCAL, "tls.cpp", list(evidence.functions), layouts, lambda _: False, lambda _: [], evidence,
                    reasons=reasons))
                self.assertEqual(reasons, ["held, a variable with static or thread storage, can hold the changed type"])
                without = deliver_units.LocalEvidence(evidence.functions, [s for s in evidence.statics if s[0] != "held"],
                                                      evidence.opaque_parameters, evidence.unowned)
                self.assertIsNotNone(deliver_units.used_only_by_the_set(
                    self.LOCAL, "tls.cpp", list(evidence.functions), layouts, lambda _: False, lambda _: [], without))

    def test_refused_for_a_class_that_other_units_can_use(self) -> None:
        self.assertIsNone(self.check("ns::Tables", [], [], lambda name: True))

    def test_lexical_blocks_and_local_container_types_are_read_from_debug_information(self):
        text = r"""
namespace ns { namespace { struct Tables { long a; }; } }
extern "C" void consume(void*);
extern "C" void visit(bool use) {
    if (use) {
        struct Box { ns::Tables value; };
        Box local{};
        consume(&local.value);
    }
}
extern "C" int independent(int arg) { int local = arg * 2; return local; }
"""
        with tempfile.TemporaryDirectory() as raw:
            obj = compile_object(Path(raw), "locals", text, "-O0", "-g")
            evidence = deliver_units.LocalEvidence()
            layouts = deliver_units.layouts_in(obj, locals=evidence)
        box, = (name for name in layouts if name.endswith("::Box"))
        self.assertTrue(box.startswith("visit(bool)::"), box)
        self.assertIn(("local", {self.LOCAL, box}), evidence.functions["visit"])
        check = deliver_units.used_only_by_the_set
        self.assertIsNone(check(self.LOCAL, "locals.cpp", ["visit", "independent"], layouts,
                                lambda name: name == "visit", lambda _: [], evidence))
        self.assertIsNotNone(check(self.LOCAL, "locals.cpp", ["visit", "independent"], layouts,
                                   lambda name: name == "independent", lambda _: [], evidence))
        self.assertIsNone(check(self.LOCAL, "locals.cpp", ["visit", "independent"], layouts,
                                lambda name: name == "independent", lambda _: [], deliver_units.LocalEvidence()))

    def test_the_difference_reports_its_class_and_skips_an_admitted_one(self) -> None:
        base = {"Outer": deliver_units.Layout("Outer", 8, [("inner", 0, "Inner*")], dependencies={"Inner"}),
                "Inner": deliver_units.Layout("Inner", 8, [("a", 0, "long")], dependencies=set())}
        tree = {"Outer": deliver_units.Layout("Outer", 8, [("inner", 0, "Inner*")], dependencies={"Inner"}),
                "Inner": deliver_units.Layout("Inner", 16, [("a", 0, "long"), ("b", 8, "long")], dependencies=set())}
        found = deliver_units.layout_difference("Outer", base, tree)
        self.assertEqual(found.of, "Inner")
        self.assertIsNone(deliver_units.layout_difference("Outer", base, tree, admitted={"Inner"}))


class TypeNames(unittest.TestCase):
    """The planner reads types from a function's demangled name: its class with
    that class's template arguments, and its parameter types. The function's
    own name, its namespaces and a template function's return type are
    excluded."""

    def test_a_member_function(self) -> None:
        self.assertEqual(deliver_units.type_names(
            "_ZN13runtime_agent12PatchService12releaseEntryEPvbRSt6vectorImSaImEER7QString"),
            {"runtime_agent::PatchService", "std::vector", "std::allocator", "QString"})

    def test_a_destructor_names_its_class(self) -> None:
        self.assertEqual(deliver_units.type_names("_ZN12RuntimeAgent13CallbackLeaseD2Ev"),
                         {"RuntimeAgent::CallbackLease"})

    def test_a_template_argument_of_the_class_and_not_the_return_type(self) -> None:
        names = deliver_units.type_names(
            "_ZN12QHashPrivate4DataINS_4NodeIP12QLocalSocketN12RuntimeAgent11ClientStateEEEE12findOrInsertIS3_EENS7_"
            "15InsertionResultERKT_")
        self.assertIn("RuntimeAgent::ClientState", names)
        self.assertNotIn("QHashPrivate::Data::findOrInsert", names)
        self.assertFalse(any("InsertionResult" in name for name in names), names)

    def test_a_function_in_an_anonymous_namespace(self) -> None:
        names = deliver_units.type_names(
            "_ZN13runtime_agent12_GLOBAL__N_18considerERK12dl_phdr_infoRKNS0_13DynamicTablesERKNS0_4SpanERK10"
            "Elf64_Phdr.isra.0")
        self.assertIn("runtime_agent::(anonymous namespace)::DynamicTables", names)
        self.assertNotIn("anonymous", names)
        self.assertNotIn("runtime_agent::(anonymous namespace)::consider", names)


class BaseOnly(unittest.TestCase):
    """base_only_outcome classifies a function that exists in the base and not
    in the tree, by its callers and by whether the operator chose it."""

    def test_every_outcome(self) -> None:
        outcome = deliver_units.base_only_outcome
        self.assertEqual(outcome([], True, False), "unreachable")
        self.assertEqual(outcome([], False, False), "unreachable")
        self.assertEqual(outcome(["caller"], False, False), "left",
                         "one the operator did not choose stays with its callers")
        self.assertEqual(outcome(["caller"], True, False), "refused")
        self.assertEqual(outcome(["caller"], True, True), "adapter")
        self.assertEqual(outcome(["caller"], False, True), "adapter", "giving an adapter on the command line chooses it")


class NamedNotDelivered(unittest.TestCase):
    def test_each_named_function_left_out_says_why(self) -> None:
        found = deliver_units.named_not_delivered(
            ["member", "@unit.cpp", "adapted", "same", "fresh", "kept", "gone", "untouched"],
            {"member": {}}, {"adapted": "adapter"}, ["same"], ["fresh"], ["gone"], ["kept"], {})
        why = {entry["name"]: entry["why"] for entry in found}
        self.assertEqual(set(why), {"same", "fresh", "kept", "gone", "untouched"})
        self.assertIn("optimized code differs", why["same"])
        self.assertIn("only the tree has it", why["fresh"])
        self.assertIn("left", why["kept"])
        self.assertIn("only the base has it", why["gone"])
        self.assertIn("does not contain an inlined copy", why["untouched"])


class BuildOnly(unittest.TestCase):
    """agentctl patch --deliver --build-only builds the module and stops: it
    calls plan_delivery with dry_run false and does not load or bind the
    module."""

    def test_it_builds_and_does_not_load(self) -> None:
        import agentctl
        from unittest import mock

        calls: dict[str, object] = {}

        def plan(client: object, **fields: object) -> object:
            calls["dry_run"] = fields["dry_run"]
            return mock.Mock(to_json=lambda: {"module": "/w/delivery.so"})

        client = mock.Mock()
        args = agentctl.build_parser().parse_args(
            ["patch", "--deliver", "src/agent/trap_gateway.cpp", "--build-only", "--workdir", "/w"])
        with mock.patch.object(deliver_units, "plan_delivery", plan), \
                mock.patch.object(deliver_units, "load_and_bind") as load_and_bind:
            code, answer = agentctl.deliver_command(client, args)
        self.assertEqual((code, answer), (0, {"module": "/w/delivery.so"}))
        self.assertIs(calls["dry_run"], False)
        load_and_bind.assert_not_called()
        client.request.assert_not_called()

    def test_the_normal_command_does_not_load_an_empty_delivery(self) -> None:
        import agentctl
        from unittest import mock

        client = mock.Mock()
        args = agentctl.build_parser().parse_args(["patch", "--deliver", "unit.cpp", "--workdir", "/w"])
        empty = mock.Mock(module=None, to_json=lambda: {"module": None})
        with mock.patch.object(deliver_units, "plan_delivery", return_value=empty) as plan, \
                mock.patch.object(deliver_units, "load_and_bind") as load_and_bind:
            code, answer = agentctl.deliver_command(client, args)
        self.assertEqual((code, answer), (0, {"module": None}))
        self.assertIs(plan.call_args.kwargs["dry_run"], False)
        load_and_bind.assert_not_called()
        client.request.assert_not_called()

    def test_a_delivery_reports_the_checks_of_the_host_before_and_after_it(self) -> None:
        # A delivery takes the same readings as a reload (tools/host_state.py).
        # The delivery's module is new and its bindings are new entries, and an
        # entry of another module that changes during the delivery fails the
        # checks.
        import agentctl
        from unittest import mock

        def host(entries: list, modules: list) -> dict:
            return {"hello": {"pid": 1, "name": "h"}, "module.list": modules, "patch.entries": entries}

        old = {"id": "4", "kind": "snippet", "name": "keeper", "path": "/k.so", "lastExecutor": "gui",
               "hadSuccessfulRun": True, "declaredExecutor": "gui", "admittedBy": "interface"}
        delivery = {"id": "9", "kind": "snippet", "name": "inline patch: delivery: unit.cpp", "path": "/w/d.so",
                    "lastExecutor": "gui", "hadSuccessfulRun": True, "declaredExecutor": "gui",
                    "admittedBy": "accepted"}
        kept = {"entry": "0x1", "symbol": "kept", "bindings": [{"id": "1", "owner": "4"}], "liveBindings": 1}
        bound = {"entry": "0x2", "symbol": "delivered", "bindings": [{"id": "2", "owner": "9"}], "liveBindings": 1}

        for other_changed in (False, True):
            state = {"now": host([kept], [old])}

            class Client:
                def subscribe(self, prefixes: list) -> None:
                    pass

                def request(self, command: str, params: dict | None = None, **_: object) -> object:
                    if command in state["now"]:
                        return state["now"][command]
                    if command == "stash.get":
                        raise agentctl.ProtocolError("stash_key_not_found: none", "stash_key_not_found")
                    if command == "object.tree":
                        raise agentctl.ProtocolError("object_not_found: none", "object_not_found")
                    raise AssertionError(command)

            def load_and_bind(client: object, planned: object) -> tuple[str, dict]:
                after_kept = {**kept, "bindings": []} if other_changed else kept
                state["now"] = host([after_kept, bound], [old, delivery])
                return "9", {"bound": True}

            args = agentctl.build_parser().parse_args(["patch", "--deliver", "unit.cpp", "--workdir", "/w"])
            planned = mock.Mock(module="/w/d.so", to_json=lambda: {"module": "/w/d.so"})
            with self.subTest(other_changed=other_changed), \
                    mock.patch.object(deliver_units, "plan_delivery", return_value=planned), \
                    mock.patch.object(deliver_units, "load_and_bind", load_and_bind):
                code, answer = agentctl.deliver_command(Client(), args)
                results = {r["check"]: r for r in answer["checks"]["results"]}
                self.assertEqual(results["successor:inline patch: delivery: unit.cpp"]["outcome"], "passed")
                self.assertEqual(results["stayed"]["outcome"], "passed")
                self.assertEqual(results["patch.entries"]["outcome"], "failed" if other_changed else "passed",
                                 results["patch.entries"])
                self.assertEqual(code, 1 if other_changed else 0)


ALIASED = r"""
#include <string>
struct Holder { std::string text; __attribute__((noinline)) ~Holder() { text.clear(); } };
int f(const char* p) { Holder h{p}; return int(h.text.size()); }
"""


class Aliases(unittest.TestCase):
    """Taken code that calls a destructor by its D1 alias gets the alias
    defined again in the extracted assembly, next to the D2 body behind the
    alias."""

    def test_the_alias_of_a_taken_body_is_defined(self) -> None:
        scratch = tempfile.TemporaryDirectory(prefix="qtra-deliver-alias-")
        self.addCleanup(scratch.cleanup)
        directory = Path(scratch.name)
        source = directory / "aliased.cpp"
        source.write_text(ALIASED)
        assembly = directory / "aliased.s"
        subprocess.run(["c++", "-O2", "-ffunction-sections", "-fdata-sections", "-S", str(source),
                        "-o", str(assembly)], check=True)
        text = assembly.read_text()
        self.assertIn("call\t_ZN6HolderD1Ev", text, "the compiler calls the destructor by its alias")
        image = deliver_units.HostImage.__new__(deliver_units.HostImage)
        image.by_name = {}
        image.lookup = lambda name, file=None: []
        extractor = deliver_units.Extractor(deliver_units.AssemblyUnit(text), image, "aliased.cpp",
                                            {"_Z1fPKc": "__qtra_member_0"}, 0, 0)
        self.assertTrue(extractor.take_member("_Z1fPKc"))
        extractor.run()
        output = extractor.assembly()
        self.assertIn("\t.set\t_ZN6HolderD1Ev, _ZN6HolderD2Ev", output)
        self.assertIn("\t.hidden\t_ZN6HolderD1Ev", output)


class EarlierDeliveries(unittest.TestCase):
    """A second delivery finds names in the first one. A function rebuilt by
    the first delivery resolves to its replacement there, and a name defined
    only by the first delivery resolves to its definition, so both deliveries
    share that code and state. A delivery refuses to use an earlier one whose
    compiled inputs differ."""

    HOST_BASE = 0x10000

    class Host:
        def __init__(self, symbols):
            self.symbols = symbols

        def lookup(self, name, file=None):
            return [s for s in self.symbols if s.name == name]

    def delivery(self, blob: str) -> "deliver_units.EarlierDelivery":
        return deliver_units.EarlierDelivery(
            module_id="39", path="/m.so", units={"src/unit.cpp": blob},
            members={"visit": {"role": "rebuilt", "replacement": 0x801000},
                     "entry": {"role": "entry", "replacement": 0x802000}},
            definitions={"tableCount": (0x8f0000, "OBJECT", True, "unit.cpp")})

    def setUp(self) -> None:
        own = deliver_units.HostSymbol("visit", 0x500, 16, "FUNC", True, False, False, False, "unit.cpp")
        entry = deliver_units.HostSymbol("entry", 0x600, 16, "FUNC", False, False, True, False, None)
        self.host = self.Host([own, entry])

    def test_names_resolve_into_a_delivery_of_the_same_tree(self) -> None:
        earlier = [self.delivery("b1")]
        current = deliver_units.current_deliveries(earlier, {"src/unit.cpp": "b1"})
        image = deliver_units.ImageWithDeliveries(self.host, self.HOST_BASE, earlier, current)
        visit = image.lookup("visit")[0]
        self.assertEqual(self.HOST_BASE + visit.address, 0x801000, "the rebuilt copy, not the host's old code")
        self.assertEqual((visit.local, visit.file), (True, "unit.cpp"))
        self.assertEqual(image.lookup("entry")[0].address, 0x600, "an entry is redirected at the host's address")
        table = image.lookup("tableCount")[0]
        self.assertEqual(self.HOST_BASE + table.address, 0x8f0000)
        self.assertEqual(image.taken, {"visit": "39", "entry": "39", "tableCount": "39"})

    def test_another_version_refuses_code_and_state_lookups(self) -> None:
        earlier = [self.delivery("b0")]
        current = deliver_units.current_deliveries(earlier, {"src/unit.cpp": "b1"})
        image = deliver_units.ImageWithDeliveries(self.host, self.HOST_BASE, earlier, current)
        for name in ("visit", "entry", "tableCount"):
            with self.subTest(name=name), self.assertRaisesRegex(deliver_units.PatchRefused, "still bound"):
                image.lookup(name)

    def test_an_earlier_delivery_depends_on_the_code_and_state_it_reused(self) -> None:
        first = self.delivery("b1")
        second = deliver_units.EarlierDelivery("40", "/n.so", {"second.cpp": "b2"}, {}, {}, ("39",))
        third = deliver_units.EarlierDelivery("41", "/p.so", {"third.cpp": "b3"}, {}, {}, ("40",))
        current = {"src/unit.cpp": "b1", "second.cpp": "b2", "third.cpp": "b3"}
        self.assertEqual(deliver_units.current_deliveries([first, second, third], current), {"39", "40", "41"})
        self.assertEqual(deliver_units.current_deliveries([second, third], current), set())
        changed = {**current, "src/unit.cpp": "b0"}
        self.assertEqual(deliver_units.current_deliveries([first, second, third], changed), set())


class RefusedEntries(unittest.TestCase):
    """When the planner refuses a member's entry, the member is rebuilt if
    every caller is in the set, rebound through its words if only words hold
    its address, and refused otherwise."""

    @staticmethod
    def use(how: str, function: str | None) -> object:
        return Use(function, 0, how, ".data.rel.ro")

    def test_every_outcome(self) -> None:
        outcome = deliver_units.refused_entry_outcome
        members = {"caller", "other"}
        self.assertEqual(outcome([self.use("call", "caller"), self.use("jump", "other.cold")], members, False),
                         "rebuilt")
        self.assertEqual(outcome([self.use("address", None)], members, True), "word")
        self.assertIsNone(outcome([self.use("call", "outside")], members, True))
        self.assertIsNone(outcome([self.use("address", None), self.use("call", "caller")], members, True))
        self.assertIsNone(outcome([self.use("address", None)], members, False))


class SourceNames(unittest.TestCase):
    def test_clone_and_part_suffixes_are_removed(self) -> None:
        self.assertEqual(deliver_units.source_name("_Z1fv.isra.0.cold"), "_Z1fv")
        self.assertEqual(deliver_units.source_name("_Z1fv.constprop.0"), "_Z1fv")
        self.assertEqual(deliver_units.source_name("_Z1fv"), "_Z1fv")


class OwnObjects(unittest.TestCase):
    """An object owned by the module blocks the module's release when a
    function that uses the object has a copy in the host. An object used only
    by the tree's own functions is private."""

    def test_both_cases(self) -> None:
        host = {"_Z6onTrapi", "_Z7considerv"}.__contains__
        self.assertTrue(deliver_units.own_blocks_release(["_Z6onTrapi", "_Z5freshv"], host))
        self.assertTrue(deliver_units.own_blocks_release(["_Z7considerv.isra.0"], host),
                        "a clone of a function the host has")
        self.assertFalse(deliver_units.own_blocks_release(["_Z13hostBuiltFromv"], host))
        self.assertFalse(deliver_units.own_blocks_release([], host))


class Candidates(unittest.TestCase):
    """base_candidates keeps a commit only when every header blob listed in the
    host's record is the commit's blob."""

    def test_only_commits_with_the_records_headers(self) -> None:
        scratch = tempfile.TemporaryDirectory(prefix="qtra-deliver-repo-")
        self.addCleanup(scratch.cleanup)
        repo = Path(scratch.name)
        git = ["git", "-C", str(repo), "-c", "user.name=t", "-c", "user.email=t@t"]
        subprocess.run(git[:3] + ["init", "-q"], check=True)
        (repo / "unit.cpp").write_text('#include "h.h"\nint f() { return 1; }\n')
        (repo / "h.h").write_text("int f();\n")
        subprocess.run(git + ["add", "."], check=True)
        subprocess.run(git + ["commit", "-q", "-m", "first"], check=True)
        first_blob = subprocess.run(git[:3] + ["rev-parse", "HEAD:h.h"], capture_output=True, text=True,
                                    check=True).stdout.strip()
        (repo / "h.h").write_text("int f();\nint g();\n")
        (repo / "unit.cpp").write_text('#include "h.h"\nint f() { return 2; }\n')
        subprocess.run(git + ["commit", "-q", "-am", "second"], check=True)
        executable = repo / "host"
        executable.write_text("")
        record = {"headers": {"source:h.h": {"digest": "x", "blob": first_blob}}}
        kept = deliver_units.base_candidates(repo, record, executable, ["unit.cpp"])
        first = subprocess.run(git[:3] + ["rev-list", "--max-parents=0", "HEAD"], capture_output=True,
                               text=True, check=True).stdout.strip()
        self.assertEqual(kept, [first], "the second commit's header is not the record's")


class DeliveryPlan(unittest.TestCase):
    """These tests plan against a privately started ELF, with a stub for the
    RPC transport."""

    UNIT = "unit.cpp"
    EXTRA = "extra.cpp"

    def setUp(self) -> None:
        scratch = tempfile.TemporaryDirectory(prefix="qtra-delivery-plan-")
        self.addCleanup(scratch.cleanup)
        self.repo = Path(scratch.name) / "source"
        self.repo.mkdir()
        self.build = Path(scratch.name) / "build"
        self.build.mkdir()
        (self.build / "CMakeCache.txt").write_text(f"CMAKE_HOME_DIRECTORY:INTERNAL={self.repo}\n")
        # main is not part of the delivery. The process stays alive without a display.
        (self.repo / "main.cpp").write_text('#include <unistd.h>\nint main() { for (;;) pause(); }\n')
        (self.repo / self.UNIT).write_text('extern "C" int value() { return 3; }\n')
        self.git("init", "-q")
        self.commit()
        self.modules = []

    def git(self, *args):
        return subprocess.check_output(["git", "-C", str(self.repo), "-c", "user.name=t", "-c", "user.email=t@t",
                                        *args], text=True).strip()

    def commit(self):
        self.git("add", ".")
        self.git("commit", "-qm", "fixture")
        return self.git("rev-parse", "HEAD")

    def build_host(self, name, symbols, amend_record=None, *, compile_options=()):
        from analyze_coverage import graph_path

        binary = self.build / name
        compilations = []
        objects = []
        database = []
        for unit in (*symbols, "main.cpp"):
            source = self.repo / unit
            output = f"objects/{unit}.o"
            (self.build / output).parent.mkdir(parents=True, exist_ok=True)
            args = ["c++", "-O2", "-fPIE", *compile_options, "-c", str(source), "-o", output]
            subprocess.run(args, cwd=self.build, check=True)
            compilations.append((args, self.build, source))
            objects.append({"output": output, "source": str(source)})
            database.append({"directory": str(self.build), "arguments": args, "file": str(source), "output": output})
        (self.build / "compile_commands.json").write_text(json.dumps(database))
        subprocess.run(["c++", "-pie", "-rdynamic", *(o["output"] for o in objects), "-o", str(binary)],
                       cwd=self.build, check=True)
        mi = deliver_units.module_interface
        record = mi.record_for(compilations, mi.trees(self.build), self.build)
        if amend_record is not None:
            amend_record(record)
        mi.embed(binary, record)
        build_id = deliver_units.HostImage(binary).build_id
        manifest = self.build / f"{build_id}.json"
        manifest.write_text("{}")
        graph_path(self.build, build_id).write_text(json.dumps({
            "objects": objects, "functions": {symbol: {"definedIn": [i]}
                                              for i, names in enumerate(symbols.values())
                                              for symbol in ((names,) if isinstance(names, str) else names)},
        }))
        return binary, record, {"uid": os.getuid(), "buildId": build_id, "builtFrom": record["revision"],
                                "coverageManifest": str(manifest)}

    def start(self, binary, hello):
        from private_display import POISON_FREED_MEMORY, yield_to_live_hosts

        yield_to_live_hosts()
        env = dict(os.environ, GLIBC_TUNABLES=POISON_FREED_MEMORY)
        env.pop("DISPLAY", None)
        env.pop("WAYLAND_DISPLAY", None)
        process = subprocess.Popen([str(binary)], env=env)
        self.addCleanup(self.stop, process)
        self.hello = dict(hello, pid=process.pid)

    @staticmethod
    def stop(process):
        process.terminate()
        process.wait(timeout=5)

    def request(self, method, params=None):
        if method == "hello":
            return self.hello
        if method == "module.list":
            return self.modules
        if method == "patch.check":
            return [{"symbol": name, "code": 0} for name in params["symbols"]]
        if method == "patch.entries":
            # A dry run attaches a supersession proposal to an earlier
            # delivery's refusal, and the proposal reads the entries. This fake
            # host has not redirected any entry.
            return []
        self.fail(f"dry-run planning made an unexpected RPC: {method}")

    def plan(self, units=None, name="plan", functions=(), dry_run=True):
        return deliver_units.plan_delivery(self, units=units or [self.UNIT], build_dir=self.build,
                                           workdir=self.build / name, dry_run=dry_run, functions=functions)

    def test_imports_use_the_verified_mapping_not_a_rebuilt_module_path(self):
        import ctypes
        import mmap
        import shutil

        path = self.build / "module.so"
        shutil.copyfile("/bin/true", path)
        self.modules = [{"id": "10", "path": str(path)}]
        with path.open("rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_COPY) as mapped:
            at = ctypes.addressof(ctypes.c_char.from_buffer(mapped))
            imports = deliver_units.module_imports(self, os.getpid(), [])
            self.assertTrue(imports[str(path)])
            with deliver_units.elf_file.pinned_mapping(os.getpid(), path, addresses=[at]) as held:
                old = deliver_units.EarlierDelivery("10", str(path), {}, {}, {}, pin=held)
                new = path.with_name("replacement")
                new.write_bytes(b"not the module")
                new.replace(path)
                self.assertEqual(deliver_units.module_imports(self, os.getpid(), [old]), imports)
                with self.assertRaisesRegex(deliver_units.PatchRefused, "could not verify imports"):
                    deliver_units.module_imports(self, os.getpid(), [])

    TABLE_SOURCE = '''
static const int lookup[] = {3, 7, 11, 17};
extern "C" int value(unsigned i) { return lookup[i & 3]; }
extern "C" int other(unsigned i) { return lookup[(i + 1) & 3]; }
extern "C" int unrelated() { return 5; }
'''

    def test_data_only_change_selects_table_readers_and_extracts_the_table(self):
        source = self.repo / self.UNIT
        source.write_text(self.TABLE_SOURCE)
        binary, _, hello = self.build_host("host", {self.UNIT: ["value", "other", "unrelated"]})
        self.start(binary, hello)
        unchanged = self.plan(name="unchanged")
        self.assertEqual(unchanged.members, [])
        self.assertEqual(unchanged.changedObjects, [])
        self.assertIsNone(unchanged.module)

        source.write_text(self.TABLE_SOURCE.replace("3, 7", "19, 7"))
        plan = self.plan()
        self.assertEqual({m["name"] for m in plan.members}, {"value", "other"})
        self.assertEqual(len(plan.changedObjects), 1)
        table, = plan.changedObjects
        self.assertEqual(table["usedBy"], ["other", "value"])
        self.assertTrue(table["readByTheDelivery"])
        self.assertEqual(table["leftUsingOldData"], [])
        own, = plan.own
        self.assertEqual((own["name"], own["size"], own["usedBy"]),
                         (table["name"], 16, ["other", "value"]))
        assembly = deliver_units.unit_file(self.build / "plan/tree", self.UNIT, ".members.s").read_text()
        self.assertRegex(assembly, r"\.long\s+19\b")

        named = self.plan(name="both", functions=["value", "other"])
        self.assertEqual(named.changedObjects, plan.changedObjects)
        with self.assertRaisesRegex(deliver_units.PatchRefused, "leaves these readers using the old data: other"):
            self.plan(name="partial", functions=["value"])

        source.write_text(source.read_text().replace("return 5", "return 23"))
        left = self.plan(name="unrelated", functions=["unrelated"])
        self.assertEqual([m["name"] for m in left.members], ["unrelated"])
        self.assertFalse(left.changedObjects[0]["readByTheDelivery"])
        self.assertEqual(left.changedObjects[0]["leftUsingOldData"], ["other", "value"])
        self.assertEqual(left.own, [])

    def test_data_only_change_refuses_a_table_address_stored_in_data(self):
        source = self.repo / self.UNIT
        text = self.TABLE_SOURCE + '''
static const int* volatile saved = lookup;
extern "C" int indirect(unsigned i) { return saved[i & 3]; }
'''
        source.write_text(text)
        binary, _, hello = self.build_host("host", {self.UNIT: ["value", "other", "indirect"]})
        self.start(binary, hello)
        source.write_text(text.replace("3, 7", "19, 7"))
        with self.assertRaisesRegex(deliver_units.PatchRefused, "data relocation.*takes the object's address"):
            self.plan()

    def test_data_only_change_rebuilds_a_local_table_reader_with_its_caller(self):
        source = self.repo / self.UNIT
        text = '''
static const int lookup[] = {3, 7, 11, 17};
static __attribute__((noipa)) int local(unsigned i) { return lookup[i & 3]; }
extern "C" int value(unsigned i) { return local(i); }
'''
        source.write_text(text)
        binary, _, hello = self.build_host("host", {self.UNIT: ["_ZL5localj", "value"]})
        self.start(binary, hello)
        source.write_text(text.replace("3, 7", "19, 7"))
        plan = self.plan()
        self.assertEqual({m["name"]: m["role"] for m in plan.members}, {"_ZL5localj": "rebuilt", "value": "entry"})
        self.assertEqual(plan.changedObjects[0]["usedBy"], ["_ZL5localj"])
        self.assertEqual(plan.changedObjects[0]["leftUsingOldData"], [])
        self.assertEqual(plan.own[0]["usedBy"], ["_ZL5localj"])

    def test_data_only_change_refuses_a_table_address_returned_by_code(self):
        source = self.repo / self.UNIT
        text = self.TABLE_SOURCE + 'extern "C" const int* address() { return lookup; }\n'
        source.write_text(text)
        binary, _, hello = self.build_host("host", {self.UNIT: ["value", "other", "address"]})
        self.start(binary, hello)
        source.write_text(text.replace("3, 7", "19, 7"))
        with self.assertRaisesRegex(deliver_units.PatchRefused, 'address takes the address.*return.*can expose'):
            self.plan()

    def test_a_second_plan_does_not_reuse_a_delivery_after_its_inline_header_changes(self):
        from unittest import mock

        source = self.repo / self.UNIT
        source.write_text('#include "helper.h"\nextern "C" int value() { return helper(); }\n')
        header = self.repo / "helper.h"
        text = 'static inline __attribute__((always_inline)) int helper() { return N; }\n'
        header.write_text(text.replace("N", "3"))
        binary, _, hello = self.build_host("host", {self.UNIT: "value"})
        self.start(binary, hello)
        header.write_text(text.replace("N", "7"))
        first = self.plan(name="first")
        self.assertEqual([m["name"] for m in first.members], ["value"])

        self.modules = [{"id": "39", "name": deliver_units.DELIVERY_PREFIX, "path": str(binary)}]
        base, _ = deliver_units.choose_module_base(self.hello["pid"])
        address = base + deliver_units.HostImage(binary).lookup("value")[0].address
        status = {"bound": True, "placed": True, "identity": {"units": first.units},
                  "members": [{"name": "value", "role": "entry", "replacement": hex(address)}],
                  "ownChanged": ["count"]}
        with mock.patch.object(deliver_units, "run_module", return_value=status) as rpc:
            with mock.patch.object(deliver_units, "compile_module") as compiler:
                unchanged = self.plan(name="unchanged", functions=["value"], dry_run=False)
            compiler.assert_not_called()
            self.assertIsNone(unchanged.module)
            self.assertEqual(unchanged.members, [])
            self.assertTrue(unchanged.earlierDeliveries[0]["sameTree"])
            self.assertEqual(unchanged.earlierDeliveries[0]["alreadyDelivered"], ["value"])
            self.assertIn("already runs the verified code", unchanged.namedNotDelivered[0]["why"])

            header.write_text(text.replace("N", "11"))
            self.assertEqual(self.git("hash-object", self.UNIT), first.units[0]["treeBlob"])
            with self.assertRaisesRegex(deliver_units.PatchRefused,
                                        "earlier delivery 39 is still bound.*changed state in count"):
                self.plan(name="header-changed")
            self.assertEqual(rpc.call_args_list, [mock.call(self, "39", {"action": "status"})] * 2)

        self.modules = []
        changed = self.plan(name="without-earlier")
        self.assertEqual([m["name"] for m in changed.members], ["value"])
        self.assertNotEqual(changed.units[0]["compiledIdentity"], first.units[0]["compiledIdentity"])

    def test_plan_refuses_a_held_layout_with_shifted_bit_fields(self):
        text = '''
struct Flags { unsigned first: WIDTH; unsigned second: REST; };
struct Holder { Flags flags; };
int value(const Holder& h) { return h.flags.second; }
'''
        source = self.repo / self.UNIT
        source.write_text(text.replace("WIDTH", "1").replace("REST", "7"))
        binary, _, hello = self.build_host("host", {self.UNIT: "_Z5valueRK6Holder"})
        self.start(binary, hello)
        source.write_text(text.replace("WIDTH", "2").replace("REST", "6"))
        with self.assertRaisesRegex(deliver_units.PatchRefused, "Flags: its layout differs.*bit-field"):
            self.plan()

    def test_private_layout_admission_checks_outside_local_objects(self):
        private = """
namespace {
struct Hidden { int a; int b; };
__attribute__((noipa)) int readHidden(const Hidden& p) { return p.b; }
}
extern "C" int value(int a) { Hidden local{a, a}; return readHidden(local); }
"""
        positive = 'extern "C" int outside(int a) { int local = a * 3; return local; }\n'
        negative = """
extern "C" __attribute__((noipa)) int erased(void* p) { return readHidden(*static_cast<Hidden*>(p)); }
extern "C" int outside(int a) {
    if (a) {
        struct Box { Hidden p; };
        Box local{{a, a}};
        return erased(&local.p);
    }
    return 0;
}
"""
        helper = "_ZN12_GLOBAL__N_110readHiddenERKNS_6HiddenE"
        opaque = negative[:negative.index('extern "C" int outside')] + (
            'extern "C" int outside(int a) { return erased(new Hidden{a, a}); }\n')
        for term, outside in (("positive", positive), ("negative", negative), ("opaque", opaque)):
            with self.subTest(term=term):
                source = self.repo / self.UNIT
                source.write_text(private + outside)
                names = ["value", "outside", helper] + (["erased"] if term != "positive" else [])
                binary, _, hello = self.build_host(term, {self.UNIT: names})
                self.start(binary, hello)
                source.write_text((private + outside).replace("int b;", "int inserted; int b;"))
                if term != "positive":
                    reason = "outside has local of the changed type" if term == "negative" else "opaque parameter"
                    with self.assertRaisesRegex(deliver_units.PatchRefused, "Hidden: its layout differs.*" + reason):
                        self.plan(name=term + "-plan", functions=["value", helper])
                else:
                    plan = self.plan(name=term + "-plan", functions=["value", helper])
                    hidden = next(item for item in plan.layouts if item["name"].endswith("::Hidden"))
                    self.assertTrue(hidden["differs"])
                    self.assertNotIn("outside", [m["name"] for m in plan.members])

    def test_release_only_source_change_is_a_delivery_member(self):
        text = '''
extern "C" int value() {
#ifdef __OPTIMIZE__
    return 7;
#else
    return 4;
#endif
}
'''
        (self.repo / self.UNIT).write_text(text)
        binary, _, hello = self.build_host("host", {self.UNIT: "value"})
        self.start(binary, hello)
        (self.repo / self.UNIT).write_text(text.replace("return 7", "return 11"))
        self.assertEqual([member["name"] for member in self.plan().members], ["value"])

    def test_unexplained_optimized_change_is_not_treated_as_unchanged(self):
        text = '''
static inline int helper(int x) { return __builtin_constant_p(x) ? 7 : x; }
extern "C" int value() { return helper(42); }
'''
        (self.repo / self.UNIT).write_text(text)
        relay = 'extern "C" int value(); extern "C" int relay() { return value() + 1; }\n'
        (self.repo / self.EXTRA).write_text(relay)
        symbols = {self.UNIT: "value", self.EXTRA: "relay"}
        binary, _, hello = self.build_host("host", symbols)
        self.start(binary, hello)
        (self.repo / self.UNIT).write_text(text.replace("? 7", "? 11"))
        with self.assertRaisesRegex(deliver_units.PatchRefused, "value: its optimized code differs"):
            self.plan(list(symbols))
        partial = self.plan(list(symbols), functions=["other"])
        self.assertEqual(partial.members, [])
        self.assertEqual(partial.optimizedOnlyDifferences, ["value"])
        (self.repo / self.EXTRA).write_text(relay.replace("+ 1", "+ 2"))
        with self.assertRaisesRegex(deliver_units.PatchRefused, r"value: the delivered code calls"):
            self.plan(list(symbols), functions=["relay"])

    def test_base_uses_recorded_blobs_and_running_inode_after_path_replacement(self):
        base = self.git("rev-parse", "HEAD")
        (self.repo / self.UNIT).write_text('extern "C" int value() { return 7; }\n')
        (self.repo / self.EXTRA).write_text('extern "C" int extra() { return 19; }\n')
        symbols = {self.UNIT: "value", self.EXTRA: "extra"}
        binary, old_record, old_hello = self.build_host("host", symbols)
        self.assertEqual(old_hello["builtFrom"]["differsFromCommit"], ["source:extra.cpp", "source:unit.cpp"])
        self.start(binary, old_hello)

        (self.repo / self.UNIT).write_text('extern "C" int value() { return 11; }\n')
        (self.repo / self.EXTRA).write_text('extern "C" int extra() { return 23; }\n')
        self.assertNotEqual(self.commit(), base)
        replacement, new_record, new_hello = self.build_host("new-host", symbols)
        replacement.replace(binary)
        self.assertNotEqual(old_hello["buildId"], new_hello["buildId"])
        mi = deliver_units.module_interface
        self.assertEqual(mi.read(binary), new_record)
        self.assertEqual(mi.host_record(client=self)[0], old_record)
        image, _, _, _ = deliver_units.host_evidence(self)
        self.assertEqual(image.build_id, old_hello["buildId"])
        self.assertEqual(image.binary, Path(f"/proc/{self.hello['pid']}/exe"))

        plan = self.plan(list(symbols))
        self.assertEqual(plan.base, base)
        self.assertEqual({u["unit"]: u["baseBlob"] for u in plan.units},
                         {unit: old_record["sourceBlobs"][f"source:{unit}"] for unit in symbols})
        self.assertEqual({m["name"] for m in plan.members}, set(symbols.values()))

    def test_base_proof_compares_the_recorded_source_to_the_running_code(self):
        recorded = self.git("rev-parse", f"HEAD:{self.UNIT}")
        (self.repo / self.UNIT).write_text('extern "C" int value() { return 7; }\n')

        def wrong(record):
            record["sourceBlobs"][f"source:{self.UNIT}"] = recorded

        binary, _, hello = self.build_host("host", {self.UNIT: "value"}, wrong)
        self.start(binary, hello)
        with self.assertRaisesRegex(deliver_units.PatchRefused, r"did not reproduce.*unit\.cpp value"):
            self.plan()

    def test_retired_object_without_a_verified_elf_section_is_refused(self):
        from unittest import mock

        source = self.repo / self.UNIT
        source.write_text('extern "C" { unsigned char retired = 7; int value() { return retired; } }\n')
        binary, _, hello = self.build_host("host", {self.UNIT: "value"})
        self.start(binary, hello)
        source.write_text('extern "C" int value() { return 11; }\n')
        self.assertEqual(self.plan(name="verified").retired[0]["fileBytes"], "07")
        symbols = deliver_units.elf_file.symbols

        def missing(*args, **kwargs):
            return (symbol for symbol in symbols(*args, **kwargs) if symbol.name != "retired")

        with mock.patch.object(deliver_units.elf_file, "symbols", side_effect=missing):
            with self.assertRaisesRegex(deliver_units.PatchRefused, "retired: the running ELF does not verify"):
                self.plan(name="missing")

    def test_historical_build_uses_a_header_excluded_from_admission(self):
        header_name = "include/agent/agent_abi.h"
        header = self.repo / header_name
        header.parent.mkdir(parents=True)
        header.write_text("#define RETURN_VALUE 3\n")
        source = self.repo / self.UNIT
        source.write_text(f'#include "{header_name}"\nextern "C" int value() {{ return RETURN_VALUE; }}\n')
        self.commit()
        binary, record, hello = self.build_host("host", {self.UNIT: "value"})
        self.assertIs(record["headers"][f"source:{header_name}"]["compared"], False)
        header.write_text("#define RETURN_VALUE 7\n")
        self.commit()
        snippet_overlay = deliver_units.module_interface.overlay(record, self.repo, self.build / "snippet-headers")
        self.assertFalse((snippet_overlay / header_name).exists())
        self.start(binary, hello)
        plan = self.plan()
        self.assertEqual([member["name"] for member in plan.members], ["value"])

    def test_missing_promised_blob_refuses_even_when_head_reproduces_the_host(self):
        missing = "a" * 40

        def absent(record):
            record["sourceBlobs"][f"source:{self.UNIT}"] = missing

        binary, _, hello = self.build_host("host", {self.UNIT: "value"}, absent)
        self.start(binary, hello)
        with self.assertRaisesRegex(deliver_units.PatchRefused, f"{missing} is unavailable"):
            self.plan()


class SourceComparison(unittest.TestCase):
    """The source comparison preprocesses a unit with the build's flags and
    compiles it without optimization. An optimized build on a toolchain that
    fortifies by default turns on glibc's checked wrappers (_FORTIFY_SOURCE).
    The wrappers count a call's arguments in a branch that only optimization
    removes, so without optimization every call to open() fails to compile
    (__open_too_many_args). The comparison therefore preprocesses the unit
    without _FORTIFY_SOURCE, so a unit that calls open() compiles for the
    comparison and its delivery can be planned."""

    def test_a_unit_that_calls_open_compiles_for_the_comparison(self) -> None:
        from compile_snippet import CompileEntry
        with tempfile.TemporaryDirectory(prefix="qtra-fortify-") as scratch:
            folder = Path(scratch)
            source = folder / "opens.cpp"
            source.write_text('#include <fcntl.h>\nint opens(const char* p) { return open(p, O_RDONLY | O_CLOEXEC); }\n')
            arguments = ("c++", "-O2", "-D_FORTIFY_SOURCE=2", "-fPIC", "-c", str(source), "-o", "opens.o")
            entry = CompileEntry(folder, source, "opens.o", arguments)
            output = folder / "compared.o"
            deliver_units.compile_for_source_comparison(entry, source, output, None, folder, "opens.cpp")
            self.assertTrue(output.is_file())
            self.assertIn("opens", subprocess.run(["nm", "-C", str(output)], capture_output=True, text=True).stdout)


class HistoricalDeliveryFixture(unittest.TestCase):
    UNIT = "model.cpp"
    BASE = "0x22000000"

    def setUp(self):
        from compile_snippet import configure_tree, derive_shared_object_command, derive_unit_command, load_database

        temporary = tempfile.TemporaryDirectory(prefix="qtra-historical-delivery-")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.repo = self.root / "repo"
        self.repo.mkdir()
        self.build = self.repo / "build/release"
        self.work = self.root / "retained"
        (self.work / "tree").mkdir(parents=True)
        self.module = self.work / "delivery.so"
        self.header = self.repo / "model.h"
        self.header.write_text("struct Held { int value; };\ninline int old_helper() { return 11; }\n")
        (self.repo / self.UNIT).write_text('''#include "model.h"
extern "C" {
Held owned_state = {3};
__attribute__((noipa, visibility("hidden"))) int first_helper() { return old_helper(); }
__attribute__((noipa, visibility("hidden"))) int other_helper() { return 17; }
int replacement() { return first_helper() + owned_state.value; }
}
''')
        (self.repo / "CMakeLists.txt").write_text('''cmake_minimum_required(VERSION 3.20)
project(history LANGUAGES CXX)
add_library(model STATIC model.cpp)
set_property(TARGET model PROPERTY POSITION_INDEPENDENT_CODE ON)
''')
        (self.repo / "CMakePresets.json").write_text(json.dumps({
            "version": 3, "configurePresets": [{"name": "release", "generator": "Ninja",
                "binaryDir": "${sourceDir}/build/release", "cacheVariables": {
                    "CMAKE_BUILD_TYPE": "Release", "CMAKE_EXPORT_COMPILE_COMMANDS": "ON"}}]}))
        shell = self.repo / "src/agent/inline_patch_module.cpp"
        shell.parent.mkdir(parents=True)
        shell.write_text('extern "C" const char fixture_identity[] = QTRA_DELIVERY_IDENTITY;\n')
        module_map = self.repo / "include/agent/agent_module.map"
        module_map.parent.mkdir(parents=True)
        module_map.write_text("QTRA { global: *; };\n")
        for args in (("init", "-q"), ("add", "."), ("-c", "user.name=Fixture", "-c",
                      "user.email=fixture@example.invalid", "commit", "-qm", "Historical fixture")):
            deliver_units.git(self.repo, *args)
        revision = deliver_units.git(self.repo, "rev-parse", "HEAD").strip()
        blobs = {"source:" + p: deliver_units.git(self.repo, "rev-parse", f"HEAD:{p}").strip()
                 for p in (self.UNIT, "src/agent/inline_patch_module.cpp")}
        self.identity = {"tree": revision, "units": [{"unit": self.UNIT, "treeBlob": blobs["source:" + self.UNIT]}],
                         "members": {"replacement": "entry"}}
        configure_tree(self.build, self.repo, (["-DQt6_DIR=/fixture"], {
            "variable": "Qt6_DIR", "from": "test", "value": "/fixture"}))
        self.entry, = load_database(self.build / "compile_commands.json")
        self.whole = self.work / "tree/model.s"
        self.selected = self.work / "tree/model.members.s"
        self.obj = self.selected.with_suffix(".o")
        deliver_units.run_command(derive_unit_command(self.entry, "assemble", self.whole,
                                                        extra=deliver_units.REBUILD_OPTIONS), self.entry.directory)
        self.selected.write_bytes(self.whole.read_bytes())
        self.assemble_selected()
        self.table = self.work / "delivery_table.h"
        self.table.write_text(
            f'#define QTRA_INLINE_MODULE_BASE {self.BASE}ULL\n'
            '#define QTRA_INLINE_MEMBERS(X) \\\n'
            '    X("replacement", 0x44000000ULL, true, replacement) \\\n\n'
            '#define QTRA_DELIVERY_OWN(X) \\\n'
            '    X("owned_state", owned_state, 4) \\\n\n'
            f'#define QTRA_DELIVERY_IDENTITY {json.dumps(json.dumps(self.identity))}\n')
        flags = ["-include", str(self.table), "-fvisibility=hidden", f"-Wl,-Ttext-segment={self.BASE}",
                 "-Wl,-z,max-page-size=4096", f"-Wl,{self.obj}"]
        deliver_units.run_command(derive_shared_object_command(self.entry, shell, self.module,
                                    disable_access_control=False, extra=flags, module_map=module_map), self.entry.directory)
        deliver_units.module_interface.embed(self.module, {
            "buildDir": str(self.build), "sourceDir": str(self.repo), "revision": {"commit": revision},
            "sourceBlobs": blobs, "sources": list(blobs), "headers": {"source:model.h": {
                "digest": deliver_units.module_interface.declarations_digest(self.header.read_text())}},
            "toolchain": {"layoutFlags": deliver_units.module_interface.layout_flags(
                self.entry.arguments, self.entry.directory, self.entry.file)}})

    def assemble_selected(self):
        deliver_units.run_command([self.entry.arguments[0], "-c", str(self.selected), "-o", str(self.obj)], self.work)

    def verify(self, module=None):
        with tempfile.TemporaryDirectory(dir=self.root) as replay:
            return deliver_units.delivery_history.verify(module or self.module, self.identity, {}, (), self.repo,
                                                         self.build, Path(replay), {self.UNIT: self.entry.output})


class HistoricalDeliveryReplay(HistoricalDeliveryFixture):
    def test_historical_link_does_not_make_the_old_helper_or_layout_current(self):
        from compile_snippet import derive_unit_command
        from inline_set import HostImage

        # Keep the translation unit blob fixed and change the helper and the
        # owned state's type through a header.
        self.header.write_text("struct Held { long value; };\ninline int old_helper() { return 23; }\n")
        proof = self.verify()
        self.assertTrue(proof.verified, (proof.missing, proof.differences, proof.sections))
        self.assertEqual(proof.ownedObjects["owned_state"]["size"], 4)
        self.assertEqual(proof.proposedHeaders["source:model.h"], "declaration digest differs")
        self.assertFalse(proof.identical)
        out = self.root / "proposed.s"
        deliver_units.run_command(derive_unit_command(self.entry, "assemble", out,
                                  extra=deliver_units.REBUILD_OPTIONS), self.entry.directory)
        old = deliver_units.EarlierDelivery("old", str(self.module), {self.UNIT: None}, {},
                                            deliver_units.file_definitions(str(self.module)), history=proof)
        deliver_units.compare_proposed_delivery(old, HostImage(self.module), {self.UNIT: out}, self.root)
        changed = proof.proposed[self.UNIT]["changedLinkedDefinitions"]
        self.assertIn("first_helper", changed)
        self.assertIn("owned_state", changed)
        self.assertEqual(deliver_units.current_deliveries([old], {self.UNIT: "proposed"}), set())

    def test_historical_replay_reads_the_open_inode_after_its_file_is_replaced(self):
        import ctypes
        import hashlib
        import mmap

        expected = hashlib.sha256(self.module.read_bytes()).hexdigest()
        with self.module.open('rb') as src, mmap.mmap(src.fileno(), 0, access=mmap.ACCESS_COPY) as mapped:
            anchor = ctypes.addressof(ctypes.c_char.from_buffer(mapped))
            with deliver_units.elf_file.pinned_mapping(os.getpid(), self.module, addresses=[anchor]) as held:
                replacement = self.module.with_name('other-file')
                replacement.write_bytes(b'not the mapped ELF')
                replacement.replace(self.module)
                with tempfile.TemporaryDirectory(dir=self.root) as replay:
                    proof = deliver_units.delivery_history.verify(self.module, self.identity, {}, (), self.repo,
                        self.build, Path(replay), {self.UNIT: self.entry.output}, mapped=True, image_file=held.file)
                self.assertTrue(proof.verified, (proof.missing, proof.differences))
                self.assertEqual(proof.sha256, expected)
                old = deliver_units.EarlierDelivery('old', str(self.module), {self.UNIT: None}, {},
                    deliver_units.file_definitions(str(held.file)), history=proof, pin=held)
                deliver_units.historical_dependencies([old])
                self.assertTrue(proof.verified, proof.missing)

    def test_modified_selected_body_reassembles_but_does_not_relink(self):
        text = self.selected.read_text()
        self.assertIn("$11", text)
        self.selected.write_text(text.replace("$11", "$12"))
        self.assemble_selected()
        proof = self.verify()
        self.assertTrue(proof.units[self.UNIT]["objectMatches"])
        self.assertFalse(proof.verified)
        self.assertIn(".text", deliver_units.delivery_history._allocated_differences(proof.sections))

    def test_substituted_relocation_target_differs_from_recorded_object(self):
        text = self.selected.read_text()
        self.assertIn("call\tfirst_helper", text)
        self.selected.write_text(text.replace("call\tfirst_helper", "call\tother_helper"))
        proof = self.verify()
        self.assertFalse(proof.verified)
        self.assertTrue(any(s["relocatesAllocated"] and "bytes" in s["differences"]
                            for s in proof.units[self.UNIT]["objectSections"]))

    def test_missing_recorded_dependency_does_not_produce_a_verified_baseline(self):
        proof = self.verify()
        self.assertTrue(proof.verified)
        proof.mapped = True
        old = deliver_units.EarlierDelivery("old", str(self.module), {self.UNIT: None}, {}, {},
                                            identity={"usesDeliveries": ["prior"]}, history=proof)
        deliver_units.historical_dependencies([old])
        self.assertFalse(proof.verified)
        self.assertIn("verified mapped image for earlier dependency prior", proof.missing)

    def test_changed_linked_dependency_invalidates_the_dependent_baseline(self):
        prior = self.work / "prior.so"
        data = bytearray(self.module.read_bytes())
        code = next(s for s in deliver_units.elf_file.sections(data) if s.name == ".text")
        data[code.offset] ^= 1
        prior.write_bytes(data)
        dependency = self.verify(prior)
        self.assertFalse(dependency.verified)
        self.assertIn(".text", deliver_units.delivery_history._allocated_differences(dependency.sections))
        proof = self.verify()
        self.assertTrue(proof.verified)
        for report in (proof, dependency):
            report.mapped = True
        dependent = deliver_units.EarlierDelivery("new", str(self.module), {self.UNIT: None}, {}, {},
                                                  identity={"usesDeliveries": ["prior"]}, history=proof)
        earlier = deliver_units.EarlierDelivery("prior", str(prior), {self.UNIT: None}, {}, {}, history=dependency)
        deliver_units.historical_dependencies([dependent, earlier])
        self.assertFalse(proof.verified)
        self.assertIn("verified mapped image for earlier dependency prior", proof.missing)


class HistoricalSupersession(HistoricalDeliveryFixture):
    def baseline(self):
        proof = self.verify()
        self.assertTrue(proof.verified)
        proof.mapped = True
        member = proof.members["replacement"]
        self.target = int(member["host"], 16)
        self.entry = {"entry": member["host"], "selectedOwner": "old", "selectedBinding": "17"}
        old = deliver_units.EarlierDelivery(
            "old", str(self.module), {self.UNIT: None},
            {"replacement": {"role": "entry", "host": self.target,
                             "replacement": int(member["replacement"], 16)}},
            deliver_units.file_definitions(str(self.module)), history=proof, binding_ids=("17",))
        return old

    def test_proposal_replaces_observed_selection_and_keeps_live_state(self):
        from compile_snippet import derive_unit_command
        from inline_set import HostImage

        self.header.write_text("struct Held { int value; };\ninline int old_helper() { return 23; }\n")
        old = self.baseline()
        old.history.ownedObjects["owned_state"]["changed"] = True
        proposed = self.root / "new.s"
        from compile_snippet import load_database
        context, = load_database(self.build / "compile_commands.json")
        deliver_units.run_command(derive_unit_command(context, "assemble", proposed,
                                  extra=deliver_units.REBUILD_OPTIONS), context.directory)
        deliver_units.compare_proposed_delivery(old, HostImage(self.module), {self.UNIT: proposed}, self.root)
        deliver_units.historical_dependencies([old])
        plan = deliver_units.delivery_supersession.propose([old], {("replacement", self.target)}, [self.entry])
        self.assertEqual(plan["conflicts"], [])
        self.assertFalse(plan["admitted"])
        selected, = plan["modules"][0]["selections"]
        self.assertEqual((selected["selectedBinding"], selected["expectedOwner"], selected["proposed"]),
                         ("17", "proposed delivery", "replace selection"))
        owned, = plan["modules"][0]["ownedObjects"]
        self.assertEqual((owned["changed"], owned["expectedOwner"], owned["proposed"]), (True, "old", "retain"))
        self.assertTrue(any(p["subject"] == "owned_state" for p in plan["missingProofs"]))

    def test_nominal_helper_candidate_does_not_replace_its_retained_caller(self):
        old = self.baseline()
        helper = old.definitions["first_helper"][0]
        caller = old.definitions["replacement"][0]
        old.history.proposed[self.UNIT] = {"changedLinkedDefinitions": {"first_helper": "changed"}}
        deliver_units.historical_dependencies([old])
        proposal = deliver_units.delivery_supersession.propose([old], {("first_helper", helper)}, [self.entry])
        conflict, = proposal["conflicts"]
        self.assertEqual(conflict["caller"], "replacement")
        self.assertGreaterEqual(int(conflict["at"], 16), caller)
        self.assertEqual(proposal["modules"][0]["selections"][0]["proposed"], "retain")

    def test_a_dependency_on_a_delivery_of_this_tree_needs_no_historical_baseline(self):
        # The earlier delivery old depends on the delivery current: old's code
        # calls a host entry selected by current, a delivery of the tree being
        # planned. current's code is the tree's code, so current does not have
        # a history to verify, and the dependency is not a conflict.
        old = self.baseline()
        old.history.recordedDependencies = ["current"]
        current = deliver_units.EarlierDelivery("current", str(self.module), {self.UNIT: None}, {},
                                                deliver_units.file_definitions(str(self.module)))
        plan = deliver_units.delivery_supersession.propose([old, current], {("replacement", self.target)},
                                                           [self.entry], current={"current"})
        self.assertFalse(any(row["subject"] == "current" for row in plan["conflicts"]), plan["conflicts"])
        self.assertTrue(next(m for m in plan["modules"] if m["moduleId"] == "current")["builtFromThisTree"])
        plan = deliver_units.delivery_supersession.propose([old, current], {("replacement", self.target)},
                                                           [self.entry])
        self.assertTrue(any(row["subject"] == "current" for row in plan["conflicts"]))

    def test_unverified_dependency_refuses_retirement(self):
        old = self.baseline()
        old.history.recordedDependencies = ["missing"]
        plan = deliver_units.delivery_supersession.propose([old], {("replacement", self.target)}, [self.entry])
        self.assertTrue(any(row["subject"] == "missing" for row in plan["conflicts"]))
        self.assertFalse(plan["admitted"])


if __name__ == "__main__":
    unittest.main()
