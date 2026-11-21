// A shared object whose relative relocations the linker packs (DT_RELR), for
// tests/got_reach_selftest.cpp: a table of two words holding a local
// function's address, which the loader relocates by adding the load bias to
// what the file holds in each word.

namespace {

__attribute__((noinline)) int packedTarget(const int x)
{
    return x + 7;
}

} // namespace

int (*packedTable[2])(int) = {&packedTarget, &packedTarget};

extern "C" __attribute__((visibility("default"))) void* relrWordsTarget()
{
    return reinterpret_cast<void*>(&packedTarget);
}

extern "C" __attribute__((visibility("default"))) int relrWordsCall(const int index, const int x)
{
    return packedTable[index](x);
}
