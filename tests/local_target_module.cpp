// A module whose functions have local binding, for binding a function that no
// dynamic symbol names (tests/test_patch_any_function.py, LocalFunctions).
//
// local_hidden_step and local_twin are static, so they are only in this
// module's .symtab; noipa keeps each one function the compiler neither inlines
// nor copies. local_twin has a namesake in local_target_twin.cpp.
//
// Request: {"calls": n}. It calls local_hidden_step n times and each
// local_twin once, and answers what they returned.

#include "agent/agent_abi.h"

#include <QJsonDocument>
#include <QJsonObject>

extern "C" {
// Bodies of several instructions, so each has room for the jump the
// relocated entry needs.
__attribute__((noipa)) static long local_hidden_step(const long x)
{
    return (x * 37 + 11) / 5 * 3 + 1;
}

__attribute__((noipa)) static long local_twin(const long x)
{
    return (x * 29 + 3) / 7 + 100;
}
}

long twinInSecondUnit(long x);

namespace {

void run(const RuntimeAgentHost* host)
{
    const QJsonObject request =
        QJsonDocument::fromJson(QByteArray(host->request_json(host->invocation_context))).object();
    const int calls = request.value(QStringLiteral("calls")).toInt(0);
    long steps = 0;
    for (int index = 0; index < calls; ++index) {
        steps += local_hidden_step(index);
    }
    const QJsonObject result{
        {QStringLiteral("steps"), static_cast<qint64>(steps)},
        {QStringLiteral("twin"), static_cast<qint64>(local_twin(1))},
        {QStringLiteral("secondTwin"), static_cast<qint64>(twinInSecondUnit(1))},
    };
    host->complete_json(host->invocation_context,
                        QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
}

const RuntimeAgentSnippet descriptor{
    RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), "local target", &run, nullptr,
};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init()
{
    return &descriptor;
}
