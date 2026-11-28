"""The reproduction check of tools/inline_patch.py: a unit compiled again with
the build's own context compares equal, function by function, with the code in
the linked host, where the two differ only in the changes made by linking.

Each case below is a difference that must not make the check refuse a set that
reproduces:
  - a function's cold part is in .text.unlikely.<name>, not .text.<name>.cold
    (trap_gateway.cpp's storeByte.cold);
  - a load through the GOT of a symbol defined by a library stays a load in
    the host, while a load of a symbol defined by the executable becomes lea
    (trapSite's read of __libc_single_threaded);
  - an instruction that reads a word of the executable's own GOT shows
    _GLOBAL_OFFSET_TABLE_ in the host's disassembly and the relocation's
    symbol in the object's (trapSite's cmp against a _M_dispose address);
  - a destructor's D1 alias does not have a section of its own
    (patch_service.cpp's PatchingThreadBoundary);
  - objdump labels an address with the nearest known symbol, and for a
    lambda's local typeinfo that symbol can be libstdc++'s class_type_info
    vtable (bindSlot's std::function manager);
  - the padding between blocks depends on where the function starts, so a nop
    in the host is a nopl in the object and later branch offsets move
    (PatchService::removeGateway).

The units of the build tree's own host are compiled again, and every function
of those units that is in the host must reproduce; a fault of the comparison
shows as a function that does not.
"""

from __future__ import annotations

import subprocess
import sys
import tempfile
import types
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import elf_file  # noqa: E402
import inline_patch  # noqa: E402
from compile_snippet import derive_unit_command, load_database, preset_tree  # noqa: E402
from inline_set import HostImage  # noqa: E402

BUILD = preset_tree(ROOT)
UNITS = ("src/agent/trap_gateway.cpp", "src/agent/patch_service.cpp", "src/agent/got_site.cpp")


class MappedImage(unittest.TestCase):
    def test_replacing_the_path_does_not_replace_the_open_evidence(self):
        import ctypes
        import mmap
        import os
        import shutil

        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'mapped image'
            shutil.copyfile('/bin/true', path)
            original = path.read_bytes()
            with path.open('rb') as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_COPY) as mapping:
                at = ctypes.addressof(ctypes.c_char.from_buffer(mapping))
                with elf_file.pinned_mapping(os.getpid(), path, addresses=[at]) as image:
                    replacement = path.with_name('replacement')
                    replacement.write_bytes(original + b'new file')
                    replacement.replace(path)
                    self.assertEqual(image.file.read_bytes(), original)
                    subprocess.run(['readelf', '-h', str(image.file)], stdout=subprocess.DEVNULL, check=True)
                    with self.assertRaisesRegex(elf_file.ElfError, 'not the inode mapped'):
                        with elf_file.pinned_mapping(os.getpid(), path, addresses=[at]):
                            self.fail('accepted a replacement file')
                    # Even if the process maps the replacement too, it is not
                    # the file at the address returned by the original module.
                    with path.open('rb') as new, mmap.mmap(new.fileno(), 0, access=mmap.ACCESS_READ):
                        with self.assertRaisesRegex(elf_file.ElfError, 'reported address'):
                            with elf_file.pinned_mapping(os.getpid(), path, addresses=[at]):
                                self.fail('accepted another mapping')
                self.assertFalse(image.file.exists())

    def test_changed_size_during_a_read_refuses_the_result(self):
        import ctypes
        import mmap
        import os
        import shutil

        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'object'
            shutil.copyfile('/bin/true', path)
            with path.open('rb') as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_COPY) as mapping:
                at = ctypes.addressof(ctypes.c_char.from_buffer(mapping))
                with self.assertRaisesRegex(elf_file.ElfError, 'changed in place'):
                    with elf_file.pinned_mapping(os.getpid(), path, addresses=[at]):
                        with path.open('ab') as writer:
                            writer.write(b'changed')


