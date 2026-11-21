// The general patch_bind, the operator's release and the module check by
// interface, delivered into a host that is already running and was built
// before them.
//
// Such a host answers patch_bind through ModuleManager::bindReplacement, which
// refuses every target but the one its registry was made for, patch_unbind
// through ModuleManager::releaseBinding, decides whether a module may load by
// build id in ModuleRegistry::open, and writes each module's module.list entry
// in ModuleRegistry::describe without saying how the module was let in. This
// module contains the current core patching code (PatchService, compiled into
// it, with a registry of its own) and the module check (module_interface.cpp),
// and redirects those functions of the running host:
//
//   bindReplacement  a target this bridge's registry manages goes to it; a
//                    target the host's own registry manages, or whose entry
//                    another patcher has already redirected, goes to what the
//                    entry selected before this bridge (the host's original, or
//                    an earlier bridge); any other target goes to this bridge.
//   releaseBinding   an id this bridge handed out goes to it, any other to what
//                    was selected before (see "Binding ids" below).
//   open             a module with an interface record is decided from its file
//                    before dlopen, against the record of the interface the
//                    host was built from, which this module contains
//                    (RUNTIME_AGENT_BRIDGE_HOST_RECORD); a module without one
//                    goes to what was selected before (the host's own check, or
//                    an earlier bridge's, which sends it to the host's), whose
//                    refusal is reworded to name the live path. The host's
//                    snippet.load takes no list of accepted headers, so the
//                    operator names them first with the accept action, for one
//                    module file.
//   describe         calls what was selected before and adds admittedBy,
//                    interfaceHeadersCompared and acceptedHeaders to the entry
//                    of every module whose admission this bridge knows, with
//                    the names and meanings a host with the module check writes
//                    (module_registry.cpp): "interface" or "accepted" for a
//                    module this bridge or the bridge below it decided by its
//                    record, and for a module the host's own check let in,
//                    "stamp" when that check compared the module's build id
//                    with the host's, or "unchecked" when it loaded the module
//                    without a comparison (no build id), with 0 headers
//                    compared. An entry whose module this bridge has no verdict
//                    for, or that names no handle, is returned as the host
//                    wrote it.
//
// open and describe are redirected only together, and only in a host whose
// record this bridge contains: such a host predates the module check, so its
// describe writes no admission. When the host's own entries already report
// admission, describe is left alone.
//
// Admissions are kept by the module's handle, which describe writes into each
// entry, so the replacement reads nothing of the host's LoadedModule. At
// install, every module already loaded gets its verdict: the bridge below
// recorded it (its status's admissions, by path, the newest for each path), or
// the host's own check decided it (a module loaded before the bridge below, or
// without a record), or, for a module with a record loaded after the bridge
// below whose status no longer lists it, nothing (status: withoutVerdict).
// Every load from then on is recorded as it is decided. Loads and module.list
// are answered on the agent's thread, which is also where this module runs.
//
// While the check is installed the host's record is also in the host's stash,
// under the key tools/module_interface.py names (BRIDGE_RECORD_KEY), where
// tools read it to build a module against
// this host's interface and to say before a load whether it would be admitted.
//
// Succession. When one of these functions already begins with a relocated
// gateway, because an earlier bridge is installed, this bridge takes it over
// without a code write: it stores its own function into the word the gateway
// reads, one aligned store, and passes to the word's previous value whatever it
// does not own. Bindings made through the earlier bridge stay its own and are
// released through it. The earlier bridge's status is read once at install,
// through its own run entry point, for its range of binding ids, its
// admissions and its pending acceptances. Releasing this bridge stores the
// previous values back; the bridge below then decides loads again, and running
// its install action puts its record back in the stash. The earlier bridges
// are not released while this one is installed: that would put the host's
// originals back over this one, and this one passes calls to their functions.
// A patch_bind of a function an earlier bridge manages, ModuleRegistry::open
// among them, is bound by that bridge, whose binding is then selected over the
// word this one stored. status reports whether this bridge's functions are
// still the ones selected.
//
// Binding ids. The host's own patcher numbers from 1. Each bridge takes a
// range of bindingIdRange ids at install: the first bridge the second range,
// and a successor the range after the one the bridge below reports
// (firstBindingId), or, from a bridge built before it reported one, the range
// its live bindings are in, its own redirects being among them. So no two
// installed bridges hand out the same id, whatever build each came from, and a
// release goes to the bridge that handed the id out (PatchService::handedOut).
//
// What it depends on in the host: the parameter lists of the functions it
// finds by name, which their mangled names encode and dlsym checks, the layout of
// runtime_agent::PatchBinding {id, original, previous}, and the "handle" field
// of a module.list entry. It carries no build-id stamp and no interface record,
// so a host checking build ids loads it as an unstamped module.
//
// Requests:
//   {} or {"action": "install"}            installs what is not installed
//   {"action": "status"}
//   {"action": "accept", "path": file, "headers": [...]}
//                                          the operator accepts the difference
//                                          of these headers for the next load
//                                          of that file; a difference in the
//                                          layout options is never accepted
//   {"action": "release", "bindingIds": [...]} or {"entry": symbol or
//       "0x<address>", "object": path, "offset": ...}, optionally
//       "removeGateways": true             the operator's release, for
//                                          bindings made through this bridge;
//                                          a symbol is resolved as the host's
//                                          patch.release resolves it
// release (snippet.release) takes this bridge's redirects out again.

