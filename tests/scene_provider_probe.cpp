// This module adds a scene provider that changes a widget inside the cube's
// paint. The scene counts each such change in its record
// (sceneDepth.providerWidgetChanges, include/demo/scene.h), and
// tests/test_scene_provider_changes.py reads that record on a private host.
//
// Requests, run under gui:
//
//   {"action": "start"}   adds a provider to the cube's scene. The provider
//     moves the module's own label one pixel to the right each time the scene
//     records a frame, back to x = 1 once it has reached x = 40, and shows the
//     label the first time. The label is a child of the cube's window and has
//     an object name, so the record identifies it by that name.
//   {} or {"action": "status"}   answers with the scene's status under
//     "scene", or null while the module does not hold a scene, as before
//     "start".
//
// The release removes the provider and deletes the label.

#include "agent/agent_abi.h"
#include "cube_widget.h"
#include "demo/scene.h"
#include "agent/module_handover.h"

#include <QApplication>
#include <QJsonObject>
#include <QLabel>
#include <QObject>
#include <QPointer>
#include <QWidget>

namespace {

constexpr const char* name = "scene provider probe";

QPointer<CubeWidget> probedCube;
QPointer<scene::Scene> probedScene;
QObject* providerOwner = nullptr;
QPointer<QLabel> movedLabel;

CubeWidget* findCube()
{
    for (auto* widget : QApplication::allWidgets())
        if (auto* cube = qobject_cast<CubeWidget*>(widget)) return cube;
    return nullptr;
}

QJsonObject start(QByteArray& error)
{
    CubeWidget* cube = findCube();
    if (!cube) { error = "there is no cube widget"; return {}; }
    if (!providerOwner) {
        providerOwner = new QObject;
        providerOwner->setObjectName(QStringLiteral("sceneProviderProbe"));
        movedLabel = new QLabel(QStringLiteral("probe"), cube->window());
        movedLabel->setObjectName(QStringLiteral("sceneProviderProbeLabel"));
        probedCube = cube;
        probedScene = scene::Scene::acquire(cube, providerOwner);
        probedScene->addOwner(providerOwner, [](scene::Frame&) {
            if (!movedLabel) return;
            if (movedLabel->isHidden()) movedLabel->show();
            movedLabel->move(movedLabel->x() % 40 + 1, 0);
        });
        cube->update();
    }
    return {{QStringLiteral("started"), true}};
}

void run(const RuntimeAgentHost* host)
{
    if (!host || host->abi_version != RUNTIME_AGENT_ABI) return;
    const QJsonObject request = module_handover::request(host);
    const QString action = request.value(QStringLiteral("action")).toString(QStringLiteral("status"));
    if (action == QStringLiteral("start")) {
        QByteArray error;
        const QJsonObject answer = start(error);
        if (!error.isEmpty()) { host->fail(host->invocation_context, error.constData()); return; }
        module_handover::complete(host, answer);
        return;
    }
    if (action == QStringLiteral("status")) {
        module_handover::complete(host, {{QStringLiteral("scene"), probedScene ? QJsonValue(probedScene->status()) : QJsonValue()}});
        return;
    }
    host->fail(host->invocation_context, ("unknown action \"" + action.toUtf8() + "\"; actions: start, status").constData());
}

void release(const RuntimeAgentHost* host)
{
    if (!host || host->abi_version != RUNTIME_AGENT_ABI) return;
    if (probedScene && providerOwner) probedScene->removeOwner(providerOwner);
    delete providerOwner; providerOwner = nullptr;
    delete movedLabel.data();
    host->complete_json(host->invocation_context, "{\"released\":true}");
}

const RuntimeAgentSnippet descriptor{
    RUNTIME_AGENT_ABI,
    sizeof(RuntimeAgentSnippet),
    name,
    &run,
    &release,
    nullptr,
};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init()
{
    return &descriptor;
}
