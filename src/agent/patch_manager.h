#pragma once

// PatchManager owns the gateway installed at one entry and the bindings made
// through it, and it selects the entry's destination from those bindings. Its
// code does not depend on the application being patched: it is given a
// resolved site, an untyped replacement address, and a quiescer that can stop
// execution.

#include "agent/entry_hotpatch.h"
#include "agent/gateway_record.h"
#include "agent/patch_site.h"
#include "agent/prologue_relocation.h"
#include "agent/quiescence.h"
#include "agent/write_admission.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace runtime_agent {

// The state of one entry's bytes and of its selection. A gateway that selects
// its continuation runs the original function (GatewayOriginal), so an entry
// can be rewritten while the original function is still what executes.
//
// Releasing every binding returns the entry to GatewayOriginal and leaves the
// gateway installed: removing it would need another code write with the same
// hazards as the install, and a caller that asks to stop a replacement is not
// asking for that. removeGateway takes a relocated gateway out on request and
// returns the entry to NoGateway; a gateway in a prepared area stays (see
// removeGateway).
enum class PatchState {
    NoGateway,
    GatewayOriginal,
    GatewayReplacement,
};

[[nodiscard]] const char* describe(PatchState state) noexcept;

// The result of binding a replacement.
struct PatchBinding {
    std::uint64_t id = 0;

    // The address that reaches the original function without going through
    // the gateway again, so a replacement can call it. Under CET it begins with
    // ENDBR64, so it is a valid target of an indirect branch.
    void* original = nullptr;

    // The destination this binding displaced: the original function when no
    // other replacement was selected. A replacement that chains to the one
    // before it calls this.
    void* previous = nullptr;
};

enum class PatchUnbindResult {
    Released,
    NotLive,
    WrongOwner,
};

// The answer to whether a binding can be released, given without releasing it,
// so a caller can check a whole set before changing any member of it.
enum class PatchUnbindCheck {
    Releasable,
    NotLive,
    WrongOwner,
};

struct PatchStatus {
    PatchState state = PatchState::NoGateway;
    std::optional<PatchSite> site;
    void* replacement = nullptr;
    void* slotAddress = nullptr;

    // The admission of the write that installed the gateway, as recorded when
    // the write happened. Empty until a gateway is installed, and again after
    // removeGateway.
    std::optional<LiveTextWriteAdmission> installedUnder;
    // The process's thread count when the gateway was installed. Absent when
    // the count could not be read, and that is different from a count of zero:
    // a live process always has at least one thread.
    std::optional<std::size_t> threadsAtInstall;

    // Whether the page that holds the gateway is still writable, because
    // making it executable again failed after the bytes were copied.
    //
    // The gateway itself is complete and correct, because the write copies
    // either all of its bytes or none of them. So the entry works, and only a
    // permission has to be put back; that needs neither a code write nor a
    // stop.
    bool mappingLeftWritable = false;

    // The binding whose replacement is selected, and the module that owns it.
    // Zero when the entry selects the original.
    std::uint64_t selectedBinding = 0;
    std::uint64_t selectedOwner = 0;
    std::size_t liveBindings = 0;
};

class PatchManager final {
public:
    // The writer is passed in, so a test can reach the state where the bytes
    // were copied and the mapping was not made executable again, and the
    // product does not need a way to request that state.
    //
    // The manager shares ownership of its writer, so the writer is not
    // destroyed before the manager. The state left behind by a gateway outlasts
    // every caller that asked for the install.
    //
    // A null writer is refused with an exception in every build. An assert
    // would let a release build dereference the null writer on the first
    // write, and the release build is where a failed install matters most.
    explicit PatchManager(std::shared_ptr<TextWriter> writer = processTextWriter())
        : m_write(std::move(writer))
    {
        if (m_write == nullptr) {
            throw std::invalid_argument("a patch manager needs something to write with");
        }
    }

    PatchManager(const PatchManager&) = delete;
    PatchManager& operator=(const PatchManager&) = delete;

