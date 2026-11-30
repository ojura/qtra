// Animates the cube to whatever the machine is playing.
//
// This snippet changes the application in two places at once, because the two
// halves of the effect are computed in different places:
//
//   - The step function produces the cube's own angle, tint and scale, and the
//     widget calls it once per animation tick. Writing m_tint from a draw hook
//     would have no effect: advanceAnimation() overwrites all three from the
//     step's output before the next paintGL() reads them. The beat's punch and
//     colour flash therefore come from a replacement step function.
//   - The shared scene (include/demo/scene.h) prepares the geometry once
//     after paintGL() has drawn the cube, and then draws the glows in clipped
//     intervals of view depth, so the depth of the cube and of the actors hides
//     rings and particles consistently.
//
// The audio itself is captured and analysed on a separate thread;
// audio_analysis.h explains why that thread is not joined.
//
// {"toggle": true} switches it on or off, {"restore": true} removes it, and
// the Cube menu gets a "Beat visualizer" entry like the other scene snippets.

#include "agent/drawing_generation.h"
#include "audio_draw.h"
#include "audio_analysis.h"
#include "audio_acts.h"
#include "audio_waterfall.h"
#include "cube_widget.h"
#include "demo/scene.h"
#include "agent/module_handover.h"
#include "scene_toggle.h"

#include <QApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QFile>
#include <QMatrix4x4>
#include <QMetaObject>
#include <QOpenGLBuffer>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QOpenGLShaderProgram>
#include <QOpenGLVertexArrayObject>
#include <QPointer>
#include <QSignalBlocker>
#include <QThread>
#include <QVector3D>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

namespace {
extern qtra::drawing::Runtime drawing;

constexpr float pi = 3.14159265358979323846F;

// The shockwave rings lie in the plane perpendicular to the cube's spin axis,
// so they look like they come off the cube's own motion, not like they are
// pasted over it. The axis is normalized here because building that plane's
// basis needs a unit vector, and the widget's constant is not normalized
// (cube_widget.h).
const QVector3D spinAxis = QVector3D(cubeSpinAxis[0], cubeSpinAxis[1], cubeSpinAxis[2]).normalized();

constexpr int barCount = audio_analysis::bandCount;

// Radii are given in units of the vertical half-frame at the cube's depth,
// 5.4 * tan(22.5 deg) = 2.237 world units. The horizontal half-frame is that
// times the aspect ratio, so a ring drawn with x scaled by the aspect is a
// circle on screen and uses the width and the height equally. A circle in world
// units would instead be limited by the height and leave the sides empty.
constexpr float ringInnerRadius = 1.42F;
constexpr float barMaxLength = 0.74F;
// Wide enough that the ring looks like separate bars and not like a filled
// annulus with a bumpy edge.
constexpr float barGapDegrees = 1.05F;

// The cube spans +/-1 with a half-diagonal of sqrt(3). That fills 77% of the
// vertical half-frame and leaves too little room to draw a rig in. The
// visualizer therefore reframes the shot: the cube sits at this scale while
// the effect is on, and the kick's punch is added on top.
constexpr float cubeBaseScale = 0.72F;

// Kick onsets throw a ring, and every other onset sheds a shell. That split
// gives the two light temperatures a meaning.
constexpr int maxShockwaves = 3;
constexpr int ringSegments = 72;

constexpr int maxShells = 4;
constexpr float shellFrom = 1.06F;
// At full inflation the shell's half-diagonal is shellTo * cubeBaseScale *
// sqrt(3) = 2.12 against a half-frame of 2.24, so a shell finishes inside the
// frame. A shell clipped by the frame edge would look like a cage around the
// scene and not like a skin shed by the cube.
constexpr float shellTo = 1.70F;

constexpr int particleCount = 320;

// The cube rests dimmer than the application draws it, and every onset snaps
// it to full. A beat then lights the cube up. With a full resting tint, a beat
// could only make an already bright cube slightly brighter.
constexpr float tintRest = 0.82F;
constexpr float tintSleep = 0.55F;

// The spring is underdamped, about 4 Hz with a damping ratio of 0.35: the peak
// comes roughly 60 ms after the hit, the scale dips once below rest, and it
// has settled by 450 ms.
constexpr float scaleFrequency = 26.0F;
constexpr float scaleStiffness = scaleFrequency * scaleFrequency;
constexpr float scaleDamping = 2.0F * 0.35F * scaleFrequency;

// ---------------------------------------------------------------------------
// State shared by the step function and the draw hook.
//
// Both run on the GUI thread, the step from the animation timer and the draw
// from paintGL(), so plain globals do not need synchronisation between them.
// The analyzer is the only object used from two threads, and it has its own
// mutex.
// ---------------------------------------------------------------------------

std::shared_ptr<audio_analysis::Analyzer> analyzer;

// The step function is a bare C function pointer without user data, so its
// state has to be in a global.
struct StepDrive {
    // The scale follows a spring, not a decaying envelope. A decaying
    // envelope peaks in the same frame as the hit and then only falls, and
    // that looks like a step; a spring given a velocity overshoots, dips once
    // below rest and settles, and that looks like something being struck.
    float scaleOffset = 0.0F;
    float scaleVelocity = 0.0F;

    float tintLevel = tintRest;
    float spinBoost = 0.0F;
    float warmth = 0.0F;
    float sleepiness = 0.0F;
    float silentSeconds = 0.0F;
    std::uint64_t seenBeats = 0;
    std::uint64_t seenKicks = 0;
    bool active = false;
};
StepDrive drive;

struct Shockwave {
    float radius = 0.0F;
    float speed = 0.0F;
    float life = 0.0F;
    float strength = 0.0F;
    float decayRate = 1.3F;
};

// A wireframe copy of the cube, frozen at the cube's angle and scale at the
// moment of the onset, inflating away from the cube. The cube keeps turning
// inside, so the gap between shell and cube shows the time since that beat.
struct Shell {
    float elapsed = 0.0F;
    float lifespan = 0.55F;
    float angleAtHit = 0.0F;
    float scaleAtHit = 1.0F;
    float strength = 0.0F;
    float centroid = 0.5F;
    bool active = false;
};

struct Particle {
    QVector3D position;
    QVector3D velocity;
    float brightness = 0.0F;
    // Each particle has its own resting radius. A single target radius for
    // the whole field would pull the seeded volume into one thin shell within
    // seconds, and a shell projects to a bright rim at the edges of the frame
    // and not to dust in a room.
    float homeRadius = 2.5F;
    float phase = 0.0F;
    // Each particle has its own rate as well as its own phase. One shared
    // frequency would look like the whole field breathing together; a sparkle
    // needs the particles to be independent.
    float twinkleRate = 2.7F;
};

// One vertex format for every triangle drawn by this snippet. Positions are
// already in view space, so the only transform left is the projection: the
// bars face the camera and the rings sit in a world-space plane, and computing
// both on the CPU takes one buffer and one draw call instead of two of each.
using Vertex = audio_acts::Vertex;

struct PointVertex {
    float x, y, z;
    float r, g, b, a;
    float size;
};

constexpr auto glowVertexShader = R"glsl(
#version 330 core
layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec4 inColor;
uniform mat4 projection;
out vec4 vertexColor;

void main()
{
    vertexColor = inColor;
    gl_Position = projection * vec4(inPosition, 1.0);
}
)glsl";

constexpr auto glowFragmentShader = R"glsl(
#version 330 core
in vec4 vertexColor;
out vec4 fragmentColor;

void main()
{
    if (sceneOutsideDepthSlice()) discard;
    fragmentColor = vertexColor;
}
)glsl";

constexpr auto pointVertexShader = R"glsl(
#version 330 core
layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec4 inColor;
layout(location = 2) in float inSize;
uniform mat4 projection;
out vec4 vertexColor;

void main()
{
    vertexColor = inColor;
    vec4 clip = projection * vec4(inPosition, 1.0);
    gl_Position = clip;
    gl_PointSize = inSize / max(clip.w, 0.25);
}
)glsl";

constexpr auto pointFragmentShader = R"glsl(
#version 330 core
in vec4 vertexColor;
out vec4 fragmentColor;

void main()
{
    if (sceneOutsideDepthSlice()) discard;
    // Round, soft-edged sprite. Squaring the falloff keeps the core bright and
    // the edge from looking like a disc with a hard rim.
    float radius = length(gl_PointCoord - vec2(0.5)) * 2.0;
    float falloff = clamp(1.0 - radius, 0.0, 1.0);
    fragmentColor = vec4(vertexColor.rgb, vertexColor.a * falloff * falloff);
}
)glsl";

struct VizState {
    QOpenGLContext* owner = nullptr;
    QPointer<scene::Scene> scene;
    QPointer<QObject> renderOwner;
    QMatrix4x4 preparedProjection;
    bool prepared = false;
    bool preparedRing = false;

