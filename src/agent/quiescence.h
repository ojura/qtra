#pragma once

// A Quiescer keeps other threads from executing a function's entry while the
// entry is being written.
//
// Writing a redirect changes more bytes than one instruction occupies, and a
// thread whose next instruction is inside that area while it changes executes
// a mixture of the old and the new bytes. How threads are kept out depends on
// the process:
//   - a target patched before its threads start does not need any thread
//     stopped (AlreadyQuiescent and SingleThreadQuiescer,
//     quiescence_providers.h);
//   - a target whose callers all run on the patching thread, as the build's
//     coverage manifest records, is written by that thread between two
//     requests (PatchingThreadBoundary, patch_service.cpp);
//   - in any other running process, each thread has to be accounted for:
//     StopTheWorldQuiescer parks every thread with a signal
//     (stop_the_world.h), and SpinAndDrain lets arriving threads spin at the
//     entry until every other thread is shown to be outside the bytes
//     (spin_drain.h).
//
// acquire returns a lease, and the caller holds the lease for as long as
// execution has to stay stopped. Destroying the lease restarts the threads
// stopped by the quiescer. Because the lease is an object, every return path
// restarts them, an early return included; with a pair of enter and leave
// calls, every caller would have to remember the leave call on each path.

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>

namespace runtime_agent {

// WriteRegion is the range of bytes about to change.
//
// Every quiescer answers one question: whether these bytes can be written now.
// A quiescer that accounts for threads uses the region to check that every
// thread's next instruction is outside the range, and a question that left the
// bytes out would be weaker than the one the caller needs answered. A quiescer
// that stops no thread ignores the region.
struct WriteRegion {
    const void* start = nullptr;
    std::size_t bytes = 0;

    // The addresses are compared as integers. The relational operators are not
    // defined for pointers into different objects, and these two point into
    // different objects: one is the address where a thread stopped, and the
    // other is the start of an unrelated range.
    [[nodiscard]] bool contains(const void* address) const noexcept
    {
        if (start == nullptr || bytes == 0) {
            return false;
        }
        const auto at = reinterpret_cast<std::uintptr_t>(address);
        const auto from = reinterpret_cast<std::uintptr_t>(start);
        // A range that wraps past the top of the address space does not
        // describe real memory, so contains returns false for every address.
        if (from > std::numeric_limits<std::uintptr_t>::max() - bytes) {
            return false;
        }
        return at >= from && at < from + bytes;
    }
};

// Execution stays stopped for as long as the lease exists.
class QuiescenceLease {
public:
    QuiescenceLease() = default;
    QuiescenceLease(const QuiescenceLease&) = delete;
    QuiescenceLease& operator=(const QuiescenceLease&) = delete;

    // Restarts the threads stopped by the quiescer when the lease was acquired,
    // and only those: a quiescer that found execution already stopped leaves it
    // stopped.
    virtual ~QuiescenceLease() = default;
};

class Quiescer {
public:
    Quiescer() = default;
    Quiescer(const Quiescer&) = delete;
    Quiescer& operator=(const Quiescer&) = delete;
    virtual ~Quiescer() = default;

    // Returns null and sets error when the quiescer could not make the write
    // safe. A null lease is a refusal to patch, and the caller does not write.
    [[nodiscard]] virtual std::unique_ptr<QuiescenceLease> acquire(const WriteRegion& region,
                                                                   std::string& error) = 0;

    // The quiescer's name. Callers put it into the admission of the write as
    // its provider (LiveTextWriteAdmission, write_admission.h), so a reader of
    // the entry's status can tell what made the write safe: "stop-the-world"
    // and "single-thread" are different claims.
    [[nodiscard]] virtual const char* name() const noexcept = 0;
};

} // namespace runtime_agent
