#pragma once

// StopTheWorldQuiescer stops every other thread of this process, and checks
// where each of them stopped, before bytes at a function's entry are
// overwritten.
//
// The quiescers in quiescence_providers.h take the caller's assertion that the
// other threads are not running, check that the process has one thread, or
// refuse. They cover a process patched before its threads start, and they
// refuse every write in a running process with several threads.
// StopTheWorldQuiescer covers that case: it stops every other thread, asks each
// one where it stopped, and allows the write only when every thread is outside
// the bytes about to change.
//
// Each thread is sent a signal, and the handler parks the thread on a flag
// until the write is done. The handler records the instruction pointer where
// it interrupted the thread, and the check depends on that address: a thread
// parked at an address outside the range runs only the handler until the write
// is done, and then resumes at that address, outside the range.
//
// The quiescer has these limits:
//
//   A thread inside a blocking system call runs the handler when the call
//   returns or is interrupted. A call that does not return keeps its thread
//   from arriving, so acquire has a deadline and refuses when the deadline
//   passes.
//
//   A thread created while the stop is being arranged is not signalled. The
//   task list is read again after every signalled thread has arrived, and a
//   thread that appeared in between makes acquire refuse, because that thread
//   was never asked where it is. The two readings are compared by thread id
//   and by the inode of each task's directory under /proc, because the kernel
//   reuses thread ids: a thread that exited while another was given its id
//   would otherwise compare equal.
//
//   When a thread has the signal blocked, acquire refuses before it sends any
//   signal. A signal queued to such a thread stays queued until the thread
//   unblocks it, and the thread may never do that, so sending would time out
//   and keep a queue entry in use against RLIMIT_SIGPENDING, a limit shared by
//   all of this user's processes.
//
//   A stop that gave up leaves its signals queued on the threads that did not
//   take them. The next stop checks whether those signals have been delivered
//   before it sends more, so repeated timeouts delay the next stop and do not
//   use up the queue limit.
//
//   Before each stop sends its signals, acquire checks that the parking
//   handler is still installed. The handler is installed once and the process
//   keeps running, so other code may have installed its own handler over it
//   since, and a signal sent then would reach that handler.
//
//   The instruction pointer shows where a thread is and not where it has been.
//   A thread parked outside the range with a return address inside the range
//   is not detected here. The coverage manifest does not detect it either,
//   because coverage tells whether a replacement reaches every call, and not
//   where a thread is. The prologue planner rules the case out instead: it
//   refuses to move bytes that contain an instruction that transfers control,
//   such as a call, so a thread cannot be in a callee with its return address
//   inside the moved bytes.
//
//   A thread that is already running a signal handler of the application is
//   recorded at that handler. The address where it will return is in a signal
//   frame, and the quiescer does not read signal frames. If that address is
//   inside the range, the thread resumes into bytes that changed while it was
//   in the handler. So the quiescer assumes that every thread suspended in a
//   handler was interrupted outside the range being written, and it does not
//   check that today. Reading the nested signal frames would let it check, and
//   so would an update that redirects a thread resuming into the range.
//
// The handler interrupts threads that are doing arbitrary work, so it only
// touches atomics and does not call a library function that could allocate or
// take a lock. The controller's waiting loop follows the same rule and uses
// only system calls and atomics, also for reading the clock: a parked thread
// may hold the loader's lock, and the first call to an ordinary clock function
// can need the loader.
//
// The signal must not be used by anything else in the process, and the code
// that embeds the quiescer has to guarantee that, because the quiescer cannot
// establish it. sigaction does not have a form that installs a handler only
// when the signal is unused: it replaces the installed handler and returns the
// one it replaced, so by the time a conflict is visible the application's
// handler has already been displaced, and putting it back can overwrite a
// third handler installed in between. Closing that gap would take an atomic
// install-if-unused operation, and sigaction does not have one, so the
// requirement is stated here and is not checked.
//
// When installing the parking handler displaces a handler of the application,
// the quiescer puts that handler back at once and refuses the stop. That
// covers a process that set up its handlers before asking for a stop, the
// ordinary case. It does not cover a process that installs handlers at the
// same time, and only the application reserving the signal would cover that.

#include "agent/quiescence.h"

#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace runtime_agent {

// Where a thread was when it parked: its id and the instruction pointer where
// the handler interrupted it.
struct ParkedThread {
    int tid = 0;
    const void* instructionPointer = nullptr;
};

class StopTheWorldQuiescer final : public Quiescer {
public:
    // signalNumber is the signal used to park threads, and deadline is how
    // long acquire waits for all of them.
    //
    // The default signal is a real-time one (SIGRTMIN + 3), because the C
    // library does not use those for anything of its own, and because
    // real-time signals queue: two sent to one thread arrive twice, where two
    // of a standard signal can arrive once. An application that already uses
    // that signal for its own purposes should pass another one.
    explicit StopTheWorldQuiescer(int signalNumber = 0,
                                  std::chrono::milliseconds deadline
                                      = std::chrono::milliseconds{500}) noexcept;

    [[nodiscard]] std::unique_ptr<QuiescenceLease> acquire(const WriteRegion& region,
                                                           std::string& error) override;

    [[nodiscard]] const char* name() const noexcept override { return "stop-the-world"; }

    // Where every other thread was parked in the last acquire. The list is
    // filled once every signalled thread has arrived and the thread list has
    // not changed, including when acquire then refuses because a thread is
    // inside the region; otherwise it is empty.
    [[nodiscard]] const std::vector<ParkedThread>& parked() const noexcept { return m_parked; }

private:
    int m_signal;
    std::chrono::milliseconds m_deadline;
    std::vector<ParkedThread> m_parked;
};

// Fills tids with the task ids of this process's threads now. The ids are read
// from the kernel's list in /proc/self/task, so the list includes threads that
// were not created through a threading library. Returns false and sets error
// when the list cannot be read, so a caller can tell a failed read from an
// empty list; tids is then left as it was.
[[nodiscard]] bool currentThreadIds(std::vector<int>& tids, std::string& error);

} // namespace runtime_agent