    QOpenGLShaderProgram glowProgram;
    QOpenGLBuffer glowBuffer{QOpenGLBuffer::VertexBuffer};
    QOpenGLVertexArrayObject glowArray;

    QOpenGLShaderProgram pointProgram;
    QOpenGLBuffer pointBuffer{QOpenGLBuffer::VertexBuffer};
    QOpenGLVertexArrayObject pointArray;

    // The waterfall's quad and its history texture (audio_waterfall.h).
    // waterHead is the history's head when the texture was last brought up
    // to date, and -2 while the texture does not hold the history, as before
    // the waterfall's first frame and while another style is drawn.
    QOpenGLShaderProgram waterProgram;
    QOpenGLBuffer waterBuffer{QOpenGLBuffer::VertexBuffer};
    QOpenGLVertexArrayObject waterArray;
    GLuint waterTexture = 0;
    audio_waterfall::Cells waterCells;
    int waterHead = -2;
    bool preparedWaterfall = false;
    float preparedDrift = 0.0F;

    std::vector<Vertex> triangles;
    std::vector<PointVertex> points;
    audio_acts::History history;

    std::array<Shockwave, maxShockwaves> shockwaves{};
    std::array<Shell, maxShells> shells{};
    std::vector<Particle> particles;

    float clock = 0.0F;
    float lastPuff = -10.0F;
    float lastKickAt = -10.0F;
    float roomLight = 0.0F;

    // The step function owns the cube's own state; these fields hold only the
    // state needed by the drawn layers.
    std::uint64_t seenBeats = 0;
    std::uint64_t seenKicks = 0;
    float flash = 0.0F;

    std::chrono::steady_clock::time_point lastFrame = std::chrono::steady_clock::now();

    // The binding made by the host for this module, and the displaced
    // function. Releasing the binding restores the entry: the host decides
    // afterwards which function is reached through the entry, so a
    // replacement bound after this one is not overwritten.
    std::uint64_t binding = 0;
    void* previousStep = nullptr;

    std::uint64_t framesDrawn = 0;
    std::uint64_t backgroundDraws = 0;
    std::uint64_t sliceDraws = 0;
};

VizState* viz = nullptr;
QMetaObject::Connection hideCubeConnection;
QAction* toggleAction = nullptr;
RuntimeAgentHost hookHost{};
bool hookHostValid = false;
QString lastDeviceName;
bool emitBeatEvents = true;
enum class VisualStyle { Ring, City, Waterfall };
VisualStyle visualStyle = VisualStyle::Ring;
QString visualStateFile;
// The dotted path, inside that file, of the field that contains the style's
// name, such as "scene.audioStyle". The caller that owns the file's format
// supplies the path.
QString visualStyleKey;
QString visualStateError;
std::chrono::steady_clock::time_point nextStyleRead{};

QString styleName()
{
    if (visualStyle == VisualStyle::City) return QStringLiteral("city");
    if (visualStyle == VisualStyle::Waterfall) return QStringLiteral("waterfall");
    return QStringLiteral("ring");
}

bool selectStyle(const QString& name)
{
    if (name == QStringLiteral("ring")) visualStyle = VisualStyle::Ring;
    else if (name == QStringLiteral("city")) visualStyle = VisualStyle::City;
    else if (name == QStringLiteral("waterfall")) visualStyle = VisualStyle::Waterfall;
    else return false;
    return true;
}

// Writes the handover again once this generation has come up. It is defined
// with the handover below.
void keepHandoverCurrent();

void readVisualState()
{
    if (visualStateFile.isEmpty()) return;
    const auto now = std::chrono::steady_clock::now();
    if (now < nextStyleRead) return;
    nextStyleRead = now + std::chrono::milliseconds(500);
    QFile file(visualStateFile);
    if (!file.open(QIODevice::ReadOnly)) {
        visualStateError = file.errorString();
        return;
    }
    QJsonParseError error;
    const QJsonObject object = QJsonDocument::fromJson(file.readAll(),&error).object();
    if (error.error != QJsonParseError::NoError) {
        visualStateError = error.errorString();
        return;
    }
    if (visualStyleKey.isEmpty()) {
        visualStateError = QStringLiteral("styleKey does not refer to a field of the state file");
        return;
    }
    QJsonValue value = object;
    for (const QString& part : visualStyleKey.split(QLatin1Char('.'), Qt::SkipEmptyParts))
        value = value.toObject().value(part);
    const QString requested = value.toString();
    const VisualStyle before = visualStyle;
    if (!requested.isEmpty() && !selectStyle(requested)) {
        visualStateError = QStringLiteral("Unknown style at ") + visualStyleKey + QStringLiteral(": ") + requested;
        return;
    }
    visualStateError.clear();
    // The handover contains the style drawn by this generation, and the state
    // file has just changed that style.
    if (visualStyle != before) keepHandoverCurrent();
}

// ---------------------------------------------------------------------------
// Colour
// ---------------------------------------------------------------------------

// The cube's six faces are fully saturated primaries and are meant to stay the
// only real colour on screen. So the elements drawn around it do not get hues
// of their own: everything is near-white light at one of two temperatures,
// warm amber for low-frequency events and ice blue for high ones. The scene
// then looks like the cube being lit, and not like more coloured objects
// competing with it.
QVector3D lightTemperature(const float centroid)
{
    const QVector3D amber(1.00F, 0.78F, 0.54F);
    const QVector3D ice(0.62F, 0.84F, 1.00F);
    const float blend = std::clamp(centroid, 0.0F, 1.0F);
    return amber * (1.0F - blend) + ice * blend;
}

// The same two temperatures for the layers drawn dim. Additive light at low
// alpha over near-black loses its hue: both colours above end up grey, one
// warm and one cool, and the colour code becomes unreadable. Pulling the dim
// end toward saturation restores the distinction. Hot metal also glows more
// saturated when it is dimmer, so the result looks like physics and not like
// a correction.
QVector3D ambientTemperature(const float centroid)
{
    const QVector3D amber(1.00F, 0.62F, 0.28F);
    const QVector3D ice(0.45F, 0.75F, 1.00F);
    const float blend = std::clamp(centroid, 0.0F, 1.0F);
    return amber * (1.0F - blend) + ice * blend;
}

// ---------------------------------------------------------------------------
// The cube's own motion, as the replacement step function
// ---------------------------------------------------------------------------

CubeStepOutput audioStep(const CubeStepInput* input) noexcept
{
    CubeStepOutput output{};
    if (input == nullptr) {
        return output;
    }

    float delta = input->delta_seconds;
    delta = delta > 0.0F ? std::min(delta, 0.1F) : 0.0F;

    audio_analysis::Frame frame;
    const bool haveAudio = analyzer != nullptr;
    if (haveAudio) {
        frame = analyzer->snapshot();
    }

    if (haveAudio) {
        // The scale reacts to onsets and not to levels. Bass energy is present
        // almost all the time in most music, so a scale computed from it gives
        // a cube that is always slightly off its rest size and never visibly
        // hits anything. A kick onset is a discrete event, and a spring struck
        // by one looks like rhythm.
        if (frame.kickCount != drive.seenKicks) {
            drive.seenKicks = frame.kickCount;
            // The curve makes a weak hit barely visible and a strong one clear.
            // Without it, every hit would arrive at much the same size.
            const float shaped = std::pow(std::clamp(frame.kickStrength / 1.5F, 0.0F, 1.0F), 1.4F);
            drive.scaleVelocity += 0.6F + 4.8F * shaped;
        }
        if (frame.beatCount != drive.seenBeats) {
            drive.seenBeats = frame.beatCount;
            const float amount = std::clamp(0.4F + 0.6F * frame.beatStrength, 0.0F, 1.6F);
            // Slight overshoot past full on the hardest hits only.
            drive.tintLevel = std::max(drive.tintLevel, 1.0F + 0.14F * std::max(amount - 1.0F, 0.0F));
            // The beat adds to the angular velocity and does not jump the
            // angle. A jump in the angle looks like a dropped frame, and an
            // increase in the rate looks like eagerness.
            const float centroidWeight = 0.35F + 0.65F * frame.beatCentroid;
            drive.spinBoost = std::max(drive.spinBoost, 110.0F * std::min(amount, 1.2F) * centroidWeight);
            drive.silentSeconds = 0.0F;
        }
        // The colour changes slowly, so it looks like the piece of music has a
        // colour, and not like one more thing flickering.
        const float target = std::clamp(frame.bass - frame.treble * 0.8F, -1.0F, 1.0F);
        drive.warmth += (target - drive.warmth) * std::min(1.0F, delta * 1.2F);

        drive.silentSeconds = frame.silent ? drive.silentSeconds + delta : 0.0F;
    }

    // Two seconds of silence dim the cube and let it slow down. The first
    // onset after that snaps it back, so the scene gets its wake-up for free,
    // without a script.
    const float sleepTarget = drive.silentSeconds > 2.0F ? 1.0F : 0.0F;
    drive.sleepiness += (sleepTarget - drive.sleepiness) * std::min(1.0F, delta * 1.4F);

    const auto decay = [delta](float& value, const float perSecond) {
        value *= std::exp(-perSecond * delta);
        if (value < 1.0e-4F) {
            value = 0.0F;
        }
    };
    decay(drive.spinBoost, 2.9F);

    // Spring: the hit above set a velocity, and this code integrates it.
    drive.scaleVelocity +=
        (-scaleStiffness * drive.scaleOffset - scaleDamping * drive.scaleVelocity) * delta;
    drive.scaleOffset += drive.scaleVelocity * delta;

    const float restingSpin = input->angular_velocity_degrees_per_second
        * (1.0F - 0.4F * drive.sleepiness);
    output.angle_degrees = input->angle_degrees + (restingSpin + drive.spinBoost) * delta;

    output.scale = cubeBaseScale * std::clamp(1.0F + drive.scaleOffset, 0.86F, 1.18F);

    // The tint multiplies the face colours. A resting tint below 1 makes the
    // snap to full on an onset visible.
    const float rest = tintRest + (tintSleep - tintRest) * drive.sleepiness;
    drive.tintLevel += (rest - drive.tintLevel) * std::min(1.0F, delta * 4.0F);
    const float level = drive.tintLevel;
    output.tint_r = level * (1.0F + 0.10F * std::max(drive.warmth, 0.0F));
    output.tint_g = level;
    output.tint_b = level * (1.0F + 0.12F * std::max(-drive.warmth, 0.0F));
    return output;
}

