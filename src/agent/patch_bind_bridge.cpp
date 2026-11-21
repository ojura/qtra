// The patch service and the module check by interface, delivered into a host
// that is already running and was built before them: the patch-service module.
//
// Such a host answers patch_bind through ModuleManager::bindReplacement, which
// refuses every target but the one its registry was made for, patch_unbind
// through ModuleManager::releaseBinding, and decides whether a module may load
// by build id in ModuleRegistry::open. This module contains the current core
// patching code (PatchService, compiled into it, with a registry of its own)
// and the module check (module_interface.cpp), and redirects those functions
// of the running host:
//
//   bindReplacement  a target this module's registry manages goes to it; a
//                    target the host's own registry manages, or whose entry
//                    another patcher has already redirected, goes to what the
//                    entry selected before this module (the host's original,
//                    or an earlier generation); any other target goes to this
//                    module.
//   releaseBinding   an id this module handed out goes to it, any other to what
//                    was selected before (see "Binding ids" below).
//   open             a module with an interface record is decided from its file
//                    before dlopen, against the record of the interface the
//                    host was built from, which this module contains
//                    (RUNTIME_AGENT_BRIDGE_HOST_RECORD); a module without one
//                    goes to what was selected before (the host's own check, or
//                    an earlier generation's, which sends it to the host's),
//                    whose refusal is reworded to name the live path. The host's
//                    snippet.load takes no list of accepted headers, so the
//                    operator names them first with the accept action, for one
//                    module file.
//
// It is the one thing that cannot be delivered through patch_bind, because it
// is what answers patch_bind; every other fix to an older host is an ordinary
// module that calls patch_bind. The admission fields of module.list are one:
// the check writes each verdict into the host's stash (module_admission.h),
// and the admission-report module (modules/admission_report.cpp) adds them to
// module.list. Each time master's PatchService changes, a new generation of
// this module is built and installed on top of the one before (Succession).
//
// Admission. The check writes a verdict when it decides: "interface" or
// "accepted" after dlopen returns the handle of a module admitted by its
// record, and for a module without a record, after the host's own check
// returns its handle, "stamp" when that check compared the module's build id
// with the host's and "unchecked" when the module reported none. Each entry
// records the path of the file it was decided for. At install it writes one
// for every loaded module that has none, or whose entry was decided for
// another file: the host's own verdict for a module loaded before any check
// generation or loaded without a record. A module with a record that was
// loaded after the generation below and has no entry gets none, and status
// lists it under withoutAdmission. An entry without a path, which a
// generation that recorded none wrote, is completed with the module's path, a
// one-off conversion (admitLoadedModules says what that assumes). A write the
// stash refuses, because another module wrote the entry under that key, is
// listed under stashRefused. Loads are answered on the agent's thread, which
// is also where this module runs.
//
// While the check is installed the host's record is also in the host's stash,
// under the key tools/module_interface.py names (BRIDGE_RECORD_KEY), where
// tools read it to build a module against this host's interface and to say
// before a load whether it would be admitted.
//
// Succession. When one of these functions already begins with a relocated
// gateway, because an earlier generation is installed, this one takes it over
// without a code write: it stores its own function into the word the gateway
// reads, one aligned store, and passes to the word's previous value whatever it
// does not own. Bindings made through the earlier generation stay its own and
// are released through it. The earlier generation's status is read once at
// install, through its own run entry point, for its range of binding ids and
// its pending acceptances. status says, for each of the three functions, whose
// function its word selects now. Releasing this generation stores the previous
// values back, so the generation below answers binds and decides loads again;
// it refuses while a newer generation's function is selected over one of its
// own. The host's record stays in the stash then: it describes the host and
// not a generation, and every generation for one host build carries the same
// record. Only a generation that installed the check itself, with none below,
// takes the record out when it is released. The stash entry keeps this
// generation as its writer, and agentctl sends an accepted header to the
// entry's writer, so after such a release an accept goes to the generation
// below by its own accept action. The earlier
// generations are not released while this one is installed: that would put
// the host's originals back over this one, and this one passes calls to their
// functions. A patch_bind of a function an earlier generation manages,
// ModuleRegistry::open among them, is bound by that generation, whose binding
// is then selected over the word this one stored; status shows that too.
//
// Binding ids. The host's own patcher numbers from 1. Each generation takes a
// range of bindingIdRange ids at install: the first the second range, and a
// successor the range after the one the generation below reports
// (firstBindingId), or, from one built before it reported one, the range its
// live bindings are in, its own redirects being among them. So no two
// installed generations hand out the same id, whatever build each came from,
// and a release goes to the generation that handed the id out
// (PatchService::handedOut).
//
// What it depends on in the host: the parameter lists of the functions it
// finds by name, which their mangled names encode and dlsym checks, the layout
// of runtime_agent::PatchBinding {id, original, previous}, and the "handle",
// "id", "path" and "stamped" fields of a module.list entry. It carries no
// build-id stamp and no interface record, so a host checking build ids loads
// it as an unstamped module.
//
// Requests:
//   {"describe": true}                     answered with {name, executor,
//                                          installed} before anything else, as
//                                          every module answers it
//                                          (include/agent/module_handover.h);
//                                          nothing is installed by it
//   {} or {"action": "install"}            installs what is not installed
//   {"action": "status"}
//   {"action": "check", "symbols": [...]}  the planner's answer for each target
//                                          (a name, a "0x" address, or
//                                          {symbol, object, offset}) without
//                                          writing anything, as patch.check
//                                          gives it on a host with PatchService
//   {"action": "accept", "path": file, "headers": [...]}
//                                          the operator accepts the difference
//                                          of these headers for the next load
//                                          of that file; a difference in the
//                                          layout options is never accepted
//   {"action": "release", "bindingIds": [...]} or {"entry": symbol or
//       "0x<address>", "object": path, "offset": ...}, optionally
//       "removeGateways": true             the operator's release, for
//                                          bindings made through this module;
//                                          a symbol is resolved as the host's
//                                          patch.release resolves it
// Any other request, an unknown action or one that names none and is not
// empty, is refused with the list of these.
// release (snippet.release) takes this module's redirects out again.
//
// Of the module conventions, it follows these: it answers describe, and its
// descriptor declares the gui executor, since its check and its patch service
// work on the agent's thread. It writes no "<name>/installed" entry and no
// "<name>/handover": those name one current generation that a reload replaces
// and hands its configuration to, and generations of this module stack
// instead. Several are installed at once, the newest selected; a release
// gives the selection back to the generation below, which cannot write the
// installed entry at that moment, so the entry's writer would name a released
// generation. A new generation reads what it takes over (the range of binding
// ids, the pending acceptances) from the installed one's status, which stays
// installed below it, so there is nothing to hand over. agentctl finds the
// generation whose check decides loads by asking each one's status
// (deciding_bridge).

