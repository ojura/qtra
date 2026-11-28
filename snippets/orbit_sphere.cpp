// Draws a shaded sphere that orbits the cube, installed into the live process.
//
// The shared scene (include/demo/scene.h) draws the sphere in its opaque
// phase, after the host cube and before the translucent actors. The prepare
// pass reads the host's elapsed time once per frame and computes the
// matrices, and the opaque pass draws with them.
//
// Loading the snippet also adds a checkable "Orbiting sphere" entry to the
// Cube menu, so the sphere can be switched on and off from the GUI as well as
// through the agent's socket. {"toggle": true} switches it, and
// {"restore": true} removes it.

#include "agent/agent_abi.h"
#include "cube_widget.h"
#include "demo/scene.h"
#include "agent/module_handover.h"
#include "scene_toggle.h"

#include <QApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalBlocker>
#include <QMatrix4x4>
#include <QObject>
#include <QOpenGLBuffer>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QOpenGLShaderProgram>
#include <QOpenGLVertexArrayObject>
#include <QPointer>
#include <QThread>
#include <QVector3D>

#include <cmath>
#include <vector>

namespace {

constexpr float pi = 3.14159265358979323846F;

constexpr int latitudeBands = 24;
constexpr int longitudeBands = 36;
constexpr float sphereRadius = 0.34F;
constexpr float orbitRadius = 2.85F;
constexpr float orbitDegreesPerSecond = 95.0F;
constexpr float orbitTiltDegrees = 22.0F;

constexpr auto sphereVertexShader = R"glsl(
#version 330 core
layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec3 inNormal;

uniform mat4 mvp;
uniform mat3 normalMatrix;
out vec3 shadingNormal;

void main()
{
    shadingNormal = normalMatrix * inNormal;
    gl_Position = mvp * vec4(inPosition, 1.0);
}
)glsl";

constexpr auto sphereFragmentShader = R"glsl(
#version 330 core
in vec3 shadingNormal;
uniform vec3 baseColor;
out vec4 fragmentColor;

void main()
{
    vec3 lightDirection = normalize(vec3(0.45, 0.8, 0.6));
    float diffuse = max(dot(normalize(shadingNormal), lightDirection), 0.0);
    fragmentColor = vec4(baseColor * (0.22 + 0.78 * diffuse), 1.0);
}
)glsl";

struct OrbitState {
    // Drawing and destroying the GL resources use the context that created
    // them, and this field holds that context.
    QOpenGLContext* owner = nullptr;
    QObject geometryOwner;
    QPointer<scene::Scene> scene;
    QMatrix4x4 mvp;
    QMatrix3x3 normalMatrix;
    QOpenGLShaderProgram program;
    QOpenGLBuffer vertexBuffer{QOpenGLBuffer::VertexBuffer};
    QOpenGLBuffer indexBuffer{QOpenGLBuffer::IndexBuffer};
    QOpenGLVertexArrayObject vertexArray;
    int indexCount = 0;
};

OrbitState* orbit = nullptr;
QAction* toggleAction = nullptr;
int lastVertexCount = 0;

// Each vertex interleaves a position and a normal. On a unit sphere the two
// are equal, and keeping both lets the model matrix scale the sphere
// non-uniformly, because the shader transforms the normal with the normal
// matrix.
void buildSphere(std::vector<float>& vertices, std::vector<unsigned short>& indices)
{
    for (int lat = 0; lat <= latitudeBands; ++lat) {
        const float theta = static_cast<float>(lat) * pi / static_cast<float>(latitudeBands);
        const float sinTheta = std::sin(theta);
        const float cosTheta = std::cos(theta);
        for (int lon = 0; lon <= longitudeBands; ++lon) {
            const float phi =
                static_cast<float>(lon) * 2.0F * pi / static_cast<float>(longitudeBands);
            const float x = std::cos(phi) * sinTheta;
            const float y = cosTheta;
            const float z = std::sin(phi) * sinTheta;
            vertices.insert(vertices.end(), {x, y, z, x, y, z});
        }
    }

    // The triangles wind counter-clockwise as seen from outside, so the
    // widget's GL_BACK culling keeps the outer surface.
    for (int lat = 0; lat < latitudeBands; ++lat) {
        for (int lon = 0; lon < longitudeBands; ++lon) {
            const auto first = static_cast<unsigned short>(lat * (longitudeBands + 1) + lon);
            const auto second = static_cast<unsigned short>(first + longitudeBands + 1);
            indices.insert(indices.end(), {
                first, static_cast<unsigned short>(first + 1), second,
                second, static_cast<unsigned short>(first + 1),
                static_cast<unsigned short>(second + 1),
            });
        }
    }
}

