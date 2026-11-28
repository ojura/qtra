"""ELF and DWARF encodings used by the delivery tools, checked on assembled and linked files."""
from __future__ import annotations

from dataclasses import replace
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
import elf_file as elf
from analyze_coverage import build_id
from read_build_id import BuildIdError, read_build_id


class ElfFormats(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix='qtra-elf-')
        self.addCleanup(tmp.cleanup)
        self.dir = Path(tmp.name)

    def command(self, *argv):
        return subprocess.check_output(argv, cwd=self.dir, text=True)

    def write(self, name, text):
        path = self.dir / name
        path.write_text(text)
        return path

    def assemble(self, text, *options):
        source = self.write('fixture.s', text)
        path = source.with_suffix('.o')
        self.command('as', *options, source, '-o', path)
        return path

    def compile(self, text, *options):
        source = self.write('model.cpp', text)
        path = source.with_suffix('.o')
        self.command('c++', '-g', '-O2', *options, '-c', source, '-o', path)
        return path

    def test_build_ids_in_sections_segments_and_32_bit_files(self):
        for arch, linker in ((['--64'], []), (['--32'], ['-m', 'elf_i386'])):
            obj = self.assemble('.text\n.globl first\nfirst: ret\n', *arch)
            for kind in ('-r', '-shared'):
                with self.subTest(arch=arch, kind=kind):
                    path = self.dir / 'noted'
                    self.command('ld', *linker, kind, '--build-id', obj, '-o', path)
                    expected = re.search(r'Build ID: (\w+)', self.command('readelf', '-n', path))[1]
                    self.assertEqual(read_build_id(path), expected)
                    self.assertEqual(build_id(path), expected)

    def test_big_endian_build_id_uses_the_files_byte_order(self):
        # A 32-bit, big-endian executable with one PT_NOTE segment.
        ident = b'\x7fELF\x01\x02\x01' + bytes(9)
        note = struct.pack('>III', 4, 4, 3) + b'GNU\0\x33\x44\x55\x66'
        header = struct.pack('>16sHHIIIIIHHHHHH', ident, 2, 20, 1, 0, 52, 0, 0, 52, 32, 1, 0, 0, 0)
        phdr = struct.pack('>IIIIIIII', 4, 84, 0, 0, len(note), len(note), 4, 4)
        self.assertEqual(elf.build_id(header + phdr + note), '33445566')

    def test_build_id_checks_the_file_and_note_boundaries(self):
        obj = self.assemble('.text\nf: ret\n'); path = self.dir / 'note.o'
        self.command('ld', '-r', '--build-id', obj, '-o', path)
        original = path.read_bytes()
        note = next(s for s in elf.sections(original) if s.name == '.note.gnu.build-id')
        crossed = bytearray(original)
        struct.pack_into('<I', crossed, note.offset + 4, note.size)  # descriptor runs into the following section
        for data in (b'\x7fELF', original[:40], crossed):
            with self.subTest(length=len(data)):
                path.write_bytes(data)
                self.assertIsNone(build_id(path))
                with self.assertRaises(BuildIdError):
                    read_build_id(path)

    def test_the_loader_and_the_linker_can_relocate_the_same_word(self):
        source = self.write('tables.c', '''
static const int local[3] = {17, 19, 23};
int global[3];
const int * const local_word = local + 2;
int * const global_word = global + 1;
int read_global(void) { return global[0]; }
''')
        path = self.dir / 'tables.so'
        self.command('cc', '-O2', '-fPIC', '-shared', '-Wl,--emit-relocs,-z,pack-relative-relocs', source, '-o', path)
        data = path.read_bytes()
        image = elf.Image(data)
        symbols = {s.name: s for s in image.table_symbols('.symtab')}
        local = symbols['local_word'].value
        both = [r for r in image.relocations() if r.offset == local]
        self.assertGreaterEqual(len(both), 2)
        relocations = image.loader_relocations()
        word, = [r for r in relocations if r.offset == local]
        self.assertEqual(word.pointer_target, (None, symbols['local'].value + 8))
        self.assertEqual(word.link_address, symbols['local'].value + 8)
        word, = [r for r in relocations if r.offset == symbols['global_word'].value]
        self.assertEqual(word.pointer_target, ('global', 4))
        self.assertEqual(word.link_address, symbols['global'].value + 4)
        got, = [r for r in relocations if r.type_name == 'R_X86_64_GLOB_DAT' and r.symbol_name == 'global']
        self.assertEqual(replace(got, addend=4).pointer_target, ('global', 0))
        # The loader resolves the same names without any section headers.
        stripped = bytearray(data)
        struct.pack_into('<Q', stripped, 40, 0)
        struct.pack_into('<HHH', stripped, 58, 0, 0, 0)
        self.assertEqual([(r.offset, r.pointer_target, r.link_address) for r in relocations],
                         [(r.offset, r.pointer_target, r.link_address) for r in elf.loader_relocations(stripped)])

    def test_relr_handles_multiple_bitmaps_and_new_base_addresses(self):
        indices = (*range(170), *range(752, 833))
        source = self.write('packed.c', 'static int obj; void *slots[1024] = {'
                            + ','.join(f'[{i}]=&obj' for i in indices) + '};')
        path = self.dir / 'packed.so'
        self.command('cc', '-fPIC', '-shared', '-Wl,-z,pack-relative-relocs', source, '-o', path)
        image = elf.Image(path.read_bytes())
        syms = {s.name: s for s in image.table_symbols('.symtab')}
        offsets = {r.offset for r in image.loader_relocations() if r.pointer_target == (None, syms['obj'].value)}
        self.assertEqual(offsets, {syms['slots'].value + 8*i for i in indices})
        packed = next(s for s in image.sections if s.type == elf.SHT_RELR)
        invalid = bytearray(image.data)
        struct.pack_into('<Q', invalid, packed.offset, 3)
        for reader in (elf.relocations, elf.loader_relocations):
            with self.assertRaisesRegex(elf.ElfError, 'bitmap'):
                reader(invalid)

    def test_relr_can_relocate_a_word_in_zero_filled_memory(self):
        obj = self.assemble('''.section .slots,"aw",@progbits
.balign 8
.globl slot
.type slot,@object
slot: .quad __ehdr_start
.size slot,8
.hidden __ehdr_start
''')
        script = self.write('noload.ld', 'SECTIONS { .slots (NOLOAD) : { *(.slots) } } INSERT AFTER .bss;')
        path = self.dir / 'noload.so'
        self.command('ld', '-shared', '-z', 'pack-relative-relocs', '-T', script, obj, '-o', path)
        image = elf.Image(path.read_bytes())
        slot = next(s for s in image.sections if s.name == '.slots')
        self.assertEqual(slot.type, elf.SHT_NOBITS)
        both = [next(r for r in relocations if r.offset == slot.address)
                for relocations in (image.loader_relocations(), image.relocations())]
        self.assertTrue(all(r.pointer_target == (None, 0) for r in both))
        part = next(h for h in image.program_headers if h.type == elf.PT_LOAD and h.address <= slot.address
                    and slot.address < h.address + h.memory_size)
        end = part.address + part.file_size
        last = image.data[part.offset + part.file_size - 1:part.offset + part.file_size]
        self.assertEqual(image.virtual_bytes(end - 1, 3), last + bytes(2))
        self.assertIsNone(image.virtual_bytes(slot.address, slot.size + 1))
        self.assertEqual(image.virtual_bytes(slot.address, slot.size + 1, partial=True), bytes(slot.size))

    def test_debug_relocations_match_gnu_ld_even_at_nonzero_or_negative_offsets(self):
        obj = self.compile('struct Node { long n; }; long get(Node n) { return n.n; }', '-gdwarf-4')
        extra = self.assemble('''.data
.space 24
.globl obj
.type obj,@object
obj: .quad 0
.section .tdata,"awT",@progbits
.space 16
.globl tls
.type tls,@tls_object
tls: .quad 0
.section .debug_addr,"",@progbits
.a: .quad 0
.reloc .a,R_X86_64_64,obj-3
.b: .long 0
.reloc .b,R_X86_64_32,.data+5
.c: .long 0
.reloc .c,R_X86_64_32S,obj-28
.d: .quad 0
.reloc .d,R_X86_64_DTPOFF64,tls+4
.e: .long 0
.reloc .e,R_X86_64_DTPOFF32,tls-2
.byte 0xaa,0xbb
.section .note.GNU-stack,"",@progbits
''')
        combined = self.dir / 'combined.o'
        self.command('ld', '-r', obj, extra, '-o', combined)
        script = self.write('types.ld', 'SECTIONS { .data 0 : { *(.data) } .tdata : { *(.tdata) } '
                            '.text 0x1000 : { *(.text*) } .debug_addr 0 : { *(.debug_addr) } }')
        linked = self.dir / 'types.elf'; self.command('ld', '-T', script, combined, '-o', linked)
        data = linked.read_bytes()
        contents = elf.section_contents(data, next(s for s in elf.sections(data) if s.name == '.debug_addr'))
        self.assertEqual(struct.unpack('<QIiQI2s', contents), (21, 5, -4, 20, 14, b'\xaa\xbb'))
        parsed = elf.debug_info(combined.read_bytes()).debug_addr_sec
        parsed.stream.seek(0)
        self.assertEqual(parsed.stream.read(), contents)

    def test_compressed_debug_strings_relocate_in_the_decompressed_section(self):
        fields = [f'field_with_a_distinct_long_name_{i}' for i in range(24)]
        model = 'struct LongNamedModel { ' + '; '.join(f'int {f}' for f in fields) + '; }; thread_local LongNamedModel instance;'
        obj = self.compile(model, '-gz=zlib')
        data = obj.read_bytes()
        self.assertTrue(any(s.name == '.debug_info' and s.flags & elf.SH_FLAGS.SHF_COMPRESSED for s in elf.sections(data)))
        dwarf = elf.debug_info(data)
        unit, = dwarf.iter_CUs()
        die, = [e for e in unit.iter_DIEs() if e.tag == 'DW_TAG_structure_type']
        self.assertEqual(die.attributes['DW_AT_name'].value, b'LongNamedModel')
        self.assertEqual([d.attributes['DW_AT_name'].value.decode() for d in die.iter_children()
                          if d.tag == 'DW_TAG_member'], fields)
        gnu = self.dir / 'gnu.o'; self.command('objcopy', '--compress-debug-sections=zlib-gnu', obj, gnu)
        with self.assertRaisesRegex(elf.ElfError, 'decompress'):
            elf.debug_info(gnu.read_bytes())

    def test_split_type_units_and_missing_debug_data_explain_the_refusal(self):
        source = 'struct SomePublicType { long value; }; SomePublicType persistent;'
        for version in ('4', '5'):
            with self.subTest(version=version):
                obj = self.compile(source, '-gdwarf-' + version, '-fdebug-types-section')
                with self.assertRaisesRegex(elf.ElfError, 'type units'):
                    elf.debug_info(obj.read_bytes())
                obj = self.compile(source, '-gdwarf-' + version, '-gsplit-dwarf')
                packed = self.dir / 'compressed.dwo'
                self.command('objcopy', '--compress-debug-sections=zlib-gnu', obj.with_suffix('.dwo'), packed)
                with self.assertRaisesRegex(elf.ElfError, 'split-DWARF'):
                    elf.debug_info(packed.read_bytes())
        with self.assertRaisesRegex(elf.ElfError, 'complete DWARF'):
            elf.debug_info(self.compile(source, '-g0').read_bytes())

    def test_relocation_indexes_fields_and_entry_sizes_are_checked(self):
        obj = self.compile('struct Record { long value; }; Record persistent;')
        data = obj.read_bytes()
        image = elf.Image(data)
        before = next(s for s in image.sections if s.name == '.rela.debug_info')
        info = next(s for s in image.sections if s.name == '.debug_info')
        headers, = struct.unpack_from('<Q', data, 40)
        entsize, = struct.unpack_from('<H', data, 58)
        for name, at, value in (('symbol index', before.offset + 8, (0xffff_ffff << 32) | 10),
                                ('target offset', before.offset, info.size),
                                ('unsupported encoding', before.offset + 8, 0xffff),
                                ('partial entry', headers + entsize * before.index + 32, before.size - 1)):
            with self.subTest(name=name):
                changed = bytearray(data); struct.pack_into('<Q', changed, at, value)
                with self.assertRaises(elf.ElfError):
                    elf.debug_info(changed)
        changed = bytearray(data)
        struct.pack_into('<I', changed, headers + entsize * before.index + 44, 0)
        with self.assertRaisesRegex(elf.ElfError, 'target section'):
            elf.debug_info(changed)
        changed = bytearray(data)
        slot = next(at for at in range(before.offset, before.offset + before.size, before.entry_size)
                    if struct.unpack_from('<I', data, at + 8)[0] == 10)  # R_X86_64_32
        struct.pack_into('<q', changed, slot + 16, 1 << 35)
        with self.assertRaisesRegex(elf.ElfError, 'unsigned 32-bit'):
            elf.debug_info(changed)
        foreign = bytearray(data)
        struct.pack_into('<H', foreign, 18, 183)  # EM_AARCH64
        with self.assertRaisesRegex(elf.ElfError, 'x86-64'):
            elf.relocations(foreign)

    def test_extended_section_indexes_preserve_symbols_and_dwarf_names(self):
        source = self.write('many.cpp', 'struct LongNamedModel { long firstField; }; LongNamedModel instance;')
        asm = self.dir / 'model.s'; self.command('c++', '-S', '-g', source, '-o', asm)
        combined = self.dir / 'many.s'
        with combined.open('w') as stream:
            stream.writelines(f'.section .padding{i},"",@progbits\n' for i in range(0xff00))
            stream.write(asm.read_text())
            stream.write('\n.section .late,"aw",@progbits\n.globl last_symbol\nlast_symbol: .quad instance\n')
        path = self.dir / 'many.o'; self.command('as', combined, '-o', path)
        data = path.read_bytes()
        self.assertEqual(struct.unpack_from('<HH', data, 60), (0, 0xffff))
        image = elf.Image(data)
        last = next(s for s in image.table_symbols('.symtab') if s.name == 'last_symbol')
        self.assertGreaterEqual(last.section, 0xff00)
        self.assertEqual(image.sections[last.section].name, '.late')
        self.assertEqual(next(r for r in image.relocations() if r.applies_to == last.section).symbol_name, 'instance')
        unit, = elf.debug_info(data).iter_CUs()
        die, = [d for d in unit.iter_DIEs() if d.tag == 'DW_TAG_structure_type']
        self.assertEqual(die.attributes['DW_AT_name'].value, b'LongNamedModel')
        self.assertEqual(next(die.iter_children()).attributes['DW_AT_name'].value, b'firstField')

    def test_section_index_selects_each_same_named_relocation_target(self):
        obj = self.assemble(''' .section data_words,"aw",@progbits,unique,1
.quad first, later
.section data_words,"aw",@progbits,unique,2
.quad second
''')
        image = elf.Image(obj.read_bytes())
        first, second = [s for s in image.sections if s.name == 'data_words']
        self.assertEqual([(r.applies_to, r.offset, r.symbol_name) for r in image.relocations()],
                         [(first.index, 0, 'first'), (first.index, 8, 'later'), (second.index, 0, 'second')])
        self.assertEqual([(r.offset, r.symbol_name) for r in image.relocations_at(first.index, {8, 16})],
                         [(8, 'later')])
        self.assertEqual([r.symbol_name for r in image.relocations_at(second.index, {0})], ['second'])

    def test_extended_program_count_comes_from_section_zero(self):
        obj = self.assemble('.text\nf: ret\n')
        path = self.dir / 'headers.so'; self.command('ld', '-shared', obj, '-o', path)
        data = bytearray(path.read_bytes())
        old_ph, sh = struct.unpack_from('<QQ', data, 32)
        stride, count = struct.unpack_from('<HH', data, 54)
        # The extension stores the actual count in sh_info of section zero.
        # PT_NULL entries place the last header beyond the reserved count.
        new_ph = len(data)
        data.extend(data[old_ph:old_ph + stride * count])
        data.extend(bytes(stride * (65536 - count)))
        struct.pack_into('<Q', data, 32, new_ph)
        struct.pack_into('<H', data, 56, 0xffff)
        struct.pack_into('<I', data, sh + 44, 65536)
        self.assertEqual(len(elf.program_headers(data)), 65536)

    def test_type_unit_header_is_refused_even_in_a_single_debug_info_section(self):
        obj = self.assemble('''.section .debug_info,"",@progbits
.unit: .long .end-.start
.start: .short 5
.byte 2,8
.long 0
.quad 11
.long .type_die-.unit
.byte 1
.type_die: .byte 2
.asciz "T"
.byte 0
.end:
.section .debug_abbrev,"",@progbits
.byte 1,0x41,1,0,0,2,0x13,0,3,8,0,0,0
''')
        with self.assertRaisesRegex(elf.ElfError, 'type units'):
            elf.debug_info(obj.read_bytes())

    def test_relocation_fields_have_their_abi_width(self):
        for bits in (8, 16, 32, 64):
            for prefix in ('', 'PC'):
                self.assertEqual(elf.relocation_width(f'R_X86_64_{prefix}{bits}'), bits // 8)
        self.assertEqual(elf.relocation_width('R_X86_64_DTPOFF32'), 4)
        self.assertEqual(elf.relocation_width('R_X86_64_DTPOFF64'), 8)
        with self.assertRaises(elf.ElfError):
            elf.relocation_width('R_X86_64_COPY')


if __name__ == '__main__':
    unittest.main()
