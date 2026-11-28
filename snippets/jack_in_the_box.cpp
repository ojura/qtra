// Opens one side of the cube and puts a spring-loaded head inside it.
//
// paintGL() draws the cube with glDrawArrays(GL_TRIANGLES, 0, 36), and the
// vertex count is compiled into that call, so code outside the widget leaves
// out a single face by changing the face's vertices, unless it replaces
// paintGL(). This snippet keeps a copy of the chosen face's six vertices and
// overwrites them with zeros, so the face's two triangles are degenerate and
// are not rasterized. The other five faces still come from the widget's own
// buffer, unchanged.
//
// With the face gone the cube is an open shell, and backface culling would let
// the camera see straight through it, so the snippet draws the interior
// itself: five inset inner walls in the widget's own face colors, and a rim
// around the opening so the wall has visible thickness.
//
// The head stays inside until the open side turns toward the camera. The dot
// product of the open face's normal with the direction to the camera sets the
// target of the spring's extension, so the head pops out as the side comes
// around and retracts as it leaves. Each pass that brings the head fully out
// emits one jack.popped event.
//
// {"side": "front|back|left|right|top|bottom"} chooses the face, default front.
// {"restore": true} or {"remove": true} puts the sixth face back.
//
// The head is a mass on a spring, and these retune it while it runs:
//   {"zeta": 0.14}             the damping ratio; sets the damping from the
//                              stiffness
//   {"stiffness": 62}, {"damping": 2.2}
//                              the spring and the damper, per unit mass
//   {"smoothing": 0.18}        the time constant, in seconds, of the filter that
//                              eases the target in; 0 passes it straight through
//   {"defaultTuning": true}    back to the values below
//   {"chart": true}            charts of the head over the cube: its motion and
//                              target as they happen, the poles in the
//                              s-plane, and each tuning's response from rest
//                              side by side; false takes them away
// A request that does not take the jack off also installs it. Every reply
// contains the tuning and the head's behaviour under it as a second-order
// system: the natural frequency, the damping ratio, the poles and the
// overshoot of a unit step.
// After each pass of the open side a jack.peaked event reports how far the
// first swing went, as a peak and as overshoot past fully out.

#include "agent/agent_abi.h"
#include "cube_widget.h"
#include "cube_mesh.h"
#include "response_chart.h"
#include "scene_toggle.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMatrix4x4>
#include <QMetaObject>
#include <QOpenGLBuffer>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QOpenGLShaderProgram>
#include <QOpenGLVertexArrayObject>
#include <QPointer>
#include <QQuaternion>
#include <QSignalBlocker>
#include <QVector3D>

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

namespace {

constexpr float pi = 3.14159265358979323846F;

constexpr float outerHalf = 1.0F;
constexpr float innerHalf = 0.93F;
constexpr float interiorDim = 0.42F;

constexpr float springRadius = 0.42F;
constexpr float tubeRadius = 0.055F;
constexpr float springCoils = 4.5F;
constexpr int springSamples = 120;
constexpr int springRingSegments = 8;
constexpr float retractedLength = 0.55F;
constexpr float popTravel = 2.45F;
constexpr float springTwistTurns = 0.85F;

// The extension does not follow the open side directly. It is a mass on a
// spring pulled toward that target, and the spring makes the head overshoot
// and rebound instead of arriving and stopping. The default stiffness sets the
// bounce rate near 1.25 Hz; the default damping is about a seventh of critical,
// so each swing keeps roughly 40% of the last one and the head is still
// bouncing for about as long as the open side stays pointed at the camera.
//
// The overshoot limit only stops a step change in the target from throwing
// the head clear of the scene. Clamping ends the swing, so the limit sits
// above any overshoot produced by the default damping.
constexpr float defaultStiffness = 62.0F;
constexpr float defaultDamping = 2.2F;
constexpr float maxOvershoot = 1.75F;
constexpr float maxFrameSeconds = 0.05F;

// This limits how hard the target hits the oscillator. The damping ratio
// sets both the overshoot and the duration of the ringing, so changing the
// damping changes both together; easing the target in reduces the size of the
// first swing and leaves the decay as it is.
constexpr float defaultSmoothingSeconds = 0.18F;

// The integrator is semi-implicit Euler with a step of at most maxFrameSeconds.
// With stiffness k, damping c and step h it is stable while k*h^2 + 2*c*h < 4
// and c*h < 2. A requested tuning is held inside these limits, and the limits
// keep that true at the longest step: 200 * 0.05^2 + 2 * 30 * 0.05 = 3.5.
constexpr float minStiffness = 1.0F;
constexpr float maxStiffness = 200.0F;
constexpr float maxDamping = 30.0F;
constexpr float maxSmoothingSeconds = 2.0F;

constexpr float headRadius = 0.30F;
constexpr float eyeRadius = 0.075F;
constexpr float noseRadius = 0.062F;

// One face of the widget's cube: six vertices at this offset in its buffer, and
// the per-face color of those vertices.
struct CubeFace {
    QVector3D normal;
    QVector3D color;
    const char* name;
};

const std::array<CubeFace, 6> cubeFaces{{
    {{0.0F, 0.0F, 1.0F}, {1.0F, 0.0F, 0.0F}, "front"},
    {{0.0F, 0.0F, -1.0F}, {0.0F, 1.0F, 1.0F}, "back"},
    {{-1.0F, 0.0F, 0.0F}, {0.0F, 1.0F, 0.0F}, "left"},
    {{1.0F, 0.0F, 0.0F}, {1.0F, 0.0F, 1.0F}, "right"},
    {{0.0F, 1.0F, 0.0F}, {1.0F, 1.0F, 0.0F}, "top"},
    {{0.0F, -1.0F, 0.0F}, {0.0F, 0.0F, 1.0F}, "bottom"},
}};

constexpr auto jackVertexShader = R"glsl(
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

// The view transform is a pure translation, so a normal rotated by the model
// matrix is already in view space and (0, 0, 1) points at the camera. That
// second term keeps the inside of the box lit whenever someone looks into it;
// a fixed light direction alone would not.
constexpr auto jackFragmentShader = R"glsl(
#version 330 core
in vec3 shadingNormal;
in vec3 surfaceColor;
uniform vec3 baseColor;
uniform float ambient;
out vec4 fragmentColor;

void main()
{
    vec3 normal = normalize(shadingNormal);
    vec3 lightDirection = normalize(vec3(0.45, 0.8, 0.6));
    float diffuse = max(dot(normal, lightDirection), 0.0);
    float towardCamera = max(dot(normal, vec3(0.0, 0.0, 1.0)), 0.0);
    float lighting = ambient + 0.62 * diffuse + 0.30 * towardCamera;
    fragmentColor = vec4(clamp(surfaceColor * baseColor * lighting, 0.0, 1.0), 1.0);
}
)glsl";

