// The module that puts a change into a function the compiler inlined.
//
// tools/inline_patch.py builds one of these per change: every function of the
// set that holds a copy of the target is compiled again from the host's own
// translation unit with the change in the target's body, and linked here. This
// file is the part every such module shares, and the table it is compiled with
// (-include, generated) says what this one holds:
//
//   QTRA_INLINE_TARGET          the function the change is in
//   QTRA_INLINE_MODULE_BASE     where the module was linked to be loaded, which
//                               is near the host, so the rebuilt code reaches
//                               the host's own functions and data at the
//                               addresses the link wrote into it
//   QTRA_INLINE_MEMBERS(X)      X(name, host address, entry, replacement): every
//                               member; entry members are redirected at their
//                               entry, the others are reached only through them
//   QTRA_INLINE_PROBES(X)       X(kind, message): what the change does
//                               (printf, counter, timer)
//   QTRA_INLINE_RANGE_COUNT     how many code ranges the rebuilt functions have
//
// Requests: {"action": "bind" | "unbind" | "status", "oneAtATime": bool}. bind
// refuses unless the module sits at QTRA_INLINE_MODULE_BASE and the host's
// entries are where the table says, because the rebuilt code reaches the host
// through addresses fixed at link time. A host without patch_bind_set is
// refused unless oneAtATime asks for the members to be bound one after another
// through patch_bind, which leaves longer stretches where some callers run the
// change and others do not. release unbinds.
//
// It follows the module conventions (include/agent/module_handover.h): it
// answers {"describe": true} before anything else, its descriptor declares the
// gui executor, since it binds through the host's patch service on the
// agent's thread, and the generation whose set is bound writes the installed
// entry "inline patch: <target>/installed", which unbind and release drop. It
// hands nothing over: the change is compiled into each generation, and the
// set is bound by a request, not by configuration a successor would take.

#include "agent/address_text.h"
#include "agent/agent_abi.h"
#include "agent/module_handover.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <atomic>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>

#include <unistd.h>

extern "C" {
// The ELF header of this module, which the linker puts at the address the
// module was linked for.
extern char __ehdr_start[] __attribute__((visibility("hidden")));

// One entry per run of rebuilt code: where it starts and ends, and the host
// function it was compiled from. The rebuilt translation units put them in this
// section, and the linker names its bounds.
struct QtraRange {
    const char* start;
    const char* end;
    const char* name;
};
extern const QtraRange __start_qtra_ranges[] __attribute__((visibility("hidden")));
extern const QtraRange __stop_qtra_ranges[] __attribute__((visibility("hidden")));
}

#define QTRA_DECLARE_MEMBER(name, host, entry, symbol) \
    extern "C" char symbol[] __attribute__((visibility("hidden")));
QTRA_INLINE_MEMBERS(QTRA_DECLARE_MEMBER)
#undef QTRA_DECLARE_MEMBER

