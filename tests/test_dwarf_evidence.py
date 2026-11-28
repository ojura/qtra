"""Exercise the DWARF evidence with GCC objects and individual DWARF location descriptions."""
from __future__ import annotations

from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

from elftools.dwarf.enums import ENUM_DW_AT, ENUM_DW_FORM, ENUM_DW_TAG

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import deliver_units as delivery
from cxx_symbols import demangle


class DwarfEvidence(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)

    def compile(self, text, *flags, name="unit"):
        src = self.root / (name + ".cpp")
        obj = src.with_suffix(".o")
        src.write_text(text)
        subprocess.run(["c++", "-std=gnu++20", *delivery.LAYOUT_OPTIONS, *flags, "-c", src, "-o", obj], check=True)
        return obj

    @staticmethod
    def read(obj):
        evidence = delivery.LocalEvidence()
        return delivery.layouts_in(obj, locals=evidence), evidence

    @staticmethod
    def private_type(obj, name="(anonymous namespace)::Hidden"):
        layouts, evidence = DwarfEvidence.read(obj)
        reasons = []
        result = delivery.used_only_by_the_set(name, "unit.cpp", list(evidence.functions), layouts,
                                               lambda _: False, lambda _: [], evidence, reasons=reasons)
        return result, reasons, evidence

    def test_alignments_and_constant_member_offset_expressions(self):
        layouts = []
        for align, offset in ((8, 1), (16, 4)):
            src = (f"struct alignas({align}) Aligned {{ long a, b; }}; Aligned value;\n"
                   f"struct alignas(16) Pad {{ char a; alignas({offset}) char b; }}; Pad pad;")
            layouts.append(delivery.layouts_in(self.compile(src, "-gdwarf-2")))
        base, tree = layouts
        self.assertEqual((base["Aligned"].size, tree["Aligned"].size), (16, 16))
        self.assertEqual((base["Aligned"].alignment, tree["Aligned"].alignment), (8, 16))
        self.assertEqual((base["Pad"].members[1][1], tree["Pad"].members[1][1]), (1, 4))
        self.assertIn("Pad", delivery.layout_difference("Pad", base, tree))

    def test_a_virtual_base_is_located_by_its_vtable_slot(self):
        one = "struct B { int b; }; struct D : virtual B { int a; }; D d;"
        two = "struct B { int b; }; struct C { int c; }; struct D : virtual C, virtual B { int a; }; D d;"
        base, again, tree = (delivery.layouts_in(self.compile(src, name=name))
                             for src, name in ((one, "one"), (one, "again"), (two, "two")))
        self.assertEqual(base["D"].members[0], ("(base)", "virtual base at vtable slot -24", "B"))
        self.assertFalse(base["D"].incomplete, base["D"])
        self.assertIsNone(delivery.layout_difference("D", base, again))
        self.assertIn("D", delivery.layout_difference("D", base, tree))

    def test_signed_wide_enumerators_use_the_underlying_integer_encoding(self):
        src = "enum class E : __int128 { A = -((__int128)1 << 100), B = ((__int128)1 << 100) }; E e;"
        enum = delivery.layouts_in(self.compile(src, "-gdwarf-5"))["E"]
        self.assertEqual([(k, v) for k, v, _ in enum.members], [("A", -(1 << 100)), ("B", 1 << 100)])
        self.assertFalse(enum.incomplete, enum)

    def test_static_member_definitions_inherit_types_from_their_declarations(self):
        src = '''namespace { struct Hidden {long a;}; }
struct Class { static Hidden here; static Hidden missing; };
Hidden Class::here{11}; extern void consume(const void*);
void read(){consume(&Class::here); consume(&Class::missing);}
'''
        obj = self.compile(src, "-O2")
        layouts, evidence = self.read(obj)
        self.assertIn(("here", {"(anonymous namespace)::Hidden"}), evidence.statics)
        self.assertNotIn("missing", {n for n, _ in evidence.statics})
        self.assertEqual(layouts["Class"].members, [])

    def test_constexpr_value_without_storage_and_a_materialized_constexpr(self):
        src = '''namespace { struct Hidden {long a;}; constexpr Hidden quantity{77}, kept{71}; }
extern void consume(const void*); long f(){consume(&kept); return quantity.a;}
'''
        obj = self.compile(src, "-O2")
        entries, _ = delivery.debug_entries(obj)
        self.assertTrue(any(v['attrs'].get('DW_AT_name') == 'quantity' and 'DW_AT_const_value' in v['attrs']
                            for v in entries.values()))
        _, _, evidence = self.private_type(obj)
        self.assertIn(("kept", {"(anonymous namespace)::Hidden"}), evidence.statics)
        self.assertNotIn("quantity", {name for name, _ in evidence.statics})
        self.assertNotIn("quantity", {name for name, _, _ in evidence.uncertain_storage})

    def test_global_register_persists_and_an_automatic_pointer_value_does_not(self):
        cases = {
            "reg": '''namespace { struct Hidden {long n;}; }
register Hidden *resident asm("r12"); extern "C" void remember(void *p){resident=static_cast<Hidden*>(p);}
extern "C" long value(){return resident->n;}''',
            "automatic": '''namespace {struct Hidden {long n;}; static long backing;} extern void accept(const void*);
extern "C" void worker(){auto* p=reinterpret_cast<Hidden*>(&backing); accept(p);}''',
        }
        for opt in ("-O0", "-O2"):
            with self.subTest(opt=opt):
                result, reasons, evidence = self.private_type(self.compile(cases["reg"], opt))
                self.assertIsNone(result)
                self.assertIn(("resident", {"(anonymous namespace)::Hidden"}), evidence.statics)
                self.assertIn("resident", reasons[0])
                result, reasons, evidence = self.private_type(self.compile(cases["automatic"], opt))
                self.assertIsNotNone(result, reasons)
                self.assertNotIn("p", {n for n, _ in evidence.statics})
                self.assertIn(("p", {"(anonymous namespace)::Hidden"}), evidence.functions["worker"])

    def test_local_types_and_members_referred_to_through_function_local_template_arguments(self):
        src = '''template<class T> struct Base {T value;}; template<class T> struct Wrap : Base<T> {};
namespace {struct Hidden {int n;}; Wrap<Hidden> privateWrap;}
extern void consume(const void*);
int work(int n) { struct Local {long a;}; Wrap<Local> local{}; consume(&local); return n; }
int work(long n) { struct Local {int b;}; Wrap<Local> local{}; consume(&local); return int(n); }
void other() { {struct Local {char a;}; Local x{}; consume(&x);} {struct Local {double a;}; Local x{}; consume(&x);} }
'''
        # GCC annotates a reference to Base<work(int)::Local> with a name
        # containing "):". The member type must be its base, not void.
        a = delivery.layouts_in(self.compile(src, "-O0"))
        b = delivery.layouts_in(self.compile("\n\n" + src, "-O2"))
        for ls in (a, b):
            self.assertTrue(ls["Wrap<(anonymous namespace)::Hidden>"].unit_local)
            self.assertEqual(ls["Wrap<_Z4worki::Local>"].members[0][2], "Base<_Z4worki::Local>")
            self.assertIn("Base<_Z4worki::Local>", ls["Wrap<_Z4worki::Local>"].dependencies)
            ids = [next(iter(ls[key].dependencies)) for key in ("Base<_Z4worki::Local>", "Base<_Z4workl::Local>")]
            self.assertNotEqual(*ids)
            self.assertEqual([ls[key].size for key in ids], [8, 4])
            others = [l for l in ls.values() if l.name.startswith("_Z5otherv::")]
            self.assertEqual(sorted(l.size for l in others), [1, 8])
        self.assertEqual({k for k in a if k.startswith("_Z5otherv::")}, {k for k in b if k.startswith("_Z5otherv::")})

    def test_subprogram_signatures_use_die_types_not_the_last_component_of_a_name(self):
        src = """template<class T> __attribute__((noipa)) T pick(T t) {return t;}
int left() {struct Local {int i;}; return pick(Local{3}).i;}
long right() {struct Local {long n;}; return pick(Local{4}).n;}
struct A { long n; };
struct B { A convert(A a); }; A B::convert(A a){return a;}
"""
        obj = self.compile(src, "-O0")
        types = {}
        layouts = delivery.layouts_in(obj, signatures=types)
        picks = [ids for name, ids in types.items() if "pick" in name]
        self.assertEqual(len(picks), 2, picks)
        local = [next(iter(ids)) for ids in picks]
        self.assertEqual(sorted(layouts[key].size for key in local), [4, 8])
        self.assertNotEqual(*local)
        self.assertIn({"A", "B"}, [ids for name, ids in types.items() if "convert" in name])

    def test_local_method_linkage_from_low_pc_disambiguates_same_named_methods(self):
        src = """extern "C" int first(int n) {struct Local {int data; __attribute__((noipa))
int read() const {return data;}}; return Local{n}.read();}
extern "C" long twice(long n) {struct Local {long data; __attribute__((noipa))
long read() const {return data*2;}}; return Local{n}.read();}
"""
        obj = self.compile(src, '-O2')
        evidence = delivery.LocalEvidence()
        signatures = {}
        layouts = delivery.layouts_in(obj, locals=evidence, signatures=signatures)
        for symbol, size in (('_ZZ5firstENK5Local4readEv', 4), ('_ZZ5twiceENK5Local4readEv', 8)):
            owner, = signatures[symbol]
            self.assertEqual(layouts[owner].size, size)
            self.assertIn(('this', {owner}), evidence.functions[symbol])

    def test_symbols_at_one_address_share_the_variables_of_its_code(self):
        # The DIE does not say which of the two names it describes, so their
        # signatures stay unknown. Both names run its code and its variables.
        src = 'extern "C" int f(int x){return x+2;} extern "C" int alias(int) __attribute__((alias("f")));'
        obj = self.compile(src, '-O0')
        signatures = {}
        evidence = delivery.LocalEvidence()
        delivery.layouts_in(obj, locals=evidence, signatures=signatures)
        self.assertFalse(evidence.unowned)
        self.assertEqual(evidence.functions['f'], evidence.functions['alias'])
        self.assertIn('x', {name for name, _ in evidence.functions['f']})
        self.assertIsNone(signatures['f'])
        self.assertIsNone(signatures['alias'])

    def test_constructor_and_destructor_variants_at_one_address_are_owned(self):
        src = """namespace { struct Hidden { long a; }; }
extern void consume(const void*);
struct Owner { Owner(); ~Owner(); long n; };
Owner::Owner() : n(1) { Hidden h{n}; consume(&h); }
Owner::~Owner() { Hidden h{n}; consume(&h); }"""
        evidence = self.read(self.compile(src, '-O2'))[1]
        self.assertFalse(evidence.unowned)
        for variants in (('_ZN5OwnerC1Ev', '_ZN5OwnerC2Ev'), ('_ZN5OwnerD1Ev', '_ZN5OwnerD2Ev')):
            for name in variants:
                self.assertIn(('h', {'(anonymous namespace)::Hidden'}), evidence.functions[name])

    def test_specializations_over_two_lambdas_of_one_function_are_distinct_layouts(self):
        src = """template<class F> struct Holder { F f; int n; };
extern void consume(const void*);
void make() { long y = 2; auto a = [x = 1] { return x; }; auto b = [y] { return y; };
  Holder<decltype(a)> ha{a, 1}; Holder<decltype(b)> hb{b, 2}; consume(&ha); consume(&hb); }"""
        layouts = delivery.layouts_in(self.compile(src, '-O0'))
        holders = {name: layout for name, layout in layouts.items() if name.startswith('Holder<')}
        self.assertEqual(sorted(l.size for l in holders.values()), [8, 16], sorted(holders))
        self.assertFalse(any(l.incomplete for l in holders.values()), holders)

    def test_a_specialization_of_a_template_with_an_unnamed_parameter(self):
        # GCC does not describe the unnamed bool parameter, so the name keeps
        # it and the described parameter's identity tells the lambdas apart.
        src = """template<class T, bool = (sizeof(T) > 4)> struct Store { T value; };
template<class T> struct Store<T, true> : Store<T, false> { int extra; };
extern void consume(const void*);
void make() { auto a = [x = 1L] { return x; }; auto b = [y = 2L, z = 3L] { return y + z; };
  Store<decltype(a), true> sa{{a}, 1}; Store<decltype(b), true> sb{{b}, 2}; Store<long, true> sl{{4}, 3};
  consume(&sa); consume(&sb); consume(&sl); }"""
        layouts = delivery.layouts_in(self.compile(src, '-O0'))
        stores = {name: layout for name, layout in layouts.items() if name.startswith('Store<')}
        self.assertEqual(len(stores), 6, sorted(stores))
        self.assertFalse(any(l.incomplete for l in stores.values()), stores)
        self.assertIn('Store<long int, true> [with T = long int]', stores)

    def test_a_local_class_of_a_member_of_two_specializations_names_its_class(self):
        # A specialization over a type with internal linkage has internal
        # linkage, and GCC writes DW_AT_linkage_name only for functions with
        # external linkage.
        # Without an out-of-line copy the function's DIE gives only its name.
        src = """namespace { struct A { int a; }; struct B { long b; }; }
template<class T> struct Data {
  static auto allocate(unsigned n) { struct R { T* p; unsigned n; }; return R{nullptr, n}; }
};
extern void consume(const void*);
void make() { auto a = Data<A>::allocate(1); auto b = Data<B>::allocate(2); consume(&a); consume(&b); }"""
        layouts = delivery.layouts_in(self.compile(src, '-O2'))
        local = {name: layout for name, layout in layouts.items() if name.endswith('::R')}
        self.assertEqual(sorted(local), ['Data<(anonymous namespace)::A>::allocate(unsigned int)::R',
                                         'Data<(anonymous namespace)::B>::allocate(unsigned int)::R'])
        self.assertFalse(any(l.incomplete for l in local.values()), local)

    def test_a_variable_that_the_object_does_not_store_is_absent(self):
        # The optimizer keeps h in registers or drops it. A function's
        # variable with static storage has a local entity's symbol
        # (_ZZ<function>E<name>), and the object has none named h, so h does
        # not keep an object between calls. A variable at namespace scope does
        # not hold a function's variable. Another function's static variable
        # named h leaves h unknown while get() has neither a linkage name nor
        # a symbol of its own to tell the two functions apart.
        src = """namespace { struct Hidden { long a; }; }
static inline long get(long x) { Hidden h{x}; return h.a * 3; }
extern "C" long f(long x) { return get(x) + 1; }
NAMESAKE"""
        for case, namesake, statics in (('alone', '', []), ('namespace', 'namespace other { long h; }', [('h', set())])):
            with self.subTest(case=case):
                answer, reasons, evidence = self.private_type(self.compile(src.replace('NAMESAKE', namesake), '-O2', name=case))
                self.assertIsNotNone(answer, reasons)
                self.assertEqual((evidence.statics, evidence.uncertain_storage), (statics, []))
        local = src.replace('NAMESAKE', 'long keep() { static long h; return ++h; }')
        answer, reasons, evidence = self.private_type(self.compile(local, '-O2', name='local'))
        self.assertIsNone(answer)
        self.assertIn(('h', {'(anonymous namespace)::Hidden'}), [entry[:2] for entry in evidence.uncertain_storage])
        # A public get() has a linkage name, so keep()::h is not its variable.
        named = local.replace('static inline long get', 'long get')
        answer, reasons, evidence = self.private_type(self.compile(named, '-O2', name='named'))
        self.assertEqual(evidence.uncertain_storage, [])

    def test_a_constant_member_beside_a_stored_namesake_in_another_class(self):
        # Both members are described by their values, without DW_AT_linkage_name
        # or a location; only B::smallest is stored.
        src = """namespace { struct Hidden { long a; };
struct A { static constexpr double smallest = .4; double v; };
struct B { static constexpr double smallest = 14; double w; }; }
extern const double* stored;
const double* stored = &B::smallest;
extern "C" double folded(long x) { Hidden h{x}; A a{1}; B b{2}; return A::smallest * h.a + a.v + b.w; }"""
        layouts, evidence = self.read(self.compile(src, '-O2', name='members'))
        self.assertEqual(evidence.uncertain_storage, [])
        self.assertEqual(sorted(name for name, _ in evidence.statics), ['smallest', 'stored'])

    def test_a_pointer_to_member_depends_on_its_class(self):
        src = """namespace { struct Hidden { long a, b; }; struct Other { long c; }; }
long Hidden::* field = &Hidden::b;
long Other::* other = &Other::c;
extern "C" long f(long x) { Hidden h{x, x}; Other o{x}; return h.*field + o.*other; }"""
        layouts, evidence = self.read(self.compile(src, '-O0', name='members'))
        self.assertIn(('field', {'(anonymous namespace)::Hidden'}), evidence.statics)
        answer, reasons, _ = self.private_type(self.compile(src, '-O0', name='members'))
        self.assertIsNone(answer)
        self.assertIn('field', reasons[0])
        answer, reasons, _ = self.private_type(self.compile(src, '-O0', name='members'), name='(anonymous namespace)::Other')
        self.assertIsNone(answer)
        self.assertIn('other', reasons[0])

    def test_symbols_that_can_hold_a_function_static_variable(self):
        value = '.byte 0x37,0x9f'
        # A static variable stored in another object is still one that this
        # object's code can reach.
        _, reasons, evidence = self.private_type(self.variable(
            expr=value, function=True, refers_to='_ZZN12_GLOBAL__N_16readerEvE6record'))
        self.assertEqual(evidence.statics, [('record', {'(anonymous namespace)::Hidden'})])
        # GCC spells a C function's static variable "name.N", without its function.
        why, reasons, evidence = self.private_type(self.variable(expr=value, function=True, storage_alias='record.0'))
        self.assertIsNone(why)
        self.assertEqual([entry[:2] for entry in evidence.uncertain_storage], [('record', {'(anonymous namespace)::Hidden'})])

    def test_a_persistent_or_reachable_private_enum_blocks_incompatible_values(self):
        src = """namespace {enum class Hidden { A, B };} extern void use(const void*);
extern "C" void f(){STORE Hidden choice=Hidden::B; use(&choice);}"""
        for storage in ("static", ""):
            with self.subTest(storage=storage):
                obj = self.compile(src.replace('STORE', storage), '-O0')
                layouts, evidence = self.read(obj)
                name = '(anonymous namespace)::Hidden'
                self.assertIn(('choice', {name}), evidence.functions['f'])
                why = []
                proof = delivery.used_only_by_the_set(name, 'unit.cpp', ['f'], layouts, lambda _: not storage,
                                                      lambda _: [], evidence, reasons=why)
                self.assertIsNone(proof)
                self.assertIn('choice', why[0])
                self.assertIn('static or thread storage' if storage else 'reachable host function', why[0])

    def test_the_demangler_preserves_c_names_and_distinguishes_abi_entries(self):
        self.assertEqual(demangle('f'), 'f')
        self.assertEqual([demangle('_ZN1AC1Ev'), demangle('_ZN1AC2Ev')], ['A::A()', 'A::A()'])
        self.assertEqual([demangle('_ZN1AD0Ev'), demangle('_ZN1AD2Ev')], ['A::~A()', 'A::~A()'])
        self.assertEqual(demangle('_Z4worki.isra.0'), 'work(int) [clone .isra.0]')

    def test_unavailable_demangling_does_not_prove_a_constexpr_lacks_storage(self):
        src = """namespace {struct Hidden {long n;}; constexpr Hidden kept{77};}
extern void see(const void*); void f(){see(&kept);}"""
        obj = self.compile(src, '-O2')
        with patch('delivery_dwarf.demangle', side_effect=OSError('the C++ ABI library is unavailable')):
            answer, reasons, evidence = self.private_type(obj)
        self.assertIsNone(answer)
        self.assertTrue(any(n == 'kept' for n, _, _ in evidence.uncertain_storage))
        self.assertIn('storage could not be identified', reasons[0])

    def test_complete_compressed_dwarf_or_an_actionable_format_refusal(self):
        src = 'struct Held {int a, b; long c;}; int read(const Held& x){return x.b;}'
        plain = self.compile(src, name="plain")
        other = self.compile(src, '-gz=zlib', name="compressed")
        self.assertEqual(delivery.layouts_in(other)['Held'], delivery.layouts_in(plain)['Held'])
        gnu = self.root/'gnu.o'
        subprocess.run(['objcopy', '--compress-debug-sections=zlib-gnu', plain, gnu], check=True)
        with self.assertRaises(delivery.PatchRefused) as refused:
            delivery.layouts_in(gnu)
        self.assertIn('decompress', refused.exception.reasons[0]['reason'])
        for version in (4, 5):
            with self.subTest(version=version):
                obj = self.compile(src, '-fdebug-types-section', f'-gdwarf-{version}')
                with self.assertRaises(delivery.PatchRefused) as refused:
                    delivery.layouts_in(obj)
                self.assertIn('type unit', refused.exception.reasons[0]['reason'])

    def variable(self, *, expr="", lists=None, tls=False, function=False, version=5, broken_ref=False, storage_alias=None,
                 refers_to=None):
        """Describe an eight-byte variable in a complete CU, optionally over a PC range in a location list.
        refers_to adds a reference to a symbol that the object does not define."""
        def uleb(value):
            return f".uleb128 {value}\n"

        def abbrev(code, tag, children, *attrs):
            return (uleb(code) + uleb(ENUM_DW_TAG['DW_TAG_' + tag]) + f".byte {int(children)}\n" +
                    ''.join(uleb(ENUM_DW_AT['DW_AT_' + attr]) + uleb(ENUM_DW_FORM['DW_FORM_' + form])
                            for attr, form in attrs) + '.byte 0,0\n')

        base = 'addr_base' if version == 5 else 'GNU_addr_base'
        attrs = [(base, 'sec_offset')]
        if lists == 'loclistx':
            attrs.append(('loclists_base', 'sec_offset'))
        sections = ('.section .data.test_object,"aw",@progbits\n' if not tls else '.section .tdata,"awT",@progbits\n')
        sections += '.balign 8\n.type backing,@' + ('tls_object' if tls else 'object') + '\nbacking: .quad 0\n.size backing,8\n'
        if storage_alias:
            sections += f'.local {storage_alias}\n.set {storage_alias},backing\n'
        if refers_to:
            sections += f'.quad {refers_to}\n'
        sections += '.text\n.Lcode: nop\n.Lpast:\n'
        sections += '.section .debug_abbrev,"",@progbits\n'
        sections += abbrev(1, 'compile_unit', True, *attrs) + abbrev(2, 'namespace', True)
        sections += abbrev(3, 'structure_type', False, ('name','string'), ('byte_size','data1'))
        sections += abbrev(4, 'variable', False, ('name','string'), ('type','ref4'), ('location',lists or 'exprloc'))
        sections += abbrev(5, 'subprogram', True, ('name','string'), ('low_pc','addr'), ('high_pc','data4')) + '.byte 0\n'
        header = '.short 5\n.byte 1,8\n.long 0' if version == 5 else '.short 4\n.long 0\n.byte 8'
        sections += f'.section .debug_info,"",@progbits\n.Lcu: .long .Lend-.Lbegin\n.Lbegin: {header}\n'
        sections += '.byte 1\n.long .Laddr\n' + ('.long .Larray\n' if lists == 'loclistx' else '')
        sections += '.byte 2\n.Ltype: .byte 3\n.asciz "Hidden"\n.byte 8\n'
        if function:
            sections += '.byte 5\n.asciz "reader"\n.quad .Lcode\n.long 1\n'
        sections += '.byte 4\n.asciz "record"\n' + ('.long 0x100000\n' if broken_ref else '.long .Ltype-.Lcu\n')
        if lists:
            sections += '.long .Llist\n' if lists == 'sec_offset' else '.uleb128 0\n'
        else:
            sections += f'.uleb128 .Lendexpr-.Lexpr\n.Lexpr:\n{expr}\n.Lendexpr:\n'
        sections += ('.byte 0\n' if function else '') + '.byte 0,0\n.Lend:\n'
        sections += '.section .debug_addr,"",@progbits\n'
        if version == 5:
            sections += '.long .Lendaddr-.Laddrheader\n.Laddrheader: .short 5\n.byte 8,0\n'
        sections += '.Laddr: .quad backing' + ('@dtpoff' if tls else '') + '\n.Lendaddr:\n'
        if lists:
            if version == 5:
                sections += ('.section .debug_loclists,"",@progbits\n.long .Lendloc-.Llochead\n.Llochead: .short 5\n'
                             '.byte 8,0\n.long 1\n.Larray: .long .Llist-.Larray\n.Llist: .byte 7\n.quad .Lcode,.Lpast\n'
                             '.uleb128 .Lendexpr-.Lexpr\n.Lexpr:\n' + expr + '\n.Lendexpr:\n.byte 0\n.Lendloc:\n')
            else:
                sections += ('.section .debug_loc,"",@progbits\n.Llist: .quad .Lcode,.Lpast\n.short .Lendexpr-.Lexpr\n'
                             '.Lexpr:\n' + expr + '\n.Lendexpr:\n.quad 0,0\n')
        src = self.root / 'variable.s'
        obj = src.with_suffix('.o')
        src.write_text(sections)
        subprocess.run(['as', src, '-o', obj], check=True)
        return obj

    def test_lists_and_address_pieces_in_function_scope(self):
        addr = '.byte 3\n.quad backing'
        # Each piece of this variable is at a fixed address in the image.
        pieces = f'{addr}\n.byte 0x93,4\n{addr}+4\n.byte 0x93,4'
        _, reasons, evidence = self.private_type(self.variable(expr=pieces, function=True, version=4))
        self.assertIn(('record', {'(anonymous namespace)::Hidden'}), evidence.statics)
        self.assertIn('static or thread storage', reasons[0])
        # GCC writes location lists only from its variable tracking, which
        # tracks automatic variables and parameters: here the variable's value
        # is in that memory over the list's range.
        for version, lists in ((4,'sec_offset'), (5,'sec_offset'), (5,'loclistx')):
            with self.subTest(version=version, lists=lists):
                why, reasons, evidence = self.private_type(self.variable(expr=pieces, function=True, lists=lists, version=version))
                self.assertIsNotNone(why, reasons)
                self.assertEqual((evidence.statics, evidence.uncertain_storage), ([], []))

    def test_gnu_address_index_and_dwarf5_indexed_tls(self):
        for version, expr, tls in ((4, '.byte 0xfb,0', False), (4, '.byte 0xfc,0,0xe0', True),
                                   (5, '.byte 0xa1,0', False), (5, '.byte 0xa2,0,0x9b', True)):
            with self.subTest(version=version, expr=expr):
                _, reasons, evidence = self.private_type(self.variable(expr=expr, tls=tls, version=version, function=True))
                self.assertEqual(evidence.statics, [('record', {'(anonymous namespace)::Hidden'})])
                self.assertIn('static or thread storage', reasons[0])

    def test_register_and_value_pieces_are_not_persistent_in_function_scope(self):
        value = '.byte 3\n.quad backing\n.byte 0x9f,0x93,4,0x52,0x93,4'
        why, reasons, evidence = self.private_type(self.variable(expr=value, function=True, lists='loclistx'))
        self.assertIsNotNone(why, reasons)
        self.assertEqual(evidence.statics, [])
        self.assertEqual(evidence.uncertain_storage, [])

    def test_a_local_static_symbol_is_retained_even_if_the_die_describes_its_value(self):
        obj = self.variable(expr='.byte 0x37,0x9f', function=True, storage_alias='_ZZN12_GLOBAL__N_16readerEvE6record')
        proof, reasons, evidence = self.private_type(obj)
        self.assertIsNone(proof)
        self.assertEqual(evidence.statics, [('record', {'(anonymous namespace)::Hidden'})])
        self.assertIn('static or thread storage', reasons[0])

    def test_register_reads_branches_and_missing_pieces_in_descriptions(self):
        # A variable with static storage is described by its address, its TLS
        # offset or its value, never relative to a register or to the frame.
        automatic = {'breg': '.byte 0x73,0x10', 'entry value': '.byte 0xa3,1,0x55', 'uninitialized': '.byte 0x50,0xf0',
                     'missing piece': '.byte 0x93,4,0x50,0x93,4', 'deref': '.byte 0x91,0x68,0x06,0x23,8',
                     'address and register pieces': '.byte 3\n.quad backing\n.byte 0x93,4,0x51,0x93,4'}
        for case, expr in automatic.items():
            with self.subTest(case=case):
                why, reasons, evidence = self.private_type(self.variable(expr=expr, function=True))
                self.assertIsNotNone(why, reasons)
                self.assertEqual((evidence.statics, evidence.uncertain_storage), ([], []))
        # Each path ends at DW_OP_stack_value, so the expression computes a value.
        why, reasons, evidence = self.private_type(self.variable(expr='.byte 0x31,0x28,1,0,0x32,0x9f', function=True))
        self.assertIsNotNone(why, reasons)
        # This branch leaves the expression before DW_OP_stack_value; at
        # namespace scope a register-relative address is not an automatic variable.
        for expr, function in (('.byte 0x31,0x28,2,0,0x32,0x9f', True), ('.byte 0x73,0x10', False)):
            with self.subTest(expr=expr):
                why, reasons, evidence = self.private_type(self.variable(expr=expr, function=function))
                self.assertIsNone(why)
                self.assertTrue(evidence.uncertain_storage)

    def test_unresolved_storage_is_not_proof_that_a_private_type_can_change(self):
        # A memory address computed with deref can point outside the frame;
        # this producer's last opcode is unknown. Each case leaves an
        # explicit uncertainty for the type.
        addr = '.byte 3\n.quad backing'
        for expr in (addr+'\n.byte 6', '.byte 0xe8'):
            with self.subTest(expr=expr):
                why, reasons, evidence = self.private_type(self.variable(expr=expr, function=True))
                self.assertIsNone(why)
                self.assertTrue(evidence.uncertain_storage)
                self.assertIn('may retain the changed type', reasons[0])
                self.assertEqual(evidence.statics, [])

    def test_a_bad_die_reference_refuses_with_the_input_path_and_remedy(self):
        obj = self.variable(expr='.byte 3\n.quad backing', broken_ref=True)
        with self.assertRaises(delivery.PatchRefused) as error:
            self.read(obj)
        reason, = error.exception.reasons
        self.assertEqual(reason['name'], str(obj))
        self.assertIn('layout evidence', reason['reason'])
        self.assertIn('-gno-split-dwarf', reason['remedy'])


if __name__ == '__main__':
    unittest.main()