// ---------------------------------------------------------------------------
// Geometry, all emitted in view space
// ---------------------------------------------------------------------------

void addQuad(std::vector<Vertex>& out,
             const QVector3D& a,
             const QVector3D& b,
             const QVector3D& c,
             const QVector3D& d,
             const QVector3D& colour,
             const float alpha)
{
    const auto push = [&out, &colour, alpha](const QVector3D& p) {
        out.push_back(Vertex{p.x(), p.y(), p.z(),
                             colour.x(), colour.y(), colour.z(), alpha});
    };
    push(a);
    push(b);
    push(c);
    push(a);
    push(c);
    push(d);
}

// Adds a quad with different alphas on its two edges, so it fades across its
// width. addQuad gives every corner the same alpha, and a tail needs a fade.
void addGradientQuad(std::vector<Vertex>& out,
                     const QVector3D& a,
                     const QVector3D& b,
                     const QVector3D& c,
                     const QVector3D& d,
                     const QVector3D& colour,
                     const float alphaAB,
                     const float alphaCD)
{
    const auto push = [&out, &colour](const QVector3D& p, const float alpha) {
        out.push_back(Vertex{p.x(), p.y(), p.z(),
                             colour.x(), colour.y(), colour.z(), alpha});
    };
    push(a, alphaAB);
    push(b, alphaAB);
    push(c, alphaCD);
    push(a, alphaAB);
    push(c, alphaCD);
    push(d, alphaCD);
}

// Adds a line drawn as a camera-facing ribbon, so its width is set in pixels
// and the line stays readable at any depth.
//
// Each line is drawn twice, as a wide faint halo under a narrow bright core.
// The pair makes a line look like it glows instead of like a pale polygon, and
// it costs one extra quad.
void addGlowLine(std::vector<Vertex>& out,
                 const QVector3D& a,
                 const QVector3D& b,
                 const float pixelScale,
                 const QVector3D& colour,
                 const float alpha,
                 const float coreWidth)
{
    const QVector3D along = b - a;
    if (along.lengthSquared() < 1.0e-9F) {
        return;
    }
    const QVector3D direction = along.normalized();
    // The camera sits at the origin in view space, so this vector points from
    // the middle of the edge back at the camera.
    const QVector3D midpoint = (a + b) * 0.5F;
    QVector3D across = QVector3D::crossProduct(direction, (-midpoint).normalized());
    if (across.lengthSquared() < 1.0e-6F) {
        across = QVector3D::crossProduct(direction, QVector3D(0.0F, 1.0F, 0.0F));
    }
    across.normalize();

    const float worldPerPixel = pixelScale * std::abs(midpoint.z());
    const auto ribbon = [&](const float pixels, const float weight) {
        const QVector3D offset = across * (0.5F * pixels * worldPerPixel);
        addQuad(out, a - offset, b - offset, b + offset, a + offset, colour, alpha * weight);
    };
    ribbon(coreWidth * 4.3F, 0.17F);
    ribbon(coreWidth, 1.0F);
}

// Builds the shed shells: a wireframe copy of the cube per onset, frozen in the
// cube's pose at the moment of the hit and inflating away from the cube.
void buildShells(std::vector<Vertex>& out, const VizState& state, const float pixelScale)
{
    static const std::array<QVector3D, 8> corners{
        QVector3D(-1.0F, -1.0F, -1.0F), QVector3D(1.0F, -1.0F, -1.0F),
        QVector3D(1.0F, 1.0F, -1.0F),   QVector3D(-1.0F, 1.0F, -1.0F),
        QVector3D(-1.0F, -1.0F, 1.0F),  QVector3D(1.0F, -1.0F, 1.0F),
        QVector3D(1.0F, 1.0F, 1.0F),    QVector3D(-1.0F, 1.0F, 1.0F),
    };
    static const std::array<std::pair<int, int>, 12> edges{{
        {0, 1}, {1, 2}, {2, 3}, {3, 0},
        {4, 5}, {5, 6}, {6, 7}, {7, 4},
        {0, 4}, {1, 5}, {2, 6}, {3, 7},
    }};

    for (const Shell& shell : state.shells) {
        if (!shell.active) {
            continue;
        }
        const float t = std::clamp(shell.elapsed / shell.lifespan, 0.0F, 1.0F);
        // A shell fades on a gentler curve than the rings: it should still be
        // visible halfway through its life, because the offset from the cube
        // is easiest to see then.
        const float fade = std::pow(1.0F - t, 1.5F);
        // The alpha at birth stays under 1, because any value above 1 is
        // clamped when blending, and every shell would then arrive at the same
        // brightness. The strength goes into the line width instead, and the
        // line width is not clamped that way.
        const float alpha = fade * (0.5F + 0.5F * std::clamp(shell.strength, 0.0F, 1.0F));
        const float coreWidth = 1.5F + 1.5F * std::clamp(shell.strength, 0.0F, 1.0F);
        const QVector3D colour = lightTemperature(shell.centroid);

        // Draw two ghosts at earlier points of this shell's own inflation
        // curve, then the shell itself. Within a single frame the shell then
        // visibly leaves the cube, and it does not look like a box that is
        // merely larger than in the last frame. The trail is computed from the
        // curve that produced it, so it does not need a memory of past frames
        // or a framebuffer to accumulate them.
        constexpr std::array<float, 3> ghostSecondsBack{0.050F, 0.025F, 0.0F};
        constexpr std::array<float, 3> ghostWeight{0.18F, 0.40F, 1.0F};

        for (int pass = 0; pass < 3; ++pass) {
            const float when = std::max(shell.elapsed - ghostSecondsBack[pass], 0.0F);
            const float ghostT = std::clamp(when / shell.lifespan, 0.0F, 1.0F);
            // Ease out: the shell leaps off the cube and then coasts, and that
            // ties the movement to the instant of the hit. An even spread over
            // the shell's life would not.
            const float eased = 1.0F - std::pow(1.0F - ghostT, 3.0F);
            const float inflate = shellFrom + (shellTo - shellFrom) * eased;

            QMatrix4x4 model;
            model.rotate(shell.angleAtHit, spinAxis);
            model.scale(shell.scaleAtHit * inflate);

            std::array<QVector3D, 8> view{};
            for (int corner = 0; corner < 8; ++corner) {
                const QVector3D world = model.map(corners[corner]);
                view[corner] = QVector3D(world.x(), world.y(), world.z() - cubeViewDistance);
            }
            // The ghosts are thinner as well as fainter, so the trail tapers
            // back toward the shell's origin and does not look like three
            // separate wireframes.
            const float width = coreWidth * (0.55F + 0.45F * ghostWeight[pass]);
            for (const auto& edge : edges) {
                addGlowLine(out, view[edge.first], view[edge.second], pixelScale, colour,
                            alpha * ghostWeight[pass], width);
            }
        }
    }
}

