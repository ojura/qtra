// Turns each side of the cube into a stuffed pillow panel, in the live process.
//
// Like the Catmull-Clark snippet, this snippet replaces the geometry instead
// of deforming it: paintGL() draws with glDrawArrays(GL_TRIANGLES, 0, 36), and
// the vertex count is compiled into that call, so a denser mesh does not fit
// through the widget's own buffer without replacing paintGL(). The 36 original
// vertices are saved, overwritten with zeros so that the draw rasterizes only
// degenerate triangles, and put back on restore.
//
// Each of the six panels is a grid over (u, v) in [-1, 1]^2, displaced by three
// terms:
//
//   rounding  blends the cube point toward the unit sphere, so the box edges
//             become soft folds instead of knife edges;
//   tuck      pulls the eight corners inward, the way fabric gathers where
//             three panels are sewn together;
//   bulge     lifts the panel along its own normal, strongest at the centre and
//             exactly zero at the border.
//
// Rounding and tuck are functions of the cube point alone and are symmetric
// under the cube's own symmetries, and the bulge vanishes at the border, so two
// panels sharing a seam evaluate to the same curve there and the surface stays
// closed. Their normals differ, and that makes the seam look like a crease.
//
// Loading the snippet also adds a checkable "Pillow mode" entry to the Cube
// menu, so the effect can be switched on and off from the GUI as well as
// through the agent's socket.
//
// A request with any of {"puff", "roundness", "tuck", "resolution", "seam",
// "stitches", "fabric"} builds the pillow, or rebuilds it with those values;
// {"toggle": true} switches it, and {"restore": true} puts the original cube
// back.

#include "agent/agent_abi.h"
#include "cube_widget.h"
#include "cube_mesh.h"
#include "scene_toggle.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalBlocker>
#include <QMatrix4x4>
#include <QMetaObject>
#include <QOpenGLBuffer>
#include <QOpenGLContext>
#include <QOpenGLFunctions_3_3_Core>
#include <QOpenGLShaderProgram>
#include <QOpenGLVersionFunctionsFactory>
#include <QOpenGLVertexArrayObject>
#include <QVector3D>

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

namespace {

constexpr float halfPi = 1.57079632679489662F;
constexpr int floatsPerVertex = 11; // position, normal, colour, panel (u, v)

constexpr auto pillowVertexShader = R"glsl(
#version 330 core
layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec3 inColor;
layout(location = 3) in vec2 inPanel;

uniform mat4 mvp;
uniform mat4 model;
uniform mat3 normalMatrix;

out vec3 shadingNormal;
out vec3 worldPosition;
out vec3 panelColor;
out vec2 panelUv;

void main()
{
    shadingNormal = normalMatrix * inNormal;
    worldPosition = vec3(model * vec4(inPosition, 1.0));
    panelColor = inColor;
    panelUv = inPanel;
    gl_Position = mvp * vec4(inPosition, 1.0);
}
)glsl";

// The widget's own shader is unlit. That looks fine on a cube but does not
// show the form of a curved surface. The light direction matches the other
// scene snippets, so all of them are lit from the same side.
constexpr auto pillowFragmentShader = R"glsl(
#version 330 core
in vec3 shadingNormal;
in vec3 worldPosition;
in vec3 panelColor;
in vec2 panelUv;

uniform vec3 tint;
uniform vec3 cameraPosition;
uniform float seamWidth;
uniform float stitchCount;
uniform float fabric;

out vec4 fragmentColor;

