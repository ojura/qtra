// Replaces the cube with its Catmull-Clark subdivision surface, in the live
// process.
//
// paintGL() draws the cube with glDrawArrays(GL_TRIANGLES, 0, 36), and the
// vertex count is compiled into that call, so the subdivided mesh does not fit
// through the widget's own vertex buffer without replacing paintGL(). This
// snippet therefore keeps a copy of the widget's 36 original vertices,
// overwrites them with zeros so that the draw rasterizes only degenerate
// triangles, and draws the subdivided mesh from its own buffers in a
// frameRendered() hook.
//
// Loading the snippet also adds a checkable "Catmull-Clark" entry to the Cube
// menu. The install refuses while another module holds a claim that overlaps
// the mesh, so the mesh replacements exclude each other without referring to
// each other.
//
// A request with {"level": 0..5} builds the surface, or rebuilds it at that
// level; {"toggle": true} switches it, and {"restore": true} puts the original
// cube back.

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
#include <map>
#include <utility>
#include <vector>

namespace {

constexpr int maxLevel = 5;
constexpr int defaultLevel = 2;

constexpr auto subdivisionVertexShader = R"glsl(
#version 330 core
layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec3 inColor;

uniform mat4 mvp;
uniform mat3 normalMatrix;
out vec3 shadingNormal;
out vec3 surfaceColor;

void main()
{
    shadingNormal = normalMatrix * inNormal;
    surfaceColor = inColor;
    gl_Position = mvp * vec4(inPosition, 1.0);
}
)glsl";

// The widget's own shader is unlit. That looks fine on a cube and bad on a
// rounded surface, so this shader adds a diffuse term. The light direction
// matches the orbiting sphere's (orbit_sphere.cpp), so both objects are lit
// from the same side.
constexpr auto subdivisionFragmentShader = R"glsl(
#version 330 core
in vec3 shadingNormal;
in vec3 surfaceColor;
uniform vec3 tint;
out vec4 fragmentColor;

void main()
{
    vec3 lightDirection = normalize(vec3(0.45, 0.8, 0.6));
    float diffuse = max(dot(normalize(shadingNormal), lightDirection), 0.0);
    vec3 shaded = surfaceColor * (0.25 + 0.75 * diffuse);
    fragmentColor = vec4(clamp(shaded * tint, 0.0, 1.0), 1.0);
}
)glsl";

struct Quad {
    std::array<int, 4> corner;
    int color;
};

// Every face is a quad: the control cage is a cube, and Catmull-Clark produces
// quads from any mesh. The code therefore does not need the bookkeeping for
// general n-gons.
struct Mesh {
    std::vector<QVector3D> points;
    std::vector<Quad> faces;
};

struct SubdivisionState {
    // The GL objects below exist only in this context, so a frame drawn by
    // another context must be left alone.
    QOpenGLContext* owner = nullptr;
    QOpenGLShaderProgram program;
    QOpenGLBuffer vertexBuffer{QOpenGLBuffer::VertexBuffer};
    QOpenGLBuffer indexBuffer{QOpenGLBuffer::IndexBuffer};
    QOpenGLVertexArrayObject vertexArray;
    QOpenGLFunctions_3_3_Core* gl = nullptr;
    int indexCount = 0;
    int quadCount = 0;
    int pointCount = 0;
    int level = 0;
    std::vector<float> savedCubeVertices;
    QByteArray stashKey;
    QByteArray claimKey;
};

SubdivisionState* subdivision = nullptr;
QMetaObject::Connection drawConnection;
// What the last release did with the widget's vertices, for the reply to
// a restore request.
QString lastRemovalNote;
QAction* toggleAction = nullptr;

// The level survives an off/on cycle, so switching the surface back on from
// the menu rebuilds it at its last level.
int rememberedLevel = defaultLevel;

// The six face colors of the widget's own cube, in the same order as the
// control cage below.
const std::array<QVector3D, 6> faceColors{
    QVector3D(1.0F, 0.0F, 0.0F), // front, +z
    QVector3D(0.0F, 1.0F, 1.0F), // back, -z
    QVector3D(0.0F, 1.0F, 0.0F), // left, -x
    QVector3D(1.0F, 0.0F, 1.0F), // right, +x
    QVector3D(1.0F, 1.0F, 0.0F), // top, +y
    QVector3D(0.0F, 0.0F, 1.0F), // bottom, -y
};

