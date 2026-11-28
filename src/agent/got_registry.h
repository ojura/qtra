#pragma once

// GotRegistry owns every redirected slot and decides the slot's destination
// when several callers redirect it.
//
// Each function in got_site.h makes one store into a site held by the caller.
// That redirects a call, but it does not work for two callers, for one caller
// redirecting twice, or for a caller that releases its redirect while another
// caller still uses the slot:
//
//   Resolving again after a redirect reads the replacement and records it as
//   the original, so restoring from that site installs the replacement
//   permanently.
//
//   Restoring from an older site overwrites a newer redirect, and the module
//   that made the newer redirect is not told.
//
//   A site does not record which caller made a redirect, so a release from
//   another caller is not refused.
//
// So each slot has one owner for the life of the process: its record in this
// registry. The record captures the loader's value once and does not capture
// it again. Every redirect after that is a generation in an ordered list of
// the callers' requests, and the slot holds the replacement of the newest
// live generation. Releases are safe in any order: releasing a generation
// that is not selected leaves the slot as it is, and releasing the selected
// one selects the newest earlier generation still live, or the original when
// every earlier generation is released.
//
// Patched entries order their bindings by the same rule, so that their
// releases are safe in any order too, but in separate code: an entry's owner
// (PatchManager) also holds saved bytes, a quiescence lease and a write
// admission, while a slot's record holds only its site, its original and its
// generations. The two share only the ordering rule, and that rule is small
// enough that writing it twice is clearer than one type serving both.

#include "agent/got_site.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace runtime_agent {

// GotRegistry::bind returns this to a caller that redirects a slot.
struct GotBinding {
    std::uint64_t id = 0;

    // The loader's value of the slot. A replacement calls it to reach the
    // replaced function. It is the same for every generation on a slot,
    // because it is captured once.
    void* original = nullptr;

    // The destination displaced by this binding: the original when the slot
    // held the original. A replacement that chains to the displaced binding
    // calls this instead.
    void* previous = nullptr;
};

// The current state of one slot, for reporting.
struct GotSlotStatus {
    CallerIdentity caller;
    std::string symbol;
    CallKind kind = CallKind::ProcedureLinkageTable;
    void* original = nullptr;
    void* selected = nullptr;

    // Zero when every binding is released and the slot holds the original
    // again.
    std::uint64_t selectedBinding = 0;
    std::uint64_t selectedOwner = 0;
    std::size_t liveBindings = 0;

    // Whether a write left the page writable when the loader had mapped it
    // read-only. The slot holds the requested value; only the permission is
    // wrong, and restoring it does not need a store into the slot.
    bool mappingLeftWritable = false;
};

// Whether a replacement has to begin with a landing pad (ENDBR64).
enum class LandingPadRule {
    // Refuse a replacement without one. Every way of reaching a slot's
    // destination is an indirect branch, so a replacement that begins with
    // ENDBR64 works whether or not the process enforces indirect branch
    // tracking.
    Required,

    // Accept a replacement without one. A caller that knows its process does
    // not enforce branch tracking chooses this to avoid rebuilding the
    // replacement.
    NotChecked,
};

class GotRegistry final {
public:
    // The function that changes permissions is a parameter, so a test can
    // reach the outcome where the slot holds the replacement and the page's
    // permissions could not be put back. A running application does not pass
    // one.
    explicit GotRegistry(SlotProtectFunction protect = nullptr) noexcept
        : m_protect(protect)
    {
    }

    GotRegistry(const GotRegistry&) = delete;
    GotRegistry& operator=(const GotRegistry&) = delete;

    // Returns the registry shared by every caller. It is allocated once and
    // not destroyed.
    //
    // Slots in loaded objects hold the replacements registered here, and the
    // loaded objects outlive every caller that asked for a redirect.
    // Destroying the registry at exit would drop the originals while those
    // slots still hold replacements.
    [[nodiscard]] static GotRegistry& instance();

    // Points a slot at a replacement, on behalf of an owner.
    //
    // The first call for a slot captures the loader's value. Later calls add a
    // generation and keep the captured value, so resolving again after a
    // redirect does not record a replacement as the original.
    //
    // owner identifies the caller, and a release is checked against it.
    [[nodiscard]] bool bind(const GotSite& site,
                            void* replacement,
                            std::uint64_t owner,
                            LandingPadRule rule,
                            GotBinding& binding,
                            std::string& error,
                            // Called with the binding before the slot holds
                            // the replacement, so that a caller can give the
                            // module its original before the first call
                            // reaches the replacement.
                            const std::function<void(const GotBinding&)>& beforePublish = {});