void main()
{
    vec3 normal = normalize(shadingNormal);
    vec3 lightDirection = normalize(vec3(0.45, 0.8, 0.6));
    vec3 viewDirection = normalize(cameraPosition - worldPosition);

    // Cloth scatters light under its own surface, so the terminator is soft and
    // the far side never reaches black. A plain Lambert term looks like plastic
    // here.
    float wrapped = dot(normal, lightDirection) * 0.5 + 0.5;
    float diffuse = pow(wrapped, 1.7);
    vec3 halfway = normalize(lightDirection + viewDirection);
    float sheen = pow(max(dot(halfway, normal), 0.0), 12.0) * 0.10;

    // fabric fades the six saturated face colours toward a linen tone.
    float luminance = dot(panelColor, vec3(0.299, 0.587, 0.114));
    vec3 cloth = mix(panelColor, mix(vec3(luminance), vec3(0.86, 0.83, 0.76), 0.35), fabric);
    vec3 shaded = cloth * (0.30 + 0.70 * diffuse) + vec3(sheen);

    // edge is 0 at the sewn border of the panel and 1 at its centre.
    float edge = 1.0 - max(abs(panelUv.x), abs(panelUv.y));

    // Stuffing cannot reach the border, so the cloth there stays slack, sits in
    // shadow from the neighbouring panel, and loses the bulge that faces the
    // light. One wide falloff covers all of that.
    shaded *= 1.0 - 0.30 * (1.0 - smoothstep(0.0, 0.22, edge));

    // The seam itself: a tight fold of the same cloth, not a black gap.
    float fold = 1.0 - smoothstep(seamWidth * 0.55, seamWidth, edge);
    shaded = mix(shaded, cloth * 0.32 * (0.40 + 0.60 * diffuse), fold);

    // Stitching, a dashed thread running parallel to the seam and a little way
    // inside the panel, where it is against cloth instead of inside the fold.
    if (stitchCount > 0.0) {
        float along = abs(panelUv.x) > abs(panelUv.y) ? panelUv.y : panelUv.x;
        float dash = fract(along * stitchCount * 0.5 + 0.25);
        float thread = smoothstep(0.30, 0.36, dash) * (1.0 - smoothstep(0.70, 0.76, dash));
        float line = 1.0 - smoothstep(seamWidth * 0.35, seamWidth * 0.75,
                                      abs(edge - seamWidth * 2.0));
        vec3 threadColor = vec3(0.96, 0.94, 0.88) * (0.30 + 0.70 * diffuse);
        shaded = mix(shaded, threadColor, thread * line * 0.9);
    }

    fragmentColor = vec4(clamp(shaded * tint, 0.0, 1.0), 1.0);
}
)glsl";

// The defaults keep the cube recognizable as a cube. With puff much larger
// than the corner radius, the panels reach as far from the centre as the
// corners do, and the silhouette turns into a ball.
struct Shape {
    float puff = 0.19F;
    float roundness = 0.10F;
    float tuck = 0.12F;
    float seamWidth = 0.045F;
    float stitchCount = 18.0F;
    float fabric = 0.0F;
    int resolution = 56;
};

// A pillow is flatter across the middle of a panel than a cosine dome and
// turns into the seam more sharply; an exponent below one gives the profile
// that form.
constexpr float bulgeFlatness = 0.8F;
// |x * y * z| is 0 at a panel centre and along every edge midline, and 1 only
// at a corner. Raising it to this power concentrates the gather into the
// corners themselves.
constexpr float tuckSharpness = 1.6F;

struct Panel {
    QVector3D normal;
    QVector3D tangent;
    QVector3D bitangent;
    QVector3D color;
};

// tangent x bitangent == normal on every panel, so a grid quad wound
// (u, v) -> (u+1, v) -> (u+1, v+1) -> (u, v+1) faces outward and is kept by the
// widget's GL_BACK culling. The colours are the widget's own six, in the
// widget's order.
const std::array<Panel, 6> panels{
    Panel{{0, 0, 1}, {1, 0, 0}, {0, 1, 0}, {1, 0, 0}},   // front, +z
    Panel{{0, 0, -1}, {-1, 0, 0}, {0, 1, 0}, {0, 1, 1}}, // back, -z
    Panel{{-1, 0, 0}, {0, 0, 1}, {0, 1, 0}, {0, 1, 0}},  // left, -x
    Panel{{1, 0, 0}, {0, 0, -1}, {0, 1, 0}, {1, 0, 1}},  // right, +x
    Panel{{0, 1, 0}, {1, 0, 0}, {0, 0, -1}, {1, 1, 0}},  // top, +y
    Panel{{0, -1, 0}, {1, 0, 0}, {0, 0, 1}, {0, 0, 1}},  // bottom, -y
};

