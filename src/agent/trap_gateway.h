#pragma once

// Redirecting a function whose entry the jump redirect refuses, by one byte.
//
// The jump redirect writes five to seven bytes over a function's opening, and
// refuses a function where that is not safe: a one-byte first instruction
// (the spin of the wait-for-threads write needs two), an indirect jump or a
// branch into the bytes taken anywhere in the body (nothing read here could
// show a thread does not land inside them), or a call or an exit among them.
//
// A trap gateway writes one byte: INT3 (0xCC) over the first byte of the first
// instruction. One byte is written in one store, so no thread can execute half
// of an old instruction and half of a new one, and a thread is never inside an
// instruction (it stands between two), so the first byte is the only place a
// thread can meet the change. A branch anywhere into the function's body lands
// on unchanged bytes, except one to the entry, which traps like a call. That
// removes the reasons above at once, for any first instruction this can move
// (the decoder's approved forms, without a position-dependent operand).
//
// The trap is handled by a SIGTRAP handler the gateway installs once: when the
// trapping address is a gateway's entry, the thread resumes at what the
// gateway's word selects, the replacement or the copy of the original, with
// every register as the call left it, so the replacement is entered as the
// function would have been. Any other SIGTRAP goes to the handler that was
// installed before, or to the default action. A debugger attached to the
// process sees the trap first and has to pass it on.
//
// The copy of the original runs the moved first instruction and jumps to the
// second, through an absolute jump, so the copy can sit anywhere.
//
// What it costs: every call goes through the kernel (the trap and the return
// from the handler), a few microseconds where the jump redirect costs nothing
// measurable. That is acceptable for a counter, a printf or a timer on most
// functions, and wrong on a function called on every frame.

#include <atomic>
#include <cstdint>
#include <string>

namespace runtime_agent {

struct TrapGateway {
    void* entry = nullptr;
    // Runs the original: the moved first instruction, then the rest of the
    // function. What a replacement calls to reach the original.
    void* original = nullptr;
    // What a trapped thread resumes at: the replacement, or original.
    std::atomic<void*>* selection = nullptr;
    // The byte INT3 replaced, to put back.
    std::uint8_t savedByte = 0;
    std::size_t firstInstructionBytes = 0;
};

// Whether a trap gateway can be put at this entry, and why not.
[[nodiscard]] bool trapGatewayUsable(void* entry, std::string& error);

// Puts a trap gateway at entry. Selects the original until select() names a
// replacement. The gateway's copy and word are kept for the life of the
// process, as the jump redirect's are: a thread may be inside the copy, or
// trapped and about to read the word, at any moment.
[[nodiscard]] bool installTrapGateway(void* entry, TrapGateway& gateway, std::string& error);

// Puts the first byte back. The word keeps selecting the original, so a
// thread that trapped before the byte was back still runs the function.
[[nodiscard]] bool removeTrapGateway(const TrapGateway& gateway, std::string& error);

// How many traps the handler has turned into a resume, in the whole process.
[[nodiscard]] std::uint64_t trapsTaken() noexcept;

} // namespace runtime_agent
