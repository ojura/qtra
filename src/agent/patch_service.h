#pragma once

// Replacing any function of the running host, on behalf of a module or the
// protocol.
//
// The registry owns what is installed at each entry and the manager owns its
// generations. This decides, for a function nobody prepared anything for, how
// its entry can be redirected and how the one write that takes is made safe,
// and it binds several targets as one set.
//
// The target is a function's entry, named by the dynamic symbol table or by
// the .symtab of the object it is mapped from (elf_object.h), so a static
// function, one in an anonymous namespace and one a version script hides are
// targets as well as exported ones.
//
// How an entry is redirected, in the order tried:
//   - a prepared area, reserved by -fpatchable-function-entry when its
//     translation unit was compiled (resolvePatchSite);
//   - the prologue relocation: the opening instructions are moved to a copy
//     near the function and a jump through a word written over them
//     (planPrologueRelocation). This needs nothing from the build beyond the
//     function's extent, from the dynamic symbol table or the .symtab, so it
//     reaches a host as it was already built.
// A function reachable by neither is refused, and the refusal says why each
// failed and what would supply one.
//
// How the write is made safe, in the order tried:
//   - at a request boundary, when the build's coverage manifest declares or
//     proves that every caller of the target runs on the patching thread: this
//     thread is then the only one that could be inside the entry, and it is
//     here;
//   - spin-and-drain (spin_drain.h), which needs no claim about callers and
//     stops no thread.
//
// Whether a replacement reaches every call is a separate question, answered by
// the manifest's coverage for the target. A target whose coverage is not
// complete is refused unless the caller accepts incomplete coverage.
//
// All of it runs on one thread, the one the agent answers requests on, because
// the managers are not guarded and an entry has one writer.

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
    // Process lifetime, never destroyed, like the registry whose entries it
    // reaches.
    [[nodiscard]] static PatchService& instance();

    // A private fixture can supply a registry with a controlled protection call.
    explicit PatchService(GotRegistry& registry) : m_slots(registry) {}

    // The thread patching runs on. Defaults to the application's main thread.
    void setPatchingThread(QThread* thread) noexcept { m_thread = thread; }

    // Called after any binding is selected or released, with the entry whose
    // selection changed, so an application can say what its window shows. One
    // observer; a later registration replaces the earlier one.
    void setObserver(std::function<void(void* entry)> observer) { m_observer = std::move(observer); }

    // Binds every request or none. Returns RUNTIME_AGENT_PATCH_OK and fills
    // out[i] for each request, or a negative RUNTIME_AGENT_PATCH_BIND_* code
    // with failedIndex naming the request that was refused and error saying
    // why. out[i], and beforeSelect when given, are filled before any
    // replacement is selected, so a replacement can read its original from
    // either from its first call.
    //
    // Gateways installed for the set stay installed when a later member is
    // refused: a gateway that selects the original runs the original, and
    // writing the entry back would be a second write for nothing.
    [[nodiscard]] std::int32_t bind(const std::vector<PatchRequest>& requests,
                                    std::uint64_t owner,
                                    bool acceptIncompleteCoverage,
                                    std::vector<PatchBinding>& out,
                                    std::size_t& failedIndex,
                                    QString& error,
                                    const std::function<void(const std::vector<PatchBinding>&)>&
                                        beforeSelect = {});

    // Checks liveness and ownership before release. On failure restores the
    // original selections and permissions, or reports what recovery did not restore.
    [[nodiscard]] std::int32_t unbind(const std::vector<std::uint64_t>& bindingIds,
                                      std::uint64_t owner,
                                      QString& error);

    [[nodiscard]] std::int32_t unbind(const std::vector<std::uint64_t>& bindingIds,
                                      std::uint64_t owner, std::vector<std::uint64_t>& released,
                                      QString& error);

    // Releases bindings whoever owns them. released lists the bindings that
    // actually went, including on a recovery failure. removeGateways attempts
    // to put back the opening bytes of idle entries after a successful release;
    // error may report cleanup warnings even when the bindings were all released.
    [[nodiscard]] std::int32_t release(const std::vector<std::uint64_t>& bindingIds,
                                       bool removeGateways,
                                       std::vector<std::uint64_t>& released,
                                       QString& error, bool requireAtomic = false);

    // Every live binding on one entry, released the same way.
    [[nodiscard]] std::int32_t releaseEntry(void* entry,
                                            bool removeGateways,
                                            std::vector<std::uint64_t>& released,
                                            QString& error);

    // What the build decided about replacing one target, for status.
    [[nodiscard]] CoverageDecision coverageFor(void* target);

    // What binding a replacement for target would do at its entry, decided
    // the way bind decides it and without writing anything: how the entry
    // would be redirected and how the write made safe, or the refusal bind
    // would give (code and error). Whether a replacement can be reached from
    // a prepared area depends on the replacement, so it is left to bind.
    [[nodiscard]] QJsonObject check(void* target);

    // patch.check's answer for one item, which names a function on its own
    // (functionRequestFrom, function_json.h): check's answer with the coverage
    // decision added (coverage, allow, reason), or the item's symbol with the
    // code and error when it names no function. The host's patch.check
    // answers with this.
    [[nodiscard]] QJsonObject checkNamed(const QJsonValue& named);

    // Every entry with a gateway: its symbol, how it was redirected and under
    // what, and the bindings live on it.
    [[nodiscard]] QJsonArray entries();

    // Redirects a function by a trap gateway (trap_gateway.h): one INT3 over
    // its first instruction, for a function the jump redirect refuses (a
    // one-byte first instruction, a branch into the bytes the jump would take
    // other than to the first instruction, or an indirect jump the caller
    // accepts). Every call then goes through the kernel, a few microseconds.
    // flags are the module ABI's: the coverage decision applies as for bind,
    // with RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE; the INT3 is written by
    // trap_gateway.h's rules for the threads that enter the function, whose
    // evidence is RUNTIME_AGENT_PATCH_ENTERED_ONLY_ON_BINDING_THREAD or the
    // coverage manifest's caller domain, and for the body, where an indirect
    // jump needs RUNTIME_AGENT_PATCH_ACCEPT_INDIRECT_JUMPS. Bindings on one
    // entry stack as an entry's do: out.original is the function's own code,
    // out.previous what the binding displaced, and they may be released in
    // any order.
    // Released by unbind or release like an entry's; release with
    // removeGateways puts the byte back once none is live; listed in entries()
    // with kind "trap" and what the install rested on.
    [[nodiscard]] std::int32_t bindTrap(void* target,
                                        void* replacement,
                                        std::uint64_t owner,
                                        std::uint32_t flags,
                                        PatchBinding& out,
                                        QString& error,
                                        const std::function<void(const PatchBinding&)>&
                                            beforeSelect = {});

    // Redirects one slot of the global offset table: the word through which
    // the loaded object whose path ends in caller calls symbol in another
    // object. One aligned store, no code written, so no rule about the
    // target's first instructions applies; every call the caller makes through
    // that slot goes to replacement, which reaches what it displaced through
    // out.original. The binding takes its id from the counter entries use, is
    // released by unbind or release like an entry's, and is listed in entries()
    // with kind "slot". symbol spelled "&name" redirects the word of the
    // caller that holds the function's address instead (resolveGotSlots,
    // got_site.h). The caller reaches replacement by an indirect branch,
    // so where the build turned on branch tracking the replacement has to
    // begin with a landing pad, as an entry's replacement has to.
    [[nodiscard]] std::int32_t bindSlot(const QString& caller,
                                        const QString& symbol,
                                        void* replacement,
                                        std::uint64_t owner,
                                        PatchBinding& out,
                                        QString& error,
                                        const std::function<void(const PatchBinding&)>&
                                            beforeSelect = {});

    // The name of the function whose entry is at this address, from the
    // dynamic symbol table or the containing object's .symtab
    // (functionAt, elf_object.h), or empty.
    [[nodiscard]] static QString symbolAt(const void* address);

    // The function a request's symbol, object and offset name, read by the one
    // rule (functionRequestFrom, function_json.h): an address is taken as it is,
    // and a name is resolved by resolveFunction, a dynamic symbol first and
    // then the .symtab of the object. Null with error set when the fields do
    // not name a function, there is no such function, or the name is
    // ambiguous.
    [[nodiscard]] static void* targetFrom(const QJsonValue& symbol, const QJsonValue& object,
                                          const QJsonValue& offset, QString& error);
    // The same for a value that names a function on its own: a symbol, or an
    // object {symbol, object, offset}.
    [[nodiscard]] static void* targetFrom(const QJsonValue& named, QString& error);

    // That function as status reports it: symbol, symbolTable, offset, size,
    // object, objectBuildId, symbolsReadBy (how its file was opened, or why it
    // was not) and clones (copies the compiler made of it, which calls reach
    // without passing through this entry); symbolError when it has none.
    [[nodiscard]] static QJsonObject describeFunction(const void* address);

private:
    GotRegistry& m_slots;

    [[nodiscard]] QThread* patchingThread() const;
    [[nodiscard]] bool onPatchingThread(QString& error) const;

    // How an entry would be redirected, and whether the write can be made
    // safe the way `write` makes it (EntryWrite, in patch_service.cpp, which
    // decides that for every write at an entry: installing, checking,
    // removing).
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
    // Puts a relocated entry's own bytes back, written the way EntryWrite
    // decides for that entry.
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

    // How each entry's one write went, for status: how long arrivals were
    // held and how many other threads were observed.
    struct WriteRecord {
        qint64 heldMicroseconds = 0;
        qint64 drainedMicroseconds = 0;
        qint64 threadsObserved = 0;
        // The thread the drain waited for last, and what cleared it.
        LastCleared lastCleared;
    };
    QHash<void*, WriteRecord> m_writes;
};

} // namespace runtime_agent
