#include "agent/got_registry.h"
#include "agent/page_span.h"

#define GotRegistry HistoricalGotRegistry
#define GotBinding HistoricalGotBinding
#define GotSlotStatus HistoricalGotSlotStatus
#define LandingPadRule HistoricalLandingPadRule
#include "got-migration/history/agent/got_registry.h"
#undef LandingPadRule
#undef GotSlotStatus
#undef GotBinding
#undef GotRegistry

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <sys/mman.h>

namespace {
using Old = runtime_agent::HistoricalGotRegistry;
using New = runtime_agent::GotRegistry;
using runtime_agent::GotBinding;
using runtime_agent::GotSite;
using runtime_agent::GotSlotStatus;
using runtime_agent::LandingPadRule;
using runtime_agent::HistoricalGotBinding;
using runtime_agent::HistoricalGotSlotStatus;
using runtime_agent::HistoricalLandingPadRule;

#define CHECK(condition) do { if (!(condition)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition); std::abort(); } } while (false)

// Explicit template instantiation permits references to private members.
// Keep this inspection in the fixture so it can use the exact old declaration
// and verify released generations and the number of distinct pages directly.
template<class Tag, auto Member>
struct Reveal {
    friend auto member(Tag) { return Member; }
};
struct OldSlots { friend auto member(OldSlots); };
struct OldNextId { friend auto member(OldNextId); };
struct OldIdSource { friend auto member(OldIdSource); };
struct NewSlots { friend auto member(NewSlots); };
struct NewWritablePages { friend auto member(NewWritablePages); };
template struct Reveal<OldSlots, &Old::m_slots>;
template struct Reveal<OldNextId, &Old::m_nextBinding>;
template struct Reveal<OldIdSource, &Old::m_ids>;
template struct Reveal<NewSlots, &New::m_slots>;
template struct Reveal<NewWritablePages, &New::m_pagesLeftWritable>;

std::vector<New::HistoricalSlot> snapshot(const Old& old)
{
    std::vector<New::HistoricalSlot> result;
    for (const auto& [address, slot] : old.*member(OldSlots{})) {
        CHECK(address == slot->site.slot);
        New::HistoricalSlot saved{slot->site, slot->original, slot->mappingLeftWritable, {}};
        for (const auto& gen : slot->generations) {
            saved.generations.push_back({gen.id, gen.owner, gen.replacement, gen.released});
        }
        result.push_back(std::move(saved));
    }
    return result;
}

int protects = 0;
bool failRestore = false;
int protect(void* address, std::size_t length, int protection)
{
    ++protects;
    if (failRestore && !(protection & PROT_WRITE)) {
        errno = EACCES;
        return -1;
    }
    return ::mprotect(address, length, protection);
}

std::uint64_t sharedCounter = 1000;
std::uint64_t externalId() { return sharedCounter++; }

void check(bool useExternalIds)
{
    const auto bytes = runtime_agent::pageSize();
    auto** words = static_cast<void**>(::mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
                                              MAP_ANONYMOUS | MAP_PRIVATE, -1, 0));
    CHECK(words != MAP_FAILED);
    int targets[8]{};
    words[0] = &targets[0];
    words[1] = &targets[1];
    CHECK(::mprotect(words, bytes, PROT_READ) == 0);
    GotSite a{};
    a.slot = &words[0];
    a.pageProtection = PROT_READ;
    a.resolved = words[0];
    a.symbol = "a";
    GotSite b = a;
    b.slot = &words[1];
    b.resolved = words[1];
    b.symbol = "b";

    Old old(protect);
    if (useExternalIds) old.setIdSource(&externalId);
    std::string error;
    HistoricalGotBinding first, released, active, other, latest;
    CHECK(old.bind(a, &targets[2], 11, HistoricalLandingPadRule::NotChecked, first, error));
    CHECK(old.bind(a, &targets[3], 12, HistoricalLandingPadRule::NotChecked, released, error));
    CHECK(old.bind(a, &targets[4], 13, HistoricalLandingPadRule::NotChecked, active, error));
    CHECK(old.unbind(released.id, 12, error));
    failRestore = true;
    CHECK(old.bind(b, &targets[5], 14, HistoricalLandingPadRule::NotChecked, other, error) && !error.empty());
    HistoricalGotSlotStatus oldA, oldB;
    GotSlotStatus sa, sb;
    CHECK(old.statusOf(a.slot, oldA) && old.statusOf(b.slot, oldB));
    CHECK(!oldA.mappingLeftWritable && oldB.mappingLeftWritable);
    CHECK(words[0] == &targets[4] && words[1] == &targets[5]);