// Builds a mirrored pair of arcs, not one sweep all the way round: the bass is
// at the bottom, and the spectrum climbs both sides to meet at the top. The
// symmetry makes the ring look arranged and not merely circular.
void buildSpectrumRing(std::vector<Vertex>& out,
                       const audio_analysis::Frame& frame,
                       const float flash,
                       const float aspect)
{
    // Each side sweeps a full half-circle, from the bass at the bottom to the
    // top. The mirroring makes the ring look arranged and not like a strip
    // bent into a circle.
    constexpr float span = 180.0F;
    constexpr float step = span / static_cast<float>(barCount);
    constexpr float halfWidth = 0.5F * step - 0.5F * barGapDegrees;

    for (int band = 0; band < barCount; ++band) {
        const float position = static_cast<float>(band) / static_cast<float>(barCount - 1);
        const float level = frame.bands[band];

        // A minimum length, so the rig keeps its shape in silence. With plain
        // normalized dB, most bands of a busy mix are bunched near the top of
        // the range, and every bar ends up the same length. The curve pushes
        // the quiet bands back down and leaves the peaks as they are.
        const float shaped = std::pow(level, 1.7F);
        const float length = 0.04F + barMaxLength * shaped;
        const float outerRadius = ringInnerRadius + length;

        // The position along the spectrum selects the temperature, so the bass
        // end of the ring is amber and the treble end ice blue, the same
        // colours as the shapes thrown by onsets from those parts of the
        // spectrum.
        const QVector3D colour = ambientTemperature(position);
        // The ring is held dim and barely flashes. It is the largest continuous
        // element on the screen, and the events should show the beat: a rig
        // that brightens on every onset competes with the shell being born,
        // and then every element on the screen looks soft.
        const float alpha = std::clamp(0.10F + 0.90F * shaped, 0.0F, 1.0F)
            * (1.0F + 0.20F * std::min(flash, 1.0F)) * 0.38F;

        const auto point = [aspect](const float degrees, const float radius) {
            const float angle = degrees * pi / 180.0F;
            return QVector3D(std::cos(angle) * radius * aspect,
                             std::sin(angle) * radius,
                             -cubeViewDistance);
        };

        for (const int side : {-1, 1}) {
            const float centre = -90.0F + static_cast<float>(side) * position * span;
            addQuad(out,
                    point(centre - halfWidth, ringInnerRadius),
                    point(centre + halfWidth, ringInnerRadius),
                    point(centre + halfWidth, outerRadius),
                    point(centre - halfWidth, outerRadius),
                    colour,
                    alpha);
        }
    }
}

// Builds rings in the cube's plane of rotation, expanding outward through the
// scene. They are built in world space and then moved into view space by
// hand, so the cube hides the half of each ring that is behind it.
void buildShockwaves(std::vector<Vertex>& out, const VizState& state)
{
    QVector3D u = QVector3D::crossProduct(spinAxis, QVector3D(0.0F, 0.0F, 1.0F));
    if (u.lengthSquared() < 1.0e-4F) {
        u = QVector3D::crossProduct(spinAxis, QVector3D(0.0F, 1.0F, 0.0F));
    }
    u.normalize();
    const QVector3D v = QVector3D::crossProduct(spinAxis, u).normalized();

    for (const Shockwave& wave : state.shockwaves) {
        if (wave.life <= 0.0F) {
            continue;
        }
        // A ring thins as it grows and fades on a curve, not linearly, so it
        // leaves the frame instead of switching off inside it.
        const float fade = wave.life * wave.life;
        const float thickness = (0.006F + 0.022F * wave.life) * (0.5F + 0.5F * wave.strength);
        const float alpha = 1.15F * fade * std::clamp(wave.strength, 0.3F, 1.4F);
        // Rings belong to kicks, so they are always the warm temperature.
        const QVector3D colour = lightTemperature(0.10F);

        for (int segment = 0; segment < ringSegments; ++segment) {
            const float a0 = 2.0F * pi * static_cast<float>(segment)
                / static_cast<float>(ringSegments);
            const float a1 = 2.0F * pi * static_cast<float>(segment + 1)
                / static_cast<float>(ringSegments);

            const auto point = [&](const float angle, const float radius) {
                const QVector3D world = (u * std::cos(angle) + v * std::sin(angle)) * radius;
                return QVector3D(world.x(), world.y(), world.z() - cubeViewDistance);
            };

            // The tail trails inward, from the ring's position about an eighth
            // of a second ago up to the ring itself, fading to zero at the far
            // end. In a still frame an expanding ring looks the same as a
            // painted ellipse; the tail shows the direction of motion in the
            // shape, and it is computed from the speed that is already being
            // integrated, without a record of past frames.
            const float tailInner = std::max(wave.radius - wave.speed * 0.12F, 0.05F);
            addGradientQuad(out,
                            point(a0, tailInner),
                            point(a1, tailInner),
                            point(a1, wave.radius - thickness),
                            point(a0, wave.radius - thickness),
                            colour,
                            0.0F,
                            alpha * 0.5F);

            addQuad(out,
                    point(a0, wave.radius - thickness),
                    point(a1, wave.radius - thickness),
                    point(a1, wave.radius + thickness),
                    point(a0, wave.radius + thickness),
                    colour,
                    alpha);
        }
    }
}

void buildParticles(std::vector<PointVertex>& out,
                    std::vector<Vertex>& streaks,
                    const VizState& state,
                    const audio_analysis::Frame& frame,
                    const float flash,
                    const float pixelScale)
{
    const QVector3D colour = ambientTemperature(0.72F);
    for (const Particle& particle : state.particles) {
        const QVector3D view(particle.position.x(),
                             particle.position.y(),
                             particle.position.z() - cubeViewDistance);
        // The treble makes the particles shimmer, and every particle has its
        // own phase, so the field twinkles instead of pulsing as one object.
        // When the mix has little treble, the field sits almost still, and
        // that is intended: this layer has to look alive during a quiet
        // passage.
        const float twinkle =
            0.65F
            + 0.35F * std::sin(state.clock * particle.twinkleRate + particle.phase)
                * frame.treble;
        // The point size is divided by w, so a particle drifting close to the
        // camera would become a blob that fills the screen. Fading the
        // particles over the last couple of units keeps the field in the room
        // and out of the lens.
        const float nearFade = std::clamp(-view.z() / 2.5F, 0.0F, 1.0F);
        const float alpha = std::clamp(
            particle.brightness * twinkle * nearFade * (0.75F + 0.45F * flash), 0.0F, 1.0F);
        // A particle that still has velocity from a puff is drawn as a short
        // streak back along its own velocity, not as a dot. The puff then looks
        // like the field being pushed outward, as it is, and not like the dots
        // briefly getting brighter.
        const float speed = particle.velocity.length();
        if (speed > 0.55F) {
            const QVector3D from = particle.position - particle.velocity * 0.04F;
            addGlowLine(streaks,
                        QVector3D(from.x(), from.y(), from.z() - cubeViewDistance),
                        view,
                        pixelScale,
                        colour,
                        alpha * 0.8F,
                        1.2F);
        }

        out.push_back(PointVertex{view.x(), view.y(), view.z(),
                                  colour.x(), colour.y(), colour.z(), alpha,
                                  16.0F + 22.0F * particle.brightness});
    }
}

// Builds a radial lift of the background that follows the smoothed loudness,
// drawn as a fan at far depth, so the depth test lets it through only where
// the cube did not draw. Viewers do not look at it directly; it makes loud and
// quiet passages feel different and not only look different, and without it
// the scene sits on flat black.
void buildRoomLight(std::vector<Vertex>& out, const float intensity, const float aspect)
{
    if (intensity <= 0.002F) {
        return;
    }
    constexpr int segments = 44;
    constexpr float depth = 60.0F;
    // The fan reaches just past the top and bottom of the frame, so the
    // corners fall outside it and stay dark. That gives the vignette without
    // extra work.
    const float radius = depth * std::tan(22.5F * pi / 180.0F) * 1.08F;
    const QVector3D colour(0.09F, 0.12F, 0.20F);

    for (int segment = 0; segment < segments; ++segment) {
        const auto rim = [&](const int index) {
            const float angle = 2.0F * pi * static_cast<float>(index)
                / static_cast<float>(segments);
            return Vertex{std::cos(angle) * radius * aspect, std::sin(angle) * radius, -depth,
                          colour.x(), colour.y(), colour.z(), 0.0F};
        };
        out.push_back(Vertex{0.0F, 0.0F, -depth,
                             colour.x(), colour.y(), colour.z(), intensity});
        out.push_back(rim(segment));
        out.push_back(rim(segment + 1));
    }
}

// ---------------------------------------------------------------------------
// Per-frame update and draw
// ---------------------------------------------------------------------------

