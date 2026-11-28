// This module injects two faults for the tests of the mesh replacements'
// claims (tests/test_patch_activation.py, MeshClaims). It answers these
// requests:
//
//   {"action": "failReads", "caller": the end of a loaded module's path}
//     binds the module's slot for QOpenGLBuffer::read(int, void*, int) in its
//     global offset table, so every read made by that module returns false and
//     the module's release cannot read the widget's vertex buffer back. The
//     answer gives the bind's code.
//   {"action": "restoreReads"}
//     releases that binding. The answer gives the unbind's code and the number
//     of reads that failed while it was bound.
//   {"action": "record", "key": a stash key}
//     puts a four-byte entry under the key. The host records this module as
//     the entry's owner, so a replacement that records its originals under
//     the same key is refused. The answer gives stash_put's code.
//
// The module runs under the gui executor, because the host accepts a bind
// only on the agent's thread, and its release takes the binding out.

#include "agent/agent_abi.h"

#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>

#include <atomic>
#include <cstdint>

class QOpenGLBuffer;

namespace {

std::atomic<int> failedReads{0};
RuntimeAgentPatchBinding readBinding{};
bool readsFail = false;

// The replacement for QOpenGLBuffer::read(int offset, void* data, int count).
// The Itanium C++ ABI passes the object first, and every read fails.
bool failingRead(QOpenGLBuffer*, int, void*, int)
{
    failedReads.fetch_add(1, std::memory_order_relaxed);
    return false;
}

void answer(const RuntimeAgentHost* host, const QJsonObject& result)
{
    host->complete_json(host->invocation_context,
                        QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
}

// Returns the unbind's code, and RUNTIME_AGENT_PATCH_OK when reads already
// succeed.
std::int32_t restoreReads(const RuntimeAgentHost* host)
{
    if (!readsFail) {
        return RUNTIME_AGENT_PATCH_OK;
    }
    const std::int32_t code = host->patch_unbind(host->agent_context, readBinding.id);
    if (code == RUNTIME_AGENT_PATCH_OK) {
        readsFail = false;
    }
    return code;
}

void run(const RuntimeAgentHost* host)
{
    if (host == nullptr || host->abi_version != RUNTIME_AGENT_ABI) {
        return;
    }
    const QJsonObject request =
        QJsonDocument::fromJson(QByteArray(host->request_json(host->invocation_context))).object();
    const QString action = request.value(QStringLiteral("action")).toString();
    if (action == QStringLiteral("failReads")) {
        if (readsFail) {
            host->fail(host->invocation_context, "reads already fail; send restoreReads first");
            return;
        }
        const QByteArray caller = request.value(QStringLiteral("caller")).toString().toUtf8();
        failedReads.store(0, std::memory_order_relaxed);
        const std::int32_t code = host->patch_bind_slot(host->agent_context, caller.constData(),
                                                        "_ZN13QOpenGLBuffer4readEiPvi",
                                                        reinterpret_cast<void*>(&failingRead),
                                                        &readBinding);
        readsFail = code == RUNTIME_AGENT_PATCH_OK;
        answer(host, QJsonObject{{QStringLiteral("code"), code}});
        return;
    }
    if (action == QStringLiteral("restoreReads")) {
        const std::int32_t code = restoreReads(host);
        answer(host, QJsonObject{{QStringLiteral("code"), code},
                                 {QStringLiteral("failedReads"), failedReads.load(std::memory_order_relaxed)}});
        return;
    }
    if (action == QStringLiteral("record")) {
        const QByteArray key = request.value(QStringLiteral("key")).toString().toUtf8();
        const std::uint32_t marker = 0;
        const std::int32_t code = host->stash_put(host->agent_context, key.constData(), &marker,
                                                  sizeof marker, 1);
        answer(host, QJsonObject{{QStringLiteral("code"), code}});
        return;
    }
    host->fail(host->invocation_context, "action must be failReads, restoreReads or record");
}

void release(const RuntimeAgentHost* host)
{
    if (host == nullptr || host->abi_version != RUNTIME_AGENT_ABI) {
        return;
    }
    const std::int32_t code = restoreReads(host);
    if (code != RUNTIME_AGENT_PATCH_OK) {
        host->fail(host->invocation_context, "the binding of QOpenGLBuffer::read was not released");
        return;
    }
    host->complete_json(host->invocation_context, "{}");
}

const RuntimeAgentSnippet descriptor{
    RUNTIME_AGENT_ABI,
    sizeof(RuntimeAgentSnippet),
    "inject faults for the tests of the mesh claims",
    &run,
    &release,
    "gui",
};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init()
{
    return &descriptor;
}