    const auto stage = [&](std::vector<New::HistoricalSlot> entries) {
        return New::stageHistorical(std::move(entries), old.*member(OldNextId{}),
                                    old.*member(OldIdSource{}), protect, error);
    };
    int before = protects;
    auto current = stage(snapshot(old));
    CHECK(current && error.empty() && protects == before);
    CHECK(((*current).*member(NewWritablePages{})).size() == 1);
    CHECK(current->statusOf(a.slot, sa) && current->statusOf(b.slot, sb));
    CHECK(sa.mappingLeftWritable && sb.mappingLeftWritable);
    CHECK(sa.selected == &targets[4] && sb.selected == &targets[5]);
    current.reset();

    // A second flagged word on the same page adds neither a permission
    // operation nor a second page to the new registry.
    CHECK(old.bind(a, &targets[6], 15, HistoricalLandingPadRule::NotChecked, latest, error) && !error.empty());
    CHECK(old.statusOf(a.slot, oldA) && old.statusOf(b.slot, oldB));
    CHECK(oldA.mappingLeftWritable && oldB.mappingLeftWritable);
    before = protects;
    auto inconsistent = snapshot(old);
    inconsistent.back().generations.back().replacement = &targets[7];
    CHECK(!stage(std::move(inconsistent)) && !error.empty());
    CHECK(protects == before && words[0] == &targets[6] && words[1] == &targets[5]);
    CHECK(old.holds(latest.id) && old.holds(other.id));

    // The failed candidate did not take ownership. Use the historical owner
    // to change the live selection before the next handover attempt. The new
    // owner must import this newer state, including the released generation.
    failRestore = false;
    const auto beforeRetry = useExternalIds ? sharedCounter : old.*member(OldNextId{});
    const auto rejectedLatest = latest.id;
    CHECK(old.unbind(rejectedLatest, 15, error) && words[0] == &targets[4]);
    failRestore = true; // Keep the existing writable-page case for the successful import.
    CHECK(old.bind(a, &targets[6], 15, HistoricalLandingPadRule::NotChecked, latest, error));
    CHECK(latest.id == beforeRetry && words[0] == &targets[6]);
    before = protects;
    const auto original = snapshot(old);
    current = stage(original);
    CHECK(current && error.empty() && protects == before);
    CHECK(words[0] == &targets[6] && words[1] == &targets[5]);
    CHECK(((*current).*member(NewWritablePages{})).size() == 1);
    const auto& converted = (*current).*member(NewSlots{});
    CHECK(converted.size() == original.size());
    for (const auto& expected : original) {
        const auto& actual = *converted.at(expected.site.slot);
        CHECK(actual.site.slot == expected.site.slot && actual.site.symbol == expected.site.symbol);
        CHECK(actual.original == expected.original && actual.generations.size() == expected.generations.size());
        for (std::size_t i = 0; i < expected.generations.size(); ++i) {
            const auto& gen = actual.generations[i];
            const auto& saved = expected.generations[i];
            CHECK(gen.id == saved.id && gen.owner == saved.owner && gen.replacement == saved.replacement
                  && gen.released == saved.released);
        }
    }
    CHECK(current->statusOf(a.slot, sa) && current->statusOf(b.slot, sb));
    CHECK(sa.mappingLeftWritable && sb.mappingLeftWritable);
    CHECK(sa.selectedBinding == latest.id && sa.selectedOwner == 15 && sa.selected == &targets[6]);
    CHECK(sb.selectedBinding == other.id && sb.selectedOwner == 14 && sb.selected == &targets[5]);
    CHECK(!current->holds(released.id) && !current->holds(rejectedLatest));
    const auto next = useExternalIds ? sharedCounter : old.*member(OldNextId{});

    failRestore = false;
    CHECK(current->unbind(latest.id, 15, error) && words[0] == &targets[4]);
    CHECK(current->unbind(active.id, 13, error) && words[0] == &targets[2]);
    CHECK(current->unbind(first.id, 11, error) && words[0] == &targets[0]);
    CHECK(current->unbind(other.id, 14, error) && words[1] == &targets[1]);
    GotBinding newBinding;
    CHECK(current->bind(a, &targets[7], 16, LandingPadRule::NotChecked, newBinding, error));
    CHECK(newBinding.id == next && newBinding.previous == &targets[0]);
    CHECK(current->statusOf(a.slot, sa) && current->statusOf(b.slot, sb));
    CHECK(!sa.mappingLeftWritable && !sb.mappingLeftWritable);
    CHECK(current->unbind(newBinding.id, 16, error));
    CHECK(::munmap(words, bytes) == 0);
}
} // namespace

int main()
{
    check(false);
    check(true);
}