#include "agent/address_text.h"
#include "agent/agent_abi.h"
#include "agent/build_id.h"
#include "agent/host_extensions.h"
#include "agent/host_symbols.h"
#include "agent/module_admission.h"
#include "agent/module_handover.h"
#include "agent/module_interface.h"
#include "agent/patch_manager.h"
#include "agent/patch_registry.h"
#include "agent/patch_service.h"
#include "agent/runtime_agent.h"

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

constexpr const char* bridgeName = runtime_agent::module_admission::checkModuleName;
constexpr const char* bindSymbol = runtime_agent::host_symbols::managerBindReplacement;
constexpr const char* releaseSymbol = runtime_agent::host_symbols::managerReleaseBinding;
constexpr const char* openSymbol = runtime_agent::host_symbols::registryOpen;
constexpr const char* registrySymbol = runtime_agent::host_symbols::registryInstance;
constexpr const char* listSymbol = runtime_agent::host_symbols::registryList;
constexpr const char* hostRegistrySymbol = runtime_agent::host_symbols::patchRegistryInstance;
constexpr const char* hostKnowsSymbol = runtime_agent::host_symbols::patchRegistryKnows;
constexpr std::uint64_t bridgeOwner = 0x7ffffffffULL;
// The size of each generation's range of binding ids.
constexpr std::uint64_t bindingIdRange = 1ULL << 48;

using Bind = int (*)(void* self, void* target, void* replacement, unsigned long long owner,
                     bool acceptIncompleteCoverage, runtime_agent::PatchBinding& binding,
                     QString& error);
using Release = int (*)(void* self, std::uint64_t bindingId, unsigned long long owner,
                        QString& error);
using Open = void* (*)(void* self, const QString& path, QString& buildId, bool& stamped,
                       QString& error);
using RegistryInstance = void* (*)();
using RegistryList = QJsonArray (*)(const void* registry);
using HostRegistry = void* (*)();
using HostKnows = bool (*)(const void* registry, void* entry);