void advance(VizState& state,
             const audio_analysis::Frame& frame,
             const float delta,
             const CubeWidget* cube)
{
    state.clock += delta;

    // Kicks are handled before beats, so the beat below can check whether a
    // kick has just fired without guessing from the spectrum.
    if (frame.kickCount != state.seenKicks) {
        state.seenKicks = frame.kickCount;
        state.lastKickAt = state.clock;
        Shockwave* slot = &state.shockwaves[0];
        for (Shockwave& candidate : state.shockwaves) {
            if (candidate.life < slot->life) {
                slot = &candidate;
            }
        }
        slot->radius = 0.6F;
        slot->life = 1.0F;
        slot->strength = std::clamp(0.45F + 0.55F * frame.kickStrength, 0.3F, 1.5F);
        // The ring's life is clamped to the beat interval, as a shell's is, so
        // a ring is gone by about the time the next kick lands. Amber means "a
        // kick just happened" only while one ring at a time shows it.
        const float interval = frame.bpm > 20.0F ? 60.0F / frame.bpm : 0.8F;
        slot->decayRate = std::clamp(1.0F / (0.9F * interval), 1.0F, 2.6F);
        // The speed follows from the decay, so a ring reaches much the same
        // radius at any tempo and fades out before the frame edge, instead of
        // crossing the edge while it is still bright enough to look like a live
        // event.
        const float deathRadius = 1.85F + 0.30F * std::clamp(frame.kickStrength, 0.0F, 1.5F);
        slot->speed = (deathRadius - slot->radius) * slot->decayRate;
    }

    if (frame.beatCount != state.seenBeats) {
        state.seenBeats = frame.beatCount;
        state.flash = std::min(1.6F, state.flash + 0.5F + 0.45F * frame.beatStrength);

        // The detected beat is published as an ordinary agent event, so a
        // client can subscribe to the analysis without having to draw anything:
        //   agentctl.py events --prefix audio.
        if (emitBeatEvents && hookHostValid) {
            const QJsonObject payload{
                {QStringLiteral("strength"), frame.beatStrength},
                {QStringLiteral("centroid"), frame.beatCentroid},
                {QStringLiteral("bpm"), frame.bpm},
                {QStringLiteral("bass"), frame.bass},
                {QStringLiteral("treble"), frame.treble},
                {QStringLiteral("count"), static_cast<qint64>(frame.beatCount)},
            };
            hookHost.emit_event_json(
                hookHost.agent_context, "audio.beat",
                QJsonDocument(payload).toJson(QJsonDocument::Compact).constData());
        }

        // One event, one gesture. A kick triggers both detectors, so a shell
        // here would answer it a second time and teach the eye that the shapes
        // are decoration.
        //
        // The test is whether a kick fired, because a fired kick draws the
        // other shape. The position of the energy in the spectrum answers a
        // different question: an onset can be low and still miss the
        // 30-170 Hz kick band, usually a tom or a bass stab, and such an onset
        // needs its shell, or it would go undrawn. The window covers a kick
        // that lands one analysis hop before or after the beat; at 94 hops a
        // second that happens often.
        if (state.clock - state.lastKickAt > 0.07F) {
            // The oldest slot is reused, so in a dense passage the new shell
            // replaces the shell nearest to finishing and is still shown.
            Shell* slot = &state.shells[0];
            for (Shell& candidate : state.shells) {
                if (!candidate.active) {
                    slot = &candidate;
                    break;
                }
                if (candidate.elapsed / candidate.lifespan > slot->elapsed / slot->lifespan) {
                    slot = &candidate;
                }
            }
            slot->active = true;
            slot->elapsed = 0.0F;
            // The shell's life is clamped to the estimated beat interval, so
            // shells do not pile up at a fast tempo or leave a gap at a slow
            // one.
            const float interval = frame.bpm > 20.0F ? 60.0F / frame.bpm : 0.55F;
            slot->lifespan = std::clamp(0.85F * interval, 0.26F, 0.78F);
            // The pose is frozen here: the cube goes on turning, and the growing
            // offset between the two makes the shell look like a moment in the
            // past.
            slot->angleAtHit = cube->m_angleDegrees;
            slot->scaleAtHit = cube->m_scale;
            slot->strength = std::clamp(frame.beatStrength, 0.0F, 2.0F);
            slot->centroid = frame.beatCentroid;
        }

        // This puff is the dust field's one big gesture, and only the loudest
        // hits trigger it. If every beat pushed the field, it would churn all
        // the time, and the push would lose its meaning.
        if (frame.beatStrength > 0.9F && state.clock - state.lastPuff > 1.4F) {
            state.lastPuff = state.clock;
            for (Particle& particle : state.particles) {
                particle.velocity += particle.position.normalized() * 1.5F;
                particle.brightness = std::min(1.0F, particle.brightness + 0.55F);
            }
        }
    }

    // The room light rises fast and falls slowly, so it swells with a loud
    // passage and takes its time coming back, without following every bar.
    const float loudTarget = std::clamp(frame.loudness * 1.7F, 0.0F, 1.0F);
    state.roomLight += (loudTarget - state.roomLight)
        * std::min(1.0F, delta * (loudTarget > state.roomLight ? 3.3F : 0.7F));

    state.flash *= std::exp(-7.0F * delta);

    for (Shell& shell : state.shells) {
        if (!shell.active) {
            continue;
        }
        shell.elapsed += delta;
        if (shell.elapsed >= shell.lifespan) {
            shell.active = false;
        }
    }

    for (Shockwave& wave : state.shockwaves) {
        if (wave.life <= 0.0F) {
            continue;
        }
        wave.radius += wave.speed * delta;
        wave.life -= delta * wave.decayRate;
        if (wave.life < 0.0F) {
            wave.life = 0.0F;
        }
    }

    // A weak spring back toward the shell plus heavy drag: the field breathes
    // outward on a hit and drifts home, so quiet passages still have motion in
    // them, and the particles stay inside the frame.
    for (Particle& particle : state.particles) {
        const float radius = particle.position.length();
        const float target = particle.homeRadius;
        if (radius > 1.0e-3F) {
            const QVector3D inward = particle.position / radius;
            particle.velocity -= inward * (radius - target) * 2.2F * delta;
        }
        particle.velocity *= std::exp(-1.9F * delta);
        particle.position += particle.velocity * delta;
        particle.brightness *= std::exp(-1.1F * delta);
        particle.brightness = std::max(particle.brightness, 0.22F);
    }
}

// The scene calls this exactly once for each rendered host frame. A slice
// callback must not sample the analyzer, advance the envelopes or the
// history, or publish beat events.
void prepareFrame(CubeWidget* cube)
{
    if (viz == nullptr) {
        return;
    }
    VizState& state = *viz;
    state.prepared = false;
    QOpenGLContext* context = QOpenGLContext::currentContext();
    if (context == nullptr || context != state.owner) {
        return;
    }
    readVisualState();

    const auto now = std::chrono::steady_clock::now();
    float delta = std::chrono::duration<float>(now - state.lastFrame).count();
    state.lastFrame = now;
    delta = std::clamp(delta, 0.0F, 0.1F);

    audio_analysis::Frame frame;
    if (analyzer != nullptr) {
        frame = analyzer->snapshot();
    }
    advance(state, frame, delta, cube);
    state.history.sample(frame);

    state.preparedProjection = cube->m_projection;
    state.preparedRing = visualStyle == VisualStyle::Ring;
    const float horizontalScale = state.preparedProjection(0, 0);
    const float verticalScale = state.preparedProjection(1, 1);
    const float aspect = horizontalScale > 1.0e-5F ? verticalScale / horizontalScale : 1.0F;

    QOpenGLFunctions* gl = context->functions();
    std::array<GLint, 4> viewport{};
    gl->glGetIntegerv(GL_VIEWPORT, viewport.data());
    const float viewportHeight = viewport[3] > 0 ? static_cast<float>(viewport[3]) : 1.0F;
    const float pixelScale = 2.0F * std::tan(22.5F * pi / 180.0F) / viewportHeight;

    state.triangles.clear();
    state.points.clear();
    if (visualStyle == VisualStyle::City) {
        audio_acts::city(state.triangles, frame, state.clock, state.flash, aspect, viewportHeight);
    } else if (visualStyle == VisualStyle::Waterfall) {
        audio_acts::waterfallLines(state.triangles, frame, state.history, aspect, viewportHeight);
    } else {
        buildRoomLight(state.triangles, 0.22F + 0.45F * state.roomLight, aspect);
        buildSpectrumRing(state.triangles, frame, state.flash, aspect);
        buildShockwaves(state.triangles, state);
        buildShells(state.triangles, state, pixelScale);
        buildParticles(state.points, state.triangles, state, frame, state.flash, pixelScale);
    }

    state.preparedWaterfall = visualStyle == VisualStyle::Waterfall;
    if (state.preparedWaterfall) {
        // The scene keeps the texture binding of unit 0 and the unpack state
        // around this callback.
        gl->glActiveTexture(GL_TEXTURE0);
        gl->glBindTexture(GL_TEXTURE_2D, state.waterTexture);
        gl->glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        // A frame samples at most one row, so the cached cells lack only
        // the newest row, unless they were not kept for the history at all.
        // The texture holds the cells by age, so it is rewritten whenever a
        // row arrives.
        constexpr int capacity = audio_acts::History::capacity;
        if (state.waterHead != state.history.head) {
            const bool newestOnly = state.waterHead != -2
                && (state.history.head - state.waterHead + capacity) % capacity == 1;
            if (newestOnly) {
                state.waterCells.compute(state.history, state.history.head);
            } else {
                for (int slot = 0; slot < capacity; ++slot) state.waterCells.compute(state.history, slot);
            }
            audio_waterfall::upload(*gl, state.waterCells, state.history);
            state.waterHead = state.history.head;
        }
        const auto corners = audio_waterfall::quad(aspect);
        state.waterBuffer.bind();
        state.waterBuffer.allocate(corners.data(), static_cast<int>(sizeof(corners)));
        state.waterBuffer.release();
        state.preparedDrift = audio_acts::waterDrift(frame, state.history);
    } else {
        state.waterHead = -2;
    }

    // Upload the buffers once; drawing a clipped interval again only binds
    // them.
    if (!state.triangles.empty()) {
        state.glowBuffer.bind();
        state.glowBuffer.allocate(state.triangles.data(),
            static_cast<int>(state.triangles.size() * sizeof(Vertex)));
        state.glowBuffer.release();
    }
    if (!state.points.empty()) {
        state.pointBuffer.bind();
        state.pointBuffer.allocate(state.points.data(),
            static_cast<int>(state.points.size() * sizeof(PointVertex)));
        state.pointBuffer.release();
    }
    state.prepared = true;
    ++state.framesDrawn;
}

