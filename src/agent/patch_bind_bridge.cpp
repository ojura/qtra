// The general patch_bind, the operator's release and the module check by
// interface, delivered into a host that is already running and was built
// before them.
//
// Such a host answers patch_bind through ModuleManager::bindReplacement, which
// refuses every target but the one its registry was made for, patch_unbind
// through ModuleManager::releaseBinding, and decides whether a module may load
// by build id in ModuleRegistry::open. This module contains the current core
// patching code (PatchService, compiled into it, with a registry of its own)
// and the module check (module_interface.cpp), and redirects those functions
// of the running host:
//
//   bindReplacement  a target this bridge's registry manages goes to it; a
//                    target the host's own registry manages, or whose entry
//                    another patcher has already redirected, goes to what the
//                    entry selected before this bridge (the host's original, or
//                    an earlier bridge); any other target goes to this bridge.
//   releaseBinding   an id this bridge handed out goes to it, any other to what
//                    was selected before. This build's ids start at
//                    RUNTIME_AGENT_FIRST_BINDING_ID, a range of its own.
//   open             a module with an interface record is decided from its file
//                    before dlopen, against the record of the interface the
//                    host was built from, which this module contains
//                    (RUNTIME_AGENT_BRIDGE_HOST_RECORD); a module without one
//                    goes to the host's own check, whose refusal is reworded to
//                    name the live path. The host's snippet.load takes no list
//                    of accepted headers, so the operator names them first with
//                    the accept action, for one module file.
//
// While the check is installed the host's record is also in the host's stash,
// under the key tools/module_interface.py names (BRIDGE_RECORD_KEY), where
// tools read it to build a module against
// this host's interface and to say before a load whether it would be admitted.
//
// Succession. When bindReplacement or releaseBinding already begins with a
// relocated gateway, because an earlier bridge is installed, this bridge takes
// it over without a code write: it stores its own function into the word the
// gateway reads, one aligned store, and passes to the word's previous value
// whatever it does not own. Bindings made through the earlier bridge stay its
// own and are released through it. Releasing this bridge stores the previous
// values back. Releasing the earlier bridge while this one is installed would
// put the host's originals back over this one; status reports whether this
// bridge's functions are still the ones selected.
//
// What it depends on in the host: the parameter lists of the three functions,
// which their mangled names encode and dlsym checks, and the layout of
// runtime_agent::PatchBinding {id, original, previous}. It carries no build-id
// stamp, so a host checking build ids loads it as an unstamped module.
//
// Requests:
//   {} or {"action": "install"}            installs what is not installed
//   {"action": "status"}
//   {"action": "accept", "path": file, "headers": [...]}
//                                          the operator accepts the difference
//                                          of these headers for the next load
//                                          of that file; a difference in the
//                                          layout options is never accepted
//   {"action": "release", "bindingIds": [...]} or {"entry": symbol},
//       optionally "removeGateways": true  the operator's release, for
//                                          bindings made through this bridge
// release (snippet.release) takes this bridge's redirects out again.

#include "agent/agent_abi.h"
#include "agent/build_id.h"
#include "agent/module_interface.h"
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
#include <dlfcn.h>

