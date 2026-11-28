#include "agent/got_registry.h"
#include "agent/page_span.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <sys/mman.h>

namespace runtime_agent {

GotRegistry& GotRegistry::instance()
{
    // Not destroyed (got_registry.h): slots in loaded objects hold
    // replacements, this registry keeps their originals, and the slots outlive
    // every caller that asked for a redirect.
    static GotRegistry* const registry = new GotRegistry();
    return *registry;
}

const GotRegistry::Generation* GotRegistry::Slot::newestLive() const noexcept
{
    for (auto it = generations.rbegin(); it != generations.rend(); ++it) {
        if (!it->released) {
            return &(*it);
        }
    }
    return nullptr;
}

std::unique_ptr<GotRegistry> GotRegistry::stageHistorical(
    std::vector<HistoricalSlot> slots, const std::uint64_t nextLocalId,
    std::uint64_t (*ids)(), SlotProtectFunction protect, std::string& error)
{
    error.clear();
    auto staged = std::make_unique<GotRegistry>(protect);
    staged->m_nextBinding = nextLocalId;
    staged->m_ids = ids;
    std::unordered_set<std::uint64_t> bindings;
    for (auto& old : slots) {
        void** const address = old.site.slot;
        if (!address || old.site.resolved != old.original || staged->m_slots.contains(address)) {
            error = "historical GOT slot identity is inconsistent";
            return {};
        }
        for (const auto& gen : old.generations) {
            if (gen.id == 0 || !gen.replacement || !bindings.insert(gen.id).second
                || (!ids && gen.id >= nextLocalId)) {
                error = "historical GOT binding IDs are inconsistent";
                return {};
            }
        }
        auto slot = std::make_unique<Slot>(Slot{std::move(old.site), old.original, std::move(old.generations)});
        const auto* selected = slot->newestLive();
        if (std::atomic_ref<void*>(*address).load(std::memory_order_acquire)
            != (selected ? selected->replacement : slot->original)) {
            error = "historical GOT word does not match its selected binding";
            return {};
        }
        if (old.mappingLeftWritable) staged->recordWritablePage(address);
        staged->m_slots.emplace(address, std::move(slot));
    }
    return staged;
}

bool GotRegistry::publish(Slot& slot, std::string& error)
{
    const Generation* live = slot.newestLive();
    void* const wanted = live != nullptr ? live->replacement : slot.original;

    const SlotWriteResult written = live != nullptr
        ? redirectGotSlot(slot.site, wanted, m_protect)
        : restoreGotSlot(slot.site, m_protect);

    if (written.outcome == SlotWriteOutcome::WrittenProtectionNotRestored) {
        // The slot holds the requested value. Only the page's permission is
        // wrong, and restoring it does not need a store into the slot, so this
        // is recorded and reported, and the write counts as done.
        recordWritablePage(slot.site.slot);
        error = written.error;
        return true;
    }
    if (!written.complete()) {
        error = written.error;
        return false;
    }
    return true;
}

bool GotRegistry::bind(const GotSite& site,
                       void* const replacement,
                       const std::uint64_t owner,
                       const LandingPadRule rule,
                       GotBinding& binding,
                       std::string& error,
                       const std::function<void(const GotBinding&)>& beforePublish)
{
    binding = GotBinding{};
    error.clear();

    if (!site.valid()) {
        error = "the site was never resolved";
        return false;
    }
    if (replacement == nullptr) {
        error = "a replacement is required";
        return false;
    }
    if (rule == LandingPadRule::Required && !hasLandingPad(replacement)) {
        error = "the replacement does not begin with the marker required at the target of an "
                "indirect branch, and every way of reaching a slot's destination is an "
                "indirect branch. Build it with branch protection, or state that the process does "
                "not check the marker";
        return false;
    }

    const std::lock_guard<std::mutex> held(m_mutex);

    std::unique_ptr<Slot>& slot = m_slots[site.slot];
    const bool fresh = slot == nullptr;
    // An address word is resolved as the value written there by the loader.
    // While every binding on it is released, the word holds that value, as the
    // loader left it or as this registry put it back at the last release. A
    // word that holds another value was written by code unknown to this
    // registry, and selecting over it would give that value to every
    // replacement as the original. A slot's record outlives its last binding,
    // so the check runs for every bind while all of the slot's bindings are
    // released, not only for the first bind.
    if (site.kind == CallKind::AddressWord && (fresh || slot->newestLive() == nullptr)) {
        void* const expected = fresh ? site.resolved : slot->original;
        void* const now = std::atomic_ref<void*>(*site.slot).load(std::memory_order_acquire);
        if (now != expected) {
            if (fresh) {
                m_slots.erase(site.slot);
            }
            char text[200];
            std::snprintf(text, sizeof text,
                          "the word at %p was relocated to hold %s's address %p and holds %p now, "
                          "so something other than the loader wrote it",
                          static_cast<void*>(site.slot), site.symbol.c_str(), expected, now);
            error = text;
            return false;
        }
    }
    if (fresh) {
        slot = std::make_unique<Slot>();
        slot->site = site;
        // Captured once, from the first site brought to bind. Reading the slot
        // later would read whatever is selected then.
        slot->original = site.resolved;
    }

    const Generation* displaced = slot->newestLive();
    binding.original = slot->original;
    binding.previous = displaced != nullptr ? displaced->replacement : slot->original;
    binding.id = m_ids != nullptr ? m_ids() : m_nextBinding++;

    slot->generations.push_back(Generation{binding.id, owner, replacement, false});
    if (beforePublish) {
        beforePublish(binding);
    }

    if (!publish(*slot, error)) {
        // The slot was not written, so this generation did not take effect. It
        // is removed so that a later release does not find it.
        slot->generations.pop_back();
        binding = GotBinding{};
        return false;
    }
    return true;
}

bool GotRegistry::holds(const std::uint64_t id) const
{
    const std::lock_guard<std::mutex> held(m_mutex);
    for (const auto& [address, slot] : m_slots) {
        for (const Generation& generation : slot->generations) {
            if (generation.id == id && !generation.released) {
                return true;
            }
        }
    }
    return false;
}

bool GotRegistry::ownerOf(const std::uint64_t id, std::uint64_t& owner) const
{
    const std::lock_guard<std::mutex> held(m_mutex);
    for (const auto& [address, slot] : m_slots) {
        for (const Generation& generation : slot->generations) {
            if (generation.id == id && !generation.released) {
                owner = generation.owner;
                return true;
            }
        }
    }
    return false;
}

bool GotRegistry::release(const std::uint64_t id, std::string& error)
{
    std::vector<std::uint64_t> released;
    return releaseMany({id}, std::nullopt, released, error);
}

bool GotRegistry::unbind(const std::uint64_t id, const std::uint64_t owner, std::string& error)
{
    std::vector<std::uint64_t> released;
    return releaseMany({id}, owner, released, error);
}

bool GotRegistry::releaseMany(const std::vector<std::uint64_t>& ids, std::optional<std::uint64_t> owner,
                              std::vector<std::uint64_t>& released, std::string& error,
                              const std::optional<std::size_t> writeLimit,
                              const std::function<bool(std::string&)>& beforeWrites)
{
    released.clear();
    error.clear();
    const std::lock_guard<std::mutex> held(m_mutex);
    struct Change {
        Slot* slot;
        std::vector<Generation*> generations;
        std::optional<std::size_t> write;
    };
    std::vector<Change> changes;
    std::unordered_set<std::uint64_t> requested;
    for (const std::uint64_t id : ids) {
        if (!requested.insert(id).second) {
            error = "binding " + std::to_string(id) + " is repeated";
            return false;
        }
        Slot* found = nullptr;
        Generation* generation = nullptr;
        for (const auto& [address, slot] : m_slots) {
            const auto matching = std::find_if(slot->generations.begin(), slot->generations.end(),
                                               [id](const Generation& item) { return item.id == id; });
            if (matching != slot->generations.end()) {
                found = slot.get();
                generation = &*matching;
                break;
            }
        }
        if (generation == nullptr || generation->released) {
            error = "binding " + std::to_string(id) + " is not live";
            return false;
        }
        if (owner.has_value() && generation->owner != *owner) {
            error = "binding " + std::to_string(id) + " belongs to another owner";
            return false;
        }
        auto change = std::find_if(changes.begin(), changes.end(),
                                   [found](const Change& item) { return item.slot == found; });
        if (change == changes.end()) {
            changes.push_back({found, {generation}, std::nullopt});
        } else {
            change->generations.push_back(generation);
        }
    }

    std::vector<SlotReleaseWrite> writes;
    for (Change& change : changes) {
        Slot& slot = *change.slot;
        void* const before = slot.newestLive()->replacement;
        const auto remaining = std::find_if(slot.generations.rbegin(), slot.generations.rend(),
                                            [&requested](const Generation& item) {
                                                return !item.released && !requested.contains(item.id);
                                            });
        void* const after = remaining != slot.generations.rend() ? remaining->replacement : slot.original;
        if (before != after) {
            change.write = writes.size();
            writes.push_back({slot.site.slot, before, after});
        }
    }
    if (writeLimit && writes.size() > *writeLimit) {
        error = "atomic release would change a raw GOT slot and another destination; "
                "these readers do not share one publication point";
        return false;
    }
    if (beforeWrites && !beforeWrites(error)) return false;
    const bool okay = writeSlotReleases(writes, error, m_protect);
    std::unordered_set<std::uint64_t> committed;
    for (const Change& change : changes) {
        const SlotReleaseWrite* write = change.write.has_value() ? &writes[*change.write] : nullptr;
        if (write != nullptr && write->leftWritable) {
            recordWritablePage(write->slot);
        }
        if (okay || (write != nullptr && write->leftReleased)) {
            for (Generation* generation : change.generations) {
                generation->released = true;
                committed.insert(generation->id);
            }
        }
    }
    for (const auto id : ids) {
        if (committed.contains(id)) {
            released.push_back(id);
        }
    }
    if (!okay && !released.empty()) {
        error += "; recovery left these bindings released:";
        for (const auto id : released) {
            error += " " + std::to_string(id);
        }
    }
    return okay;
}

void GotRegistry::recordWritablePage(void** slot)
{
    m_pagesLeftWritable.insert(pageBase(reinterpret_cast<std::uintptr_t>(slot), pageSize()));
}

GotSlotStatus GotRegistry::describeSlot(const Slot& slot) const
{
    GotSlotStatus result;
    result.caller = slot.site.caller;
    result.symbol = slot.site.symbol;
    result.kind = slot.site.kind;
    result.original = slot.original;
    if (m_pagesLeftWritable.contains(pageBase(reinterpret_cast<std::uintptr_t>(slot.site.slot), pageSize()))) {
        // One permission change affects every registered word on the page.
        // Check the mapping in case its permissions have since been repaired.
        int protection = 0;
        std::string ignored;
        result.mappingLeftWritable = !pageProtectionOf(slot.site.slot, protection, ignored)
            || (protection & PROT_WRITE) != 0;
    }
    if (const Generation* live = slot.newestLive()) {
        result.selected = live->replacement;
        result.selectedBinding = live->id;
        result.selectedOwner = live->owner;
    } else {
        result.selected = slot.original;
    }
    for (const Generation& generation : slot.generations) {
        if (!generation.released) {
            ++result.liveBindings;
        }
    }
    return result;
}

bool GotRegistry::statusOf(void** const slot, GotSlotStatus& into) const
{
    const std::lock_guard<std::mutex> held(m_mutex);
    const auto found = m_slots.find(slot);
    if (found == m_slots.end()) {
        return false;
    }
    into = describeSlot(*found->second);
    return true;
}

std::vector<GotSlotStatus> GotRegistry::status() const
{
    std::vector<GotSlotStatus> all;
    const std::lock_guard<std::mutex> held(m_mutex);
    all.reserve(m_slots.size());
    for (const auto& [address, slot] : m_slots) {
        all.push_back(describeSlot(*slot));
    }
    return all;
}

} // namespace runtime_agent