// What each redirected host function selected before this module.
std::atomic<Bind> previousBind{nullptr};
std::atomic<Release> previousRelease{nullptr};
std::atomic<Open> previousOpen{nullptr};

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
// The redirects bound through this module's own PatchService.
std::vector<std::uint64_t> ownRedirects;
std::uint64_t checkBinding = 0;
// The first binding id this module hands out, taken at its first install.
std::uint64_t firstBindingId = 0;
QString bindingIdsFrom;
QJsonObject bridgeBelow;
int admittedByInterface = 0;
int refusedByInterface = 0;
int passedToHost = 0;
// Headers the operator accepted, per module file, until that file's next load.
QHash<QString, QStringList> acceptances;
// A copy of the host struct from the install, for the stash writes the check
// makes outside an invocation (agent_abi.h allows that copy).
RuntimeAgentHost stashHost{};
bool canWriteStash = false;
int admissionsWritten = 0;
// Entries without a path that the install completed with the module's path.
int admissionsCompleted = 0;
// The handles whose entry the stash refused to take, with the path the verdict
// was decided for and stash_put's code, until a later write for the handle is
// taken. The module id is looked up when status is read.
QHash<QString, QJsonObject> stashRefused;
// Loaded modules with a record that were loaded after the generation below
// and have no admission entry, by module id.
QJsonArray withoutAdmission;

bool checkInstalled()
{
    return checkBinding != 0 || openTakeover.word != nullptr;
}

const runtime_agent::InterfaceRecord& builtHostRecord()
{
    static const runtime_agent::InterfaceRecord record =
        runtime_agent::parseInterfaceRecord(QByteArray(hostInterfaceRecord));
    return record;
}

// The verdict of the host's own check: it compared build ids when stamped.
runtime_agent::ModuleAdmission hostVerdict(const bool stamped)
{
    return {stamped ? QStringLiteral("stamp") : QStringLiteral("unchecked"), 0, {}};
}

QByteArray admissionKey(const QString& handle)
{
    return runtime_agent::module_admission::stashKey(QString::fromLatin1(bridgeName), handle).toUtf8();
}

// The admission entry the stash holds for this handle, and the path it was
// decided for; false when there is none or it is not a verdict.
bool storedAdmission(const QString& handle, runtime_agent::ModuleAdmission& admission, QString& path)
{
    return canWriteStash && !handle.isEmpty()
        && runtime_agent::module_admission::readEntry(stashHost, handle, admission, path)
        == runtime_agent::module_admission::EntryRead::read;
}

