"""Check ELF references used by the build comparison and the delivery planner."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import deliver_units
import inline_patch
import module_interface
from inline_set import HostImage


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