    // Does not write, and does not free the gateway's record: the installed
    // gateway keeps loading its destination from the record after the manager
    // is gone, so freeing the record would leave every later call loading from
    // released storage.
    ~PatchManager();

    // Writes the gateway into the entry. installGateway,
    // installRelocatedGateway and removeGateway are the operations here that
    // change bytes, so they are the ones that take a quiescer, and the two
    // install methods also take the admission of the write.
    //
    // Valid only while the entry has no gateway. A replacement is not
    // required: installing early, before anything wants to replace the
    // function, is only a write, and the coverage question does not arise yet.
    //
    // A write that changes the bytes and then fails to make the mapping
    // executable again leaves a complete, working gateway on a page that is
    // still writable. That is reported and is not a failure: the writer copies
    // either the whole gateway or none of it, so the entry is not left
    // half-written, and putting the permissions back needs neither a code
    // write nor a stop.
    //
    // writer, when given, makes this one write in place of the manager's own
    // writer, for a caller whose way of keeping threads out of the bytes is the
    // write itself (SpinAndDrain).
    [[nodiscard]] bool installGateway(const PatchSite& site,
                                      const LiveTextWriteAdmission& admission,
                                      Quiescer& quiescer,
                                      std::string& error,
                                      TextWriter* writer = nullptr);

    // Installs at an entry that reserved no space, by moving its opening
    // instructions and writing a jump that reads its destination from a word
    // placed near the entry.
    //
    // The result works like the arrangement left behind by installGateway,
    // and the code after the install treats the two alike: choosing the code
    // that runs is one aligned store into a word, releasing falls back to the
    // destination selected before, and a replacement chains by calling the
    // word's previous destination. So bind, unbind and the generation rules
    // are shared and not repeated.
    //
    // The two differ in the original. A prepared entry's continuation runs the
    // rest of its own function; a relocated entry's continuation is a copy of
    // the moved instructions, and the copy then jumps into the rest of the
    // function.
    [[nodiscard]] bool installRelocatedGateway(const ProloguePlan& plan,
                                               const LiveTextWriteAdmission& admission,
                                               Quiescer& quiescer,
                                               std::string& error,
                                               TextWriter* writer = nullptr);

    // Selects the destination of the entry's jump, and records the owner of
    // the binding.
    //
    // Requires a gateway, and does not write code: it makes one aligned store
    // into the slot, and every call reads either the old destination or the
    // new one. So it takes neither an admission nor a quiescer. A reader of a
    // call to bind knows that the function's text does not change, and that is
    // the reason binding is separate from installation.
    //
    // owner identifies the module that owns the binding, so a release can be
    // checked against it: unbind refuses a caller that does not own the
    // binding.
    [[nodiscard]] bool bind(void* replacement,
                            std::uint64_t owner,
                            PatchBinding& binding,
                            std::string& error);

    // prepareBinding and commitBinding do what bind does in two steps, for a
    // caller that has to give the original and the previous destination to the
    // replacement before any call can reach it, or that selects several
    // entries together. prepareBinding checks and fills binding and does not
    // change any state; commitBinding selects. The entry must not be bound or
    // released by anything else in between, and that holds because patching
    // runs on one thread (patch_registry.h).
    [[nodiscard]] bool prepareBinding(void* replacement,
                                      PatchBinding& binding,
                                      std::string& error) const;
    void commitBinding(const PatchBinding& binding, void* replacement, std::uint64_t owner);

    [[nodiscard]] PatchUnbindCheck checkUnbind(std::uint64_t id,
                                               std::uint64_t owner) const noexcept;

    // The bindings that are still live, oldest first, each with the module that
    // owns it.
    [[nodiscard]] std::vector<std::pair<std::uint64_t, std::uint64_t>> liveBindings() const;

