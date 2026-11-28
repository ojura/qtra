// Fixtures for tests/test_inline_patch.py: functions that are always inlined,
// and the functions that hold their copies.
//
// This file is compiled into inline_fixture_host with the flags of every host
// translation unit (-O3, -fPIC, and the debug information and the clone dump
// added by PATCH_READY), so the inline graph recorded for the host and the
// replacements compiled from this unit come from code built the same way as
// in any other host. always_inline makes GCC inline those functions whatever
// its optimizer would otherwise decide.
//
// The test patches scaled(). Its copies are in:
//   alpha     a function in the dynamic symbol table, so an entry member;
//   beta      another entry member; it builds an object with a vtable;
//   helper    a function in an anonymous namespace, so a rebuilt member.
//             gamma calls helper, so gamma joins the set as an entry member.
// Between them the holders use five kinds of symbol, and a replacement has to
// bind each such symbol to the host's own definition, not to a copy of its
// own: a global (g_calls), a file-local static (s_file_calls), a
// function-local static (alpha's calls), another function (other) and a
// vtable (Square's).
//
// doubled(), tripled() and quadrupled() are each inlined into one function
// that makes the tools refuse the set, one function for each refusal:
// viaPointer, a local function whose address is taken; oneByte, whose first
// instruction is one byte long; and threadLocal, a function that uses a
// file-local thread_local.

#include "inline_fixture.h"

#include <cstdint>

#include <cstdlib>

// qtraRetiredByte and qtraRetiredRead are for the test
// test_default_delivery_checks_the_retired_file_image_before_binding in
// tests/test_inline_patch.py. It delivers qtraRetiredRead from a tree without
// the byte, so the delivery retires the byte. When
// QTRA_TEST_CHANGE_RETIRED_BYTE is set, the initializer of changedRetired
// stores 11 into the byte at start-up: the live byte then differs from its
// initial image, while the executable file still holds 7. The initializer is
// the only code besides qtraRetiredRead that refers to the byte, and the
// delivery does not count it as a user of the byte, because a unit's
// initializer runs only at start-up.
extern "C" {
unsigned char qtraRetiredByte = 7;
__attribute__((noipa)) int qtraRetiredRead() { return qtraRetiredByte; }
}
namespace {
[[maybe_unused]] const int changedRetired = [] {
    if (std::getenv("QTRA_TEST_CHANGE_RETIRED_BYTE")) {
        qtraRetiredByte = 11;
    }
    return 0;
}();
}

namespace inline_fixture {

int g_calls = 0;
int g_seed = 0;

namespace {
int s_file_calls = 0;
int s_other_calls = 0;
thread_local int t_calls __attribute__((tls_model("initial-exec"))) = 0;
} // namespace

__attribute__((always_inline)) inline int scaled(int x)
{
    return x * 3 + 1;
}

__attribute__((always_inline)) inline int doubled(int x)
{
    return x * 2;
}

__attribute__((always_inline)) inline int tripled(int x)
{
    return x * 3;
}

__attribute__((always_inline)) inline int quadrupled(int x)
{
    return x * 4;
}

__attribute__((noinline)) int other(int x)
{
    ++s_other_calls;
    return x + 100;
}

struct Square final : Shape {
    explicit Square(int side) : m_side(side) {}
    int area() const override { return m_side * m_side; }
    int m_side;
};

Shape::~Shape() = default;

__attribute__((noinline)) int measure(const Shape& shape, const void** vtable)
{
    *vtable = *reinterpret_cast<const void* const*>(&shape);
    return shape.area();
}

int alpha(int x)
{
    static int calls = 0;
    ++calls;
    ++g_calls;
    ++s_file_calls;
    return scaled(x) + calls * 1000;
}

int beta(int x, const void** vtable)
{
    const Square square(x);
    return scaled(x) + measure(square, vtable) + other(x);
}

namespace {
__attribute__((noinline)) int helper(int x)
{
    return scaled(x) * 5 + s_file_calls;
}
} // namespace

// Reads g_seed before it calls helper, so its first instruction addresses
// g_seed relative to the instruction pointer, and the call to helper comes
// after the bytes moved by the core. The core corrects the distance of such an
// operand in the copy, and refuses to move a call.
int gamma(int x)
{
    return helper(x ^ g_seed) + 7;
}

namespace {
__attribute__((noinline)) int viaPointer(int x)
{
    return doubled(x) + 1;
}
int (*volatile pointerTable[])(int) = {&viaPointer};
} // namespace

int delta(int x)
{
    return pointerTable[0](x);
}

// This function keeps a frame pointer, so its first instruction is the
// one-byte push %rbp.
__attribute__((noinline, optimize("no-omit-frame-pointer"))) int oneByte(int x)
{
    return tripled(x) + other(x);
}

// The host reaches this function only through a relocated word,
// wordOnlyPointer. With the frame pointer kept, the volatile local makes GCC
// set up a frame, so the function opens with the one-byte push %rbp, and the
// core refuses to redirect its entry. A delivery redirects the word instead
// (test_planner_delivers_an_entry_and_a_word_only_function in
// tests/test_inline_patch.py).
extern "C" __attribute__((noipa, optimize("no-omit-frame-pointer"))) int qtraWordOnly(int x)
{
    volatile int result = x + 17;
    return result;
}

namespace {
int (*volatile wordOnlyPointer)(int) = qtraWordOnly;
}

int callWordOnly(int x)
{
    return wordOnlyPointer(x);
}

int threadLocal(int x)
{
    ++t_calls;
    return quadrupled(x) + t_calls;
}

State state()
{
    const Square square(1);
    const void* vtable = nullptr;
    (void)measure(square, &vtable);
    return State{g_calls, s_file_calls, s_other_calls, vtable};
}

} // namespace inline_fixture