struct PillowState {
    // The GL objects below exist only in this context, so a frame drawn by
    // another context must be left alone.
    QOpenGLContext* owner = nullptr;
    QOpenGLShaderProgram program;
    QOpenGLBuffer vertexBuffer{QOpenGLBuffer::VertexBuffer};
    QOpenGLBuffer indexBuffer{QOpenGLBuffer::IndexBuffer};
    QOpenGLVertexArrayObject vertexArray;
    QOpenGLFunctions_3_3_Core* gl = nullptr;
    Shape shape;
    int indexCount = 0;
    int triangleCount = 0;
    int pointCount = 0;
    std::vector<float> savedCubeVertices;
    QByteArray stashKey;
    QByteArray claimKey;
};

PillowState* pillow = nullptr;
QMetaObject::Connection drawConnection;
// What the last release did with the widget's vertices, for the reply to
// a restore request.
QString lastRemovalNote;
QAction* toggleAction = nullptr;

// The shape survives an off/on cycle, so switching the effect back on from
// the menu brings the panels back as they were last tuned, without resetting
// them.
Shape rememberedShape;

QVector3D pillowPoint(const Panel& panel, const float u, const float v, const Shape& shape)
{
    const QVector3D cubePoint = panel.normal + panel.tangent * u + panel.bitangent * v;

    QVector3D point = cubePoint * (1.0F - shape.roundness)
        + cubePoint.normalized() * shape.roundness;

    const float cornerness =
        std::abs(cubePoint.x() * cubePoint.y() * cubePoint.z());
    point *= 1.0F - shape.tuck * std::pow(cornerness, tuckSharpness);

    const float acrossU = std::cos(halfPi * u);
    const float acrossV = std::cos(halfPi * v);
    point += panel.normal * (shape.puff * std::pow(acrossU * acrossV, bulgeFlatness));

    return point;
}

// Returns the normal from finite differences of the same function, with the
// sample points clamped to the panel. At a border the difference becomes
// one-sided, and the one-sided difference measures how steeply the surface
// turns into the seam.
QVector3D pillowNormal(const Panel& panel, const float u, const float v, const Shape& shape)
{
    constexpr float step = 1.0F / 512.0F;
    const float uLow = std::max(u - step, -1.0F);
    const float uHigh = std::min(u + step, 1.0F);
    const float vLow = std::max(v - step, -1.0F);
    const float vHigh = std::min(v + step, 1.0F);

    const QVector3D alongU =
        (pillowPoint(panel, uHigh, v, shape) - pillowPoint(panel, uLow, v, shape))
        / (uHigh - uLow);
    const QVector3D alongV =
        (pillowPoint(panel, u, vHigh, shape) - pillowPoint(panel, u, vLow, shape))
        / (vHigh - vLow);

    const QVector3D normal = QVector3D::crossProduct(alongU, alongV);
    return normal.isNull() ? panel.normal : normal.normalized();
}

// Each vertex interleaves a position, a normal, a colour and the panel
// coordinates. Each panel keeps its own vertices even where they coincide with
// a neighbour's, so the seam gets two normals and shades as a crease, not as a
// smooth roll.
void buildPillow(const Shape& shape,
                 std::vector<float>& vertices,
                 std::vector<unsigned int>& indices)
{
    const int cells = shape.resolution;
    const int side = cells + 1;
    const auto step = 2.0F / static_cast<float>(cells);

    vertices.reserve(panels.size() * static_cast<std::size_t>(side) * side * floatsPerVertex);
    indices.reserve(panels.size() * static_cast<std::size_t>(cells) * cells * 6);

    for (const Panel& panel : panels) {
        const auto base = static_cast<unsigned int>(vertices.size() / floatsPerVertex);
        for (int j = 0; j < side; ++j) {
            const float v = -1.0F + step * static_cast<float>(j);
            for (int i = 0; i < side; ++i) {
                const float u = -1.0F + step * static_cast<float>(i);
                const QVector3D point = pillowPoint(panel, u, v, shape);
                const QVector3D normal = pillowNormal(panel, u, v, shape);
                vertices.insert(vertices.end(), {
                    point.x(), point.y(), point.z(),
                    normal.x(), normal.y(), normal.z(),
                    panel.color.x(), panel.color.y(), panel.color.z(),
                    u, v,
                });
            }
        }
        for (int j = 0; j < cells; ++j) {
            for (int i = 0; i < cells; ++i) {
                const auto corner = base + static_cast<unsigned int>(j * side + i);
                const auto right = corner + 1;
                const auto diagonal = corner + static_cast<unsigned int>(side) + 1;
                const auto above = corner + static_cast<unsigned int>(side);
                indices.insert(indices.end(),
                               {corner, right, diagonal, corner, diagonal, above});
            }
        }
    }
}