    // Releases one binding.
    //
    // Releases are safe in any order: releasing a binding that is not selected
    // leaves the slot as it is, and releasing the selected one selects the
    // newest earlier binding still live, or the original when every earlier
    // binding is released.
    [[nodiscard]] bool unbind(std::uint64_t id, std::uint64_t owner, std::string& error);

    // Returns the current state of every slot bound by this registry.
    [[nodiscard]] std::vector<GotSlotStatus> status() const;

    // Sets the source of binding ids. By default the registry uses its own
    // counter; a process that also binds entries passes the entries' counter
    // (PatchManager::takeBindingId), so that an id identifies one binding
    // across both.
    void setIdSource(std::uint64_t (*ids)()) noexcept { m_ids = ids; }

    // holds reports whether this registry handed out the id and the binding is
    // still live. release releases a binding regardless of its owner, for the
    // operator's release (patch.release).
    [[nodiscard]] bool holds(std::uint64_t id) const;
    [[nodiscard]] bool release(std::uint64_t id, std::string& error);

    // Releases a set after checking all of it, with one final store per
    // affected slot. released lists the bindings that were released: all of
    // them on success, and after a failed write, those that recovery left
    // released. writeLimit and beforeWrites are checked after validation and
    // before any slot or page permission is changed.
    [[nodiscard]] bool releaseMany(const std::vector<std::uint64_t>& ids,
                                   std::optional<std::uint64_t> owner,
                                   std::vector<std::uint64_t>& released, std::string& error,
                                   std::optional<std::size_t> writeLimit = std::nullopt,
                                   const std::function<bool(std::string&)>& beforeWrites = {});

    // Finds the owner of a live binding, so that a set of releases can be
    // checked as a whole before any is made. Returns false when the id is not
    // live.
    [[nodiscard]] bool ownerOf(std::uint64_t id, std::uint64_t& owner) const;

    // Fills into with one slot's state. Returns false when this registry has
    // not bound the slot.
    [[nodiscard]] bool statusOf(void** slot, GotSlotStatus& into) const;

    // A generation as recorded by a GotRegistry of an earlier host build (the
    // historical owner), captured while its writers were stopped. These fields
    // describe words that are already installed; importing them does not store
    // to those words or change page permissions.
    struct Generation {
        std::uint64_t id = 0;
        std::uint64_t owner = 0;
        void* replacement = nullptr;
        bool released = false;
    };

    struct HistoricalSlot {
        GotSite site;
        void* original = nullptr;
        bool mappingLeftWritable = false;
        std::vector<Generation> generations;
    };

    // Builds a registry from the historical owner's slots. It uses the
    // historical owner's external id source (ids) when there was one, and
    // otherwise continues from its next local id. It returns null with error
    // set when the slots' addresses, the binding ids or a word's current value
    // do not match the records. The caller keeps the historical owner until
    // every user of it has moved to the new registry.
    [[nodiscard]] static std::unique_ptr<GotRegistry> stageHistorical(
        std::vector<HistoricalSlot> slots, std::uint64_t nextLocalId,
        std::uint64_t (*ids)(), SlotProtectFunction protect, std::string& error);

private:
    struct Slot {
        GotSite site;
        void* original = nullptr;
        std::vector<Generation> generations;

        [[nodiscard]] const Generation* newestLive() const noexcept;
    };

    [[nodiscard]] bool publish(Slot& slot, std::string& error);
    void recordWritablePage(void** slot);
    [[nodiscard]] GotSlotStatus describeSlot(const Slot& slot) const;

    SlotProtectFunction m_protect = nullptr;
    mutable std::mutex m_mutex;
    std::unordered_map<void**, std::unique_ptr<Slot>> m_slots;
    std::unordered_set<std::uintptr_t> m_pagesLeftWritable;
    std::uint64_t m_nextBinding = 1;
    std::uint64_t (*m_ids)() = nullptr;
};

} // namespace runtime_agent