namespace {

struct Member {
    const char* name;
    std::uintptr_t host;
    bool entry;
    void* replacement;
};

#define QTRA_MEMBER(name, host, entry, symbol) Member{name, host, entry, symbol},
const Member members[] = {QTRA_INLINE_MEMBERS(QTRA_MEMBER)};
#undef QTRA_MEMBER
constexpr std::size_t memberCount = sizeof members / sizeof members[0];

struct Probe {
    const char* kind;
    const char* message;
};

#define QTRA_PROBE(kind, message) Probe{kind, message},
const Probe probes[] = {QTRA_INLINE_PROBES(QTRA_PROBE)};
#undef QTRA_PROBE
constexpr std::size_t probeCount = sizeof probes / sizeof probes[0];

// Counted per probe and per run of rebuilt code the probe was reached from,
// the last slot for a call site outside every run.
constexpr std::size_t slotCount = QTRA_INLINE_RANGE_COUNT + 1;
std::atomic<unsigned long long> hits[probeCount][slotCount];
std::atomic<unsigned long long> totalNs[probeCount];
std::atomic<unsigned long long> maxNs[probeCount];

RuntimeAgentPatchBinding bound[memberCount]{};
std::uint64_t boundIds[memberCount]{};
std::uint32_t boundCount = 0;
bool boundOneAtATime = false;

bool hasSets(const RuntimeAgentHost* host) noexcept
{
    return host->struct_size >= offsetof(RuntimeAgentHost, patch_unbind_set)
                                    + sizeof(host->patch_unbind_set);
}

bool hasSingles(const RuntimeAgentHost* host) noexcept
{
    return host->struct_size >= offsetof(RuntimeAgentHost, patch_unbind)
                                    + sizeof(host->patch_unbind);
}

std::size_t slotOf(const void* site) noexcept
{
    const auto* at = static_cast<const char*>(site);
    std::size_t index = 0;
    for (const QtraRange* range = __start_qtra_ranges; range != __stop_qtra_ranges;
         ++range, ++index) {
        if (at > range->start && at <= range->end) {
            return index;
        }
    }
    return slotCount - 1;
}

const char* nameOf(const std::size_t slot) noexcept
{
    return slot < static_cast<std::size_t>(__stop_qtra_ranges - __start_qtra_ranges)
        ? __start_qtra_ranges[slot].name
        : "code outside the rebuilt functions";
}

bool foreign(const unsigned probe) noexcept
{
    return probe >= probeCount;
}

void say(const char* text, std::size_t length) noexcept
{
    while (length > 0) {
        const ssize_t written = ::write(STDERR_FILENO, text, length);
        if (written <= 0) {
            return;
        }
        text += written;
        length -= static_cast<std::size_t>(written);
    }
}

QJsonObject statusOf()
{
    QJsonArray probeStates;
    for (std::size_t probe = 0; probe < probeCount; ++probe) {
        QJsonObject byFunction;
        unsigned long long calls = 0;
        for (std::size_t slot = 0; slot < slotCount; ++slot) {
            const unsigned long long count = hits[probe][slot].load();
            if (count == 0) {
                continue;
            }
            calls += count;
            const QString name = QString::fromLatin1(nameOf(slot));
            byFunction.insert(name, static_cast<qint64>(
                                        byFunction.value(name).toInteger() + count));
        }
        QJsonObject state{
            {QStringLiteral("kind"), QString::fromLatin1(probes[probe].kind)},
            {QStringLiteral("message"), QString::fromUtf8(probes[probe].message)},
            {QStringLiteral("calls"), static_cast<qint64>(calls)},
            {QStringLiteral("byFunction"), byFunction},
        };
        if (std::strcmp(probes[probe].kind, "timer") == 0) {
            state.insert(QStringLiteral("totalNs"), static_cast<qint64>(totalNs[probe].load()));
            state.insert(QStringLiteral("maxNs"), static_cast<qint64>(maxNs[probe].load()));
        }
        probeStates.append(state);
    }
    QJsonArray ids;
    for (std::uint32_t index = 0; index < boundCount; ++index) {
        ids.append(QString::number(boundIds[index]));
    }
    QJsonArray memberStates;
    for (const Member& member : members) {
        memberStates.append(QJsonObject{
            {QStringLiteral("name"), QString::fromLatin1(member.name)},
            {QStringLiteral("role"), member.entry ? QStringLiteral("entry")
                                                  : QStringLiteral("rebuilt")},
            {QStringLiteral("host"), runtime_agent::hexText(member.host)},
            {QStringLiteral("replacement"),
             runtime_agent::addressText(member.replacement)},
        });
    }
    return QJsonObject{
        {QStringLiteral("target"), QStringLiteral(QTRA_INLINE_TARGET)},
        {QStringLiteral("bound"), boundCount > 0},
        {QStringLiteral("bindingIds"), ids},
        {QStringLiteral("members"), memberStates},
        {QStringLiteral("probes"), probeStates},
    };
}

void finish(const RuntimeAgentHost* host, const QJsonObject& result)
{
    host->complete_json(host->invocation_context,
                        QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
}

// Whether the code linked into this module reaches the host where it expects
// to: the module at the address it was linked for, and the host's entries at
// the addresses written into it.
bool placed(const RuntimeAgentHost* host, QString& error)
{
    const auto base = reinterpret_cast<std::uintptr_t>(__ehdr_start);
    if (base != QTRA_INLINE_MODULE_BASE) {
        error = QStringLiteral("the module was loaded at 0x%1 and was linked for 0x%2, so the "
                               "rebuilt code would reach the wrong addresses. The address was "
                               "taken by something else; rebuilding the patch picks another")
                    .arg(base, 0, 16)
                    .arg(static_cast<quintptr>(QTRA_INLINE_MODULE_BASE), 0, 16);
        return false;
    }
    for (const Member& member : members) {
        if (!member.entry) {
            continue;
        }
        void* found = host->find_symbol(host->agent_context, member.name);
        if (reinterpret_cast<std::uintptr_t>(found) != member.host) {
            error = QStringLiteral("%1 is at 0x%2 in this process and the module was built for "
                                   "it at 0x%3: it was built for another process")
                        .arg(QString::fromLatin1(member.name))
                        .arg(reinterpret_cast<quintptr>(found), 0, 16)
                        .arg(member.host, 0, 16);
            return false;
        }
    }
    return true;
}

void bindSet(const RuntimeAgentHost* host, const bool oneAtATime)
{
    if (boundCount > 0) {
        host->fail(host->invocation_context, "the set is already bound");
        return;
    }
    if (!hasSets(host) && !(oneAtATime && hasSingles(host))) {
        host->fail(host->invocation_context,
                   hasSingles(host)
                       ? "this host has no patch_bind_set. Binding the members one at a time "
                         "lets some callers run the change while others do not for longer; "
                         "ask for it with oneAtATime"
                       : "this host has no patch_bind");
        return;
    }
    QString error;
    if (!placed(host, error)) {
        host->fail(host->invocation_context, error.toUtf8().constData());
        return;
    }
    RuntimeAgentPatchRequest requests[memberCount]{};
    const Member* entries[memberCount]{};
    std::uint32_t count = 0;
    for (const Member& member : members) {
        if (member.entry) {
            entries[count] = &member;
            requests[count++] = RuntimeAgentPatchRequest{reinterpret_cast<void*>(member.host),
                                                         member.replacement};
        }
    }
    // The set as a whole holds every copy of the target the build recorded, so
    // each member's own record of being inlined elsewhere is answered by the
    // other members, which the per-target check does not see.
    std::uint32_t failed = 0;
    std::int32_t code = RUNTIME_AGENT_PATCH_OK;
    boundOneAtATime = !hasSets(host);
    if (boundOneAtATime) {
        for (std::uint32_t index = 0; index < count && code == RUNTIME_AGENT_PATCH_OK;
             ++index) {
            failed = index;
            code = host->patch_bind(host->agent_context, requests[index].target,
                                    requests[index].replacement,
                                    RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE, &bound[index]);
        }
        if (code != RUNTIME_AGENT_PATCH_OK) {
            for (std::uint32_t index = 0; index < failed; ++index) {
                (void)host->patch_unbind(host->agent_context, bound[index].id);
            }
        }
    } else {
        code = host->patch_bind_set(host->agent_context, requests, count,
                                    RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE, bound, &failed);
    }
    QJsonObject result = statusOf();
    result.insert(QStringLiteral("code"), code);
    if (code != RUNTIME_AGENT_PATCH_OK) {
        result.insert(QStringLiteral("failedIndex"), static_cast<int>(failed));
        result.insert(QStringLiteral("failedMember"),
                      QString::fromLatin1(failed < count ? entries[failed]->name : "?"));
        finish(host, result);
        return;
    }
    for (std::uint32_t index = 0; index < count; ++index) {
        boundIds[index] = bound[index].id;
    }
    boundCount = count;
    finish(host, statusOf());
}

std::int32_t unbindSet(const RuntimeAgentHost* host)
{
    if (boundCount == 0) {
        return RUNTIME_AGENT_PATCH_OK;
    }
    if (boundOneAtATime) {
        while (boundCount > 0) {
            const std::int32_t code =
                host->patch_unbind(host->agent_context, boundIds[boundCount - 1]);
            if (code != RUNTIME_AGENT_PATCH_OK) {
                return code;
            }
            --boundCount;
        }
        return RUNTIME_AGENT_PATCH_OK;
    }
    const std::int32_t code = host->patch_unbind_set(host->agent_context, boundIds, boundCount);
    if (code == RUNTIME_AGENT_PATCH_OK) {
        boundCount = 0;
    }
    return code;
}

extern const RuntimeAgentSnippet descriptor;

void run(const RuntimeAgentHost* host)
{
    const QJsonObject request =
        QJsonDocument::fromJson(QByteArray(host->request_json(host->invocation_context)))
            .object();
    if (module_handover::answerDescribe(host, request, descriptor, boundCount > 0)) {
        return;
    }
    const QString action = request.value(QStringLiteral("action")).toString();
    if (action == QStringLiteral("bind")) {
        bindSet(host, request.value(QStringLiteral("oneAtATime")).toBool());
        if (boundCount > 0) {
            module_handover::markInstalled(host, descriptor.name_utf8);
        }
        return;
    }
    if (action == QStringLiteral("unbind")) {
        const std::int32_t code = unbindSet(host);
        if (boundCount == 0) {
            module_handover::markReleased(host, descriptor.name_utf8);
        }
        QJsonObject result = statusOf();
        result.insert(QStringLiteral("code"), code);
        finish(host, result);
        return;
    }
    finish(host, statusOf());
}

void release(const RuntimeAgentHost* host)
{
    const std::int32_t code = unbindSet(host);
    if (code != RUNTIME_AGENT_PATCH_OK) {
        host->fail(host->invocation_context, "releasing the set's bindings was refused");
        return;
    }
    module_handover::markReleased(host, descriptor.name_utf8);
    finish(host, statusOf());
}

const RuntimeAgentSnippet descriptor{
    RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), "inline patch: " QTRA_INLINE_TARGET, &run,
    &release, "gui",
};

} // namespace

