#pragma once

// A module hands its configuration to its next generation through the host's
// byte stash (include/agent/agent_abi.h), and records there which generation
// is installed. Both entries are keyed by the module's descriptor name, and the
// host records in each entry the id and the name of the module that wrote it:
//
//   <descriptor name>/handover   the configuration as a JSON object. The
//                                installed generation keeps it current
//                                (Keeper) and writes it a last time on
//                                release, so it is the only record of the
//                                configuration. A generation that starts
//                                takes its fields as defaults, and the
//                                fields of its run request take precedence.
//   <descriptor name>/installed  written by the installed generation and
//                                dropped by its release, so the module id
//                                of its writer (reported by stash.get)
//                                identifies the current generation.
//
// The entries stay through a release that fails halfway and through a reload
// whose new generation does not run, so running the previous generation again
// reads the configuration back from them. stash.list and stash.get show the
// configuration that is being handed over.
//
// A run request {"handover": true} only answers with the configuration, and a
// module that reports a status answers {"status": true} the same way: such a
// run does not write the installed mark or the handover entry, and does not
// change the configuration. Every other run marks its
// generation installed and writes its handover entry, so a tool that only
// reads a module sends one of these two requests, as agentctl's checks before
// and after a change do (tools/host_state.py). A module declares its executor
// in its descriptor (executor_utf8), and the host runs and releases the module
// on that executor.
#include "agent/agent_abi.h"

#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>

// Declares the parts of this module that must be kept by a change to the
// running host, beside the code that produces those parts. The declaration is
// a JSON object
//     {"objects": [<object name or path of names>, ...],
//      "requests": [{"request": {"status": true}, "fields": {"a.b": "equal"}}]}
// Each object in "objects" must keep its id and address. Each request in
// "requests" must be one of the two read-only requests ({"handover": true} or
// {"status": true}), and each field of its answer must follow its rule:
// "equal", "rising" (a number that stays the same or grows) or "changes" (the
// value is only reported). Put the declaration once in a translation unit of
// the module, at namespace scope:
//     QTRA_KEEP(R"({"requests": [{"request": {"status": true}, "fields": {"lens": "equal"}}]})");
// The build checks it and copies it into the module's interface record
// ("keep", tools/module_interface.py). agentctl's reload, up and patch
// --deliver read it from the file of every installed generation before and
// after a change, and compare the two readings (tools/host_state.py).
#define QTRA_KEEP(json) \
    [[gnu::used, gnu::section(".qtra_keep")]] static const char qtraKeepDeclaration[] = json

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

// The name of this invocation's executor, as the host reports it
// (invocation_executor), or null outside an invocation.
inline const char* invocationExecutor(const RuntimeAgentHost* host)
{
    return host->invocation_executor(host->invocation_context);
}

// The configuration handed over by an earlier generation, or {}.
inline QJsonObject handed(const RuntimeAgentHost* host, const char* descriptor)
{
    const QByteArray name = key(descriptor, "handover");
    const std::int64_t size = host->stash_get(host->agent_context, name.constData(), nullptr, 0);
    if (size <= 0) return {};
    QByteArray bytes(int(size), Qt::Uninitialized);
    host->stash_get(host->agent_context, name.constData(), bytes.data(), size);
    return QJsonDocument::fromJson(bytes).object();
}

// The handed-over fields as defaults, with the request's own fields taking
// precedence.
inline QJsonObject withHandover(QJsonObject defaults, const QJsonObject& request)
{
    for (auto field = request.begin(); field != request.end(); ++field) defaults.insert(field.key(), field.value());
    return defaults;
}

// Keeps <descriptor>/handover current while a generation is installed: the
// module writes its configuration whenever it may have changed, and an
// unchanged configuration is not written again. The Keeper keeps a copy of the
// host struct with invocation_context cleared, as agent_abi.h allows for use
// outside an invocation, so timers and handlers can write too. A generation
// that never ran has not attached its Keeper, and its write() returns without
// writing. The entry is also kept in the application's stash file
// (stash_persist), so it survives a crash of the host.
class Keeper {
public:
    void attach(const RuntimeAgentHost* host, const char* descriptor)
    {
        host_ = *host;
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
        if (!persisted_) persisted_ = host_.stash_persist(host_.agent_context, name.constData(), 1) == 0;
    }
    // The release's write. This generation's later calls to write() return
    // without writing.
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

// The installed mark of this generation: the address of a static. The
// address differs between loaded modules, because modules keep their statics
// local (limit_module_exports in CMakeLists.txt) and the host does not unload
// modules, so the address is not reused.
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
// generation that is not the current one leaves the current generation's mark
// in place.
inline void markReleased(const RuntimeAgentHost* host, const char* descriptor)
{
    const QByteArray name = key(descriptor, "installed");
    const QByteArray mine = generationMark();
    QByteArray bytes(mine.size() + 1, Qt::Uninitialized);
    const std::int64_t size = host->stash_get(host->agent_context, name.constData(), bytes.data(), bytes.size());
    if (size == mine.size() && bytes.left(int(size)) == mine) host->stash_drop(host->agent_context, name.constData());
}

} // namespace module_handover
