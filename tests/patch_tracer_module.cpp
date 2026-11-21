// A module that puts a printf and a counter into host functions the cube does
// not own, through patch_bind_set, and takes them out again.
//
// Targets, by dynamic symbol:
//   RuntimeAgent::parseUnsignedInteger(QJsonValue const&, unsigned long long&),
//     which parses the module id of every snippet.run;
//   runtime_agent::ModuleRegistry::nextId(), which numbers every module loaded;
//   RuntimeAgent::hostMonotonicTimeNs(void*), whose first instruction is one
//     byte long, so the host refuses to write its entry while the process runs
//     ({"withRefused": true} adds it, to show a refused member binds nothing).
//
// Requests: {"action": "bind" | "unbind" | "status", "acceptIncomplete": bool,
// "withRefused": bool, "oneByOne": bool}. oneByOne binds and releases through
// patch_bind and patch_unbind, one target at a time, which is what a host
// built before patch_bind_set offers. The status answer names the targets'
// symbols under "targets" ("parse", "nextId", "clock", and "log" for bindLog),
// so a test reads them from this module instead of writing them again.
//
// Counting any function, local ones included:
//   {"action": "count", "slot": 0 or 1, "symbol", "object", "offset": how
//    the protocol names a function (parseFunctionRequest, elf_object.h),
//    "acceptIncomplete": bool}
//   {"action": "uncount", "slot": 0 or 1}
//   {"action": "bytes", "symbol": ..., "object": ..., "offset": ..., "count": n}
//     the first n bytes at the function's entry as they are in memory, as hex,
//     so a caller can compare them with the file's after a gateway is removed
//   {"action": "stashPut", "key": ..., "base64": ...} writes the bytes under
//     the key in the host's stash, answering stash_put's result as "code"
// The name is resolved by resolveFunction (src/agent/elf_object.cpp, compiled
// into this module), so a host built before PatchService read the .symtab is
// asked only for patch_bind of an address. The replacement is a thunk that
// adds one to the slot's count and jumps to the original, leaving every
// register the caller set, so it fits a function of any parameters.

#include "agent/agent_abi.h"
#include "agent/elf_object.h"
#include "agent/function_json.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdio>

// The counting slots, named for the thunks below. Hidden, so the thunks reach
// them by a PC-relative address.
extern "C" {
__attribute__((visibility("hidden"))) std::uint64_t tracer_slot_calls[2];
__attribute__((visibility("hidden"))) RuntimeAgentPatchBinding tracer_slot_binding[2];
}

// Each thunk counts the call and jumps to the original. It waits out one
// window. A host built before the general patch_bind (build 1b010c0c, whose
// patch_bind the patch_bind bridge answers) copies the binding into this
// module's struct only after the bridge has selected the replacement: its
// hostPatchBind copies it once the patch provider returns, and the provider
// (ModuleManager::bindReplacement, which the bridge redirects) never receives
// the module's struct. A call from another thread between the selection and
// that copy finds original still zero, so the thunk waits for it in r11, which
// no call passes an argument in. A host built from master fills the binding
// before it selects the replacement.
asm(R"(
    .text
    .p2align 4
    .type tracer_count_slot0, @function
tracer_count_slot0:
    endbr64
    lock incq tracer_slot_calls(%rip)
1:  movq tracer_slot_binding+8(%rip), %r11
    testq %r11, %r11
    jnz 2f
    pause
    jmp 1b
2:  jmp *%r11
    .size tracer_count_slot0, .-tracer_count_slot0

    .p2align 4
    .type tracer_count_slot1, @function
tracer_count_slot1:
    endbr64
    lock incq tracer_slot_calls+8(%rip)
1:  movq tracer_slot_binding+32(%rip), %r11
    testq %r11, %r11
    jnz 2f
    pause
    jmp 1b
2:  jmp *%r11
    .size tracer_count_slot1, .-tracer_count_slot1
)");