void prepareOrbitingSphere(const CubeWidget* cube, OrbitState& state)
{
    QOpenGLContext* context = QOpenGLContext::currentContext();
    if (context == nullptr || context != state.owner) {
        return;
    }

    QMatrix4x4 model;
    model.rotate(orbitTiltDegrees, QVector3D(0.0F, 0.0F, 1.0F));
    model.rotate(cube->m_elapsedSeconds * orbitDegreesPerSecond, QVector3D(0.0F, 1.0F, 0.0F));
    model.translate(orbitRadius, 0.0F, 0.0F);
    model.scale(sphereRadius);

    QMatrix4x4 view;
    view.translate(0.0F, 0.0F, -cubeViewDistance);

    state.mvp = cube->m_projection * view * model;
    state.normalMatrix = model.normalMatrix();
}

void drawOrbitingSphere(OrbitState& state)
{
    QOpenGLContext* context = QOpenGLContext::currentContext();
    if (context == nullptr || context != state.owner) {
        return;
    }

    auto* gl = context->functions();
    gl->glEnable(GL_DEPTH_TEST);
    gl->glDepthFunc(GL_LEQUAL);
    gl->glDepthMask(GL_TRUE);
    gl->glDisable(GL_BLEND);
    gl->glDisable(GL_SCISSOR_TEST);
    gl->glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    state.program.bind();
    state.program.setUniformValue("mvp", state.mvp);
    state.program.setUniformValue("normalMatrix", state.normalMatrix);
    state.program.setUniformValue("baseColor", QVector3D(1.0F, 0.74F, 0.26F));
    state.vertexArray.bind();
    gl->glDrawElements(GL_TRIANGLES, state.indexCount, GL_UNSIGNED_SHORT, nullptr);
    state.vertexArray.release();
    state.program.release();
}

// The widget's OpenGL context must be current.
bool installSphere(CubeWidget* cube, QString& error)
{
    auto* state = new OrbitState();
    state->owner = QOpenGLContext::currentContext();
    if (!state->program.addShaderFromSourceCode(QOpenGLShader::Vertex, sphereVertexShader)
        || !state->program.addShaderFromSourceCode(QOpenGLShader::Fragment, sphereFragmentShader)
        || !state->program.link()) {
        error = state->program.log();
        delete state;
        return false;
    }

    std::vector<float> vertices;
    std::vector<unsigned short> indices;
    buildSphere(vertices, indices);
    state->indexCount = static_cast<int>(indices.size());
    lastVertexCount = static_cast<int>(vertices.size() / 6);

    state->vertexArray.create();
    state->vertexArray.bind();

    state->vertexBuffer.create();
    state->vertexBuffer.bind();
    state->vertexBuffer.setUsagePattern(QOpenGLBuffer::StaticDraw);
    state->vertexBuffer.allocate(vertices.data(),
                                 static_cast<int>(vertices.size() * sizeof(float)));

    state->indexBuffer.create();
    state->indexBuffer.bind();
    state->indexBuffer.setUsagePattern(QOpenGLBuffer::StaticDraw);
    state->indexBuffer.allocate(indices.data(),
                                static_cast<int>(indices.size() * sizeof(unsigned short)));

    state->program.bind();
    state->program.enableAttributeArray(0);
    state->program.setAttributeBuffer(0, GL_FLOAT, 0, 3, 6 * sizeof(float));
    state->program.enableAttributeArray(1);
    state->program.setAttributeBuffer(1, GL_FLOAT, 3 * sizeof(float), 3, 6 * sizeof(float));
    state->program.release();

    state->vertexArray.release();
    state->vertexBuffer.release();

    state->scene = scene::Scene::acquire(cube, &state->geometryOwner);
    state->geometryOwner.setObjectName(QStringLiteral("orbitGeometry"));
    scene::GeometryPasses passes;
    passes.prepare = [cube, state] { prepareOrbitingSphere(cube, *state); };
    passes.opaque = [state] { drawOrbitingSphere(*state); };
    state->scene->addGeometryOwner(&state->geometryOwner, std::move(passes));
    orbit = state;
    cube->update();
    return true;
}

