#pragma once

// PatchService replaces any function of the running host, on behalf of a module
// or of the protocol.
//
// The registry owns what is installed at each entry, and each manager owns the
// generations of its entry. PatchService decides, for a function that was not
// prepared for patching, how its entry can be redirected and how the one write
// needed for that is made safe, and it binds several targets as one set.
//
// The target is a function's entry, found in the dynamic symbol table or in the
// .symtab of the object that contains the function (elf_object.h), so a static
// function, a function in an anonymous namespace and a function hidden by a
// version script are targets as well as exported ones.
//
// The ways to redirect an entry, in the order tried:
//   - a prepared area, reserved by -fpatchable-function-entry when the
//     function's translation unit was compiled (resolvePatchSite);
//   - the prologue relocation: the opening instructions are moved to a copy
//     near the function, and a jump through a word is written over them
//     (planPrologueRelocation). From the build it only needs the function's
//     extent, and the dynamic symbol table or the .symtab provides that, so
//     it works on a host as it was already built.
// A function that cannot be redirected either way is refused, and the refusal
// says why each way failed and what would make one of them possible.
//
// The ways to make the write safe, in the order tried:
//   - at a request boundary, when the build's coverage manifest declares or
//     proves that every caller of the target runs on the patching thread:
//     that thread is then the only one that could be inside the entry, and it
//     is the thread making the write;
//   - spin-and-drain (spin_drain.h): it does not need a claim about the
//     callers, and it does not stop any thread.
//
// Whether a replacement reaches every call is a separate question, answered by
// the manifest's coverage record for the target. A target whose coverage is
// not complete is refused unless the caller accepts incomplete coverage.
//
// All of it runs on one thread, the thread that answers the agent's requests,
// because the managers are not guarded and an entry has one writer.

#include "agent/agent_abi.h"
#include "agent/coverage_manifest.h"
#include "agent/patch_manager.h"
#include "agent/patch_site.h"
#include "agent/prologue_relocation.h"
#include "agent/got_registry.h"
#include "agent/spin_drain.h"
#include "agent/trap_gateway.h"

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QString>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

class QThread;

namespace runtime_agent {

class EntryWrite;
class GotRegistry;

struct PatchRequest {
    void* target = nullptr;
    void* replacement = nullptr;
};

class PatchService final {
public:
    // The service exists for the life of the process and is never destroyed,
    // like PatchRegistry: the service uses the registry's entries.
    [[nodiscard]] static PatchService& instance();

    // A test fixture can pass its own GotRegistry, with a protection call under
    // the test's control.
    explicit PatchService(GotRegistry& registry) : m_slots(registry) {}

    // Sets the patching thread. Without a call, patching runs on the
    // application's main thread.
    void setPatchingThread(QThread* thread) noexcept { m_thread = thread; }

    // The observer is called after any binding is selected or released, with
    // the entry whose selection changed, so an application can show the
    // change, for example in its window. There is one observer; a later
    // registration replaces the earlier one.
    void setObserver(std::function<void(void* entry)> observer) { m_observer = std::move(observer); }

    // Binds every request or none. Returns RUNTIME_AGENT_PATCH_OK and fills
    // out[i] for each request, or returns a negative RUNTIME_AGENT_PATCH_BIND_*
    // code, with failedIndex set to the index of the refused request and error
    // set to the reason. out[i] is filled, and beforeSelect, when given, is
    // called with out, before any replacement is selected, so a replacement
    // can read its original from either from its first call.
    //
    // Gateways installed for the set stay installed when a later member is
    // refused: a gateway that selects the original runs the original, and
    // writing the entry back would be a second write that leaves the function
    // running the same code.
    [[nodiscard]] std::int32_t bind(const std::vector<PatchRequest>& requests,
                                    std::uint64_t owner,
                                    bool acceptIncompleteCoverage,
                                    std::vector<PatchBinding>& out,
                                    std::size_t& failedIndex,
                                    QString& error,
                                    const std::function<void(const std::vector<PatchBinding>&)>&
                                        beforeSelect = {});

    // Checks that every binding is live and owned by owner before releasing
    // any. When a release fails, it restores the original selections and
    // permissions, or reports which of them were not restored.
    [[nodiscard]] std::int32_t unbind(const std::vector<std::uint64_t>& bindingIds,
                                      std::uint64_t owner,
                                      QString& error);