namespace {

constexpr const char* bindSymbol =
    "_ZN13ModuleManager15bindReplacementEPvS0_ybRN13runtime_agent12PatchBindingER7QString";
constexpr const char* releaseSymbol = "_ZN13ModuleManager14releaseBindingEmyR7QString";
constexpr const char* openSymbol = "_ZN13runtime_agent14ModuleRegistry4openERK7QStringRS1_RbS4_";
constexpr const char* hostRegistrySymbol = "_ZN13runtime_agent13PatchRegistry8instanceEv";
constexpr const char* hostKnowsSymbol = "_ZNK13runtime_agent13PatchRegistry5knowsEPv";
constexpr std::uint64_t bridgeOwner = 0x7ffffffffULL;

using Bind = int (*)(void* self, void* target, void* replacement, unsigned long long owner,
                     bool acceptIncompleteCoverage, runtime_agent::PatchBinding& binding,
                     QString& error);
using Release = int (*)(void* self, std::uint64_t bindingId, unsigned long long owner,
                        QString& error);
using Open = void* (*)(void* self, const QString& path, QString& buildId, bool& stamped,
                       QString& error);
using HostRegistry = void* (*)();
using HostKnows = bool (*)(const void* registry, void* entry);

// What each redirected host function selected before this bridge.
std::atomic<Bind> previousBind{nullptr};
std::atomic<Release> previousRelease{nullptr};
std::atomic<Open> originalOpen{nullptr};

// A redirect made by taking over another patcher's gateway: the word it
// stored into, and what that word held.
struct TakenOver {
    void** word = nullptr;
    void* previous = nullptr;
    void* ours = nullptr;
};
TakenOver bindTakeover;
TakenOver releaseTakeover;
std::vector<std::uint64_t> ownRedirects;
std::uint64_t checkBinding = 0;
int admittedByInterface = 0;
int refusedByInterface = 0;
int passedToHost = 0;
// Headers the operator accepted, per module file, until that file's next load.
QHash<QString, QStringList> acceptances;
// The last loads this bridge decided, newest last.
QJsonArray admissions;
constexpr qsizetype keptAdmissions = 64;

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
    if (bindingId >= RUNTIME_AGENT_FIRST_BINDING_ID) {
        return runtime_agent::PatchService::instance().unbind({bindingId}, owner, error);
    }
    return previousRelease.load()(self, bindingId, owner, error);
}