// What the change in the target's body calls. Called from rebuilt code on any
// thread, so they only count and write.
extern "C" {

__attribute__((visibility("hidden"))) void __qtra_probe_printf(unsigned probe,
                                                                const char* format, ...) noexcept
{
    if (foreign(probe)) {
        return;
    }
    const std::size_t slot = slotOf(__builtin_return_address(0));
    hits[probe][slot].fetch_add(1, std::memory_order_relaxed);
    char line[512];
    int length = std::snprintf(line, sizeof line, "[inline patch] ");
    va_list arguments;
    va_start(arguments, format);
    length += std::vsnprintf(line + length, sizeof line - static_cast<std::size_t>(length),
                             format, arguments);
    va_end(arguments);
    if (length > static_cast<int>(sizeof line) - 2) {
        length = static_cast<int>(sizeof line) - 2;
    }
    length += std::snprintf(line + length, sizeof line - static_cast<std::size_t>(length),
                            " (in %s)\n", nameOf(slot));
    say(line, static_cast<std::size_t>(length < static_cast<int>(sizeof line)
                                           ? length : static_cast<int>(sizeof line) - 1));
}

__attribute__((visibility("hidden"))) void __qtra_probe_count(unsigned probe) noexcept
{
    if (foreign(probe)) {
        return;
    }
    hits[probe][slotOf(__builtin_return_address(0))].fetch_add(1, std::memory_order_relaxed);
}

__attribute__((visibility("hidden"))) unsigned long long __qtra_probe_now() noexcept
{
    timespec now{};
    ::clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<unsigned long long>(now.tv_sec) * 1000000000ULL
        + static_cast<unsigned long long>(now.tv_nsec);
}

__attribute__((visibility("hidden"))) void __qtra_probe_leave(unsigned probe,
                                                               unsigned long long started) noexcept
{
    if (foreign(probe)) {
        return;
    }
    const unsigned long long elapsed = __qtra_probe_now() - started;
    hits[probe][slotOf(__builtin_return_address(0))].fetch_add(1, std::memory_order_relaxed);
    totalNs[probe].fetch_add(elapsed, std::memory_order_relaxed);
    unsigned long long seen = maxNs[probe].load(std::memory_order_relaxed);
    while (elapsed > seen
           && !maxNs[probe].compare_exchange_weak(seen, elapsed, std::memory_order_relaxed)) {
    }
}

RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init()
{
    return &descriptor;
}

} // extern "C"
