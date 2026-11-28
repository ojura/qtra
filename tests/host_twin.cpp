// This file defines a local function with the same name as one in
// tests/inline_fixture_host.cpp, in a translation unit of its own, so the
// fixture host's .symtab has two local functions of that name.
// tests/test_patch_any_function.py refers to one of them by its offset. The
// fixture defines both functions, so the test does not depend on whether the
// core's own sources happen to contain two local helpers with the same name.

namespace {

__attribute__((used, noinline)) int host_twin(int x)
{
    return x * 3 + 2;
}

int (*volatile twinPointer)(int) = host_twin;

} // namespace

int callOtherTwin(int x)
{
    return twinPointer(x);
}
