// The executor a module declares in its descriptor (RuntimeAgentSnippet's
// executor_utf8), kept to by a host built before it read that field.
//
// Such a host runs a module wherever a request says, so a widget-building
// module run under render corrupts its heap. This module wraps the host's
// handlers of the snippet.run and snippet.release commands: a module whose
// descriptor declares an executor is run and released there when the request
// names none, and a request naming another is refused with wrong_executor, in
// the words a host that reads the field uses (agent/declared_executor.h, the
// one definition of the rule and the refusal). A host that reports
// declaredExecutor in module.list keeps to it itself, and there this module
// installs nothing.
//
// Requests: {} installs, {"action": "status"} reports, {"describe": true}
// answers from the descriptor; release puts the host's handlers back. The
// module keeps every refusal it made (module, verb, executor asked for, the
// declared one, when). Status answers a page of them, the newest
// defaultRefusalPage unless the request names "from" (the index of the first)
// and "count", with refusedTotal, how many requests were kept to a
// declaration, and the host's dispatch depth (see below). The count and the
// refusals are handed to the next generation.
//
// How it works. The host answers protocol commands from a table,
// RuntimeAgent::m_commands: a std::vector of CommandEntry, each a command name,
// the parameters it reads and its handler, a CommandHandler (std::function).
// dispatchRequest finds the request's command there by name and calls the
// entry's handler. This module moves the handler of the "snippet.run" and of
// the "snippet.release" entry into a static of its own (previousRun,
// previousRelease) and puts a wrapper in its place, which keeps to the
// declaration and then calls the moved handler. Release moves the handlers
// back. Nothing is patched and no code is written.
//
// Why replacing a handler of a running host is safe:
//   - Every handler runs on the agent's thread, the thread dispatchRequest
//     runs on, and so do this module's run and release (it declares gui, which
//     is the root object's thread, the agent's). So no call into a handler is in
//     progress on another thread while this module replaces it.
//   - This module's run and release are not called from inside the handler
//     that asked for them. handleSnippetRun and handleSnippetRelease answer the
//     request and schedule the module's entry point (runSnippet: for gui,
//     QMetaObject::invokeMethod on the root object with Qt::QueuedConnection;
//     src/agent/runtime_agent.cpp at 7141818), and return without running an
//     event loop, so neither is on the stack when the module runs. Another
//     handler can run a nested event loop (widget.click on a button that opens
//     a modal dialog; readClient's comment says so), and queued calls, this
//     module's run among them, then run inside it. The install and the
//     release read the host's dispatch depth (m_dispatchDepth, the number of
//     requests being handled, counting ones nested inside another's event
//     loop) at the moment they are about to exchange the handlers, and refuse
//     when it is not 0: a run that comes from the event loop sees 0, and
//     anything else means a handler of another request is on the stack around
//     it. Status reports the depth too.
//   - Even so, a handler that may be executing is only ever moved: never
//     destroyed, and never left empty at a moment a call could arrive. The
//     entry's handler is exchanged with a std::function holding the wrapper
//     (std::swap, on this thread), and the moved handler lives on in this
//     module's static. Moving it does not disturb a call in progress:
//     libstdc++'s std::function::operator() (bits/std_function.h:587-591 in
//     GCC 13) passes _M_functor by reference to _M_invoker, and the invoker
//     (_M_invoke, :288-292) takes the target's address through _M_get_pointer
//     before the call into the target begins. The host's core commands keep
//     their closure ({this, the handler's member pointer}, 24 bytes) on the
//     heap; their invoker (0x70ce0 in build 1b010c0c) loads the closure pointer
//     and from it the handler's address and the object before `call *%rax`,
//     and after the call touches only its own stack. The closure itself moves
//     with the std::function, so it stays alive in its new owner.
//   - The wrapper is a plain function. A std::function stores a function
//     pointer in its own buffer (it fits _Any_data, :117-127), so the wrapper
//     has no closure to destroy and reads nothing of itself; what it needs is
//     in this module's statics, and modules are never unloaded.
//   - Entries are found by name each time. registerCommand can reallocate the
//     vector, so no pointer or reference into it is kept across calls.
//   - At release, each entry's handler must still be this generation's
//     wrapper (its target is compared), or a handler of the host's own kind,
//     which the restoring module (command_restore.cpp) puts back without this
//     module; such an entry is left as it is. When another module has wrapped
//     the entry since, the release refuses and says that the later wrapper goes
//     first, since moving this module's handler back would drop that one.
//     Status reports what each entry holds, read from the table.
//
// What it depends on in the host, all from src/agent/runtime_agent.h and
// src/agent/module_registry.h:
//   RuntimeAgent: a QObject child of the application object, found with
//     qobject_cast (its staticMetaObject); its members m_commands, m_modules
//     and m_dispatchDepth; RuntimeAgent::CommandEntry (name, handler);
//     RuntimeAgent::CommandHandler; RuntimeAgent::Client; sendError(Client,
//     requestId, code, message) and parseUnsignedInteger.
//   runtime_agent::ModuleRegistry: module(id), moduleForHandle(handle), list()
//     and describe(module); LoadedModule's kind and snippet.
// The module is compiled with access control off for the private ones. It
// reads those types' layouts, so it must be compiled against the host's own
// copies of those headers: `agentctl compile src/agent/modules/executor_check.cpp
// --host <pid>`. The module check admits it only when its record of the
// headers agrees with the host's. A load that accepted a difference in a
// header by hand (admittedBy "accepted") gives no such guarantee for that
// header, so the module reads its own admission at install, from its
// module.list entry or else from the patch-service module's stash entry
// (agent/module_admission.h), and refuses to install when any header was
// accepted.