Mesh controlCage()
{
    Mesh cage;
    cage.points = {
        {-1.0F, -1.0F, -1.0F}, { 1.0F, -1.0F, -1.0F},
        { 1.0F,  1.0F, -1.0F}, {-1.0F,  1.0F, -1.0F},
        {-1.0F, -1.0F,  1.0F}, { 1.0F, -1.0F,  1.0F},
        { 1.0F,  1.0F,  1.0F}, {-1.0F,  1.0F,  1.0F},
    };
    // The faces wind counter-clockwise as seen from outside, so the widget's
    // GL_BACK culling keeps the outer surface.
    cage.faces = {
        {{4, 5, 6, 7}, 0},
        {{1, 0, 3, 2}, 1},
        {{0, 4, 7, 3}, 2},
        {{1, 2, 6, 5}, 3},
        {{3, 7, 6, 2}, 4},
        {{0, 1, 5, 4}, 5},
    };
    return cage;
}

// Performs one Catmull-Clark step on a closed mesh of quads. Every edge here
// has exactly two adjacent faces, so the step does not need a boundary rule.
Mesh subdivide(const Mesh& in)
{
    const int pointCount = static_cast<int>(in.points.size());
    const int faceCount = static_cast<int>(in.faces.size());

    std::vector<QVector3D> facePoints(faceCount);
    for (int f = 0; f < faceCount; ++f) {
        QVector3D sum;
        for (const int corner : in.faces[f].corner) {
            sum += in.points[corner];
        }
        facePoints[f] = sum / 4.0F;
    }

    struct Edge {
        int a = -1;
        int b = -1;
        int faceA = -1;
        int faceB = -1;
    };
    std::vector<Edge> edges;
    std::map<std::pair<int, int>, int> edgeIds;
    const auto edgeId = [&edges, &edgeIds](const int a, const int b) {
        const std::pair<int, int> key{std::min(a, b), std::max(a, b)};
        const auto existing = edgeIds.find(key);
        if (existing != edgeIds.end()) {
            return existing->second;
        }
        const int id = static_cast<int>(edges.size());
        edges.push_back(Edge{key.first, key.second, -1, -1});
        edgeIds.emplace(key, id);
        return id;
    };

    std::vector<std::array<int, 4>> faceEdges(faceCount);
    for (int f = 0; f < faceCount; ++f) {
        for (int c = 0; c < 4; ++c) {
            const int id = edgeId(in.faces[f].corner[c], in.faces[f].corner[(c + 1) % 4]);
            faceEdges[f][c] = id;
            if (edges[id].faceA < 0) {
                edges[id].faceA = f;
            } else {
                edges[id].faceB = f;
            }
        }
    }

    std::vector<QVector3D> edgePoints(edges.size());
    for (std::size_t e = 0; e < edges.size(); ++e) {
        const Edge& edge = edges[e];
        edgePoints[e] = (in.points[edge.a] + in.points[edge.b]
                         + facePoints[edge.faceA] + facePoints[edge.faceB]) / 4.0F;
    }

    // newV = (F + 2R + (n - 3)V) / n, with F the average adjacent face point, R
    // the average adjacent edge midpoint, and n the valence.
    std::vector<QVector3D> facePointSum(pointCount);
    std::vector<QVector3D> edgeMidpointSum(pointCount);
    std::vector<int> valence(pointCount, 0);
    for (int f = 0; f < faceCount; ++f) {
        for (const int corner : in.faces[f].corner) {
            facePointSum[corner] += facePoints[f];
        }
    }
    for (const Edge& edge : edges) {
        const QVector3D midpoint = (in.points[edge.a] + in.points[edge.b]) / 2.0F;
        edgeMidpointSum[edge.a] += midpoint;
        edgeMidpointSum[edge.b] += midpoint;
        ++valence[edge.a];
        ++valence[edge.b];
    }

    Mesh out;
    out.points.resize(static_cast<std::size_t>(pointCount) + facePoints.size() + edgePoints.size());
    for (int v = 0; v < pointCount; ++v) {
        const auto n = static_cast<float>(valence[v]);
        const QVector3D averageFacePoint = facePointSum[v] / n;
        const QVector3D averageEdgeMidpoint = edgeMidpointSum[v] / n;
        out.points[v] = (averageFacePoint + 2.0F * averageEdgeMidpoint
                         + (n - 3.0F) * in.points[v]) / n;
    }
    const int facePointBase = pointCount;
    const int edgePointBase = pointCount + faceCount;
    for (int f = 0; f < faceCount; ++f) {
        out.points[facePointBase + f] = facePoints[f];
    }
    for (std::size_t e = 0; e < edgePoints.size(); ++e) {
        out.points[edgePointBase + e] = edgePoints[e];
    }

    // Each corner of each face becomes one quad, and the quads keep the face's
    // winding.
    out.faces.reserve(static_cast<std::size_t>(faceCount) * 4);
    for (int f = 0; f < faceCount; ++f) {
        for (int c = 0; c < 4; ++c) {
            out.faces.push_back(Quad{{
                in.faces[f].corner[c],
                edgePointBase + faceEdges[f][c],
                facePointBase + f,
                edgePointBase + faceEdges[f][(c + 3) % 4],
            }, in.faces[f].color});
        }
    }
    return out;
}