extern "C" void tracer_count_slot0();
extern "C" void tracer_count_slot1();

namespace {

static_assert(sizeof(RuntimeAgentPatchBinding) == 24 && offsetof(RuntimeAgentPatchBinding, original) == 8,
              "the thunks read original at these offsets");

// What each slot was bound to, for status.
struct Slot {
    bool bound = false;
    QJsonObject target;
};
Slot countSlots[2];

constexpr const char* parseSymbol = "_ZN12RuntimeAgent20parseUnsignedIntegerERK10QJsonValueRy";
constexpr const char* nextIdSymbol = "_ZN13runtime_agent14ModuleRegistry6nextIdEv";
constexpr const char* clockSymbol = "_ZN12RuntimeAgent19hostMonotonicTimeNsEPv";
constexpr const char* logSymbol = "_ZN12RuntimeAgent7hostLogEPviPKc";

// The host fills these before any replacement is selected, so each
// replacement finds its original here from its first call.
RuntimeAgentPatchBinding bound[3]{};
std::uint32_t boundCount = 0;

std::atomic<int> parseCalls{0};
std::atomic<int> logCalls{0};
RuntimeAgentPatchBinding logBound{};

using Log = void (*)(void*, std::int32_t, const char*);

void tracedLog(void* context, const std::int32_t level, const char* message)
{
    logCalls.fetch_add(1);
    reinterpret_cast<Log>(logBound.original)(context, level, message);
}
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
        counted.append(slot);
    }
    return QJsonObject{{QStringLiteral("parseCalls"), parseCalls.load()},
                       {QStringLiteral("nextIdCalls"), nextIdCalls.load()},
                       {QStringLiteral("bound"), static_cast<int>(boundCount)},
                       {QStringLiteral("logCalls"), logCalls.load()},
                       {QStringLiteral("logBinding"), QString::number(logBound.id)},
                       {QStringLiteral("slots"), counted},
                       {QStringLiteral("targets"),
                        QJsonObject{{QStringLiteral("parse"), QString::fromLatin1(parseSymbol)},
                                    {QStringLiteral("nextId"), QString::fromLatin1(nextIdSymbol)},
                                    {QStringLiteral("clock"), QString::fromLatin1(clockSymbol)},
                                    {QStringLiteral("log"), QString::fromLatin1(logSymbol)}}}};
}

// The function a request's symbol, object and offset name, by the one rule
// (functionRequestFrom, function_json.h); an address must be a function's entry.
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