void uploadShape(PillowState* state, const Shape& shape)
{
    std::vector<float> vertices;
    std::vector<unsigned int> indices;
    buildPillow(shape, vertices, indices);

    state->vertexArray.bind();

    state->vertexBuffer.bind();
    state->vertexBuffer.allocate(vertices.data(),
                                 static_cast<int>(vertices.size() * sizeof(float)));
    state->indexBuffer.bind();
    state->indexBuffer.allocate(indices.data(),
                                static_cast<int>(indices.size() * sizeof(unsigned int)));

    state->program.bind();
    constexpr int stride = floatsPerVertex * sizeof(float);
    state->program.enableAttributeArray(0);
    state->program.setAttributeBuffer(0, GL_FLOAT, 0, 3, stride);
    state->program.enableAttributeArray(1);
    state->program.setAttributeBuffer(1, GL_FLOAT, 3 * sizeof(float), 3, stride);
    state->program.enableAttributeArray(2);
    state->program.setAttributeBuffer(2, GL_FLOAT, 6 * sizeof(float), 3, stride);
    state->program.enableAttributeArray(3);
    state->program.setAttributeBuffer(3, GL_FLOAT, 9 * sizeof(float), 2, stride);
    state->program.release();

    state->vertexArray.release();
    state->vertexBuffer.release();

    state->shape = shape;
    state->indexCount = static_cast<int>(indices.size());
    state->triangleCount = state->indexCount / 3;
    state->pointCount = static_cast<int>(vertices.size() / floatsPerVertex);
}

void drawPillowCube(const CubeWidget* cube)
{
    if (pillow == nullptr || pillow->gl == nullptr
        || QOpenGLContext::currentContext() != pillow->owner) {
        return;
    }

    QMatrix4x4 model;
    model.rotate(cube->m_angleDegrees, QVector3D(cubeSpinAxis[0], cubeSpinAxis[1], cubeSpinAxis[2]));
    model.scale(cube->m_scale);

    QMatrix4x4 view;
    view.translate(0.0F, 0.0F, -cubeViewDistance);

    // paintGL() has already restored GL_FILL by the time frameRendered() is
    // emitted, so the wireframe state has to be reapplied here.
    if (cube->m_wireframe) {
        pillow->gl->glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
    }

    pillow->program.bind();
    pillow->program.setUniformValue("mvp", cube->m_projection * view * model);
    pillow->program.setUniformValue("model", model);
    pillow->program.setUniformValue("normalMatrix", model.normalMatrix());
    pillow->program.setUniformValue("tint", cube->m_tint);
    pillow->program.setUniformValue("cameraPosition", QVector3D(0.0F, 0.0F, cubeViewDistance));
    pillow->program.setUniformValue("seamWidth", pillow->shape.seamWidth);
    pillow->program.setUniformValue("stitchCount", pillow->shape.stitchCount);
    pillow->program.setUniformValue("fabric", pillow->shape.fabric);
    pillow->vertexArray.bind();
    pillow->gl->glDrawElements(GL_TRIANGLES, pillow->indexCount, GL_UNSIGNED_INT, nullptr);
    pillow->vertexArray.release();
    pillow->program.release();

    if (cube->m_wireframe) {
        pillow->gl->glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
    }
}

