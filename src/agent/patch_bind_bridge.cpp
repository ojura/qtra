// The general patch_bind, delivered into a host that is already running and
// was built before it.
//
// Such a host answers patch_bind through ModuleManager::bindReplacement, which
// refuses every target except the one whose entry its registry was made for,
// and patch_unbind through ModuleManager::releaseBinding. This module contains
// the current core patching code (PatchService and what it uses, compiled into
// it, with a registry of its own) and redirects those two functions of the
// running host to it:
//
//   - a target the host's own registry already manages goes to the host's
//     original bindReplacement, so the host keeps answering for what it
//     patched itself;
//   - any other target goes to this module's PatchService, which redirects
//     its entry by prologue relocation and writes it by spin-and-drain;
//   - a release of a binding this module handed out goes to its service, any
//     other to the host's original releaseBinding. This module's binding ids
//     start at 2^48, so the two never collide.
//
// The two redirects are made by this module's own service too: the host
// functions are relocated and drained like any other target.
//
// What it depends on in the host: the two member functions' parameter lists,
// which their mangled names encode and dlsym checks, and the layout of
// runtime_agent::PatchBinding {id, original, previous}, unchanged since the
// generations were introduced. Hosts built from 0edfa29 on (2026-08-29) qualify.
// A host built with PatchService answers patch_bind itself and has neither
// function; the module refuses there and changes nothing.
//
// It carries no build-id stamp, so a host checking build ids loads it as an
// unstamped module.
//
// Requests: {} or {"action": "install"} installs; {"action": "status"} reports.
// release puts the host's two functions back; bindings made through the bridge
// stay, owned by the modules that made them.

#include "agent/agent_abi.h"
#include "agent/patch_service.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QString>

#include <dlfcn.h>

namespace {

constexpr const char* bindSymbol =
    "_ZN13ModuleManager15bindReplacementEPvS0_ybRN13runtime_agent12PatchBindingER7QString";
constexpr const char* releaseSymbol = "_ZN13ModuleManager14releaseBindingEmyR7QString";
constexpr const char* hostRegistrySymbol = "_ZN13runtime_agent13PatchRegistry8instanceEv";
constexpr const char* hostKnowsSymbol = "_ZNK13runtime_agent13PatchRegistry5knowsEPv";
constexpr std::uint64_t bridgeOwner = 0x7ffffffffULL;

using Bind = int (*)(void* self, void* target, void* replacement, unsigned long long owner,
                     bool acceptIncompleteCoverage, runtime_agent::PatchBinding& binding,
                     QString& error);
using Release = int (*)(void* self, std::uint64_t bindingId, unsigned long long owner,
                        QString& error);
using HostRegistry = void* (*)();
using HostKnows = bool (*)(const void* registry, void* entry);

std::atomic<Bind> originalBind{nullptr};
std::atomic<Release> originalRelease{nullptr};
std::vector<std::uint64_t> redirects;

bool hostManages(void* target)
{
    auto instance = reinterpret_cast<HostRegistry>(::dlsym(RTLD_DEFAULT, hostRegistrySymbol));
    auto knows = reinterpret_cast<HostKnows>(::dlsym(RTLD_DEFAULT, hostKnowsSymbol));
    return instance != nullptr && knows != nullptr && knows(instance(), target);
}

int bridgedBind(void* self, void* target, void* replacement, const unsigned long long owner,
                const bool acceptIncompleteCoverage, runtime_agent::PatchBinding& binding,
                QString& error)
{
    if (hostManages(target)) {
        return originalBind.load()(self, target, replacement, owner, acceptIncompleteCoverage,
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
    return originalRelease.load()(self, bindingId, owner, error);
}

QJsonObject status()
{
    return QJsonObject{
        {QStringLiteral("redirected"), !redirects.empty()},
        {QStringLiteral("entries"), runtime_agent::PatchService::instance().entries()},
    };
}

void finish(const RuntimeAgentHost* host, const QJsonObject& result)
{
    host->complete_json(host->invocation_context,
                        QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
}

void install(const RuntimeAgentHost* host)
{
    if (!redirects.empty()) {
        finish(host, status());
        return;
    }
    void* bind = ::dlsym(RTLD_DEFAULT, bindSymbol);
    void* release = ::dlsym(RTLD_DEFAULT, releaseSymbol);
    if (bind == nullptr || release == nullptr) {
        host->fail(host->invocation_context,
                   "this host has no ModuleManager::bindReplacement and releaseBinding with "
                   "the parameters this bridge was written for, so it is either built with "
                   "the general patch_bind already or older than 2026-08-29; nothing was "
                   "changed");
        return;
    }
    std::vector<runtime_agent::PatchBinding> out;
    std::size_t failed = 0;
    QString error;
    const std::int32_t code = runtime_agent::PatchService::instance().bind(
        {{bind, reinterpret_cast<void*>(&bridgedBind)},
         {release, reinterpret_cast<void*>(&bridgedRelease)}},
        bridgeOwner, true, out, failed, error,
        [](const std::vector<runtime_agent::PatchBinding>& prepared) {
            originalBind.store(reinterpret_cast<Bind>(prepared[0].original));
            originalRelease.store(reinterpret_cast<Release>(prepared[1].original));
        });
    if (code != RUNTIME_AGENT_PATCH_OK) {
        host->fail(host->invocation_context,
                   QStringLiteral("redirecting the host's patch_bind failed at %1: %2")
                       .arg(failed == 0 ? QStringLiteral("bindReplacement")
                                        : QStringLiteral("releaseBinding"),
                            error)
                       .toUtf8()
                       .constData());
        return;
    }
    redirects = {out[0].id, out[1].id};
    finish(host, status());
}

void run(const RuntimeAgentHost* host)
{
    const QString action =
        QJsonDocument::fromJson(QByteArray(host->request_json(host->invocation_context)))
            .object()
            .value(QStringLiteral("action"))
            .toString();
    if (action == QStringLiteral("status")) {
        finish(host, status());
        return;
    }
    install(host);
}

void release(const RuntimeAgentHost* host)
{
    QString error;
    if (!redirects.empty()
        && runtime_agent::PatchService::instance().unbind(redirects, bridgeOwner, error)
               != RUNTIME_AGENT_PATCH_OK) {
        host->fail(host->invocation_context, error.toUtf8().constData());
        return;
    }
    redirects.clear();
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
