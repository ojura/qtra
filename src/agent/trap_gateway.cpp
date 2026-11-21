#include "agent/trap_gateway.h"

#include "agent/elf_object.h"
#include "agent/page_span.h"
#include "agent/prologue_relocation.h"
#include "agent/spin_drain.h"

#include <array>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <mutex>
#include <new>

#include <sys/mman.h>
#include <ucontext.h>

namespace runtime_agent {
namespace {

constexpr std::uint8_t int3 = 0xCCU;
constexpr std::uint8_t endbr64[] = {0xF3U, 0x0FU, 0x1EU, 0xFAU};

// The gateways the handler knows. Read in the handler without a lock: a slot's
// entry is published last, after its selection, with release order, and never
// changes or goes away, because a thread may trap at an entry an instant
// before its byte is put back and still has to find where to resume.
struct Site {
    std::atomic<std::uintptr_t> entry{0};
    std::atomic<std::atomic<void*>*> selection{nullptr};
    std::atomic<void*> copy{nullptr};
    std::uint8_t savedByte = 0;
    std::size_t length = 0;
};
constexpr std::size_t maximumSites = 1024;
std::array<Site, maximumSites> sites;
std::atomic<std::size_t> siteCount{0};
std::atomic<std::uint64_t> taken{0};
std::mutex installing;

struct sigaction previous {};
bool handlerInstalled = false;

void onTrap(const int signal, siginfo_t* const info, void* const raw)
{
    auto* const context = static_cast<ucontext_t*>(raw);
    // INT3 reports the address after itself.
    const auto at = static_cast<std::uintptr_t>(context->uc_mcontext.gregs[REG_RIP]) - 1U;
    const std::size_t count = siteCount.load(std::memory_order_acquire);
    for (std::size_t index = 0; index < count; ++index) {
        if (sites[index].entry.load(std::memory_order_acquire) != at) {
            continue;
        }
        std::atomic<void*>* const selection = sites[index].selection.load(std::memory_order_acquire);
        context->uc_mcontext.gregs[REG_RIP] =
            static_cast<greg_t>(reinterpret_cast<std::uintptr_t>(selection->load(std::memory_order_acquire)));
        taken.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // Not ours: whoever handled SIGTRAP before, or what it would do by default.
    if ((previous.sa_flags & SA_SIGINFO) != 0 && previous.sa_sigaction != nullptr) {
        previous.sa_sigaction(signal, info, raw);
        return;
    }
    if (previous.sa_handler == SIG_IGN) {
        return;
    }
    if (previous.sa_handler != SIG_DFL && previous.sa_handler != nullptr) {
        previous.sa_handler(signal);
        return;
    }
    ::signal(SIGTRAP, SIG_DFL);
    ::raise(SIGTRAP);
}

bool ensureHandler(std::string& error)
{
    if (handlerInstalled) {
        return true;
    }
    struct sigaction action {};
    action.sa_sigaction = &onTrap;
    action.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&action.sa_mask);
    if (::sigaction(SIGTRAP, &action, &previous) != 0) {
        error = std::string("the SIGTRAP handler could not be installed: ") + std::strerror(errno);
        return false;
    }
    handlerInstalled = true;
    return true;
}

// Where the trap goes: past a landing pad, so an indirect call still lands on
// one, and the instruction there, which the copy moves.
bool trapSite(void* const entry, std::uint8_t*& at, DecodedInstruction& decoded, std::string& error)
{
    FunctionSymbol function;
    if (!functionAt(entry, function, error)) {
        return false;
    }
    auto* const bytes = static_cast<std::uint8_t*>(entry);
    const bool landingPad = function.size >= sizeof endbr64
        && std::memcmp(bytes, endbr64, sizeof endbr64) == 0;
    at = bytes + (landingPad ? sizeof endbr64 : 0U);
    const std::size_t left = function.size - static_cast<std::size_t>(at - bytes);
    std::string why;
    if (left == 0 || !decodeInstruction(at, left, decoded, why)) {
        error = "the first instruction cannot be read: " + why;
        return false;
    }
    if (*at == int3) {
        error = "the entry already begins with a trap";
        return false;
    }
    if (!decoded.movable || decoded.ripRelative || decoded.relativeBranch
        || decoded.transfersControl) {
        error = "the first instruction cannot be moved into the copy that runs the original "
                "(it is not an approved form, names an address as a distance from itself, "
                "or hands control on)";
        return false;
    }
    return true;
}

bool storeByte(std::uint8_t* const at, const std::uint8_t value, std::string& error)
{
    const std::size_t page = pageSize();
    const auto base = pageBase(reinterpret_cast<std::uintptr_t>(at), page);
    void* const mapping = reinterpret_cast<void*>(base);
    if (::mprotect(mapping, page, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        error = std::string("mprotect(RWX): ") + std::strerror(errno);
        return false;
    }
    // One byte in one store, which no thread can see half of.
    __atomic_store_n(at, value, __ATOMIC_SEQ_CST);
    const bool restored = ::mprotect(mapping, page, PROT_READ | PROT_EXEC) == 0;
    (void)syncCores();
    __builtin___clear_cache(reinterpret_cast<char*>(at), reinterpret_cast<char*>(at) + 1);
    if (!restored) {
        error = std::string("written, but mprotect(RX) failed: ") + std::strerror(errno);
        return false;
    }
    return true;
}

} // namespace

bool trapGatewayUsable(void* const entry, std::string& error)
{
    std::uint8_t* at = nullptr;
    DecodedInstruction decoded;
    return trapSite(entry, at, decoded, error);
}

bool installTrapGateway(void* const entry, TrapGateway& gateway, std::string& error)
{
    gateway = TrapGateway{};
    std::uint8_t* at = nullptr;
    DecodedInstruction decoded;
    if (!trapSite(entry, at, decoded, error)) {
        return false;
    }
    const std::lock_guard<std::mutex> held(installing);
    // A gateway put here before and removed keeps its copy and its word, and
    // the handler finds this entry by them, so a new install takes them again.
    for (std::size_t index = 0; index < siteCount.load(); ++index) {
        if (sites[index].entry.load() != reinterpret_cast<std::uintptr_t>(at)) {
            continue;
        }
        gateway.entry = at;
        gateway.original = sites[index].copy.load();
        gateway.selection = sites[index].selection.load();
        gateway.savedByte = sites[index].savedByte;
        gateway.firstInstructionBytes = sites[index].length;
        gateway.selection->store(gateway.original, std::memory_order_release);
        return storeByte(at, int3, error);
    }
    if (siteCount.load() >= maximumSites) {
        error = "every trap gateway slot of this process is in use";
        return false;
    }
    if (!ensureHandler(error)) {
        return false;
    }

    // The copy: a landing pad, the moved instruction, and an absolute jump to
    // the instruction after it; the word a trapped thread resumes at, on a page
    // of its own that stays writable.
    const std::size_t page = pageSize();
    void* const mapping = ::mmap(nullptr, 2 * page, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapping == MAP_FAILED) {
        error = std::string("no memory for the copy: ") + std::strerror(errno);
        return false;
    }
    auto* const copy = static_cast<std::uint8_t*>(mapping);
    std::size_t length = 0;
    std::memcpy(copy, endbr64, sizeof endbr64);
    length += sizeof endbr64;
    std::memcpy(copy + length, at, decoded.length);
    length += decoded.length;
    const std::uint8_t jump[] = {0xFFU, 0x25U, 0x00U, 0x00U, 0x00U, 0x00U};   // jmp *0(%rip)
    std::memcpy(copy + length, jump, sizeof jump);
    length += sizeof jump;
    const std::uint64_t next = reinterpret_cast<std::uintptr_t>(at) + decoded.length;
    std::memcpy(copy + length, &next, sizeof next);
    if (::mprotect(mapping, page, PROT_READ | PROT_EXEC) != 0) {
        error = std::string("the copy could not be made executable: ") + std::strerror(errno);
        (void)::munmap(mapping, 2 * page);
        return false;
    }
    auto* const selection =
        new (static_cast<std::uint8_t*>(mapping) + page) std::atomic<void*>(copy);

    // Known to the handler before any thread can trap there.
    const std::size_t index = siteCount.load();
    sites[index].copy.store(copy, std::memory_order_relaxed);
    sites[index].savedByte = *at;
    sites[index].length = decoded.length;
    sites[index].selection.store(selection, std::memory_order_release);
    sites[index].entry.store(reinterpret_cast<std::uintptr_t>(at), std::memory_order_release);
    siteCount.store(index + 1, std::memory_order_release);

    gateway.entry = at;
    gateway.original = copy;
    gateway.selection = selection;
    gateway.savedByte = *at;
    gateway.firstInstructionBytes = decoded.length;
    if (!storeByte(at, int3, error)) {
        // The site stays known, selecting the original, which is harmless.
        return false;
    }
    return true;
}

bool removeTrapGateway(const TrapGateway& gateway, std::string& error)
{
    if (gateway.entry == nullptr) {
        error = "no gateway";
        return false;
    }
    gateway.selection->store(gateway.original, std::memory_order_release);
    return storeByte(static_cast<std::uint8_t*>(gateway.entry), gateway.savedByte, error);
}

std::uint64_t trapsTaken() noexcept
{
    return taken.load(std::memory_order_relaxed);
}

} // namespace runtime_agent
