#include "agent/spin_drain.h"

#include "agent/page_span.h"
#include "agent/prologue_relocation.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <map>
#include <sstream>
#include <thread>

#include <dirent.h>
#include <fcntl.h>
#include <linux/membarrier.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace runtime_agent {
namespace {

// A self-jump: jmp rel8 with a displacement of -2.
constexpr std::uint16_t spinWord = 0xFEEBU;

// One two-byte store. Atomic on x86-64 for any address whose two bytes share a
// cache line, which usableAt checks; written in assembly because the address
// need not be two-byte aligned.
void storeHead(void* address, const std::uint16_t word) noexcept
{
    asm volatile("movw %w1, (%0)" : : "r"(address), "r"(word) : "memory");
}


std::string readSmall(const std::string& path, bool& exists)
{
    exists = false;
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return {};
    }
    exists = true;
    char buffer[512];
    const ssize_t got = ::read(fd, buffer, sizeof buffer - 1);
    ::close(fd);
    return got > 0 ? std::string(buffer, static_cast<std::size_t>(got)) : std::string();
}

std::vector<int> threadIds()
{
    std::vector<int> tids;
    DIR* directory = ::opendir("/proc/self/task");
    if (directory == nullptr) {
        return tids;
    }
    while (const dirent* entry = ::readdir(directory)) {
        const int tid = std::atoi(entry->d_name);
        if (tid > 0) {
            tids.push_back(tid);
        }
    }
    ::closedir(directory);
    return tids;
}

// Nanoseconds this thread has spent on a processor, or -1 where it cannot be
// read.
long long runtimeOf(const int tid)
{
    bool exists = false;
    const std::string text =
        readSmall("/proc/self/task/" + std::to_string(tid) + "/schedstat", exists);
    if (!exists || text.empty()) {
        return -1;
    }
    return std::strtoll(text.c_str(), nullptr, 10);
}

enum class Seen { Outside, Unknown, Inside, Gone };

// Where a thread stands, from what the kernel reports without stopping it.
// "running" means it is on a processor now and its address is not reported.
// Otherwise the last field is the user address it will resume at: after the
// system call instruction for a thread in a system call, or where it stopped
// for one asleep outside a system call.
Seen standing(const int tid, const std::uintptr_t from, const std::uintptr_t to,
              std::string& state)
{
    bool exists = false;
    const std::string text =
        readSmall("/proc/self/task/" + std::to_string(tid) + "/syscall", exists);
    if (!exists) {
        state = "exited";
        return Seen::Gone;
    }
    if (text.rfind("running", 0) == 0 || text.empty()) {
        state = "running";
        return Seen::Unknown;
    }
    const std::size_t last = text.find_last_of(' ');
    if (last == std::string::npos) {
        state = "unreadable: " + text;
        return Seen::Unknown;
    }
    const std::uintptr_t pc = std::strtoull(text.c_str() + last + 1, nullptr, 16);
    std::ostringstream description;
    description << (text.rfind("-1", 0) == 0 ? "asleep" : "in system call")
                << " at 0x" << std::hex << pc;
    state = description.str();
    // The entry itself is outside: a thread there runs the spin next.
    return pc > from && pc < to ? Seen::Inside : Seen::Outside;
}

} // namespace

// Makes every processor running a thread of this process execute a
// serializing instruction, which is what the processor manuals require before
// another processor runs code that was modified. Registered once; where the
// kernel lacks the command the stores are still coherent, and only the
// instruction stream another processor already fetched can lag.
bool syncCores() noexcept
{
    static const bool registered =
        ::syscall(SYS_membarrier, MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE, 0, 0)
        == 0;
    if (!registered) {
        return false;
    }
    return ::syscall(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE, 0, 0) == 0;
}


SpinAndDrain::SpinAndDrain(const std::chrono::milliseconds deadline,
                           const std::chrono::microseconds runtimeThatClears) noexcept
    : m_deadline(deadline)
    , m_runtimeThatClears(runtimeThatClears)
{
}

std::unique_ptr<QuiescenceLease> SpinAndDrain::acquire(const WriteRegion&, std::string& error)
{
    error.clear();
    return std::make_unique<QuiescenceLease>();
}

bool SpinAndDrain::usableAt(const void* address, const std::size_t size, std::string& error)
{
    if (address == nullptr || size < 2) {
        error = "the write is shorter than the two-byte spin";
        return false;
    }
    if ((reinterpret_cast<std::uintptr_t>(address) & 63U) == 63U) {
        error = "the entry's first two bytes straddle a cache line, so storing the spin "
                "would not be one atomic store";
        return false;
    }
    DecodedInstruction first;
    std::string why;
    if (!decodeInstruction(static_cast<const std::uint8_t*>(address), 15, first, why)) {
        error = "the first instruction at the entry cannot be decoded: " + why;
        return false;
    }
    if (first.length < 2) {
        error = "the first instruction at the entry is one byte long, so a thread that has "
                "just executed it stands inside the two bytes the spin would occupy. A "
                "target whose callers all run on the patching thread can be written at a "
                "request boundary instead (declare it with the coverage manifest's caller "
                "domain), and a process whose threads all accept the stop signal can be "
                "stopped (StopTheWorldQuiescer)";
        return false;
    }
    return true;
}

