#include "agent/selection_publication.h"

#include "agent/page_span.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <limits>
#include <memory>

#include <sys/mman.h>

namespace runtime_agent {

namespace {
using Epoch = std::atomic<std::uint64_t>;
using Destination = std::atomic<void*>;
static_assert(Epoch::is_always_lock_free);
static_assert(Destination::is_always_lock_free);
static_assert(std::atomic<const GatewaySelectionBanks*>::is_always_lock_free);

struct Bank {
    Epoch publishAt{0};
    Destination before{nullptr};
    Destination after{nullptr};
};
} // namespace

struct GatewaySelectionBanks {
    Epoch version{0};
    const Epoch* committed;
    Bank bank[2];
    void* entrySelector = nullptr;
};

void* readTrapSelection(const Destination& direct,
                        const std::atomic<const GatewaySelectionBanks*>& pending) noexcept
{
    const auto* const site = pending.load(std::memory_order_seq_cst);
    if (site == nullptr) {
        return direct.load(std::memory_order_seq_cst);
    }
    for (;;) {
        const auto version = site->version.load(std::memory_order_seq_cst);
        const Bank& bank = site->bank[version & 1];
        const auto epoch = site->committed->load(std::memory_order_seq_cst);
        const auto publishAt = bank.publishAt.load(std::memory_order_seq_cst);
        void* const destination = (epoch < publishAt ? bank.before : bank.after)
                                      .load(std::memory_order_seq_cst);
        if (site->version.load(std::memory_order_seq_cst) == version) {
            return destination;
        }
    }
}

#ifdef QTRA_PATCH_SERVICE_SELFTEST
void observeSelectionStepForTest(bool committed);
extern "C" {
__attribute__((visibility("hidden"))) std::atomic<int> qtra_selection_test_phase{0};
__attribute__((visibility("hidden"))) std::atomic<int> qtra_selection_test_arrived{0};
}
#endif

namespace {
#if defined(__x86_64__)
// The assembly routine qtra_pick_gateway_destination below reads these
// offsets. It is the counterpart of readTrapSelection for entry gateways and
// reads the banks the same way. All shared fields are naturally aligned
// lock-free atomics, and the routine reads them with aligned x86 loads, in the
// order shown. The writer fills a site's inactive bank and then stores the
// site's new version, and after staging every site it stores the shared
// epoch; each of these stores is sequentially consistent. A reader retries
// only when the version changed while it read, so a writer interrupted while
// it fills the inactive bank does not make readers wait. A reader that reads a
// bank while the writer overwrites it finds a changed version when it checks
// again, and retries.
static_assert(offsetof(GatewaySelectionBanks, version) == 0);
static_assert(offsetof(GatewaySelectionBanks, committed) == 8);
static_assert(offsetof(GatewaySelectionBanks, bank) == 16);
static_assert(sizeof(Bank) == 24);
static_assert(offsetof(Bank, publishAt) == 0);
static_assert(offsetof(Bank, before) == 8);
static_assert(offsetof(Bank, after) == 16);

extern "C" void qtra_pick_gateway_destination();
asm(R"(
    .pushsection .text
    .p2align 4
    .hidden qtra_pick_gateway_destination
    .type qtra_pick_gateway_destination, @function
qtra_pick_gateway_destination:
    endbr64
    # The entry selector already saved r11 and put the site address in it.
    pushfq
    pushq %rax
    pushq %rcx
    pushq %r10
.Lqtra_selection_retry:
    movq 0(%r11), %rax
)"
#ifdef QTRA_PATCH_SERVICE_SELFTEST
R"(
    cmpl $1, qtra_selection_test_phase(%rip)
    jne .Lqtra_selection_read
    movl $1, qtra_selection_test_arrived(%rip)
.Lqtra_selection_pause_version:
    pause
    cmpl $1, qtra_selection_test_phase(%rip)
    je .Lqtra_selection_pause_version
.Lqtra_selection_read:
)"
#endif
R"(
    movq %rax, %r10
    andl $1, %r10d
    imulq $24, %r10, %r10
    movq 8(%r11), %rcx
    movq (%rcx), %rcx
    cmpq 16(%r11,%r10), %rcx
    movq 24(%r11,%r10), %rcx
    cmovaeq 32(%r11,%r10), %rcx
    cmpq 0(%r11), %rax
    jne .Lqtra_selection_retry
)"
#ifdef QTRA_PATCH_SERVICE_SELFTEST
R"(
    cmpl $2, qtra_selection_test_phase(%rip)
    jne .Lqtra_selection_jump
    movl $2, qtra_selection_test_arrived(%rip)
.Lqtra_selection_pause_destination:
    pause
    cmpl $2, qtra_selection_test_phase(%rip)
    je .Lqtra_selection_pause_destination
.Lqtra_selection_jump:
)"
#endif
R"(
    # Restore the registers, flags and incoming stack pointer before the
    # jump. The chosen destination is within the SysV AMD64 red zone.
    movq %rcx, -8(%rsp)
    popq %r10
    popq %rcx
    popq %rax
    popfq
    popq %r11
    jmp *-48(%rsp)
    .size qtra_pick_gateway_destination, .-qtra_pick_gateway_destination
    .popsection
)");

