// A module that puts a printf and a counter into two of the agent's functions
// in the host, through patch_bind_set, and takes them out again. Neither
// function is part of the cube's code.
//
// The targets, found by their dynamic symbols:
//   RuntimeAgent::parseUnsignedInteger(QJsonValue const&, unsigned long long&)
//     parses the module id of every snippet.run;
//   runtime_agent::ModuleRegistry::nextId() returns the id for each module
//     that is loaded;
//   RuntimeAgent::hostMonotonicTimeNs(void*) has a first instruction that is
//     one byte long, so the host refuses to write its entry while the process
//     runs. {"withRefused": true} adds it to the set, and the test checks that
//     the refusal leaves the other two targets unbound.
//
// {"action": "bind", "acceptIncomplete": bool, "withRefused": bool} binds the
// targets as one set through patch_bind_set, and {"action": "unbind"} releases
// the set through patch_unbind_set. The status answer ({"action": "status"})
// lists the targets' symbols under "targets" ("parse", "nextId", "clock"), so a
// test reads the symbols from this module and does not keep a copy of them.
//
// The answers to "status" and "trap" report, under "thread", the thread that
// ran the request. A trap binding is made on that thread, and
// enteredOnlyOnBindingThread states that only that thread calls the function.
// The report gives the executor, whether the agent's object was found, whether
// the thread is that object's thread, whether the thread blocks SIGTRAP, and
// the thread's id. The agent's object, the one that answers requests, is the
// application's direct child whose objectName is "runtimeAgent".
//
// The module also counts the calls of any function, local ones included, in
// one of two counting slots. A slot is bound by one of the three ways of
// redirecting a function:
//   {"action": "count", "slot": 0 or 1, "symbol", "object", "offset": the
//    fields that identify a function in the protocol (parseFunctionRequest,
//    elf_object.h), "acceptIncomplete": bool}
//     a jump at the function's entry, through patch_bind
//   {"action": "trap", "slot", "symbol", "object", "offset",
//    "acceptIncomplete": bool, "enteredOnlyOnBindingThread": bool,
//    "acceptIndirectJumps": bool}
//     one INT3 over its first instruction, through patch_bind_trap; the last
//     two fields set RUNTIME_AGENT_PATCH_ENTERED_ONLY_ON_BINDING_THREAD and
//     RUNTIME_AGENT_PATCH_ACCEPT_INDIRECT_JUMPS (include/agent/agent_abi.h)
//   {"action": "slot", "slot", "caller": the end of a loaded object's path,
//    "symbol": a symbol called by the object through its global offset table}
//     the calls made by that object through that slot of its table, through
//     patch_bind_slot; a binding at the slot of a test module's own call
//     reaches only that module's calls
//   {"action": "uncount", "slot": 0 or 1}
//     releases the counting slot's binding, whichever way it was made
//   {"action": "bytes", "symbol": ..., "object": ..., "offset": ..., "count": n}
//     the first n bytes at the function's entry as they are in memory, as hex,
//     so a caller can check the bytes written there by a binding, and check
//     that the function's original bytes are back after a gateway is removed
// The module declares the gui executor because the host accepts a bind only
// on the agent's thread, and its release function takes out every binding
// held by the module.
//
// The module resolves a name itself with resolveFunction
// (src/agent/elf_object.cpp, compiled in), by the same rule as the host's
// patch.check, and passes the resulting address to patch_bind or
// patch_bind_trap. The replacement is a thunk that adds one to the slot's
// count and jumps to the original. It leaves the argument registers and the
// stack as the caller set them, so it works for a function with any
// parameters.

#include "agent/address_text.h"
#include "agent/agent_abi.h"
#include "agent/elf_object.h"
#include "agent/function_json.h"
#include "agent/module_handover.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QThread>

#include <pthread.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstddef>
#include <cstdio>
#include <string>

// The counting slots. Their C linkage lets the thunks below refer to them by
// their unmangled names, and their hidden visibility lets the thunks reach them
// by a PC-relative address.
extern "C" {
__attribute__((visibility("hidden"))) std::uint64_t tracer_slot_calls[2];
__attribute__((visibility("hidden"))) RuntimeAgentPatchBinding tracer_slot_binding[2];
}