struct JackState {
    // The GL objects below exist only in this context, so a frame drawn by
    // another context must be left alone.
    QOpenGLContext* owner = nullptr;
    QOpenGLShaderProgram program;

    QOpenGLBuffer shellBuffer{QOpenGLBuffer::VertexBuffer};
    QOpenGLVertexArrayObject shellArray;
    int shellVertexCount = 0;

    QOpenGLBuffer springBuffer{QOpenGLBuffer::VertexBuffer};
    QOpenGLBuffer springIndexBuffer{QOpenGLBuffer::IndexBuffer};
    QOpenGLVertexArrayObject springArray;
    int springIndexCount = 0;
    std::vector<float> springVertices;

    QOpenGLBuffer sphereBuffer{QOpenGLBuffer::VertexBuffer};
    QOpenGLBuffer sphereIndexBuffer{QOpenGLBuffer::IndexBuffer};
    QOpenGLVertexArrayObject sphereArray;
    int sphereIndexCount = 0;

    int openFace = 0;
    QQuaternion faceOrientation;
    QByteArray stashKey;
    QByteArray claimKey;

    // Copied from the host. The host documents agent_context as valid for the
    // life of the process, and the draw hook outlives the invocation.
    void* agentContext = nullptr;
    void (*emitEvent)(void*, const char*, const char*) = nullptr;
    // Each pass of the open side past the camera is one swing out of the box.
    // A pass starts when the head rises past halfway after being back in the
    // box. Ringing moves it up and down several times while it settles; all of
    // that belongs to the same pass and counts as at most one pop.
    bool backInTheBox = true;
    bool poppedThisPass = false;
    unsigned int passCount = 0;
    unsigned int popCount = 0;

    // The head's actual position, as opposed to the target set by the open
    // side. It is integrated every frame.
    float extension = 0.0F;
    float extensionVelocity = 0.0F;
    float smoothedTarget = 0.0F;
    float lastElapsedSeconds = 0.0F;

    // The first swing of the current pass: the highest the head gets before it
    // first turns back.
    bool measuringPeak = false;
    float peak = 0.0F;
};

JackState* jack = nullptr;
QMetaObject::Connection drawConnection;

// The values are per unit mass. The tuning is kept outside JackState, so a
// retuning made while the jack is off applies when it goes back on.
struct Tuning {
    float stiffness = defaultStiffness;
    float damping = defaultDamping;
    float smoothingSeconds = defaultSmoothingSeconds;
};
Tuning tuning;

// The charts are shown while a request asks for them, and the draw hook
// passes them their samples.
QPointer<response_chart::Charts> charts;

void removeCharts()
{
    if (charts != nullptr) {
        charts->hide();
        // The host keeps released modules mapped, so the deferred delete still
        // finds this module's code.
        charts->deleteLater();
        charts = nullptr;
    }
}
QAction* toggleAction = nullptr;
int rememberedFace = 0;

float smoothstep(const float edge0, const float edge1, const float x)
{
    const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0F, 1.0F);
    return t * t * (3.0F - 2.0F * t);
}

void pushVertex(std::vector<float>& out,
                const QVector3D& position,
                const QVector3D& normal,
                const QVector3D& color)
{
    out.insert(out.end(), {position.x(), position.y(), position.z(),
                           normal.x(), normal.y(), normal.z(),
                           color.x(), color.y(), color.z()});
}

// Corners must be given in cyclic order around the quad. The function reverses
// a cycle that winds the wrong way, so every face of this mesh stays visible
// under the widget's GL_BACK culling, and the nine quads do not have to be
// ordered by hand.
void addQuad(std::vector<float>& out,
             const QVector3D& a,
             QVector3D b,
             const QVector3D& c,
             QVector3D d,
             const QVector3D& normal,
             const QVector3D& color)
{
    if (QVector3D::dotProduct(QVector3D::crossProduct(b - a, c - a), normal) < 0.0F) {
        std::swap(b, d);
    }
    for (const QVector3D& vertex : {a, b, c, a, c, d}) {
        pushVertex(out, vertex, normal, color);
    }
}

// Returns two unit axes spanning the plane of a face.
void spanningAxes(const QVector3D& normal, QVector3D& u, QVector3D& v)
{
    u = std::abs(normal.z()) > 0.5F ? QVector3D(1.0F, 0.0F, 0.0F) : QVector3D(0.0F, 0.0F, 1.0F);
    v = QVector3D::crossProduct(normal, u);
}

// The interior runs to the outer surface on the open side and stops at the
// inner surface everywhere else, so the walls meet the rim instead of ending
// short of it.
float extentAlong(const QVector3D& direction, const QVector3D& openNormal)
{
    return QVector3D::dotProduct(direction, openNormal) > 0.5F ? outerHalf : innerHalf;
}

// Builds five inset inner walls and a rim framing the opening.
void buildShell(std::vector<float>& out, const int openFace)
{
    const QVector3D openNormal = cubeFaces[static_cast<std::size_t>(openFace)].normal;

    for (std::size_t index = 0; index < cubeFaces.size(); ++index) {
        if (static_cast<int>(index) == openFace) {
            continue;
        }
        const CubeFace& face = cubeFaces[index];
        QVector3D u;
        QVector3D v;
        spanningAxes(face.normal, u, v);

        const QVector3D origin = face.normal * innerHalf;
        const QVector3D a = origin - u * extentAlong(-u, openNormal) - v * extentAlong(-v, openNormal);
        const QVector3D b = origin + u * extentAlong(u, openNormal) - v * extentAlong(-v, openNormal);
        const QVector3D c = origin + u * extentAlong(u, openNormal) + v * extentAlong(v, openNormal);
        const QVector3D d = origin - u * extentAlong(-u, openNormal) + v * extentAlong(v, openNormal);
        // Inward normal: this is the wall seen from inside the box.
        addQuad(out, a, b, c, d, -face.normal, face.color * interiorDim);
    }

    QVector3D u;
    QVector3D v;
    spanningAxes(openNormal, u, v);
    const QVector3D origin = openNormal * outerHalf;
    const QVector3D color = cubeFaces[static_cast<std::size_t>(openFace)].color * 0.85F;

    const auto rimQuad = [&](const float uLow, const float uHigh, const float vLow, const float vHigh) {
        addQuad(out,
                origin + u * uLow + v * vLow,
                origin + u * uHigh + v * vLow,
                origin + u * uHigh + v * vHigh,
                origin + u * uLow + v * vHigh,
                openNormal,
                color);
    };
    rimQuad(-outerHalf, outerHalf, innerHalf, outerHalf);
    rimQuad(-outerHalf, outerHalf, -outerHalf, -innerHalf);
    rimQuad(innerHalf, outerHalf, -innerHalf, innerHalf);
    rimQuad(-outerHalf, -innerHalf, -innerHalf, innerHalf);
}