// Each vertex interleaves a position, a normal and a color. Normals are
// accumulated per shared point so the surface shades smoothly; corners are
// then emitted per face, so each quad keeps the color of its parent face and
// the six color regions keep sharp borders.
void buildRenderArrays(const Mesh& mesh,
                       std::vector<float>& vertices,
                       std::vector<unsigned int>& indices)
{
    std::vector<QVector3D> normals(mesh.points.size());
    for (const Quad& face : mesh.faces) {
        // Newell's method: the normal's magnitude is proportional to the face's
        // area, so larger faces weigh more in the accumulated normal.
        QVector3D normal;
        for (int c = 0; c < 4; ++c) {
            const QVector3D& current = mesh.points[face.corner[c]];
            const QVector3D& next = mesh.points[face.corner[(c + 1) % 4]];
            normal += QVector3D((current.y() - next.y()) * (current.z() + next.z()),
                                (current.z() - next.z()) * (current.x() + next.x()),
                                (current.x() - next.x()) * (current.y() + next.y()));
        }
        for (const int corner : face.corner) {
            normals[corner] += normal;
        }
    }
    for (QVector3D& normal : normals) {
        normal.normalize();
    }

    vertices.reserve(mesh.faces.size() * 4 * 9);
    indices.reserve(mesh.faces.size() * 6);
    for (const Quad& face : mesh.faces) {
        const auto base = static_cast<unsigned int>(vertices.size() / 9);
        const QVector3D& color = faceColors[static_cast<std::size_t>(face.color)];
        for (const int corner : face.corner) {
            const QVector3D& point = mesh.points[corner];
            const QVector3D& normal = normals[corner];
            vertices.insert(vertices.end(), {
                point.x(), point.y(), point.z(),
                normal.x(), normal.y(), normal.z(),
                color.x(), color.y(), color.z(),
            });
        }
        indices.insert(indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
    }
}

void uploadLevel(SubdivisionState* state, const int level)
{
    Mesh mesh = controlCage();
    for (int step = 0; step < level; ++step) {
        mesh = subdivide(mesh);
    }

    std::vector<float> vertices;
    std::vector<unsigned int> indices;
    buildRenderArrays(mesh, vertices, indices);

    state->vertexArray.bind();

    state->vertexBuffer.bind();
    state->vertexBuffer.allocate(vertices.data(),
                                 static_cast<int>(vertices.size() * sizeof(float)));
    state->indexBuffer.bind();
    state->indexBuffer.allocate(indices.data(),
                                static_cast<int>(indices.size() * sizeof(unsigned int)));

    state->program.bind();
    constexpr int stride = 9 * sizeof(float);
    state->program.enableAttributeArray(0);
    state->program.setAttributeBuffer(0, GL_FLOAT, 0, 3, stride);
    state->program.enableAttributeArray(1);
    state->program.setAttributeBuffer(1, GL_FLOAT, 3 * sizeof(float), 3, stride);
    state->program.enableAttributeArray(2);
    state->program.setAttributeBuffer(2, GL_FLOAT, 6 * sizeof(float), 3, stride);
    state->program.release();

    state->vertexArray.release();
    state->vertexBuffer.release();

    state->indexCount = static_cast<int>(indices.size());
    state->quadCount = static_cast<int>(mesh.faces.size());
    state->pointCount = static_cast<int>(mesh.points.size());
    state->level = level;
}

void drawSubdividedCube(const CubeWidget* cube)
{
    if (subdivision == nullptr || subdivision->gl == nullptr
        || QOpenGLContext::currentContext() != subdivision->owner) {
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
        subdivision->gl->glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
    }

    subdivision->program.bind();
    subdivision->program.setUniformValue("mvp", cube->m_projection * view * model);
    subdivision->program.setUniformValue("normalMatrix", model.normalMatrix());
    subdivision->program.setUniformValue("tint", cube->m_tint);
    subdivision->vertexArray.bind();
    subdivision->gl->glDrawElements(
        GL_TRIANGLES, subdivision->indexCount, GL_UNSIGNED_INT, nullptr);
    subdivision->vertexArray.release();
    subdivision->program.release();

    if (cube->m_wireframe) {
        subdivision->gl->glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
    }
}

// The widget's OpenGL context must be current.
bool installSubdivision(CubeWidget* cube, const RuntimeAgentHost* host, QString& error)
{
    // The install does not switch other snippets off first. Whether this
    // region is already taken is a question about the records, asked below,
    // and the records answer it for any module, including modules unknown to
    // this snippet. Referring to the other mesh replacements by their menu
    // actions would make every snippet know every other one, so the number of
    // references would grow as the square of the number of snippets, and a
    // snippet written later would still be missed.

    auto* state = new SubdivisionState();
    state->owner = QOpenGLContext::currentContext();
    state->gl = QOpenGLVersionFunctionsFactory::get<QOpenGLFunctions_3_3_Core>(state->owner);
    if (state->gl == nullptr) {
        delete state;
        error = QStringLiteral("this context does not have an OpenGL 3.3 core function table");
        return false;
    }
    state->gl->initializeOpenGLFunctions();

    if (!state->program.addShaderFromSourceCode(QOpenGLShader::Vertex, subdivisionVertexShader)
        || !state->program.addShaderFromSourceCode(QOpenGLShader::Fragment,
                                                   subdivisionFragmentShader)
        || !state->program.link()) {
        error = state->program.log();
        delete state;
        return false;
    }

    state->vertexArray.create();
    state->vertexBuffer.create();
    state->indexBuffer.create();
    uploadLevel(state, rememberedLevel);

    // Keep a copy of the widget's own vertices so the original cube can come
    // back, then collapse them to a point: paintGL()'s 36-vertex draw then
    // produces only degenerate triangles, and the subdivision surface is the
    // only cube in the frame.
    state->savedCubeVertices.resize(cubeVertexFloats);
    cube->m_vertexBuffer.bind();
    const bool readBack = cube->m_vertexBuffer.read(
        0, state->savedCubeVertices.data(), cubeVertexFloats * static_cast<int>(sizeof(float)));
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

    subdivision = state;
    drawConnection = QObject::connect(
        cube, &CubeWidget::frameRendered, cube,
        [cube](qulonglong, float) { drawSubdividedCube(cube); },
        Qt::DirectConnection);
    cube->update();
    return true;
}

// The widget's OpenGL context must be current.
void removeSubdivision(CubeWidget* cube, const RuntimeAgentHost* host)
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
                                   subdivision->savedCubeVertices.data(),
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
    // subdivision->stashKey for a repair.
    if (readBack) {
        host->stash_drop(host->agent_context, subdivision->claimKey.constData());
        lastRemovalNote = stillOurs
            ? QStringLiteral("the widget's original 36 vertices are back")
            : QStringLiteral("the widget's vertices were left alone: they no longer hold the "
                             "zeros written by this module, so another writer has changed them");
    } else {
        lastRemovalNote = QStringLiteral("the widget's vertex buffer could not be read back, so its "
                                         "original vertices were not written back and the "
                                         "claim on the buffer is kept; the originals are in "
                                         "the stash under ")
            + QString::fromUtf8(subdivision->stashKey);
        host->log(host->agent_context, RUNTIME_AGENT_LOG_WARNING, lastRemovalNote.toUtf8().constData());
    }

    subdivision->vertexArray.destroy();
    subdivision->vertexBuffer.destroy();
    subdivision->indexBuffer.destroy();
    delete subdivision;
    subdivision = nullptr;
    cube->update();
}