#include "agent/agent_abi.h"
#include "agent/declared_executor.h"
#include "agent/module_admission.h"
#include "agent/module_handover.h"
#include "agent/module_registry.h"
#include "agent/runtime_agent.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <tuple>
#include <utility>

#include <dlfcn.h>

namespace {

namespace declared = runtime_agent::declared_executor;
namespace admission = runtime_agent::module_admission;

constexpr const char* descriptorName = "declared executor check";
// Defined below; run answers describe from it.
extern const RuntimeAgentSnippet descriptor;

constexpr const char* runCommand = "snippet.run";
constexpr const char* releaseCommand = "snippet.release";
// How many refusals one status answer holds when the request names no count.
constexpr qsizetype defaultRefusalPage = 32;

using Handler = RuntimeAgent::CommandHandler;
using Wrapper = void (*)(RuntimeAgent::Client, const QJsonValue&, const QJsonObject&);

RuntimeAgent* agent = nullptr;
Handler previousRun;
Handler previousRelease;
bool installed = false;
long long keptToDeclared = 0;
// Every refusal, oldest first.
QJsonArray refusals;
module_handover::Keeper keeper;

// The agent of this process: the one RuntimeAgent among the application
// object's children, or null with the reason.
RuntimeAgent* findAgent(QString& error)
{
    QCoreApplication* application = QCoreApplication::instance();
    const QList<RuntimeAgent*> found = application != nullptr
        ? application->findChildren<RuntimeAgent*>(Qt::FindDirectChildrenOnly)
        : QList<RuntimeAgent*>{};
    if (found.size() != 1) {
        error = QStringLiteral("the application object has %1 RuntimeAgent children, and this module "
                               "wraps the command table of exactly one")
                    .arg(found.size());
        return nullptr;
    }
    return found.front();
}

// The command table's entry for `name`, or null.
RuntimeAgent::CommandEntry* entryOf(const char* name)
{
    for (RuntimeAgent::CommandEntry& entry : agent->m_commands) {
        if (entry.name == QLatin1String(name)) {
            return &entry;
        }
    }
    return nullptr;
}

bool holds(const Handler& handler, const Wrapper wrapper)
{
    const Wrapper* target = handler.target<Wrapper>();
    return target != nullptr && *target == wrapper;
}

// What a command entry holds, for this generation: its wrapper; a handler of
// the host's own kind, the type of the one this module moved out, which a
// restore (command_restore.cpp) put back; or anything else, which a module
// that wrapped the entry later put there.
enum class Holds { Wrapper, HostsOwn, Other };

Holds holding(const RuntimeAgent::CommandEntry* entry, const Wrapper wrapper, const Handler& previous)
{
    if (entry == nullptr) {
        return Holds::Other;
    }
    if (holds(entry->handler, wrapper)) {
        return Holds::Wrapper;
    }
    if (previous && entry->handler && entry->handler.target_type() == previous.target_type()) {
        return Holds::HostsOwn;
    }
    return Holds::Other;
}

const char* nameOf(const Holds held)
{
    return held == Holds::Wrapper ? "this module's wrapper" : held == Holds::HostsOwn ? "the host's own handler"
                                                                                      : "another handler";
}

QJsonObject handover()
{
    return {{QStringLiteral("keptToDeclared"), keptToDeclared}, {QStringLiteral("refusals"), refusals}};
}

// The executor the module a request names declares, or an empty string.
QString declaredFor(const QJsonObject& parameters)
{
    quint64 id = 0;
    if (!RuntimeAgent::parseUnsignedInteger(parameters.value(QStringLiteral("moduleId")), id)) {
        return {};
    }
    const runtime_agent::ModuleRegistry::LoadedModule* module = agent->m_modules.module(id);
    if (module == nullptr || module->kind != QLatin1String("snippet") || module->snippet == nullptr) {
        return {};
    }
    const RuntimeAgentSnippet* snippet = module->snippet;
    if (snippet->struct_size < offsetof(RuntimeAgentSnippet, executor_utf8) + sizeof(const char*)
        || snippet->executor_utf8 == nullptr) {
        return {};
    }
    return QString::fromUtf8(snippet->executor_utf8);
}

// Calls the host's handler with the declared executor, or refuses a request
// naming another.
void kept(const declared::Verb verb, const Handler& previous, RuntimeAgent::Client client,
          const QJsonValue& requestId, const QJsonObject& parameters)
{
    const QString executor = declaredFor(parameters);
    if (executor.isEmpty()) {
        previous(std::move(client), requestId, parameters);
        return;
    }
    if (declared::namesAnother(parameters, executor, verb)) {
        refusals.append(QJsonObject{
            {QStringLiteral("moduleId"), parameters.value(QStringLiteral("moduleId"))},
            {QStringLiteral("verb"), QString::fromLatin1(declared::verbName(verb))},
            {QStringLiteral("asked"), parameters.value(QStringLiteral("executor"))},
            {QStringLiteral("declared"), executor},
            {QStringLiteral("at"), QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs)},
        });
        keeper.write(handover());
        agent->sendError(std::move(client), requestId, QString::fromLatin1(declared::refusalCode),
                         declared::refusal(executor, verb));
        return;
    }
    ++keptToDeclared;
    QJsonObject withExecutor = parameters;
    withExecutor.insert(QStringLiteral("executor"), executor);
    previous(std::move(client), requestId, withExecutor);
}

