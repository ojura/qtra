#pragma once

// A module hands its configuration to its next generation through the host's
// byte stash (include/agent/agent_abi.h), and records there which generation
// is installed. Both entries are keyed by the module's descriptor name, and the
// host stamps each with the id and name of the module that wrote it:
//
//   <descriptor name>/handover   the configuration as a JSON object. The
//                                installed generation keeps it current
//                                (Keeper) and writes it a last time on
//                                release, so it is the one record of the
//                                configuration. A generation coming up takes
//                                its fields as defaults under its run
//                                request's own.
//   <descriptor name>/installed  written by the installed generation and
//                                dropped by its release, so the writer's
//                                module id (stash.get) is the current
//                                generation.
//
// The entries outlive a release that fails halfway and a reload whose new
// generation does not run: running the previous generation again takes the
// configuration back. stash.list and stash.get show what is being handed over.
//
// A request {"describe": true} is answered with {"name", "executor",
// "installed"} before a module does anything else, under any executor, so a
// tool can ask a freshly loaded generation which executor it needs. The
// executor is the descriptor's executor_utf8, which a host that reads it shows
// in module.list; describe is how a host built before that field learns it. A request
// {"handover": true} answers the configuration without changing anything.
#include "agent/agent_abi.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>

namespace module_handover {

inline QByteArray key(const char* descriptor, const char* what)
{
    return QByteArray(descriptor) + '/' + what;
}

inline QJsonObject request(const RuntimeAgentHost* host)
{
    return QJsonDocument::fromJson(QByteArray(host->request_json(host->invocation_context))).object();
}

inline void complete(const RuntimeAgentHost* host, const QJsonObject& result)
{
    host->complete_json(host->invocation_context, QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
}

// Answers {"describe": true} from the module's descriptor, whose executor_utf8
// is the one declaration of the executor, and returns true; returns false for
// any other request.
inline bool answerDescribe(const RuntimeAgentHost* host, const QJsonObject& request,
                           const RuntimeAgentSnippet& descriptor, bool installed)
{
    if (!request.value(QStringLiteral("describe")).toBool()) return false;
    complete(host, {{QStringLiteral("name"), QString::fromUtf8(descriptor.name_utf8)},
                    {QStringLiteral("executor"), descriptor.executor_utf8 != nullptr
                         ? QJsonValue(QString::fromUtf8(descriptor.executor_utf8)) : QJsonValue()},
                    {QStringLiteral("installed"), installed}});
    return true;
}

// The configuration an earlier generation handed over, or {}.
// The executor this invocation runs under, as the host names it, or null for
// a host built before invocation_executor (whose struct_size does not cover
// it) and outside an invocation. A module that must refuse an executor reads
// this first, and falls back on its own test only when it is null.
inline const char* invocationExecutor(const RuntimeAgentHost* host)
{
    if (host == nullptr
        || host->struct_size < offsetof(RuntimeAgentHost, invocation_executor)
                                   + sizeof host->invocation_executor
        || host->invocation_executor == nullptr) {
        return nullptr;
    }
    return host->invocation_executor(host->invocation_context);
}

inline QJsonObject handed(const RuntimeAgentHost* host, const char* descriptor)
{
    const QByteArray name = key(descriptor, "handover");
    const std::int64_t size = host->stash_get(host->agent_context, name.constData(), nullptr, 0);
    if (size <= 0) return {};
    QByteArray bytes(int(size), Qt::Uninitialized);
    host->stash_get(host->agent_context, name.constData(), bytes.data(), size);
    return QJsonDocument::fromJson(bytes).object();
}

// The handed-over fields as defaults, under the request's own.
inline QJsonObject withHandover(QJsonObject defaults, const QJsonObject& request)
{
    for (auto field = request.begin(); field != request.end(); ++field) defaults.insert(field.key(), field.value());
    return defaults;
}

// Keeps <descriptor>/handover current while a generation is installed: the
// module writes its configuration whenever it may have changed, and an
// unchanged configuration is not written again. It keeps a copy of the host
// struct with invocation_context cleared, as agent_abi.h allows for use outside
// an invocation, so timers and handlers can write too. A generation that has
// not attached it, because it never ran, writes nothing. On a host that has
// stash_persist, the entry is kept in the application's stash file too, so it
// survives a crash of the host.
class Keeper {
public:
    void attach(const RuntimeAgentHost* host, const char* descriptor)
    {
        // Only the fields the host's struct_size covers: a host built before a
        // field was added hands over a shorter struct.
        host_ = RuntimeAgentHost{};
        std::memcpy(&host_, host, std::min<std::size_t>(host->struct_size, sizeof host_));
        host_.invocation_context = nullptr;
        descriptor_ = descriptor;
    }
    void write(const QJsonObject& configuration)
    {
        if (descriptor_ == nullptr) return;
        const QByteArray bytes = QJsonDocument(configuration).toJson(QJsonDocument::Compact);
        if (bytes == last_) return;
        last_ = bytes;
        const QByteArray name = key(descriptor_, "handover");
        host_.stash_put(host_.agent_context, name.constData(), bytes.constData(), bytes.size(), 1);
        if (!persisted_ && host_.struct_size >= offsetof(RuntimeAgentHost, stash_persist) + sizeof host_.stash_persist
            && host_.stash_persist != nullptr)
            persisted_ = host_.stash_persist(host_.agent_context, name.constData(), 1) == 0;
    }
    // The release's write, after which this generation writes nothing more.
    void writeLast(const QJsonObject& configuration)
    {
        write(configuration);
        descriptor_ = nullptr;
        last_.clear();
    }

private:
    RuntimeAgentHost host_{};
    const char* descriptor_ = nullptr;
    QByteArray last_;
    bool persisted_ = false;
};

// What this generation writes as its installed mark: the address of a static,
// which is distinct in every loaded module because modules keep their statics
// local (limit_module_exports in CMakeLists.txt) and are never unloaded.
inline QByteArray generationMark()
{
    static const char mark = 0;
    return QByteArray::number(quintptr(&mark), 16);
}

inline void markInstalled(const RuntimeAgentHost* host, const char* descriptor)
{
    const QByteArray mark = generationMark();
    host->stash_put(host->agent_context, key(descriptor, "installed").constData(), mark.constData(), mark.size(), 1);
}

// Drops the installed mark when this generation wrote it, so releasing a
// generation that is not the current one leaves the current one's mark alone.
inline void markReleased(const RuntimeAgentHost* host, const char* descriptor)
{
    const QByteArray name = key(descriptor, "installed");
    const QByteArray mine = generationMark();
    QByteArray bytes(mine.size() + 1, Qt::Uninitialized);
    const std::int64_t size = host->stash_get(host->agent_context, name.constData(), bytes.data(), bytes.size());
    if (size == mine.size() && bytes.left(int(size)) == mine) host->stash_drop(host->agent_context, name.constData());
}

} // namespace module_handover