class FakeImage:
    """A fake host with the parts read by compare_code: its symbols by name,
    and its file for the words of its own GOT (inline_patch.got_targets, filled
    in here)."""

    def __init__(self, symbols: dict[str, int], got: dict[int, set[str]] | None = None) -> None:
        self.binary = Path(f"/nonexistent/host-{id(self)}")
        self.symbols = []
        self.by_name = {name: [types.SimpleNamespace(name=name, address=address, kind="FUNC")]
                        for name, address in symbols.items()}
        inline_patch._GOT_TARGETS[str(self.binary)] = got or {}

    def lookup(self, name: str, file: str | None = None) -> list:
        return self.by_name.get(name, [])


SYMBOLS = {"f": 0x401000, "g": 0x401100, "obj": 0x402000, "lambda_typeinfo": 0x404010,
           "vtable_neighbour": 0x404000, "disposer": 0x405000}


def listing(lines: list[str]) -> str:
    return "\n".join(lines) + "\n"


def compare(host: list[str], built: list[str], got: dict[int, set[str]] | None = None) -> str | None:
    return inline_patch.compare_code(FakeImage(SYMBOLS, got), listing(host), listing(built), "test")


class Accepted(unittest.TestCase):
    """Each fix accepts one kind of change made by linking."""

    def test_padding_is_left_out_and_a_local_branch_is_compared_by_its_target(self) -> None:
        host = ["   10:\ttest   %rdi,%rdi", "   13:\tje     20 <f+0x10>", "   15:\tnop",
                "   16:\tmov    %rdi,%rax", "   19:\tret", "   20:\txor    %eax,%eax", "   22:\tret"]
        built = ["    0:\ttest   %rdi,%rdi", "    3:\tje     18 <f+0x18>", "    5:\tnopl   0x0(%rax,%rax,1)",
                 "    a:\tmov    %rdi,%rax", "    d:\tret", "    e:\tdata16 cs nopw 0x0(%rax,%rax,1)",
                 "   18:\txor    %eax,%eax", "   1a:\tret"]
        self.assertIsNone(compare(host, built))

    def test_a_cold_part_is_in_the_unlikely_section(self) -> None:
        self.assertEqual(inline_patch.text_section("f.cold"), ".text.unlikely.f")
        self.assertEqual(inline_patch.text_section("f"), ".text.f")

    def test_a_got_load_of_a_symbol_the_host_defines_is_relaxed_to_lea(self) -> None:
        self.assertIsNone(compare(
            ["  100:\tlea    0x1000(%rip),%rax        # 402000 <obj>", "  107:\tret"],
            ["    0:\tmov    0x0(%rip),%rax        # 7 <f+0x7>\t3: R_X86_64_REX_GOTPCRELX\tobj-0x4",
             "    7:\tret"]))

    def test_a_got_load_of_a_librarys_symbol_stays_a_load(self) -> None:
        self.assertIsNone(compare(
            ["  100:\tmov    0x1000(%rip),%rax        # 402ff0 <lib_var@GLIBC_2.32>", "  107:\tret"],
            ["    0:\tmov    0x0(%rip),%rax        # 7 <f+0x7>\t3: R_X86_64_REX_GOTPCRELX\tlib_var-0x4",
             "    7:\tret"]))

    def test_a_read_of_the_hosts_own_got_word_is_its_relocations_symbol(self) -> None:
        self.assertIsNone(compare(
            ["  100:\tcmp    0x1000(%rip),%rdx        # 403008 <_GLOBAL_OFFSET_TABLE_+0x8>", "  107:\tret"],
            ["    0:\tcmp    0x0(%rip),%rdx        # 7 <f+0x7>\t3: R_X86_64_REX_GOTPCRELX\tdisposer-0x4",
             "    7:\tret"],
            got={0x403008: {"disposer"}}))

    def test_a_host_reference_is_compared_by_its_address_not_the_name_objdump_picks(self) -> None:
        self.assertIsNone(compare(
            ["  100:\tlea    0x1000(%rip),%rax        # 404010 <vtable_neighbour+0x10>", "  107:\tret"],
            ["    0:\tlea    0x0(%rip),%rax        # 7 <f+0x7>\t3: R_X86_64_PC32\tlambda_typeinfo-0x4",
             "    7:\tret"]))