void wrappedRun(RuntimeAgent::Client client, const QJsonValue& requestId, const QJsonObject& parameters)
{
    kept(declared::Verb::Run, previousRun, std::move(client), requestId, parameters);
}

void wrappedRelease(RuntimeAgent::Client client, const QJsonValue& requestId,
                    const QJsonObject& parameters)
{
    kept(declared::Verb::Release, previousRelease, std::move(client), requestId, parameters);
}

// Whether the host keeps to declared executors itself: it then reports
// declaredExecutor for every module, this one included.
bool hostKeepsItself(const RuntimeAgent* found)
{
    const QJsonArray modules = found->m_modules.list();
    return !modules.isEmpty() && modules.first().toObject().contains(QStringLiteral("declaredExecutor"));
}

// How this module was let in, from its module.list entry when that reports it,
// else from the stash entry the patch-service module's check wrote for its
// handle; false when neither says.
bool ownAdmission(const RuntimeAgentHost* host, const RuntimeAgent* found,
                  runtime_agent::ModuleAdmission& own)
{
    Dl_info info{};
    void* handle = ::dladdr(reinterpret_cast<const void*>(&descriptor), &info) != 0
        ? ::dlopen(info.dli_fname, RTLD_NOW | RTLD_NOLOAD)
        : nullptr;
    if (handle == nullptr) {
        return false;
    }
    const runtime_agent::ModuleRegistry::LoadedModule* module = found->m_modules.moduleForHandle(handle);
    ::dlclose(handle);
    if (module == nullptr) {
        return false;
    }
    const QJsonObject entry = runtime_agent::ModuleRegistry::describe(*module);
    if (admission::reported(entry)) {
        own.by = entry.value(admission::admittedBy).toString();
        own.accepted.clear();
        for (const QJsonValue& header : entry.value(admission::acceptedHeaders).toArray()) {
            own.accepted.append(header.toString());
        }
        return true;
    }
    const QByteArray key = admission::stashKey(QString::fromLatin1(admission::checkModuleName),
                                               entry.value(QStringLiteral("handle")).toString())
                               .toUtf8();
    const std::int64_t size = host->stash_get(host->agent_context, key.constData(), nullptr, 0);
    if (size <= 0) {
        return false;
    }
    QByteArray bytes(static_cast<qsizetype>(size), Qt::Uninitialized);
    host->stash_get(host->agent_context, key.constData(), bytes.data(), size);
    return admission::fromEntry(bytes, own);
}