// Builds a helix swept with a circular cross-section, along +Z. It is rebuilt
// every frame because stretching the spring moves every point on it.
void buildSpring(std::vector<float>& out, const float length, const float phase)
{
    out.clear();
    const float baseZ = -innerHalf + 0.06F;
    const float turns = springCoils * 2.0F * pi;

    for (int sample = 0; sample <= springSamples; ++sample) {
        const float s = static_cast<float>(sample) / static_cast<float>(springSamples);
        const float angle = s * turns + phase;
        const QVector3D center(springRadius * std::cos(angle),
                               springRadius * std::sin(angle),
                               baseZ + s * length);

        const QVector3D tangent = QVector3D(-springRadius * std::sin(angle) * turns,
                                            springRadius * std::cos(angle) * turns,
                                            length)
                                      .normalized();
        // (frameU, frameV, tangent) is right-handed, so the index winding below
        // comes out counter-clockwise as seen from outside.
        const QVector3D frameU =
            QVector3D::crossProduct(tangent, QVector3D(0.0F, 0.0F, 1.0F)).normalized();
        const QVector3D frameV = QVector3D::crossProduct(tangent, frameU).normalized();

        for (int segment = 0; segment <= springRingSegments; ++segment) {
            const float theta = static_cast<float>(segment) * 2.0F * pi
                / static_cast<float>(springRingSegments);
            const QVector3D normal =
                (frameU * std::cos(theta) + frameV * std::sin(theta)).normalized();
            pushVertex(out, center + normal * tubeRadius, normal, QVector3D(1.0F, 1.0F, 1.0F));
        }
    }
}

void buildSpringIndices(std::vector<unsigned short>& indices)
{
    const int stride = springRingSegments + 1;
    for (int sample = 0; sample < springSamples; ++sample) {
        for (int segment = 0; segment < springRingSegments; ++segment) {
            const auto here = static_cast<unsigned short>(sample * stride + segment);
            const auto next = static_cast<unsigned short>(here + stride);
            indices.insert(indices.end(), {
                here, static_cast<unsigned short>(here + 1),
                static_cast<unsigned short>(next + 1),
                here, static_cast<unsigned short>(next + 1), next,
            });
        }
    }
}