void syncToggleAction()
{
    if (toggleAction != nullptr) {
        const QSignalBlocker blocker(toggleAction);
        toggleAction->setChecked(subdivision != nullptr);
    }
}

// Returns false only when an install was asked for and failed.
bool setSubdivisionEnabled(CubeWidget* cube, const bool enabled,
                           const RuntimeAgentHost* host, QString& error)
{
    if (enabled == (subdivision != nullptr)) {
        return true;
    }
    bool installed = true;
    if (enabled) {
        installed = installSubdivision(cube, host, error);
    } else {
        removeSubdivision(cube, host);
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
        QStringLiteral("actionCatmullClark"),
        QStringLiteral("&Catmull-Clark"),
        QStringLiteral("Ctrl+Shift+C"),
        [cube, menuHost](const bool enabled) {
            QString ignored;
            // A menu click arrives on the GUI thread without a current
            // context, so the change waits for a frame. A caller that toggles
            // the entry with the cube's context current, such as code in a
            // render callback, gets the change at once, so a removal has
            // finished before that caller reads the vertices.
            if (scene_toggle::ownContextIsCurrent(cube)) {
                if (!setSubdivisionEnabled(cube, enabled, &menuHost, ignored)) {
                    // Without the log entry, a refused install would only show
                    // as a checkbox snapping back, and the reason would be lost.
                    menuHost.log(menuHost.agent_context, RUNTIME_AGENT_LOG_WARNING,
                                 ignored.toLocal8Bit().constData());
                }
                return;
            }
            cube->enqueueRenderCallback([cube, enabled, menuHost] {
                QString deferred;
                if (!setSubdivisionEnabled(cube, enabled, &menuHost, deferred)) {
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
    if (subdivision == nullptr) {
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
    setSubdivisionEnabled(cube, false, host, error);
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

    // restore always removes the surface, and toggle switches it to the other
    // state.
    const bool takeOff = request.value(QStringLiteral("restore")).toBool()
        || (request.value(QStringLiteral("toggle")).toBool() && subdivision != nullptr);
    if (takeOff) {
        if (subdivision == nullptr) {
            complete(QJsonObject{
                {QStringLiteral("restored"), false},
                {QStringLiteral("note"), QStringLiteral("the subdivision was not installed")},
            });
            return;
        }
        QString error;
        setSubdivisionEnabled(cube, false, host, error);
        complete(QJsonObject{
            {QStringLiteral("restored"), true},
            {QStringLiteral("note"), lastRemovalNote},
        });
        return;
    }

    // When the request does not contain a level, the last level stays, on a
    // rebuild and across an off/on cycle alike.
    rememberedLevel = std::clamp(
        request.value(QStringLiteral("level")).toInt(rememberedLevel), 0, maxLevel);

    // When the surface is already running, rebuild it at the requested level
    // and keep the hook.
    if (subdivision != nullptr) {
        uploadLevel(subdivision, rememberedLevel);
        cube->update();
        complete(QJsonObject{
            {QStringLiteral("rebuilt"), true},
            {QStringLiteral("level"), subdivision->level},
            {QStringLiteral("quads"), subdivision->quadCount},
            {QStringLiteral("points"), subdivision->pointCount},
            {QStringLiteral("indices"), subdivision->indexCount},
        });
        return;
    }

    QString error;
    if (!setSubdivisionEnabled(cube, true, host, error)) {
        host->fail(host->invocation_context, error.toLocal8Bit().constData());
        return;
    }

    complete(QJsonObject{
        {QStringLiteral("installed"), true},
        {QStringLiteral("connectionValid"), static_cast<bool>(drawConnection)},
        {QStringLiteral("level"), subdivision->level},
        {QStringLiteral("quads"), subdivision->quadCount},
        {QStringLiteral("points"), subdivision->pointCount},
        {QStringLiteral("indices"), subdivision->indexCount},
        {QStringLiteral("originalCubeSuppressed"), true},
    });
}

const RuntimeAgentSnippet descriptor{
    RUNTIME_AGENT_ABI,
    sizeof(RuntimeAgentSnippet),
    "replace the cube with its Catmull-Clark subdivision surface",
    &run,
    &release,
};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet*
runtime_agent_snippet_init()
{
    return &descriptor;
}