    [[nodiscard]] std::int32_t unbind(const std::vector<std::uint64_t>& bindingIds,
                                      std::uint64_t owner, std::vector<std::uint64_t>& released,
                                      QString& error);

    // Releases bindings whoever owns them. released lists the bindings that
    // were released, also when recovery failed. With removeGateways, the
    // original bytes are put back after a successful release at every entry
    // left without a live binding; error can then report cleanup problems even
    // when every binding was released.
    [[nodiscard]] std::int32_t release(const std::vector<std::uint64_t>& bindingIds,
                                       bool removeGateways,
                                       std::vector<std::uint64_t>& released,
                                       QString& error, bool requireAtomic = false);

    // Releases every live binding on one entry, in the same way as release.
    [[nodiscard]] std::int32_t releaseEntry(void* entry,
                                            bool removeGateways,
                                            std::vector<std::uint64_t>& released,
                                            QString& error);

    // The build's decision about replacing one target, for status.
    [[nodiscard]] CoverageDecision coverageFor(void* target);

    // Reports the effect of binding a replacement for target at its entry,
    // decided as bind decides it and without writing: how the entry would be
    // redirected and how the write would be made safe, or bind's refusal (code
    // and error). Whether a replacement can be reached from a prepared area
    // depends on the replacement, so bind checks that.
    [[nodiscard]] QJsonObject check(void* target);

    // The answer of patch.check for one item that identifies a function on
    // its own (functionRequestFrom, function_json.h): check's answer with the
    // coverage decision added (coverage, allow, reason), or, when the item does
    // not identify a function, the item's symbol with the code and error. The
    // host's patch.check command answers with this.
    [[nodiscard]] QJsonObject checkNamed(const QJsonValue& named);

    // Lists every redirected slot, every trap gateway and every entry with a
    // gateway: the symbol, how the entry was redirected and the admission of
    // the write, and the bindings that are live on it.
    [[nodiscard]] QJsonArray entries();

    // Redirects a function by a trap gateway (trap_gateway.h): one INT3 over
    // its first instruction, for a function refused by the jump redirect
    // because of a one-byte first instruction, a branch into the bytes to be
    // covered by the jump (other than to the first instruction), or an
    // indirect jump accepted by the caller. Every call then goes through the
    // kernel and costs a few microseconds.
    //
    // flags are the module ABI's flags. The coverage decision applies as for
    // bind, with RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE. The INT3 is written
    // under the rules of trap_gateway.h: for the threads that enter the
    // function, the evidence is RUNTIME_AGENT_PATCH_ENTERED_ONLY_ON_BINDING_THREAD
    // or the caller domain in the coverage manifest, and an indirect jump in
    // the body needs RUNTIME_AGENT_PATCH_ACCEPT_INDIRECT_JUMPS.
    //
    // Bindings on one trap entry stack like those on a jump entry:
    // out.original is the function's own code, out.previous is the destination
    // displaced by the binding, and the bindings may be released in any order.
    // They are released by unbind or release like an entry's, and release with
    // removeGateways puts the byte back once every binding has been released.
    // entries() lists the trap with kind "trap" and the evidence used for the
    // install.
    [[nodiscard]] std::int32_t bindTrap(void* target,
                                        void* replacement,
                                        std::uint64_t owner,
                                        std::uint32_t flags,
                                        PatchBinding& out,
                                        QString& error,
                                        const std::function<void(const PatchBinding&)>&
                                            beforeSelect = {});

    // Redirects one slot of the global offset table: the loaded object whose
    // path ends in caller calls symbol in another object through this slot.
    // The redirect is one aligned store and does not write code, so the rules
    // about the target's first instructions do not apply. Every call made by
    // the caller through the slot goes to replacement. out.original holds the
    // slot's initial value, written by the loader: the function itself.
    // out.previous holds the destination displaced by the binding. The
    // binding's id comes from the counter shared with entries; the binding is
    // released by unbind or release like an entry's, and entries() lists it
    // with kind "slot". When symbol is spelled "&name", the call redirects the
    // caller's data word that holds the function's address instead
    // (resolveGotSlots, got_site.h). The caller reaches replacement by an
    // indirect branch, so where the build turned on branch tracking, the
    // replacement has to begin with a landing pad, as an entry's replacement
    // has to.
    [[nodiscard]] std::int32_t bindSlot(const QString& caller,
                                        const QString& symbol,
                                        void* replacement,
                                        std::uint64_t owner,
                                        PatchBinding& out,
                                        QString& error,
                                        const std::function<void(const PatchBinding&)>&
                                            beforeSelect = {});