void buildSphere(std::vector<float>& vertices, std::vector<unsigned short>& indices)
{
    constexpr int latitudeBands = 18;
    constexpr int longitudeBands = 26;
    for (int lat = 0; lat <= latitudeBands; ++lat) {
        const float theta = static_cast<float>(lat) * pi / static_cast<float>(latitudeBands);
        for (int lon = 0; lon <= longitudeBands; ++lon) {
            const float phi =
                static_cast<float>(lon) * 2.0F * pi / static_cast<float>(longitudeBands);
            const QVector3D point(std::cos(phi) * std::sin(theta),
                                  std::cos(theta),
                                  std::sin(phi) * std::sin(theta));
            pushVertex(vertices, point, point, QVector3D(1.0F, 1.0F, 1.0F));
        }
    }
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

void drawJackInTheBox(CubeWidget* cube)
{
    QOpenGLContext* context = QOpenGLContext::currentContext();
    if (jack == nullptr || context == nullptr || context != jack->owner) {
        return;
    }
    QOpenGLFunctions* functions = context->functions();

    // The model and view matrices are the same as in paintGL(), read from the
    // widget's own private state, so the interior follows the cube exactly.
    QMatrix4x4 rotation;
    rotation.rotate(cube->m_angleDegrees, QVector3D(cubeSpinAxis[0], cubeSpinAxis[1], cubeSpinAxis[2]));

    QMatrix4x4 model = rotation;
    model.scale(cube->m_scale);

    QMatrix4x4 view;
    view.translate(0.0F, 0.0F, -cubeViewDistance);
    const QMatrix4x4 viewProjection = cube->m_projection * view;

    // How squarely the open side faces the camera; this sets the target of the
    // pop.
    const QVector3D openNormal = cubeFaces[static_cast<std::size_t>(jack->openFace)].normal;
    const QVector3D faceNormal = rotation.mapVector(openNormal).normalized();
    const QVector3D faceCenter = QVector3D(0.0F, 0.0F, -cubeViewDistance)
        + rotation.mapVector(openNormal * outerHalf) * cube->m_scale;
    const float facing = QVector3D::dotProduct(faceNormal, (-faceCenter).normalized());
    const float pop = smoothstep(0.12F, 0.62F, facing);

    jack->program.bind();
    jack->program.setUniformValue("normalMatrix", model.normalMatrix());

    // The interior takes the widget's current tint, so it looks like part of
    // the same object while a patch animates the cube's color.
    jack->program.setUniformValue("mvp", viewProjection * model);
    jack->program.setUniformValue("baseColor", cube->m_tint);
    jack->program.setUniformValue("ambient", 0.30F);
    jack->shellArray.bind();
    functions->glDrawArrays(GL_TRIANGLES, 0, jack->shellVertexCount);
    jack->shellArray.release();

    QMatrix4x4 jackModel = model;
    jackModel.rotate(jack->faceOrientation);
    const QMatrix4x4 jackNormalSource = jackModel;

    // Integrate the head toward the target instead of snapping to it, so it
    // overshoots the opening and rebounds a few times on the way to rest.
    const float frameSeconds =
        std::clamp(cube->m_elapsedSeconds - jack->lastElapsedSeconds, 0.0F, maxFrameSeconds);
    jack->lastElapsedSeconds = cube->m_elapsedSeconds;
    if (tuning.smoothingSeconds > 0.0F) {
        jack->smoothedTarget +=
            (pop - jack->smoothedTarget) * (1.0F - std::exp(-frameSeconds / tuning.smoothingSeconds));
    } else {
        jack->smoothedTarget = pop;
    }
    const float acceleration = (jack->smoothedTarget - jack->extension) * tuning.stiffness
        - jack->extensionVelocity * tuning.damping;
    jack->extensionVelocity += acceleration * frameSeconds;
    jack->extension += jack->extensionVelocity * frameSeconds;
    // Hitting the bottom of the box ends the motion instead of reflecting it.
    if (jack->extension < 0.0F) {
        jack->extension = 0.0F;
        jack->extensionVelocity = std::max(jack->extensionVelocity, 0.0F);
    } else if (jack->extension > maxOvershoot) {
        jack->extension = maxOvershoot;
        jack->extensionVelocity = std::min(jack->extensionVelocity, 0.0F);
    }
    if (charts != nullptr) {
        charts->sample(cube->m_elapsedSeconds, pop, jack->smoothedTarget, jack->extension,
                       response_chart::Tuning{tuning.stiffness, tuning.damping, tuning.smoothingSeconds});
    }

    // The coil twists as it travels and holds still once it stops travelling.
    // Computing the phase from elapsed time would keep the coil turning on the
    // spot at full stretch, and that looks like a spinning prop and not a
    // spring.
    const float length = retractedLength + popTravel * jack->extension;
    buildSpring(jack->springVertices, length, jack->extension * springTwistTurns * 2.0F * pi);
    jack->springBuffer.bind();
    jack->springBuffer.write(0, jack->springVertices.data(),
                             static_cast<int>(jack->springVertices.size() * sizeof(float)));
    jack->springBuffer.release();

    jack->program.setUniformValue("mvp", viewProjection * jackModel);
    jack->program.setUniformValue("normalMatrix", jackNormalSource.normalMatrix());
    jack->program.setUniformValue("baseColor", QVector3D(0.78F, 0.81F, 0.88F));
    jack->program.setUniformValue("ambient", 0.24F);
    jack->springArray.bind();
    functions->glDrawElements(GL_TRIANGLES, jack->springIndexCount, GL_UNSIGNED_SHORT, nullptr);
    jack->springArray.release();

    // The head lags the motion of the spring under it, so its tilt comes from
    // that same motion: it leans through the bounce and is exactly still once
    // the spring is.
    const float headZ = -innerHalf + 0.06F + length + headRadius * 0.72F;
    const float wobble = std::clamp(jack->extensionVelocity * 6.5F, -16.0F, 16.0F);

    QMatrix4x4 headFrame = jackModel;
    headFrame.translate(0.0F, 0.0F, headZ);
    headFrame.rotate(wobble, QVector3D(0.0F, 1.0F, 0.0F));

    jack->sphereArray.bind();
    const auto drawSphere =
        [&](const QVector3D& offset, const float radius, const QVector3D& color, const float ambient) {
            QMatrix4x4 sphereModel = headFrame;
            sphereModel.translate(offset);
            sphereModel.scale(radius);
            jack->program.setUniformValue("mvp", viewProjection * sphereModel);
            jack->program.setUniformValue("normalMatrix", sphereModel.normalMatrix());
            jack->program.setUniformValue("baseColor", color);
            jack->program.setUniformValue("ambient", ambient);
            functions->glDrawElements(
                GL_TRIANGLES, jack->sphereIndexCount, GL_UNSIGNED_SHORT, nullptr);
        };

    drawSphere({0.0F, 0.0F, 0.0F}, headRadius, QVector3D(1.0F, 0.78F, 0.30F), 0.26F);
    drawSphere(QVector3D(-0.40F, 0.26F, 0.80F) * headRadius, eyeRadius,
               QVector3D(0.06F, 0.06F, 0.09F), 0.55F);
    drawSphere(QVector3D(0.40F, 0.26F, 0.80F) * headRadius, eyeRadius,
               QVector3D(0.06F, 0.06F, 0.09F), 0.55F);
    drawSphere(QVector3D(0.0F, -0.06F, 0.92F) * headRadius, noseRadius,
               QVector3D(0.95F, 0.24F, 0.26F), 0.34F);
    jack->sphereArray.release();

    jack->program.release();

    if (jack->extension < 0.05F) {
        jack->backInTheBox = true;
    }
    if (jack->extension > 0.5F && jack->backInTheBox) {
        jack->backInTheBox = false;
        jack->poppedThisPass = false;
        ++jack->passCount;
        jack->measuringPeak = true;
        jack->peak = jack->extension;
    }
    // Report only the arrival, so the event stays rare and does not become a
    // per-frame stream. The report is based on the head's own position, so the
    // event marks the head's arrival and not merely the side coming around. A
    // heavily damped head on a fast cube can turn back before it is fully out,
    // and that pass does not pop.
    if (jack->extension > 0.97F && !jack->backInTheBox && !jack->poppedThisPass) {
        jack->poppedThisPass = true;
        ++jack->popCount;
        if (jack->emitEvent != nullptr) {
            const QJsonObject data{
                {QStringLiteral("side"),
                 QString::fromLatin1(cubeFaces[static_cast<std::size_t>(jack->openFace)].name)},
                {QStringLiteral("frameIndex"), static_cast<qint64>(cube->m_frameIndex)},
                {QStringLiteral("pops"), static_cast<int>(jack->popCount)},
            };
            jack->emitEvent(jack->agentContext, "jack.popped",
                            QJsonDocument(data).toJson(QJsonDocument::Compact).constData());
        }
    }
    if (jack->measuringPeak) {
        jack->peak = std::max(jack->peak, jack->extension);
        if (jack->extensionVelocity <= 0.0F) {
            jack->measuringPeak = false;
            const double overshoot = std::round((static_cast<double>(jack->peak) - 1.0) * 1000.0) / 10.0;
            if (charts != nullptr) {
                charts->peak(cube->m_elapsedSeconds, jack->peak, overshoot);
            }
            if (jack->emitEvent != nullptr) {
                const double zeta = static_cast<double>(tuning.damping)
                    / (2.0 * std::sqrt(static_cast<double>(tuning.stiffness)));
                const QJsonObject data{
                    {QStringLiteral("side"),
                     QString::fromLatin1(cubeFaces[static_cast<std::size_t>(jack->openFace)].name)},
                    {QStringLiteral("pass"), static_cast<int>(jack->passCount)},
                    {QStringLiteral("peak"), std::round(static_cast<double>(jack->peak) * 1000.0) / 1000.0},
                    {QStringLiteral("overshootPercent"), overshoot},
                    {QStringLiteral("zeta"), std::round(zeta * 1000.0) / 1000.0},
                };
                jack->emitEvent(jack->agentContext, "jack.peaked",
                                QJsonDocument(data).toJson(QJsonDocument::Compact).constData());
            }
        }
    }
}

double rounded(const double value, const double scale = 1000.0)
{
    return std::round(value * scale) / scale;
}

// Returns the tuning and the head's behaviour under it as a second-order
// system with the target as its input: x'' = k (r - x) - c x'.
QJsonObject describeTuning()
{
    const double k = tuning.stiffness;
    const double c = tuning.damping;
    const double naturalRate = std::sqrt(k);
    double zeta = c / (2.0 * naturalRate);
    // The damping is a float, so a requested ratio of 1 comes back a hair
    // above or below 1, and that would split the double pole.
    if (std::abs(zeta - 1.0) < 1e-5) {
        zeta = 1.0;
    }
    QJsonArray poles;
    double overshoot = 0.0;
    if (zeta < 1.0) {
        const double damped = naturalRate * std::sqrt(1.0 - zeta * zeta);
        poles.append(QJsonArray{rounded(-zeta * naturalRate), rounded(damped)});
        poles.append(QJsonArray{rounded(-zeta * naturalRate), rounded(-damped)});
        overshoot = 100.0 * std::exp(-zeta * pi / std::sqrt(1.0 - zeta * zeta));
    } else {
        const double spread = naturalRate * std::sqrt(zeta * zeta - 1.0);
        poles.append(QJsonArray{rounded(-zeta * naturalRate + spread), 0.0});
        poles.append(QJsonArray{rounded(-zeta * naturalRate - spread), 0.0});
    }
    return QJsonObject{
        {QStringLiteral("stiffness"), rounded(k)},
        {QStringLiteral("damping"), rounded(c)},
        {QStringLiteral("smoothingSeconds"), rounded(tuning.smoothingSeconds)},
        {QStringLiteral("zeta"), rounded(zeta)},
        {QStringLiteral("naturalHz"), rounded(naturalRate / (2.0 * pi))},
        {QStringLiteral("poles"), poles},
        {QStringLiteral("stepOvershootPercent"), rounded(overshoot, 10.0)},
    };
}

// Applies the tuning fields of a request. Returns false, with a reason, when
// one of them is not a number, and then leaves the tuning as it was.
bool retune(const QJsonObject& request, QString& error)
{
    Tuning next = request.value(QStringLiteral("defaultTuning")).toBool() ? Tuning{} : tuning;
    for (const char* name : {"stiffness", "damping", "zeta", "smoothing"}) {
        const QJsonValue value = request.value(QLatin1String(name));
        if (!value.isUndefined() && !value.isDouble()) {
            error = QStringLiteral("%1 must be a number").arg(QLatin1String(name));
            return false;
        }
    }
    if (request.contains(QStringLiteral("stiffness"))) {
        next.stiffness = std::clamp(static_cast<float>(request.value(QStringLiteral("stiffness")).toDouble()),
                                    minStiffness, maxStiffness);
    }
    if (request.contains(QStringLiteral("damping"))) {
        next.damping = std::clamp(static_cast<float>(request.value(QStringLiteral("damping")).toDouble()),
                                  0.0F, maxDamping);
    }
    if (request.contains(QStringLiteral("zeta"))) {
        const double zeta = std::max(request.value(QStringLiteral("zeta")).toDouble(), 0.0);
        next.damping = std::clamp(static_cast<float>(2.0 * zeta * std::sqrt(static_cast<double>(next.stiffness))),
                                  0.0F, maxDamping);
    }
    if (request.contains(QStringLiteral("smoothing"))) {
        next.smoothingSeconds = std::clamp(
            static_cast<float>(request.value(QStringLiteral("smoothing")).toDouble()), 0.0F, maxSmoothingSeconds);
    }
    tuning = next;
    return true;
}

// The widget's OpenGL context must be current.
bool installJack(CubeWidget* cube, const int openFace, const RuntimeAgentHost* host, QString& error)
{
    // The install does not switch other snippets off first. Whether this
    // region is already taken is a question about the records, asked below,
    // and the records answer it for any module, including modules unknown to
    // this snippet. Referring to the other mesh replacements by their menu
    // actions would make every snippet know every other one, so the number of
    // references would grow as the square of the number of snippets, and a
    // snippet written later would still be missed.

    auto* state = new JackState();
    state->owner = QOpenGLContext::currentContext();
    state->openFace = openFace;
    state->faceOrientation = QQuaternion::rotationTo(
        QVector3D(0.0F, 0.0F, 1.0F), cubeFaces[static_cast<std::size_t>(openFace)].normal);
    state->agentContext = host->agent_context;
    state->emitEvent = host->emit_event_json;

    if (!state->program.addShaderFromSourceCode(QOpenGLShader::Vertex, jackVertexShader)
        || !state->program.addShaderFromSourceCode(QOpenGLShader::Fragment, jackFragmentShader)
        || !state->program.link()) {
        error = state->program.log();
        delete state;
        return false;
    }

    const auto describeAttributes = [&state] {
        state->program.bind();
        state->program.enableAttributeArray(0);
        state->program.setAttributeBuffer(0, GL_FLOAT, 0, 3, 9 * sizeof(float));
        state->program.enableAttributeArray(1);
        state->program.setAttributeBuffer(1, GL_FLOAT, 3 * sizeof(float), 3, 9 * sizeof(float));
        state->program.enableAttributeArray(2);
        state->program.setAttributeBuffer(2, GL_FLOAT, 6 * sizeof(float), 3, 9 * sizeof(float));
        state->program.release();
    };

    std::vector<float> shellVertices;
    buildShell(shellVertices, openFace);
    state->shellVertexCount = static_cast<int>(shellVertices.size() / 9);
    state->shellArray.create();
    state->shellArray.bind();
    state->shellBuffer.create();
    state->shellBuffer.bind();
    state->shellBuffer.setUsagePattern(QOpenGLBuffer::StaticDraw);
    state->shellBuffer.allocate(shellVertices.data(),
                                static_cast<int>(shellVertices.size() * sizeof(float)));
    describeAttributes();
    state->shellBuffer.release();
    state->shellArray.release();

    buildSpring(state->springVertices, retractedLength, 0.0F);
    std::vector<unsigned short> springIndices;
    buildSpringIndices(springIndices);
    state->springIndexCount = static_cast<int>(springIndices.size());
    state->springArray.create();
    state->springArray.bind();
    state->springBuffer.create();
    state->springBuffer.bind();
    state->springBuffer.setUsagePattern(QOpenGLBuffer::DynamicDraw);
    state->springBuffer.allocate(state->springVertices.data(),
                                 static_cast<int>(state->springVertices.size() * sizeof(float)));
    state->springIndexBuffer.create();
    state->springIndexBuffer.bind();
    state->springIndexBuffer.setUsagePattern(QOpenGLBuffer::StaticDraw);
    state->springIndexBuffer.allocate(
        springIndices.data(), static_cast<int>(springIndices.size() * sizeof(unsigned short)));
    describeAttributes();
    state->springBuffer.release();
    state->springArray.release();

    std::vector<float> sphereVertices;
    std::vector<unsigned short> sphereIndices;
    buildSphere(sphereVertices, sphereIndices);
    state->sphereIndexCount = static_cast<int>(sphereIndices.size());
    state->sphereArray.create();
    state->sphereArray.bind();
    state->sphereBuffer.create();
    state->sphereBuffer.bind();
    state->sphereBuffer.setUsagePattern(QOpenGLBuffer::StaticDraw);
    state->sphereBuffer.allocate(sphereVertices.data(),
                                 static_cast<int>(sphereVertices.size() * sizeof(float)));
    state->sphereIndexBuffer.create();
    state->sphereIndexBuffer.bind();
    state->sphereIndexBuffer.setUsagePattern(QOpenGLBuffer::StaticDraw);
    state->sphereIndexBuffer.allocate(
        sphereIndices.data(), static_cast<int>(sphereIndices.size() * sizeof(unsigned short)));
    describeAttributes();
    state->sphereBuffer.release();
    state->sphereArray.release();

    const auto destroyBuffers = [&state] {
        state->shellArray.destroy();
        state->shellBuffer.destroy();
        state->springArray.destroy();
        state->springBuffer.destroy();
        state->springIndexBuffer.destroy();
        state->sphereArray.destroy();
        state->sphereBuffer.destroy();
        state->sphereIndexBuffer.destroy();
    };

    // Keep a copy of the chosen face's own six vertices so the face can come
    // back, then collapse them to a point. paintGL()'s 36-vertex draw still
    // runs, and those two triangles do not cover any pixel.
    const int byteOffset = openFace * cubeFloatsPerFace * static_cast<int>(sizeof(float));
    std::vector<float> savedFace(cubeFloatsPerFace);
    cube->m_vertexBuffer.bind();
    const bool readBack = cube->m_vertexBuffer.read(
        byteOffset, savedFace.data(), cubeFloatsPerFace * static_cast<int>(sizeof(float)));
    if (!readBack) {
        cube->m_vertexBuffer.release();
        destroyBuffers();
        delete state;
        error = QStringLiteral("could not read the widget's vertex buffer; refusing to "
                               "overwrite it");
        return false;
    }

    // Ask the records and not the vertex values. A claim that overlaps this
    // face means that another module displaces it right now, whether a
    // replacement of the whole mesh or another one of face size. The overlap
    // is computed from offsets and lengths, so displacements of the two sizes
    // are compared directly, and each one sees the other.
    const int offsetFloats = openFace * cubeFloatsPerFace;
    cube_mesh::Claim claim;
    if (cube_mesh::overlappingClaim(host, offsetFloats, cubeFloatsPerFace, claim)) {
        cube->m_vertexBuffer.release();
        destroyBuffers();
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
    if (cube_mesh::anyFaceCollapsed(savedFace)) {
        cube->m_vertexBuffer.release();
        destroyBuffers();
        delete state;
        error = QStringLiteral("the region is still collapsed although it is unclaimed, "
                               "so its original vertices are already lost; saving these "
                               "zeros would record the loss as the originals");
        return false;
    }
    // The stash holds the only copy, and this module's own restore reads the
    // copy back from there. With a private duplicate as well, the bytes used
    // by other code would be a copy unused by this module, and an error in an
    // unread copy goes unnoticed.
    //
    // The entry holds the bytes displaced by the displacement now in effect,
    // not the oldest value ever seen, so an install overwrites it. Writing a
    // first-ever copy back over a later legitimate edit would revert that
    // edit, and the revert would not be reported. The host refuses the
    // overwrite if the entry belongs to another snippet, so this module cannot
    // take an entry that belongs to another.
    //
    // The code does not check the stash callbacks for null. A host without
    // them has a shorter struct, so those fields would be whatever lies after
    // the struct in memory, and a null check would read past the end of the
    // struct and pass on garbage. The RUNTIME_AGENT_ABI check at the top of
    // run() rules that host out, and the loader refuses the module before it
    // gets here.
    state->stashKey = cube_mesh::regionKey(offsetFloats, cubeFloatsPerFace);
    state->claimKey = cube_mesh::claimKey(offsetFloats, cubeFloatsPerFace);
    // When the host refuses the deposit, the install is refused too. The host
    // rejects an overwrite of an entry owned by another snippet, and going on
    // would displace the region while the recorded originals belonged to
    // someone else: the record would then describe a displacement that never
    // happened and miss the one that did.
    if (host->stash_put(host->agent_context,
                        state->stashKey.constData(),
                        savedFace.data(),
                        cubeFloatsPerFace * static_cast<std::int64_t>(sizeof(float)),
                        1) < 0) {
        cube->m_vertexBuffer.release();
        destroyBuffers();
        error = QStringLiteral("the originals for this region could not be recorded: %1 "
                               "belongs to another snippet. The region is unclaimed, so "
                               "that entry describes a displacement no longer in effect, and "
                               "the driver may remove it with stash.drop; this module does not "
                               "make that judgement on its own")
                    .arg(QString::fromUtf8(state->stashKey));
        delete state;
        return false;
    }
    // The claim exists only while the displacement does. The byte record
    // persists, and the short-lived claim keeps it from blocking every later
    // install.
    const char marker = 1;
    host->stash_put(host->agent_context, state->claimKey.constData(), &marker, 1, 1);

    const std::vector<float> collapsed(cubeFloatsPerFace, 0.0F);
    cube->m_vertexBuffer.write(byteOffset, collapsed.data(),
                               cubeFloatsPerFace * static_cast<int>(sizeof(float)));
    cube->m_vertexBuffer.release();

    jack = state;
    drawConnection = QObject::connect(
        cube, &CubeWidget::frameRendered, cube,
        [cube](qulonglong, float) { drawJackInTheBox(cube); },
        Qt::DirectConnection);
    cube->update();
    return true;
}

// The widget's OpenGL context must be current. The note reports what happened
// to the face, and that is not always "put back".
void removeJack(CubeWidget* cube, const RuntimeAgentHost* host, QString& note)
{
    QObject::disconnect(drawConnection);

    const int byteOffset = jack->openFace * cubeFloatsPerFace * static_cast<int>(sizeof(float));
    const auto faceBytes = cubeFloatsPerFace * static_cast<std::int64_t>(sizeof(float));

    std::vector<float> savedFace(cubeFloatsPerFace);
    const std::int64_t stashed = host->stash_get(host->agent_context,
                                                 jack->stashKey.constData(),
                                                 savedFace.data(),
                                                 faceBytes);

    // Write the saved bytes back only onto the displacement described by this
    // entry. If the face no longer holds the zeros written by this module,
    // something else has legitimately changed it since, and writing the saved
    // bytes over that would revert someone else's work. This is the install's
    // check again, run at the other end, and it makes an entry that persists
    // safe to keep.
    std::vector<float> current(cubeFloatsPerFace);
    cube->m_vertexBuffer.bind();
    const bool readBack = cube->m_vertexBuffer.read(byteOffset, current.data(),
                                                    static_cast<int>(faceBytes));
    const bool stillCollapsed = readBack && cube_mesh::anyFaceCollapsed(current);

    if (stashed != faceBytes) {
        note = QStringLiteral("the face was not restored: its stash entry is gone or has the "
                              "wrong size, so the original vertices are lost");
    } else if (!readBack) {
        note = QStringLiteral("the face was not restored: the vertex buffer could not be read "
                              "back, so it is not known whether the face still holds the zeros "
                              "written by this module");
    } else if (!stillCollapsed) {
        note = QStringLiteral("the face was left alone: it no longer holds the zeros written by "
                              "this module, so another writer has changed it since");
    } else {
        cube->m_vertexBuffer.write(byteOffset, savedFace.data(), static_cast<int>(faceBytes));
        note = QStringLiteral("the sixth face is back");
    }
    cube->m_vertexBuffer.release();

    // The claim is dropped only when the displacement is over, and that is not
    // the same as this function having run. When the face was restored, or
    // when the region no longer holds the zeros written by this module, the
    // displacement made by this module has ended. When the originals could
    // not be recovered and the region is still collapsed, the displacement is
    // still in effect, and dropping the claim would report a free region that
    // is not free; the next module to take it would then save those zeros as
    // the originals. When the buffer could not be read back, this function
    // cannot tell whether the region still holds its zeros, and it keeps the
    // claim for the same reason.
    //
    // This function does not drop the bytes. Whether this restore worked has
    // to be checked from outside this module, and dropping the bytes would
    // destroy the only good copy exactly when a bad restore made it important.
    const bool displacementOver = readBack && (!stillCollapsed || stashed == faceBytes);
    if (displacementOver) {
        host->stash_drop(host->agent_context, jack->claimKey.constData());
    } else {
        note += readBack
            ? QStringLiteral("; the claim is kept, because the region is still displaced, "
                             "and another module must not take it")
            : QStringLiteral("; the claim is kept, because the region may still be displaced, "
                             "and another module must not take it");
    }

    jack->shellArray.destroy();
    jack->shellBuffer.destroy();
    jack->springArray.destroy();
    jack->springBuffer.destroy();
    jack->springIndexBuffer.destroy();
    jack->sphereArray.destroy();
    jack->sphereBuffer.destroy();
    jack->sphereIndexBuffer.destroy();
    delete jack;
    jack = nullptr;
    removeCharts();
    cube->update();
}

void syncToggleAction()
{
    if (toggleAction != nullptr) {
        const QSignalBlocker blocker(toggleAction);
        toggleAction->setChecked(jack != nullptr);
    }
}

// Returns false only when an install was asked for and failed. On removal the
// message reports what became of the face, and it is not an error.
bool setJackEnabled(CubeWidget* cube,
                    const bool enabled,
                    const RuntimeAgentHost* host,
                    QString& message)
{
    if (enabled == (jack != nullptr)) {
        return true;
    }
    bool installed = true;
    if (enabled) {
        installed = installJack(cube, rememberedFace, host, message);
    } else {
        removeJack(cube, host, message);
    }
    syncToggleAction();
    return installed;
}

void ensureToggleAction(CubeWidget* cube, const RuntimeAgentHost* host)
{
    if (toggleAction != nullptr) {
        return;
    }
    // Keep a copy of the whole host instead of picking fields out of it. The
    // callbacks are the host's own functions, and agent_context is documented
    // as valid for the life of the process; only invocation_context belongs to
    // the call that is ending, so it is the one field cleared. A partial
    // struct rebuilt here would leave the newer callbacks null while its
    // struct_size reported them as present.
    RuntimeAgentHost menuHost = *host;
    menuHost.invocation_context = nullptr;

    toggleAction = scene_toggle::install(
        cube,
        QStringLiteral("actionJackInTheBox"),
        QStringLiteral("&Jack in the box"),
        QStringLiteral("Ctrl+Shift+J"),
        [cube, menuHost](const bool enabled) {
            // The menu runs on the GUI thread without a current context, and
            // installing and removing both need one, so the work is queued for
            // the next frame. When the cube's own context is already current,
            // the change runs at once.
            if (scene_toggle::ownContextIsCurrent(cube)) {
                QString reason;
                if (!setJackEnabled(cube, enabled, &menuHost, reason)) {
                    // Without the log entry, a refused install would only show
                    // as a checkbox snapping back, and the reason would be lost.
                    menuHost.log(menuHost.agent_context, RUNTIME_AGENT_LOG_WARNING,
                                 reason.toLocal8Bit().constData());
                }
                return;
            }
            cube->enqueueRenderCallback([cube, enabled, menuHost] {
                QString deferred;
                if (!setJackEnabled(cube, enabled, &menuHost, deferred)) {
                    menuHost.log(menuHost.agent_context, RUNTIME_AGENT_LOG_WARNING,
                                 deferred.toLocal8Bit().constData());
                }
            });
        });
    syncToggleAction();
}

int faceIndexFromName(const QString& name, bool& recognized)
{
    recognized = true;
    for (std::size_t index = 0; index < cubeFaces.size(); ++index) {
        if (name.compare(QString::fromLatin1(cubeFaces[index].name), Qt::CaseInsensitive) == 0) {
            return static_cast<int>(index);
        }
    }
    recognized = false;
    return 0;
}

// release() removes the opening and everything in it and puts the widget's
// own face vertices back. The descriptor declares it, so a caller can ask
// whether this module can be released and gets an error, and not silence,
// when it cannot be.
//
// Destroying the GL objects needs this widget's context current. The render
// executor runs release() inside the cube's paint, where the context is
// current (ownContextIsCurrent in scene_toggle.h tells when it is). Deferring
// the work to the next frame would let release() report completion before the
// face is back, and a handover ordered after that completion would hand the
// next generation the zeroed vertices. So release() refuses when the context
// is not current, and it does not defer.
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
    if (jack == nullptr) {
        host->complete_json(host->invocation_context,
                            "{\"removed\":false,\"note\":\"the module was not installed\"}");
        return;
    }
    if (!scene_toggle::ownContextIsCurrent(cube)) {
        host->fail(host->invocation_context,
                   "the widget's OpenGL context is not current; release this module with "
                   "executor=render so the face is back before this reports completion");
        return;
    }

    QString note;
    setJackEnabled(cube, false, host, note);
    const QJsonObject result{
        {QStringLiteral("removed"), true},
        {QStringLiteral("note"), note},
    };
    host->complete_json(host->invocation_context,
                        QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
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
    if (QOpenGLContext::currentContext() == nullptr) {
        host->fail(host->invocation_context,
                   "there is no current OpenGL context; use executor=render");
        return;
    }

    const QJsonObject request =
        QJsonDocument::fromJson(QByteArray(host->request_json(host->invocation_context))).object();
    ensureToggleAction(cube, host);

    QString tuningError;
    if (!retune(request, tuningError)) {
        host->fail(host->invocation_context, tuningError.toLocal8Bit().constData());
        return;
    }

    const auto complete = [host](QJsonObject result) {
        result.insert(QStringLiteral("menuToggle"), toggleAction != nullptr);
        result.insert(QStringLiteral("tuning"), describeTuning());
        result.insert(QStringLiteral("chart"), charts != nullptr);
        if (jack != nullptr) {
            result.insert(QStringLiteral("passes"), static_cast<int>(jack->passCount));
        }
        host->complete_json(host->invocation_context,
                            QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
    };

    // restore (or remove) always removes the jack, and toggle switches it to
    // the other state.
    const bool takeOff = request.value(QStringLiteral("restore")).toBool()
        || request.value(QStringLiteral("remove")).toBool()
        || (request.value(QStringLiteral("toggle")).toBool() && jack != nullptr);
    if (takeOff) {
        if (jack == nullptr) {
            complete(QJsonObject{
                {QStringLiteral("removed"), false},
                {QStringLiteral("note"), QStringLiteral("the open side was not installed")},
            });
            return;
        }
        QString note;
        setJackEnabled(cube, false, host, note);
        complete(QJsonObject{
            {QStringLiteral("removed"), true},
            {QStringLiteral("note"), note},
        });
        return;
    }

    int requestedFace = rememberedFace;
    if (request.contains(QStringLiteral("side"))) {
        bool recognized = false;
        requestedFace = faceIndexFromName(request.value(QStringLiteral("side")).toString(),
                                          recognized);
        if (!recognized) {
            host->fail(host->invocation_context,
                       "side must be one of front, back, left, right, top, bottom");
            return;
        }
    }

    // Moving the opening means putting the old face back first, so a re-run with
    // a different side does not leave two holes.
    if (jack != nullptr && requestedFace != jack->openFace) {
        QString note;
        setJackEnabled(cube, false, host, note);
    }
    rememberedFace = requestedFace;

    // The charts belong to an installed jack, so this runs once the jack is
    // installed.
    const auto applyChart = [&request, cube] {
        if (!request.contains(QStringLiteral("chart"))) {
            return;
        }
        if (!request.value(QStringLiteral("chart")).toBool()) {
            removeCharts();
        } else if (charts == nullptr) {
            charts = new response_chart::Charts(cube);
        }
    };

    if (jack != nullptr) {
        applyChart();
        complete(QJsonObject{
            {QStringLiteral("installed"), true},
            {QStringLiteral("side"),
             QString::fromLatin1(cubeFaces[static_cast<std::size_t>(jack->openFace)].name)},
            {QStringLiteral("note"), QStringLiteral("the jack in the box was already installed")},
        });
        return;
    }

    QString error;
    if (!setJackEnabled(cube, true, host, error)) {
        host->fail(host->invocation_context, error.toLocal8Bit().constData());
        return;
    }
    applyChart();

    complete(QJsonObject{
        {QStringLiteral("installed"), true},
        {QStringLiteral("connectionValid"), static_cast<bool>(drawConnection)},
        {QStringLiteral("side"),
         QString::fromLatin1(cubeFaces[static_cast<std::size_t>(jack->openFace)].name)},
        {QStringLiteral("hollowedVertices"), 6},
        {QStringLiteral("interiorTriangles"), jack->shellVertexCount / 3},
        {QStringLiteral("springTriangles"), jack->springIndexCount / 3},
        {QStringLiteral("headTriangles"), jack->sphereIndexCount / 3},
        {QStringLiteral("event"), QStringLiteral("jack.popped")},
    });
}

const RuntimeAgentSnippet descriptor{
    RUNTIME_AGENT_ABI,
    sizeof(RuntimeAgentSnippet),
    "hollow one side of the cube and hide a jack in the box in it",
    &run,
    &release,
};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet*
runtime_agent_snippet_init()
{
    return &descriptor;
}