#include "agent/agent_abi.h"
#include "agent/build_id.h"
#include "agent/module_interface.h"
#include "agent/patch_manager.h"
#include "agent/patch_registry.h"
#include "agent/patch_service.h"

#include RUNTIME_AGENT_BRIDGE_HOST_RECORD

#include <QDebug>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <functional>
#include <vector>

#include <dlfcn.h>

namespace {

constexpr const char* bridgeName = "general patch_bind bridge";
constexpr const char* bindSymbol =
    "_ZN13ModuleManager15bindReplacementEPvS0_ybRN13runtime_agent12PatchBindingER7QString";
constexpr const char* releaseSymbol = "_ZN13ModuleManager14releaseBindingEmyR7QString";
constexpr const char* openSymbol = "_ZN13runtime_agent14ModuleRegistry4openERK7QStringRS1_RbS4_";
constexpr const char* describeSymbol =
    "_ZN13runtime_agent14ModuleRegistry8describeERKNS0_12LoadedModuleE";
constexpr const char* registrySymbol = "_ZN13runtime_agent14ModuleRegistry8instanceEv";
constexpr const char* listSymbol = "_ZNK13runtime_agent14ModuleRegistry4listEv";
constexpr const char* hostRegistrySymbol = "_ZN13runtime_agent13PatchRegistry8instanceEv";
constexpr const char* hostKnowsSymbol = "_ZNK13runtime_agent13PatchRegistry5knowsEPv";
constexpr std::uint64_t bridgeOwner = 0x7ffffffffULL;
// The size of each bridge's range of binding ids.
constexpr std::uint64_t bindingIdRange = 1ULL << 48;

using Bind = int (*)(void* self, void* target, void* replacement, unsigned long long owner,
                     bool acceptIncompleteCoverage, runtime_agent::PatchBinding& binding,
                     QString& error);
using Release = int (*)(void* self, std::uint64_t bindingId, unsigned long long owner,
                        QString& error);
using Open = void* (*)(void* self, const QString& path, QString& buildId, bool& stamped,
                       QString& error);
// ModuleRegistry::describe(const LoadedModule&), static: the entry is returned
// through the hidden pointer, as for any function returning a QJsonObject.
using Describe = QJsonObject (*)(const void* module);
using RegistryInstance = void* (*)();
using RegistryList = QJsonArray (*)(const void* registry);
using HostRegistry = void* (*)();
using HostKnows = bool (*)(const void* registry, void* entry);

// What each redirected host function selected before this bridge.
std::atomic<Bind> previousBind{nullptr};
std::atomic<Release> previousRelease{nullptr};
std::atomic<Open> previousOpen{nullptr};
std::atomic<Describe> previousDescribe{nullptr};

// A redirect made by taking over another patcher's gateway: the word it
// stored into, and what that word held.
struct TakenOver {
    void** word = nullptr;
    void* previous = nullptr;
    void* ours = nullptr;
};
TakenOver bindTakeover;
TakenOver releaseTakeover;
TakenOver openTakeover;
TakenOver describeTakeover;
// The redirects bound through this bridge's own PatchService.
std::vector<std::uint64_t> ownRedirects;
std::uint64_t checkBinding = 0;
std::uint64_t describeBinding = 0;
// The first binding id this bridge hands out, taken at its first install.
std::uint64_t firstBindingId = 0;
QString bindingIdsFrom;
QJsonObject bridgeBelow;
int admittedByInterface = 0;
int refusedByInterface = 0;
int passedToHost = 0;
// Headers the operator accepted, per module file, until that file's next load.
QHash<QString, QStringList> acceptances;
// The last loads this bridge decided, newest last.
QJsonArray admissions;
constexpr qsizetype keptAdmissions = 64;

// How a module was let in, as module.list reports it.
struct Verdict {
    QString by;
    int compared = 0;
    QStringList accepted;
};
// By the module's handle, as module.list writes it.
QHash<QString, Verdict> verdicts;
int inheritedVerdicts = 0;
QJsonArray withoutVerdict;
QString moduleListRefused;

bool checkInstalled()
{
    return checkBinding != 0 || openTakeover.word != nullptr;
}

bool describing()
{
    return describeBinding != 0 || describeTakeover.word != nullptr;
}

QString pointerString(const void* pointer)
{
    // As the host's module registry writes a handle.
    return QStringLiteral("0x%1").arg(reinterpret_cast<quintptr>(pointer), 0, 16);
}

const runtime_agent::InterfaceRecord& builtHostRecord()
{
    static const runtime_agent::InterfaceRecord record =
        runtime_agent::parseInterfaceRecord(QByteArray(hostInterfaceRecord));
    return record;
}

void noteAdmission(const QString& path, const QString& by, const runtime_agent::InterfaceVerdict& verdict)
{
    admissions.append(QJsonObject{
        {QStringLiteral("path"), path},
        {QStringLiteral("admittedBy"), by},
        {QStringLiteral("interfaceHeadersCompared"), verdict.compared},
        {QStringLiteral("acceptedHeaders"), QJsonArray::fromStringList(verdict.accepted)},
        {QStringLiteral("differing"), QJsonArray::fromStringList(verdict.differing)},
    });
    while (admissions.size() > keptAdmissions) {
        admissions.removeFirst();
    }
}

// The verdict of the host's own check: it compared build ids when stamped.
Verdict hostVerdict(const bool stamped)
{
    return Verdict{stamped ? QStringLiteral("stamp") : QStringLiteral("unchecked"), 0, {}};
}

bool hostManages(void* target)
{
    auto instance = reinterpret_cast<HostRegistry>(::dlsym(RTLD_DEFAULT, hostRegistrySymbol));
    auto knows = reinterpret_cast<HostKnows>(::dlsym(RTLD_DEFAULT, hostKnowsSymbol));
    return instance != nullptr && knows != nullptr && knows(instance(), target);
}

// The word a relocated gateway at this entry reads its destination from, or
// null when the entry does not begin with one.
void** gatewayWord(void* entry)
{
    const auto* bytes = static_cast<const std::uint8_t*>(entry);
    if (bytes[0] != 0xFFU || bytes[1] != 0x25U) {
        return nullptr;
    }
    std::int32_t displacement = 0;
    std::memcpy(&displacement, bytes + 2, sizeof displacement);
    return reinterpret_cast<void**>(reinterpret_cast<std::uintptr_t>(entry) + 6
                                    + static_cast<std::intptr_t>(displacement));
}

int bridgedBind(void* self, void* target, void* replacement, const unsigned long long owner,
                const bool acceptIncompleteCoverage, runtime_agent::PatchBinding& binding,
                QString& error)
{
    const bool ours = runtime_agent::PatchRegistry::instance().knows(target);
    if (!ours && (hostManages(target) || gatewayWord(target) != nullptr)) {
        return previousBind.load()(self, target, replacement, owner, acceptIncompleteCoverage,
                                   binding, error);
    }
    std::vector<runtime_agent::PatchBinding> out;
    std::size_t failed = 0;
    const std::int32_t code = runtime_agent::PatchService::instance().bind(
        {{target, replacement}}, owner, acceptIncompleteCoverage, out, failed, error);
    if (code == RUNTIME_AGENT_PATCH_OK) {
        binding = out.front();
    }
    return code;
}

int bridgedRelease(void* self, const std::uint64_t bindingId, const unsigned long long owner,
                   QString& error)
{
    if (runtime_agent::PatchService::instance().handedOut(bindingId)) {
        return runtime_agent::PatchService::instance().unbind({bindingId}, owner, error);
    }
    return previousRelease.load()(self, bindingId, owner, error);
}

// The module check, with the record of the interface this host was built
// from. A module without a record goes to what was selected before.
void* checkedOpen(void* self, const QString& path, QString& buildId, bool& stamped,
                  QString& error)
{
    const QString absolutePath = QFileInfo(path).absoluteFilePath();
    const QByteArray encoded = QFile::encodeName(absolutePath);
    void* resident = ::dlopen(encoded.constData(), RTLD_NOW | RTLD_LOCAL | RTLD_NOLOAD);
    const bool alreadyLoaded = resident != nullptr;
    if (alreadyLoaded) {
        ::dlclose(resident);
    }
    const runtime_agent::InterfaceRecord record = runtime_agent::readInterfaceRecord(absolutePath);
    if (alreadyLoaded || !record.present || !QFileInfo(absolutePath).isFile()) {
        ++passedToHost;
        void* handle = previousOpen.load()(self, path, buildId, stamped, error);
        if (handle == nullptr && error.contains(QStringLiteral("restart the application"))) {
            error = QStringLiteral(
                        "this module carries the build id of another build and no record of "
                        "the host interface it was compiled against. Rebuild it with "
                        "tools/compile_snippet.py, which records that, and it loads into "
                        "this running process when its headers match");
        }
        // A module loaded afresh was decided by the host's own check; one
        // already loaded keeps the verdict it was let in by.
        if (handle != nullptr && !alreadyLoaded) {
            verdicts.insert(pointerString(handle), hostVerdict(stamped));
        }
        return handle;
    }
    const QStringList accept = acceptances.take(absolutePath);
    const runtime_agent::InterfaceVerdict verdict =
        runtime_agent::compareInterfaces(record, builtHostRecord(), accept);
    if (!verdict.agrees) {
        ++refusedByInterface;
        noteAdmission(absolutePath, QStringLiteral("refused"), verdict);
        error = runtime_agent::interfaceRefusal(record, verdict, absolutePath)
                    .replace(QStringLiteral("load it with acceptHeaders naming"),
                             QStringLiteral("run this bridge with {\"action\": \"accept\", "
                                            "\"path\": <the file>, \"headers\": [...]} naming"))
                    .replace(QStringLiteral(" (agentctl.py reload --accept-header for each)"),
                             QStringLiteral(" before loading it"));
        return nullptr;
    }
    ::dlerror();
    void* handle = ::dlopen(encoded.constData(), RTLD_NOW | RTLD_LOCAL);
    if (handle == nullptr) {
        const char* message = ::dlerror();
        error = QStringLiteral("dlopen(%1) failed: %2")
                    .arg(absolutePath, QString::fromLocal8Bit(message != nullptr ? message : ""));
        return nullptr;
    }
    auto report = reinterpret_cast<const char* (*)()>(
        ::dlsym(handle, "runtime_agent_target_build_id"));
    buildId = report != nullptr && report() != nullptr ? QString::fromLatin1(report()) : QString();
    stamped = true;
    ++admittedByInterface;
    const QString by =
        verdict.accepted.isEmpty() ? QStringLiteral("interface") : QStringLiteral("accepted");
    noteAdmission(absolutePath, by, verdict);
    verdicts.insert(pointerString(handle), Verdict{by, verdict.compared, verdict.accepted});
    return handle;
}

// The host's entry for a module, with how it was let in when this bridge
// knows that, and otherwise as the host wrote it.
QJsonObject describedWithAdmission(const void* module)
{
    QJsonObject entry = previousDescribe.load()(module);
    const auto found = verdicts.constFind(entry.value(QStringLiteral("handle")).toString());
    if (found == verdicts.constEnd()) {
        return entry;
    }
    entry.insert(QStringLiteral("admittedBy"), found->by);
    entry.insert(QStringLiteral("interfaceHeadersCompared"), found->compared);
    entry.insert(QStringLiteral("acceptedHeaders"), QJsonArray::fromStringList(found->accepted));
    return entry;
}

// Whether entry begins with a gateway another patcher installed: one this
// bridge's own registry installed, at an earlier install, is not one.
bool redirectedBefore(void* entry)
{
    return gatewayWord(entry) != nullptr && !runtime_agent::PatchRegistry::instance().knows(entry);
}

// Takes over the gateway another patcher installed at entry, or reports that
// there is none to take over.
bool takeOver(void* entry, void* ours, TakenOver& taken)
{
    if (!redirectedBefore(entry)) {
        return false;
    }
    void** word = gatewayWord(entry);
    taken.word = word;
    taken.ours = ours;
    taken.previous = __atomic_exchange_n(word, ours, __ATOMIC_ACQ_REL);
    return true;
}

bool stillSelected(const TakenOver& taken)
{
    return taken.word == nullptr || __atomic_load_n(taken.word, __ATOMIC_ACQUIRE) == taken.ours;
}

// The modules the host has loaded, as module.list lists them, or false when
// the host has no registry list with the parameters this bridge was written
// for.
bool hostModules(QJsonArray& modules)
{
    auto instance = reinterpret_cast<RegistryInstance>(::dlsym(RTLD_DEFAULT, registrySymbol));
    auto list = reinterpret_cast<RegistryList>(::dlsym(RTLD_DEFAULT, listSymbol));
    if (instance == nullptr || list == nullptr) {
        return false;
    }
    modules = list(instance());
    return true;
}

// An earlier bridge, found by a function a gateway word selects.
struct EarlierBridge {
    bool found = false;
    QString path;
    QString handle;
    QString moduleId;
    QJsonObject status;
    QString why;
};

struct StatusAnswer {
    QByteArray json;
    QByteArray error;
};

// The bridge whose module holds `function`, and its status, asked through its
// own run entry point. The struct it is handed is a copy of this invocation's
// host struct, which agent_abi.h allows, with the request and the answer
// pointed at this function.
EarlierBridge bridgeHolding(void* function, const RuntimeAgentHost* host)
{
    EarlierBridge bridge;
    Dl_info info{};
    if (function == nullptr || ::dladdr(function, &info) == 0 || info.dli_fname == nullptr) {
        bridge.why = QStringLiteral("the function the gateway selects is in no loaded object");
        return bridge;
    }
    bridge.path = QString::fromLocal8Bit(info.dli_fname);
    void* handle = ::dlopen(info.dli_fname, RTLD_NOW | RTLD_NOLOAD);
    if (handle == nullptr) {
        bridge.why = QStringLiteral("%1 is not loaded by its name").arg(bridge.path);
        return bridge;
    }
    bridge.handle = pointerString(handle);
    auto init = reinterpret_cast<RuntimeAgentSnippetInit>(
        ::dlsym(handle, "runtime_agent_snippet_init"));
    Dl_info initInfo{};
    const RuntimeAgentSnippet* earlier = nullptr;
    if (init != nullptr && ::dladdr(reinterpret_cast<void*>(init), &initInfo) != 0
        && initInfo.dli_fbase == info.dli_fbase) {
        earlier = init();
    }
    if (earlier == nullptr || earlier->abi_version != RUNTIME_AGENT_ABI || earlier->run == nullptr
        || earlier->name_utf8 == nullptr || std::strcmp(earlier->name_utf8, bridgeName) != 0) {
        ::dlclose(handle);
        bridge.why = QStringLiteral("%1 is not a %2").arg(bridge.path, QString::fromLatin1(bridgeName));
        return bridge;
    }
    StatusAnswer answer;
    RuntimeAgentHost proxy{};
    std::memcpy(&proxy, host, std::min<std::size_t>(host->struct_size, sizeof proxy));
    proxy.invocation_context = &answer;
    proxy.request_json = [](void*) -> const char* { return "{\"action\":\"status\"}"; };
    proxy.complete_json = [](void* context, const char* json) {
        static_cast<StatusAnswer*>(context)->json = json;
    };
    proxy.fail = [](void* context, const char* error) {
        static_cast<StatusAnswer*>(context)->error = error;
    };
    earlier->run(&proxy);
    ::dlclose(handle);
    if (answer.json.isEmpty()) {
        bridge.why = QStringLiteral("%1 did not answer its status: %2")
                         .arg(bridge.path, QString::fromUtf8(answer.error));
        return bridge;
    }
    bridge.found = true;
    bridge.status = QJsonDocument::fromJson(answer.json).object();
    QJsonArray modules;
    if (hostModules(modules)) {
        for (const QJsonValue& module : modules) {
            if (module.toObject().value(QStringLiteral("handle")).toString() == bridge.handle) {
                bridge.moduleId = module.toObject().value(QStringLiteral("id")).toString();
            }
        }
    }
    return bridge;
}

// The first id of the range a bridge hands out ids from, by its status: what
// it reports, or, from a bridge built before it reported it, the range its
// live bindings are in. 0 when neither says.
std::uint64_t rangeOf(const QJsonObject& status)
{
    if (status.contains(QStringLiteral("firstBindingId"))) {
        return status.value(QStringLiteral("firstBindingId")).toString().toULongLong();
    }
    std::uint64_t highest = 0;
    for (const QJsonValue& entry : status.value(QStringLiteral("entries")).toArray()) {
        for (const QJsonValue& binding :
             entry.toObject().value(QStringLiteral("bindings")).toArray()) {
            highest = std::max<std::uint64_t>(
                highest,
                binding.toObject().value(QStringLiteral("id")).toString().toULongLong());
        }
    }
    return highest - highest % bindingIdRange;
}

// Takes this bridge's range of binding ids, above the bridge below's, before
// anything is bound through it.
bool takeBindingIds(void* bind, const RuntimeAgentHost* host, QString& error)
{
    if (firstBindingId != 0) {
        return true;
    }
    if (!redirectedBefore(bind)) {
        firstBindingId = bindingIdRange;
        bindingIdsFrom = QStringLiteral("the second range: no bridge was installed before this one, "
                                        "and the host's own ids are in the first");
    } else {
        const EarlierBridge below =
            bridgeHolding(__atomic_load_n(gatewayWord(bind), __ATOMIC_ACQUIRE), host);
        if (!below.found) {
            // A released bridge leaves its gateway selecting the original,
            // whose copy is in no loaded object, and may hand out ids again
            // from its own range if it is installed again.
            error = QStringLiteral("bindReplacement is redirected by something this bridge cannot "
                                   "ask for its binding ids (%1), so it cannot take a range apart "
                                   "from that one's; nothing was changed")
                        .arg(below.why);
            return false;
        }
        const std::uint64_t belowFirst = rangeOf(below.status);
        if (belowFirst == 0 || belowFirst > UINT64_MAX - 2 * bindingIdRange) {
            error = QStringLiteral("the bridge below (%1) reports no range of binding ids and holds "
                                   "no live binding to find it by; nothing was changed")
                        .arg(below.path);
            return false;
        }
        firstBindingId = belowFirst + bindingIdRange;
        bindingIdsFrom = QStringLiteral("the range after the bridge below's, which starts at %1")
                             .arg(belowFirst);
        bridgeBelow = QJsonObject{
            {QStringLiteral("path"), below.path},
            {QStringLiteral("moduleId"), below.moduleId.isEmpty() ? QJsonValue()
                                                                  : QJsonValue(below.moduleId)},
            {QStringLiteral("firstBindingId"), QString::number(belowFirst)},
        };
    }
    runtime_agent::PatchManager::startBindingIdsAt(firstBindingId);
    return true;
}

QJsonObject status()
{
    const bool expectedHost =
        runtime_agent::hostBuildId() == QStringLiteral(RUNTIME_AGENT_BRIDGE_HOST_BUILD_ID);
    QJsonObject result{
        {QStringLiteral("redirected"), previousBind.load() != nullptr},
        {QStringLiteral("tookOverBind"), bindTakeover.word != nullptr},
        {QStringLiteral("tookOverRelease"), releaseTakeover.word != nullptr},
        {QStringLiteral("tookOverOpen"), openTakeover.word != nullptr},
        {QStringLiteral("tookOverDescribe"), describeTakeover.word != nullptr},
        {QStringLiteral("stillSelected"), stillSelected(bindTakeover) && stillSelected(releaseTakeover)
                                              && stillSelected(openTakeover)
                                              && stillSelected(describeTakeover)},
        {QStringLiteral("moduleCheck"), checkInstalled()},
        {QStringLiteral("recordDescribesThisHost"), expectedHost},
        {QStringLiteral("moduleListAdmission"), describing()},
        {QStringLiteral("admittedByInterface"), admittedByInterface},
        {QStringLiteral("refusedByInterface"), refusedByInterface},
        {QStringLiteral("passedToHostCheck"), passedToHost},
        {QStringLiteral("admissions"), admissions},
        {QStringLiteral("verdicts"), static_cast<qint64>(verdicts.size())},
        {QStringLiteral("inheritedVerdicts"), inheritedVerdicts},
        {QStringLiteral("withoutVerdict"), withoutVerdict},
        {QStringLiteral("pendingAcceptances"), [] {
             QJsonObject pending;
             for (auto it = acceptances.begin(); it != acceptances.end(); ++it) {
                 pending.insert(it.key(), QJsonArray::fromStringList(it.value()));
             }
             return pending;
         }()},
        {QStringLiteral("recordHeaders"), builtHostRecord().headers.size()},
        {QStringLiteral("firstBindingId"), firstBindingId == 0
             ? QJsonValue() : QJsonValue(QString::number(firstBindingId))},
        {QStringLiteral("bindingIdsFrom"), bindingIdsFrom},
        {QStringLiteral("entries"), runtime_agent::PatchService::instance().entries()},
    };
    if (!bridgeBelow.isEmpty()) {
        result.insert(QStringLiteral("bridgeBelow"), bridgeBelow);
    }
    if (!moduleListRefused.isEmpty()) {
        result.insert(QStringLiteral("moduleListAdmissionRefused"), moduleListRefused);
    }
    return result;
}

void finish(const RuntimeAgentHost* host, const QJsonObject& result)
{
    host->complete_json(host->invocation_context,
                        QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
}

void fail(const RuntimeAgentHost* host, const QString& error)
{
    host->fail(host->invocation_context, error.toUtf8().constData());
}

bool installRedirects(const RuntimeAgentHost* host, QString& error)
{
    if (previousBind.load() != nullptr) {
        return true;
    }
    void* bind = ::dlsym(RTLD_DEFAULT, bindSymbol);
    void* release = ::dlsym(RTLD_DEFAULT, releaseSymbol);
    if (bind == nullptr || release == nullptr) {
        error = QStringLiteral(
            "this host has no ModuleManager::bindReplacement and releaseBinding with the "
            "parameters this bridge was written for, so it is either built with the general "
            "patch_bind already or older than 2026-08-29; nothing was changed");
        return false;
    }
    if (!takeBindingIds(bind, host, error)) {
        return false;
    }
    // Releases first, so a release of an id this bridge hands out finds it.
    if (takeOver(release, reinterpret_cast<void*>(&bridgedRelease), releaseTakeover)) {
        previousRelease.store(reinterpret_cast<Release>(releaseTakeover.previous));
        if (!takeOver(bind, reinterpret_cast<void*>(&bridgedBind), bindTakeover)) {
            error = QStringLiteral("releaseBinding has a gateway and bindReplacement does not, "
                                   "which no bridge leaves; releaseBinding was put back");
            __atomic_store_n(releaseTakeover.word, releaseTakeover.previous, __ATOMIC_RELEASE);
            releaseTakeover = TakenOver{};
            return false;
        }
        previousBind.store(reinterpret_cast<Bind>(bindTakeover.previous));
        return true;
    }
    std::vector<runtime_agent::PatchBinding> out;
    std::size_t failed = 0;
    const std::int32_t code = runtime_agent::PatchService::instance().bind(
        {{release, reinterpret_cast<void*>(&bridgedRelease)},
         {bind, reinterpret_cast<void*>(&bridgedBind)}},
        bridgeOwner, true, out, failed, error,
        [](const std::vector<runtime_agent::PatchBinding>& prepared) {
            previousRelease.store(reinterpret_cast<Release>(prepared[0].original));
            previousBind.store(reinterpret_cast<Bind>(prepared[1].original));
        });
    if (code != RUNTIME_AGENT_PATCH_OK) {
        previousBind.store(nullptr);
        previousRelease.store(nullptr);
        error = QStringLiteral("redirecting the host's patch_bind failed at %1: %2")
                    .arg(failed == 0 ? QStringLiteral("releaseBinding")
                                     : QStringLiteral("bindReplacement"),
                         error);
        return false;
    }
    ownRedirects = {out[0].id, out[1].id};
    return true;
}

// Redirects one more host function: takes over the gateway an earlier bridge
// installed there, or binds through this bridge's PatchService, which decides
// how the write at the entry is made safe as for every redirect here. keep is
// handed what the entry selected before, ahead of the first call. binding is
// set when it was bound; false with error set when it was refused.
bool redirect(void* entry, void* ours, TakenOver& taken, std::uint64_t& binding,
              const std::function<void(void* previous)>& keep, QString& error)
{
    if (takeOver(entry, ours, taken)) {
        keep(taken.previous);
        return true;
    }
    std::vector<runtime_agent::PatchBinding> out;
    std::size_t failed = 0;
    if (runtime_agent::PatchService::instance().bind(
            {{entry, ours}}, bridgeOwner, true, out, failed, error,
            [&keep](const std::vector<runtime_agent::PatchBinding>& prepared) {
                keep(prepared[0].original);
            })
        != RUNTIME_AGENT_PATCH_OK) {
        return false;
    }
    binding = out.front().id;
    return true;
}

bool installCheck(const RuntimeAgentHost* host, QString& error)
{
    if (checkInstalled()) {
        return true;
    }
    if (runtime_agent::hostBuildId() != QStringLiteral(RUNTIME_AGENT_BRIDGE_HOST_BUILD_ID)) {
        error = QStringLiteral("the interface record this bridge was built with describes build "
                               "%1, and this process is build %2, so the module check is not "
                               "installed")
                    .arg(QStringLiteral(RUNTIME_AGENT_BRIDGE_HOST_BUILD_ID),
                         runtime_agent::hostBuildId());
        return false;
    }
    void* open = ::dlsym(RTLD_DEFAULT, openSymbol);
    if (open == nullptr) {
        error = QStringLiteral("this host has no ModuleRegistry::open with the parameters this "
                               "bridge was written for");
        return false;
    }
    // The bridge whose check is installed now, if any: its admissions are the
    // verdicts of the modules it let in, and its pending acceptances are for
    // loads this bridge decides from now on.
    EarlierBridge below;
    const bool decidedBelow = redirectedBefore(open);
    if (decidedBelow) {
        below = bridgeHolding(__atomic_load_n(gatewayWord(open), __ATOMIC_ACQUIRE), host);
    }
    if (!redirect(open, reinterpret_cast<void*>(&checkedOpen), openTakeover, checkBinding,
                  [](void* previous) { previousOpen.store(reinterpret_cast<Open>(previous)); },
                  error)) {
        error = QStringLiteral("redirecting ModuleRegistry::open failed: %1").arg(error);
        return false;
    }
    if (below.found) {
        const QJsonObject pending = below.status.value(QStringLiteral("pendingAcceptances")).toObject();
        for (auto it = pending.begin(); it != pending.end(); ++it) {
            QStringList headers;
            for (const QJsonValue& header : it.value().toArray()) {
                headers.append(header.toString());
            }
            acceptances.insert(it.key(), headers);
        }
    }

    void* describe = ::dlsym(RTLD_DEFAULT, describeSymbol);
    QJsonArray modules;
    if (describe == nullptr || !hostModules(modules)) {
        moduleListRefused = QStringLiteral("this host has no ModuleRegistry::describe and list with "
                                           "the parameters this bridge was written for");
        return true;
    }
    // When an earlier bridge redirected describe, its replacement adds the
    // verdicts it knows, and this one adds those of the loads it decides.
    if (!redirectedBefore(describe)) {
        // Every module already loaded, by its entry as the host writes it.
        for (const QJsonValue& value : modules) {
            if (value.toObject().contains(QStringLiteral("admittedBy"))) {
                moduleListRefused = QStringLiteral("this host reports admission in module.list itself");
                return true;
            }
        }
        QHash<QString, Verdict> recordedBelow;
        for (const QJsonValue& value : below.status.value(QStringLiteral("admissions")).toArray()) {
            const QJsonObject admitted = value.toObject();
            const QString by = admitted.value(QStringLiteral("admittedBy")).toString();
            if (by == QStringLiteral("interface") || by == QStringLiteral("accepted")) {
                QStringList accepted;
                for (const QJsonValue& header :
                     admitted.value(QStringLiteral("acceptedHeaders")).toArray()) {
                    accepted.append(header.toString());
                }
                recordedBelow.insert(admitted.value(QStringLiteral("path")).toString(),
                                     Verdict{by,
                                             admitted.value(QStringLiteral("interfaceHeadersCompared"))
                                                 .toInt(),
                                             accepted});
            }
        }
        const quint64 belowId = below.moduleId.toULongLong();
        inheritedVerdicts = 0;
        withoutVerdict = QJsonArray{};
        for (const QJsonValue& value : modules) {
            const QJsonObject module = value.toObject();
            const QString handle = module.value(QStringLiteral("handle")).toString();
            if (handle.isEmpty() || verdicts.contains(handle)) {
                continue;
            }
            const QString path = module.value(QStringLiteral("path")).toString();
            const quint64 id = module.value(QStringLiteral("id")).toString().toULongLong();
            if (const auto found = recordedBelow.constFind(path); found != recordedBelow.constEnd()) {
                verdicts.insert(handle, *found);
                ++inheritedVerdicts;
            } else if (!decidedBelow || (belowId != 0 && id <= belowId)
                       || !runtime_agent::readInterfaceRecord(path).present) {
                verdicts.insert(handle, hostVerdict(module.value(QStringLiteral("stamped")).toBool()));
            } else {
                withoutVerdict.append(module.value(QStringLiteral("id")));
            }
        }
    }
    QString why;
    moduleListRefused.clear();
    if (!redirect(describe, reinterpret_cast<void*>(&describedWithAdmission), describeTakeover,
                  describeBinding,
                  [](void* previous) { previousDescribe.store(reinterpret_cast<Describe>(previous)); },
                  why)) {
        moduleListRefused = QStringLiteral("redirecting ModuleRegistry::describe failed: %1").arg(why);
    }
    return true;
}

// Puts the host's record where tools read it, or takes it out again.
void publishRecord(const RuntimeAgentHost* host, const bool present)
{
    if (host == nullptr || host->struct_size < offsetof(RuntimeAgentHost, stash_drop) + sizeof(void*)) {
        return;
    }
    if (present) {
        const QByteArray text(hostInterfaceRecord);
        (void)host->stash_put(host->agent_context, hostInterfaceRecordKey, text.constData(), text.size(), 1);
    } else {
        (void)host->stash_drop(host->agent_context, hostInterfaceRecordKey);
    }
}

void operatorRelease(const RuntimeAgentHost* host, const QJsonObject& request)
{
    runtime_agent::PatchService& service = runtime_agent::PatchService::instance();
    const bool removeGateways = request.value(QStringLiteral("removeGateways")).toBool(false);
    std::vector<std::uint64_t> released;
    QString error;
    std::int32_t code = RUNTIME_AGENT_PATCH_UNBIND_NOT_LIVE;
    if (request.contains(QStringLiteral("entry"))) {
        QString unknown;
        void* entry = runtime_agent::PatchService::targetFrom(
            request.value(QStringLiteral("entry")).toString(),
            request.value(QStringLiteral("object")).toString(), request.value(QStringLiteral("offset")),
            unknown);
        if (entry == nullptr) {
            fail(host, unknown);
            return;
        }
        code = service.releaseEntry(entry, removeGateways, released, error);
    } else {
        std::vector<std::uint64_t> ids;
        for (const QJsonValue& value : request.value(QStringLiteral("bindingIds")).toArray()) {
            ids.push_back(value.toString().toULongLong());
        }
        code = service.release(ids, removeGateways, released, error);
    }
    if (code != RUNTIME_AGENT_PATCH_OK) {
        fail(host, QStringLiteral("%1. This bridge releases the bindings made through it; a "
                                  "binding made through an earlier bridge or the host's own path "
                                  "is released through that")
                       .arg(error));
        return;
    }
    QJsonArray ids;
    for (const std::uint64_t id : released) {
        ids.append(QString::number(id));
    }
    QJsonObject result = status();
    result.insert(QStringLiteral("released"), ids);
    if (!error.isEmpty()) {
        result.insert(QStringLiteral("note"), error);
    }
    finish(host, result);
}

void run(const RuntimeAgentHost* host)
{
    const QJsonObject request =
        QJsonDocument::fromJson(QByteArray(host->request_json(host->invocation_context)))
            .object();
    const QString action = request.value(QStringLiteral("action")).toString();
    if (action == QStringLiteral("status")) {
        finish(host, status());
        return;
    }
    if (action == QStringLiteral("release")) {
        operatorRelease(host, request);
        return;
    }
    if (action == QStringLiteral("accept")) {
        const QString path = QFileInfo(request.value(QStringLiteral("path")).toString())
                                 .absoluteFilePath();
        QStringList headers;
        for (const QJsonValue& header : request.value(QStringLiteral("headers")).toArray()) {
            headers.append(header.toString());
        }
        if (headers.isEmpty() || !QFileInfo(path).isFile()) {
            fail(host, QStringLiteral("accept names a module file and the headers whose "
                                      "difference its next load accepts"));
            return;
        }
        acceptances.insert(path, headers);
        finish(host, status());
        return;
    }
    QString error;
    if (!installRedirects(host, error)) {
        fail(host, error);
        return;
    }
    const bool checked = installCheck(host, error);
    if (checked) {
        publishRecord(host, true);
    }
    QJsonObject result = status();
    if (!checked) {
        result.insert(QStringLiteral("moduleCheckRefused"), error);
    }
    finish(host, result);
}

void release(const RuntimeAgentHost* host)
{
    runtime_agent::PatchService& service = runtime_agent::PatchService::instance();
    std::vector<std::uint64_t> ours = ownRedirects;
    for (const std::uint64_t binding : {checkBinding, describeBinding}) {
        if (binding != 0) {
            ours.push_back(binding);
        }
    }
    std::size_t live = 0;
    for (const QJsonValue& entry : service.entries()) {
        for (const QJsonValue& binding : entry.toObject().value(QStringLiteral("bindings")).toArray()) {
            const std::uint64_t id = binding.toObject().value(QStringLiteral("id")).toString().toULongLong();
            if (std::find(ours.begin(), ours.end(), id) == ours.end()) {
                ++live;
            }
        }
    }
    if (live != 0) {
        fail(host, QStringLiteral("%1 binding(s) made through this bridge are still live; release "
                                  "them first, or they could not be released afterwards")
                       .arg(live));
        return;
    }
    QString error;
    if (!ours.empty() && service.unbind(ours, bridgeOwner, error) != RUNTIME_AGENT_PATCH_OK) {
        fail(host, error);
        return;
    }
    const bool hadCheck = checkInstalled();
    const QJsonObject below = bridgeBelow;
    const bool checkBelow = openTakeover.word != nullptr;
    for (TakenOver* taken : {&bindTakeover, &releaseTakeover, &openTakeover, &describeTakeover}) {
        if (taken->word != nullptr) {
            void* expected = taken->ours;
            (void)__atomic_compare_exchange_n(taken->word, &expected, taken->previous, false,
                                              __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            *taken = TakenOver{};
        }
    }
    if (hadCheck) {
        publishRecord(host, false);
    }
    ownRedirects.clear();
    checkBinding = 0;
    describeBinding = 0;
    previousBind.store(nullptr);
    previousRelease.store(nullptr);
    QJsonObject result = status();
    if (checkBelow) {
        result.insert(QStringLiteral("note"),
                      QStringLiteral("the check installed before this bridge decides loads again; "
                                     "its record is out of the stash until that bridge's install "
                                     "action puts it back"));
    }
    finish(host, result);
}

const RuntimeAgentSnippet descriptor{
    RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), bridgeName, &run, &release,
};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init()
{
    return &descriptor;
}
