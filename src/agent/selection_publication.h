#pragma once

#include <atomic>
#include <cstdint>
#include <span>
#include <string>
#include <unordered_map>

namespace runtime_agent {

struct GatewaySelectionBanks;

// The trap handler already sets the instruction pointer directly. It reads
// the pending selection here without adding an indirect jump to that path.
[[nodiscard]] void* readTrapSelection(
    const std::atomic<void*>& direct,
    const std::atomic<const GatewaySelectionBanks*>& pending) noexcept;

// One writer (PatchService's patching thread), arbitrary concurrent callers.
// A direct slot still gives the destination outside a publication. While a
// set is being staged, its gateways use the shared committed epoch instead.
class SelectionPublication final {
public:
    static SelectionPublication& instance();

    struct Change {
        void* entry;
        std::atomic<void*>* direct;
        void* after;
        // Non-null for a trap, whose handler reads the banks itself instead
        // of redirecting to the native entry selector.
        std::atomic<const GatewaySelectionBanks*>* trapPending = nullptr;

    private:
        friend class SelectionPublication;
        GatewaySelectionBanks* banks = nullptr;
        void* before = nullptr;
        std::uint64_t version = 0;

    public:
        Change(void* entry, std::atomic<void*>* direct, void* after,
               std::atomic<const GatewaySelectionBanks*>* trapPending = nullptr) noexcept
            : entry(entry), direct(direct), after(after), trapPending(trapPending) {}
    };

    // The plan must not include the same entry twice. A refused preparation
    // never changes a selection. After success the writer must not reenter
    // this service between preparation and publication.
    [[nodiscard]] bool prepare(std::span<Change> changes, std::size_t& failed,
                               std::string& error);
    void publish(std::span<const Change> changes) noexcept;

private:
    // A caller may still be in a selector after removal or reinstall. The
    // process's PatchService owns these allocations for the life of the host,
    // keyed by entry address rather than by gateway generation.
    std::atomic<std::uint64_t> m_committed{0};
    std::unordered_map<void*, GatewaySelectionBanks*> m_entries;
};

} // namespace runtime_agent
