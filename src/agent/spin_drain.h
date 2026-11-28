#pragma once

// SpinAndDrain writes a function's entry while any thread of the process may be
// calling the function, without stopping or signalling those threads.
//
// The bytes that change at an entry span several instructions, so a thread
// whose next instruction is between two of them while they change would
// execute a mixture of the old and the new bytes. The signal-based stop
// (stop_the_world.h) parks every thread to rule that out, and it refuses when
// a thread blocks its signal. Every Mesa worker thread blocks it, and a host
// that draws with OpenGL has dozens of those threads.
//
// SpinAndDrain rules it out in another way:
//
//   1. A two-byte jump to itself is stored over the first instruction, in one
//      atomic store. From then on, a thread arriving at the entry spins there.
//   2. Every other thread is then observed until it is shown to be outside the
//      bytes that will change: it is in a system call or asleep at an address
//      outside them, or it has run on a processor for runtimeThatClears (2 ms
//      by default) since step 1. Running takes a thread past the bytes,
//      because the only way back into them is through the entry, where the
//      thread now spins.
//   3. The rest of the new bytes are written, and then the first two in one
//      atomic store, and that store releases the spinning threads into the new
//      code.
//
// The guarantee is that every thread executes either the old bytes or the new
// ones and never a mixture, given three facts. The caller establishes them,
// and SpinAndDrain checks the ones it can:
//   - The rest of the function does not branch into the written range. The
//     prologue planner sweeps the body for such branches and refuses the
//     function when it finds one.
//   - The first instruction at the address is at least two bytes long, so a
//     thread cannot be about to execute an instruction that starts at the
//     second of the two bytes occupied by the spin. usableAt checks this by
//     decoding the instruction. A one-byte first instruction (push %rbp, a NOP
//     sled) is refused, and the refusal lists the alternatives.
//   - Every thread suspended in a signal handler was interrupted at an address
//     outside the range. SpinAndDrain does not check this: the interrupted
//     address is in a signal frame on the thread's own stack, and /proc does
//     not show it. The signal-based stop does not check it either, because it
//     records a thread that is already in a signal handler at that handler
//     (stop_the_world.h).
//
// The limit is a thread that the drain does not clear before the deadline:
// /proc reports it as running, so its address is not known, and its run time
// in schedstat has not advanced by runtimeThatClears. On a processor with a
// periodic scheduler tick, the tick advances the run time of a thread that
// stays on the processor, so such a thread is cleared once it has run for
// runtimeThatClears. The limit is reached by a runnable thread that waits for
// a processor through the whole deadline, and by a thread on a processor with
// the tick stopped (nohz_full), where its run time may not advance during the
// deadline. The write is then refused and the first two bytes are put back. A
// thread that spins at the entry also stays on a processor, until the write
// completes or is refused, so it uses a processor for at most the deadline.

#include "agent/entry_hotpatch.h"
#include "agent/quiescence.h"

#include <chrono>
#include <string>
#include <vector>

namespace runtime_agent {

// Makes every processor that runs a thread of this process execute a
// serializing instruction. The processor manuals require one before another
// processor runs code that was modified. Returns false where the kernel does
// not support membarrier's SYNC_CORE command.
bool syncCores() noexcept;

// One thread that a drain did not show to be outside, with the state last
// observed for it, for the caller to report.
struct UndrainedThread {
    int tid = 0;
    std::string state;
};

// The thread cleared last by a drain, and what showed it to be outside. A long
// hold was spent waiting for this thread. Empty (tid 0) when there was no other
// thread.
struct LastCleared {
    int tid = 0;
    // The rule that cleared the thread: "exited", "outside" (in a system call
    // or asleep at an address outside the bytes), or "ran" (it ran on a
    // processor for runtimeThatClears since the spin was stored).
    std::string rule;
    // The thread's state at the observation before the one that cleared it,
    // and at the clearing observation ("running" when it was on a processor,
    // where its address is not reported).
    std::string stateBefore;
    std::string stateAtClear;
    // The time from storing the spin to the observation that cleared the
    // thread, and the number of sweeps over the pending threads until then.
    std::chrono::nanoseconds at{0};
    std::size_t sweeps = 0;
};

class SpinAndDrain final : public Quiescer, public TextWriter {
public:
    explicit SpinAndDrain(std::chrono::milliseconds deadline = std::chrono::milliseconds{2000},
                          std::chrono::microseconds runtimeThatClears
                          = std::chrono::microseconds{2000}) noexcept;

    // The write itself keeps other threads out of the bytes, so acquire does
    // not stop any thread, and its lease does not restore anything.
    [[nodiscard]] std::unique_ptr<QuiescenceLease> acquire(const WriteRegion& region,
                                                           std::string& error) override;
    [[nodiscard]] const char* name() const noexcept override { return "spin-and-drain"; }

    [[nodiscard]] TextWriteResult write(void* address,
                                        const std::uint8_t* bytes,
                                        std::size_t size) override;

    // Returns whether a write of size bytes at address can use the protocol,
    // and otherwise sets error to the reason.
    [[nodiscard]] static bool usableAt(const void* address, std::size_t size,
                                       std::string& error);

    // From the last write: the number of threads observed, and the threads
    // that were not shown to be outside.
    [[nodiscard]] std::size_t threadsObserved() const noexcept { return m_observed; }
    [[nodiscard]] const std::vector<UndrainedThread>& undrained() const noexcept
    {
        return m_undrained;
    }
    [[nodiscard]] std::string refusal() const { return m_refusal; }

    // From the last write: how long threads arriving at the entry were held,
    // from storing the spin to storing the new first two bytes (or putting the
    // old ones back), and how much of that time was spent showing the other
    // threads to be outside.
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