class StillDiffering(unittest.TestCase):
    """The boundary of each fix: a real difference is still reported."""

    def test_a_changed_immediate_or_displacement(self) -> None:
        # This case checks the limits of the padding fix and of the masking of
        # %rip displacements: other operands are compared as they are.
        self.assertIsNotNone(compare(["  100:\tadd    $0x5,%rax", "  104:\tret"],
                                     ["    0:\tadd    $0x6,%rax", "    4:\tret"]))
        self.assertIsNotNone(compare(["  100:\tmov    0x8(%rdi),%rax", "  104:\tret"],
                                     ["    0:\tmov    0x10(%rdi),%rax", "    4:\tret"]))

    def test_a_tail_call_at_the_end_reaches_its_function(self) -> None:
        # The last instruction does not have a following one to measure its
        # field against, so a field at the end of the listing ends the
        # instruction.
        self.assertIsNone(compare(["  100:\tjmp    401000 <f>"],
                                  ["    0:\tjmp    5 <g+0x5>\t1: R_X86_64_PLT32\tf-0x4"]))

    def test_a_call_to_another_function(self) -> None:
        # Checks the address comparison: the host's call reaches f, and the
        # object's relocation resolves to g.
        self.assertIsNotNone(compare(
            ["  100:\tcall   401000 <f>", "  105:\tret"],
            ["    0:\tcall   5 <f+0x5>\t1: R_X86_64_PLT32\tg-0x4", "    5:\tret"]))

    def test_a_local_branch_to_another_instruction(self) -> None:
        # Checks the comparison of branches by their target instruction: the
        # padding around the branch is the same, and the target instruction
        # differs.
        host = ["   10:\ttest   %rdi,%rdi", "   13:\tje     20 <f+0x10>", "   15:\tnop",
                "   16:\tmov    %rdi,%rax", "   19:\tret", "   20:\txor    %eax,%eax", "   22:\tret"]
        built = ["    0:\ttest   %rdi,%rdi", "    3:\tje     9 <f+0x9>", "    5:\tnop",
                 "    6:\tmov    %rdi,%rax", "    9:\tret", "   10:\txor    %eax,%eax", "   12:\tret"]
        self.assertIsNotNone(compare(host, built))

    def test_an_added_instruction_and_one_that_only_resembles_padding(self) -> None:
        # Checks the limit of the padding fix: only nop forms are left out, and
        # a prefix before a real instruction (the start of a thread-local
        # access) is kept.
        self.assertIsNotNone(compare(["  100:\tmov    %rdi,%rax", "  103:\tadd    $0x1,%rax", "  107:\tret"],
                                     ["    0:\tmov    %rdi,%rax", "    3:\tret"]))
        self.assertIsNotNone(compare(
            ["  100:\tdata16 lea 0x1000(%rip),%rdi        # 402000 <obj>", "  108:\tret"],
            ["    0:\tret"]))

    def test_another_address_where_objdump_prints_the_same_nearby_symbol(self) -> None:
        # Checks the address comparison: the host points at obj+0x10 and the
        # object's relocation at obj+0x8, although the symbol names alone would
        # agree.
        self.assertIsNotNone(compare(
            ["  100:\tlea    0x1000(%rip),%rax        # 402010 <obj+0x10>", "  107:\tret"],
            ["    0:\tlea    0x0(%rip),%rax        # 7 <f+0x7>\t3: R_X86_64_PC32\tobj+0x4", "    7:\tret"]))

    def test_a_got_load_of_a_symbol_the_host_defines_against_one_a_library_defines(self) -> None:
        # Checks the limit of the library-symbol fix: the host's relaxed lea of
        # obj differs from the object's load of a library's lib_var.
        self.assertIsNotNone(compare(
            ["  100:\tlea    0x1000(%rip),%rax        # 402000 <obj>", "  107:\tret"],
            ["    0:\tmov    0x0(%rip),%rax        # 7 <f+0x7>\t3: R_X86_64_REX_GOTPCRELX\tlib_var-0x4",
             "    7:\tret"]))

    def test_a_read_of_a_got_word_that_holds_another_symbol(self) -> None:
        # Checks the limit of the fix for the executable's own GOT words: the
        # word holds g, and the object asked for f.
        self.assertIsNotNone(compare(
            ["  100:\tcmp    0x1000(%rip),%rdx        # 403008 <_GLOBAL_OFFSET_TABLE_+0x8>", "  107:\tret"],
            ["    0:\tcmp    0x0(%rip),%rdx        # 7 <f+0x7>\t3: R_X86_64_REX_GOTPCRELX\tf-0x4", "    7:\tret"],
            got={0x403008: {"g"}}))


