// A shared object linked with -z pack-relative-relocs, for
// tests/got_reach_selftest.cpp. It has a table of two words that hold a local
// function's address. The linker packs the relative relocations of those words
// into DT_RELR, and the loader relocates each word by adding the load bias to
// the value stored in the file at that word.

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

// This function has default visibility, so another object can interpose it,
// and the linker gives namedWord a relocation against the symbol
// (R_X86_64_64), where the words of packedTable get relative relocations. The
// loader writes the function's address into namedWord when it resolves that
// relocation.
extern "C" __attribute__((visibility("default"), noinline)) int namedWordTarget(const int x)
{
    return x + 11;
}

namespace {
int (*volatile namedWord)(int) = namedWordTarget;
}

extern "C" __attribute__((visibility("default"))) int namedWordCall(const int x)
{
    return namedWord(x);
}
