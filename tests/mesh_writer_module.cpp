// This module writes the cube's original vertices back into the widget's vertex
// buffer while a whole-mesh replacement is installed. Every such replacement
// saves the originals in the host's stash under cube.vertexBuffer/0+<floats>
// (snippets/cube_mesh.h), and this module copies that entry into the buffer.
// It ends the replacement's displacement the way the widget's own
// initializeGL() does when the widget's context is created again, so
// tests/test_patch_activation.py can check what a replacement does with its
// claim when it is released after such a write.
//
// It runs under the render executor, declared in its descriptor, where the
// widget's OpenGL context is current. It answers {"wroteBytes": <size of the
// buffer>} and installs nothing, so it does not declare a release.

#include "agent/agent_abi.h"
#include "cube_mesh.h"
#include "cube_widget.h"

#include <QApplication>
#include <QByteArray>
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
    const auto bytes = cubeVertexFloats * static_cast<std::int64_t>(sizeof(float));
    std::vector<float> originals(cubeVertexFloats);
    const QByteArray key = cube_mesh::regionKey(0, cubeVertexFloats);
    if (host->stash_get(host->agent_context, key.constData(), originals.data(), bytes) != bytes) {
        host->fail(host->invocation_context,
                   "the stash does not hold the originals of the whole mesh; install a whole-mesh "
                   "replacement first");
        return;
    }
    cube->m_vertexBuffer.bind();
    cube->m_vertexBuffer.write(0, originals.data(), static_cast<int>(bytes));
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