    // Takes a relocated gateway out again, when every binding through it has
    // been released, and puts the function's own opening bytes back. The copy
    // and the word stay mapped, because a thread can still be inside them; the
    // entry is then in its original state (NoGateway), and a later bind
    // installs a new gateway. A gateway in a prepared area stays, and every
    // later bind there is a store. Taking it out would put the area's
    // one-byte NOPs back, and SpinAndDrain refuses to write over a one-byte
    // first instruction, so the next bind there would need a write at a
    // request boundary or a stop of every thread.
    [[nodiscard]] bool removeGateway(Quiescer& quiescer, TextWriter* writer, std::string& error);

    // Returns whether this manager handed out the binding id. Ids are unique
    // across every entry in the process, so the id alone finds its entry.
    [[nodiscard]] bool holds(std::uint64_t id) const noexcept;

    // Returns the next id from the counter shared by every binding, whether
    // of an entry or of a slot (GotRegistry, through PatchService), so an id
    // identifies one binding in the whole process.
    [[nodiscard]] static std::uint64_t takeBindingId() noexcept;

    // Releases one binding.
    //
    // Bindings form a stack, and releasing them out of order is safe: releasing
    // a binding that is not selected leaves the slot alone, and releasing the
    // selected one selects the nearest predecessor that is still live.
    // Otherwise an old module that releases its binding would overwrite a
    // replacement chosen after it.
    [[nodiscard]] PatchUnbindResult unbindWithResult(std::uint64_t id,
                                                     std::uint64_t owner,
                                                     std::string& error);

    // For callers that only distinguish success from failure; unbindWithResult
    // returns the reason as a PatchUnbindResult.
    [[nodiscard]] bool unbind(std::uint64_t id, std::uint64_t owner, std::string& error);

    [[nodiscard]] PatchStatus status() const;
    [[nodiscard]] PatchState state() const noexcept { return m_state; }

    [[nodiscard]] bool replacementSelected() const noexcept
    {
        return m_state == PatchState::GatewayReplacement;
    }

    // The address where a replacement reaches the original without entering
    // the gateway again.
    [[nodiscard]] void* continuation() const noexcept;

private:
    friend class PatchService;

    // PatchService reserves capacity and computes the final destinations
    // before it publishes a set, and then records only the bookkeeping here.
    // PatchService publishes the selection words of the set together.
    void reserveBinding();
    void recordBinding(const PatchBinding& binding, void* replacement, std::uint64_t owner) noexcept;
    void recordRelease(const std::unordered_set<std::uint64_t>& ids) noexcept;
    [[nodiscard]] std::atomic<void*>* selectionWord() noexcept;
    [[nodiscard]] void* destinationWithout(const std::unordered_set<std::uint64_t>& ids) const noexcept;

    // One bound replacement. Kept for the life of the process: the
    // replacement's code is in a module that stays loaded, and a thread can be
    // between the slot load and the jump at any instant.
    struct Generation {
        std::uint64_t id = 0;
        std::uint64_t owner = 0;
        void* replacement = nullptr;
        bool released = false;
    };

    // The newest binding that is still live, or null when every binding has
    // been released.
    [[nodiscard]] const Generation* newestLive(
        const std::unordered_set<std::uint64_t>* excluded = nullptr) const noexcept;
    void publishSelection() noexcept;

    PatchState m_state = PatchState::NoGateway;
    std::shared_ptr<TextWriter> m_write;

    // The admission of the write that installed the gateway, kept for
    // reporting.
    std::optional<LiveTextWriteAdmission> m_installedUnder;

    // The result of a relocated install, when the entry was redirected that
    // way. It is kept because the copy stays mapped and a replacement chains
    // to the copy's address.
    std::optional<RelocatedPrologue> m_relocated;

    // Whether the page that holds the gateway is still writable, because
    // putting its permissions back failed after the bytes were copied. The
    // gateway itself is complete, because the writer copies either all of it
    // or none of it.
    bool m_mappingLeftWritable = false;

    std::unique_ptr<GatewayRecord> m_record;
    std::optional<std::size_t> m_threadsAtInstall;
    std::vector<Generation> m_generations;
};

} // namespace runtime_agent