Shape readShape(const QJsonObject& request, const Shape& current)
{
    const auto number = [&request](const QString& key, const float fallback,
                                   const float low, const float high) {
        return std::clamp(static_cast<float>(request.value(key).toDouble(fallback)), low, high);
    };

    Shape shape;
    shape.puff = number(QStringLiteral("puff"), current.puff, 0.0F, 0.8F);
    shape.roundness = number(QStringLiteral("roundness"), current.roundness, 0.0F, 1.0F);
    shape.tuck = number(QStringLiteral("tuck"), current.tuck, 0.0F, 0.5F);
    shape.seamWidth = number(QStringLiteral("seam"), current.seamWidth, 0.0F, 0.3F);
    shape.stitchCount = number(QStringLiteral("stitches"), current.stitchCount, 0.0F, 64.0F);
    shape.fabric = number(QStringLiteral("fabric"), current.fabric, 0.0F, 1.0F);
    shape.resolution = std::clamp(
        request.value(QStringLiteral("resolution")).toInt(current.resolution), 4, 160);
    return shape;
}

QJsonObject describe(const PillowState* state)
{
    return QJsonObject{
        {QStringLiteral("puff"), state->shape.puff},
        {QStringLiteral("roundness"), state->shape.roundness},
        {QStringLiteral("tuck"), state->shape.tuck},
        {QStringLiteral("seam"), state->shape.seamWidth},
        {QStringLiteral("stitches"), state->shape.stitchCount},
        {QStringLiteral("fabric"), state->shape.fabric},
        {QStringLiteral("resolution"), state->shape.resolution},
        {QStringLiteral("triangles"), state->triangleCount},
        {QStringLiteral("points"), state->pointCount},
    };
}

