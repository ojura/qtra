// Replacements in a module placed by the loader, for
// tests/hotpatch_selftest.cpp.
//
// The test needs this file's code to be far from the executable. The loader
// maps a module where it chooses, and on this system that is terabytes from
// the executable, so a jump that encodes its destination as a thirty-two bit
// distance does not reach a replacement here. The relocated-prologue backend
// exists for this case: its entry jump reads the destination from a word
// placed near the entry (entryJumpBytes in src/agent/prologue_relocation.h),
// so the replacement can be anywhere.

extern "C" {

int farReplacementCalls = 0;

// Has fixtureAddsOne's signature and returns a different value, so the test
// can tell which of the two ran.
int farAddsOne(int value)
{
    ++farReplacementCalls;
    return value + 1000;
}

// Has fixtureCounter's signature, for the part of the test that installs
// through PatchManager. The replacement, the copy of the original and a
// chained replacement that calls the one underneath it each return a
// different value, so the test can tell which of them ran.
int farCounter(void)
{
    ++farReplacementCalls;
    return 4200;
}

// farCounterChained calls the function stored in farChainTo, and the test
// stores there the function displaced by the new binding
// (PatchBinding::previous). A replacement bound over an earlier one reaches
// that one in this way.
int (*farChainTo)(void) = nullptr;

int farCounterChained(void)
{
    ++farReplacementCalls;
    return farChainTo != nullptr ? farChainTo() + 100 : -1;
}

} // extern "C"