CONSTANTS = r"""
void a(); void b(); void c(); void d(); void e(); void f();
const char* greeting(int x) { return x ? "hello there" : "goodbye"; }
double scaled(double y) { return y * 3.25; }
void dispatch(int x)
{
    switch (x) {
    case 0: a(); break;
    case 1: b(); break;
    case 2: c(); break;
    case 3: d(); break;
    case 4: e(); break;
    case 5: f(); break;
    default: break;
    }
}
"""

FUNCTIONS = {"greeting": "_Z8greetingi", "scaled": "_Z6scaledd", "dispatch": "_Z8dispatchi"}


class Constants(unittest.TestCase):
    """These tests compile strings, numbers and jump tables, and compare an
    object against a library linked from another object, and two objects
    against each other."""

    def setUp(self) -> None:
        scratch = tempfile.TemporaryDirectory(prefix="qtra-constants-")
        self.addCleanup(scratch.cleanup)
        self.directory = Path(scratch.name)

    def build(self, name: str, text: str) -> Path:
        source = self.directory / f"{name}.cpp"
        source.write_text(text)
        obj = self.directory / f"{name}.o"
        subprocess.run(["c++", "-O2", "-fPIC", "-ffunction-sections", "-fdata-sections", "-c", str(source),
                        "-o", str(obj)], check=True)
        return obj

    def host(self, obj: Path) -> HostImage:
        # The library is linked with a block of data ahead of the constants, so
        # each constant lies at another address than its offset in the object.
        padding = self.directory / "padding.cpp"
        padding.write_text('extern "C" const char ahead[4096] = {1};\n')
        library = self.directory / f"{obj.stem}.so"
        subprocess.run(["c++", "-shared", "-fPIC", str(padding), str(obj), "-o", str(library)], check=True)
        return HostImage(library)

    def differs(self, image: HostImage, function: str, obj: Path) -> str | None:
        symbol = next(s for s in image.lookup(function) if s.kind == "FUNC")
        return inline_patch.reproduction_difference(image, symbol, obj)

    def between(self, base: Path, tree: Path, function: str) -> str | None:
        section = f".text.{function}"
        text = [subprocess.run(["objdump", "-d", "-r", "-w", "--no-show-raw-insn", "-j", section, str(o)],
                               capture_output=True, text=True, check=True).stdout for o in (base, tree)]
        image = HostImage.__new__(HostImage)
        image.by_name = {}
        return inline_patch.compare_objects(image, text[0], text[1], base, tree, section, section)

    def test_a_complete_cold_function_is_not_a_cold_fragment(self) -> None:
        source = r"""
extern "C" {
__attribute__((cold, noipa, used)) static int cold_first(int x) { return x - 1; }
__attribute__((cold, noipa, used)) static int cold_other(int x) { return x - 2; }
int caller(int x) { return REACHED(x) + 1; }
}
"""
        original = self.build("original", source.replace("REACHED", "cold_first"))
        wrong = self.build("wrong", source.replace("REACHED", "cold_other"))
        def section(obj: Path) -> str:
            data = obj.read_bytes()
            caller = next(elf_file.symbols(data, lambda name: name == "caller"))
            return elf_file.sections(data)[caller.section].name

        listing = subprocess.run(["objdump", "-d", "-r", "-w", "--no-show-raw-insn",
                                  "-j", section(original), str(original)], capture_output=True, text=True, check=True).stdout
        self.assertIn(".text.unlikely.cold_first", listing)
        host = self.host(original)
        caller = next(symbol for symbol in host.lookup("caller") if symbol.kind == "FUNC")
        self.assertIsNone(inline_patch.reproduction_difference(host, caller, original, section(original)))
        self.assertIn("cold_other", inline_patch.reproduction_difference(host, caller, wrong, section(wrong)))

    def test_the_same_constants_at_other_addresses_are_accepted(self) -> None:
        obj = self.build("base", CONSTANTS)
        image = self.host(obj)
        for function in FUNCTIONS.values():
            self.assertIsNone(self.differs(image, function, obj), function)
        again = self.build("again", "int unrelated = 3;\n" + CONSTANTS)
        for function in FUNCTIONS.values():
            self.assertIsNone(self.between(obj, again, function), function)

    def test_a_changed_string_is_reported(self) -> None:
        # A merged constant is compared by its bytes, so a function whose only
        # change is a literal differs.
        obj = self.build("base", CONSTANTS)
        changed = self.build("tree", CONSTANTS.replace("hello there", "hello where"))
        self.assertIsNotNone(self.differs(self.host(obj), FUNCTIONS["greeting"], changed))
        self.assertIsNotNone(self.between(obj, changed, FUNCTIONS["greeting"]))

    def test_a_changed_number_is_reported(self) -> None:
        obj = self.build("base", CONSTANTS)
        changed = self.build("tree", CONSTANTS.replace("3.25", "3.5"))
        self.assertIsNotNone(self.differs(self.host(obj), FUNCTIONS["scaled"], changed))
        self.assertIsNotNone(self.between(obj, changed, FUNCTIONS["scaled"]))

    def test_a_jump_table_whose_entries_reach_other_instructions_is_reported(self) -> None:
        obj = self.build("base", CONSTANTS)
        swapped = CONSTANTS.replace("case 0: a(); break;\n    case 1: b(); break;",
                                    "case 0: b(); break;\n    case 1: a(); break;")
        changed = self.build("tree", swapped)
        self.assertIsNotNone(self.differs(self.host(obj), FUNCTIONS["dispatch"], changed))
        self.assertIsNotNone(self.between(obj, changed, FUNCTIONS["dispatch"]))


