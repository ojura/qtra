// A caller built without procedure linkage table (PLT) stubs, for
// tests/got_reach_selftest.cpp.
//
// With stubs, a call to another object goes to a stub that jumps through a
// slot, and the relocation that fills the slot is a jump slot
// (R_X86_64_JUMP_SLOT in .rela.plt). Without stubs, the call goes through the
// slot directly, and the relocation that fills the slot is among the object's
// ordinary data relocations (R_X86_64_GLOB_DAT in .rela.dyn). A redirect can
// use either kind of slot, but their relocations are in different tables, so
// a resolver that reads only one of the tables does not find this object's
// calls.
//
// The object is built with -fno-plt so that its calls use the second kind of
// slot. The test asks which functions this object calls and expects them to be
// listed, and that check fails when the resolver reads only one table.

#include "no_plt_caller.h"

#include <cstdlib>
#include <cstring>

extern "C" {

std::size_t noPltCallerMeasures(const char* text)
{
    // strlen is in another object, and this object is built without stubs, so
    // the call goes through a slot.
    return std::strlen(text);
}

void* noPltCallerAllocates(const std::size_t bytes)
{
    return std::malloc(bytes);
}

void noPltCallerFrees(void* memory)
{
    std::free(memory);
}

} // extern "C"