void drawPreparedFrame(const scene::DepthSlice* slice)
{
    QOpenGLContext* context = QOpenGLContext::currentContext();
    if (viz == nullptr || !viz->prepared || context == nullptr || context != viz->owner
        || viz->preparedRing != (slice != nullptr)) {
        return;
    }
    VizState& state = *viz;
    QOpenGLFunctions* gl = context->functions();

    const AudioWaterfall waterfall{state.waterProgram, state.waterArray, state.waterTexture,
                                   state.history.count, state.preparedDrift};
    AudioDrawFrame frame{gl, slice, state.preparedProjection, state.glowProgram, state.glowArray,
                         static_cast<int>(state.triangles.size()), state.pointProgram, state.pointArray,
                         static_cast<int>(state.points.size()),
                         state.preparedWaterfall && slice == nullptr ? &waterfall : nullptr};
    drawing.draw(&frame);
    if (slice != nullptr) {
        ++state.sliceDraws;
    } else {
        ++state.backgroundDraws;
    }
}

// ---------------------------------------------------------------------------
// Install and remove
// ---------------------------------------------------------------------------

void destroyWaterfall(VizState& state)
{
    state.waterArray.destroy();
    state.waterBuffer.destroy();
    if (state.waterTexture != 0 && state.owner != nullptr && QOpenGLContext::currentContext() == state.owner) {
        state.owner->functions()->glDeleteTextures(1, &state.waterTexture);
    }
    state.waterTexture = 0;
}

bool buildPrograms(VizState& state, QString& error)
{
    if (!state.glowProgram.addShaderFromSourceCode(QOpenGLShader::Vertex, glowVertexShader)
        || !state.glowProgram.addShaderFromSourceCode(
            QOpenGLShader::Fragment, scene::withDepthSlice(glowFragmentShader))
        || !state.glowProgram.link()) {
        error = state.glowProgram.log();
        return false;
    }
    if (!state.pointProgram.addShaderFromSourceCode(QOpenGLShader::Vertex, pointVertexShader)
        || !state.pointProgram.addShaderFromSourceCode(
            QOpenGLShader::Fragment, scene::withDepthSlice(pointFragmentShader))
        || !state.pointProgram.link()) {
        error = state.pointProgram.log();
        return false;
    }
    if (!state.waterProgram.addShaderFromSourceCode(QOpenGLShader::Vertex, audio_waterfall::vertexShader())
        || !state.waterProgram.addShaderFromSourceCode(QOpenGLShader::Fragment, audio_waterfall::fragmentShader())
        || !state.waterProgram.link()) {
        error = state.waterProgram.log();
        return false;
    }
    state.waterProgram.bind();
    audio_waterfall::setLayout(state.waterProgram);
    state.waterProgram.release();
    return true;
}

void seedParticles(VizState& state)
{
    state.particles.resize(particleCount);
    // A fixed pattern, not a random one: the field should look the same
    // every time this is switched on, so a screenshot is reproducible.
    for (int i = 0; i < particleCount; ++i) {
        const float index = static_cast<float>(i);
        // A Fibonacci sphere spreads the points evenly; a naive pair of angles
        // would clump them at the poles.
        const float y = 1.0F - 2.0F * (index + 0.5F) / static_cast<float>(particleCount);
        const float radiusAtY = std::sqrt(std::max(0.0F, 1.0F - y * y));
        const float theta = pi * (1.0F + std::sqrt(5.0F)) * index;
        const float spread = std::fmod(index * 0.61803F, 1.0F);
        const float jitter = 2.2F + 2.3F * spread;
        state.particles[i].position = QVector3D(std::cos(theta) * radiusAtY,
                                                y,
                                                std::sin(theta) * radiusAtY)
            * jitter;
        state.particles[i].velocity = QVector3D();
        state.particles[i].brightness = 0.22F;
        state.particles[i].homeRadius = jitter;
        state.particles[i].phase = spread * 2.0F * pi;
        state.particles[i].twinkleRate = 2.0F + 4.0F * spread;
    }
}

