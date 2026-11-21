#pragma once

// Writing a function's entry while any thread of the process may be calling it,
// without stopping or signalling those threads.
//
// The bytes that change at an entry span several instructions, so a thread
// standing between two of them while they change would run the join of what
// was there and what arrives. The signal-based stop (stop_the_world.h) parks
// every thread to rule that out, and refuses when a thread blocks its signal,
// which every Mesa worker thread does; a host drawing with OpenGL has dozens.
//
// This rules it out another way:
//
//   1. A two-byte jump to itself is stored over the first instruction, in one
//      atomic store. A thread arriving at the entry from now on spins there.
//   2. Every other thread is then observed until it is shown to be outside the
//      bytes that will change: either it is in a system call, or asleep, at an
//      address outside them, or it has run for a while on a processor since
//      step 1, which takes it past them, because the only way back in is the
//      entry, where it now spins.
//   3. The rest of the new bytes are written, and then the first two, in one
//      atomic store, which releases the spinning threads into the new code.
//
// What this guarantees: no thread executes a mixture of old and new bytes,
// given three facts the caller establishes and this checks where it can.
//   - Nothing branches into the written range from elsewhere in the function.
//     The prologue planner sweeps the body for that and refuses otherwise.
//   - The first instruction at the address is at least two bytes long, so no
//     thread can stand inside the two bytes the spin occupies. Checked here,
//     by decoding it. A one-byte first instruction (push %rbp, a NOP sled) is
//     refused, and the refusal names the alternatives.
//   - No thread is suspended in a signal handler whose interrupted address is
//     inside the range. Not checked: that address is in a signal frame on the
//     thread's own stack, which /proc does not show. The signal-based stop has
//     the same gap.
//
// Where it ends: a thread that stays on a processor without being descheduled
// and without entering the kernel for the whole deadline is never shown to be
// outside, and the write is refused and the first two bytes put back. A thread
// spinning at the entry is on a processor too, and is released when the write
// completes; it uses a processor for at most the deadline.

#include "agent/entry_hotpatch.h"
#include "agent/quiescence.h"

#include <chrono>
#include <string>
#include <vector>

namespace runtime_agent {

// Makes every processor running a thread of this process execute a serializing
// instruction, which the processor manuals require before another processor
// runs code that was modified. False where the kernel lacks the command.
bool syncCores() noexcept;

// Why a drain did not finish, per thread, for the caller to report.
struct UndrainedThread {
    int tid = 0;
    std::string state;
};

// The thread a drain waited for last, and what showed it outside: the one a
// long hold was spent on. Empty (tid 0) when there was no other thread.
struct LastCleared {
    int tid = 0;
    // "exited", "outside" (in a system call or asleep at an address outside
    // the bytes), or "ran" (it ran on a processor for runtimeThatClears since
    // the spin was stored).
    std::string rule;
    // Where it stood at the observation before the one that cleared it, and at
    // that one ("running" when it was on a processor, so not reported).
    std::string stateBefore;
    std::string stateAtClear;
    // From storing the spin to the observation that cleared it, and how many
    // sweeps over the pending threads that took.
    std::chrono::nanoseconds at{0};
    std::size_t sweeps = 0;
};

class SpinAndDrain final : public Quiescer, public TextWriter {
public:
    explicit SpinAndDrain(std::chrono::milliseconds deadline = std::chrono::milliseconds{2000},
                          std::chrono::microseconds runtimeThatClears
                          = std::chrono::microseconds{2000}) noexcept;

    // The write itself keeps other threads out of the bytes, so the lease
    // stands for nothing being stopped.
    [[nodiscard]] std::unique_ptr<QuiescenceLease> acquire(const WriteRegion& region,
                                                           std::string& error) override;
    [[nodiscard]] const char* name() const noexcept override { return "spin-and-drain"; }

    [[nodiscard]] TextWriteResult write(void* address,
                                        const std::uint8_t* bytes,
                                        std::size_t size) override;

    // Whether a write at this address can use the protocol, and why not.
    [[nodiscard]] static bool usableAt(const void* address, std::size_t size,
                                       std::string& error);

    // From the last write: the threads observed, and those never shown outside.
    [[nodiscard]] std::size_t threadsObserved() const noexcept { return m_observed; }
    [[nodiscard]] const std::vector<UndrainedThread>& undrained() const noexcept
    {
        return m_undrained;
    }
    [[nodiscard]] std::string refusal() const { return m_refusal; }

    // From the last write: how long threads arriving at the entry were held,
    // from storing the spin to storing the new head (or putting the old one
    // back), and how much of that was spent showing the other threads outside.
    [[nodiscard]] std::chrono::nanoseconds held() const noexcept { return m_held; }
    [[nodiscard]] std::chrono::nanoseconds drained() const noexcept { return m_drained; }
    // From the last write that completed: the thread cleared last.
    [[nodiscard]] const LastCleared& lastCleared() const noexcept { return m_lastCleared; }

private:
    std::chrono::milliseconds m_deadline;
    std::chrono::microseconds m_runtimeThatClears;
    std::size_t m_observed = 0;
    std::vector<UndrainedThread> m_undrained;
    std::string m_refusal;
    std::chrono::nanoseconds m_held{0};
    std::chrono::nanoseconds m_drained{0};
    LastCleared m_lastCleared;
};

} // namespace runtime_agent
