#include "agent/stop_the_world.h"

#include "agent/errno_text.h"

#include <atomic>
#include <cerrno>
#include <cstring>
#include <ctime>

#include <fcntl.h>
#include <signal.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

namespace runtime_agent {
namespace {

// The handler touches only atomics of these types, and these assertions check
// that each type is lock-free: an atomic implemented with a lock could block
// the handler on that lock, and preventing such a deadlock is the purpose of
// this code.
static_assert(std::atomic<int>::is_always_lock_free);
static_assert(std::atomic<unsigned>::is_always_lock_free);
static_assert(std::atomic<const void*>::is_always_lock_free);

constexpr std::size_t maxParked = 1024;

// Each stop takes the next number from generation and sends it with its
// signals.
//
// A signal sent to a thread that has not accepted it stays pending, and it
// arrives when that thread next becomes interruptible. That can be long after
// its stop was abandoned. Every handler compares the number in its signal
// (si_value) with the number of the active stop (activeGeneration), so a late
// signal is not counted and does not park its thread.
std::atomic<unsigned> generation{0};
std::atomic<unsigned> arrivals{0};
// inside counts the handlers that are executing: a handler increments it
// before anything else it does and decrements it on every way out.
//
// A stop waits for this count to reach zero. Waiting for every signal it sent
// to arrive could wait forever, because a signal sent to a thread that has it
// blocked stays pending until the thread unblocks it, and the thread may never
// do that. A handler that is running finishes once its stop releases it.
std::atomic<unsigned> inside{0};
std::atomic<bool> released{true};

// These two variables hold separate facts, and one flag could not hold both.
//
// controllerBusy is true while a stop owns the counters, slots and flags in
// this file, and it stays true until every handler from that stop has left. activeGeneration holds the
// number of the active stop, and a handler belongs to a stop only when its
// signal has that number in si_value. A finishing stop clears activeGeneration
// first, so a signal delivered from then on is recognised as late and returns
// without counting itself or recording a slot.
//
// If one flag held both facts, clearing it to turn away late signals would
// also let the next stop take ownership, and an old handler that was between
// its check and its arrival could then count itself into the new stop's
// counters.
std::atomic<bool> controllerBusy{false};
std::atomic<unsigned> activeGeneration{0};

// One slot per parked thread, and only that thread writes its slot.
std::atomic<const void*> parkedAt[maxParked];
std::atomic<int> parkedTid[maxParked];
std::atomic<unsigned> nextSlot{0};

int currentTid() noexcept
{
    return static_cast<int>(::syscall(SYS_gettid));
}

// The handler runs on a thread that is doing arbitrary work. It does not
// allocate, take a lock, or call anything that might do either. Even yielding
// is a direct system call, because std::this_thread::yield is not documented
// as safe to call in a signal handler.
void parkHandler(int signalNumber, siginfo_t* info, void* contextPointer)
{
    // Counted first, before anything is decided, so a controller that waits
    // for handlers to leave does not miss one that has arrived and has not yet
    // been recognised.
    inside.fetch_add(1, std::memory_order_acq_rel);

    // The number of the stop that sent this signal. The sender put it into
    // si_value when it queued the signal.
    const unsigned mine = info != nullptr
        ? static_cast<unsigned>(info->si_value.sival_int)
        : 0U;
    const unsigned active = activeGeneration.load(std::memory_order_acquire);
    if (active == 0U || mine != active) {
        // A signal left over from a stop that has finished. The stop that sent
        // it is over and does not count it.
        (void)signalNumber;
        inside.fetch_sub(1, std::memory_order_acq_rel);
        return;
    }

    const void* at = nullptr;
    if (contextPointer != nullptr) {
        auto* context = static_cast<ucontext_t*>(contextPointer);
#if defined(__x86_64__)
        at = reinterpret_cast<const void*>(context->uc_mcontext.gregs[REG_RIP]);
#endif
    }

    const unsigned slot = nextSlot.fetch_add(1, std::memory_order_relaxed);
    if (slot < maxParked) {
        parkedAt[slot].store(at, std::memory_order_relaxed);
        parkedTid[slot].store(currentTid(), std::memory_order_relaxed);
    }

    arrivals.fetch_add(1, std::memory_order_release);

    while (!released.load(std::memory_order_acquire)) {
        (void)::syscall(SYS_sched_yield);
    }

    inside.fetch_sub(1, std::memory_order_acq_rel);
}

// A thread's id, paired with a number that stays the same for as long as the
// thread exists.
//
// The kernel reuses thread ids. A thread that starts after another exits can
// be given the exiting thread's id, and a comparison of two lists by id alone
// would then report the same threads when the lists describe different ones.
//
// The number paired with the id is the inode of the task's directory under
// /proc. Two tasks alive at the same time do not share one, and the kernel
// hands it out from a counter and not from the id, so a reused id comes back
// with a different inode. getdents64 returns the inode with each entry, so
// pairing it with the id does not need another read.
//
// A task's start time would not work in place of the inode: the kernel
// reports it in clock ticks, so threads created within the same tick have the
// same start time.
struct ThreadIdentity {
    int tid = 0;
    unsigned long long inode = 0;
};

// Reads the ids of this process's threads into the caller's array.
//
// It uses system calls only, because it runs while other threads are parked,
// and a parked thread may hold the allocator's lock: opendir allocates its DIR
// with malloc, and closedir frees it.
bool readThreadIds(ThreadIdentity* into, std::size_t capacity, std::size_t& count,
                   int& failure) noexcept
{
    count = 0;
    failure = 0;
    const int directory = static_cast<int>(
        ::syscall(SYS_open, "/proc/self/task", O_RDONLY | O_DIRECTORY, 0));
    if (directory < 0) {
        failure = errno;
        return false;
    }

    // getdents64 returns records in this layout. The layout is documented
    // (getdents64(2)) and does not change.
    struct LinuxDirent64 {
        std::uint64_t inode;
        std::int64_t offset;
        unsigned short recordLength;
        unsigned char type;
        char name[1];
    };

    alignas(8) char buffer[8192];
    bool ok = true;
    for (;;) {
        const long got = ::syscall(SYS_getdents64, directory, buffer, sizeof(buffer));
        if (got < 0) {
            failure = errno;
            ok = false;
            break;
        }
        if (got == 0) {
            break;
        }
        for (long offset = 0; offset < got;) {
            auto* entry = reinterpret_cast<LinuxDirent64*>(buffer + offset);
            offset += entry->recordLength;
            if (entry->name[0] == '.') {
                continue;
            }
            int value = 0;
            for (const char* digit = entry->name; *digit >= '0' && *digit <= '9'; ++digit) {
                value = value * 10 + (*digit - '0');
            }
            if (count < capacity) {
                into[count].tid = value;
                into[count].inode = entry->inode;
            }
            ++count;
        }
    }
    (void)::syscall(SYS_close, directory);
    return ok && count <= capacity;
}

// Reads from /proc/self/task/<tid>/status whether a thread blocks this signal
// now, and whether one is already pending in its queue.
//
// The blocked state matters because a signal queued to a thread that blocks it
// stays queued until the thread unblocks it, and the thread may never do that.
// The stop then times out, and every retry queues another signal against
// RLIMIT_SIGPENDING, a limit shared by all of this user's processes.
//
// The pending state matters for the same limit. A stop that timed out leaves
// its signals queued on the threads that did not take them, and each of those
// signals uses a queue entry until it is delivered. Sending more before they
// are delivered would let a few timeouts use up the limit, and then every
// attempt to queue a signal fails.
//
// The file is read with ordinary file calls. That is safe here because the
// question is asked before any signal is sent, so every thread is running.
bool readSignalState(const int tid, const int signalNumber, bool& blocked,
                     bool& pending) noexcept
{
    blocked = false;
    pending = false;

    char path[64] = {};
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/status", tid);
    std::FILE* status = std::fopen(path, "re");
    if (status == nullptr) {
        // The thread exited between the listing and this read. The second
        // reading of the list detects that, and a thread that has exited does
        // not hold a queued signal. Any other failure leaves the masks
        // unknown, so the function returns false instead of guessing them.
        return errno == ENOENT || errno == ESRCH;
    }

    const unsigned long long bit = 1ULL << (signalNumber - 1);
    char line[256];
    bool sawBlocked = false;
    bool sawPending = false;
    while (std::fgets(line, sizeof(line), status) != nullptr) {
        unsigned long long mask = 0;
        if (std::sscanf(line, "SigBlk: %llx", &mask) == 1) {
            blocked = (mask & bit) != 0ULL;
            sawBlocked = true;
        } else if (std::sscanf(line, "SigPnd: %llx", &mask) == 1) {
            pending = (mask & bit) != 0ULL;
            sawPending = true;
        }
        if (sawBlocked && sawPending) {
            break;
        }
    }
    (void)std::fclose(status);
    return sawBlocked && sawPending;
}

// The threads signalled by a stop that then gave up.
//
// Each of those signals stays queued until its thread becomes interruptible
// and the handler recognises the signal as belonging to a stop that has
// finished. Until then the signal uses a queue entry, so the next stop checks
// whether these signals have been delivered before it sends more.
std::atomic<int> outstanding[maxParked];
std::atomic<unsigned> outstandingCount{0};

void rememberOutstanding(const int* tids, const unsigned count) noexcept
{
    const unsigned kept = count < maxParked ? count : maxParked;
    for (unsigned i = 0; i < kept; ++i) {
        outstanding[i].store(tids[i], std::memory_order_relaxed);
    }
    outstandingCount.store(kept, std::memory_order_release);
}

bool sameThreads(const ThreadIdentity* a, std::size_t aCount,
                 const ThreadIdentity* b, std::size_t bCount) noexcept
{
    if (aCount != bCount) {
        return false;
    }
    // The lists are compared by membership and not by order, because the
    // kernel lists the threads in an unspecified order. The id and the inode
    // both have to match: when one thread exits and another is given its id,
    // the count and the id stay the same, but the new thread is a task that
    // was not signalled by this stop.
    for (std::size_t i = 0; i < aCount; ++i) {
        bool found = false;
        for (std::size_t j = 0; j < bCount && !found; ++j) {
            found = a[i].tid == b[j].tid && a[i].inode == b[j].inode;
        }
        if (!found) {
            return false;
        }
    }
    return true;
}

class ParkedLease final : public QuiescenceLease {
public:
    ~ParkedLease() override
    {
        // Lets the parked handlers leave, and clears activeGeneration, so a
        // signal delivered from here on is recognised as late and returns
        // without parking.
        released.store(true, std::memory_order_release);
        activeGeneration.store(0U, std::memory_order_release);

        // Then waits for the handlers that are running, and only for those. A
        // signal sent to a thread that has it blocked stays pending until the
        // thread unblocks it, and the thread may never do that, so waiting for
        // every sent signal to arrive could wait forever.
        while (inside.load(std::memory_order_acquire) != 0U) {
            (void)::syscall(SYS_sched_yield);
        }

        // Only now may another stop begin. Until every handler from this stop
        // has left, the next stop could count one of them.
        controllerBusy.store(false, std::memory_order_release);
    }
};

} // namespace

bool currentThreadIds(std::vector<int>& tids, std::string& error)
{
    // The storage is on the stack. The static arrays in acquire are safe
    // because one stop at a time owns them, and this public function has no
    // such guard: two callers would share one buffer, and the code would not
    // prevent that. The function fills a vector anyway, so static storage
    // would not save anything here.
    ThreadIdentity storage[maxParked + 1];
    std::size_t count = 0;
    int failure = 0;
    if (!readThreadIds(storage, maxParked + 1, count, failure)) {
        error = std::string("could not read this process's thread list: ")
            + errnoText(failure);
        return false;
    }
    tids.clear();
    tids.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        tids.push_back(storage[i].tid);
    }
    return true;
}

