#include "agent/trap_gateway.h"

#include "agent/elf_object.h"
#include "agent/page_span.h"
#include "agent/prologue_relocation.h"
#include "agent/selection_publication.h"
#include "agent/spin_drain.h"

#include <cerrno>
#include <csignal>
#include <cstring>
#include <fstream>
#include <mutex>
#include <new>
#include <sstream>
#include <unordered_map>

#include <dirent.h>
#include <pthread.h>
#include <sys/mman.h>
#include <ucontext.h>

namespace runtime_agent {
namespace {

constexpr std::uint8_t int3 = 0xCCU;
constexpr std::uint8_t endbr64[] = {0xF3U, 0x0FU, 0x1EU, 0xFAU};

// One gateway known to the handler: the address where it traps, the word that
// selects where a trapped thread resumes, the pending set selection, the copy
// of the original, and the number of traps taken there.
struct KnownSite {
    std::atomic<std::uintptr_t> entry{0};
    std::atomic<std::atomic<void*>*> selection{nullptr};
    std::atomic<const GatewaySelectionBanks*> pending{nullptr};
    std::atomic<void*> copy{nullptr};
    std::atomic<std::uint64_t> taken{0};
    std::uint8_t savedByte = 0;
    std::size_t length = 0;
};

// The sites are kept in blocks of a fixed size, linked in order of creation.
// The first block is static, so the first 64 sites are stored without an
// allocation, and the number of sites is limited only by memory.
//
// The handler reads the sites without a lock, because it can interrupt the
// patching thread while that thread holds `installing`. Reading them at any
// moment is safe: a site, and the block holding it, are filled in and linked
// before knownSiteCount covers them, and the count is stored with release
// order and loaded first in the handler with acquire order, so the handler
// sees every site below the count, and every block link on its way to such a
// site. The blocks are not freed or moved, and a counted site's entry, word
// and copy do not change, because a thread may trap at an entry an instant
// before its byte is put back and still has to find where to resume. The
// handler does only lock-free atomic loads and one fetch_add, and both are
// safe in a signal handler.
//
// The handler finds a site by scanning every site made in the process, and a
// site stays in the table after its gateway is removed, so a trap takes longer
// as the number of sites grows. A table keyed by the trap address and
// published by pointer would make the lookup time independent of that number;
// each table it replaces would have to be kept, because a handler may still be
// reading it.
constexpr std::size_t sitesPerBlock = 64;
struct KnownSiteBlock {
    KnownSite sites[sitesPerBlock];
    std::atomic<KnownSiteBlock*> next{nullptr};
};
static_assert(std::atomic<std::uintptr_t>::is_always_lock_free
                  && std::atomic<std::uint64_t>::is_always_lock_free
                  && std::atomic<std::size_t>::is_always_lock_free
                  && std::atomic<void*>::is_always_lock_free
                  && std::atomic<KnownSiteBlock*>::is_always_lock_free,
              "the handler reads these without a lock");
KnownSiteBlock firstKnownSites;
std::atomic<std::size_t> knownSiteCount{0};
std::mutex installing;

// Returns the site that traps at this address, or null. It is safe to call in
// the handler.
KnownSite* knownSite(const std::uintptr_t at) noexcept
{
    const std::size_t count = knownSiteCount.load(std::memory_order_acquire);
    KnownSiteBlock* block = &firstKnownSites;
    for (std::size_t index = 0; index < count; ++index) {
        if (index != 0 && index % sitesPerBlock == 0) {
            block = block->next.load(std::memory_order_acquire);
        }
        KnownSite& site = block->sites[index % sitesPerBlock];
        if (site.entry.load(std::memory_order_acquire) == at) {
            return &site;
        }
    }
    return nullptr;
}

// Returns the place for the next site, and links a new block when the last
// one is full. Called under `installing`; the caller counts the site once it
// has filled the site in.
KnownSite* nextKnownSite()
{
    const std::size_t index = knownSiteCount.load(std::memory_order_relaxed);
    KnownSiteBlock* block = &firstKnownSites;
    for (std::size_t first = sitesPerBlock; first <= index; first += sitesPerBlock) {
        KnownSiteBlock* next = block->next.load(std::memory_order_relaxed);
        if (next == nullptr) {
            next = new (std::nothrow) KnownSiteBlock;
            if (next == nullptr) {
                return nullptr;
            }
            block->next.store(next, std::memory_order_release);
        }
        block = next;
    }
    return &block->sites[index % sitesPerBlock];
}

struct sigaction previous {};
bool handlerInstalled = false;

// The record of each site's latest install, keyed by the site's address. The
// patching thread reads and writes it under `installing`; the handler does not
// read it. It is a function-local static, constructed at its first use, so
// this file has no constructor that runs before main. GCC emits one
// initializer function for a whole translation unit, and that function runs
// as a whole, while a module that rebuilds part of this unit beside a running
// host (tools/inline_patch.py) needs only part of it. The guard of a
// function-local static is part of the function that uses it, so a rebuilt
// copy of that function brings its own initialization.
std::unordered_map<std::uintptr_t, TrapSiteRecord>& installRecords()
{
    static std::unordered_map<std::uintptr_t, TrapSiteRecord> records;
    return records;
}

void onTrap(const int signal, siginfo_t* const info, void* const raw)
{
    auto* const context = static_cast<ucontext_t*>(raw);
    // The instruction pointer saved for an INT3 trap is the address after the
    // INT3.
    const auto at = static_cast<std::uintptr_t>(context->uc_mcontext.gregs[REG_RIP]) - 1U;
    if (KnownSite* const site = knownSite(at)) {
        std::atomic<void*>* const selection = site->selection.load(std::memory_order_acquire);
        context->uc_mcontext.gregs[REG_RIP] =
            static_cast<greg_t>(reinterpret_cast<std::uintptr_t>(readTrapSelection(*selection, site->pending)));
        site->taken.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // The trap is not at a gateway. Pass it to the handler that was installed
    // before the gateways' handler, ignore it when that was the action, or
    // apply the default action.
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

// The sweep of a function's body reports these results to the install: the
// number of indirect jumps and the offset of the first one.
struct BodySweep {
    std::size_t indirectJumps = 0;
    std::size_t firstIndirectJump = 0;
};

// Finds where the INT3 goes: after the landing pad when the function starts
// with one, so that an indirect call still arrives at a landing pad, and
// decodes the instruction there for the copy to run. Refuses when the copy may
// not move that instruction, when the body jumps back to it, or when the body
// has an indirect jump that the caller has not accepted. sweep holds the
// results of the sweep.
bool trapSite(void* const entry, const TrapEvidence& evidence, std::uint8_t*& at,
              DecodedInstruction& decoded, BodySweep& sweep, std::string& error)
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
    if (left != 0 && *at == int3) {
        error = "the entry already begins with a trap";
        return false;
    }
    std::string why;
    if (left == 0 || !decodeInstruction(at, left, decoded, why)) {
        error = "the first instruction cannot be read: " + why;
        return false;
    }
    if (!decoded.movable || decoded.ripRelative || decoded.relativeBranch
        || decoded.transfersControl) {
        error = "the first instruction cannot be moved into the copy that runs the original "
                "(it is not an approved form, gives an address as a distance from itself, "
                "or passes control on)";
        return false;
    }

    // Sweep the whole body for a jump back to the instruction that the INT3
    // replaces. Such a jump closes a loop that starts at that instruction:
    // every pass would trap and enter the replacement as if the function were
    // called again from inside itself, and a replacement that calls the
    // original would add one more frame on each pass. The jump redirect's
    // planner refuses a branch to its first overwritten byte for the same
    // reason (prologue_relocation.cpp). A call to the instruction is a
    // recursive call, and the replacement correctly sees it as one. A jump to
    // the landing pad before the instruction is a tail call of the function to
    // itself, and it behaves as a call, so the sweep lets it through. Without a
    // landing pad the instruction is the entry, and a jump to it may be such a
    // tail call or a loop. The sweep looks at each jump on its own and does not
    // tell the two apart, so it refuses both.
    sweep = BodySweep{};
    const auto site = reinterpret_cast<std::uintptr_t>(at);
    std::size_t offset = 0;
    while (offset < function.size) {
        DecodedInstruction swept;
        if (!decodeInstruction(bytes + offset, function.size - offset, swept, why)) {
            error = "sweeping the body for a jump back to the first instruction stopped at offset "
                + std::to_string(offset) + ": " + why
                + ". Without a complete sweep, the agent cannot show that loops do not return to the "
                  "instruction to be replaced by the INT3";
            return false;
        }
        if (swept.relativeBranch && swept.transfer != DecodedInstruction::Transfer::Call
            && swept.branchTarget == site) {
            error = "the instruction at offset " + std::to_string(offset)
                + " jumps back to the first instruction, so every pass of that loop would trap "
                  "and enter the replacement as a new call from inside the function";
            return false;
        }
        if (swept.unprovableTarget && sweep.indirectJumps++ == 0) {
            sweep.firstIndirectJump = offset;
        }
        offset += swept.length;
    }
    // An indirect jump's target is computed when the jump runs, so the bytes
    // read here do not show whether it arrives at the first instruction.
    if (sweep.indirectJumps != 0 && !evidence.acceptIndirectJumps) {
        error = "the instruction at offset " + std::to_string(sweep.firstIndirectJump)
            + " jumps to an address it works out when it runs (" + std::to_string(sweep.indirectJumps)
            + " such jump(s) in the body). A jump through a table could arrive at the first "
              "instruction, and each such arrival would trap and enter the replacement as a new "
              "call. The caller's acceptance of that (RUNTIME_AGENT_PATCH_ACCEPT_INDIRECT_JUMPS) "
              "supplies the bind";
        return false;
    }
    return true;
}

// Finds the first line of a /proc file that starts with key, and puts the rest
// of that line in value.
bool procField(const std::string& path, const char* key, std::string& value)
{
    std::ifstream file(path);
    std::string line;
    const std::size_t length = std::strlen(key);
    while (std::getline(file, line)) {
        if (line.compare(0, length, key) == 0) {
            value = line.substr(length);
            return true;
        }
    }
    return false;
}

std::string threadName(const std::string& directory)
{
    std::ifstream file(directory + "/comm");
    std::string name;
    std::getline(file, name);
    return name;
}

// Reads the pid of the tracer attached to this process, 0 when the process is
// not traced, and the tracer's name.
bool tracerOfProcess(long& tracer, std::string& name, std::string& error)
{
    std::string value;
    if (!procField("/proc/self/status", "TracerPid:", value)) {
        error = "/proc/self/status does not have a TracerPid line";
        return false;
    }
    tracer = std::strtol(value.c_str(), nullptr, 10);
    if (tracer != 0) {
        name = threadName("/proc/" + std::to_string(tracer));
    }
    return true;
}

std::string listThreads(const std::vector<ProcessThread>& threads)
{
    std::ostringstream text;
    for (std::size_t index = 0; index < threads.size(); ++index) {
        text << (index == 0 ? "" : ", ") << threads[index].tid << " (" << threads[index].name << ")";
    }
    return text.str();
}

// Applies the rule about the threads that enter the function
// (trap_gateway.h) before the INT3 is written, and fills record with the basis
// of the install.
bool admitThreads(const TrapEvidence& evidence, TrapSiteRecord& record, std::string& error)
{
    long tracer = 0;
    std::string tracerName;
    if (!tracerOfProcess(tracer, tracerName, error)) {
        error = "whether a tracer is attached could not be read: " + error;
        return false;
    }
    if (tracer != 0) {
        error = "a tracer is attached to this process (pid " + std::to_string(tracer) + ", "
            + tracerName + "). It is told of every trap before the process is, and gdb's default "
              "for SIGTRAP is to stop and not pass it on; the thread then resumes after the "
              "INT3, inside the first instruction. Detaching the tracer makes the bind possible";
        return false;
    }
    std::vector<ProcessThread> blocking;
    std::string why;
    if (!threadsBlocking(SIGTRAP, blocking, why)) {
        error = "which threads block SIGTRAP could not be read (" + why
            + "), so it is not established that a thread entering the function would survive "
              "its first trap";
        return false;
    }
    record = TrapSiteRecord{};
    record.found = true;
    record.blockingAtInstall = blocking;
    if (evidence.onlyBindingThread || evidence.callersOnBindingThreadByManifest) {
        const char* basis = evidence.callersOnBindingThreadByManifest ? "the coverage manifest"
                                                                      : "the caller's statement";
        sigset_t mask;
        sigemptyset(&mask);
        if (pthread_sigmask(SIG_SETMASK, nullptr, &mask) != 0 || sigismember(&mask, SIGTRAP) == 1) {
            error = std::string("by ") + basis
                + " the function is entered only on the thread the bind is made on, and that "
                  "thread blocks SIGTRAP, so the function's first call would end the process: the "
                  "kernel unblocks a synchronous trap and resets SIGTRAP to its default action, a "
                  "core dump";
            return false;
        }
        record.basis = basis;
        record.detail = evidence.callersOnBindingThreadByManifest
            ? "the build's coverage manifest shows that every caller runs on the thread that made "
              "the bind, and that thread does not block SIGTRAP: " + evidence.manifestEvidence
            : std::string("the caller stated that the function is entered only on the thread that "
                          "made the bind, and that thread does not block SIGTRAP");
        return true;
    }
    if (!blocking.empty()) {
        error = std::to_string(blocking.size()) + " thread(s) of this process block SIGTRAP: "
            + listThreads(blocking)
            + ". A thread that blocks SIGTRAP and enters the function ends the process on its "
              "first trap: the kernel unblocks a synchronous trap and resets SIGTRAP to its "
              "default action, a core dump (kernel/signal.c, force_sig_info_to_task). What "
              "supplies the bind is the caller's statement that the function is entered only on "
              "the thread the bind is made on (RUNTIME_AGENT_PATCH_ENTERED_ONLY_ON_BINDING_THREAD), "
              "or a coverage manifest showing that every caller runs on that thread";
        return false;
    }
    record.basis = "every thread left SIGTRAP unblocked";
    record.detail = "every thread of the process left SIGTRAP unblocked when the INT3 was written; a thread "
                    "started later that blocks it and enters the function would end the process";
    return true;
}

bool storeByte(std::uint8_t* const at, const std::uint8_t value, std::string& error, bool* written = nullptr)
{
    error.clear();
    const std::size_t page = pageSize();
    const auto base = pageBase(reinterpret_cast<std::uintptr_t>(at), page);
    void* const mapping = reinterpret_cast<void*>(base);
    if (::mprotect(mapping, page, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        error = std::string("mprotect(RWX): ") + std::strerror(errno);
        return false;
    }
    // One byte in one store, so every thread sees either the old byte or the
    // new one.
    __atomic_store_n(at, value, __ATOMIC_SEQ_CST);
    if (written != nullptr) {
        *written = true;
    }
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

bool threadsBlocking(const int signal, std::vector<ProcessThread>& threads, std::string& error)
{
    threads.clear();
    DIR* const tasks = ::opendir("/proc/self/task");
    if (tasks == nullptr) {
        error = std::string("/proc/self/task: ") + std::strerror(errno);
        return false;
    }
    const unsigned long long bit = 1ULL << (signal - 1);
    while (const dirent* const task = ::readdir(tasks)) {
        if (task->d_name[0] < '0' || task->d_name[0] > '9') {
            continue;
        }
        const std::string directory = std::string("/proc/self/task/") + task->d_name;
        std::string blocked;
        // The status file of a thread that ended after the directory was
        // listed is gone; skip that thread.
        if (!procField(directory + "/status", "SigBlk:", blocked)) {
            continue;
        }
        if ((std::strtoull(blocked.c_str(), nullptr, 16) & bit) != 0) {
            threads.push_back(ProcessThread{std::strtol(task->d_name, nullptr, 10), threadName(directory)});
        }
    }
    ::closedir(tasks);
    return true;
}

bool trapGatewayUsable(void* const entry, const TrapEvidence& evidence, std::string& error)
{
    std::uint8_t* at = nullptr;
    DecodedInstruction decoded;
    BodySweep sweep;
    TrapSiteRecord record;
    return trapSite(entry, evidence, at, decoded, sweep, error) && admitThreads(evidence, record, error);
}

TrapSiteRecord trapSiteRecord(const TrapGateway& gateway)
{
    const std::lock_guard<std::mutex> held(installing);
    const auto& table = installRecords();
    const auto found = table.find(reinterpret_cast<std::uintptr_t>(gateway.entry));
    return found != table.end() ? found->second : TrapSiteRecord{};
}

bool installTrapGateway(void* const entry, const TrapEvidence& evidence, TrapGateway& gateway,
                        std::string& error)
{
    gateway = TrapGateway{};
    std::uint8_t* at = nullptr;
    DecodedInstruction decoded;
    BodySweep sweep;
    if (!trapSite(entry, evidence, at, decoded, sweep, error)) {
        return false;
    }
    const std::lock_guard<std::mutex> held(installing);
    // Check the threads before the byte is written, at a new site as well as
    // at one used before.
    TrapSiteRecord record;
    if (!admitThreads(evidence, record, error)) {
        return false;
    }
    record.indirectJumpsAccepted = sweep.indirectJumps;
    // A gateway put here before and then removed keeps its copy and its word
    // in its known site, and the handler looks them up there, so a new install
    // at the same entry reuses them.
    if (KnownSite* const used = knownSite(reinterpret_cast<std::uintptr_t>(at))) {
        gateway.entry = at;
        gateway.original = used->copy.load();
        gateway.selection = used->selection.load();
        gateway.pendingSelection = &used->pending;
        gateway.savedByte = used->savedByte;
        gateway.firstInstructionBytes = used->length;
        gateway.selection->store(gateway.original, std::memory_order_release);
        installRecords()[reinterpret_cast<std::uintptr_t>(at)] = record;
        return storeByte(at, int3, error);
    }
    KnownSite* const site = nextKnownSite();
    if (site == nullptr) {
        error = "memory for another block of trap gateway sites could not be allocated";
        return false;
    }
    if (!ensureHandler(error)) {
        return false;
    }

    // The copy holds a landing pad, the moved instruction, and an absolute
    // jump to the instruction after it. The word that selects where a trapped
    // thread resumes is on a separate page that stays writable.
    const std::size_t page = pageSize();
    void* const mapping = ::mmap(nullptr, 2 * page, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapping == MAP_FAILED) {
        error = std::string("memory for the copy could not be mapped: ") + std::strerror(errno);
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

    // Make the site known to the handler before any thread can trap there.
    site->copy.store(copy, std::memory_order_relaxed);
    site->savedByte = *at;
    site->length = decoded.length;
    site->selection.store(selection, std::memory_order_release);
    site->entry.store(reinterpret_cast<std::uintptr_t>(at), std::memory_order_release);
    knownSiteCount.store(knownSiteCount.load(std::memory_order_relaxed) + 1, std::memory_order_release);

    gateway.entry = at;
    gateway.original = copy;
    gateway.selection = selection;
    gateway.pendingSelection = &site->pending;
    gateway.savedByte = *at;
    gateway.firstInstructionBytes = decoded.length;
    installRecords()[reinterpret_cast<std::uintptr_t>(at)] = record;
    if (!storeByte(at, int3, error)) {
        // The site stays known and selects the original. That is harmless
        // whether or not the byte was written: a trap there runs the original.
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
    bool written = false;
    return storeByte(static_cast<std::uint8_t*>(gateway.entry), gateway.savedByte, error, &written) || written;
}

std::uint64_t trapsTakenAt(const TrapGateway& gateway) noexcept
{
    const KnownSite* const site = knownSite(reinterpret_cast<std::uintptr_t>(gateway.entry));
    return site != nullptr ? site->taken.load(std::memory_order_relaxed) : 0;
}

std::string sigtrapAction()
{
    struct sigaction now {};
    if (::sigaction(SIGTRAP, nullptr, &now) != 0) {
        return std::string("unreadable: ") + std::strerror(errno);
    }
    if ((now.sa_flags & SA_SIGINFO) != 0) {
        return now.sa_sigaction == &onTrap ? "gateways" : "other";
    }
    if (now.sa_handler == SIG_DFL) {
        return "default";
    }
    if (now.sa_handler == SIG_IGN) {
        return "ignore";
    }
    return "other";
}

std::string trapOutcomeUnder(const std::string& action)
{
    if (action == "gateways") {
        return {};
    }
    if (action == "other") {
        return "another SIGTRAP handler receives the trap; unless it moves the thread to the "
               "replacement or the copy of the original, the thread resumes after the INT3, "
               "inside the first instruction";
    }
    if (action == "default" || action == "ignore") {
        // force_sig_info_to_task (kernel/signal.c) resets an ignored
        // synchronous signal to its default action.
        return "the kernel ends the process with a core dump, SIGTRAP's default action, and "
               "it applies that action to an ignored trap too";
    }
    return "not known, because SIGTRAP's action could not be read";
}

TrapGatewayTotals trapGatewayTotals()
{
    TrapGatewayTotals totals;
    {
        const std::lock_guard<std::mutex> held(installing);
        totals.handlerInstalled = handlerInstalled;
    }
    totals.sites = knownSiteCount.load(std::memory_order_acquire);
    const KnownSiteBlock* block = &firstKnownSites;
    for (std::size_t index = 0; index < totals.sites; ++index) {
        if (index != 0 && index % sitesPerBlock == 0) {
            block = block->next.load(std::memory_order_acquire);
        }
        totals.trapsTaken += block->sites[index % sitesPerBlock].taken.load(std::memory_order_relaxed);
    }
    totals.sigtrapAction = sigtrapAction();
    return totals;
}

} // namespace runtime_agent