// The widget's OpenGL context must be current.
void removeSphere(CubeWidget* cube)
{
    if (orbit->scene) orbit->scene->removeOwner(&orbit->geometryOwner);
    orbit->vertexArray.destroy();
    orbit->vertexBuffer.destroy();
    orbit->indexBuffer.destroy();
    delete orbit;
    orbit = nullptr;
    cube->update();
}

// Whether this generation has taken over the state handed over by the
// previous one and come up. Until then the generation does not write its
// handover entry, so the entry written by the previous generation stays as it
// was.
bool cameUp = false;
// Keeps the handover entry up to date (module_handover.h).
module_handover::Keeper keeper;
QJsonObject handover();

void syncToggleAction()
{
    if (toggleAction != nullptr) {
        const QSignalBlocker blocker(toggleAction);
        toggleAction->setChecked(orbit != nullptr);
    }
    if (cameUp) keeper.write(handover());
}

// Returns false only when an install was asked for and failed.
bool setSphereEnabled(CubeWidget* cube, const bool enabled, QString& error)
{
    if (enabled == (orbit != nullptr)) {
        return true;
    }
    bool installed = true;
    if (enabled) {
        installed = installSphere(cube, error);
    } else {
        removeSphere(cube);
    }
    syncToggleAction();
    return installed;
}

void ensureToggleAction(CubeWidget* cube)
{
    if (toggleAction != nullptr) {
        return;
    }
    toggleAction = scene_toggle::install(
        cube,
        QStringLiteral("actionOrbitSphere"),
        QStringLiteral("&Orbiting sphere"),
        QStringLiteral("Ctrl+Shift+O"),
        [cube](const bool enabled) {
            // The menu runs on the GUI thread without a current context, and
            // installing and removing both need one, so the work is queued for
            // the next frame. When the cube's own context is already current,
            // the change runs at once.
            if (scene_toggle::ownContextIsCurrent(cube)) {
                QString ignored;
                setSphereEnabled(cube, enabled, ignored);
                return;
            }
            cube->enqueueRenderCallback([cube, enabled] {
                QString deferred;
                setSphereEnabled(cube, enabled, deferred);
            });
        });
    syncToggleAction();
}

// release() runs synchronously with the cube's own OpenGL context current, so
// it completes after the geometry owner is removed from the scene and the GL
// resources are destroyed.
constexpr const char* descriptorName = "draw a sphere orbiting the cube";

// Returns the fields of a run request that bring a new generation up in the
// state of this one (module_handover.h).
QJsonObject handover()
{
    return {{QStringLiteral("installed"), orbit != nullptr}};
}

void release(const RuntimeAgentHost* host)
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
    if (orbit == nullptr) {
        if (cameUp) keeper.writeLast(handover());
        module_handover::markReleased(host, descriptorName);
        cameUp = false;
        host->complete_json(host->invocation_context,
                            "{\"removed\":false,\"note\":\"the module was not installed\"}");
        return;
    }
    if (!scene_toggle::ownContextIsCurrent(cube)) {
        host->fail(host->invocation_context,
                   "the cube's OpenGL context is not current in its paint; an earlier call in this frame left "
                   "another context current, so the release did not run");
        return;
    }

    keeper.writeLast(handover());
    QString error;
    setSphereEnabled(cube, false, error);
    module_handover::markReleased(host, descriptorName);
    cameUp = false;
    host->complete_json(host->invocation_context, "{\"removed\":true}");
}

