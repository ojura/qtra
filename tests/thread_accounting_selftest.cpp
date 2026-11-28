// This test checks that every thread was accounted for before bytes at an
// entry changed.
//
// The other quiescence policies either assert that the caller's thread is the
// only one running, or refuse. Neither of them admits a write in a running
// multi-threaded process, so this policy stops every thread and reads each
// thread's instruction pointer. The tests here check that claim: that all the
// threads really stop, that their instruction pointers are really read, and
// that a thread inside the bytes makes the policy refuse the write.

#include "agent/stop_the_world.h"

#include <atomic>
#include <csignal>
#include <chrono>
#include <pthread.h>
#include <sys/stat.h>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

namespace {

int failures = 0;

void check(const bool condition, const char* what)
{
    if (!condition) {
        std::printf("  FAIL %s\n", what);
        ++failures;
        return;
    }
    std::printf("  ok   %s\n", what);
}

std::atomic<bool> keepSpinning{true};
std::atomic<int> spinning{0};

void spin()
{
    spinning.fetch_add(1, std::memory_order_release);
    while (keepSpinning.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
}

// Waits for a count of started threads to arrive, or gives up and records a
// failure.
//
// The wait is bounded because an unbounded yield loop would spin when a count
// never arrives: the process would keep its cores busy and would not fail. A
// test that cannot proceed records a failure, so the run fails and does not
// occupy the machine.
//
// Giving up records a failure and returns, and does not exit early, because
// the shutdown after each of these waits clears the flag watched by the
// workers. Leaving by another route would skip that, so the flag would stay
// set, the workers would keep spinning, and the join would not return: the
// same hang one frame further out.
bool started(const std::atomic<int>& counter, const int expected, const char* what)
{
    constexpr std::chrono::seconds limit{30};
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (counter.load(std::memory_order_acquire) < expected) {
        if (std::chrono::steady_clock::now() >= deadline) {
            std::printf("  FAIL %s: %d of %d started within %lld seconds\n", what,
                        counter.load(std::memory_order_acquire), expected,
                        static_cast<long long>(limit.count()));
            ++failures;
            return false;
        }
        std::this_thread::yield();
    }
    return true;
}

// A function in this process's text that is not executed by any thread, for
// the case where the answer should be yes.
void quietCorner() {}

std::atomic<bool> keepTight{true};
std::atomic<int> tight{0};

// A loop that does not call any function, so a thread in it is executing these
// bytes.
//
// The other spinner yields, so it is usually inside the C library and not here
// at all. That shows the policy's stated limitation in its own test: a thread
// that has called out of a range has its return address inside the range and
// its instruction pointer somewhere else, and the policy sees only the
// instruction pointer.
__attribute__((noinline)) void tightSpin()
{
    tight.fetch_add(1, std::memory_order_release);
    while (keepTight.load(std::memory_order_acquire)) {
        // The loop body is empty: a call here would put the thread in the
        // callee.
    }
}

std::atomic<bool> keepBlocking{true};
std::atomic<int> blocking{0};

// Blocks the parking signal and then waits. A signal sent to this thread would
// stay in its queue until the thread unblocks the signal, and the policy
// refuses to send a signal that would wait like that.
void blockAndWait()
{
    sigset_t mask;
    ::sigemptyset(&mask);
    ::sigaddset(&mask, SIGRTMIN + 3);
    ::pthread_sigmask(SIG_BLOCK, &mask, nullptr);

    blocking.fetch_add(1, std::memory_order_release);
    while (keepBlocking.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
}

// Returns the inode of a task's own directory under /proc.
//
// The policy pairs the same number with a thread id. The test reads it
// separately, so it asks the kernel and does not rely on the policy.
unsigned long long taskInodeOf(const int tid)
{
    char path[64] = {};
    std::snprintf(path, sizeof(path), "/proc/self/task/%d", tid);
    struct stat about {};
    if (::stat(path, &about) != 0) {
        return 0;
    }
    return static_cast<unsigned long long>(about.st_ino);
}

// Returns whether a signal is in a thread's own queue, as the kernel reports
// it.
//
// The test asks the kernel directly and does not rely on the policy, because
// the check is whether the policy queued a signal at all.
bool signalIsQueued(const int tid, const int signalNumber)
{
    char path[64] = {};
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/status", tid);
    std::FILE* status = std::fopen(path, "re");
    if (status == nullptr) {
        return false;
    }
    const unsigned long long bit = 1ULL << (signalNumber - 1);
    char line[256];
    bool queued = false;
    while (std::fgets(line, sizeof(line), status) != nullptr) {
        unsigned long long mask = 0;
        if (std::sscanf(line, "SigPnd: %llx", &mask) == 1) {
            queued = (mask & bit) != 0ULL;
            break;
        }
    }
    (void)std::fclose(status);
    return queued;
}

// Returns whether any thread has the parking signal blocked or pending.
//
// It reads both masks, because either one makes a later stop refuse. SigPnd
// shows a signal from an abandoned stop that is still queued, and SigBlk shows
// a thread inside the parking handler: the kernel blocks the signal for that
// thread until the handler returns.
bool anyThreadHoldsSignal(const int signalNumber)
{
    std::vector<int> tids;
    std::string ignored;
    if (!runtime_agent::currentThreadIds(tids, ignored)) {
        return true;
    }
    const unsigned long long bit = 1ULL << (signalNumber - 1);
    for (const int tid : tids) {
        char path[64] = {};
        std::snprintf(path, sizeof(path), "/proc/self/task/%d/status", tid);
        std::FILE* status = std::fopen(path, "re");
        if (status == nullptr) {
            continue;   // The thread exited between listing and reading it.
        }
        char line[256];
        bool holds = false;
        while (std::fgets(line, sizeof(line), status) != nullptr) {
            unsigned long long mask = 0;
            if (std::sscanf(line, "SigPnd: %llx", &mask) == 1
                || std::sscanf(line, "SigBlk: %llx", &mask) == 1) {
                if ((mask & bit) != 0ULL) {
                    holds = true;
                    break;
                }
            }
        }
        (void)std::fclose(status);
        if (holds) {
            return true;
        }
    }
    return false;
}

// Waits until the previous block has left the signal state clean.
//
// Each block below assumes that it starts in a process where a stop is not in
// progress and earlier stops have not left signals behind. That does not hold
// by itself. A stop that timed out leaves its signals queued, and the next
// acquire refuses while they are queued; a thread still inside the parking
// handler has the signal blocked, and the next acquire refuses and identifies
// that thread. Both refusals are correct. A block that asserts on a different
// refusal, or on a successful stop, would then fail for a reason unrelated to
// its own subject.
//
// The wait is bounded, and reaching the bound records a failure. When the
// clean state does not arrive, the checks of the next block would fail with
// misleading messages about their own subject, so settle() reports the failure
// first, and the run reports the cause and not the symptom.
void settle()
{
    constexpr std::chrono::seconds limit{10};
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (anyThreadHoldsSignal(SIGRTMIN + 3)) {
        if (std::chrono::steady_clock::now() >= deadline) {
            std::printf("  FAIL something still holds the parking signal after %lld seconds, so "
                        "the checks below would refuse for that and not for their own reason\n",
                        static_cast<long long>(limit.count()));
            ++failures;
            return;
        }
        std::this_thread::yield();
    }
}

} // namespace

int main()
{
    std::printf("a signal the application already uses\n");
    {
        settle();
        // The application already handles this signal. Taking it would disable
        // the application's handler for the life of the process, because the
        // stop's handler stays installed until the process ends.
        struct sigaction mine {};
        mine.sa_handler = [](int) {};
        ::sigemptyset(&mine.sa_mask);
        const int chosen = SIGRTMIN + 6;
        struct sigaction previous {};
        (void)::sigaction(chosen, &mine, &previous);

        runtime_agent::StopTheWorldQuiescer intruder(chosen);
        std::string refusal;
        auto denied = intruder.acquire(
            runtime_agent::WriteRegion{reinterpret_cast<void*>(&quietCorner), 16}, refusal);
        check(denied == nullptr, "is refused instead of replacing the application's handler");
        check(refusal.find("already does something with signal") != std::string::npos,
              refusal.empty() ? "with a reason" : refusal.c_str());

        struct sigaction after {};
        (void)::sigaction(chosen, nullptr, &after);
        check(after.sa_handler == mine.sa_handler,
              "and the application's handler is still installed");
        (void)::sigaction(chosen, &previous, nullptr);
    }

    // Only the main thread runs here, so the expected count of threads is
    // exact.
    std::printf("without other threads\n");
    {
        settle();
        std::vector<int> tids;
        std::string error;
        check(runtime_agent::currentThreadIds(tids, error), "the thread list is readable");
        check(tids.size() == 1, "and this process has one thread");

        runtime_agent::StopTheWorldQuiescer quiescer;
        const runtime_agent::WriteRegion region{reinterpret_cast<void*>(&quietCorner), 16};
        auto lease = quiescer.acquire(region, error);
        check(lease != nullptr, "a stop with zero other threads succeeds");
        check(quiescer.parked().empty(), "and does not park a thread");
    }

    std::printf("with threads running\n");
    {
        settle();
        constexpr int workers = 4;
        std::vector<std::thread> threads;
        threads.reserve(workers);
        for (int i = 0; i < workers; ++i) {
            threads.emplace_back(&spin);
        }
        (void)started(spinning, workers, "four spinning threads");

        std::string error;
        std::vector<int> tids;
        (void)runtime_agent::currentThreadIds(tids, error);
        check(tids.size() == workers + 1, "the kernel's list counts them all");

        runtime_agent::StopTheWorldQuiescer quiescer;
        const runtime_agent::WriteRegion region{reinterpret_cast<void*>(&quietCorner), 16};
        {
            auto lease = quiescer.acquire(region, error);
            check(lease != nullptr,
                  error.empty() ? "every thread stopped" : error.c_str());
            check(quiescer.parked().size() == workers,
                  "and every one of them reported its instruction pointer");

            bool everyoneSomewhere = true;
            for (const runtime_agent::ParkedThread& thread : quiescer.parked()) {
                if (thread.instructionPointer == nullptr || thread.tid == 0) {
                    everyoneSomewhere = false;
                }
            }
            check(everyoneSomewhere, "with a real address and a real thread id each");

            // A region that covers a parked thread's instruction pointer has
            // to be refused; that refusal is the reason for asking. The test
            // does not write anything here, and only asks whether the policy
            // would allow the write.
            if (!quiescer.parked().empty()) {
                const void* occupied = quiescer.parked().front().instructionPointer;
                check(runtime_agent::WriteRegion{occupied, 1}.contains(occupied),
                      "a region containing an address says so");
            }
        }

        // The lease is gone, so the parked threads are running again.
        std::string second;
        runtime_agent::StopTheWorldQuiescer again;
        auto secondLease = again.acquire(
            runtime_agent::WriteRegion{reinterpret_cast<void*>(&quietCorner), 16}, second);
        check(secondLease != nullptr,
              second.empty() ? "releasing lets them go, so they can be stopped again"
                             : second.c_str());
        check(again.parked().size() == workers, "and all of them arrive the second time");
        secondLease.reset();

        keepSpinning.store(false, std::memory_order_release);
        for (std::thread& thread : threads) {
            thread.join();
        }
    }

    std::printf("a thread with its instruction pointer in the bytes about to change\n");
    {
        settle();
        // The region is the whole function that contains the thread's loop,
        // not one address where the thread was once. A thread in a loop is at
        // a different instruction from one moment to the next, so a test that
        // asked about the eight bytes where the thread happened to be would
        // pass only when it was lucky.
        keepTight.store(true, std::memory_order_release);
        tight.store(0, std::memory_order_release);
        std::thread worker(&tightSpin);
        (void)started(tight, 1, "the tight spinner");

        const runtime_agent::WriteRegion body{reinterpret_cast<void*>(&tightSpin), 256};

        // The test first establishes that a thread really is in this range, so
        // the refusal below is known to be about that thread and not about an
        // empty claim.
        std::string error;
        runtime_agent::StopTheWorldQuiescer locating;
        auto found = locating.acquire(
            runtime_agent::WriteRegion{reinterpret_cast<void*>(&quietCorner), 16}, error);
        check(found != nullptr, "the worker stopped so its position could be read");
        const bool insideBody = !locating.parked().empty()
            && body.contains(locating.parked().front().instructionPointer);
        found.reset();
        check(insideBody, "and its instruction pointer is inside the function with the loop");

        if (insideBody) {
            runtime_agent::StopTheWorldQuiescer refusing;
            std::string refusal;
            auto denied = refusing.acquire(body, refusal);
            check(denied == nullptr, "writing that function's bytes is refused");
            check(refusal.find("instruction pointer inside") != std::string::npos,
                  refusal.empty() ? "with a reason" : refusal.c_str());
            check(refusal.find("thread ") != std::string::npos,
                  "with the thread that is executing there in the refusal");
        }

        keepTight.store(false, std::memory_order_release);
        worker.join();
    }

    std::printf("a thread that has called out of the range is not seen in it\n");
    {
        settle();
        // This case tests the policy's limitation. This thread's return
        // address is inside the yielding spinner and its instruction pointer
        // is in the C library, so a region that covers the spinner does not
        // refuse.
        keepSpinning.store(true, std::memory_order_release);
        spinning.store(0, std::memory_order_release);
        std::thread worker(&spin);
        (void)started(spinning, 1, "the spinner");

        std::string error;
        runtime_agent::StopTheWorldQuiescer quiescer;
        auto lease = quiescer.acquire(
            runtime_agent::WriteRegion{reinterpret_cast<void*>(&spin), 256}, error);
        check(lease != nullptr,
              "a thread inside a call made from the range does not have its instruction pointer in the range");
        lease.reset();

        keepSpinning.store(false, std::memory_order_release);
        worker.join();
    }

    std::printf("what makes two readings of the thread list comparable\n");
    {
        settle();
        // A thread id is a number reused by the kernel, so the list is
        // compared by id and by the inode of the task's own directory. If that
        // inode were the same for every thread, the comparison would look at
        // the ids alone and could not tell a reused id from the same thread.
        //
        // The task's start time does not work as the second key: the kernel
        // reports it in clock ticks, and threads created one after another
        // here all report the same tick. So the inode is paired with the id.
        keepSpinning.store(true, std::memory_order_release);
        spinning.store(0, std::memory_order_release);
        std::thread first(&spin);
        (void)started(spinning, 1, "the spinner");
        std::thread second(&spin);
        (void)started(spinning, 2, "both spinners");

        std::vector<int> tids;
        std::string listing;
        check(runtime_agent::currentThreadIds(tids, listing), "the threads can be listed");

        std::vector<unsigned long long> inodes;
        for (const int tid : tids) {
            inodes.push_back(taskInodeOf(tid));
        }
        bool everyoneHasOne = !inodes.empty();
        for (const unsigned long long inode : inodes) {
            if (inode == 0) {
                everyoneHasOne = false;
            }
        }
        check(everyoneHasOne, "and each one has a task inode");

        bool allDistinct = true;
        for (std::size_t i = 0; i < inodes.size() && allDistinct; ++i) {
            for (std::size_t j = i + 1; j < inodes.size() && allDistinct; ++j) {
                allDistinct = inodes[i] != inodes[j];
            }
        }
        check(allDistinct, "and each thread has its own, so a reused id is still told apart");

        if (!tids.empty()) {
            check(taskInodeOf(tids.front()) == inodes.front(),
                  "and the same thread reads the same both times");
        }

        keepSpinning.store(false, std::memory_order_release);
        first.join();
        second.join();
    }

    std::printf("a thread that blocks the signal\n");
    {
        settle();
        // The policy does not send a signal here. A signal queued to a thread
        // that blocks it waits there until the thread unblocks it, and every
        // attempt would add another queued signal against a limit shared by
        // this user's other processes.
        keepBlocking.store(true, std::memory_order_release);
        blocking.store(0, std::memory_order_release);
        std::thread worker(&blockAndWait);
        (void)started(blocking, 1, "the thread with the parking signal blocked");

        std::vector<int> tids;
        std::string listing;
        (void)runtime_agent::currentThreadIds(tids, listing);

        runtime_agent::StopTheWorldQuiescer quiescer;
        std::string refusal;
        auto denied = quiescer.acquire(
            runtime_agent::WriteRegion{reinterpret_cast<void*>(&quietCorner), 16}, refusal);
        check(denied == nullptr, "is refused");
        check(refusal.find("has this signal blocked") != std::string::npos,
              refusal.empty() ? "with a reason" : refusal.c_str());

        // The refusal also left every thread's signal queue empty, because the
        // policy refuses before it sends and does not time out afterwards.
        bool anythingQueued = false;
        for (const int tid : tids) {
            if (signalIsQueued(tid, SIGRTMIN + 3)) {
                anythingQueued = true;
            }
        }
        check(!anythingQueued, "with every queue empty");

        keepBlocking.store(false, std::memory_order_release);
        worker.join();
    }

    std::printf("a deadline that expires, and the state it leaves\n");
    {
        settle();
        // The threads would arrive given any time at all, and the deadline
        // gives them zero time. The test checks the giving up and the state
        // left after it, not the waiting.
        constexpr int workers = 8;
        keepSpinning.store(true, std::memory_order_release);
        spinning.store(0, std::memory_order_release);
        std::vector<std::thread> threads;
        threads.reserve(workers);
        for (int i = 0; i < workers; ++i) {
            threads.emplace_back(&spin);
        }
        (void)started(spinning, workers, "four spinning threads");

        // The test observes the timeout and does not assume it. A zero
        // deadline times out unless every thread arrives between the last
        // signal being sent and the first look at the clock, a window of a few
        // microseconds, so several attempts are allowed and a scheduler that
        // manages it once does not fail this test.
        bool sawTimeout = false;
        std::string refusal;
        for (int attempt = 0; attempt < 50 && !sawTimeout; ++attempt) {
            runtime_agent::StopTheWorldQuiescer impatient(0, std::chrono::milliseconds{0});
            std::string why;
            auto denied = impatient.acquire(
                runtime_agent::WriteRegion{reinterpret_cast<void*>(&quietCorner), 16}, why);
            if (denied == nullptr && why.find("before the deadline") != std::string::npos) {
                sawTimeout = true;
                refusal = why;
            }
        }
        check(sawTimeout, sawTimeout ? refusal.c_str()
                                     : "an attempt with a zero deadline did not give up");

        // The mechanism still works afterwards. An abandoned stop leaves its
        // signals queued, and the next one refuses while they are still there
        // and succeeds once they have drained, so a timeout costs a delay and
        // not the ability to stop anything again.
        bool recovered = false;
        std::string lastWhy;
        for (int attempt = 0; attempt < 500 && !recovered; ++attempt) {
            runtime_agent::StopTheWorldQuiescer quiescer;
            std::string why;
            auto lease = quiescer.acquire(
                runtime_agent::WriteRegion{reinterpret_cast<void*>(&quietCorner), 16}, why);
            if (lease != nullptr) {
                recovered = quiescer.parked().size() == workers;
                lease.reset();
            } else {
                lastWhy = why;
                std::this_thread::yield();
            }
        }
        check(recovered, recovered
                  ? "and a later stop accounts for every thread again"
                  : (lastWhy.empty() ? "the mechanism never recovered" : lastWhy.c_str()));

        keepSpinning.store(false, std::memory_order_release);
        for (std::thread& thread : threads) {
            thread.join();
        }
    }

    std::printf("two stops at once\n");
    {
        settle();
        // The policy runs one stop at a time. A second stop would advance the
        // generation and reset the counters under the first, and the first
        // stop's handlers would then be counted by a stop that did not send
        // them.
        keepSpinning.store(true, std::memory_order_release);
        spinning.store(0, std::memory_order_release);
        std::thread worker(&spin);
        (void)started(spinning, 1, "the spinner");

        runtime_agent::StopTheWorldQuiescer first;
        std::string error;
        auto held = first.acquire(
            runtime_agent::WriteRegion{reinterpret_cast<void*>(&quietCorner), 16}, error);
        check(held != nullptr, error.empty() ? "the first stop holds" : error.c_str());

        runtime_agent::StopTheWorldQuiescer second;
        std::string refusal;
        auto denied = second.acquire(
            runtime_agent::WriteRegion{reinterpret_cast<void*>(&quietCorner), 16}, refusal);
        check(denied == nullptr, "and a second while it is held is refused");
        check(refusal.find("already arranged") != std::string::npos,
              refusal.empty() ? "with a reason" : refusal.c_str());

        held.reset();

        // The refusal was caused by the first stop still holding, and the
        // first stop did not break anything: once it is released, a stop works
        // again.
        runtime_agent::StopTheWorldQuiescer third;
        std::string after;
        auto again = third.acquire(
            runtime_agent::WriteRegion{reinterpret_cast<void*>(&quietCorner), 16}, after);
        check(again != nullptr, after.empty() ? "and the next one after it succeeds"
                                              : after.c_str());
        check(third.parked().size() == 1, "accounting for the worker again");
        again.reset();

        keepSpinning.store(false, std::memory_order_release);
        worker.join();
    }

    std::printf("a second policy asking for a different signal\n");
    {
        settle();
        // One handler is installed for the life of the process, because a
        // signal sent earlier can still arrive. A second instance configured
        // with another signal would send a signal that does not have a
        // handler, and an unhandled real-time signal ends the process.
        runtime_agent::StopTheWorldQuiescer other(SIGRTMIN + 4);
        std::string refusal;
        auto denied = other.acquire(
            runtime_agent::WriteRegion{reinterpret_cast<void*>(&quietCorner), 16}, refusal);
        check(denied == nullptr, "is refused instead of sending an unhandled signal");
        check(refusal.find("already parks threads with signal") != std::string::npos,
              refusal.empty() ? "with a reason" : refusal.c_str());
    }

    std::printf("without being told which bytes\n");
    {
        settle();
        runtime_agent::StopTheWorldQuiescer quiescer;
        std::string error;
        auto lease = quiescer.acquire(runtime_agent::WriteRegion{}, error);
        check(lease == nullptr, "a policy that checks a region refuses to be asked without one");
    }

    std::printf("something installed over the parking handler\n");
    {
        settle();
        // This case runs last, because it leaves the signal going to somebody
        // else's handler and the policy refusing from then on. That refusal is
        // correct, and the test does not have a way to put the parking handler
        // back.
        struct sigaction intruder {};
        intruder.sa_handler = [](int) {};
        ::sigemptyset(&intruder.sa_mask);
        (void)::sigaction(SIGRTMIN + 3, &intruder, nullptr);

        runtime_agent::StopTheWorldQuiescer quiescer;
        std::string refusal;
        auto denied = quiescer.acquire(
            runtime_agent::WriteRegion{reinterpret_cast<void*>(&quietCorner), 16}, refusal);
        check(denied == nullptr, "is refused instead of signalling into it");
        check(refusal.find("installed over the parking handler") != std::string::npos,
              refusal.empty() ? "with a reason" : refusal.c_str());
    }

    std::printf("%s\n",
                failures == 0 ? "all thread accounting checks passed"
                              : "thread accounting checks failed");
    return failures == 0 ? 0 : 1;
}