TextWriteResult SpinAndDrain::write(void* address, const std::uint8_t* bytes,
                                    const std::size_t size)
{
    TextWriteResult result;
    m_undrained.clear();
    m_lastCleared = LastCleared{};
    m_refusal.clear();
    m_observed = 0;
    m_held = std::chrono::nanoseconds{0};
    m_drained = std::chrono::nanoseconds{0};
    if (bytes == nullptr || !usableAt(address, size, m_refusal)) {
        result.failedOperation = "spin-and-drain is not usable at this entry";
        return result;
    }

    const std::size_t page = pageSize();
    std::uintptr_t pageBegin = 0;
    std::size_t mappingSize = 0;
    if (page == 0
        || !pageSpan(reinterpret_cast<std::uintptr_t>(address), size, page, pageBegin,
                     mappingSize)) {
        result.failedOperation = "address range overflow";
        return result;
    }
    auto* mapping = reinterpret_cast<void*>(pageBegin);
    if (::mprotect(mapping, mappingSize, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        result.failedOperation = "mprotect(RWX)";
        result.failureErrno = errno;
        return result;
    }

    std::uint16_t original = 0;
    std::memcpy(&original, address, sizeof original);
    storeHead(address, spinWord);
    const auto spun = std::chrono::steady_clock::now();
    syncCores();

    const auto from = reinterpret_cast<std::uintptr_t>(address);
    const auto to = from + size;
    const int self = static_cast<int>(::syscall(SYS_gettid));
    std::map<int, long long> pending;
    for (const int tid : threadIds()) {
        if (tid != self) {
            pending.emplace(tid, runtimeOf(tid));
        }
    }
    m_observed = pending.size();
    std::map<int, std::string> lastState;
    const auto deadline = std::chrono::steady_clock::now() + m_deadline;
    const long long clears = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 m_runtimeThatClears)
                                 .count();
    std::size_t sweeps = 0;
    for (;;) {
        ++sweeps;
        for (auto it = pending.begin(); it != pending.end();) {
            std::string state;
            const Seen seen = standing(it->first, from, to, state);
            const long long now = runtimeOf(it->first);
            const bool ran = it->second >= 0 && now >= 0 && now - it->second >= clears;
            if (seen == Seen::Gone || seen == Seen::Outside || ran) {
                // Threads clear in the order observed, so the last one kept
                // here is the one the drain waited for longest.
                const auto before = lastState.find(it->first);
                m_lastCleared = LastCleared{
                    it->first,
                    seen == Seen::Gone ? "exited" : seen == Seen::Outside ? "outside" : "ran",
                    before != lastState.end() ? before->second : std::string(),
                    state,
                    std::chrono::steady_clock::now() - spun,
                    sweeps};
                it = pending.erase(it);
                continue;
            }
            lastState[it->first] = state;
            ++it;
        }
        // A thread created since the spin was planted started outside the
        // range, and can only come in through the entry.
        if (pending.empty() || std::chrono::steady_clock::now() >= deadline) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::microseconds{200});
    }

    m_drained = std::chrono::steady_clock::now() - spun;
    if (!pending.empty()) {
        storeHead(address, original);
        m_held = std::chrono::steady_clock::now() - spun;
        syncCores();
        (void)::mprotect(mapping, mappingSize, PROT_READ | PROT_EXEC);
        std::ostringstream message;
        message << pending.size() << " of " << m_observed
                << " threads were not shown to be outside the bytes being written within "
                << m_deadline.count() << " ms:";
        for (const auto& [tid, runtime] : pending) {
            m_undrained.push_back(UndrainedThread{tid, lastState[tid]});
            message << " " << tid << " (" << lastState[tid] << ")";
        }
        message << ". The entry was put back as it was";
        m_refusal = message.str();
        result.failedOperation = "threads did not leave the bytes being written";
        return result;
    }

    // Nothing stands past the first two bytes, and arrivals spin before them.
    std::memcpy(static_cast<std::uint8_t*>(address) + 2, bytes + 2, size - 2);
    syncCores();
    std::uint16_t head = 0;
    std::memcpy(&head, bytes, sizeof head);
    storeHead(address, head);
    m_held = std::chrono::steady_clock::now() - spun;
    syncCores();
    __builtin___clear_cache(static_cast<char*>(address), static_cast<char*>(address) + size);

    if (::mprotect(mapping, mappingSize, PROT_READ | PROT_EXEC) != 0) {
        result.outcome = TextWriteOutcome::WrittenProtectionNotRestored;
        result.failedOperation = "mprotect(RX)";
        result.failureErrno = errno;
        return result;
    }
    result.outcome = TextWriteOutcome::Written;
    return result;
}

} // namespace runtime_agent
