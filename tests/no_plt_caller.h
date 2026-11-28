#pragma once

#include <cstddef>

extern "C" {

// Calls strlen through a slot directly, without a stub.
std::size_t noPltCallerMeasures(const char* text);

// Calls malloc and free the same way, so every object built from this file
// has a slot for malloc. The file is built into two libraries,
// libno_plt_caller.so and libsecond_no_plt_caller.so, and the test checks
// that their malloc slots are told apart.
void* noPltCallerAllocates(std::size_t bytes);
void noPltCallerFrees(void* memory);

} // extern "C"