def jump_table(order: list[int], ahead: int = 0) -> str:
    """Return a function whose instructions are the same whatever the table:
    four cases and a default, reached through a table of entries relative to
    the table, in the given order, with `ahead` words of other data before the
    table."""
    entries = "".join(f"    .long .Lcase{case}-.Ltable\n" for case in order)
    return f"""
    .section .text.jt,"ax",@progbits
    .globl jt
    .type jt, @function
jt:
    cmpl $3, %edi
    ja .Ldefault
    leaq .Ltable(%rip), %rdx
    movslq (%rdx,%rdi,4), %rax
    addq %rdx, %rax
    jmp *%rax
.Lcase0:
    movl $10, %eax
    ret
.Lcase1:
    movl $11, %eax
    ret
.Lcase2:
    movl $12, %eax
    ret
.Lcase3:
    movl $13, %eax
    ret
.Ldefault:
    xorl %eax, %eax
    ret
    .size jt, .-jt
    .section .rodata.jt,"a",@progbits
    .p2align 2
{"    .long 0x5a5a5a5a" + chr(10) if ahead else ""}{("    .long 0" + chr(10)) * max(ahead - 1, 0)}.Ltable:
{entries}    .section .note.GNU-stack,"",@progbits
"""


class JumpTable(unittest.TestCase):
    """The entry-by-entry comparison of a jump table alone: hand-written
    assembly with the same instructions in every build, so only the table
    differs."""

    def setUp(self) -> None:
        scratch = tempfile.TemporaryDirectory(prefix="qtra-jump-table-")
        self.addCleanup(scratch.cleanup)
        self.directory = Path(scratch.name)

    def assemble(self, name: str, text: str) -> Path:
        source = self.directory / f"{name}.s"
        source.write_text(text)
        obj = self.directory / f"{name}.o"
        subprocess.run(["c++", "-c", str(source), "-o", str(obj)], check=True)
        return obj

    def listing(self, obj: Path) -> str:
        return subprocess.run(["objdump", "-d", "-r", "-w", "--no-show-raw-insn", "-j", ".text.jt", str(obj)],
                              capture_output=True, text=True, check=True).stdout

    def between(self, base: Path, tree: Path) -> str | None:
        image = HostImage.__new__(HostImage)
        image.by_name = {}
        return inline_patch.compare_objects(image, self.listing(base), self.listing(tree), base, tree,
                                            ".text.jt", ".text.jt")

    def test_the_instructions_are_the_same_in_every_build(self) -> None:
        image = HostImage.__new__(HostImage)
        image.by_name = {}
        first = self.assemble("first", jump_table([0, 1, 2, 3]))
        swapped = self.assemble("swapped", jump_table([1, 0, 2, 3]))
        self.assertEqual(inline_patch._instructions(image, self.listing(first)),
                         inline_patch._instructions(image, self.listing(swapped)),
                         "only the table differs, so this test is about the table")

    def test_a_table_whose_entries_reach_other_instructions_is_reported(self) -> None:
        first = self.assemble("first", jump_table([0, 1, 2, 3]))
        swapped = self.assemble("swapped", jump_table([1, 0, 2, 3]))
        self.assertIsNotNone(self.between(first, swapped))
        padding = self.directory / "padding.cpp"
        padding.write_text('extern "C" const char ahead[4096] = {1};\n')
        library = self.directory / "first.so"
        subprocess.run(["c++", "-shared", str(padding), str(first), "-o", str(library)], check=True)
        image = HostImage(library)
        symbol = next(s for s in image.lookup("jt") if s.kind == "FUNC")
        self.assertIsNone(inline_patch.reproduction_difference(image, symbol, first))
        self.assertIsNotNone(inline_patch.reproduction_difference(image, symbol, swapped))

    def test_the_same_table_at_another_address_is_accepted(self) -> None:
        first = self.assemble("first", jump_table([0, 1, 2, 3]))
        moved = self.assemble("moved", jump_table([0, 1, 2, 3], ahead=3))
        self.assertIsNone(self.between(first, moved))


