// Reads and writes CubeWidget's private state. It runs under the gui executor
// declared in its descriptor. Everything it does ends with the call, so it
// does not write an installed entry (include/agent/module_handover.h) or hand
// state to a next generation.

#include "agent/address_text.h"
#include "agent/agent_abi.h"
#include "cube_widget.h"

#include <QJsonDocument>
#include <QJsonObject>

namespace {

void run(const RuntimeAgentHost* host)
{
    if (host == nullptr || host->abi_version != RUNTIME_AGENT_ABI) {
        return;
    }
    auto* cube = static_cast<CubeWidget*>(
        host->find_qobject(host->agent_context, "cubeView"));
    if (cube == nullptr) {
        host->fail(host->invocation_context, "cubeView was not found");
        return;
    }

    // The build compiles this file with -fno-access-control (CMakeLists.txt),
    // and the build oracle compiles it with the same flags at run time, so
    // these reads and writes reach CubeWidget's private members at their
    // offsets in the optimized application's build.
    const float angleBefore = cube->m_angleDegrees;
    const float speedBefore = cube->m_angularVelocity;

    QJsonParseError parseError;
    const QJsonDocument request = QJsonDocument::fromJson(
        QByteArray(host->request_json(host->invocation_context)), &parseError);
    if (parseError.error == QJsonParseError::NoError && request.isObject()) {
        const QJsonObject object = request.object();
        if (object.contains(QStringLiteral("setSpeed"))) {
            // The write bypasses CubeWidget::setAngularVelocity() on purpose: the
            // speed is not clamped, and stateChanged is not emitted, so the
            // demo shows how a direct write leaves the cube's subscribers
            // unaware of the change.
            cube->m_angularVelocity = static_cast<float>(
                object.value(QStringLiteral("setSpeed")).toDouble());
        }
        if (object.contains(QStringLiteral("nudgeAngle"))) {
            cube->m_angleDegrees += static_cast<float>(
                object.value(QStringLiteral("nudgeAngle")).toDouble());
        }
    }
    cube->update();

    const QJsonObject result{
        {QStringLiteral("cubeAddress"),
         runtime_agent::addressText(cube)},
        {QStringLiteral("angleBefore"), angleBefore},
        {QStringLiteral("angleAfter"), cube->m_angleDegrees},
        {QStringLiteral("speedBefore"), speedBefore},
        {QStringLiteral("speedAfter"), cube->m_angularVelocity},
        {QStringLiteral("timerIntervalMs"), cube->m_timer.interval()},
        {QStringLiteral("activePatch"), cube->m_activePatch},
        {QStringLiteral("note"), QStringLiteral("private fields accessed directly")},
    };
    const QByteArray json = QJsonDocument(result).toJson(QJsonDocument::Compact);
    host->complete_json(host->invocation_context, json.constData());
}

const RuntimeAgentSnippet descriptor{
    RUNTIME_AGENT_ABI,
    sizeof(RuntimeAgentSnippet),
    "inspect/mutate CubeWidget private state",
    &run,
    nullptr,
    "gui",
};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet*
runtime_agent_snippet_init()
{
    return &descriptor;
}
