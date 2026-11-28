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
#include "agent/selection_publication.h"
#include "agent/spin_drain.h"
#include "agent/write_admission.h"

#include <QCoreApplication>
#include <QFile>
#include <QStringList>
#include <QThread>

#include <algorithm>
#include <chrono>
#include <unordered_set>

#include <dlfcn.h>

namespace runtime_agent {
namespace {

// The write happens on the patching thread, and according to the coverage
// manifest that thread is the only one that reaches the target. acquire does
// not stop any thread: the write is safe because the caller is running on the
// patching thread, and acquire only checks that it is.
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
            error = "the callers of the target do not all run on this thread, so occupying "
                    "it does not show whether another thread is running the target";
            return nullptr;
        }
        return std::make_unique<QuiescenceLease>();
    }

private:
    QThread* m_thread;
};

} // namespace

// EntryWrite decides how one write at an entry is made safe, for installing a
// gateway, for checking an entry and for removing a gateway. When the build's
// coverage manifest declares or proves that every caller of the target runs on
// the patching thread, the write happens at a request boundary, because that
// thread is then the only one that could be inside the entry. Otherwise the
// write uses spin-and-drain: it does not need a claim about the callers, and
// it does not stop any thread.
class EntryWrite final {
public:
    EntryWrite(QThread* thread, const CoverageDecision& decision)
        : m_boundary(thread)
        , m_atBoundary(authorizesLiveTextWrite(decision, m_boundaryWhy))
    {
    }

    [[nodiscard]] bool atBoundary() const noexcept { return m_atBoundary; }

    // Returns whether a write of `bytes` bytes at `address` can be made safe in
    // one of the two ways, and otherwise sets error to both refusals.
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

    // Returns SpinAndDrain as the writer for a drained write, or null at a
    // request boundary, where the entry's manager writes with its own writer.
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
    static PatchService* const service = new PatchService(GotRegistry::instance());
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
        // How the file that provided the .symtab was opened ("map_files",
        // "exe" or "path"), or why it could not be opened.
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
    // The coverage decision comes from the manifest of the object that
    // contains the target, found by that object's build id, so a module's
    // function is decided by the module's manifest and not by the host's.
    const QString buildId = named && function.object != nullptr && !function.object->buildId.empty()
        ? QString::fromStdString(function.object->buildId)
        : hostBuildId();
    const QString manifest = coverageManifestPath(buildId);
    // A function found in .symtab can share its name with local functions of
    // other translation units, so the manifest lists it under a key made of its
    // name and its symbol value (local_key in tools/analyze_coverage.py). That
    // key is looked up first. The bare name is looked up after it, for a
    // manifest written before analyze_coverage.py reported local functions
    // under such keys.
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
                    "%1 cannot be redirected at its entry. It does not have a prepared area (%2), and "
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
    // PatchRegistry::forEntry would create a manager for a new entry, so check
    // only asks the entries that already have a manager.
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

    // Every check that can refuse runs before anything is written.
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
            error = QStringLiteral("%1 appears twice in one set")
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

    // Each target gets a gateway that selects its original, so these writes do
    // not change the code that runs.
    for (std::size_t index = 0; index < requests.size(); ++index) {
        failedIndex = index;
        const std::int32_t code = prepareEntry(requests[index].target, symbols[index],
                                               decisions[index], requests[index].replacement,
                                               error);
        if (code != RUNTIME_AGENT_PATCH_OK) {
            return code;
        }
    }

    // Every binding is prepared and handed out before any of them is selected.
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
    std::vector<SelectionPublication::Change> changes;
    changes.reserve(requests.size());
    for (const auto& request : requests) {
        auto& manager = PatchRegistry::instance().forEntry(request.target);
        manager.reserveBinding();
        changes.emplace_back(request.target, manager.selectionWord(), request.replacement);
    }
    auto& publication = SelectionPublication::instance();
    std::string why;
    if (!publication.prepare(changes, failedIndex, why)) {
        error = QString::fromStdString(why);
        out.assign(requests.size(), PatchBinding{});
        return RUNTIME_AGENT_PATCH_BIND_REFUSED;
    }
    if (beforeSelect) {
        beforeSelect(out);
    }
    for (std::size_t index = 0; index < requests.size(); ++index) {
        PatchRegistry::instance().forEntry(requests[index].target)
            .recordBinding(out[index], requests[index].replacement, owner);
    }
    publication.publish(changes);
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
    std::vector<std::uint64_t> released;
    return unbind(bindingIds, owner, released, error);
}

