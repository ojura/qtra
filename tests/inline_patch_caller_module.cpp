// Calls runtime_agent::readCoverageManifest in the host, for
// tests/test_inline_patch.py: the one member of the set it patches in the
// running host that no request reaches on the path where the copy runs.
//
// Request: {"manifest": path, "buildId": id, "target": name}. Answers the
// reason the host's function gives, and under "function" the symbol it called,
// so the test reads the function's name here instead of writing it again.

#include "agent/agent_abi.h"
#include "agent/coverage_manifest.h"
#include "agent/module_handover.h"

#include <QJsonDocument>
#include <QJsonObject>

namespace {

constexpr const char* readSymbol = "_ZN13runtime_agent20readCoverageManifestERK7QStringS2_S2_";

using Read = runtime_agent::CoverageDecision (*)(const QString&, const QString&, const QString&);

extern const RuntimeAgentSnippet descriptor;

void run(const RuntimeAgentHost* host)
{
    const QJsonObject request =
        QJsonDocument::fromJson(QByteArray(host->request_json(host->invocation_context)))
            .object();
    // Asked by tools/inline_patch.py's run_module, which runs a module under
    // the executor it declares.
    if (module_handover::answerDescribe(host, request, descriptor, false)) {
        return;
    }
    auto read = reinterpret_cast<Read>(host->find_symbol(host->agent_context, readSymbol));
    if (read == nullptr) {
        host->fail(host->invocation_context, "the host has no readCoverageManifest");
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
