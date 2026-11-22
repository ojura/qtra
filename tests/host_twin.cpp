// A local function with the name of one in tests/inline_fixture_host.cpp, in a
// translation unit of its own, so the fixture host's .symtab holds two
// functions of that name on purpose. tests/test_patch_any_function.py names
// one of them by its offset; the example does not depend on how the core's
// own sources name their helpers.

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
