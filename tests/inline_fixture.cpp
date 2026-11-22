// Functions the compiler certainly inlined, for tests/test_inline_patch.py.
//
// Built into inline_fixture_host with the flags every host translation unit
// gets (-O3, -fPIC, the PATCH_READY dumps), so the inline graph and the
// replacements see what they would see in any host. always_inline makes the
// inlining certain whatever the optimizer would otherwise decide.
//
// scaled() is the function the test patches. Its copies are in:
//   alpha     a function in the dynamic symbol table: an entry member;
//   beta      another, which builds an object with a vtable;
//   helper    a static function, so a rebuilt member, reached through gamma.
// Each holder uses one kind of name a replacement has to bind to the host's own
// definition rather than to a copy of its own: a global, a file-local static, a
// function-local static, another function, a vtable.
//
// doubled(), tripled() and quadrupled() are each inlined into one function the
// set cannot be built for, one per refusal: a static function whose address is
// taken, a function whose first instruction is one byte long, and a function
// using a file-local thread_local.

#include "inline_fixture.h"

#include <cstdint>

#include <cstdlib>

// Used by the default delivery test. The initializer can change the live
// byte without changing the initial image or leaving a callable writer.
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

// Reads g_seed before it calls helper, so its opening instruction is a load:
// the core moves opening instructions that name memory by a distance, and
// refuses to move a branch.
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

// Keeps a frame pointer, so the function opens with push %rbp, one byte long.
__attribute__((noinline, optimize("no-omit-frame-pointer"))) int oneByte(int x)
{
    return tripled(x) + other(x);
}

// The host reaches this function through a relocated word. The stack local
// forces the frame-pointer prologue, which starts with a one-byte push.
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