std::int32_t PatchService::unbind(const std::vector<std::uint64_t>& bindingIds,
                                  const std::uint64_t owner, std::vector<std::uint64_t>& released,
                                  QString& error)
{
    return releaseBindings(bindingIds, owner, false, released, error);
}

const PatchService::TrapGeneration* PatchService::TrapEntry::newestLive(
    const std::unordered_set<std::uint64_t>* excluded) const
{
    for (auto it = generations.rbegin(); it != generations.rend(); ++it) {
        if (!it->released && (excluded == nullptr || !excluded->contains(it->id))) {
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
    // The coverage question is the same as for any redirect of an entry:
    // whether every call passes through the entry, or the compiler made copies
    // of the function, and calls into those copies bypass the entry.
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
    // written (trap_gateway.h). Once the INT3 is there, a later bind on the
    // entry does not add a hazard of its own, and the listing keeps the
    // evidence used for the install.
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
    // the function's own code in the gateway's copy, and previous is the
    // destination displaced by this binding; a replacement that chains calls
    // previous. A release does not unload the code that either of them points
    // to, so the bindings on the entry may be released in any order.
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
        // The number of traps taken at this site, and whether a trap still
        // reaches the gateways' handler (trap_gateway.h).
        item.insert(QStringLiteral("trapsTaken"), static_cast<qint64>(trapsTakenAt(entry.gateway)));
        item.insert(QStringLiteral("sigtrapAction"), QString::fromStdString(handlerNow));
        if (!trapOutcome.empty()) {
            item.insert(QStringLiteral("callOutcome"), QString::fromStdString(trapOutcome));
        }
        // The evidence for writing the INT3 (trap_gateway.h): what was known
        // about the threads that enter the function, and the threads that
        // blocked SIGTRAP at the time.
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
    // One slot of the global offset table: the object `caller` (a suffix of
    // its path) calls `symbol` in another object through this word. One
    // aligned store redirects every call made by the caller through the slot,
    // without writing code and without the rules about the target's first
    // instructions.
    GotSite site;
    std::string why;
    if (!resolveGotSlot(CallerQuery::byName(caller.toStdString()), symbol.toStdString(), site,
                        why)) {
        error = QString::fromStdString(why);
        return RUNTIME_AGENT_PATCH_BIND_TARGET_UNPATCHABLE;
    }
    // The ids come from the counter shared with entries, so an id identifies
    // one binding in the process, whatever its kind.
    m_slots.setIdSource(&PatchManager::takeBindingId);
    GotBinding binding;
    // The caller reaches the replacement by an indirect branch, as an entry's
    // gateway reaches its replacement through its word, so the replacement
    // has to follow the entry's rule where that rule applies to a slot: it has
    // to begin with a landing pad where the build turned on branch tracking
    // (processRequiresLandingPads, entry_hotpatch.h). The entry path also
    // requires one when the target function begins with one; a slot does not
    // need that check, because its displaced destination is not overwritten.
    const LandingPadRule landingPad =
        processRequiresLandingPads() ? LandingPadRule::Required : LandingPadRule::NotChecked;
    if (!m_slots.bind(site, replacement, owner, landingPad,
                                      binding, why, [&](const GotBinding& prepared) {
                                          // As for every binding: original
                                          // is the slot's initial value,
                                          // written by the loader, and
                                          // previous is the destination
                                          // displaced by this binding.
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
                                   QString& error, const bool requireAtomic)
{
    return releaseBindings(bindingIds, std::nullopt, removeGateways, released, error, requireAtomic);
}

std::int32_t PatchService::releaseBindings(const std::vector<std::uint64_t>& bindingIds,
                                           const std::optional<std::uint64_t> owner,
                                           const bool removeGateways,
                                           std::vector<std::uint64_t>& released, QString& error,
                                           const bool requireAtomic)
{
    released.clear();
    error.clear();
    if (!onPatchingThread(error)) {
        return RUNTIME_AGENT_PATCH_UNBIND_REFUSED;
    }
    struct EntryMember {
        PatchManager* manager;
        void* entry;
        std::uint64_t id;
    };
    std::vector<EntryMember> entries;
    std::vector<TrapGeneration*> generations;
    std::vector<TrapEntry*> traps;
    std::vector<std::uint64_t> wordIds;
    std::unordered_set<std::uint64_t> requested;
    for (const std::uint64_t id : bindingIds) {
        if (!requested.insert(id).second) {
            error = QStringLiteral("binding %1 is repeated").arg(id);
            return RUNTIME_AGENT_PATCH_UNBIND_REFUSED;
        }
        std::uint64_t holder = 0;
        bool live = false;
        if (PatchManager* manager = managerHolding(id)) {
            for (const auto& [liveId, liveOwner] : manager->liveBindings()) {
                if (liveId == id) {
                    const PatchStatus status = manager->status();
                    entries.push_back({manager, status.site->entry, id});
                    holder = liveOwner;
                    live = true;
                    break;
                }
            }
        } else if (TrapEntry* trap = trapHolding(id)) {
            for (TrapGeneration& generation : trap->generations) {
                if (generation.id == id) {
                    generations.push_back(&generation);
                    holder = generation.owner;
                    live = true;
                    break;
                }
            }
            if (std::find(traps.begin(), traps.end(), trap) == traps.end()) {
                traps.push_back(trap);
            }
        } else if (m_slots.ownerOf(id, holder)) {
            wordIds.push_back(id);
            live = true;
        }
        if (!live) {
            error = QStringLiteral("binding %1 is not live").arg(id);
            return RUNTIME_AGENT_PATCH_UNBIND_NOT_LIVE;
        }
        if (owner.has_value() && *owner != holder) {
            error = QStringLiteral("binding %1 belongs to another module").arg(id);
            return RUNTIME_AGENT_PATCH_UNBIND_WRONG_OWNER;
        }
    }

    std::vector<SelectionPublication::Change> changes;
    std::unordered_set<PatchManager*> managers;
    for (const EntryMember& member : entries) {
        if (managers.insert(member.manager).second) {
            changes.emplace_back(member.entry, member.manager->selectionWord(),
                                 member.manager->destinationWithout(requested));
        }
    }
    for (const auto* trap : traps) {
        const TrapGeneration* remaining = trap->newestLive(&requested);
        changes.emplace_back(trap->gateway.entry, trap->gateway.selection,
                             remaining != nullptr ? remaining->replacement : trap->gateway.original,
                             trap->gateway.pendingSelection);
    }
    const bool changesGateway = std::any_of(changes.begin(), changes.end(), [](const auto& change) {
        return change.direct->load(std::memory_order_acquire) != change.after;
    });
    const std::optional<std::size_t> slotWriteLimit = requireAtomic
        ? std::optional<std::size_t>{changesGateway ? 0U : 1U} : std::nullopt;
    auto& publication = SelectionPublication::instance();
    std::string why;
    std::size_t failed = 0;
    if (!m_slots.releaseMany(wordIds, owner, released, why, slotWriteLimit,
                             [&](std::string& reason) { return publication.prepare(changes, failed, reason); })) {
        error = QString::fromStdString(why);
        return RUNTIME_AGENT_PATCH_UNBIND_REFUSED;
    }
    std::unordered_set<std::uint64_t> committed(released.begin(), released.end());
    for (auto* manager : managers) manager->recordRelease(requested);
    for (const auto& member : entries) committed.insert(member.id);
    for (auto* generation : generations) {
        generation->released = true;
        committed.insert(generation->id);
    }
    publication.publish(changes);
    const auto appendDiagnostic = [](QString& messages, const QString& message) {
        if (!messages.isEmpty()) messages.append(QStringLiteral("; "));
        messages.append(message);
    };
    released.clear();
    for (const auto id : bindingIds) {
        if (committed.contains(id)) {
            released.push_back(id);
        }
    }

    // Putting the original text back at gateways without live bindings is
    // cleanup and not part of selecting bindings. When the cleanup is refused,
    // the gateway stays installed and selects the original.
    QString cleanupErrors;
    if (removeGateways) {
        std::unordered_set<void*> checked;
        for (const EntryMember& member : entries) {
            if (member.manager->state() == PatchState::GatewayOriginal && checked.insert(member.entry).second) {
                if (!removeGateway(member.entry, why) || !why.empty()) {
                    appendDiagnostic(cleanupErrors, QStringLiteral("%1: %2").arg(addressText(member.entry),
                                                                                 QString::fromStdString(why)));
                }
            }
        }
        for (TrapEntry* trap : traps) {
            if (trap->newestLive() == nullptr) {
                if (removeTrapGateway(trap->gateway, why)) {
                    trap->installed = false;
                }
                if (!why.empty()) {
                    appendDiagnostic(cleanupErrors, QStringLiteral("%1: %2").arg(addressText(trap->gateway.entry),
                                                                                 QString::fromStdString(why)));
                }
            }
        }
    }
    if (m_observer) {
        for (const auto& change : changes) m_observer(change.entry);
    }
    if (!cleanupErrors.isEmpty()) {
        error = QStringLiteral("released; gateway cleanup reported: %1")
                    .arg(cleanupErrors);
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
        error.clear();
        if (!onPatchingThread(error)) {
            return RUNTIME_AGENT_PATCH_UNBIND_REFUSED;
        }
        TrapEntry& held = **trap;
        std::vector<std::uint64_t> live;
        for (auto generation = held.generations.rbegin(); generation != held.generations.rend();
             ++generation) {
            if (!generation->released) {
                live.push_back(generation->id);
            }
        }
        if (!live.empty()) {
            return release(live, removeGateways, released, error);
        }
        // Every binding was released earlier: the byte still traps, and the
        // trap continues into the original, until the byte is put back.
        if (!removeGateways) {
            error = QStringLiteral("there is no binding at %1").arg(addressText(entry));
            return RUNTIME_AGENT_PATCH_UNBIND_NOT_LIVE;
        }
        std::string why;
        if (!removeTrapGateway(held.gateway, why)) {
            error = QStringLiteral("the trap at %1 stays: %2")
                        .arg(addressText(entry), QString::fromStdString(why));
            return RUNTIME_AGENT_PATCH_UNBIND_REFUSED;
        }
        held.installed = false;
        error = QString::fromStdString(why);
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
        released.clear();
        error = QStringLiteral("there is no binding at %1").arg(addressText(entry));
        return RUNTIME_AGENT_PATCH_UNBIND_NOT_LIVE;
    }
    if (!ids.empty()) {
        return release(ids, removeGateways, released, error);
    }
    released.clear();
    error.clear();
    if (!onPatchingThread(error)) {
        return RUNTIME_AGENT_PATCH_UNBIND_REFUSED;
    }
    std::string why;
    if (!PatchRegistry::instance().knows(entry) || !removeGateway(entry, why)) {
        error = QStringLiteral("the gateway at %1 stays: %2")
                    .arg(addressText(entry),
                         why.empty() ? QStringLiteral("the entry does not have a gateway") : QString::fromStdString(why));
        return RUNTIME_AGENT_PATCH_UNBIND_REFUSED;
    }
    error = QString::fromStdString(why);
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
    // Reports the thread cleared last by the drain: a long hold was spent
    // waiting for that thread.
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
    // Lists each slot redirected by a module (bindSlot), as one item beside
    // the entries: the caller, the symbol, the kind of call, the original
    // destination, the selected destination, and the binding and owner that
    // selected it.
    QJsonArray result;
    for (const GotSlotStatus& slot : m_slots.status()) {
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
        // The function's symbol and its origin (describeFunction), then the
        // entry's state.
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
