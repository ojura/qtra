#pragma once

#include <atomic>
#include <cstdint>
#include <span>
#include <string>
#include <unordered_map>

namespace runtime_agent {

struct GatewaySelectionBanks;

// The trap gateway's signal handler sets the trapped thread's instruction
// pointer itself. It reads the destination through this function: from the
// banks while a set publication is in progress, and from the direct word
// otherwise. So the trap path does not go through the entry selector's extra
// indirect jump.
[[nodiscard]] void* readTrapSelection(
    const std::atomic<void*>& direct,
    const std::atomic<const GatewaySelectionBanks*>& pending) noexcept;

// SelectionPublication has one writer, PatchService's patching thread, and
// any number of concurrent readers. Outside a set publication, each gateway
// reads its destination from its direct word. While a set is being staged,
// its gateways read their destinations from their banks, and a reader compares
// each bank's publishAt epoch with the shared committed epoch, so every
// gateway of the set changes destination at the single store that advances
// the committed epoch.
class SelectionPublication final {
public:
    static SelectionPublication& instance();

    struct Change {
        void* entry;
        std::atomic<void*>* direct;
        void* after;
        // Non-null for a trap gateway: its signal handler reads the banks
        // itself, through readTrapSelection, and does not send the thread
        // through the entry selector.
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

    // The changes must not include the same entry twice. A refused preparation
    // leaves every selection as it was. After prepare succeeds, the writer
    // must call publish with the same changes before it calls prepare or
    // publish for anything else.
    [[nodiscard]] bool prepare(std::span<Change> changes, std::size_t& failed,
                               std::string& error);
    void publish(std::span<const Change> changes) noexcept;

private:
    // A thread may still be in an entry's selector after its gateway is
    // removed or installed again, so the banks and the selectors are kept for
    // the life of the process. instance() allocates the one
    // SelectionPublication and does not delete it, and m_entries keys the
    // banks by entry address and not by gateway generation.
    std::atomic<std::uint64_t> m_committed{0};
    std::unordered_map<void*, GatewaySelectionBanks*> m_entries;
};

} // namespace runtime_agent