// Status, with the page of refusals `request` asks for: "count" of them from
// index "from", the newest defaultRefusalPage by default.
QJsonObject status(const RuntimeAgent* found, const QJsonObject& request = {})
{
    const qsizetype total = refusals.size();
    const qsizetype count = std::max<qsizetype>(1, request.value(QStringLiteral("count")).toInteger(defaultRefusalPage));
    const qsizetype from = std::clamp<qsizetype>(
        request.value(QStringLiteral("from")).toInteger(std::max<qsizetype>(0, total - count)), 0, total);
    QJsonArray page;
    for (qsizetype index = from; index < std::min(total, from + count); ++index) {
        page.append(refusals.at(index));
    }
    QJsonObject result{{QStringLiteral("installed"), installed},
                       {QStringLiteral("keptToDeclared"), keptToDeclared},
                       {QStringLiteral("refusedTotal"), static_cast<qint64>(total)},
                       {QStringLiteral("refusalsFrom"), static_cast<qint64>(from)},
                       {QStringLiteral("refusals"), page}};
    result.insert(QStringLiteral("hostKeepsItself"), found != nullptr && hostKeepsItself(found));
    if (found != nullptr) {
        result.insert(QStringLiteral("dispatchDepth"), found->m_dispatchDepth);
    }
    // What the two entries hold now, read from the table itself.
    if (installed && agent != nullptr) {
        result.insert(QStringLiteral("entries"),
                      QJsonObject{{QString::fromLatin1(runCommand),
                                   QString::fromLatin1(nameOf(holding(entryOf(runCommand), &wrappedRun, previousRun)))},
                                  {QString::fromLatin1(releaseCommand),
                                   QString::fromLatin1(nameOf(holding(entryOf(releaseCommand), &wrappedRelease,
                                                                      previousRelease)))}});
    }
    return result;
}

// Whether no request's handler is on the stack around this run, which comes
// from the event loop when none is; fails the run, naming the depth, when one
// is.
bool noHandlerOnTheStack(const RuntimeAgentHost* host, const char* step)
{
    if (agent->m_dispatchDepth == 0) {
        return true;
    }
    host->fail(host->invocation_context,
               QStringLiteral("the host is handling %1 request(s) around this run (dispatch depth %1): a "
                              "handler is waiting in a nested event loop, such as a modal dialog. Nothing "
                              "was changed; run the %2 again when that handler has returned")
                   .arg(agent->m_dispatchDepth)
                   .arg(QString::fromLatin1(step))
                   .toUtf8()
                   .constData());
    return false;
}

