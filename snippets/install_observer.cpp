// Connects a frame observer to CubeWidget::frameRendered that publishes
// snippet.observer.frame every 120 frames, under the gui executor its
// descriptor declares. It follows the module conventions
// (include/agent/module_handover.h): it answers {"describe": true} before
// anything else; the generation whose observer is connected writes the
// installed entry "<name>/installed"; and its release disconnects the observer
// and drops the entry, so a reload replaces one generation's observer with the
// next one's instead of adding a second. It hands nothing over: the observer
// has no configuration.

#include "agent/agent_abi.h"
#include "agent/module_handover.h"
#include "cube_widget.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaObject>

namespace {

QMetaObject::Connection observerConnection;
bool observerInstalled = false;

extern const RuntimeAgentSnippet descriptor;

void run(const RuntimeAgentHost* host)
{
    if (host == nullptr || host->abi_version != RUNTIME_AGENT_ABI) {
        return;
    }
    if (module_handover::answerDescribe(host, module_handover::request(host), descriptor, observerInstalled)) {
        return;
    }

    auto* cube = static_cast<CubeWidget*>(
        host->find_qobject(host->agent_context, "cubeView"));
    if (cube == nullptr) {
        host->fail(host->invocation_context, "cubeView was not found");
        return;
    }

    if (!observerInstalled) {
        const auto emitEvent = host->emit_event_json;
        void* stableAgentContext = host->agent_context;
        observerConnection = QObject::connect(
            cube,
            &CubeWidget::frameRendered,
            cube,
            [emitEvent, stableAgentContext](const qulonglong frame, const float angle) {
                if ((frame % 120U) != 0U) {
                    return;
                }
                const QJsonObject payload{
                    {QStringLiteral("frameIndex"), QString::number(frame)},
                    {QStringLiteral("angleDegrees"), angle},
                    {QStringLiteral("source"), QStringLiteral("JIT-installed native observer")},
                };
                const QByteArray json = QJsonDocument(payload).toJson(QJsonDocument::Compact);
                emitEvent(stableAgentContext, "snippet.observer.frame", json.constData());
            },
            Qt::DirectConnection);
        observerInstalled = true;
        module_handover::markInstalled(host, descriptor.name_utf8);
    }

    const QJsonObject result{
        {QStringLiteral("installed"), observerInstalled},
        {QStringLiteral("connectionValid"), static_cast<bool>(observerConnection)},
        {QStringLiteral("observerLifetime"), QStringLiteral("until this module is released")},
    };
    const QByteArray json = QJsonDocument(result).toJson(QJsonDocument::Compact);
    host->complete_json(host->invocation_context, json.constData());
}

// Disconnects the observer, so nothing calls into this generation after it.
void release(const RuntimeAgentHost* host)
{
    if (observerInstalled) {
        QObject::disconnect(observerConnection);
        observerConnection = {};
        observerInstalled = false;
        module_handover::markReleased(host, descriptor.name_utf8);
    }
    module_handover::complete(host, QJsonObject{{QStringLiteral("installed"), false}});
}

const RuntimeAgentSnippet descriptor{
    RUNTIME_AGENT_ABI,
    sizeof(RuntimeAgentSnippet),
    "install persistent CubeWidget frame observer",
    &run,
    &release,
    "gui",
};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet*
runtime_agent_snippet_init()
{
    return &descriptor;
}