    // Returns the name of the function whose entry is at this address, from
    // the dynamic symbol table or the containing object's .symtab (functionAt,
    // elf_object.h), or an empty string.
    [[nodiscard]] static QString symbolAt(const void* address);

    // Returns the function identified by a request's symbol, object and
    // offset fields, read by the shared parser of those fields
    // (functionRequestFrom, function_json.h): an address is used as it is, and
    // a name is resolved by resolveFunction, first as a dynamic symbol and then
    // in the .symtab of the object. Returns null with error set when the fields
    // do not identify a function, there is no such function, or the name is
    // ambiguous.
    [[nodiscard]] static void* targetFrom(const QJsonValue& symbol, const QJsonValue& object,
                                          const QJsonValue& offset, QString& error);
    // The same for a value that identifies a function on its own: a symbol, or
    // an object {symbol, object, offset}.
    [[nodiscard]] static void* targetFrom(const QJsonValue& named, QString& error);

    // Describes the function at address as status reports it: symbol,
    // symbolTable, offset, size, object, objectBuildId, symbolsReadBy (how its
    // file was opened, or why it was not) and clones (copies of the function
    // made by the compiler; calls into them do not pass through this entry),
    // or symbolError when the address does not resolve to a symbol.
    [[nodiscard]] static QJsonObject describeFunction(const void* address);

private:
    GotRegistry& m_slots;

    [[nodiscard]] QThread* patchingThread() const;
    [[nodiscard]] bool onPatchingThread(QString& error) const;

    // How an entry would be redirected, and whether the write can be made safe
    // in the way chosen by `write` (EntryWrite in patch_service.cpp decides
    // that for every write at an entry: installing, checking and removing).
    struct EntryRoute {
        bool prepared = false;
        PatchSite site;
        ProloguePlan plan;
        void* patchAddress = nullptr;
        std::size_t writtenBytes = 0;
    };
    [[nodiscard]] std::int32_t routeEntry(void* target,
                                          const QString& name,
                                          const EntryWrite& write,
                                          EntryRoute& route,
                                          QString& error) const;
    // Puts a relocated entry's own bytes back, with the write made safe in the
    // way EntryWrite chooses for that entry.
    [[nodiscard]] bool removeGateway(void* entry, std::string& why);
    void recordWrite(void* entry, const EntryWrite& write);
    [[nodiscard]] std::int32_t prepareEntry(void* target,
                                            const QString& symbol,
                                            const CoverageDecision& decision,
                                            void* replacement,
                                            QString& error);
    [[nodiscard]] PatchManager* managerHolding(std::uint64_t bindingId) const;
    [[nodiscard]] QJsonArray slotEntries();

    // Trap gateways and their bindings, newest last.
    struct TrapGeneration {
        std::uint64_t id = 0;
        std::uint64_t owner = 0;
        void* replacement = nullptr;
        bool released = false;
    };
    struct TrapEntry {
        TrapGateway gateway;
        bool installed = false;
        std::vector<TrapGeneration> generations;
        [[nodiscard]] const TrapGeneration* newestLive(
            const std::unordered_set<std::uint64_t>* excluded = nullptr) const;
    };
    [[nodiscard]] TrapEntry* trapHolding(std::uint64_t bindingId) const;
    [[nodiscard]] std::int32_t releaseBindings(const std::vector<std::uint64_t>& bindingIds,
                                               std::optional<std::uint64_t> owner, bool removeGateways,
                                               std::vector<std::uint64_t>& released, QString& error,
                                               bool requireAtomic = false);
    [[nodiscard]] QJsonArray trapEntries();
    QHash<void*, std::shared_ptr<TrapEntry>> m_traps;

    QThread* m_thread = nullptr;
    std::function<void(void*)> m_observer;

    // The outcome of each entry's one write, for status: how long arriving
    // threads were held, how long the drain took, and how many other threads
    // were observed.
    struct WriteRecord {
        qint64 heldMicroseconds = 0;
        qint64 drainedMicroseconds = 0;
        qint64 threadsObserved = 0;
        // The thread cleared last by the drain, and the rule that cleared it.
        LastCleared lastCleared;
    };
    QHash<void*, WriteRecord> m_writes;
};

} // namespace runtime_agent