// The widget's OpenGL context must be current.
bool installPillow(CubeWidget* cube, const RuntimeAgentHost* host, QString& error)
{
    // The install does not switch other snippets off first. Whether this
    // region is already taken is a question about the records, asked below,
    // and the records answer it for any module, including modules unknown to
    // this snippet. Referring to the other mesh replacements by their menu
    // actions would make every snippet know every other one, so the number of
    // references would grow as the square of the number of snippets, and a
    // snippet written later would still be missed.

    auto* state = new PillowState();
    state->owner = QOpenGLContext::currentContext();
    state->gl = QOpenGLVersionFunctionsFactory::get<QOpenGLFunctions_3_3_Core>(state->owner);
    if (state->gl == nullptr) {
        delete state;
        error = QStringLiteral("this context does not have an OpenGL 3.3 core function table");
        return false;
    }
    state->gl->initializeOpenGLFunctions();

    if (!state->program.addShaderFromSourceCode(QOpenGLShader::Vertex, pillowVertexShader)
        || !state->program.addShaderFromSourceCode(QOpenGLShader::Fragment, pillowFragmentShader)
        || !state->program.link()) {
        error = state->program.log();
        delete state;
        return false;
    }

    state->vertexArray.create();
    state->vertexBuffer.create();
    state->indexBuffer.create();
    uploadShape(state, rememberedShape);

    // Keep a copy of the widget's own vertices so the original cube can come
    // back, then collapse them to a point: paintGL()'s 36-vertex draw then
    // produces only degenerate triangles, and the pillow takes the cube's
    // place in the frame.
    state->savedCubeVertices.resize(cubeVertexFloats);
    cube->m_vertexBuffer.bind();
    const bool readBack = cube->m_vertexBuffer.read(
        0, state->savedCubeVertices.data(), cubeVertexFloats * static_cast<int>(sizeof(float)));
    // When the buffer could not be read, refuse: overwriting it without a copy
    // would lose the originals. The check for a buffer that is already
    // collapsed follows below.
    if (!readBack) {
        cube->m_vertexBuffer.release();
        state->vertexArray.destroy();
        state->vertexBuffer.destroy();
        state->indexBuffer.destroy();
        delete state;
        error = QStringLiteral("could not read the widget's vertex buffer; refusing to "
                               "overwrite it");
        return false;
    }

    // Ask the records and not the vertex values. This replacement covers the
    // whole mesh, so it overlaps every other displacement, including a
    // single-face one, and a check of the buffer would notice that one only by
    // inspecting it at exactly the right granularity.
    cube_mesh::Claim claim;
    if (cube_mesh::overlappingClaim(host, 0, cubeVertexFloats, claim)) {
        cube->m_vertexBuffer.release();
        state->vertexArray.destroy();
        state->vertexBuffer.destroy();
        state->indexBuffer.destroy();
        delete state;
        error = QStringLiteral("floats %1..%2 of the widget's mesh are already displaced by "
                               "\"%3\"; saving the values written by that module as the originals would lose the real originals")
                    .arg(claim.offsetFloats)
                    .arg(claim.offsetFloats + claim.lengthFloats)
                    .arg(claim.owner);
        return false;
    }


    // This check backs up the claim query and answers a different question.
    // The claim tells who owns the region, and the values tell whether it is
    // displaced right now. The install needs both, because a claim can be
    // absent while the region is still collapsed: a release that could not
    // recover the originals leaves exactly that state, and saving those zeros
    // as the originals would lose the face for good.
    if (cube_mesh::anyFaceCollapsed(state->savedCubeVertices)) {
        cube->m_vertexBuffer.release();
        state->vertexArray.destroy();
        state->vertexBuffer.destroy();
        state->indexBuffer.destroy();
        delete state;
        error = QStringLiteral("the region is still collapsed although it is unclaimed, "
                               "so its original vertices are already lost; saving these "
                               "zeros would record the loss as the originals");
        return false;
    }
    // Record the bytes and the claim: the originals, so that code written later
    // can put them back, and a claim that exists only while this displacement
    // does.
    state->stashKey = cube_mesh::regionKey(0, cubeVertexFloats);
    state->claimKey = cube_mesh::claimKey(0, cubeVertexFloats);
    // When the host refuses the deposit, the install is refused too;
    // jack_in_the_box.cpp explains why going on would leave a record of a
    // displacement that never happened.
    if (host->stash_put(host->agent_context, state->stashKey.constData(),
                        state->savedCubeVertices.data(),
                        cubeVertexFloats * static_cast<std::int64_t>(sizeof(float)), 1) < 0) {
        cube->m_vertexBuffer.release();
        state->vertexArray.destroy();
        state->vertexBuffer.destroy();
        state->indexBuffer.destroy();
        error = QStringLiteral("the originals for this region could not be recorded: %1 "
                               "belongs to another snippet. The region is unclaimed, so "
                               "that entry describes a displacement no longer in effect, and "
                               "the driver may remove it with stash.drop; this module does not "
                               "make that judgement on its own")
                    .arg(QString::fromUtf8(state->stashKey));
        delete state;
        return false;
    }
    const char marker = 1;
    host->stash_put(host->agent_context, state->claimKey.constData(), &marker, 1, 1);
    const std::vector<float> collapsed(cubeVertexFloats, 0.0F);
    cube->m_vertexBuffer.write(
        0, collapsed.data(), cubeVertexFloats * static_cast<int>(sizeof(float)));
    cube->m_vertexBuffer.release();

    pillow = state;
    drawConnection = QObject::connect(
        cube, &CubeWidget::frameRendered, cube,
        [cube](qulonglong, float) { drawPillowCube(cube); },
        Qt::DirectConnection);
    cube->update();
    return true;
}