// The module check, with the record of the interface this host was built
// from. A module without a record goes to the host's own check.
void* checkedOpen(void* self, const QString& path, QString& buildId, bool& stamped,
                  QString& error)
{
    const QString absolutePath = QFileInfo(path).absoluteFilePath();
    const QByteArray encoded = QFile::encodeName(absolutePath);
    void* resident = ::dlopen(encoded.constData(), RTLD_NOW | RTLD_LOCAL | RTLD_NOLOAD);
    const runtime_agent::InterfaceRecord record = runtime_agent::readInterfaceRecord(absolutePath);
    if (resident != nullptr || !record.present || !QFileInfo(absolutePath).isFile()) {
        if (resident != nullptr) {
            ::dlclose(resident);
        }
        ++passedToHost;
        void* handle = originalOpen.load()(self, path, buildId, stamped, error);
        if (handle == nullptr && error.contains(QStringLiteral("restart the application"))) {
            error = QStringLiteral(
                        "this module carries the build id of another build and no record of "
                        "the host interface it was compiled against. Rebuild it with "
                        "tools/compile_snippet.py, which records that, and it loads into "
                        "this running process when its headers match");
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
    noteAdmission(absolutePath,
                  verdict.accepted.isEmpty() ? QStringLiteral("interface") : QStringLiteral("accepted"),
                  verdict);
    return handle;
}

// Takes over the gateway another patcher installed at entry, or reports why
// there is none to take over.
bool takeOver(void* entry, void* ours, TakenOver& taken)
{
    void** word = gatewayWord(entry);
    if (word == nullptr) {
        return false;
    }
    taken.word = word;
    taken.ours = ours;
    taken.previous = __atomic_exchange_n(word, ours, __ATOMIC_ACQ_REL);
    return true;
}

bool stillSelected(const TakenOver& taken)
{
    return taken.word == nullptr || __atomic_load_n(taken.word, __ATOMIC_ACQUIRE) == taken.ours;
}

QJsonObject status()
{
    const bool expectedHost =
        runtime_agent::hostBuildId() == QStringLiteral(RUNTIME_AGENT_BRIDGE_HOST_BUILD_ID);
    return QJsonObject{
        {QStringLiteral("redirected"), previousBind.load() != nullptr},
        {QStringLiteral("tookOverBind"), bindTakeover.word != nullptr},
        {QStringLiteral("tookOverRelease"), releaseTakeover.word != nullptr},
        {QStringLiteral("stillSelected"), stillSelected(bindTakeover) && stillSelected(releaseTakeover)},
        {QStringLiteral("moduleCheck"), checkBinding != 0},
        {QStringLiteral("recordDescribesThisHost"), expectedHost},
        {QStringLiteral("admittedByInterface"), admittedByInterface},
        {QStringLiteral("refusedByInterface"), refusedByInterface},
        {QStringLiteral("passedToHostCheck"), passedToHost},
        {QStringLiteral("admissions"), admissions},
        {QStringLiteral("pendingAcceptances"), [] {
             QJsonObject pending;
             for (auto it = acceptances.begin(); it != acceptances.end(); ++it) {
                 pending.insert(it.key(), QJsonArray::fromStringList(it.value()));
             }
             return pending;
         }()},
        {QStringLiteral("recordHeaders"), builtHostRecord().headers.size()},
        {QStringLiteral("firstBindingId"),
         QString::number(static_cast<unsigned long long>(RUNTIME_AGENT_FIRST_BINDING_ID))},
        {QStringLiteral("entries"), runtime_agent::PatchService::instance().entries()},
    };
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

bool installRedirects(QString& error)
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

bool installCheck(QString& error)
{
    if (checkBinding != 0) {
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
    std::vector<runtime_agent::PatchBinding> out;
    std::size_t failed = 0;
    const std::int32_t code = runtime_agent::PatchService::instance().bind(
        {{open, reinterpret_cast<void*>(&checkedOpen)}}, bridgeOwner, true, out, failed, error,
        [](const std::vector<runtime_agent::PatchBinding>& prepared) {
            originalOpen.store(reinterpret_cast<Open>(prepared[0].original));
        });
    if (code != RUNTIME_AGENT_PATCH_OK) {
        error = QStringLiteral("redirecting ModuleRegistry::open failed: %1").arg(error);
        return false;
    }
    checkBinding = out.front().id;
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
        void* entry = ::dlsym(RTLD_DEFAULT,
                              request.value(QStringLiteral("entry")).toString().toUtf8().constData());
        if (entry == nullptr) {
            fail(host, QStringLiteral("the entry names no function of this process"));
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
    if (!installRedirects(error)) {
        fail(host, error);
        return;
    }
    const bool checked = installCheck(error);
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
    std::vector<std::uint64_t> own;
    for (const QJsonValue& entry : service.entries()) {
        for (const QJsonValue& binding : entry.toObject().value(QStringLiteral("bindings")).toArray()) {
            const std::uint64_t id = binding.toObject().value(QStringLiteral("id")).toString().toULongLong();
            if (id != checkBinding
                && std::find(ownRedirects.begin(), ownRedirects.end(), id) == ownRedirects.end()) {
                own.push_back(id);
            }
        }
    }
    if (!own.empty()) {
        fail(host, QStringLiteral("%1 binding(s) made through this bridge are still live; release "
                                  "them first, or they could not be released afterwards")
                       .arg(own.size()));
        return;
    }
    QString error;
    std::vector<std::uint64_t> ours = ownRedirects;
    if (checkBinding != 0) {
        ours.push_back(checkBinding);
    }
    if (!ours.empty() && service.unbind(ours, bridgeOwner, error) != RUNTIME_AGENT_PATCH_OK) {
        fail(host, error);
        return;
    }
    for (TakenOver* taken : {&bindTakeover, &releaseTakeover}) {
        if (taken->word != nullptr) {
            void* expected = taken->ours;
            (void)__atomic_compare_exchange_n(taken->word, &expected, taken->previous, false,
                                              __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            *taken = TakenOver{};
        }
    }
    if (checkBinding != 0) {
        publishRecord(host, false);
    }
    ownRedirects.clear();
    checkBinding = 0;
    previousBind.store(nullptr);
    previousRelease.store(nullptr);
    finish(host, status());
}

const RuntimeAgentSnippet descriptor{
    RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), "general patch_bind bridge", &run, &release,
};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init()
{
    return &descriptor;
}