bool prepareEntrySelector(GatewaySelectionBanks& site, std::string& error)
{
    // A publication does not write code: each entry address gets its selector
    // once in this process, and the selector points at that address's two
    // banks.
    const auto page = pageSize();
    void* const code = ::mmap(nullptr, page, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (code == MAP_FAILED) {
        error = std::string("mapping a gateway selector: ") + std::strerror(errno);
        return false;
    }
    std::array<std::uint8_t, 30> bytes{
        0xf3, 0x0f, 0x1e, 0xfa,             // endbr64
        0x41, 0x53,                         // push %r11
        0x49, 0xbb, 0, 0, 0, 0, 0, 0, 0, 0, // movabs &site, %r11
        0xff, 0x25, 0, 0, 0, 0,             // jmp *0(%rip)
        0, 0, 0, 0, 0, 0, 0, 0,            // address of shared selector
    };
    const auto state = reinterpret_cast<std::uintptr_t>(&site);
    const auto dispatch = reinterpret_cast<std::uintptr_t>(&qtra_pick_gateway_destination);
    std::memcpy(bytes.data() + 8, &state, sizeof(state));
    std::memcpy(bytes.data() + 22, &dispatch, sizeof(dispatch));
    std::memcpy(code, bytes.data(), bytes.size());
    if (::mprotect(code, page, PROT_READ | PROT_EXEC) != 0) {
        const int failure = errno;
        (void)::munmap(code, page);
        error = std::string("making the gateway selector executable: ") + std::strerror(failure);
        return false;
    }
    site.entrySelector = code;
    return true;
}
#else
bool prepareEntrySelector(GatewaySelectionBanks&, std::string& error)
{
    error = "entry set publication requires x86-64";
    return false;
}
#endif
} // namespace

SelectionPublication& SelectionPublication::instance()
{
    static auto* const publication = new SelectionPublication;
    return *publication;
}

bool SelectionPublication::prepare(const std::span<Change> changes, std::size_t& failed,
                                   std::string& error)
{
    std::size_t changing = 0;
    for (Change& change : changes) {
        change.before = change.direct->load(std::memory_order_acquire);
        changing += change.before != change.after;
    }
    if (changing < 2) {
        return true;
    }
    failed = 0;
    if (m_committed.load(std::memory_order_relaxed) == std::numeric_limits<std::uint64_t>::max()) {
        error = "gateway publication epochs exhausted";
        return false;
    }
    for (Change& change : changes) {
        if (change.before != change.after) {
            auto& site = m_entries[change.entry];
            if (site == nullptr) {
                site = new GatewaySelectionBanks{.committed = &m_committed};
            }
            const auto version = site->version.load(std::memory_order_relaxed);
            if (version == std::numeric_limits<std::uint64_t>::max()) {
                error = "gateway selection versions exhausted";
                return false;
            }
            if (change.trapPending == nullptr && site->entrySelector == nullptr
                && !prepareEntrySelector(*site, error)) {
                return false;
            }
            change.banks = site;
            change.version = version + 1;
        }
        ++failed;
    }
    return true;
}

void SelectionPublication::publish(const std::span<const Change> changes) noexcept
{
    const bool grouped = std::any_of(changes.begin(), changes.end(),
                                    [](const Change& change) { return change.banks != nullptr; });
    if (grouped) {
        const auto next = m_committed.load(std::memory_order_relaxed) + 1;
        for (const Change& change : changes) {
            if (GatewaySelectionBanks* const site = change.banks) {
                Bank& bank = site->bank[change.version & 1];
                bank.before.store(change.before, std::memory_order_seq_cst);
                bank.after.store(change.after, std::memory_order_seq_cst);
                bank.publishAt.store(next, std::memory_order_seq_cst);
                site->version.store(change.version, std::memory_order_seq_cst);
                if (change.trapPending != nullptr) {
                    change.trapPending->store(site, std::memory_order_seq_cst);
                } else {
                    change.direct->store(site->entrySelector, std::memory_order_seq_cst);
                }
#ifdef QTRA_PATCH_SERVICE_SELFTEST
                observeSelectionStepForTest(false);
#endif
            }
        }
        m_committed.store(next, std::memory_order_seq_cst);
#ifdef QTRA_PATCH_SERVICE_SELFTEST
        observeSelectionStepForTest(true);
#endif
    }
    // Store each new destination in the gateway's direct word. After a grouped
    // publication this takes the gateways off their banks: an entry gateway's
    // direct word stops pointing at its selector, and a trap gateway's handler
    // stops reading the banks.
    for (const Change& change : changes) {
        if (change.before != change.after) {
            change.direct->store(change.after, std::memory_order_seq_cst);
            if (change.trapPending != nullptr && grouped) {
                change.trapPending->store(nullptr, std::memory_order_seq_cst);
            }
        }
    }
}

} // namespace runtime_agent
