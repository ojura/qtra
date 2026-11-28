// An object whose call to malloc is still unresolved, for
// tests/got_reach_selftest.cpp.
//
// The call goes through a procedure linkage table entry, and the loader fills
// that entry's slot the first time the call is made. The test never makes the
// call, so the slot still holds the address of this object's own stub that
// jumps to the resolver, while the other objects in the process whose names end
// in caller.so have their malloc slots bound at load.
//
// A redirect across several callers has to refuse that mix. If it redirected
// only the bound slots, this object would reach the original malloc as soon
// as the resolver ran, and the redirect would still be reported as complete.

#include <cstddef>
#include <cstdlib>

extern "C" {

// Reaches malloc through the lazily bound entry. The test never calls this
// function, so the slot stays unresolved.
void* mixedSlotCallsMalloc(const std::size_t bytes)
{
    return std::malloc(bytes);
}

} // extern "C"