// The widget's OpenGL context must be current.
bool install(CubeWidget* cube, const audio_analysis::Analyzer::Options& options, QString& error)
{
    auto candidate = std::make_shared<audio_analysis::Analyzer>();
    std::string openError;
    if (!candidate->open(options, openError)) {
        error = QString::fromStdString(openError);
        return false;
    }

    auto* state = new VizState();
    state->owner = QOpenGLContext::currentContext();
    if (!buildPrograms(*state, error)) {
        delete state;
        return false;
    }

    state->glowArray.create();
    state->glowArray.bind();
    state->glowBuffer.create();
    state->glowBuffer.bind();
    state->glowBuffer.setUsagePattern(QOpenGLBuffer::StreamDraw);
    state->glowProgram.bind();
    state->glowProgram.enableAttributeArray(0);
    state->glowProgram.setAttributeBuffer(0, GL_FLOAT, 0, 3, sizeof(Vertex));
    state->glowProgram.enableAttributeArray(1);
    state->glowProgram.setAttributeBuffer(1, GL_FLOAT, 3 * sizeof(float), 4, sizeof(Vertex));
    state->glowProgram.release();
    state->glowArray.release();
    state->glowBuffer.release();

    state->pointArray.create();
    state->pointArray.bind();
    state->pointBuffer.create();
    state->pointBuffer.bind();
    state->pointBuffer.setUsagePattern(QOpenGLBuffer::StreamDraw);
    state->pointProgram.bind();
    state->pointProgram.enableAttributeArray(0);
    state->pointProgram.setAttributeBuffer(0, GL_FLOAT, 0, 3, sizeof(PointVertex));
    state->pointProgram.enableAttributeArray(1);
    state->pointProgram.setAttributeBuffer(1, GL_FLOAT, 3 * sizeof(float), 4, sizeof(PointVertex));
    state->pointProgram.enableAttributeArray(2);
    state->pointProgram.setAttributeBuffer(2, GL_FLOAT, 7 * sizeof(float), 1, sizeof(PointVertex));
    state->pointProgram.release();
    state->pointArray.release();
    state->pointBuffer.release();

    state->waterArray.create();
    state->waterArray.bind();
    state->waterBuffer.create();
    state->waterBuffer.bind();
    state->waterBuffer.setUsagePattern(QOpenGLBuffer::DynamicDraw);
    state->waterProgram.bind();
    state->waterProgram.enableAttributeArray(0);
    state->waterProgram.setAttributeBuffer(0, GL_FLOAT, 0, 3, sizeof(audio_waterfall::QuadVertex));
    state->waterProgram.enableAttributeArray(1);
    state->waterProgram.setAttributeBuffer(1, GL_FLOAT, 3 * sizeof(float), 2, sizeof(audio_waterfall::QuadVertex));
    state->waterProgram.release();
    state->waterArray.release();
    state->waterBuffer.release();
    {
        QOpenGLFunctions* gl = state->owner->functions();
        GLint activeTexture = 0, boundTexture = 0;
        gl->glGetIntegerv(GL_ACTIVE_TEXTURE, &activeTexture);
        gl->glActiveTexture(GL_TEXTURE0);
        gl->glGetIntegerv(GL_TEXTURE_BINDING_2D, &boundTexture);
        state->waterTexture = audio_waterfall::createTexture(*gl);
        gl->glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(boundTexture));
        gl->glActiveTexture(static_cast<GLenum>(activeTexture));
    }

    seedParticles(*state);


    analyzer = candidate;
    audio_analysis::Analyzer::spawn(analyzer);
    lastDeviceName = QString::fromStdString(analyzer->device());

    drive = StepDrive{};
    drive.active = true;

    viz = state;

    // Ask the host to make the cube's step function reach audioStep. The
    // application does not hold a pointer for this: the host installs the
    // redirection needed by the target and returns the binding.
    RuntimeAgentPatchBinding bound{};
    // The call passes 0 for the flags, so the host applies its build's record
    // about this target, and on a build that did not record the target, it
    // refuses the binding; the snippet shows that refusal on purpose.
    // RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE is for a module that accepts
    // missing some callers.
    const std::int32_t boundResult = hookHost.patch_bind(
        hookHost.agent_context,
        reinterpret_cast<void*>(&cube_step_builtin),
        reinterpret_cast<void*>(&audioStep),
        0,
        &bound);
    if (boundResult != 0) {
        error = QStringLiteral("the host refused to bind the audio step function (%1)")
                    .arg(boundResult);
        // The scene is acquired only after the bind, so this error path does
        // not have to leave it.
        state->glowArray.destroy();
        state->glowBuffer.destroy();
        state->pointArray.destroy();
        state->pointBuffer.destroy();
        destroyWaterfall(*state);
        delete state;
        viz = nullptr;
        analyzer->requestStop();
        analyzer.reset();
        return false;
    }
    state->binding = bound.id;
    state->previousStep = bound.previous;
    state->renderOwner = new QObject(cube);
    state->renderOwner->setObjectName(QStringLiteral("audioPulseGeometry"));
    state->scene = scene::Scene::acquire(cube, state->renderOwner);
    scene::GeometryPasses passes;
    passes.prepare = [cube] { prepareFrame(cube); };
    passes.background = [] { drawPreparedFrame(nullptr); };
    passes.translucentActive = [] {
        return viz != nullptr && viz->prepared && viz->preparedRing
            && (!viz->triangles.empty() || !viz->points.empty());
    };
    passes.translucent = [](const scene::DepthSlice& slice) {
        drawPreparedFrame(&slice);
    };
    state->scene->addGeometryOwner(state->renderOwner, std::move(passes));
    // advanceAnimation clamps the step's scale to at least 0.05, so the step
    // function alone cannot hide the cube. This connection runs after
    // advanceAnimation on the same timer, before the queued paint, and sets
    // the scale to 0 for the city and waterfall styles, so the base mesh is
    // hidden completely. The hook does not change other scene widgets or
    // their drawing.
    hideCubeConnection = QObject::connect(
        &cube->m_timer, &QTimer::timeout, cube,
        [cube] { if (visualStyle != VisualStyle::Ring) cube->m_scale = 0.0F; },
        Qt::DirectConnection);
    if (visualStyle != VisualStyle::Ring) cube->m_scale = 0.0F;
    cube->update();
    return true;
}