void run(const RuntimeAgentHost* host)
{
    if (host == nullptr || host->abi_version != RUNTIME_AGENT_ABI) {
        return;
    }
    QJsonObject request = module_handover::request(host);
    keeper.attach(host, descriptorName);

    auto* cube = static_cast<CubeWidget*>(
        host->find_qobject(host->agent_context, "cubeView"));
    if (cube == nullptr) {
        host->fail(host->invocation_context, "cubeView was not found");
        return;
    }
    if (!scene_toggle::ownContextIsCurrent(cube)) {
        // The host runs this module in the cube's paint. The cube's context is
        // current there, unless an earlier call in the same frame left another
        // context current.
        host->fail(host->invocation_context,
                   "the cube's OpenGL context is not current in its paint; an earlier call in this frame left "
                   "another context current, and GL work here would reach that one");
        return;
    }

    if (request.value(QStringLiteral("handover")).toBool()) {
        module_handover::complete(host, cameUp ? handover() : module_handover::handed(host, descriptorName));
        return;
    }
    // A generation that comes up uses the state handed over by the previous
    // one as defaults, and the request's own fields override them. When the
    // outgoing generation's sphere was off, the new one only adds the menu
    // entry.
    const bool comingUp = !cameUp;
    if (comingUp) {
        QJsonObject handed = module_handover::handed(host, descriptorName);
        if (handed.contains(QStringLiteral("installed")) && !handed.value(QStringLiteral("installed")).toBool())
            handed.insert(QStringLiteral("restore"), true);
        handed.remove(QStringLiteral("installed"));
        request = module_handover::withHandover(handed, request);
    }
    ensureToggleAction(cube);

    // Every run that completes makes this generation the current one: it
    // marks the generation installed and writes its handover entry.
    const auto complete = [host](QJsonObject result) {
        module_handover::markInstalled(host, descriptorName);
        cameUp = true;
        keeper.write(handover());
        result.insert(QStringLiteral("menuToggle"), toggleAction != nullptr);
        host->complete_json(host->invocation_context,
                            QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
    };

    // restore (or remove) always removes the sphere, and toggle switches it to
    // the other state.
    const bool takeOff = request.value(QStringLiteral("restore")).toBool()
        || request.value(QStringLiteral("remove")).toBool()
        || (request.value(QStringLiteral("toggle")).toBool() && orbit != nullptr);
    if (takeOff) {
        if (orbit == nullptr) {
            complete(QJsonObject{
                {QStringLiteral("removed"), false},
                {QStringLiteral("note"), QStringLiteral("the sphere was not installed")},
            });
            return;
        }
        QString error;
        setSphereEnabled(cube, false, error);
        complete(QJsonObject{{QStringLiteral("removed"), true}});
        return;
    }

    if (orbit != nullptr) {
        complete(QJsonObject{
            {QStringLiteral("installed"), true},
            {QStringLiteral("note"), QStringLiteral("the orbiting sphere was already running")},
        });
        return;
    }

    QString error;
    if (!setSphereEnabled(cube, true, error)) {
        host->fail(host->invocation_context, error.toLocal8Bit().constData());
        return;
    }

    complete(QJsonObject{
        {QStringLiteral("installed"), true},
        {QStringLiteral("connectionValid"), !orbit->scene.isNull()},
        {QStringLiteral("vertices"), lastVertexCount},
        {QStringLiteral("indices"), orbit->indexCount},
        {QStringLiteral("orbitRadius"), orbitRadius},
        {QStringLiteral("sphereRadius"), sphereRadius},
        {QStringLiteral("orbitDegreesPerSecond"), orbitDegreesPerSecond},
    });
}

const RuntimeAgentSnippet descriptor{
    RUNTIME_AGENT_ABI,
    sizeof(RuntimeAgentSnippet),
    descriptorName,
    &run,
    &release,
    "render",
};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet*
runtime_agent_snippet_init()
{
    return &descriptor;
}
