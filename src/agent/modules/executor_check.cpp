// The executor a module declares in its descriptor (RuntimeAgentSnippet's
// executor_utf8), kept to by a host built before it read that field.
//
// Such a host runs a module wherever a request says, so a widget-building
// module run under render corrupts its heap. This module binds replacements of
// the host's snippet.run and snippet.release handlers through patch_bind (in a
// host whose patch_bind reaches only one function, the patch_bind bridge
// supplies it): a module whose descriptor declares an executor is run and
// released there when the request names none, and a request naming another is
// refused with wrong_executor, as a host that reads the field does itself. It
// finds a module's descriptor from the host's own module record
// (ModuleRegistry::describe gives its handle), so it reads no host type's
// layout. A host that reports declaredExecutor in module.list keeps to it
// itself, and there this module installs nothing.
//
// Requests: {} installs, {"action": "status"} reports; release takes the
// replacements out again. The handlers run on the GUI thread only, where the
// install runs too, so no call reaches a replacement before its original is
// stored.

#include "agent/agent_abi.h"
#include "agent/module_handover.h"

#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <dlfcn.h>

class QLocalSocket;

namespace {

constexpr const char* descriptorName = "declared executor check";
// Defined below; run answers describe from it.
extern const RuntimeAgentSnippet descriptor;

constexpr const char* runSymbol =
    "_ZN12RuntimeAgent16handleSnippetRunEP12QLocalSocketRK10QJsonValueRK11QJsonObject";
constexpr const char* releaseSymbol =
    "_ZN12RuntimeAgent20handleSnippetReleaseEP12QLocalSocketRK10QJsonValueRK11QJsonObject";
constexpr const char* sendErrorSymbol =
    "_ZN12RuntimeAgent9sendErrorEP12QLocalSocketRK10QJsonValueRK7QStringS7_";
constexpr const char* registrySymbol = "_ZN13runtime_agent14ModuleRegistry8instanceEv";
constexpr const char* moduleSymbol = "_ZNK13runtime_agent14ModuleRegistry6moduleEy";
constexpr const char* describeSymbol =
    "_ZN13runtime_agent14ModuleRegistry8describeERKNS0_12LoadedModuleE";

using Handler = void (*)(void* self, QLocalSocket* socket, const QJsonValue& requestId,
                         const QJsonObject& parameters);
using SendError = void (*)(void* self, QLocalSocket* socket, const QJsonValue& requestId,
                           const QString& code, const QString& message);
using Registry = void* (*)();
using ModuleOf = void* (*)(const void* registry, unsigned long long id);
using Describe = QJsonObject (*)(const void* module);
using SnippetInit = const RuntimeAgentSnippet* (*)();

std::atomic<Handler> originalRun{nullptr};
std::atomic<Handler> originalRelease{nullptr};
std::uint64_t runBinding = 0;
std::uint64_t releaseBinding = 0;
int completed = 0;
int refused = 0;

template <typename T>
T symbol(const char* name)
{
    return reinterpret_cast<T>(::dlsym(RTLD_DEFAULT, name));
}

// The host's record of a module, as module.list shows it, or {}.
QJsonObject hostRecordOf(const QJsonValue& id)
{
    // Module ids arrive as decimal strings, or as numbers from older clients.
    bool ok = id.isDouble() && id.toDouble() >= 1;
    const unsigned long long number = id.isString()
        ? id.toString().toULongLong(&ok)
        : static_cast<unsigned long long>(id.toDouble());
    auto registry = symbol<Registry>(registrySymbol);
    auto moduleOf = symbol<ModuleOf>(moduleSymbol);
    auto describe = symbol<Describe>(describeSymbol);
    if (!ok || registry == nullptr || moduleOf == nullptr || describe == nullptr) {
        return {};
    }
    const void* module = moduleOf(registry(), number);
    return module != nullptr ? describe(module) : QJsonObject{};
}

// The executor a module's descriptor declares, or an empty string.
QString declaredOf(const QJsonObject& record)
{
    if (record.value(QStringLiteral("kind")).toString() != QStringLiteral("snippet")) {
        return {};
    }
    bool ok = false;
    const QString text = record.value(QStringLiteral("handle")).toString();
    void* handle = reinterpret_cast<void*>(text.mid(2).toULongLong(&ok, 16));
    if (!ok || handle == nullptr) {
        return {};
    }
    auto init = reinterpret_cast<SnippetInit>(::dlsym(handle, "runtime_agent_snippet_init"));
    const RuntimeAgentSnippet* snippet = init != nullptr ? init() : nullptr;
    if (snippet == nullptr
        || snippet->struct_size < offsetof(RuntimeAgentSnippet, executor_utf8) + sizeof(const char*)
        || snippet->executor_utf8 == nullptr) {
        return {};
    }
    return QString::fromUtf8(snippet->executor_utf8);
}

// Runs the host's handler with the declared executor, or refuses a request
// naming another.
void kept(Handler original, const char* verb, void* self, QLocalSocket* socket,
          const QJsonValue& requestId, const QJsonObject& parameters)
{
    const QString declared = declaredOf(hostRecordOf(parameters.value(QStringLiteral("moduleId"))));
    if (declared.isEmpty()) {
        original(self, socket, requestId, parameters);
        return;
    }
    const QString asked = parameters.value(QStringLiteral("executor")).toString();
    if (!asked.isEmpty() && asked != declared) {
        ++refused;
        if (auto sendError = symbol<SendError>(sendErrorSymbol); sendError != nullptr) {
            sendError(self, socket, requestId, QStringLiteral("wrong_executor"),
                      QStringLiteral("this module declares the %1 executor in its descriptor, so it "
                                     "%2 only there; run it with executor %1, or leave the executor out")
                          .arg(declared, QString::fromLatin1(verb)));
        }
        return;
    }
    ++completed;
    QJsonObject withExecutor = parameters;
    withExecutor.insert(QStringLiteral("executor"), declared);
    original(self, socket, requestId, withExecutor);
}

void checkedRun(void* self, QLocalSocket* socket, const QJsonValue& requestId,
                const QJsonObject& parameters)
{
    kept(originalRun.load(), "runs", self, socket, requestId, parameters);
}

void checkedRelease(void* self, QLocalSocket* socket, const QJsonValue& requestId,
                    const QJsonObject& parameters)
{
    kept(originalRelease.load(), "releases", self, socket, requestId, parameters);
}

// Whether the host keeps to declared executors itself: it then reports
// declaredExecutor for every module, and module 1 exists once any has loaded.
bool hostKeepsItself()
{
    return hostRecordOf(QJsonValue(QStringLiteral("1"))).contains(QStringLiteral("declaredExecutor"));
}

QJsonObject status()
{
    return {{QStringLiteral("installed"), runBinding != 0 && releaseBinding != 0},
            {QStringLiteral("hostKeepsItself"), hostKeepsItself()},
            {QStringLiteral("runBinding"), QString::number(runBinding)},
            {QStringLiteral("releaseBinding"), QString::number(releaseBinding)},
            {QStringLiteral("keptToDeclared"), completed},
            {QStringLiteral("refused"), refused}};
}

bool bind(const RuntimeAgentHost* host, const char* name, void* replacement,
          std::atomic<Handler>& original, std::uint64_t& binding, QString& error)
{
    void* target = ::dlsym(RTLD_DEFAULT, name);
    if (target == nullptr) {
        error = QStringLiteral("this host has no %1").arg(QString::fromLatin1(name));
        return false;
    }
    RuntimeAgentPatchBinding out{};
    const std::int32_t code = host->patch_bind(host->agent_context, target, replacement,
                                               RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE, &out);
    if (code != RUNTIME_AGENT_PATCH_OK) {
        error = QStringLiteral("patch_bind refused %1 with code %2; the host's patch_bind reaches "
                               "only the function it was written for unless the patch_bind bridge "
                               "is installed")
                    .arg(QString::fromLatin1(name))
                    .arg(code);
        return false;
    }
    original.store(reinterpret_cast<Handler>(out.original));
    binding = out.id;
    return true;
}

void run(const RuntimeAgentHost* host)
{
    const QJsonObject request = module_handover::request(host);
    if (module_handover::answerDescribe(host, request, descriptor, runBinding != 0)) {
        return;
    }
    if (request.value(QStringLiteral("action")).toString() == QStringLiteral("status")) {
        module_handover::complete(host, status());
        return;
    }
    if (runBinding != 0) {
        module_handover::complete(host, status());
        return;
    }
    if (hostKeepsItself()) {
        QJsonObject result = status();
        result.insert(QStringLiteral("note"), QStringLiteral("this host keeps to declared executors "
                                                              "itself, so nothing was installed"));
        module_handover::complete(host, result);
        return;
    }
    QString error;
    if (!bind(host, releaseSymbol, reinterpret_cast<void*>(&checkedRelease), originalRelease,
              releaseBinding, error)) {
        host->fail(host->invocation_context, error.toUtf8().constData());
        return;
    }
    if (!bind(host, runSymbol, reinterpret_cast<void*>(&checkedRun), originalRun, runBinding, error)) {
        (void)host->patch_unbind(host->agent_context, releaseBinding);
        releaseBinding = 0;
        host->fail(host->invocation_context, error.toUtf8().constData());
        return;
    }
    module_handover::complete(host, status());
}

void release(const RuntimeAgentHost* host)
{
    for (std::uint64_t* binding : {&runBinding, &releaseBinding}) {
        if (*binding != 0) {
            const std::int32_t code = host->patch_unbind(host->agent_context, *binding);
            if (code != RUNTIME_AGENT_PATCH_OK) {
                host->fail(host->invocation_context,
                           QStringLiteral("patch_unbind refused binding %1 with code %2")
                               .arg(*binding)
                               .arg(code)
                               .toUtf8()
                               .constData());
                return;
            }
            *binding = 0;
        }
    }
    module_handover::complete(host, status());
}

const RuntimeAgentSnippet descriptor{RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), descriptorName,
                                     &run, &release, "gui"};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init()
{
    return &descriptor;
}