// The widget's OpenGL context must be current.
void removePillow(CubeWidget* cube, const RuntimeAgentHost* host)
{
    QObject::disconnect(drawConnection);

    // Write the originals back only onto this module's own displacement. If
    // the buffer no longer holds the zeros written by this module, something
    // else has changed it since, and writing the saved copy back would revert
    // that change instead of undoing this module's.
    std::vector<float> current(cubeVertexFloats);
    cube->m_vertexBuffer.bind();
    const bool readBack = cube->m_vertexBuffer.read(
        0, current.data(), cubeVertexFloats * static_cast<int>(sizeof(float)));
    const bool stillOurs = readBack && cube_mesh::anyFaceCollapsed(current);
    if (stillOurs) {
        cube->m_vertexBuffer.write(0,
                                   pillow->savedCubeVertices.data(),
                                   cubeVertexFloats * static_cast<int>(sizeof(float)));
    }
    cube->m_vertexBuffer.release();

    // Whether the claim is dropped depends on the read-back. When the buffer
    // held this module's zeros, the originals are now written back, and when it
    // held other values, something else has changed the region since. Either
    // way the displacement made by this module is over, and the claim is
    // dropped. When the buffer could not be read back, the module cannot tell
    // whether the region still holds its zeros, so it keeps the claim, as
    // cube_mesh.h describes; the originals stay in the stash under
    // pillow->stashKey for a repair.
    if (readBack) {
        host->stash_drop(host->agent_context, pillow->claimKey.constData());
        lastRemovalNote = stillOurs
            ? QStringLiteral("the widget's original 36 vertices are back")
            : QStringLiteral("the widget's vertices were left alone: they no longer hold the "
                             "zeros written by this module, so another writer has changed them");
    } else {
        lastRemovalNote = QStringLiteral("the widget's vertex buffer could not be read back, so its "
                                         "original vertices were not written back and the "
                                         "claim on the buffer is kept; the originals are in "
                                         "the stash under ")
            + QString::fromUtf8(pillow->stashKey);
        host->log(host->agent_context, RUNTIME_AGENT_LOG_WARNING, lastRemovalNote.toUtf8().constData());
    }

    pillow->vertexArray.destroy();
    pillow->vertexBuffer.destroy();
    pillow->indexBuffer.destroy();
    delete pillow;
    pillow = nullptr;
    cube->update();
}

void syncToggleAction()
{
    if (toggleAction != nullptr) {
        const QSignalBlocker blocker(toggleAction);
        toggleAction->setChecked(pillow != nullptr);
    }
}

// Returns false only when an install was asked for and failed.
bool setPillowEnabled(CubeWidget* cube, const bool enabled,
                      const RuntimeAgentHost* host, QString& error)
{
    if (enabled == (pillow != nullptr)) {
        return true;
    }
    bool installed = true;
    if (enabled) {
        installed = installPillow(cube, host, error);
    } else {
        removePillow(cube, host);
    }
    syncToggleAction();
    return installed;
}

void ensureToggleAction(CubeWidget* cube, const RuntimeAgentHost* host)
{
    if (toggleAction != nullptr) {
        return;
    }
    RuntimeAgentHost menuHost = *host;
    menuHost.invocation_context = nullptr;

    toggleAction = scene_toggle::install(
        cube,
        QStringLiteral("actionPillowMode"),
        QStringLiteral("P&illow mode"),
        QStringLiteral("Ctrl+Shift+P"),
        [cube, menuHost](const bool enabled) {
            QString ignored;
            // A menu click arrives on the GUI thread without a current
            // context, so the change waits for a frame. A caller that toggles
            // the entry with the cube's context current, such as code in a
            // render callback, gets the change at once, so a removal has
            // finished before that caller reads the vertices.
            if (scene_toggle::ownContextIsCurrent(cube)) {
                if (!setPillowEnabled(cube, enabled, &menuHost, ignored)) {
                    // Without the log entry, a refused install would only show
                    // as a checkbox snapping back, and the reason would be lost.
                    menuHost.log(menuHost.agent_context, RUNTIME_AGENT_LOG_WARNING,
                                 ignored.toLocal8Bit().constData());
                }
                return;
            }
            cube->enqueueRenderCallback([cube, enabled, menuHost] {
                QString deferred;
                if (!setPillowEnabled(cube, enabled, &menuHost, deferred)) {
                    menuHost.log(menuHost.agent_context, RUNTIME_AGENT_LOG_WARNING,
                                 deferred.toLocal8Bit().constData());
                }
            });
        });
    syncToggleAction();
}

