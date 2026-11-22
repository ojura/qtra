#include "agent/got_registry.h"

#include <atomic>
#include <cstdio>

namespace runtime_agent {

GotRegistry& GotRegistry::instance()
{
    // Never destroyed. See the header: slots in loaded objects name what this
    // holds the originals for, and they outlive everything that asked.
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

bool GotRegistry::publish(Slot& slot, std::string& error)
{
    const Generation* live = slot.newestLive();
    void* const wanted = live != nullptr ? live->replacement : slot.original;

    const SlotWriteResult written = live != nullptr
        ? redirectGotSlot(slot.site, wanted, m_protect)
        : restoreGotSlot(slot.site, m_protect);

    if (written.outcome == SlotWriteOutcome::WrittenProtectionNotRestored) {
        // The slot names what it was asked to. What is wrong is a page that
        // should not be writable, which putting back needs no store, so this is
        // recorded and reported and not treated as the write having failed.
        slot.mappingLeftWritable = true;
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
        error = "the replacement does not begin with the marker an indirect branch is "
                "allowed to land on, and every way of reaching a slot's destination is an "
                "indirect branch. Build it with branch protection, or say the process is "
                "not checking";
        return false;
    }

    const std::lock_guard<std::mutex> held(m_mutex);

    std::unique_ptr<Slot>& slot = m_slots[site.slot];
    const bool fresh = slot == nullptr;
    // A word holding a function's address is resolved as what the loader wrote
    // there. While no binding is live on it, it holds that, as the loader left
    // it or as this registry put it back at the last release; one that holds
    // something else was written by something this registry does not know, and
    // selecting over it would hand that value to every replacement as the
    // original. A slot's record outlives its last binding, so the check is
    // made for every binding that finds none live, not only the first ever.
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
        // Captured once, from the first site anybody brought. Reading it again
        // later would read whatever is selected now.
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
        // Nothing was written, so this generation never took effect and is not
        // left behind for a later release to trip over.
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
    std::uint64_t owner = 0;
    {
        const std::lock_guard<std::mutex> held(m_mutex);
        for (const auto& [address, slot] : m_slots) {
            for (const Generation& generation : slot->generations) {
                if (generation.id == id) {
                    owner = generation.owner;
                }
            }
        }
    }
    return unbind(id, owner, error);
}

bool GotRegistry::unbind(const std::uint64_t id, const std::uint64_t owner, std::string& error)
{
    error.clear();
    const std::lock_guard<std::mutex> held(m_mutex);

    for (auto& [address, slot] : m_slots) {
        for (Generation& generation : slot->generations) {
            if (generation.id != id) {
                continue;
            }
            if (generation.owner != owner) {
                error = "this binding belongs to another owner";
                return false;
            }
            if (generation.released) {
                error = "this binding was already released";
                return false;
            }
            // What the slot names now, against what it should name once this
            // generation is gone. Releasing a buried binding leaves that answer
            // the same, and a slot that already names the right address needs no
            // write, so such a release succeeds whatever the page permissions
            // are.
            const Generation* const selected = slot->newestLive();
            void* const naming = selected != nullptr ? selected->replacement : slot->original;

            generation.released = true;

            const Generation* const remaining = slot->newestLive();
            void* const wanted =
                remaining != nullptr ? remaining->replacement : slot->original;
            if (wanted == naming) {
                return true;
            }

            if (!publish(*slot, error)) {
                // The slot still names this generation's replacement, so this
                // generation is still what runs. Recording it as released would
                // leave status describing a predecessor the process never
                // reaches, and a second attempt refusing as already released
                // with the slot still pointing here.
                generation.released = false;
                return false;
            }
            return true;
        }
    }
    error = "no such binding";
    return false;
}

bool GotRegistry::statusOf(void** const slot, GotSlotStatus& into) const
{
    const std::lock_guard<std::mutex> held(m_mutex);
    const auto found = m_slots.find(slot);
    if (found == m_slots.end()) {
        return false;
    }
    const Slot& held_slot = *found->second;
    into = GotSlotStatus{};
    into.caller = held_slot.site.caller;
    into.symbol = held_slot.site.symbol;
    into.kind = held_slot.site.kind;
    into.original = held_slot.original;
    into.mappingLeftWritable = held_slot.mappingLeftWritable;
    if (const Generation* live = held_slot.newestLive(); live != nullptr) {
        into.selected = live->replacement;
        into.selectedBinding = live->id;
        into.selectedOwner = live->owner;
    } else {
        into.selected = held_slot.original;
    }
    for (const Generation& generation : held_slot.generations) {
        if (!generation.released) {
            ++into.liveBindings;
        }
    }
    return true;
}

std::vector<GotSlotStatus> GotRegistry::status() const
{
    std::vector<GotSlotStatus> all;
    const std::lock_guard<std::mutex> held(m_mutex);
    all.reserve(m_slots.size());
    for (const auto& [address, slot] : m_slots) {
        GotSlotStatus one;
        one.caller = slot->site.caller;
        one.symbol = slot->site.symbol;
        one.kind = slot->site.kind;
        one.original = slot->original;
        one.mappingLeftWritable = slot->mappingLeftWritable;
        if (const Generation* live = slot->newestLive(); live != nullptr) {
            one.selected = live->replacement;
            one.selectedBinding = live->id;
            one.selectedOwner = live->owner;
        } else {
            one.selected = slot->original;
        }
        for (const Generation& generation : slot->generations) {
            if (!generation.released) {
                ++one.liveBindings;
            }
        }
        all.push_back(std::move(one));
    }
    return all;
}

} // namespace runtime_agent