@unittest.skipUnless((BUILD / "qt_runtime_cube").exists(), "this build tree does not have a host")
class BuildReproducesItsHost(unittest.TestCase):
    """Every function of the units that is in the build's own host reproduces.
    """

    def test_the_units_reproduce_every_function_the_host_has(self) -> None:
        image = HostImage(BUILD / "qt_runtime_cube")
        entries = load_database(BUILD / "compile_commands.json")
        failures = []
        with tempfile.TemporaryDirectory(prefix="qtra-reproduction-") as scratch:
            for unit in UNITS:
                entry = next(e for e in entries if e.file.resolve() == (ROOT / unit).resolve()
                             and e.output and "qt_runtime_cube.dir" in e.output)
                obj = Path(scratch) / (Path(unit).stem + ".o")
                subprocess.run(derive_unit_command(entry, "compile", obj,
                                                   extra=["-ffunction-sections", "-fdata-sections", "-g0"]),
                               cwd=entry.directory, check=True)
                # A destructor alias shares its target's section. Read the
                # names from ELF because readelf -SW truncates long names.
                sections = elf_file.sections(elf_file.read(obj))
                for line in subprocess.run(["readelf", "-sW", str(obj)], capture_output=True, text=True,
                                           check=True).stdout.splitlines():
                    parts = line.split()
                    if (len(parts) < 8 or parts[3] != "FUNC" or parts[4] == "WEAK"
                            or parts[6] in ("UND", "ABS")):
                        continue
                    hosts = [s for s in image.lookup(parts[7]) if s.kind == "FUNC"
                             and (not s.local or s.file == Path(unit).name)]
                    if not hosts:
                        continue
                    difference = inline_patch.reproduction_difference(image, hosts[0], obj,
                                                                      sections[int(parts[6])].name)
                    if difference is not None:
                        failures.append(f"{unit} {parts[7]}: {difference}")
        self.assertEqual(failures, [])


if __name__ == "__main__":
    unittest.main()