// release() undoes whatever run() installed. The descriptor declares it, so a
// caller can ask whether this module can be released and get an answer,
// instead of sending a request and hoping that something acted on it.
//
// Destroying the GL objects needs this widget's context current. The render
// executor runs release() inside the cube's paint, where the context is
// current (ownContextIsCurrent in scene_toggle.h tells when it is). Deferring
// the work to the next frame would report completion before the scene is
// back, and a handover ordered after that completion would hand the next
// generation state still owned by this one. So release() refuses when the
// context is not current, and it does not defer.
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
    if (pillow == nullptr) {
        host->complete_json(host->invocation_context,
                            "{\"removed\":false,\"note\":\"the module was not installed\"}");
        return;
    }
    if (!scene_toggle::ownContextIsCurrent(cube)) {
        host->fail(host->invocation_context,
                   "the widget's OpenGL context is not current; release this module with "
                   "executor=render so the scene is back before this reports completion");
        return;
    }

    QString error;
    setPillowEnabled(cube, false, host, error);
    host->complete_json(host->invocation_context, "{\"removed\":true}");
}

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
    QOpenGLContext* context = QOpenGLContext::currentContext();
    if (context == nullptr) {
        host->fail(host->invocation_context,
                   "there is no current OpenGL context; use executor=render");
        return;
    }

    const QJsonObject request =
        QJsonDocument::fromJson(QByteArray(host->request_json(host->invocation_context))).object();
    ensureToggleAction(cube, host);

    const auto complete = [host](QJsonObject result) {
        result.insert(QStringLiteral("menuToggle"), toggleAction != nullptr);
        host->complete_json(host->invocation_context,
                            QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
    };

    // restore always removes the pillow, and toggle switches it to the other
    // state.
    const bool takeOff = request.value(QStringLiteral("restore")).toBool()
        || (request.value(QStringLiteral("toggle")).toBool() && pillow != nullptr);
    if (takeOff) {
        if (pillow == nullptr) {
            complete(QJsonObject{
                {QStringLiteral("restored"), false},
                {QStringLiteral("note"), QStringLiteral("the pillow was not installed")},
            });
            return;
        }
        QString error;
        setPillowEnabled(cube, false, host, error);
        complete(QJsonObject{
            {QStringLiteral("restored"), true},
            {QStringLiteral("note"), lastRemovalNote},
        });
        return;
    }

    // Parameters missing from the request keep their last values, on a
    // rebuild and across an off/on cycle alike.
    rememberedShape = readShape(request, rememberedShape);

    // When the pillow is already running, rebuild it with the requested
    // changes and keep the hook.
    if (pillow != nullptr) {
        if (rememberedShape.resolution != pillow->shape.resolution
            || rememberedShape.puff != pillow->shape.puff
            || rememberedShape.roundness != pillow->shape.roundness
            || rememberedShape.tuck != pillow->shape.tuck) {
            uploadShape(pillow, rememberedShape);
        } else {
            pillow->shape = rememberedShape; // the rest are uniforms, read every frame
        }
        cube->update();
        QJsonObject result = describe(pillow);
        result.insert(QStringLiteral("rebuilt"), true);
        complete(result);
        return;
    }

    QString error;
    if (!setPillowEnabled(cube, true, host, error)) {
        host->fail(host->invocation_context, error.toLocal8Bit().constData());
        return;
    }

    QJsonObject result = describe(pillow);
    result.insert(QStringLiteral("installed"), true);
    result.insert(QStringLiteral("connectionValid"), static_cast<bool>(drawConnection));
    result.insert(QStringLiteral("originalCubeSuppressed"), true);
    complete(result);
}

const RuntimeAgentSnippet descriptor{
    RUNTIME_AGENT_ABI,
    sizeof(RuntimeAgentSnippet),
    "turn each side of the cube into a stuffed pillow panel",
    &run,
    &release,
};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet*
runtime_agent_snippet_init()
{
    return &descriptor;
}
