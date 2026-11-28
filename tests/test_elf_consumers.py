"""Check ELF references used by the build comparison and the delivery planner."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import deliver_units
import delivery_history
import elf_file
import immutable_readers
import inline_patch
import module_interface
from inline_set import HostImage, compute_set


class ElfReferences(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.folder = Path(scratch.name)

    def assemble(self, name, source):
        path = self.folder / (name + ".s")
        path.write_text(source)
        obj = path.with_suffix(".o")
        subprocess.run(["cc", "-c", str(path), "-o", str(obj)], check=True)
        return obj

    def test_definitions_in_same_named_sections_use_their_symbol_indexes(self):
        asm = '''.section .model,"a",@progbits,unique,1
.type first,@object
first: .long 11
.size first,4
.section .model,"aw",@progbits,unique,2
.type second,@object
second: .long 23
.size second,4
'''
        obj = self.assemble("two", asm)
        defined = deliver_units.defined_in(obj)
        first, second = defined['first'], defined['second']
        self.assertEqual(first.section, second.section)
        self.assertNotEqual(first.section_index, second.section_index)
        self.assertTrue(deliver_units.read_only(obj, first))
        self.assertFalse(deliver_units.read_only(obj, second))
        self.assertEqual(deliver_units.object_content(obj, first)[0], bytes([11, 0, 0, 0]))
        self.assertEqual(deliver_units.object_content(obj, second)[0], bytes([23, 0, 0, 0]))
        self.assemble("two", asm.replace("23", "47"))
        self.assertEqual(deliver_units.object_content(obj, second)[0], bytes([47, 0, 0, 0]))

    def test_replay_notices_a_relocation_applied_to_a_different_same_named_section(self):
        obj = self.assemble('records', '''.section .records,"aw",@progbits,unique,1
.quad imported
.section .records,"aw",@progbits,unique,2
.quad 0
''')
        data = obj.read_bytes()
        sections = elf_file.sections(data)
        first, second = [s.index for s in sections if s.name == '.records']
        relocation, = [s for s in sections if s.name == '.rela.records']
        self.assertEqual(relocation.info, first)
        changed = bytearray(data)
        shoff, = struct.unpack_from('<Q', data, 40)
        shentsize, = struct.unpack_from('<H', data, 58)
        struct.pack_into('<I', changed, shoff + shentsize * relocation.index + 44, second)
        report = elf_file.compare_sections(data, bytes(changed))
        self.assertIn('section info', next(s['differences'] for s in report if s['section'] == relocation.name))

    def test_section_symbol_in_an_instruction_keeps_its_section_index(self):
        asm = '''.section .rodata.constant,"a",@progbits,unique,1
.Lfirst: .long 11
.section .rodata.constant,"a",@progbits,unique,2
.Lsecond: .long 23
.section .text.reader,"ax",@progbits
.globl reader
.type reader,@function
reader: mov .Lfirst(%rip),%eax
ret
.size reader,.-reader
'''
        a = self.assemble("first", asm)
        b = self.assemble("second", asm.replace("mov .Lfirst", "mov .Lsecond"))
        section = '.text.reader'
        image = HostImage.__new__(HostImage)
        image.by_name = {}
        difference = inline_patch.compare_objects(image, deliver_units.listing_of(a, section),
                                                  deliver_units.listing_of(b, section), a, b, section, section)
        self.assertIsNotNone(difference, 'the two section symbols refer to different constants')

    def test_a_retained_linker_relocation_does_not_hide_a_table_reader(self):
        source = self.folder / 'readers.c'
        source.write_text('''static const int table[]={3,7,11,17};
static const int* volatile saved=table+1;
int direct(unsigned i){return table[i & 3];}
int indirect(unsigned i){return saved[i & 1];}
int main(void){return direct(1)+indirect(0);}
''')
        binary = self.folder / 'readers'
        subprocess.run(['cc', '-O2', '-fPIE', '-pie', '-Wl,-z,pack-relative-relocs,--emit-relocs',
                        str(source), '-o', str(binary)], check=True)
        image = HostImage(binary)
        table, = image.lookup('table')
        saved, = image.lookup('saved')
        self.assertEqual(image.pointer_words[saved.address].link_address, table.address + 4)
        self.assertTrue(image.pointer_refers_to(saved.address, 'table', 4))
        self.assertFalse(image.pointer_refers_to(saved.address, 'table', 0))
        self.assertIn((saved.address, table.address + 4, 'dynamic relative relocation'),
                      delivery_history.references(binary))
        listing = subprocess.check_output(['objdump', '-d', '-w', '--no-show-raw-insn', str(binary)], text=True)
        readers, unknown = immutable_readers.evidence(image, table, listing)
        self.assertIn('direct', readers)
        self.assertIn(f"data relocation at {saved.address:#x} takes the object's address", unknown)

    def test_a_symbolic_pointer_retains_its_offset_without_a_definition(self):
        source = self.folder / 'import.c'
        source.write_text('extern char imported[]; const char *pointer = imported + 9;')
        module = self.folder / 'import.so'
        subprocess.run(['cc', '-shared', '-fPIC', str(source), '-o', str(module)], check=True)
        image = HostImage(module)
        word = image.lookup('pointer')[0].address
        self.assertEqual(image.pointer_words[word].pointer_target, ('imported', 9))
        self.assertIsNone(image.pointer_words[word].link_address)
        self.assertTrue(image.pointer_refers_to(word, 'imported', 9))
        self.assertFalse(image.pointer_refers_to(word, 'imported', 0))

    def test_interposable_names_at_the_same_link_address_are_not_interchangeable(self):
        obj = self.assemble('aliases', '''.data
.globl first,second
.type first,@object
.type second,@object
first:
second: .quad 1
.size first,8
.size second,8
.globl saved
saved: .quad first+4
''')
        module = self.folder / 'aliases.so'
        subprocess.run(['ld', '-shared', str(obj), '-o', str(module)], check=True)
        image = HostImage(module)
        word = image.lookup('saved')[0].address
        self.assertEqual(image.lookup('first')[0].address, image.lookup('second')[0].address)
        self.assertTrue(image.pointer_refers_to(word, 'first', 4))
        self.assertFalse(image.pointer_refers_to(word, 'second', 4))

    def test_data_comparison_keeps_a_relocation_with_an_absolute_addend(self):
        asm = '''.data
.type field,@object
field: .quad 0
.size field,8
.reloc field,R_X86_64_64,VALUE
'''
        a, b = [self.assemble(str(n), asm.replace('VALUE', str(n))) for n in (4, 8)]
        def initial(p):
            return deliver_units.object_content(p, deliver_units.defined_in(p)['field'])
        self.assertNotEqual(initial(a), initial(b))

    def test_an_interior_pointer_is_not_a_word_holding_the_function_entry(self):
        obj = self.assemble('labels', '''.text
.globl labelled
.type labelled,@function
labelled: nop
.Lsecond: nop
ret
.size labelled,.-labelled
.data
.balign 8
.type saved_label,@object
saved_label: .quad .Lsecond
''')
        module = self.folder / 'labels.so'
        subprocess.run(['ld', '-shared', '-z', 'pack-relative-relocs', str(obj), '-o', str(module)], check=True)
        image = HostImage(module)
        fn, = image.lookup('labelled')
        word, = image.lookup('saved_label')
        self.assertEqual(image.pointer_words[word.address].link_address, fn.address + 1)
        self.assertEqual(deliver_units.words_holding(image, fn), [])
        graph = {'objects': [{'output': 'labels.o', 'source': 'labels.s'}],
                 'functions': {'labelled': {'definedIn': [0]}}}
        plan = compute_set(image, graph, fn.name)
        self.assertFalse(plan.ok)
        self.assertIn('inside this function, not at its entry', plan.refusals[0].reason)

    def test_same_code_compares_every_occurrence_of_a_mapped_section(self):
        asm = '''.section .model,"a",@progbits,unique,1
.long VALUE
.section .model,"a",@progbits,unique,2
.long 37
'''
        modules = []
        for i in (1, 2):
            obj = self.assemble(str(i), asm.replace('VALUE', str(i)))
            lib = obj.with_suffix('.so')
            subprocess.run(['ld', '-shared', '--unique=.model', str(obj), '-o', str(lib)], check=True)
            modules.append(lib)
        result = module_interface.same_code(*modules)
        self.assertFalse(result['same'])
        self.assertIn('mapped section .model', result['deciding'])


if __name__ == '__main__':
    unittest.main()