StopTheWorldQuiescer::StopTheWorldQuiescer(const int signalNumber,
                                           const std::chrono::milliseconds deadline) noexcept
    : m_signal(signalNumber != 0 ? signalNumber : SIGRTMIN + 3)
    , m_deadline(deadline)
{
}

std::unique_ptr<QuiescenceLease> StopTheWorldQuiescer::acquire(const WriteRegion& region,
                                                               std::string& error)
{
    m_parked.clear();

    if (region.start == nullptr || region.bytes == 0) {
        error = "this policy checks each thread's instruction pointer against the bytes about to change, "
                "so it needs those bytes";
        return nullptr;
    }

    bool expected = false;
    if (!controllerBusy.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        error = "another stop is already arranged; this policy handles one at a time";
        return nullptr;
    }

    // The handler stays installed for the life of the process, so a signal that
    // arrives after its stop was abandoned finds a handler that recognises it
    // as late and returns. Restoring the old disposition while a signal may
    // still be pending would let the default action run, and the default
    // action of a real-time signal ends the process.
    //
    // installedFor holds the number of the signal that has the parking handler
    // installed, so a second instance that asks for a different signal is
    // refused instead of sending a signal without a handler. A real-time
    // signal without a handler ends the process, so a mistake here would end
    // the process that the quiescer was meant to protect.
    static std::atomic<int> installedFor{0};
    const int already = installedFor.load(std::memory_order_acquire);
    if (already != 0 && already != m_signal) {
        controllerBusy.store(false, std::memory_order_release);
        error = "this process already parks threads with signal " + std::to_string(already)
            + ", and one handler is installed for the life of the process because a signal "
              "sent earlier can still arrive. Use that signal, or leave the signal unset";
        return nullptr;
    }
    if (already == 0) {
        // The handler is installed in one sigaction call, and the call returns
        // exactly the handler it displaced. Asking first and installing
        // afterwards would leave a gap: another thread could register the
        // application's own handler in between, and the install would then
        // overwrite that handler after having been told that the signal was
        // free.
        struct sigaction parking {};
        parking.sa_sigaction = &parkHandler;
        parking.sa_flags = SA_SIGINFO | SA_RESTART;
        ::sigfillset(&parking.sa_mask);

        struct sigaction displaced {};
        if (::sigaction(m_signal, &parking, &displaced) != 0) {
            const int failure = errno;
            controllerBusy.store(false, std::memory_order_release);
            error = std::string("could not install the parking handler: ")
                + errnoText(failure);
            return nullptr;
        }

        const bool wasTaken = ((displaced.sa_flags & SA_SIGINFO) != 0
                               && displaced.sa_sigaction != nullptr)
            || ((displaced.sa_flags & SA_SIGINFO) == 0
                && displaced.sa_handler != SIG_DFL);
        if (wasTaken) {
            // Puts back the displaced handler, then refuses. Parking takes a
            // signal for the life of the process, so taking a signal used by
            // the application would replace the application's handling of it
            // for good.
            //
            // This repairs the displacement after it happened, because
            // sigaction does not have a form that installs a handler only when
            // the signal is unused, so the parking handler is already in place
            // when its predecessor becomes known. stop_the_world.h explains why
            // the code that embeds the quiescer has to reserve the signal.
            const bool restored = ::sigaction(m_signal, &displaced, nullptr) == 0;
            controllerBusy.store(false, std::memory_order_release);
            error = "this process already does something with signal "
                + std::to_string(m_signal)
                + ", and parking threads takes that signal for good, so installing here "
                  "would replace the existing handler without a warning. Choose an unused signal";
            if (!restored) {
                error += ". The previous handler could not be restored either, so this signal now "
                         "reaches a parking handler that is not used by any later stop";
            }
            return nullptr;
        }

        installedFor.store(m_signal, std::memory_order_release);
    }

    // Everything needed while threads are stopped is allocated before any
    // thread stops. A parked thread may hold the allocator's lock, so
    // allocating after that would wait for a thread that is waiting for this
    // one, a deadlock.
    m_parked.reserve(maxParked);
    static ThreadIdentity before[maxParked + 1];
    static ThreadIdentity after[maxParked + 1];
    static int signalled[maxParked];
    std::size_t beforeCount = 0;
    std::size_t afterCount = 0;
    int failure = 0;

    auto giveUp = [&](std::string why) -> std::unique_ptr<QuiescenceLease> {
        released.store(true, std::memory_order_release);
        activeGeneration.store(0U, std::memory_order_release);
        while (inside.load(std::memory_order_acquire) != 0U) {
            (void)::syscall(SYS_sched_yield);
        }
        controllerBusy.store(false, std::memory_order_release);
        error = std::move(why);
        return nullptr;
    };

    // First checks the signals abandoned by an earlier stop, before adding to
    // them. Those signals stay queued until their threads take them.
    const unsigned stillOut = outstandingCount.load(std::memory_order_acquire);
    for (unsigned i = 0; i < stillOut; ++i) {
        const int tid = outstanding[i].load(std::memory_order_relaxed);
        bool blocked = false;
        bool pending = false;
        if (!readSignalState(tid, m_signal, blocked, pending)) {
            return giveUp("a stop was abandoned with a signal queued to thread "
                          + std::to_string(tid)
                          + ", and whether it has been taken since cannot be read, so "
                            "sending more would be adding to a queue of unknown depth");
        }
        if (pending) {
            return giveUp("a stop was abandoned with a signal queued to thread "
                          + std::to_string(tid)
                          + ", and it is still there. Sending another would spend a second "
                            "entry against a limit this user's other processes share, and "
                            "every retry would spend one more. It drains when that thread "
                            "next takes a signal");
        }
    }
    outstandingCount.store(0, std::memory_order_release);

    if (!readThreadIds(before, maxParked + 1, beforeCount, failure)) {
        return giveUp(std::string("could not read this process's threads: ")
                      + errnoText(failure));
    }

    const int self = currentTid();
    unsigned others = 0;
    for (std::size_t i = 0; i < beforeCount; ++i) {
        if (before[i].tid != self) {
            ++others;
        }
    }
    if (beforeCount > maxParked) {
        return giveUp("this process has more threads than this policy can account for");
    }

    // This runs before a generation exists, so a refusal here does not leave
    // any state behind.
    for (std::size_t i = 0; i < beforeCount; ++i) {
        if (before[i].tid == self) {
            continue;
        }
        bool blocked = false;
        bool pending = false;
        if (!readSignalState(before[i].tid, m_signal, blocked, pending)) {
            return giveUp("could not read what thread " + std::to_string(before[i].tid)
                          + " does with this signal, so whether it would ever arrive is "
                            "unknown");
        }
        if (blocked) {
            return giveUp("thread " + std::to_string(before[i].tid)
                          + " has this signal blocked, so one sent to it would sit in the "
                            "queue until that thread unblocks it. Sending anyway would time "
                            "out and leave it queued, and every retry would add another "
                            "against a limit this user's other processes share");
        }
    }

    // The handler is installed once, and the process keeps running. Other code
    // may have installed its own handler over it since, and a signal sent then
    // would reach that handler.
    struct sigaction current {};
    if (::sigaction(m_signal, nullptr, &current) != 0) {
        const int why = errno;
        return giveUp(std::string("the current handler of this signal could not be read: ")
                      + errnoText(why));
    }
    if ((current.sa_flags & SA_SIGINFO) == 0 || current.sa_sigaction != &parkHandler) {
        return giveUp("something has installed over the parking handler since it was "
                      "claimed, so sending this signal would reach that instead");
    }

    const unsigned mine = generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    arrivals.store(0, std::memory_order_relaxed);
    nextSlot.store(0, std::memory_order_relaxed);
    released.store(false, std::memory_order_release);
    // Published last, so a handler can belong to this stop only after
    // everything read by the handler is in place.
    activeGeneration.store(mine, std::memory_order_release);

    auto lease = std::make_unique<ParkedLease>();

    const int pid = ::getpid();
    // rt_tgsigqueueinfo takes the whole siginfo structure. si_code has to be
    // SI_QUEUE (queued by a process), or the kernel refuses the signal.
    siginfo_t carried{};
    carried.si_signo = m_signal;
    carried.si_code = SI_QUEUE;
    carried.si_pid = pid;
    carried.si_uid = static_cast<uid_t>(::getuid());
    carried.si_value.sival_int = static_cast<int>(mine);
    // The signals are counted as they are sent, because the lease waits for
    // exactly the threads that were sent one. Abandoning the stop while it
    // expects a thread that was not signalled would wait for a departure that
    // does not happen.
    unsigned sent = 0;
    for (std::size_t i = 0; i < beforeCount; ++i) {
        if (before[i].tid == self) {
            continue;
        }
        // The signal is queued with the stop's number, so a handler can tell a
        // signal meant for this stop from one left over from an earlier stop.
        if (::syscall(SYS_rt_tgsigqueueinfo, pid, before[i].tid, m_signal, &carried) != 0) {
            if (errno == ESRCH) {
                // The thread exited between reading the list and signalling it.
                // The list is read again below, and the comparison of the two
                // readings handles that case.
                continue;
            }
            rememberOutstanding(signalled, sent);
            lease.reset();
            error = "a thread could not be signalled, so its instruction pointer "
                    "could not be read";
            return nullptr;
        }
        signalled[sent] = before[i].tid;
        ++sent;
    }
    others = sent;

    // The deadline is computed before the wait, and the clock is read with the
    // system call directly. The first call to an ordinary clock function can
    // need the loader, and by this point threads are parked and one of them may
    // hold the loader's lock.
    struct timespec deadline {};
    if (::syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &deadline) != 0) {
        rememberOutstanding(signalled, sent);
        lease.reset();
        error = "the clock could not be read, so there is no way to give up on threads that "
                "never arrive";
        return nullptr;
    }
    deadline.tv_sec += m_deadline.count() / 1000;
    deadline.tv_nsec += (m_deadline.count() % 1000) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec += 1;
        deadline.tv_nsec -= 1000000000L;
    }

    while (arrivals.load(std::memory_order_acquire) < others) {
        struct timespec now {};
        const bool told =
            ::syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &now) == 0;
        const bool passed = !told
            || now.tv_sec > deadline.tv_sec
            || (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec);
        if (passed) {
            // A thread that did not arrive still has this signal queued, and the
            // next stop checks for it before sending more.
            rememberOutstanding(signalled, sent);
            // Destroying the lease releases the threads that did arrive and
            // waits for them to leave, so the abandoned stop does not overlap
            // the next one.
            lease.reset();
            error = told
                ? "not every thread stopped before the deadline. A thread inside a blocking "
                  "call arrives when the call returns, and one that never returns never "
                  "arrives"
                : "the clock stopped answering while waiting for threads to stop";
            return nullptr;
        }
        (void)::syscall(SYS_sched_yield);
    }

    // From here on the lease exists, and only its destruction may clear this
    // stop's state. Calling giveUp as well would write into the state of a stop
    // that started in the meantime.
    if (!readThreadIds(after, maxParked + 1, afterCount, failure)) {
        lease.reset();
        error = std::string("could not read this process's threads: ")
            + errnoText(failure);
        return nullptr;
    }
    if (!sameThreads(before, beforeCount, after, afterCount)) {
        lease.reset();
        error = "the threads changed while this was stopping them, so the instruction pointer "
                "of at least one thread was not read";
        return nullptr;
    }

    const unsigned recorded = nextSlot.load(std::memory_order_relaxed);
    if (recorded != others) {
        lease.reset();
        error = "a different number of threads reported in than were asked";
        return nullptr;
    }
    for (unsigned i = 0; i < recorded; ++i) {
        m_parked.push_back(ParkedThread{parkedTid[i].load(std::memory_order_relaxed),
                                        parkedAt[i].load(std::memory_order_relaxed)});
    }

    for (const ParkedThread& thread : m_parked) {
        if (region.contains(thread.instructionPointer)) {
            const int standing = thread.tid;
            lease.reset();
            error = "thread " + std::to_string(standing)
                + " has its instruction pointer inside the bytes about to change, so writing them would "
                  "change the instruction it is about to execute";
            return nullptr;
        }
    }

    return lease;
}

} // namespace runtime_agent
