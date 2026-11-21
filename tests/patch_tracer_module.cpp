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
// built before patch_bind_set offers.

#include "agent/agent_abi.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <atomic>
#include <cstdio>

namespace {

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
    return QJsonObject{{QStringLiteral("parseCalls"), parseCalls.load()},
                       {QStringLiteral("nextIdCalls"), nextIdCalls.load()},
                       {QStringLiteral("bound"), static_cast<int>(boundCount)},
                       {QStringLiteral("logCalls"), logCalls.load()},
                       {QStringLiteral("logBinding"), QString::number(logBound.id)}};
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