// Each thunk counts the call and jumps to the original. The host fills the
// slot's binding before it selects the replacement (patch_bind,
// include/agent/agent_abi.h), so original is already set at the first call.
asm(R"(
    .text
    .p2align 4
    .type tracer_count_slot0, @function
tracer_count_slot0:
    endbr64
    lock incq tracer_slot_calls(%rip)
    jmp *tracer_slot_binding+8(%rip)
    .size tracer_count_slot0, .-tracer_count_slot0

    .p2align 4
    .type tracer_count_slot1, @function
tracer_count_slot1:
    endbr64
    lock incq tracer_slot_calls+8(%rip)
    jmp *tracer_slot_binding+32(%rip)
    .size tracer_count_slot1, .-tracer_count_slot1
)");

extern "C" void tracer_count_slot0();
extern "C" void tracer_count_slot1();

namespace {

static_assert(sizeof(RuntimeAgentPatchBinding) == 24 && offsetof(RuntimeAgentPatchBinding, original) == 8,
              "the thunks read original at these offsets");

// The status answer reports, for each counting slot, whether it is bound, its
// target, and the way it was bound ("jump", "trap" or "slot").
struct Slot {
    bool bound = false;
    QJsonObject target;
};
Slot countSlots[2];

constexpr const char* parseSymbol = "_ZN12RuntimeAgent20parseUnsignedIntegerERK10QJsonValueRy";
constexpr const char* nextIdSymbol = "_ZN13runtime_agent14ModuleRegistry6nextIdEv";
constexpr const char* clockSymbol = "_ZN12RuntimeAgent19hostMonotonicTimeNsEPv";

// The host fills these before any replacement is selected, so each
// replacement finds its original here from its first call.
RuntimeAgentPatchBinding bound[3]{};
std::uint32_t boundCount = 0;

std::atomic<int> parseCalls{0};
std::atomic<int> nextIdCalls{0};

using Parse = bool (*)(const void* value, unsigned long long& result);
using NextId = unsigned long long (*)();
using Clock = std::uint64_t (*)(void*);

bool tracedParse(const void* value, unsigned long long& result)
{
    const bool ok = reinterpret_cast<Parse>(bound[0].original)(value, result);
    const int n = parseCalls.fetch_add(1) + 1;
    std::fprintf(stderr, "[patch tracer] parseUnsignedInteger call %d -> %s\n", n,
                 ok ? "parsed" : "refused");
    std::fflush(stderr);
    return ok;
}

unsigned long long tracedNextId()
{
    const unsigned long long id = reinterpret_cast<NextId>(bound[1].original)();
    nextIdCalls.fetch_add(1);
    std::fprintf(stderr, "[patch tracer] ModuleRegistry::nextId -> %llu\n", id);
    std::fflush(stderr);
    return id;
}

std::uint64_t tracedClock(void* context)
{
    return reinterpret_cast<Clock>(bound[2].original)(context);
}

QJsonObject counts()
{
    QJsonArray counted;
    for (int index = 0; index < 2; ++index) {
        QJsonObject slot = countSlots[index].target;
        slot.insert(QStringLiteral("calls"),
                    QString::number(__atomic_load_n(&tracer_slot_calls[index], __ATOMIC_RELAXED)));
        slot.insert(QStringLiteral("bound"), countSlots[index].bound);
        slot.insert(QStringLiteral("bindingId"), QString::number(tracer_slot_binding[index].id));
        // The binding's original and previous from the host (agent_abi.h):
        // original reaches the function without reentering the redirection,
        // and previous is the destination displaced by this binding.
        slot.insert(QStringLiteral("original"), runtime_agent::addressText(tracer_slot_binding[index].original));
        slot.insert(QStringLiteral("previous"), runtime_agent::addressText(tracer_slot_binding[index].previous));
        counted.append(slot);
    }
    return QJsonObject{{QStringLiteral("parseCalls"), parseCalls.load()},
                       {QStringLiteral("nextIdCalls"), nextIdCalls.load()},
                       {QStringLiteral("bound"), static_cast<int>(boundCount)},
                       {QStringLiteral("slots"), counted},
                       {QStringLiteral("targets"),
                        QJsonObject{{QStringLiteral("parse"), QString::fromLatin1(parseSymbol)},
                                    {QStringLiteral("nextId"), QString::fromLatin1(nextIdSymbol)},
                                    {QStringLiteral("clock"), QString::fromLatin1(clockSymbol)}}}};
}

// Reports the thread that runs this request (see "thread" above).
QJsonObject threadReport(const RuntimeAgentHost* host)
{
    QCoreApplication* application = QCoreApplication::instance();
    QObject* agent = application != nullptr
        ? application->findChild<QObject*>(QStringLiteral("runtimeAgent"), Qt::FindDirectChildrenOnly)
        : nullptr;
    sigset_t blocked;
    sigemptyset(&blocked);
    const bool read = ::pthread_sigmask(SIG_BLOCK, nullptr, &blocked) == 0;
    const char* executor = module_handover::invocationExecutor(host);
    return QJsonObject{
        {QStringLiteral("executor"), executor != nullptr ? QJsonValue(QString::fromUtf8(executor)) : QJsonValue()},
        {QStringLiteral("agentObjectFound"), agent != nullptr},
        {QStringLiteral("onTheAgentsThread"), agent != nullptr && agent->thread() == QThread::currentThread()},
        {QStringLiteral("blocksSigtrap"), read ? QJsonValue(sigismember(&blocked, SIGTRAP) == 1) : QJsonValue()},
        {QStringLiteral("threadId"), QString::number(static_cast<qint64>(::gettid()))},
    };
}

// Finds the function identified by a request's symbol, object and offset, by
// the same rule as the host's patch.check, symbol.resolve and patch.release
// (functionRequestFrom, function_json.h). An address must be a function's
// entry.
bool named(const QJsonObject& request, runtime_agent::FunctionSymbol& function, std::string& why)
{
    runtime_agent::FunctionRequest wanted;
    if (!runtime_agent::functionRequestFrom(request.value(QStringLiteral("symbol")),
                                            request.value(QStringLiteral("object")),
                                            request.value(QStringLiteral("offset")), wanted, why)) {
        return false;
    }
    return wanted.address != nullptr ? runtime_agent::functionAt(wanted.address, function, why)
                                     : runtime_agent::resolveFunction(wanted.query, function, why);
}

// Binds the thunk of the counting slot given by "slot": at the function
// identified by the request ("count" and "trap"), or in the slot of the global
// offset table identified by "caller" and "symbol" ("slot").
QJsonObject count(const RuntimeAgentHost* host, const QJsonObject& request, const QString& how)
{
    const int index = request.value(QStringLiteral("slot")).toInt(-1);
    QJsonObject result = counts();
    if (index < 0 || index > 1 || countSlots[index].bound) {
        result.insert(QStringLiteral("code"), RUNTIME_AGENT_PATCH_BIND_REFUSED);
        result.insert(QStringLiteral("error"), QStringLiteral("name a free slot, 0 or 1"));
        return result;
    }
    void* const thunks[2]{reinterpret_cast<void*>(&tracer_count_slot0),
                          reinterpret_cast<void*>(&tracer_count_slot1)};
    __atomic_store_n(&tracer_slot_calls[index], 0, __ATOMIC_RELAXED);
    std::int32_t code = RUNTIME_AGENT_PATCH_BIND_REFUSED;
    QJsonObject target{{QStringLiteral("how"), how}};
    if (how == QStringLiteral("slot")) {
        const QByteArray caller = request.value(QStringLiteral("caller")).toString().toUtf8();
        const QByteArray symbol = request.value(QStringLiteral("symbol")).toString().toUtf8();
        code = host->patch_bind_slot(host->agent_context, caller.constData(), symbol.constData(),
                                     thunks[index], &tracer_slot_binding[index]);
        target.insert(QStringLiteral("caller"), QString::fromUtf8(caller));
        target.insert(QStringLiteral("symbol"), QString::fromUtf8(symbol));
    } else {
        runtime_agent::FunctionSymbol function;
        std::string why;
        if (!named(request, function, why)) {
            result.insert(QStringLiteral("code"), RUNTIME_AGENT_PATCH_BIND_TARGET_UNPATCHABLE);
            result.insert(QStringLiteral("error"), QString::fromStdString(why));
            return result;
        }
        std::uint32_t flags = request.value(QStringLiteral("acceptIncomplete")).toBool()
            ? RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE
            : 0U;
        if (how == QStringLiteral("trap")) {
            flags |= request.value(QStringLiteral("enteredOnlyOnBindingThread")).toBool()
                ? RUNTIME_AGENT_PATCH_ENTERED_ONLY_ON_BINDING_THREAD
                : 0U;
            flags |= request.value(QStringLiteral("acceptIndirectJumps")).toBool()
                ? RUNTIME_AGENT_PATCH_ACCEPT_INDIRECT_JUMPS
                : 0U;
            code = host->patch_bind_trap(host->agent_context, const_cast<void*>(function.entry),
                                         thunks[index], flags, &tracer_slot_binding[index]);
        } else {
            code = host->patch_bind(host->agent_context, const_cast<void*>(function.entry),
                                    thunks[index], flags, &tracer_slot_binding[index]);
        }
        target.insert(QStringLiteral("symbol"), QString::fromStdString(function.name));
        target.insert(QStringLiteral("symbolTable"), QString::fromStdString(function.table));
        target.insert(QStringLiteral("offset"), runtime_agent::hexText(function.offset));
        target.insert(QStringLiteral("entry"), runtime_agent::addressText(function.entry));
    }
    countSlots[index].target = target;
    countSlots[index].bound = code == RUNTIME_AGENT_PATCH_OK;
    result = counts();
    result.insert(QStringLiteral("code"), code);
    return result;
}

void finish(const RuntimeAgentHost* host, QJsonObject result)
{
    host->complete_json(host->invocation_context,
                        QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
}

void run(const RuntimeAgentHost* host)
{
    const QJsonObject request =
        QJsonDocument::fromJson(QByteArray(host->request_json(host->invocation_context)))
            .object();
    const QString action = request.value(QStringLiteral("action")).toString();
    if (action == QStringLiteral("count")) {
        finish(host, count(host, request, QStringLiteral("jump")));
        return;
    }
    if (action == QStringLiteral("trap")) {
        QJsonObject result = count(host, request, QStringLiteral("trap"));
        result.insert(QStringLiteral("thread"), threadReport(host));
        finish(host, result);
        return;
    }
    if (action == QStringLiteral("slot")) {
        finish(host, count(host, request, QStringLiteral("slot")));
        return;
    }
    if (action == QStringLiteral("bytes")) {
        runtime_agent::FunctionSymbol function;
        std::string why;
        QJsonObject result;
        if (!named(request, function, why)) {
            result.insert(QStringLiteral("error"), QString::fromStdString(why));
        } else {
            const int count = std::clamp(request.value(QStringLiteral("count")).toInt(16), 1, 64);
            result.insert(QStringLiteral("entry"),
                          runtime_agent::addressText(function.entry));
            result.insert(QStringLiteral("offset"), runtime_agent::hexText(function.offset));
            result.insert(QStringLiteral("bytes"),
                          QString::fromLatin1(QByteArray(static_cast<const char*>(function.entry), count).toHex()));
        }
        finish(host, result);
        return;
    }
    if (action == QStringLiteral("uncount")) {
        const int index = request.value(QStringLiteral("slot")).toInt(-1);
        std::int32_t code = RUNTIME_AGENT_PATCH_UNBIND_NOT_LIVE;
        if (index >= 0 && index <= 1 && countSlots[index].bound) {
            code = host->patch_unbind(host->agent_context, tracer_slot_binding[index].id);
            countSlots[index].bound = code != RUNTIME_AGENT_PATCH_OK;
        }
        QJsonObject result = counts();
        result.insert(QStringLiteral("code"), code);
        finish(host, result);
        return;
    }
    if (action == QStringLiteral("bind")) {
        RuntimeAgentPatchRequest requests[3]{
            {host->find_symbol(host->agent_context, parseSymbol),
             reinterpret_cast<void*>(&tracedParse)},
            {host->find_symbol(host->agent_context, nextIdSymbol),
             reinterpret_cast<void*>(&tracedNextId)},
            {host->find_symbol(host->agent_context, clockSymbol),
             reinterpret_cast<void*>(&tracedClock)},
        };
        const std::uint32_t count =
            request.value(QStringLiteral("withRefused")).toBool() ? 3U : 2U;
        const std::uint32_t flags = request.value(QStringLiteral("acceptIncomplete")).toBool()
            ? RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE
            : 0U;
        std::uint32_t failed = 0;
        const std::int32_t code =
            host->patch_bind_set(host->agent_context, requests, count, flags, bound, &failed);
        QJsonObject result = counts();
        result.insert(QStringLiteral("code"), code);
        if (code == RUNTIME_AGENT_PATCH_OK) {
            boundCount = count;
            QJsonArray ids;
            for (std::uint32_t index = 0; index < count; ++index) {
                ids.append(QString::number(bound[index].id));
            }
            result.insert(QStringLiteral("bindingIds"), ids);
            result.insert(QStringLiteral("bound"), static_cast<int>(boundCount));
        } else {
            result.insert(QStringLiteral("failedIndex"), static_cast<int>(failed));
        }
        finish(host, result);
        return;
    }
    if (action == QStringLiteral("unbind")) {
        std::uint64_t ids[3]{};
        for (std::uint32_t index = 0; index < boundCount; ++index) {
            ids[index] = bound[index].id;
        }
        const std::int32_t code = boundCount == 0
            ? RUNTIME_AGENT_PATCH_UNBIND_NOT_LIVE
            : host->patch_unbind_set(host->agent_context, ids, boundCount);
        if (code == RUNTIME_AGENT_PATCH_OK) {
            boundCount = 0;
        }
        QJsonObject result = counts();
        result.insert(QStringLiteral("code"), code);
        finish(host, result);
        return;
    }
    QJsonObject status = counts();
    status.insert(QStringLiteral("thread"), threadReport(host));
    finish(host, status);
}

// Takes out every binding held by this generation: the set and both counting
// slots.
void release(const RuntimeAgentHost* host)
{
    QJsonArray refused;
    if (boundCount != 0) {
        std::uint64_t ids[3]{};
        for (std::uint32_t index = 0; index < boundCount; ++index) {
            ids[index] = bound[index].id;
        }
        const std::int32_t code = host->patch_unbind_set(host->agent_context, ids, boundCount);
        if (code == RUNTIME_AGENT_PATCH_OK) {
            boundCount = 0;
        } else {
            refused.append(QJsonObject{{QStringLiteral("what"), QStringLiteral("set")},
                                       {QStringLiteral("code"), code}});
        }
    }
    for (int index = 0; index < 2; ++index) {
        if (!countSlots[index].bound) {
            continue;
        }
        const std::int32_t code = host->patch_unbind(host->agent_context, tracer_slot_binding[index].id);
        countSlots[index].bound = code != RUNTIME_AGENT_PATCH_OK;
        if (countSlots[index].bound) {
            refused.append(QJsonObject{{QStringLiteral("what"), QStringLiteral("slot %1").arg(index)},
                                       {QStringLiteral("code"), code}});
        }
    }
    if (!refused.isEmpty()) {
        const QByteArray text = QJsonDocument(refused).toJson(QJsonDocument::Compact);
        host->fail(host->invocation_context, ("bindings kept: " + text).constData());
        return;
    }
    finish(host, counts());
}

const RuntimeAgentSnippet descriptor{
    RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), "patch tracer", &run, &release, "gui",
};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init()
{
    return &descriptor;
}
