// Calls runtime_agent::readCoverageManifest in the host, for RunningHostPatch
// in tests/test_inline_patch.py. That test patches
// QArrayDataPointer<QString>::detachAndGrow, and the copy of it inlined into
// readCoverageManifest runs on the path that collects a record's unanswered
// modalities into a list. The host's requests read the manifest for the build
// ID of the object that contains the target, so whether a request reaches that
// path depends on the build. Through this module the test calls
// readCoverageManifest with a manifest written by the test.
//
// Request: {"manifest": path, "buildId": id, "target": name}. The answer
// contains the reason and the allow flag returned by the host's function, and,
// under "function", the symbol of the called function, so the test reads the
// symbol here and does not write it a second time.

#include "agent/agent_abi.h"
#include "agent/coverage_manifest.h"

#include <QJsonDocument>
#include <QJsonObject>

namespace {

constexpr const char* readSymbol = "_ZN13runtime_agent20readCoverageManifestERK7QStringS2_S2_";

using Read = runtime_agent::CoverageDecision (*)(const QString&, const QString&, const QString&);

void run(const RuntimeAgentHost* host)
{
    const QJsonObject request =
        QJsonDocument::fromJson(QByteArray(host->request_json(host->invocation_context)))
            .object();
    auto read = reinterpret_cast<Read>(host->find_symbol(host->agent_context, readSymbol));
    if (read == nullptr) {
        host->fail(host->invocation_context, "the host does not have readCoverageManifest");
        return;
    }
    const runtime_agent::CoverageDecision decision =
        read(request.value(QStringLiteral("manifest")).toString(),
             request.value(QStringLiteral("buildId")).toString(),
             request.value(QStringLiteral("target")).toString());
    const QJsonObject result{{QStringLiteral("reason"), decision.reason},
                             {QStringLiteral("allow"), decision.allow},
                             {QStringLiteral("function"), QString::fromLatin1(readSymbol)}};
    host->complete_json(host->invocation_context,
                        QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
}

const RuntimeAgentSnippet descriptor{
    RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), "inline patch caller", &run, nullptr, "gui",
};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init()
{
    return &descriptor;
}
