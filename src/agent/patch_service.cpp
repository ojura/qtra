#include "agent/patch_service.h"

#include "agent/address_text.h"
#include "agent/build_id.h"
#include "agent/elf_object.h"
#include "agent/entry_hotpatch.h"
#include "agent/function_json.h"
#include "agent/patch_area.h"
#include "agent/patch_registry.h"
#include "agent/patch_site.h"
#include "agent/prologue_relocation.h"
#include "agent/got_registry.h"
#include "agent/spin_drain.h"
#include "agent/write_admission.h"

#include <QCoreApplication>
#include <QFile>
#include <QStringList>
#include <QThread>

#include <chrono>
#include <unordered_set>

#include <dlfcn.h>

namespace runtime_agent {
namespace {

// The write happens on the patching thread, which is the only thread that
// reaches the target according to the manifest. It stops nothing: holding this
// thread is what the claim rests on, and the caller already holds it.
class PatchingThreadBoundary final : public Quiescer {
public:
    explicit PatchingThreadBoundary(QThread* thread)
        : m_thread(thread)
    {
    }

    [[nodiscard]] const char* name() const noexcept override
    {
        return "same-thread-request-boundary";
    }

    std::unique_ptr<QuiescenceLease> acquire(const WriteRegion&, std::string& error) override
    {
        if (QThread::currentThread() != m_thread) {
            error = "this is not the thread every caller of the target runs on, so occupying "
                    "it proves nothing about what else may be running the target";
            return nullptr;
        }
        return std::make_unique<QuiescenceLease>();
    }

private:
    QThread* m_thread;
};

} // namespace

// How one write at an entry is made safe, decided here for installing a
// gateway, for checking an entry and for removing a gateway: at a request
// boundary when the build's manifest declares or proves that every caller of
// the target runs on the patching thread, which is then the only one that
// could be inside the entry, and otherwise by spin-and-drain, which needs no
// claim about callers and stops no thread.
class EntryWrite final {
public:
    EntryWrite(QThread* thread, const CoverageDecision& decision)
        : m_boundary(thread)
        , m_atBoundary(authorizesLiveTextWrite(decision, m_boundaryWhy))
    {
    }

    [[nodiscard]] bool atBoundary() const noexcept { return m_atBoundary; }

    // Whether writing `bytes` at `address` can be made safe this way.
    [[nodiscard]] bool usableAt(void* address, const std::size_t bytes, const QString& name,
                                QString& error) const
    {
        std::string drainWhy;
        if (m_atBoundary || SpinAndDrain::usableAt(address, bytes, drainWhy)) {
            return true;
        }
        error = QStringLiteral("%1's entry cannot be written safely while the process runs. "
                               "Spin-and-drain: %2. Request boundary: %3")
                    .arg(name, QString::fromStdString(drainWhy), m_boundaryWhy);
        return false;
    }

    [[nodiscard]] Quiescer& quiescer() noexcept
    {
        return m_atBoundary ? static_cast<Quiescer&>(m_boundary) : static_cast<Quiescer&>(m_drain);
    }

    // The writer to use, or none for the one the entry's manager keeps.
    [[nodiscard]] TextWriter* writer() noexcept { return m_atBoundary ? nullptr : &m_drain; }