// Writes a module's verdict, decided for the file at path, where the
// admission-report module reads it. A write the stash refuses (-2: the entry
// under the key was written by another module, whose name the host compares)
// is kept for status.
bool writeAdmission(const QString& handle, const QString& path, const runtime_agent::ModuleAdmission& admission)
{
    if (!canWriteStash || handle.isEmpty()) {
        return false;
    }
    const QByteArray bytes = runtime_agent::module_admission::entryBytes(admission, path);
    const std::int32_t code = stashHost.stash_put(stashHost.agent_context, admissionKey(handle).constData(),
                                                  bytes.constData(), bytes.size(), 1);
    if (code < 0) {
        stashRefused.insert(handle, QJsonObject{{QStringLiteral("handle"), handle},
                                                {QStringLiteral("path"), path},
                                                {QStringLiteral("code"), code}});
        return false;
    }
    stashRefused.remove(handle);
    return true;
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

// The newer module-ABI calls for modules of a host built before them
// (host_extensions.h), answered by this module's patch service. The calling
// module is the owner, read from the host's module context.
std::uint64_t ownerOf(void* agentContext)
{
    const auto* context = static_cast<const RuntimeAgent::ModuleContext*>(agentContext);
    return context != nullptr && context->module != nullptr ? context->module->id : 0;
}

std::int32_t extensionBindSet(void* agentContext, const RuntimeAgentPatchRequest* requests,
                              const std::uint32_t count, const std::uint32_t flags,
                              RuntimeAgentPatchBinding* out, std::uint32_t* failedIndex)
{
    const std::uint64_t owner = ownerOf(agentContext);
    if (owner == 0 || requests == nullptr || out == nullptr || count == 0) {
        return RUNTIME_AGENT_PATCH_BIND_REFUSED;
    }
    std::vector<runtime_agent::PatchRequest> set;
    for (std::uint32_t index = 0; index < count; ++index) {
        set.push_back(runtime_agent::PatchRequest{requests[index].target, requests[index].replacement});
    }
    std::vector<runtime_agent::PatchBinding> bindings;
    std::size_t failed = 0;
    QString error;
    const std::int32_t code = runtime_agent::PatchService::instance().bind(
        set, owner, (flags & RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE) != 0, bindings, failed, error,
        [out, count](const std::vector<runtime_agent::PatchBinding>& prepared) {
            for (std::uint32_t index = 0; index < count; ++index) {
                out[index] = RuntimeAgentPatchBinding{prepared[index].id, prepared[index].original,
                                                      prepared[index].previous};
            }
        });
    if (failedIndex != nullptr) {
        *failedIndex = static_cast<std::uint32_t>(failed);
    }
    return code;
}

std::int32_t extensionUnbindSet(void* agentContext, const std::uint64_t* ids, const std::uint32_t count)
{
    const std::uint64_t owner = ownerOf(agentContext);
    if (owner == 0 || ids == nullptr || count == 0) {
        return RUNTIME_AGENT_PATCH_UNBIND_REFUSED;
    }
    QString error;
    return runtime_agent::PatchService::instance().unbind(
        std::vector<std::uint64_t>(ids, ids + count), owner, error);
}

std::int32_t extensionBindSlot(void* agentContext, const char* caller, const char* symbol,
                               void* replacement, RuntimeAgentPatchBinding* out)
{
    const std::uint64_t owner = ownerOf(agentContext);
    if (owner == 0 || caller == nullptr || symbol == nullptr || out == nullptr) {
        return RUNTIME_AGENT_PATCH_BIND_REFUSED;
    }
    runtime_agent::PatchBinding binding;
    QString error;
    return runtime_agent::PatchService::instance().bindSlot(
        QString::fromUtf8(caller), QString::fromUtf8(symbol), replacement, owner, binding, error,
        [out](const runtime_agent::PatchBinding& prepared) {
            *out = RuntimeAgentPatchBinding{prepared.id, prepared.original, prepared.original};
        });
}

std::int32_t extensionBindTrap(void* agentContext, void* target, void* replacement,
                               const std::uint32_t flags, RuntimeAgentPatchBinding* out)
{
    const std::uint64_t owner = ownerOf(agentContext);
    if (owner == 0 || out == nullptr) {
        return RUNTIME_AGENT_PATCH_BIND_REFUSED;
    }
    runtime_agent::PatchBinding binding;
    QString error;
    return runtime_agent::PatchService::instance().bindTrap(
        target, replacement, owner, (flags & RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE) != 0, binding,
        error, [out](const runtime_agent::PatchBinding& prepared) {
            *out = RuntimeAgentPatchBinding{prepared.id, prepared.original, prepared.previous};
        });
}

const RuntimeAgentHostExtensions extensionTable{
    sizeof(RuntimeAgentHostExtensions), &extensionBindSet, &extensionUnbindSet,
    &extensionBindSlot, &extensionBindTrap};

// Published while this generation answers bind and release, in memory only.
void publishExtensions(const RuntimeAgentHost* host, const bool publish)
{
    if (host == nullptr || host->struct_size < offsetof(RuntimeAgentHost, stash_drop) + sizeof(void*)) {
        return;
    }
    if (publish) {
        const RuntimeAgentHostExtensions* pointer = &extensionTable;
        (void)host->stash_put(host->agent_context, host_extensions::hostExtensionsKey, &pointer,
                              sizeof pointer, 1);
    } else if (host_extensions::table(host) == &extensionTable) {
        (void)host->stash_drop(host->agent_context, host_extensions::hostExtensionsKey);
    }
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
                        "python3 tools/agentctl.py compile <source> --host <pid>, which records "
                        "that, and it loads into this running process when its headers match");
        }
        // A module loaded afresh was decided by the host's own check; one
        // already loaded keeps the verdict it was let in by.
        if (handle != nullptr && !alreadyLoaded
            && writeAdmission(runtime_agent::addressText(handle), absolutePath, hostVerdict(stamped))) {
            ++admissionsWritten;
        }
        return handle;
    }
    const QStringList accept = acceptances.take(absolutePath);
    const runtime_agent::InterfaceVerdict verdict =
        runtime_agent::compareInterfaces(record, builtHostRecord(), accept);
    if (!verdict.agrees) {
        ++refusedByInterface;
        error = runtime_agent::interfaceRefusal(record, verdict, absolutePath)
                    .replace(QStringLiteral("load it with acceptHeaders naming"),
                             QStringLiteral("run this module with {\"action\": \"accept\", "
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
    if (writeAdmission(runtime_agent::addressText(handle), absolutePath,
                       {verdict.accepted.isEmpty() ? QStringLiteral("interface") : QStringLiteral("accepted"),
                        verdict.compared, verdict.accepted})) {
        ++admissionsWritten;
    }
    return handle;
}

// Whether entry begins with a gateway another patcher installed: one this
// module's own registry installed, at an earlier install, is not one.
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

// The modules the host has loaded, as module.list lists them, or false when
// the host has no registry list with the parameters this module was written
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

// The refused writes, each with the module id module.list gives its handle
// now (null when no loaded module has it).
QJsonArray refusedWrites()
{
    QJsonArray modules;
    QHash<QString, QJsonValue> ids;
    if (!stashRefused.isEmpty() && hostModules(modules)) {
        for (const QJsonValue& module : modules) {
            ids.insert(module.toObject().value(QStringLiteral("handle")).toString(),
                       module.toObject().value(QStringLiteral("id")));
        }
    }
    QJsonArray refused;
    for (auto it = stashRefused.begin(); it != stashRefused.end(); ++it) {
        QJsonObject write = it.value();
        write.insert(QStringLiteral("moduleId"), ids.value(it.key(), QJsonValue()));
        refused.append(write);
    }
    return refused;
}

// The loaded module whose object holds `function`: its module id and file as
// module.list gives them, or the reason there is none.
QJsonObject moduleHolding(const void* function)
{
    Dl_info info{};
    if (function == nullptr || ::dladdr(function, &info) == 0 || info.dli_fname == nullptr) {
        return QJsonObject{{QStringLiteral("function"), runtime_agent::addressText(function)},
                           {QStringLiteral("module"), QJsonValue()},
                           {QStringLiteral("note"),
                            QStringLiteral("in no loaded object: a relocated copy of the host's own "
                                           "first instructions, which is the original")}};
    }
    QJsonObject held{{QStringLiteral("function"), runtime_agent::addressText(function)},
                     {QStringLiteral("file"), QString::fromLocal8Bit(info.dli_fname)},
                     {QStringLiteral("module"), QJsonValue()}};
    void* handle = ::dlopen(info.dli_fname, RTLD_NOW | RTLD_NOLOAD);
    QJsonArray modules;
    if (handle != nullptr && hostModules(modules)) {
        for (const QJsonValue& module : modules) {
            if (module.toObject().value(QStringLiteral("handle")).toString() == runtime_agent::addressText(handle)) {
                held.insert(QStringLiteral("module"), module.toObject().value(QStringLiteral("id")));
            }
        }
    }
    if (handle != nullptr) {
        ::dlclose(handle);
    }
    return held;
}

// An earlier generation, found by a function a gateway word selects.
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

// The generation whose module holds `function`, and its status, asked through
// its own run entry point. The struct it is handed is a copy of this
// invocation's host struct, which agent_abi.h allows, with the request and the
// answer pointed at this function.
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
    bridge.handle = runtime_agent::addressText(handle);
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

// The first id of the range a generation hands out ids from, by its status:
// what it reports, or, from one built before it reported it, the range its
// live bindings are in. Every id a generation hands out is in its one range,
// so any live id says which: an entry lists its bindings ("bindings") and
// names the one it selects ("selectedBinding"), and a generation built before
// entries listed their bindings reports only the second. 0 when none says.
std::uint64_t rangeOf(const QJsonObject& status)
{
    if (status.contains(QStringLiteral("firstBindingId"))) {
        return status.value(QStringLiteral("firstBindingId")).toString().toULongLong();
    }
    std::uint64_t highest = 0;
    for (const QJsonValue& value : status.value(QStringLiteral("entries")).toArray()) {
        const QJsonObject entry = value.toObject();
        highest = std::max<std::uint64_t>(
            highest, entry.value(QStringLiteral("selectedBinding")).toString().toULongLong());
        for (const QJsonValue& binding : entry.value(QStringLiteral("bindings")).toArray()) {
            highest = std::max<std::uint64_t>(
                highest,
                binding.toObject().value(QStringLiteral("id")).toString().toULongLong());
        }
    }
    return highest - highest % bindingIdRange;
}

// Takes this module's range of binding ids, above the generation below's,
// before anything is bound through it.
bool takeBindingIds(void* bind, const RuntimeAgentHost* host, QString& error)
{
    if (firstBindingId != 0) {
        return true;
    }
    if (!redirectedBefore(bind)) {
        firstBindingId = bindingIdRange;
        bindingIdsFrom = QStringLiteral("the second range: no generation was installed before this "
                                        "one, and the host's own ids are in the first");
    } else {
        const EarlierBridge below =
            bridgeHolding(__atomic_load_n(gatewayWord(bind), __ATOMIC_ACQUIRE), host);
        if (!below.found) {
            // A released generation leaves its gateway selecting the original,
            // whose copy is in no loaded object, and may hand out ids again
            // from its own range if it is installed again.
            error = QStringLiteral("bindReplacement is redirected by something this module cannot "
                                   "ask for its binding ids (%1), so it cannot take a range apart "
                                   "from that one's; nothing was changed")
                        .arg(below.why);
            return false;
        }
        const std::uint64_t belowFirst = rangeOf(below.status);
        if (belowFirst == 0 || belowFirst > UINT64_MAX - 2 * bindingIdRange) {
            error = QStringLiteral("the generation below (%1) reports no range of binding ids and "
                                   "holds no live binding to find it by; nothing was changed")
                        .arg(below.path);
            return false;
        }
        firstBindingId = belowFirst + bindingIdRange;
        bindingIdsFrom = QStringLiteral("the range after the generation below's, which starts at %1")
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

// Whose function the word at a redirected entry selects, and whether it is
// this module's.
QJsonObject selectedAt(const char* symbol, void* ours)
{
    void* entry = ::dlsym(RTLD_DEFAULT, symbol);
    void** word = entry != nullptr ? gatewayWord(entry) : nullptr;
    if (word == nullptr) {
        return QJsonObject{{QStringLiteral("redirected"), false}};
    }
    void* now = __atomic_load_n(word, __ATOMIC_ACQUIRE);
    QJsonObject selected = moduleHolding(now);
    selected.insert(QStringLiteral("redirected"), true);
    selected.insert(QStringLiteral("ours"), now == ours);
    return selected;
}

QJsonObject selection()
{
    return QJsonObject{
        {QStringLiteral("bindReplacement"), selectedAt(bindSymbol, reinterpret_cast<void*>(&bridgedBind))},
        {QStringLiteral("releaseBinding"),
         selectedAt(releaseSymbol, reinterpret_cast<void*>(&bridgedRelease))},
        {QStringLiteral("open"), selectedAt(openSymbol, reinterpret_cast<void*>(&checkedOpen))},
    };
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
        {QStringLiteral("selected"), selection()},
        {QStringLiteral("moduleCheck"), checkInstalled()},
        {QStringLiteral("recordDescribesThisHost"), expectedHost},
        {QStringLiteral("admittedByInterface"), admittedByInterface},
        {QStringLiteral("refusedByInterface"), refusedByInterface},
        {QStringLiteral("passedToHostCheck"), passedToHost},
        {QStringLiteral("admissionsWritten"), admissionsWritten},
        {QStringLiteral("admissionsCompleted"), admissionsCompleted},
        {QStringLiteral("withoutAdmission"), withoutAdmission},
        {QStringLiteral("stashRefused"), refusedWrites()},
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
            "parameters this module was written for, so it is either built with the general "
            "patch_bind already or older than 2026-08-29; nothing was changed");
        return false;
    }
    if (!takeBindingIds(bind, host, error)) {
        return false;
    }
    // Releases first, so a release of an id this module hands out finds it.
    if (takeOver(release, reinterpret_cast<void*>(&bridgedRelease), releaseTakeover)) {
        previousRelease.store(reinterpret_cast<Release>(releaseTakeover.previous));
        if (!takeOver(bind, reinterpret_cast<void*>(&bridgedBind), bindTakeover)) {
            error = QStringLiteral("releaseBinding has a gateway and bindReplacement does not, "
                                   "which no generation leaves; releaseBinding was put back");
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

// Redirects one more host function: takes over the gateway an earlier
// generation installed there, or binds through this module's PatchService,
// which decides how the write at the entry is made safe as for every redirect
// here. keep is handed what the entry selected before, ahead of the first
// call. binding is set when it was bound; false with error set when it was
// refused.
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

// Writes an admission entry for every loaded module that has none or whose
// entry was decided for another file, and completes an entry without a path.
void admitLoadedModules(const EarlierBridge& below, const bool decidedBelow)
{
    QJsonArray modules;
    if (!canWriteStash || !hostModules(modules)) {
        return;
    }
    const quint64 belowId = below.moduleId.toULongLong();
    withoutAdmission = QJsonArray{};
    for (const QJsonValue& value : modules) {
        const QJsonObject module = value.toObject();
        const QString handle = module.value(QStringLiteral("handle")).toString();
        if (handle.isEmpty()) {
            continue;
        }
        const QString path = module.value(QStringLiteral("path")).toString();
        runtime_agent::ModuleAdmission stored;
        QString storedPath;
        if (storedAdmission(handle, stored, storedPath)) {
            if (storedPath.isEmpty()) {
                // A one-off conversion, and the only place an entry without a
                // path is read: generations up to 7c20411 wrote entries without
                // the file they were decided for (host 151979 has them from its
                // module 9). It is removed once no host of the 1b010c0c binary
                // with a 7c20411 generation is running.
                // The assumption that completes such an entry: it was written by
                // the generation below while that generation's check was
                // installed, and the check has stayed installed since, so every
                // load that could have taken this handle over wrote a newer
                // entry. decidedBelow says a check is installed now, not that it
                // never left. An entry without a generation below is left as it
                // is, and the report does not use it (module_admission.h, notFor).
                if (decidedBelow && writeAdmission(handle, path, stored)) {
                    ++admissionsCompleted;
                }
                continue;
            }
            if (runtime_agent::module_admission::notFor(handle, storedPath, path).isEmpty()) {
                continue;
            }
        }
        const quint64 id = module.value(QStringLiteral("id")).toString().toULongLong();
        if (!decidedBelow || (belowId != 0 && id <= belowId)
            || !runtime_agent::readInterfaceRecord(path).present) {
            if (writeAdmission(handle, path, hostVerdict(module.value(QStringLiteral("stamped")).toBool()))) {
                ++admissionsWritten;
            }
        } else {
            withoutAdmission.append(module.value(QStringLiteral("id")));
        }
    }
}

bool installCheck(const RuntimeAgentHost* host, QString& error)
{
    if (checkInstalled()) {
        return true;
    }
    if (runtime_agent::hostBuildId() != QStringLiteral(RUNTIME_AGENT_BRIDGE_HOST_BUILD_ID)) {
        error = QStringLiteral("the interface record this module was built with describes build "
                               "%1, and this process is build %2, so the module check is not "
                               "installed")
                    .arg(QStringLiteral(RUNTIME_AGENT_BRIDGE_HOST_BUILD_ID),
                         runtime_agent::hostBuildId());
        return false;
    }
    void* open = ::dlsym(RTLD_DEFAULT, openSymbol);
    if (open == nullptr) {
        error = QStringLiteral("this host has no ModuleRegistry::open with the parameters this "
                               "module was written for");
        return false;
    }
    // The generation whose check is installed now, if any: its pending
    // acceptances are for loads this one decides from now on.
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
    const QJsonObject pending = below.status.value(QStringLiteral("pendingAcceptances")).toObject();
    for (auto it = pending.begin(); it != pending.end(); ++it) {
        QStringList headers;
        for (const QJsonValue& header : it.value().toArray()) {
            headers.append(header.toString());
        }
        acceptances.insert(it.key(), headers);
    }
    admitLoadedModules(below, decidedBelow);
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
            request.value(QStringLiteral("entry")), request.value(QStringLiteral("object")),
            request.value(QStringLiteral("offset")), unknown);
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
        fail(host, QStringLiteral("%1. This module releases the bindings made through it; a "
                                  "binding made through an earlier generation or the host's own "
                                  "path is released through that")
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

// The planner's answer for each target, written nowhere.
void check(const RuntimeAgentHost* host, const QJsonObject& request)
{
    QJsonArray answers;
    for (const QJsonValue& value : request.value(QStringLiteral("symbols")).toArray()) {
        answers.append(runtime_agent::PatchService::instance().checkNamed(value));
    }
    finish(host, QJsonObject{{QStringLiteral("symbols"), answers}});
}

extern const RuntimeAgentSnippet descriptor;

void run(const RuntimeAgentHost* host)
{
    const QJsonObject request =
        QJsonDocument::fromJson(QByteArray(host->request_json(host->invocation_context)))
            .object();
    if (module_handover::answerDescribe(host, request, descriptor,
                                                       previousBind.load() != nullptr || checkInstalled())) {
        return;
    }
    const QString action = request.value(QStringLiteral("action")).toString();
    const QStringList actions{QStringLiteral("install"), QStringLiteral("status"), QStringLiteral("check"),
                              QStringLiteral("release"), QStringLiteral("accept")};
    if ((action.isEmpty() && !request.isEmpty()) || (!action.isEmpty() && !actions.contains(action))) {
        fail(host, QStringLiteral("this module takes {} or {\"action\": %1}, or {\"describe\": true}; "
                                  "this request names %2")
                       .arg(actions.join(QStringLiteral(" | ")),
                            action.isEmpty() ? QStringLiteral("no action") : QStringLiteral("the action %1").arg(action)));
        return;
    }
    if (action == QStringLiteral("status")) {
        finish(host, status());
        return;
    }
    if (action == QStringLiteral("check")) {
        check(host, request);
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
    if (!canWriteStash && host->struct_size >= offsetof(RuntimeAgentHost, stash_drop) + sizeof(void*)) {
        std::memcpy(&stashHost, host, std::min<std::size_t>(host->struct_size, sizeof stashHost));
        stashHost.invocation_context = nullptr;
        canWriteStash = true;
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
    publishExtensions(host, true);
    QJsonObject result = status();
    if (!checked) {
        result.insert(QStringLiteral("moduleCheckRefused"), error);
    }
    finish(host, result);
}

void release(const RuntimeAgentHost* host)
{
    // A newer generation's function selected over one of this module's: it
    // stores this module's functions back when it is released, so it goes first.
    const QJsonObject selected = selection();
    for (auto it = selected.begin(); it != selected.end(); ++it) {
        const QJsonObject word = it.value().toObject();
        const bool installedHere = (it.key() == QStringLiteral("bindReplacement") && previousBind.load() != nullptr)
            || (it.key() == QStringLiteral("releaseBinding") && previousRelease.load() != nullptr)
            || (it.key() == QStringLiteral("open") && checkInstalled());
        if (installedHere && word.value(QStringLiteral("redirected")).toBool()
            && !word.value(QStringLiteral("ours")).toBool()) {
            fail(host, QStringLiteral("%1 selects the function at %2 in %3 (module %4) over this "
                                      "module's; release that module first")
                           .arg(it.key(), word.value(QStringLiteral("function")).toString(),
                                word.value(QStringLiteral("file")).toString(),
                                word.value(QStringLiteral("module")).toString()));
            return;
        }
    }
    runtime_agent::PatchService& service = runtime_agent::PatchService::instance();
    std::vector<std::uint64_t> ours = ownRedirects;
    if (checkBinding != 0) {
        ours.push_back(checkBinding);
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
        fail(host, QStringLiteral("%1 binding(s) made through this module are still live; release "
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
    const bool checkBelow = openTakeover.word != nullptr;
    for (TakenOver* taken : {&bindTakeover, &releaseTakeover, &openTakeover}) {
        if (taken->word != nullptr) {
            void* expected = taken->ours;
            (void)__atomic_compare_exchange_n(taken->word, &expected, taken->previous, false,
                                              __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            *taken = TakenOver{};
        }
    }
    // The record describes the host, so it stays while a check below
    // decides loads with the same record.
    if (hadCheck && !checkBelow) {
        publishRecord(host, false);
    }
    // The newer calls stop with this generation: the one below, if any, has
    // its own table or none.
    publishExtensions(host, false);
    ownRedirects.clear();
    checkBinding = 0;
    previousBind.store(nullptr);
    previousRelease.store(nullptr);
    QJsonObject result = status();
    if (checkBelow) {
        result.insert(QStringLiteral("note"),
                      QStringLiteral("the check installed before this module decides loads again, "
                                     "with the same record, which stays in the stash under this "
                                     "module's name; an accepted header goes to that module by its "
                                     "own accept action. The admission entries this module wrote "
                                     "stay: they are true of the loaded modules"));
    }
    finish(host, result);
}

const RuntimeAgentSnippet descriptor{
    RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), bridgeName, &run, &release, "gui",
};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init()
{
    return &descriptor;
}