void install(const RuntimeAgentHost* host, RuntimeAgent* found, const QJsonObject& handed)
{
    runtime_agent::ModuleAdmission own;
    if (ownAdmission(host, found, own) && !own.accepted.isEmpty()) {
        host->fail(host->invocation_context,
                   QStringLiteral("this module was loaded with accepted differences in %1, so its copy "
                                  "of the host's headers may not describe the command table it would "
                                  "change; build it against the host's interface (agentctl compile "
                                  "src/agent/modules/executor_check.cpp --host <pid>) and load it "
                                  "without accepted headers")
                       .arg(own.accepted.join(QStringLiteral(", ")))
                       .toUtf8()
                       .constData());
        return;
    }
    agent = found;
    RuntimeAgent::CommandEntry* runEntry = entryOf(runCommand);
    RuntimeAgent::CommandEntry* releaseEntry = entryOf(releaseCommand);
    if (runEntry == nullptr || releaseEntry == nullptr || !runEntry->handler || !releaseEntry->handler) {
        host->fail(host->invocation_context,
                   QStringLiteral("the host's command table has no handler for %1, so nothing was wrapped")
                       .arg(QString::fromLatin1(runEntry == nullptr || !runEntry->handler ? runCommand
                                                                                        : releaseCommand))
                       .toUtf8()
                       .constData());
        return;
    }
    if (!noHandlerOnTheStack(host, "install")) {
        return;
    }
    keptToDeclared = handed.value(QStringLiteral("keptToDeclared")).toInteger();
    refusals = handed.value(QStringLiteral("refusals")).toArray();
    // Each exchange leaves the entry holding a handler at every moment: the
    // swap puts the wrapper in and takes the host's handler out in one step on
    // this thread, and the host's handler is then moved into the static.
    Handler releaseWrapper(static_cast<Wrapper>(&wrappedRelease));
    std::swap(releaseEntry->handler, releaseWrapper);
    previousRelease = std::move(releaseWrapper);
    Handler runWrapper(static_cast<Wrapper>(&wrappedRun));
    std::swap(runEntry->handler, runWrapper);
    previousRun = std::move(runWrapper);
    installed = true;
    keeper.write(handover());
    module_handover::markInstalled(host, descriptorName);
}

void run(const RuntimeAgentHost* host)
{
    QJsonObject request = module_handover::request(host);
    if (module_handover::answerDescribe(host, request, descriptor, installed)) {
        return;
    }
    keeper.attach(host, descriptorName);
    QString error;
    RuntimeAgent* found = agent != nullptr ? agent : findAgent(error);
    if (request.value(QStringLiteral("action")).toString() == QStringLiteral("status") || installed) {
        module_handover::complete(host, status(found, request));
        return;
    }
    if (found == nullptr) {
        host->fail(host->invocation_context, error.toUtf8().constData());
        return;
    }
    if (hostKeepsItself(found)) {
        QJsonObject result = status(found);
        result.insert(QStringLiteral("note"), QStringLiteral("this host keeps to declared executors "
                                                              "itself, so nothing was installed"));
        module_handover::complete(host, result);
        return;
    }
    install(host, found, module_handover::withHandover(module_handover::handed(host, descriptorName), request));
    if (installed) {
        module_handover::complete(host, status(found));
    }
}

void release(const RuntimeAgentHost* host)
{
    if (!installed) {
        module_handover::complete(host, status(agent));
        return;
    }
    RuntimeAgent::CommandEntry* runEntry = entryOf(runCommand);
    RuntimeAgent::CommandEntry* releaseEntry = entryOf(releaseCommand);
    const Holds runHeld = holding(runEntry, &wrappedRun, previousRun);
    const Holds releaseHeld = holding(releaseEntry, &wrappedRelease, previousRelease);
    for (const auto& [held, name] : {std::pair{runHeld, runCommand}, std::pair{releaseHeld, releaseCommand}}) {
        if (held == Holds::Other) {
            host->fail(host->invocation_context,
                       QStringLiteral("the %1 entry holds neither this module's wrapper nor the host's own "
                                      "handler: a module loaded later has wrapped it, so that module is "
                                      "released first, and then this one")
                           .arg(QString::fromLatin1(name))
                           .toUtf8()
                           .constData());
            return;
        }
    }
    if (!noHandlerOnTheStack(host, "release")) {
        return;
    }
    // An entry that holds the wrapper gets the host's handler back, and the
    // wrapper that comes out is a plain function pointer that owns nothing.
    // An entry that already holds a handler of the host's own kind was put back
    // by another module (command_restore.cpp); the handler this module moved
    // out stays in its static, unused.
    if (releaseHeld == Holds::Wrapper) {
        std::swap(releaseEntry->handler, previousRelease);
        previousRelease = Handler();
    }
    if (runHeld == Holds::Wrapper) {
        std::swap(runEntry->handler, previousRun);
        previousRun = Handler();
    }
    installed = false;
    keeper.writeLast(handover());
    module_handover::markReleased(host, descriptorName);
    module_handover::complete(host, status(agent));
}

const RuntimeAgentSnippet descriptor{RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), descriptorName,
                                     &run, &release, "gui"};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init()
{
    return &descriptor;
}