// The widget's OpenGL context must be current.
void remove(CubeWidget* cube)
{
    // Remove every draw callback before freeing the state that a callback can
    // reference.
    if (viz != nullptr) {
        if (viz->scene != nullptr && viz->renderOwner != nullptr) {
            viz->scene->removeOwner(viz->renderOwner);
        }
        delete viz->renderOwner.data();
        viz->renderOwner = nullptr;
        viz->prepared = false;
    }
    QObject::disconnect(hideCubeConnection);

    if (analyzer != nullptr) {
        analyzer->requestStop();
        // The analyzer is dropped and not joined. The capture thread holds its
        // own reference and closes the stream when it next wakes; see the note
        // in audio_analysis.h.
        analyzer.reset();
    }

    if (viz != nullptr) {
        if (viz->binding != 0 && hookHostValid) {
            // Release the binding through the host instead of restoring a
            // pointer, so a binding made after this one stays selected. A raw
            // store would replace that later binding.
            (void)hookHost.patch_unbind(hookHost.agent_context, viz->binding);
            viz->binding = 0;
        }
        viz->glowArray.destroy();
        viz->glowBuffer.destroy();
        viz->pointArray.destroy();
        viz->pointBuffer.destroy();
        destroyWaterfall(*viz);
        delete viz;
        viz = nullptr;
    }

    // The step function is unbound, so without this reset the cube would keep
    // the last tint and scale produced by it until the next tick, and for as
    // long as the cube is paused.
    cube->m_tint = QVector3D(1.0F, 1.0F, 1.0F);
    cube->m_scale = 1.0F;
    drive = StepDrive{};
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

void keepHandoverCurrent()
{
    if (cameUp) keeper.write(handover());
}

void syncToggleAction()
{
    if (toggleAction != nullptr) {
        const QSignalBlocker blocker(toggleAction);
        toggleAction->setChecked(viz != nullptr);
    }
    keepHandoverCurrent();
}

bool setEnabled(CubeWidget* cube,
                const bool enabled,
                const audio_analysis::Analyzer::Options& options,
                QString& error)
{
    if (enabled == (viz != nullptr)) {
        return true;
    }
    bool installed = true;
    if (enabled) {
        installed = install(cube, options, error);
    } else {
        remove(cube);
    }
    syncToggleAction();
    return installed;
}

audio_analysis::Analyzer::Options currentOptions;

void ensureToggleAction(CubeWidget* cube)
{
    if (toggleAction != nullptr) {
        return;
    }
    toggleAction = scene_toggle::install(
        cube,
        QStringLiteral("actionBeatVisualizer"),
        QStringLiteral("&Beat visualizer"),
        QStringLiteral("Ctrl+Shift+B"),
        [cube](const bool enabled) {
            // The menu runs on the GUI thread without a current context, and
            // installing and removing both need one, so the work is queued for
            // the next frame.
            if (scene_toggle::ownContextIsCurrent(cube)) {
                QString ignored;
                setEnabled(cube, enabled, currentOptions, ignored);
                return;
            }
            cube->enqueueRenderCallback([cube, enabled] {
                QString deferred;
                if (!setEnabled(cube, enabled, currentOptions, deferred) && hookHostValid) {
                    hookHost.log(hookHost.agent_context, RUNTIME_AGENT_LOG_WARNING,
                                 deferred.toLocal8Bit().constData());
                }
                syncToggleAction();
            });
        });
    syncToggleAction();
}

// ---------------------------------------------------------------------------
// Entry points
// ---------------------------------------------------------------------------

constexpr const char* descriptorName = "drive the cube from the system audio mix";

// Returns the fields of a run request that bring a new generation up in the
// state of this one (module_handover.h).
QJsonObject handover()
{
    QJsonObject configuration{{QStringLiteral("sensitivity"), currentOptions.sensitivity},
                              {QStringLiteral("dynamicRangeDb"), currentOptions.dynamicRangeDb},
                              {QStringLiteral("style"), styleName()}, {QStringLiteral("events"), emitBeatEvents},
                              {QStringLiteral("stateFile"), visualStateFile}, {QStringLiteral("styleKey"), visualStyleKey},
                              {QStringLiteral("installed"), viz != nullptr}};
    if (!currentOptions.device.empty())
        configuration.insert(QStringLiteral("device"), QString::fromStdString(currentOptions.device));
    return configuration;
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
    if (viz == nullptr) {
        // The options still describe this generation, installed or not.
        if (cameUp) keeper.writeLast(handover());
        module_handover::markReleased(host, descriptorName);
        drawing.owner = nullptr;
        cameUp = false;
        host->complete_json(host->invocation_context,
                            "{\"removed\":false,\"note\":\"the module was not installed\"}");
        return;
    }
    // The GL objects must be destroyed and the step function put back before
    // this release reports completion, because a handover is ordered after
    // it. Deferring to the next frame would report completion while the cube
    // still runs code being replaced by the next generation.
    if (!scene_toggle::ownContextIsCurrent(cube)) {
        host->fail(host->invocation_context,
                   "the cube's OpenGL context is not current in its paint; an earlier call in this frame left "
                   "another context current, so the release did not run");
        return;
    }
    keeper.writeLast(handover());
    const std::uint64_t frames = viz->framesDrawn;
    remove(cube);
    syncToggleAction();
    module_handover::markReleased(host, descriptorName);
    drawing.owner = nullptr;
    cameUp = false;
    host->complete_json(
        host->invocation_context,
        QJsonDocument(QJsonObject{
                          {QStringLiteral("removed"), true},
                          {QStringLiteral("framesDrawn"), static_cast<qint64>(frames)},
                      })
            .toJson(QJsonDocument::Compact)
            .constData());
}

void run(const RuntimeAgentHost* host)
{
    if (host == nullptr || host->abi_version != RUNTIME_AGENT_ABI) {
        return;
    }
    QJsonObject request = module_handover::request(host);
    keeper.attach(host, descriptorName);
    if (request.value(QStringLiteral("handover")).toBool()) {
        module_handover::complete(host, cameUp ? handover() : module_handover::handed(host, descriptorName));
        return;
    }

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

    if (!hookHostValid) {
        // Every field except invocation_context stays valid for the life of
        // the process, so after this call returns, the menu handler and the
        // draw hook use a copy with that one field cleared.
        hookHost = *host;
        hookHost.invocation_context = nullptr;
        hookHostValid = true;
    }

    // A generation that comes up uses the state handed over by the previous
    // one as defaults, and the request's own fields override them. When the
    // outgoing generation's visualizer was off, the new one only adds the menu
    // entry.
    const bool comingUp = !cameUp;
    if (comingUp) {
        QJsonObject handed = module_handover::handed(host, descriptorName);
        if (handed.contains(QStringLiteral("installed")) && !handed.value(QStringLiteral("installed")).toBool())
            handed.insert(QStringLiteral("restore"), true);
        handed.remove(QStringLiteral("installed"));
        request = module_handover::withHandover(handed, request);
    }

    // Parameters persist across an off/on cycle, so switching the effect back
    // on from the menu reuses the last parameters.
    if (request.contains(QStringLiteral("device"))) {
        currentOptions.device = request.value(QStringLiteral("device")).toString().toStdString();
    }
    if (request.contains(QStringLiteral("sensitivity"))) {
        currentOptions.sensitivity = std::clamp(
            static_cast<float>(request.value(QStringLiteral("sensitivity")).toDouble()),
            1.02F, 4.0F);
    }
    if (request.contains(QStringLiteral("dynamicRangeDb"))) {
        currentOptions.dynamicRangeDb = std::clamp(
            static_cast<float>(request.value(QStringLiteral("dynamicRangeDb")).toDouble()),
            20.0F, 100.0F);
    }
    if (request.contains(QStringLiteral("events"))) {
        emitBeatEvents = request.value(QStringLiteral("events")).toBool();
    }
    if (request.contains(QStringLiteral("style"))
        && !selectStyle(request.value(QStringLiteral("style")).toString())) {
        host->fail(host->invocation_context,"style must be ring, city or waterfall");
        return;
    }
    if (request.contains(QStringLiteral("stateFile"))) {
        visualStateFile = request.value(QStringLiteral("stateFile")).toString();
        nextStyleRead = {};
        visualStateError.clear();
    }
    if (request.contains(QStringLiteral("styleKey"))) {
        visualStyleKey = request.value(QStringLiteral("styleKey")).toString();
        nextStyleRead = {};
        visualStateError.clear();
    }

    if (viz != nullptr && visualStyle != VisualStyle::Ring) cube->m_scale = 0.0F;

    // Every run that completes makes this generation the current one: it
    // marks the generation installed and writes its handover entry.
    const auto complete = [host,cube](QJsonObject result) {
        module_handover::markInstalled(host, descriptorName);
        cameUp = true;
        keeper.write(handover());
        result.insert(QStringLiteral("menuToggle"), toggleAction != nullptr);
        result.insert(QStringLiteral("configuredDevice"),
            QString::fromStdString(currentOptions.device.empty()
                ? std::string("@DEFAULT_MONITOR@") : currentOptions.device));
        result.insert(QStringLiteral("framesPrepared"),viz ? static_cast<qint64>(viz->framesDrawn) : 0);
        result.insert(QStringLiteral("backgroundDraws"),viz ? static_cast<qint64>(viz->backgroundDraws) : 0);
        result.insert(QStringLiteral("sliceDraws"),viz ? static_cast<qint64>(viz->sliceDraws) : 0);
        result.insert(QStringLiteral("style"),styleName());
        result.insert(QStringLiteral("stateFile"),visualStateFile);
        result.insert(QStringLiteral("styleKey"),visualStyleKey);
        result.insert(QStringLiteral("styleFileError"),visualStateError);
        result.insert(QStringLiteral("captureHops"),analyzer ? static_cast<qint64>(analyzer->hopsAnalyzed()) : 0);
        result.insert(QStringLiteral("historyRows"),viz ? viz->history.count : 0);
        result.insert(QStringLiteral("historyCapacity"),audio_acts::History::capacity);
        result.insert(QStringLiteral("vertices"),viz ? static_cast<qint64>(viz->triangles.size()) : 0);
        // The history rows drawn by the waterfall's shader: every sampled row
        // while the waterfall is drawn and its texture holds the history.
        result.insert(QStringLiteral("waterfallRows"),
                      viz && viz->preparedWaterfall && viz->waterHead == viz->history.head ? viz->history.count : 0);
        result.insert(QStringLiteral("circularGeometry"),visualStyle == VisualStyle::Ring);
        result.insert(QStringLiteral("cubeScale"),cube->m_scale);
        result.insert(QStringLiteral("sensitivity"),currentOptions.sensitivity);
        result.insert(QStringLiteral("dynamicRangeDb"),currentOptions.dynamicRangeDb);
        result.insert(QStringLiteral("events"),emitBeatEvents);
        host->complete_json(host->invocation_context,
                            QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
    };

    const bool takeOff = request.value(QStringLiteral("restore")).toBool()
        || request.value(QStringLiteral("remove")).toBool()
        || (request.value(QStringLiteral("toggle")).toBool() && viz != nullptr);
    if (takeOff) {
        // Connect an unchecked menu entry to this generation even when the
        // generation stays disabled. When the user later enables it, the entry
        // installs this generation, and the disabled handover itself does not
        // open the capture or bind the step.
        ensureToggleAction(cube);
        if (viz == nullptr) {
            complete(QJsonObject{
                {QStringLiteral("removed"), false},
                {QStringLiteral("note"), QStringLiteral("the visualizer was not installed")},
            });
            return;
        }
        remove(cube);
        syncToggleAction();
        complete(QJsonObject{{QStringLiteral("removed"), true}});
        return;
    }

    if (viz != nullptr) {
        ensureToggleAction(cube);
        // When the visualizer is already running, report its state instead of
        // installing a second copy of the draw hook.
        const audio_analysis::Frame frame =
            analyzer != nullptr ? analyzer->snapshot() : audio_analysis::Frame{};
        complete(QJsonObject{
            {QStringLiteral("installed"), true},
            {QStringLiteral("note"), QStringLiteral("the beat visualizer was already running")},
            {QStringLiteral("device"), lastDeviceName},
            {QStringLiteral("capturing"), analyzer != nullptr && analyzer->running()},
            {QStringLiteral("bpm"), frame.bpm},
            {QStringLiteral("beats"), static_cast<qint64>(frame.beatCount)},
            {QStringLiteral("silent"), frame.silent},
        });
        return;
    }

    QString error;
    if (!setEnabled(cube, true, currentOptions, error)) {
        host->fail(host->invocation_context, error.toLocal8Bit().constData());
        return;
    }

    // After a failed installation the old generation's unchecked menu handler
    // stays connected, so the old generation's module can be restored
    // directly; the host keeps that module loaded.
    ensureToggleAction(cube);
    complete(QJsonObject{
        {QStringLiteral("installed"), true},
        {QStringLiteral("connectionValid"), viz->scene != nullptr && viz->renderOwner != nullptr},
        {QStringLiteral("device"), lastDeviceName},
        {QStringLiteral("binding"), static_cast<qint64>(viz->binding)},
        {QStringLiteral("bands"), audio_analysis::bandCount},
        {QStringLiteral("fftSize"), audio_analysis::fftSize},
        {QStringLiteral("hopSize"), audio_analysis::hopSize},
        {QStringLiteral("particles"), particleCount},
        {QStringLiteral("sensitivity"), currentOptions.sensitivity},
    });
}

void selected(const RuntimeAgentHost* host) noexcept
{
    keeper.attach(host, descriptorName);
    module_handover::markInstalled(host, descriptorName);
    if (viz && viz->renderOwner) {
        if (auto* cube = qobject_cast<QWidget*>(viz->renderOwner->parent())) {
            cube->update();
            cube->window()->update();
        }
    }
}
qtra::drawing::Runtime drawing{nullptr, drawAudioFrame, run, release, selected};
using Generation = qtra::drawing::Generation<drawing, drawAudioFrame>;
const RuntimeAgentSnippet descriptor{RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), descriptorName,
                                     Generation::run, Generation::release, "render", &Generation::replacement};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet*
runtime_agent_snippet_init()
{
    return &descriptor;
}
