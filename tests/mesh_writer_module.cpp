// This module writes the cube's original vertices back into the widget's vertex
// buffer. A mesh replacement saves the originals of its displaced region in
// the host's stash under cube.vertexBuffer/<offset>+<floats>
// (cube_mesh::regionKey in snippets/cube_mesh.h), and this module copies that
// entry into the region. The request gives the region as
// {"offsetFloats": n, "lengthFloats": m}, and without them the region is the
// whole mesh. Written while the replacement is installed, the originals end
// its displacement the way the widget's own initializeGL() does when the
// widget's context is created again, so tests/test_patch_activation.py can
// check what a replacement does with its claim when it is released after such
// a write. Written after a release that could not read the buffer back, they
// repair the region.
//
// It runs under the render executor, declared in its descriptor, where the
// widget's OpenGL context is current. It answers {"wroteBytes": <size of the
// region>} and installs nothing, so it does not declare a release.

#include "agent/agent_abi.h"
#include "cube_mesh.h"
#include "cube_widget.h"

#include <QApplication>
#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QOpenGLContext>

#include <cstdint>
#include <vector>

namespace {

CubeWidget* findCube()
{
    for (auto* widget : QApplication::allWidgets()) {
        if (auto* cube = qobject_cast<CubeWidget*>(widget)) {
            return cube;
        }
    }
    return nullptr;
}

void run(const RuntimeAgentHost* host)
{
    if (host == nullptr || host->abi_version != RUNTIME_AGENT_ABI) {
        return;
    }
    CubeWidget* cube = findCube();
    if (cube == nullptr || QOpenGLContext::currentContext() == nullptr) {
        host->fail(host->invocation_context,
                   "the cube's OpenGL context is not current; run this module with executor=render");
        return;
    }
    const QJsonObject request =
        QJsonDocument::fromJson(QByteArray(host->request_json(host->invocation_context))).object();
    const int offsetFloats = request.value(QStringLiteral("offsetFloats")).toInt(0);
    const int lengthFloats = request.value(QStringLiteral("lengthFloats")).toInt(cubeVertexFloats);
    if (offsetFloats < 0 || lengthFloats <= 0 || offsetFloats + lengthFloats > cubeVertexFloats) {
        host->fail(host->invocation_context, "the region must lie inside the widget's mesh");
        return;
    }
    const auto bytes = lengthFloats * static_cast<std::int64_t>(sizeof(float));
    std::vector<float> originals(static_cast<std::size_t>(lengthFloats));
    const QByteArray key = cube_mesh::regionKey(offsetFloats, lengthFloats);
    if (host->stash_get(host->agent_context, key.constData(), originals.data(), bytes) != bytes) {
        host->fail(host->invocation_context,
                   QByteArray("the stash does not hold the originals of " + key
                              + "; install a replacement of that region first").constData());
        return;
    }
    cube->m_vertexBuffer.bind();
    cube->m_vertexBuffer.write(offsetFloats * static_cast<int>(sizeof(float)), originals.data(),
                               static_cast<int>(bytes));
    cube->m_vertexBuffer.release();
    cube->update();
    host->complete_json(host->invocation_context,
                        QByteArray("{\"wroteBytes\":" + QByteArray::number(bytes) + "}").constData());
}

const RuntimeAgentSnippet descriptor{
    RUNTIME_AGENT_ABI,
    sizeof(RuntimeAgentSnippet),
    "write the cube's original vertices back from the stash",
    &run,
    nullptr,
    "render",
};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init()
{
    return &descriptor;
}