// Binds slot's thunk at the function the request names.
QJsonObject count(const RuntimeAgentHost* host, const QJsonObject& request)
{
    const int index = request.value(QStringLiteral("slot")).toInt(-1);
    QJsonObject result = counts();
    if (index < 0 || index > 1 || countSlots[index].bound) {
        result.insert(QStringLiteral("code"), RUNTIME_AGENT_PATCH_BIND_REFUSED);
        result.insert(QStringLiteral("error"), QStringLiteral("name a free slot, 0 or 1"));
        return result;
    }
    runtime_agent::FunctionSymbol function;
    std::string why;
    if (!named(request, function, why)) {
        result.insert(QStringLiteral("code"), RUNTIME_AGENT_PATCH_BIND_TARGET_UNPATCHABLE);
        result.insert(QStringLiteral("error"), QString::fromStdString(why));
        return result;
    }
    void* const thunks[2]{reinterpret_cast<void*>(&tracer_count_slot0),
                          reinterpret_cast<void*>(&tracer_count_slot1)};
    __atomic_store_n(&tracer_slot_calls[index], 0, __ATOMIC_RELAXED);
    const std::uint32_t flags = request.value(QStringLiteral("acceptIncomplete")).toBool()
        ? RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE
        : 0U;
    const std::int32_t code = host->patch_bind(host->agent_context, const_cast<void*>(function.entry),
                                               thunks[index], flags, &tracer_slot_binding[index]);
    countSlots[index].target = QJsonObject{
        {QStringLiteral("symbol"), QString::fromStdString(function.name)},
        {QStringLiteral("symbolTable"), QString::fromStdString(function.table)},
        {QStringLiteral("offset"), QStringLiteral("0x%1").arg(function.offset, 0, 16)},
        {QStringLiteral("entry"), QStringLiteral("0x%1").arg(reinterpret_cast<quintptr>(function.entry), 0, 16)},
    };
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
    const bool oneByOne = request.value(QStringLiteral("oneByOne")).toBool();
    const bool changes = action == QStringLiteral("bind") || action == QStringLiteral("unbind");
    if (changes && !oneByOne && host->struct_size < sizeof(RuntimeAgentHost)) {
        host->fail(host->invocation_context, "this host has no patch_bind_set");
        return;
    }

    if (action == QStringLiteral("count")) {
        finish(host, count(host, request));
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
                          QStringLiteral("0x%1").arg(reinterpret_cast<quintptr>(function.entry), 0, 16));
            result.insert(QStringLiteral("offset"), QStringLiteral("0x%1").arg(function.offset, 0, 16));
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
    if (action == QStringLiteral("bindLog")) {
        // RuntimeAgent::hostLog, which every module's host->log reaches.
        const std::int32_t code = host->patch_bind(
            host->agent_context, host->find_symbol(host->agent_context, logSymbol),
            reinterpret_cast<void*>(&tracedLog), RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE, &logBound);
        QJsonObject result = counts();
        result.insert(QStringLiteral("code"), code);
        finish(host, result);
        return;
    }
    if (action == QStringLiteral("stashPut")) {
        // Writes base64 bytes under a stash key, as a module that keeps state
        // does, for tests that need an entry another module would read.
        const QByteArray key = request.value(QStringLiteral("key")).toString().toUtf8();
        const QByteArray bytes =
            QByteArray::fromBase64(request.value(QStringLiteral("base64")).toString().toLatin1());
        QJsonObject result = counts();
        result.insert(QStringLiteral("code"),
                      static_cast<qint64>(host->stash_put(host->agent_context, key.constData(), bytes.constData(),
                                                          static_cast<std::uint64_t>(bytes.size()), 1)));
        finish(host, result);
        return;
    }
    if (action == QStringLiteral("log")) {
        host->log(host->agent_context, RUNTIME_AGENT_LOG_DEBUG, "patch tracer logging");
        finish(host, counts());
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
        std::int32_t code = RUNTIME_AGENT_PATCH_OK;
        if (oneByOne) {
            for (std::uint32_t index = 0; index < count && code == RUNTIME_AGENT_PATCH_OK;
                 ++index) {
                failed = index;
                code = host->patch_bind(host->agent_context, requests[index].target,
                                        requests[index].replacement, flags, &bound[index]);
            }
        } else {
            code = host->patch_bind_set(host->agent_context, requests, count, flags, bound,
                                        &failed);
        }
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
        std::int32_t code = boundCount == 0 ? RUNTIME_AGENT_PATCH_UNBIND_NOT_LIVE
                                            : RUNTIME_AGENT_PATCH_OK;
        if (code == RUNTIME_AGENT_PATCH_OK && oneByOne) {
            for (std::uint32_t index = 0; index < boundCount && code == RUNTIME_AGENT_PATCH_OK;
                 ++index) {
                code = host->patch_unbind(host->agent_context, ids[index]);
            }
        } else if (code == RUNTIME_AGENT_PATCH_OK) {
            code = host->patch_unbind_set(host->agent_context, ids, boundCount);
        }
        if (code == RUNTIME_AGENT_PATCH_OK) {
            boundCount = 0;
        }
        QJsonObject result = counts();
        result.insert(QStringLiteral("code"), code);
        finish(host, result);
        return;
    }
    finish(host, counts());
}

const RuntimeAgentSnippet descriptor{
    RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), "patch tracer", &run, nullptr,
};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init()
{
    return &descriptor;
}