    [[nodiscard]] const SpinAndDrain& drain() const noexcept { return m_drain; }

private:
    PatchingThreadBoundary m_boundary;
    SpinAndDrain m_drain;
    QString m_boundaryWhy;
    bool m_atBoundary;
};

namespace {

QJsonObject describeAdmission(const LiveTextWriteAdmission& admitted)
{
    return QJsonObject{
        {QStringLiteral("basis"), QString::fromLatin1(describe(admitted.basis()))},
        {QStringLiteral("provider"), QString::fromStdString(admitted.provider())},
        {QStringLiteral("target"), QString::fromStdString(admitted.target())},
        {QStringLiteral("buildId"), admitted.buildId().empty()
             ? QJsonValue()
             : QJsonValue(QString::fromStdString(admitted.buildId()))},
        {QStringLiteral("detail"), QString::fromStdString(admitted.detail())},
    };
}

} // namespace

PatchService& PatchService::instance()
{
    static PatchService* const service = new PatchService();
    return *service;
}

QString PatchService::symbolAt(const void* address)
{
    FunctionSymbol function;
    std::string ignored;
    return functionAt(address, function, ignored) ? QString::fromStdString(function.name) : QString();
}

namespace {

void* resolvedTarget(const bool parsed, const FunctionRequest& request, const std::string& why,
                     QString& error)
{
    if (!parsed) {
        error = QString::fromStdString(why);
        return nullptr;
    }
    if (request.address != nullptr) {
        return const_cast<void*>(request.address);
    }
    FunctionSymbol function;
    std::string unresolved;
    if (!resolveFunction(request.query, function, unresolved)) {
        error = QString::fromStdString(unresolved);
        return nullptr;
    }
    return const_cast<void*>(function.entry);
}

} // namespace

void* PatchService::targetFrom(const QJsonValue& symbol, const QJsonValue& object, const QJsonValue& offset,
                               QString& error)
{
    FunctionRequest request;
    std::string why;
    const bool parsed = functionRequestFrom(symbol, object, offset, request, why);
    return resolvedTarget(parsed, request, why, error);
}

void* PatchService::targetFrom(const QJsonValue& named, QString& error)
{
    FunctionRequest request;
    std::string why;
    const bool parsed = functionRequestFrom(named, request, why);
    return resolvedTarget(parsed, request, why, error);
}

QJsonObject PatchService::describeFunction(const void* address)
{
    FunctionSymbol function;
    std::string why;
    if (!functionAt(address, function, why)) {
        return QJsonObject{{QStringLiteral("symbol"), QString()},
                           {QStringLiteral("symbolError"), QString::fromStdString(why)}};
    }
    QJsonArray clones;
    for (const std::string& clone : function.clones) {
        clones.append(QString::fromStdString(clone));
    }
    QJsonObject described{
        {QStringLiteral("symbol"), QString::fromStdString(function.name)},
        {QStringLiteral("symbolTable"), QString::fromStdString(function.table)},
        {QStringLiteral("offset"), hexText(function.offset)},
        {QStringLiteral("size"), static_cast<qint64>(function.size)},
    };
    if (function.object != nullptr) {
        described.insert(QStringLiteral("object"), QString::fromStdString(function.object->path));
        described.insert(QStringLiteral("objectBuildId"),
                         QString::fromStdString(function.object->buildId));
        // How the file the .symtab was read from was opened: "map_files",
        // "exe" or "path", or why it was not.
        described.insert(QStringLiteral("symbolsReadBy"),
                         function.object->openedBy.empty()
                             ? QJsonValue(QString::fromStdString(function.object->readError))
                             : QJsonValue(QString::fromStdString(function.object->openedBy)));
    }
    if (!clones.isEmpty()) {
        described.insert(QStringLiteral("clones"), clones);
    }
    return described;
}

QThread* PatchService::patchingThread() const
{
    if (m_thread != nullptr) {
        return m_thread;
    }
    return QCoreApplication::instance() != nullptr ? QCoreApplication::instance()->thread()
                                                   : nullptr;
}

bool PatchService::onPatchingThread(QString& error) const
{
    if (QThread::currentThread() == patchingThread()) {
        return true;
    }
    error = QStringLiteral(
        "patching runs on the thread the agent answers requests on, and this call came from "
        "another one. Bind and release from the gui executor");
    return false;
}

CoverageDecision PatchService::coverageFor(void* target)
{
    FunctionSymbol function;
    std::string ignored;
    const bool named = functionAt(target, function, ignored);
    const QString name = named ? QString::fromStdString(function.name) : addressText(target);
    // The manifest of the object the target is in, found by that object's
    // build id: a module's function is not decided by the host's manifest.
    const QString buildId = named && function.object != nullptr && !function.object->buildId.empty()
        ? QString::fromStdString(function.object->buildId)
        : hostBuildId();
    const QString manifest = coverageManifestPath(buildId);
    // A function found in .symtab can share its name with local functions of
    // other translation units, so the manifest keeps it under its name and its
    // value in the file (tools/analyze_coverage.py, local_key); that key is
    // looked up first, and the bare name after it for a manifest written
    // before local functions were reported.
    QString key = name;
    CoverageDecision decision;
    if (named && function.table == ".symtab") {
        key = QStringLiteral("%1@%2").arg(name, hexText(function.offset));
        decision = readCoverageManifest(manifest, buildId, key);
        if (!decision.describesThisTarget) {
            const CoverageDecision byName = readCoverageManifest(manifest, buildId, name);
            if (byName.describesThisTarget) {
                key = name;
                decision = byName;
            }
        }
    } else {
        decision = readCoverageManifest(manifest, buildId, key);
    }
    decision = CoverageEvidence::instance().refresh(QStringLiteral("%1/%2").arg(buildId, key),
                                                    decision);
    if (!decision.describesThisTarget && !function.clones.empty()) {
        QStringList clones;
        for (const std::string& clone : function.clones) {
            clones.append(QString::fromStdString(clone));
        }
        decision.reason += QStringLiteral(
                               ". The object's .symtab has %1 copy or copies of this function "
                               "that the compiler made (%2), and calls into them do not pass "
                               "through this entry")
                               .arg(clones.size())
                               .arg(clones.join(QStringLiteral(", ")));
    }
    return decision;
}

std::int32_t PatchService::routeEntry(void* target,
                                      const QString& name,
                                      const EntryWrite& write,
                                      EntryRoute& route,
                                      QString& error) const
{
    std::string preparedWhy;
    std::string relocationWhy;
    route.prepared = resolvePatchSite(target, patchAreaBytes, route.site, preparedWhy);
    const bool relocatable =
        !route.prepared && planPrologueRelocation(target, route.plan, relocationWhy);
    if (!route.prepared && !relocatable) {
        error = QStringLiteral(
                    "%1 cannot be redirected at its entry. It has no prepared area (%2), and "
                    "its opening instructions cannot be moved (%3). Compiling its translation "
                    "unit with -fpatchable-function-entry gives it a prepared area; calls into "
                    "it from another loaded object can be redirected through that object's "
                    "GOT slot instead")
                    .arg(name, QString::fromStdString(preparedWhy),
                         QString::fromStdString(relocationWhy));
        return RUNTIME_AGENT_PATCH_BIND_TARGET_UNPATCHABLE;
    }
    route.patchAddress = route.prepared ? route.site.patchAddress : route.plan.patchAddress;
    route.writtenBytes = route.prepared ? route.site.availableBytes : route.plan.takenBytes;

    if (!write.usableAt(route.patchAddress, route.writtenBytes, name, error)) {
        return RUNTIME_AGENT_PATCH_BIND_REFUSED;
    }
    return RUNTIME_AGENT_PATCH_OK;
}

QJsonObject PatchService::checkNamed(const QJsonValue& named)
{
    QString error;
    void* target = targetFrom(named, error);
    if (target == nullptr) {
        return QJsonObject{
            {QStringLiteral("symbol"), named.isObject() ? named.toObject().value(QStringLiteral("symbol")).toString()
                                                        : named.toString()},
            {QStringLiteral("code"), RUNTIME_AGENT_PATCH_BIND_TARGET_UNPATCHABLE},
            {QStringLiteral("error"), error},
        };
    }
    QJsonObject answer = check(target);
    const CoverageDecision decision = coverageFor(target);
    answer.insert(QStringLiteral("coverage"),
                  QJsonObject{{QStringLiteral("coverage"),
                               decision.present() ? QJsonValue(decision.coverage) : QJsonValue()},
                              {QStringLiteral("allow"), decision.allow},
                              {QStringLiteral("reason"), decision.reason}});
    return answer;
}

QJsonObject PatchService::check(void* target)
{
    const QString symbol = symbolAt(target);
    const QString name = symbol.isEmpty() ? addressText(target) : symbol;
    QJsonObject result = describeFunction(target);
    result.insert(QStringLiteral("entry"), addressText(target));
    // Asked without making a manager for an entry nothing was bound at.
    PatchRegistry& registry = PatchRegistry::instance();
    for (void* entry : registry.entries()) {
        if (entry == target && registry.forEntry(entry).state() != PatchState::NoGateway) {
            result.insert(QStringLiteral("code"), RUNTIME_AGENT_PATCH_OK);
            result.insert(QStringLiteral("redirect"), QStringLiteral("installed"));
            return result;
        }
    }
    EntryRoute route;
    QString error;
    const EntryWrite write(patchingThread(), coverageFor(target));
    const std::int32_t code = routeEntry(target, name, write, route, error);
    result.insert(QStringLiteral("code"), code);
    if (code != RUNTIME_AGENT_PATCH_OK) {
        result.insert(QStringLiteral("error"), error);
        return result;
    }
    result.insert(QStringLiteral("redirect"), route.prepared ? QStringLiteral("prepared area")
                                                             : QStringLiteral("relocated prologue"));
    result.insert(QStringLiteral("write"), write.atBoundary()
                      ? QStringLiteral("same-thread-request-boundary")
                      : QStringLiteral("spin-and-drain"));
    result.insert(QStringLiteral("bytesWritten"), static_cast<qint64>(route.writtenBytes));
    return result;
}

std::int32_t PatchService::prepareEntry(void* target,
                                        const QString& symbol,
                                        const CoverageDecision& decision,
                                        void* replacement,
                                        QString& error)
{
    PatchManager& patches = PatchRegistry::instance().forEntry(target);
    if (patches.state() != PatchState::NoGateway) {
        return RUNTIME_AGENT_PATCH_OK;
    }

    const QString name = symbol.isEmpty() ? addressText(target) : symbol;
    EntryRoute route;
    EntryWrite write(patchingThread(), decision);
    if (const std::int32_t code = routeEntry(target, name, write, route, error);
        code != RUNTIME_AGENT_PATCH_OK) {
        return code;
    }

    std::string nativeError;
    if (route.prepared && !replacementIsReachable(route.site, replacement, nativeError)) {
        error = QString::fromStdString(nativeError);
        return RUNTIME_AGENT_PATCH_BIND_REPLACEMENT_UNREACHABLE;
    }

    const std::string buildId = hostBuildId().toStdString();
    const bool atBoundary = write.atBoundary();
    Quiescer& quiescer = write.quiescer();
    TextWriter* writer = write.writer();
    const LiveTextWriteAdmission admission = atBoundary
        ? LiveTextWriteAdmission(
              WriteAdmissionBasis::RequestBoundary, quiescer.name(), name.toStdString(),
              QStringLiteral("caller execution domain %1").arg(decision.domainStrength)
                  .toStdString(),
              decision.manifestBuildId.toStdString())
        : LiveTextWriteAdmission(WriteAdmissionBasis::Drained, quiescer.name(),
                                 name.toStdString(),
                                 "arrivals spun at the entry while every other thread was "
                                 "shown to be outside the bytes written",
                                 buildId);

    const bool installed = route.prepared
        ? patches.installGateway(route.site, admission, quiescer, nativeError, writer)
        : patches.installRelocatedGateway(route.plan, admission, quiescer, nativeError, writer);
    if (!atBoundary) {
        recordWrite(target, write);
    }
    if (!installed) {
        const SpinAndDrain& drain = write.drain();
        error = QStringLiteral("installing a gateway at %1 failed: %2")
                    .arg(name, QString::fromStdString(!drain.refusal().empty() ? drain.refusal()
                                                                               : nativeError));
        return RUNTIME_AGENT_PATCH_BIND_REFUSED;
    }
    return RUNTIME_AGENT_PATCH_OK;
}

std::int32_t PatchService::bind(const std::vector<PatchRequest>& requests,
                                const std::uint64_t owner,
                                const bool acceptIncompleteCoverage,
                                std::vector<PatchBinding>& out,
                                std::size_t& failedIndex,
                                QString& error,
                                const std::function<void(const std::vector<PatchBinding>&)>&
                                    beforeSelect)
{
    out.assign(requests.size(), PatchBinding{});
    failedIndex = 0;
    if (!onPatchingThread(error)) {
        return RUNTIME_AGENT_PATCH_BIND_REFUSED;
    }
    if (requests.empty()) {
        error = QStringLiteral("there is nothing to bind");
        return RUNTIME_AGENT_PATCH_BIND_REFUSED;
    }

    // Every check that can refuse, before anything is written.
    std::unordered_set<void*> seen;
    std::vector<QString> symbols(requests.size());
    std::vector<CoverageDecision> decisions(requests.size());
    for (std::size_t index = 0; index < requests.size(); ++index) {
        failedIndex = index;
        const PatchRequest& request = requests[index];
        if (request.target == nullptr || request.replacement == nullptr) {
            error = QStringLiteral("a target and a replacement are required");
            return RUNTIME_AGENT_PATCH_BIND_REFUSED;
        }
        if (!seen.insert(request.target).second) {
            error = QStringLiteral("%1 is named twice in one set")
                        .arg(addressText(request.target));
            return RUNTIME_AGENT_PATCH_BIND_REFUSED;
        }
        symbols[index] = symbolAt(request.target);
        decisions[index] = coverageFor(request.target);
        if (!admitsReplacementEffect(decisions[index], acceptIncompleteCoverage, error)) {
            const QString name = symbols[index].isEmpty() ? addressText(request.target)
                                                          : symbols[index];
            error = QStringLiteral("%1: %2").arg(name, error);
            return RUNTIME_AGENT_PATCH_BIND_REFUSED;
        }
    }

    // The entries: each target gets a gateway that selects its original, so
    // these writes change what nothing runs.
    for (std::size_t index = 0; index < requests.size(); ++index) {
        failedIndex = index;
        const std::int32_t code = prepareEntry(requests[index].target, symbols[index],
                                               decisions[index], requests[index].replacement,
                                               error);
        if (code != RUNTIME_AGENT_PATCH_OK) {
            return code;
        }
    }

    // Every binding prepared and handed out before any is selected.
    for (std::size_t index = 0; index < requests.size(); ++index) {
        failedIndex = index;
        std::string nativeError;
        if (!PatchRegistry::instance().forEntry(requests[index].target)
                 .prepareBinding(requests[index].replacement, out[index], nativeError)) {
            error = QString::fromStdString(nativeError);
            out.assign(requests.size(), PatchBinding{});
            return RUNTIME_AGENT_PATCH_BIND_REPLACEMENT_UNREACHABLE;
        }
    }
    if (beforeSelect) {
        beforeSelect(out);
    }
    for (std::size_t index = 0; index < requests.size(); ++index) {
        PatchRegistry::instance().forEntry(requests[index].target)
            .commitBinding(out[index], requests[index].replacement, owner);
    }
    if (m_observer) {
        for (const PatchRequest& request : requests) {
            m_observer(request.target);
        }
    }
    return RUNTIME_AGENT_PATCH_OK;
}

PatchManager* PatchService::managerHolding(const std::uint64_t bindingId) const
{
    PatchRegistry& registry = PatchRegistry::instance();
    for (void* entry : registry.entries()) {
        PatchManager& manager = registry.forEntry(entry);
        if (manager.holds(bindingId)) {
            return &manager;
        }
    }
    return nullptr;
}

std::int32_t PatchService::unbind(const std::vector<std::uint64_t>& bindingIds,
                                  const std::uint64_t owner,
                                  QString& error)
{
    if (!onPatchingThread(error)) {
        return RUNTIME_AGENT_PATCH_UNBIND_REFUSED;
    }
    // Whether a live trap or slot binding belongs to owner.
    const auto ownsTrapOrSlot = [this](const std::uint64_t id, const std::uint64_t who) {
        if (const TrapEntry* entry = trapHolding(id)) {
            for (const TrapGeneration& generation : entry->generations) {
                if (generation.id == id) {
                    return generation.owner == who;
                }
            }
        }
        std::uint64_t holder = 0;
        return GotRegistry::instance().ownerOf(id, holder) && holder == who;
    };
    // Checked as a whole before anything changes, so a refusal of any member
    // refuses the set.
    std::vector<PatchManager*> managers;
    std::vector<void*> entries;
    std::vector<std::uint64_t> entryIds;
    std::vector<std::uint64_t> slotIds;
    for (const std::uint64_t id : bindingIds) {
        PatchManager* manager = managerHolding(id);
        if (manager == nullptr && (GotRegistry::instance().holds(id) || trapHolding(id))) {
            // A slot or trap binding, released below, and its owner checked
            // here with the entries' members.
            if (!ownsTrapOrSlot(id, owner)) {
                error = QStringLiteral("binding %1 belongs to another module").arg(id);
                return RUNTIME_AGENT_PATCH_UNBIND_WRONG_OWNER;
            }
            slotIds.push_back(id);
            continue;
        }
        if (manager == nullptr) {
            error = QStringLiteral("binding %1 was never handed out").arg(id);
            return RUNTIME_AGENT_PATCH_UNBIND_NOT_LIVE;
        }
        entryIds.push_back(id);
        const PatchUnbindCheck check = manager->checkUnbind(id, owner);
        if (check != PatchUnbindCheck::Releasable) {
            error = check == PatchUnbindCheck::WrongOwner
                ? QStringLiteral("binding %1 belongs to another module").arg(id)
                : QStringLiteral("binding %1 was already released").arg(id);
            return check == PatchUnbindCheck::WrongOwner ? RUNTIME_AGENT_PATCH_UNBIND_WRONG_OWNER
                                                         : RUNTIME_AGENT_PATCH_UNBIND_NOT_LIVE;
        }
        const PatchStatus status = manager->status();
        managers.push_back(manager);
        entries.push_back(status.site.has_value() ? status.site->entry : nullptr);
    }
    for (std::size_t index = 0; index < entryIds.size(); ++index) {
        std::string ignored;
        (void)managers[index]->unbindWithResult(entryIds[index], owner, ignored);
    }
    if (m_observer) {
        for (void* entry : entries) {
            m_observer(entry);
        }
    }
    for (const std::uint64_t id : slotIds) {
        if (trapHolding(id) != nullptr) {
            const std::int32_t code = releaseTrap(id, owner, true, false, error);
            if (code != RUNTIME_AGENT_PATCH_OK) {
                return code;
            }
            continue;
        }
        std::string why;
        if (!GotRegistry::instance().unbind(id, owner, why)) {
            error = QStringLiteral("binding %1: %2").arg(id).arg(QString::fromStdString(why));
            return why.find("another owner") != std::string::npos
                ? RUNTIME_AGENT_PATCH_UNBIND_WRONG_OWNER
                : RUNTIME_AGENT_PATCH_UNBIND_REFUSED;
        }
    }
    return RUNTIME_AGENT_PATCH_OK;
}

const PatchService::TrapGeneration* PatchService::TrapEntry::newestLive() const
{
    for (auto it = generations.rbegin(); it != generations.rend(); ++it) {
        if (!it->released) {
            return &*it;
        }
    }
    return nullptr;
}

PatchService::TrapEntry* PatchService::trapHolding(const std::uint64_t bindingId) const
{
    for (const auto& entry : m_traps) {
        for (const TrapGeneration& generation : entry->generations) {
            if (generation.id == bindingId && !generation.released) {
                return entry.get();
            }
        }
    }
    return nullptr;
}

std::int32_t PatchService::bindTrap(void* const target,
                                    void* const replacement,
                                    const std::uint64_t owner,
                                    const std::uint32_t flags,
                                    PatchBinding& out,
                                    QString& error,
                                    const std::function<void(const PatchBinding&)>& beforeSelect)
{
    out = PatchBinding{};
    if (!onPatchingThread(error)) {
        return RUNTIME_AGENT_PATCH_BIND_REFUSED;
    }
    if (target == nullptr || replacement == nullptr) {
        error = QStringLiteral("a target and a replacement are required");
        return RUNTIME_AGENT_PATCH_BIND_REFUSED;
    }
    // The same question as for any redirect of an entry: whether every call
    // passes through it, or the compiler left copies it does not reach.
    const CoverageDecision decision = coverageFor(target);
    if (!admitsReplacementEffect(decision, (flags & RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE) != 0,
                                 error)) {
        error = QStringLiteral("%1: %2").arg(symbolAt(target), error);
        return RUNTIME_AGENT_PATCH_BIND_REFUSED;
    }
    std::shared_ptr<TrapEntry>& entry = m_traps[target];
    if (entry == nullptr) {
        entry = std::make_shared<TrapEntry>();
    }
    // The threads that enter the function decide whether the INT3 may be
    // written (trap_gateway.h). Once it is there, a later bind on the entry
    // adds no hazard of its own, and the listing keeps what the install rested
    // on.
    if (!entry->installed) {
        TrapEvidence evidence;
        evidence.onlyBindingThread = (flags & RUNTIME_AGENT_PATCH_ENTERED_ONLY_ON_BINDING_THREAD) != 0;
        QString domain;
        evidence.callersOnBindingThreadByManifest = authorizesLiveTextWrite(decision, domain);
        evidence.manifestEvidence =
            QStringLiteral("caller execution domain %1").arg(decision.domainStrength).toStdString();
        evidence.acceptIndirectJumps = (flags & RUNTIME_AGENT_PATCH_ACCEPT_INDIRECT_JUMPS) != 0;
        std::string why;
        if (!installTrapGateway(target, evidence, entry->gateway, why)) {
            error = QStringLiteral("%1: %2").arg(symbolAt(target), QString::fromStdString(why));
            return RUNTIME_AGENT_PATCH_BIND_TARGET_UNPATCHABLE;
        }
        entry->installed = true;
    }
    // As for an entry's bindings (PatchManager::prepareBinding): original is
    // the function's own code, the gateway's copy, and previous what this
    // binding displaces, which a replacement that chains calls. Neither names
    // a replacement a later release could take away from under it, so
    // bindings on the entry may be released in any order.
    const TrapGeneration* displaced = entry->newestLive();
    out.id = PatchManager::takeBindingId();
    out.original = entry->gateway.original;
    out.previous = displaced != nullptr ? displaced->replacement : entry->gateway.original;
    entry->generations.push_back(TrapGeneration{out.id, owner, replacement, false});
    if (beforeSelect) {
        beforeSelect(out);
    }
    entry->gateway.selection->store(replacement, std::memory_order_release);
    if (m_observer) {
        m_observer(target);
    }
    return RUNTIME_AGENT_PATCH_OK;
}

std::int32_t PatchService::releaseTrap(const std::uint64_t id,
                                       const std::uint64_t owner,
                                       const bool checkOwner,
                                       const bool removeGateways,
                                       QString& error)
{
    for (auto it = m_traps.begin(); it != m_traps.end(); ++it) {
        TrapEntry& entry = **it;
        for (TrapGeneration& generation : entry.generations) {
            if (generation.id != id || generation.released) {
                continue;
            }
            if (checkOwner && generation.owner != owner) {
                error = QStringLiteral("binding %1 belongs to another module").arg(id);
                return RUNTIME_AGENT_PATCH_UNBIND_WRONG_OWNER;
            }
            // In any order, as an entry's and a slot's: releasing one that is
            // not selected leaves the word alone, and releasing the selected
            // one selects the newest still live, or the original.
            generation.released = true;
            const TrapGeneration* remaining = entry.newestLive();
            entry.gateway.selection->store(remaining != nullptr ? remaining->replacement
                                                                : entry.gateway.original,
                                           std::memory_order_release);
            if (remaining == nullptr && removeGateways) {
                std::string why;
                if (!removeTrapGateway(entry.gateway, why)) {
                    error = QStringLiteral("released; the first byte stays a trap: %1")
                                .arg(QString::fromStdString(why));
                } else {
                    entry.installed = false;
                }
            }
            if (m_observer) {
                m_observer(it.key());
            }
            return RUNTIME_AGENT_PATCH_OK;
        }
    }
    error = QStringLiteral("binding %1 is not live").arg(id);
    return RUNTIME_AGENT_PATCH_UNBIND_NOT_LIVE;
}

QJsonArray PatchService::trapEntries()
{
    QJsonArray result;
    const std::string handlerNow = sigtrapAction();
    const std::string trapOutcome = trapOutcomeUnder(handlerNow);
    for (auto it = m_traps.constBegin(); it != m_traps.constEnd(); ++it) {
        const TrapEntry& entry = **it;
        if (!entry.installed) {
            continue;
        }
        const TrapGeneration* selected = entry.newestLive();
        QJsonArray bindings;
        for (const TrapGeneration& generation : entry.generations) {
            if (!generation.released) {
                bindings.append(QJsonObject{{QStringLiteral("id"), QString::number(generation.id)},
                                            {QStringLiteral("owner"), QString::number(generation.owner)}});
            }
        }
        QJsonObject item = describeFunction(it.key());
        item.insert(QStringLiteral("kind"), QStringLiteral("trap"));
        item.insert(QStringLiteral("entry"), addressText(entry.gateway.entry));
        item.insert(QStringLiteral("state"), selected != nullptr ? QStringLiteral("replacement")
                                                                 : QStringLiteral("original"));
        item.insert(QStringLiteral("selectedBinding"),
                    selected != nullptr ? QString::number(selected->id) : QString());
        item.insert(QStringLiteral("bindings"), bindings);
        // This site's traps, and whether they still reach the gateways'
        // handler (trap_gateway.h).
        item.insert(QStringLiteral("trapsTaken"), static_cast<qint64>(trapsTakenAt(entry.gateway)));
        item.insert(QStringLiteral("sigtrapAction"), QString::fromStdString(handlerNow));
        if (!trapOutcome.empty()) {
            item.insert(QStringLiteral("callOutcome"), QString::fromStdString(trapOutcome));
        }
        // What writing the INT3 rested on (trap_gateway.h): the evidence about
        // the threads that enter the function, and who blocked SIGTRAP then.
        const TrapSiteRecord record = trapSiteRecord(entry.gateway);
        QJsonArray blocking;
        for (const ProcessThread& thread : record.blockingAtInstall) {
            blocking.append(QJsonObject{{QStringLiteral("tid"), static_cast<qint64>(thread.tid)},
                                        {QStringLiteral("name"), QString::fromStdString(thread.name)}});
        }
        item.insert(QStringLiteral("installedOn"),
                    QJsonObject{{QStringLiteral("basis"), QString::fromStdString(record.basis)},
                                {QStringLiteral("detail"), QString::fromStdString(record.detail)},
                                {QStringLiteral("threadsBlockingSigtrap"), blocking},
                                {QStringLiteral("indirectJumpsAccepted"),
                                 static_cast<qint64>(record.indirectJumpsAccepted)}});
        result.append(item);
    }
    return result;
}

std::int32_t PatchService::bindSlot(const QString& caller,
                                    const QString& symbol,
                                    void* const replacement,
                                    const std::uint64_t owner,
                                    PatchBinding& out,
                                    QString& error,
                                    const std::function<void(const PatchBinding&)>& beforeSelect)
{
    out = PatchBinding{};
    if (!onPatchingThread(error)) {
        return RUNTIME_AGENT_PATCH_BIND_REFUSED;
    }
    // One slot of the global offset table: the word through which the object
    // `caller` (a suffix of its path) calls `symbol` in another object. One
    // aligned store redirects every call the caller makes through it, with no
    // code written and no rule about the target's first instructions.
    GotSite site;
    std::string why;
    if (!resolveGotSlot(CallerQuery::byName(caller.toStdString()), symbol.toStdString(), site,
                        why)) {
        error = QString::fromStdString(why);
        return RUNTIME_AGENT_PATCH_BIND_TARGET_UNPATCHABLE;
    }
    // Ids from the counter entries take theirs from, so an id names one
    // binding in the process whichever kind it is.
    GotRegistry::instance().setIdSource(&PatchManager::takeBindingId);
    GotBinding binding;
    // The caller reaches the replacement by an indirect branch, as an entry's
    // gateway reaches its replacement through its word, so the replacement is
    // held to the rule an entry's is held to where it applies to a slot: a
    // landing pad where the build turned on branch tracking
    // (processRequiresLandingPads, entry_hotpatch.h). The entry path also asks
    // for one when the target function begins with one, which a slot, whose
    // displaced destination is not overwritten, has no reason to.
    const LandingPadRule landingPad =
        processRequiresLandingPads() ? LandingPadRule::Required : LandingPadRule::NotChecked;
    if (!GotRegistry::instance().bind(site, replacement, owner, landingPad,
                                      binding, why, [&](const GotBinding& prepared) {
                                          // As every binding's: original is
                                          // what the loader put in the slot,
                                          // previous what this one displaced.
                                          PatchBinding handed;
                                          handed.id = prepared.id;
                                          handed.original = prepared.original;
                                          handed.previous = prepared.previous;
                                          if (beforeSelect) {
                                              beforeSelect(handed);
                                          }
                                      })) {
        error = QString::fromStdString(why);
        return RUNTIME_AGENT_PATCH_BIND_REFUSED;
    }
    out.id = binding.id;
    out.original = binding.original;
    out.previous = binding.previous;
    return RUNTIME_AGENT_PATCH_OK;
}

std::int32_t PatchService::release(const std::vector<std::uint64_t>& bindingIds,
                                   const bool removeGateways,
                                   std::vector<std::uint64_t>& released,
                                   QString& error)
{
    released.clear();
    if (!onPatchingThread(error)) {
        return RUNTIME_AGENT_PATCH_UNBIND_REFUSED;
    }
    struct Member {
        PatchManager* manager;
        void* entry;
        std::uint64_t id;
        std::uint64_t owner;
    };
    std::vector<Member> members;
    std::vector<std::uint64_t> slotIds;
    for (const std::uint64_t id : bindingIds) {
        PatchManager* manager = managerHolding(id);
        if (manager == nullptr && (GotRegistry::instance().holds(id) || trapHolding(id))) {
            slotIds.push_back(id);
            continue;
        }
        std::uint64_t owner = 0;
        bool live = false;
        if (manager != nullptr) {
            for (const auto& [liveId, liveOwner] : manager->liveBindings()) {
                if (liveId == id) {
                    live = true;
                    owner = liveOwner;
                }
            }
        }
        if (!live) {
            error = QStringLiteral("binding %1 is not live").arg(id);
            return RUNTIME_AGENT_PATCH_UNBIND_NOT_LIVE;
        }
        const PatchStatus status = manager->status();
        members.push_back(Member{manager, status.site.has_value() ? status.site->entry : nullptr,
                                 id, owner});
    }
    for (const Member& member : members) {
        std::string ignored;
        (void)member.manager->unbindWithResult(member.id, member.owner, ignored);
        released.push_back(member.id);
    }
    for (const std::uint64_t id : slotIds) {
        if (trapHolding(id) != nullptr) {
            const std::int32_t code = releaseTrap(id, 0, false, removeGateways, error);
            if (code != RUNTIME_AGENT_PATCH_OK) {
                return code;
            }
            released.push_back(id);
            continue;
        }
        std::string why;
        if (!GotRegistry::instance().release(id, why)) {
            error = QStringLiteral("binding %1: %2").arg(id).arg(QString::fromStdString(why));
            return RUNTIME_AGENT_PATCH_UNBIND_REFUSED;
        }
        released.push_back(id);
    }
    QStringList kept;
    if (removeGateways) {
        for (const Member& member : members) {
            if (member.manager->state() != PatchState::GatewayOriginal) {
                continue;
            }
            std::string why;
            if (!removeGateway(member.entry, why)) {
                kept.append(QStringLiteral("%1: %2").arg(symbolAt(member.entry),
                                                         QString::fromStdString(why)));
            }
        }
    }
    if (m_observer) {
        for (const Member& member : members) {
            m_observer(member.entry);
        }
    }
    if (!kept.isEmpty()) {
        error = QStringLiteral("released; these gateways stay: %1").arg(kept.join(QStringLiteral("; ")));
    }
    return RUNTIME_AGENT_PATCH_OK;
}

std::int32_t PatchService::releaseEntry(void* entry,
                                        const bool removeGateways,
                                        std::vector<std::uint64_t>& released,
                                        QString& error)
{
    if (const auto trap = m_traps.find(entry); trap != m_traps.end() && (*trap)->installed) {
        released.clear();
        if (!onPatchingThread(error)) {
            return RUNTIME_AGENT_PATCH_UNBIND_REFUSED;
        }
        TrapEntry& held = **trap;
        // Newest first, so the word names each remaining replacement in turn
        // the way the bindings were made; releaseTrap puts the byte back with
        // the last when removeGateways asks.
        std::vector<std::uint64_t> live;
        for (auto generation = held.generations.rbegin(); generation != held.generations.rend();
             ++generation) {
            if (!generation->released) {
                live.push_back(generation->id);
            }
        }
        for (const std::uint64_t id : live) {
            const std::int32_t code = releaseTrap(id, 0, false, removeGateways, error);
            if (code != RUNTIME_AGENT_PATCH_OK) {
                return code;
            }
            released.push_back(id);
        }
        if (!live.empty()) {
            // releaseTrap answers OK with error set when the byte stayed.
            return error.isEmpty() ? RUNTIME_AGENT_PATCH_OK : RUNTIME_AGENT_PATCH_UNBIND_REFUSED;
        }
        // Every binding was released before: the byte still traps, into the
        // original, until it is put back.
        if (!removeGateways) {
            error = QStringLiteral("nothing is bound at %1").arg(addressText(entry));
            return RUNTIME_AGENT_PATCH_UNBIND_NOT_LIVE;
        }
        std::string why;
        if (!removeTrapGateway(held.gateway, why)) {
            error = QStringLiteral("the trap at %1 stays: %2")
                        .arg(addressText(entry), QString::fromStdString(why));
            return RUNTIME_AGENT_PATCH_UNBIND_REFUSED;
        }
        held.installed = false;
        if (m_observer) {
            m_observer(entry);
        }
        return RUNTIME_AGENT_PATCH_OK;
    }
    std::vector<std::uint64_t> ids;
    if (PatchRegistry::instance().knows(entry)) {
        for (const auto& [id, owner] : PatchRegistry::instance().forEntry(entry).liveBindings()) {
            ids.push_back(id);
        }
    }
    if (ids.empty() && !removeGateways) {
        error = QStringLiteral("nothing is bound at %1").arg(addressText(entry));
        return RUNTIME_AGENT_PATCH_UNBIND_NOT_LIVE;
    }
    if (!ids.empty()) {
        return release(ids, removeGateways, released, error);
    }
    released.clear();
    if (!onPatchingThread(error)) {
        return RUNTIME_AGENT_PATCH_UNBIND_REFUSED;
    }
    std::string why;
    if (!PatchRegistry::instance().knows(entry) || !removeGateway(entry, why)) {
        error = QStringLiteral("the gateway at %1 stays: %2")
                    .arg(addressText(entry),
                         why.empty() ? QStringLiteral("it has none") : QString::fromStdString(why));
        return RUNTIME_AGENT_PATCH_UNBIND_REFUSED;
    }
    if (m_observer) {
        m_observer(entry);
    }
    return RUNTIME_AGENT_PATCH_OK;
}

bool PatchService::removeGateway(void* entry, std::string& why)
{
    EntryWrite write(patchingThread(), coverageFor(entry));
    if (!PatchRegistry::instance().forEntry(entry).removeGateway(write.quiescer(), write.writer(),
                                                                 why)) {
        return false;
    }
    m_writes.remove(entry);
    return true;
}

static QJsonValue lastClearedJson(const LastCleared& cleared)
{
    // Which thread a write's hold was spent on, so a long hold explains itself.
    if (cleared.tid == 0) {
        return QJsonValue();
    }
    return QJsonObject{
        {QStringLiteral("tid"), cleared.tid},
        {QStringLiteral("rule"), QString::fromStdString(cleared.rule)},
        {QStringLiteral("stateBefore"), QString::fromStdString(cleared.stateBefore)},
        {QStringLiteral("stateAtClear"), QString::fromStdString(cleared.stateAtClear)},
        {QStringLiteral("atMicroseconds"),
         static_cast<qint64>(
             std::chrono::duration_cast<std::chrono::microseconds>(cleared.at).count())},
        {QStringLiteral("sweeps"), static_cast<qint64>(cleared.sweeps)}};
}

void PatchService::recordWrite(void* entry, const EntryWrite& write)
{
    const SpinAndDrain& drain = write.drain();
    m_writes.insert(entry, WriteRecord{
        std::chrono::duration_cast<std::chrono::microseconds>(drain.held()).count(),
        std::chrono::duration_cast<std::chrono::microseconds>(drain.drained()).count(),
        static_cast<qint64>(drain.threadsObserved()),
        drain.lastCleared()});
}

QJsonArray PatchService::slotEntries()
{
    // Each slot a module redirected (bindSlot), as one line beside the
    // entries: whose call it is, to what, what it names now and who chose it.
    QJsonArray result;
    for (const GotSlotStatus& slot : GotRegistry::instance().status()) {
        result.append(QJsonObject{
            {QStringLiteral("kind"), QStringLiteral("slot")},
            {QStringLiteral("caller"), QString::fromStdString(slot.caller.name)},
            {QStringLiteral("symbol"), QString::fromStdString(slot.symbol)},
            {QStringLiteral("callKind"), QString::fromLatin1(describe(slot.kind))},
            {QStringLiteral("original"), addressText(slot.original)},
            {QStringLiteral("selected"), addressText(slot.selected)},
            {QStringLiteral("selectedBinding"), QString::number(slot.selectedBinding)},
            {QStringLiteral("selectedOwner"), QString::number(slot.selectedOwner)},
            {QStringLiteral("liveBindings"), static_cast<qint64>(slot.liveBindings)},
            {QStringLiteral("mappingLeftWritable"), slot.mappingLeftWritable}});
    }
    return result;
}

QJsonArray PatchService::entries()
{
    QJsonArray result = slotEntries();
    for (const QJsonValue& trap : trapEntries()) {
        result.append(trap);
    }
    PatchRegistry& registry = PatchRegistry::instance();
    for (void* entry : registry.entries()) {
        const PatchStatus status = registry.forEntry(entry).status();
        if (status.state == PatchState::NoGateway) {
            continue;
        }
        // The function's name and where it came from, then the entry's state.
        QJsonObject item = describeFunction(entry);
        item.insert(QStringLiteral("entry"), addressText(entry));
        item.insert(QStringLiteral("state"), QString::fromLatin1(describe(status.state)));
        item.insert(QStringLiteral("liveBindings"), static_cast<qint64>(status.liveBindings));
        item.insert(QStringLiteral("selectedBinding"),
                    status.selectedBinding == 0 ? QJsonValue()
                                                : QJsonValue(QString::number(status.selectedBinding)));
        item.insert(QStringLiteral("selectedOwner"),
                    status.selectedOwner == 0 ? QJsonValue()
                                              : QJsonValue(QString::number(status.selectedOwner)));
        item.insert(QStringLiteral("mappingLeftWritable"), status.mappingLeftWritable);
        if (status.installedUnder.has_value()) {
            item.insert(QStringLiteral("installedUnder"),
                        describeAdmission(*status.installedUnder));
        }
        if (status.threadsAtInstall.has_value()) {
            item.insert(QStringLiteral("threadsAtInstall"),
                        static_cast<qint64>(*status.threadsAtInstall));
        }
        QJsonArray bindings;
        for (const auto& [id, owner] : registry.forEntry(entry).liveBindings()) {
            bindings.append(QJsonObject{{QStringLiteral("id"), QString::number(id)},
                                        {QStringLiteral("owner"), QString::number(owner)}});
        }
        item.insert(QStringLiteral("bindings"), bindings);
        if (const auto write = m_writes.constFind(entry); write != m_writes.constEnd()) {
            item.insert(QStringLiteral("write"),
                        QJsonObject{{QStringLiteral("heldMicroseconds"), write->heldMicroseconds},
                                    {QStringLiteral("drainedMicroseconds"),
                                     write->drainedMicroseconds},
                                    {QStringLiteral("threadsObserved"), write->threadsObserved},
                                    {QStringLiteral("lastCleared"),
                                     lastClearedJson(write->lastCleared)}});
        }
        const CoverageDecision decision = coverageFor(entry);
        item.insert(QStringLiteral("coverage"),
                    QJsonObject{{QStringLiteral("coverage"), decision.present()
                                     ? QJsonValue(decision.coverage) : QJsonValue()},
                                {QStringLiteral("allow"), decision.allow},
                                {QStringLiteral("reason"), decision.reason}});
        result.append(item);
    }
    return result;
}

} // namespace runtime_agent
