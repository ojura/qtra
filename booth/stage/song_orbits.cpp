// The songs ahead orbit the playing song.
//
// The playing song is a sun at the centre of the stage, its album cover on a
// glowing disk, with an arc around the disk that grows over the song's length.
// Every song in the queue is a planet with its own cover, lit by the sun, so
// it shows phases as it goes round: a planet behind the sun shows its lit
// face, and one passing in front of the sun shows its dark side and a lit rim.
// A planet's distance from the sun is the time until its song starts, on a
// square-root scale, with dashed rings at 5, 10, 20 and 30 minutes, and each
// planet goes round at the speed Kepler's third law gives its distance (the
// period grows as the distance to the power 1.5). While a song plays, every
// planet drifts inward and speeds up; when the song ends, the next planet
// reaches the sun and falls into it, and its cover becomes the new sun.
//
// A request that is not in Spotify's queue yet (pending, being sent, or
// uncertain) is a comet on a long ellipse around the system, its tail pointing
// away from the sun. A guest's comet carries a tag with the title and the
// dedication. When the service confirms the request in the queue, the comet
// moves into its orbit and becomes a planet.
//
// Everything is read from the party's state file (booth/docs/stage.md, "State
// file"): the playing song, its length and its playback clock, the queue with
// each entry's status, and the scene's palette. Covers are read from each
// track's artUrl (covers.h). The module does not use the audio analysis.
//
// The shared scene (include/demo/scene.h) draws the system in its opaque
// phase, after every geometry owner's background, with depth testing against
// the host cube and without writing depth, so every actor, the other
// geometry and the stage's panels are drawn over it. Within the system, the
// parts behind the sun are drawn first, then the sun, then the parts in front
// of it. The tags and the ring labels are scene actors.
//
// Loading the module adds a checkable "Song orbits" entry to the Cube menu
// (Ctrl+Shift+Q). A run request switches the system on, {"restore": true} or
// {"remove": true} switches it off, and {"toggle": true} switches it over;
// the system comes and goes through scene::Fade. {"stateFile": path} sets the
// state file. {"status": true} only reports.

#include "agent/agent_abi.h"
#include "agent/module_handover.h"
#include "covers.h"
#include "cube_widget.h"
#include "demo/scene.h"
#include "demo/text_fit.h"
#include "formation.h"
#include "scene_toggle.h"

#include <QColor>
#include <QDateTime>
#include <QElapsedTimer>
#include <QFile>
#include <QFont>
#include <QHash>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMatrix4x4>
#include <QOpenGLContext>
#include <QOpenGLFunctions_3_3_Core>
#include <QOpenGLShaderProgram>
#include <QOpenGLVersionFunctionsFactory>
#include <QPainter>
#include <QPointer>
#include <QSet>
#include <QSignalBlocker>
#include <QVector2D>
#include <QVector3D>
#include <QVector4D>

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <numbers>
#include <vector>

QTRA_KEEP(R"({"requests": [{"request": {"status": true}, "fields": {"installed": "equal", "stateFile": "equal"}}]})");

namespace {

using scene::Ease;
using scene::Fade;
constexpr double pi = std::numbers::pi;

// The system's shape, in the cube's world units: the host's camera looks down
// -z from cubeViewDistance in front of the origin (cube_widget.h).
struct Shape {
    static constexpr double elevationDegrees = 36;   // the camera's height above the orbital plane, as an angle
    // The sun sits this far above the cube's centre, so the near side of the
    // orbits has room above the queue strip.
    static constexpr double centreHeight = .22;
    static constexpr double sunRadius = .4;
    // The horizon is the first of `horizons` (in minutes) by which every
    // song in the queue has started, and it changes as the queue grows or
    // shrinks. Its ring lies at most horizonShare of the visible half-width
    // from the sun, its near side no lower than nearRow below the middle of
    // the pane and its far side no higher than farRow above it (in
    // normalized device units), so the orbits fill the pane above the queue
    // strip. The rings within the horizon are drawn.
    static constexpr std::array<int, 5> horizons{20, 30, 45, 60, 90};
    static constexpr double horizonShare = .9, nearRow = .78, farRow = .8, beyondHorizon = 1.25;
    static constexpr std::array<int, 7> ringMinutes{5, 10, 20, 30, 45, 60, 90};
    static constexpr int ringDashes = 96;
    // Kepler's third law: a planet at radius r takes periodAtUnit * r^1.5
    // seconds for a turn, and never less than shortestPeriod.
    static constexpr double periodAtUnit = 11, shortestPeriod = 3;
    // A planet's radius follows its song's length.
    static constexpr double smallestPlanet = .1, largestPlanet = .17, shortSongMs = 120000, longSongMs = 420000;
    // The time a radius takes to cover most of the way to its target when the
    // queue or the clock moves it (Ease::approach).
    static constexpr double radiusSeconds = .6;
    // A planet's trail shows where it was this long ago, at most trailTurn of
    // a turn.
    static constexpr double trailSeconds = 4, trailTurn = .8;
    static constexpr int trailPoints = 40;
    // Comets: a turn takes cometPeriod seconds on an ellipse whose semi-major
    // axis is cometReach of the outermost ring's radius.
    static constexpr double cometPeriod = 38, cometEccentricity = .55, cometReach = 1.1, cometHead = .065;
    static constexpr int tailPoints = 26;
    // The sun's corona and the ring that marks a new song reach `corona` sun
    // radii from the centre; the ring takes flashSeconds to spread. A
    // planet's glow reaches planetGlow of its radius, a comet's head's
    // cometGlow.
    static constexpr double corona = 1.6, flashSeconds = 1.6, planetGlow = 1.3, cometGlow = 2.6;
    // The tags: the planets nearest in time carry their titles.
    static constexpr int labeledPlanets = 3;
};

// The state file is read four times a second, as the stage reads it, and at
// most stateBytes of it.
constexpr qint64 stateReadMs = 250;
constexpr qint64 stateBytes = 1024 * 1024;
// The playback clock runs on from an observation for at most this long, the
// time an observation stays valid (TrackClock in booth/stage/stage.cpp).
constexpr double clockHoldsMs = 10000;
// Covers are decoded at this size and drawn with mipmaps.
constexpr int coverSide = 256;
// The longest step of a frame's motion, so a pause in drawing does not make
// the planets jump.
constexpr double longestStep = .1;

QColor stageWords() { return QColor("#f7f2ea"); }
QColor warmAccent(const QString& palette) { return palette == QStringLiteral("ice") ? QColor("#7bdffc") : QColor("#ff8a42"); }
QColor coolAccent() { return QColor("#8fd3ff"); }
QColor ringInk() { return QColor("#b9c7db"); }
QVector3D rgb(const QColor& c) { return {float(c.redF()), float(c.greenF()), float(c.blueF())}; }

QFont tagFont(double pixels, bool bold)
{
    QFont font(QStringLiteral("DejaVu Sans"));
    font.setPixelSize(std::max(10, qRound(pixels)));
    font.setWeight(bold ? QFont::DemiBold : QFont::Normal);
    return font;
}

constexpr auto bodyVertexShader = R"glsl(
#version 330 core
layout(location = 0) in vec2 corner;
uniform vec4 centerClip;
uniform vec2 halfClip;
uniform float extent;
out vec2 local;
void main()
{
    local = corner * extent;
    gl_Position = centerClip + vec4(corner * halfClip, 0.0, 0.0);
}
)glsl";

// One body on a quad facing the camera: `local` is in the disk's radii, y up.
// The output is premultiplied; light added over the scene has alpha 0. The
// glow fades to nothing at the quad's inscribed circle, and a pixel outside
// it is discarded before any other work. A cover is sampled at the mipmap
// level that matches the disk's size on the screen (coverLod), so sampling
// inside the disk's branch does not need the pixel's derivatives, and the
// second cover is sampled only while the sun crossfades to it.
constexpr auto bodyFragmentShader = R"glsl(
#version 330 core
in vec2 local;
uniform int kind;
uniform sampler2D coverA;
uniform sampler2D coverB;
uniform float shownA;
uniform float shownB;
uniform float mixB;
uniform vec3 placeholder;
uniform vec3 light;
uniform vec3 glow;
uniform vec3 accent;
uniform float opacity;
uniform float pixels;
uniform float time;
uniform float progress;
uniform float lit;
uniform float flash;
uniform float extent;
uniform float coverLod;
out vec4 color;

vec3 cover(vec2 uv)
{
    vec3 a = mix(placeholder, textureLod(coverA, uv, coverLod).rgb, shownA);
    if (mixB <= 0.0) return a;
    vec3 b = mix(placeholder, textureLod(coverB, uv, coverLod).rgb, shownB);
    return mix(a, b, mixB);
}

float ring(float r, float at, float halfWidth)
{
    return clamp((halfWidth - abs(r - at)) * pixels + 0.5, 0.0, 1.0);
}

void main()
{
    float r = length(local);
    if (r >= extent) discard;
    float edgeOfGlow = 1.0 - smoothstep(0.8 * extent, extent, r);
    float inside = clamp((1.0 - r) * pixels + 0.5, 0.0, 1.0);
    float outside = max(r - 1.0, 0.0);
    vec3 disk = vec3(0.0);
    vec3 added = vec3(0.0);
    if (inside > 0.0) {
        vec3 base = cover(vec2(0.5 + 0.5 * local.x, 0.5 - 0.5 * local.y));
        vec3 n = vec3(local, sqrt(max(0.0, 1.0 - r * r)));
        if (kind == 1) {
            disk = base * (0.80 + 0.20 * n.z) + accent * 0.32 * smoothstep(0.72, 1.0, r) * lit;
        } else {
            float day = smoothstep(-0.12, 0.35, dot(n, light));
            disk = base * (0.12 + 0.95 * day) + glow * pow(1.0 - n.z, 3.0) * (0.2 + 0.8 * day) * 0.8;
            if (kind == 2) disk = disk * 0.8 + vec3(0.22, 0.26, 0.3);
        }
    }
    float around = (1.0 - inside) * edgeOfGlow;
    if (kind == 1) {
        float a = atan(local.y, local.x);
        float rays = 0.7 + 0.3 * sin(9.0 * a + time * 0.35) * sin(5.0 * a - time * 0.22 + 1.3);
        added += accent * exp(-outside * 3.2) * rays * (0.25 + 0.4 * lit) * around;
        // The song's progress: a faint track around the disk, filled clockwise
        // from the top, with a spark at its head.
        float share = fract(atan(local.x, local.y) / 6.2831853 + 1.0);
        float band = ring(r, 1.09, 0.028);
        added += accent * band * (share <= progress ? 0.95 : 0.16);
        vec2 head = 1.09 * vec2(sin(6.2831853 * progress), cos(6.2831853 * progress));
        added += mix(accent, vec3(1.0), 0.6) * exp(-length(local - head) * 26.0) * 0.9 * step(0.001, progress);
        // A new song's ring spreads from the disk and fades.
        if (flash < 1.0) {
            float e = flash;
            added += mix(accent, vec3(1.0), 0.5) * ring(r, 1.0 + (CORONA - 1.0) * e, 0.035) * (1.0 - e);
        }
    } else if (kind == 0) {
        float facing = max(dot(normalize(vec3(local, 0.001)), light), 0.0);
        added += glow * exp(-outside * 11.0) * 0.30 * (0.25 + facing) * around;
    } else {
        added += vec3(0.72, 0.88, 1.0) * exp(-outside * 2.4) * 0.55 * around;
    }
    if (inside <= 0.0 && dot(added, vec3(1.0)) < 0.004) discard;
    color = vec4((disk * inside + added) * opacity, inside * opacity);
}
)glsl";

constexpr auto lineVertexShader = R"glsl(
#version 330 core
layout(location = 0) in vec4 clip;
layout(location = 1) in vec4 tint;
layout(location = 2) in vec3 profile;
out vec4 lineTint;
out vec3 lineProfile;
void main()
{
    lineTint = tint;
    lineProfile = profile;
    gl_Position = clip;
}
)glsl";

// profile: the distance from the line's middle in pixels, the line's half
// width in pixels, and 1 for a soft profile (a tail) or 0 for a hard edge
// smoothed over a pixel.
constexpr auto lineFragmentShader = R"glsl(
#version 330 core
in vec4 lineTint;
in vec3 lineProfile;
out vec4 color;
void main()
{
    float d = abs(lineProfile.x);
    float cover = lineProfile.z > 0.5 ? pow(max(0.0, 1.0 - d / max(lineProfile.y, 0.001)), 1.6)
                                      : clamp(lineProfile.y + 0.5 - d, 0.0, 1.0);
    if (cover <= 0.0) discard;
    color = lineTint * cover;
}
)glsl";

struct LineVertex { float clip[4]; float tint[4]; float profile[3]; };

// One song on the screen: a planet in the queue, a comet on its way there, or
// a planet falling into the sun.
struct Body {
    QString key, uri, title, cover, dedication, status;
    bool comet = false, guest = false, seen = true;
    double lengthMs = 0, startsInMs = 0;
    double radius = -1, target = 0, angle = 0;     // a planet's orbit
    double anomaly = 0, periapsis = 0;              // a comet's mean anomaly and the direction of its perihelion
    Fade::Level shown;
    // A move from where the body was to its new place (Fade::pass): a comet
    // taken into its orbit, or a planet taken into the sun.
    enum class Move { None, Captured, Absorbed } move = Move::None;
    double moveProgress = 1;
    QVector3D moveFrom;
    // How the body came: "present" at the system's first reading of the
    // state, "comet" for a planet that was a comet, and "new" otherwise.
    QString arrived;
    // Where this frame puts the body, in world units, and on the screen.
    QVector3D at;
    double size = 0, opacity = 0;
    QPointF screen;
    double pixelRadius = 0;
    bool labeled = false;
};

struct Texture { GLuint id = 0; QSize size; QVector3D average; Fade::Level shown; };

class Orbits final : public QObject {
public:
    explicit Orbits(CubeWidget* cube) : QObject(cube), cube_(cube), covers_(this, coverSide)
    {
        setObjectName(QStringLiteral("songOrbits"));
        geometryOwner_ = new QObject(this); geometryOwner_->setObjectName(QStringLiteral("songOrbitsGeometry"));
        actorOwner_ = new QObject(this); actorOwner_->setObjectName(QStringLiteral("songOrbitsActors"));
        clock_.start();
    }
    ~Orbits() override
    {
        // The cover reads' handlers reach this object, so they go first.
        covers_.stop();
        QObject::disconnect(this, nullptr, this, nullptr);
    }

    // The widget's OpenGL context must be current.
    bool install(QString& error)
    {
        owner_ = QOpenGLContext::currentContext();
        gl_ = QOpenGLVersionFunctionsFactory::get<QOpenGLFunctions_3_3_Core>(owner_);
        if (!gl_ || !gl_->initializeOpenGLFunctions()) { error = QStringLiteral("song orbits need OpenGL 3.3"); return false; }
        QByteArray bodyFragment(bodyFragmentShader);
        bodyFragment.replace("CORONA", QByteArray::number(Shape::corona, 'f', 3));
        if (!bodyProgram_.addShaderFromSourceCode(QOpenGLShader::Vertex, bodyVertexShader)
            || !bodyProgram_.addShaderFromSourceCode(QOpenGLShader::Fragment, bodyFragment) || !bodyProgram_.link()) {
            error = bodyProgram_.log(); return false;
        }
        if (!lineProgram_.addShaderFromSourceCode(QOpenGLShader::Vertex, lineVertexShader)
            || !lineProgram_.addShaderFromSourceCode(QOpenGLShader::Fragment, lineFragmentShader) || !lineProgram_.link()) {
            error = lineProgram_.log(); return false;
        }
        gl_->glGenVertexArrays(1, &quadArray_); gl_->glGenBuffers(1, &quadBuffer_);
        gl_->glBindVertexArray(quadArray_); gl_->glBindBuffer(GL_ARRAY_BUFFER, quadBuffer_);
        const float corners[] = {-1, -1, 1, -1, -1, 1, 1, 1};
        gl_->glBufferData(GL_ARRAY_BUFFER, sizeof(corners), corners, GL_STATIC_DRAW);
        gl_->glEnableVertexAttribArray(0);
        gl_->glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), nullptr);
        gl_->glGenVertexArrays(1, &lineArray_); gl_->glGenBuffers(1, &lineBuffer_);
        gl_->glBindVertexArray(lineArray_); gl_->glBindBuffer(GL_ARRAY_BUFFER, lineBuffer_);
        gl_->glEnableVertexAttribArray(0);
        gl_->glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(LineVertex), reinterpret_cast<void*>(offsetof(LineVertex, clip)));
        gl_->glEnableVertexAttribArray(1);
        gl_->glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, sizeof(LineVertex), reinterpret_cast<void*>(offsetof(LineVertex, tint)));
        gl_->glEnableVertexAttribArray(2);
        gl_->glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, sizeof(LineVertex), reinterpret_cast<void*>(offsetof(LineVertex, profile)));
        gl_->glBindVertexArray(0);
        gl_->glBindBuffer(GL_ARRAY_BUFFER, 0);
        // A white pixel stands for a cover that is not held, with its level
        // at 0, so the placeholder colour shows. The run that installs the
        // system is not isolated by the scene, so it leaves the texture
        // binding as it found it.
        GLint bound = 0;
        gl_->glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
        gl_->glGenTextures(1, &blank_);
        gl_->glBindTexture(GL_TEXTURE_2D, blank_);
        const unsigned char white[] = {255, 255, 255, 255};
        gl_->glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
        gl_->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        gl_->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        gl_->glBindTexture(GL_TEXTURE_2D, GLuint(bound));

        scene_ = scene::Scene::acquire(cube_, this);
        formations_ = party::Formations::acquire(cube_, this);
        scene::GeometryPasses passes;
        passes.prepare = [this] { prepare(); };
        passes.opaque = [this] { draw(); };
        scene_->addGeometryOwner(geometryOwner_, std::move(passes));
        scene_->addOwner(actorOwner_, [this](scene::Frame& frame) { submit(frame); });
        cube_->update();
        return true;
    }
    // The widget's OpenGL context must be current.
    void destroyGl()
    {
        if (scene_) { scene_->removeOwner(actorOwner_); }
        if (scene_) { scene_->removeOwner(geometryOwner_); }
        if (!gl_ || QOpenGLContext::currentContext() != owner_) return;
        for (auto& [url, texture] : textures_) if (texture.id) gl_->glDeleteTextures(1, &texture.id);
        textures_.clear();
        if (blank_) gl_->glDeleteTextures(1, &blank_);
        if (quadBuffer_) gl_->glDeleteBuffers(1, &quadBuffer_);
        if (quadArray_) gl_->glDeleteVertexArrays(1, &quadArray_);
        if (lineBuffer_) gl_->glDeleteBuffers(1, &lineBuffer_);
        if (lineArray_) gl_->glDeleteVertexArrays(1, &lineArray_);
        blank_ = quadBuffer_ = quadArray_ = lineBuffer_ = lineArray_ = 0;
        bodyProgram_.removeAllShaders(); lineProgram_.removeAllShaders();
    }

    // Switches the system on or off; it comes and goes at the fade's pace.
    // `atOnce` shows it at once, as a generation that takes over a shown
    // system does.
    void setEnabled(bool enabled, bool atOnce = false)
    {
        enabled_ = enabled;
        if (atOnce) shown_ = Fade::Level(enabled);
        cube_->update();
    }
    bool enabled() const { return enabled_; }
    // True once the system has faded out after being switched off.
    bool gone() const { return !enabled_ && shown_.hidden(); }
    void setStateFile(const QString& path) { if (path != stateFile_) { stateFile_ = path; nextReadMs_ = 0; } }
    QString stateFile() const { return stateFile_; }
    // The phase of each body, handed to the next generation so the system
    // goes on where it was.
    QJsonObject phases() const
    {
        QJsonObject result;
        for (const Body& body : bodies_) result.insert(body.key, body.comet ? body.anomaly : body.angle);
        return result;
    }
    void takePhases(const QJsonObject& phases) { handedPhases_ = phases; }

    QJsonObject status() const
    {
        QJsonArray planets, comets, rings, tags;
        for (const Body& body : bodies_) {
            QJsonObject row{{QStringLiteral("key"), body.key}, {QStringLiteral("uri"), body.uri}, {QStringLiteral("title"), body.title},
                            {QStringLiteral("cover"), body.cover}, {QStringLiteral("coverShown"), coverLevel(body.cover)},
                            {QStringLiteral("shown"), body.shown.value()}, {QStringLiteral("present"), body.seen},
                            {QStringLiteral("move"), body.move == Body::Move::Captured ? QStringLiteral("captured")
                                                     : body.move == Body::Move::Absorbed ? QStringLiteral("absorbed") : QString()},
                            {QStringLiteral("moveProgress"), body.moveProgress}, {QStringLiteral("labeled"), body.labeled},
                            {QStringLiteral("screen"), QJsonArray{body.screen.x(), body.screen.y(), body.pixelRadius}},
                            {QStringLiteral("opacity"), body.opacity}, {QStringLiteral("arrived"), body.arrived}};
            if (body.comet) {
                row.insert(QStringLiteral("status"), body.status); row.insert(QStringLiteral("guest"), body.guest);
                row.insert(QStringLiteral("dedication"), body.dedication); row.insert(QStringLiteral("anomaly"), body.anomaly);
                comets.append(row);
            } else {
                row.insert(QStringLiteral("startsInMs"), body.startsInMs); row.insert(QStringLiteral("radius"), body.radius);
                row.insert(QStringLiteral("targetRadius"), body.target); row.insert(QStringLiteral("angle"), body.angle);
                row.insert(QStringLiteral("periodSeconds"), period(body.radius)); row.insert(QStringLiteral("lengthMs"), body.lengthMs);
                planets.append(row);
            }
        }
        for (const int minutes : Shape::ringMinutes) if (minutes <= horizon_)
            rings.append(QJsonObject{{QStringLiteral("minutes"), minutes}, {QStringLiteral("radius"), radiusFor(minutes * 60000.0)}});
        for (const QString& name : actorNames_) tags.append(name);
        return {{QStringLiteral("installed"), enabled_}, {QStringLiteral("shown"), shown_.value()},
                {QStringLiteral("leaving"), !enabled_ && !shown_.hidden()}, {QStringLiteral("stateFile"), stateFile_},
                {QStringLiteral("stateError"), stateError_}, {QStringLiteral("reads"), reads_},
                {QStringLiteral("frames"), frames_}, {QStringLiteral("prepareMs"), prepareMs_}, {QStringLiteral("drawMs"), drawMs_},
                {QStringLiteral("sun"), QJsonObject{{QStringLiteral("key"), sun_.key}, {QStringLiteral("title"), sun_.title},
                    {QStringLiteral("cover"), sun_.cover}, {QStringLiteral("coverShown"), coverLevel(sun_.cover)},
                    {QStringLiteral("positionMs"), position()}, {QStringLiteral("lengthMs"), sun_.lengthMs},
                    {QStringLiteral("playing"), sun_.playing}, {QStringLiteral("clockValid"), sun_.clockValid},
                    {QStringLiteral("flash"), sun_.flash},
                    {QStringLiteral("screen"), QJsonArray{sun_.screen.x(), sun_.screen.y(), sun_.pixelRadius}}}},
                {QStringLiteral("planets"), planets}, {QStringLiteral("comets"), comets}, {QStringLiteral("rings"), rings},
                {QStringLiteral("actors"), tags}, {QStringLiteral("phasesTaken"), phasesTaken_},
                {QStringLiteral("absorbed"), absorbed_},
                {QStringLiteral("covers"), QJsonObject{{QStringLiteral("held"), covers_.held()},
                    {QStringLiteral("reading"), covers_.inFlight()}, {QStringLiteral("failed"), covers_.failed()},
                    {QStringLiteral("textures"), int(textures_.size())}}},
                {QStringLiteral("shape"), QJsonObject{{QStringLiteral("elevationDegrees"), Shape::elevationDegrees},
                    {QStringLiteral("sunRadius"), Shape::sunRadius}, {QStringLiteral("horizonMinutes"), horizon_},
                    {QStringLiteral("scale"), scale_}, {QStringLiteral("periodAtUnit"), Shape::periodAtUnit}}}};
    }

private:
    struct Sun {
        QString key, uri, title, cover, previousCover;
        double lengthMs = 0, positionMs = 0, observedAt = 0;
        bool playing = false, clockValid = false, known = false;
        Fade::Level change{true};   // the new cover over the previous one
        Fade::Level lit;            // the corona's strength: up while the song plays
        double flash = 1;           // the new song's ring, 1 once it has spread
        QVector3D at;
        QPointF screen;
        double pixelRadius = 0;
    };

    // --- the party state -------------------------------------------------

    static QString text(const QJsonObject& o, const char* key) { return o.value(QLatin1String(key)).toString(); }
    static QString trackKey(const QJsonObject& track)
    {
        for (const char* field : {"uid", "id", "uri", "title"})
            if (const QString value = text(track, field); !value.isEmpty()) return value;
        return {};
    }

    void readState()
    {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (stateFile_.isEmpty() || now < nextReadMs_) return;
        nextReadMs_ = now + stateReadMs;
        QFile file(stateFile_);
        if (!file.open(QIODevice::ReadOnly)) { stateError_ = file.errorString(); return; }
        if (file.size() > stateBytes) { stateError_ = QStringLiteral("the state file is larger than 1 MiB"); return; }
        QJsonParseError error;
        const QJsonObject state = QJsonDocument::fromJson(file.read(stateBytes), &error).object();
        if (error.error != QJsonParseError::NoError) { stateError_ = error.errorString(); return; }
        stateError_.clear(); ++reads_;
        palette_ = text(state.value(QStringLiteral("scene")).toObject(), "palette");
        readSun(state);
        readQueue(state.value(QStringLiteral("queue")).toArray());
        firstRead_ = false;
    }

    // The playing song and its clock, by the stage's rule for the clock
    // (TrackClock in booth/stage/stage.cpp): the position runs on from the
    // observation while the song plays and the observation is valid.
    void readSun(const QJsonObject& state)
    {
        const QJsonObject now = state.value(QStringLiteral("nowPlaying")).toObject();
        const QJsonObject playback = state.value(QStringLiteral("playbackState")).toObject();
        const QJsonObject spotify = state.value(QStringLiteral("spotify")).toObject();
        const QString key = trackKey(now);
        const double held = position();
        if (key != sun_.key) {
            if (!sun_.key.isEmpty() || !firstRead_) {
                sun_.previousCover = sun_.cover; sun_.change = Fade::Level(false); sun_.flash = 0;
            }
            sun_.key = key; sun_.positionMs = 0; sun_.clockValid = false;
        }
        sun_.known = !key.isEmpty();
        sun_.title = text(now, "title"); sun_.uri = text(now, "uri"); sun_.cover = booth::coverUrl(now);
        sun_.lengthMs = std::max(0.0, now.value(QStringLiteral("durationMs")).toDouble());
        const bool running = now.value(QStringLiteral("playing")).toBool() && !now.value(QStringLiteral("paused")).toBool()
            && !now.value(QStringLiteral("buffering")).toBool() && !playback.value(QStringLiteral("paused")).toBool()
            && !playback.value(QStringLiteral("buffering")).toBool();
        const QJsonValue position = now.value(QStringLiteral("progressMs"));
        const QJsonValue stamp = now.contains(QStringLiteral("observedAt")) ? now.value(QStringLiteral("observedAt")) : spotify.value(QStringLiteral("observedAt"));
        const bool valid = sun_.known && position.isDouble() && std::isfinite(position.toDouble()) && position.toDouble() >= 0
            && now.value(QStringLiteral("clockValid")).toBool(true) && playback.value(QStringLiteral("clockValid")).toBool(true)
            && spotify.value(QStringLiteral("connected")).toBool(true)
            && (!running || (stamp.isDouble() && stamp.toDouble() > 0 && stamp.toDouble() <= QDateTime::currentMSecsSinceEpoch()));
        if (valid) {
            sun_.positionMs = position.toDouble(); sun_.observedAt = stamp.toDouble(); sun_.playing = running; sun_.clockValid = true;
        } else {
            sun_.positionMs = held; sun_.playing = false; sun_.clockValid = false;
        }
    }
    double position() const
    {
        const double elapsed = sun_.playing ? std::clamp(double(QDateTime::currentMSecsSinceEpoch()) - sun_.observedAt, 0.0, clockHoldsMs) : 0;
        return std::clamp(sun_.positionMs + elapsed, 0.0, std::max(sun_.positionMs, sun_.lengthMs));
    }

    // The queue's entries with status "queued" are planets in their order;
    // a request on its way (pending, sending, uncertain) is a comet.
    void readQueue(const QJsonArray& queue)
    {
        std::vector<QJsonObject> planets, comets;
        for (const QJsonValue& value : queue) {
            const QJsonObject entry = value.toObject();
            const QString status = text(entry, "status");
            if (status == QStringLiteral("queued")) planets.push_back(entry);
            else if (status == QStringLiteral("pending") || status == QStringLiteral("sending") || status == QStringLiteral("uncertain"))
                comets.push_back(entry);
        }
        for (Body& body : bodies_) if (body.move != Body::Move::Absorbed) body.seen = false;
        const auto find = [this](const QString& key, bool comet) -> Body* {
            for (Body& body : bodies_) if (body.key == key && body.comet == comet && body.move != Body::Move::Absorbed) return &body;
            return nullptr;
        };
        const auto fill = [](Body& body, const QJsonObject& entry) {
            body.uri = text(entry, "uri"); body.title = text(entry, "title"); body.cover = booth::coverUrl(entry);
            body.lengthMs = std::max(0.0, entry.value(QStringLiteral("durationMs")).toDouble());
            body.status = text(entry, "status"); body.dedication = text(entry, "dedication").simplified();
            const QString by = text(entry, "requestedBy");
            body.guest = !by.isEmpty() && by != QStringLiteral("DJ");
            body.seen = true;
        };
        std::vector<Body> arriving;
        const auto add = [&](const QJsonObject& entry, bool comet) {
            const QString key = trackKey(entry);
            if (key.isEmpty()) return;
            if (Body* body = find(key, comet)) { fill(*body, entry); return; }
            Body body; body.key = key; body.comet = comet; fill(body, entry);
            const double seed = double(qHash(key) % 100000) / 100000.0;
            body.angle = body.anomaly = 2 * pi * seed;
            body.periapsis = pi / 2 + (seed - .5) * 1.6;
            if (handedPhases_.contains(key)) { body.angle = body.anomaly = handedPhases_.value(key).toDouble(); ++phasesTaken_; }
            body.shown = Fade::Level(firstRead_);
            body.arrived = firstRead_ ? QStringLiteral("present") : QStringLiteral("new");
            arriving.push_back(std::move(body));
        };
        for (const auto& entry : planets) add(entry, false);
        for (const auto& entry : comets) add(entry, true);
        // A comet that left the requests while a planet of the same song
        // arrived was taken into the queue: the planet starts where the comet
        // was and moves into its orbit.
        for (Body& body : arriving) {
            if (body.comet) continue;
            for (auto i = bodies_.begin(); i != bodies_.end(); ++i) {
                if (!i->comet || i->seen || i->uri.isEmpty() || i->uri != body.uri) continue;
                body.move = Body::Move::Captured; body.moveProgress = 0; body.moveFrom = i->at;
                body.shown = Fade::Level(true); body.arrived = QStringLiteral("comet");
                bodies_.erase(i);
                break;
            }
        }
        for (Body& body : arriving) bodies_.push_back(std::move(body));
        // The planet of the song that now plays falls into the sun.
        for (Body& body : bodies_) {
            if (body.seen || body.comet || body.move == Body::Move::Absorbed) continue;
            if (body.key == sun_.key || (!body.uri.isEmpty() && body.uri == sun_.uri)) {
                body.move = Body::Move::Absorbed; body.moveProgress = 0; body.moveFrom = body.at;
                absorbed_ = body.key;
            }
        }
        // The planets in the queue's order, comets after them.
        std::stable_sort(bodies_.begin(), bodies_.end(), [&](const Body& a, const Body& b) {
            const auto rank = [&](const Body& body) {
                if (body.comet) return int(planets.size()) + 1;
                for (std::size_t i = 0; i < planets.size(); ++i) if (trackKey(planets[i]) == body.key) return int(i);
                return int(planets.size());
            };
            return rank(a) < rank(b);
        });
        handedPhases_ = {};
    }

    // --- the shape -------------------------------------------------------

    static double period(double radius) { return std::max(Shape::shortestPeriod, Shape::periodAtUnit * std::pow(std::max(radius, 1e-3), 1.5)); }
    // A song that starts in `ms` milliseconds orbits at this radius. A song
    // beyond the longest horizon stays at most `beyondHorizon` times the
    // horizon's radius out, so it stays in front of the camera.
    double radiusFor(double ms) const
    {
        return std::min(Shape::beyondHorizon * outer_, Shape::sunRadius + std::max(0.0, scale_) * std::sqrt(std::max(0.0, ms) / 60000.0));
    }
    QVector3D across() const { return {1, 0, 0}; }
    // The direction in the orbital plane that points towards the camera and
    // down the screen.
    QVector3D toward() const
    {
        const double e = Shape::elevationDegrees * pi / 180;
        return {0, float(-std::sin(e)), float(std::cos(e))};
    }
    QVector3D pointAt(double radius, double angle) const
    {
        return centre_ + across() * float(radius * std::cos(angle)) + toward() * float(radius * std::sin(angle));
    }
    // Fits the horizon's ring to the pane (Shape::horizonShare, nearRow,
    // farRow). A change of the horizon changes the scale gradually, as the
    // planets' radii chase their targets (Ease::approach).
    void fitScale(double dt)
    {
        double last = 0;
        for (const Body& body : bodies_) if (!body.comet && body.seen) last = std::max(last, body.startsInMs / 60000.0);
        horizon_ = Shape::horizons.back();
        for (const int minutes : Shape::horizons) if (last <= minutes) { horizon_ = minutes; break; }
        const QMatrix4x4& projection = cube_->m_projection;
        const double halfWidth = cubeViewDistance / std::max(1e-3f, projection(0, 0));
        const double e = Shape::elevationDegrees * pi / 180, s = std::sin(e), c = std::cos(e), p = projection(1, 1);
        const double y = Shape::centreHeight * p, d = cubeViewDistance;
        double outer = std::min(Shape::horizonShare * halfWidth, (y + Shape::nearRow * d) / (s * p + Shape::nearRow * c));
        if (s * p > Shape::farRow * c) outer = std::min(outer, (Shape::farRow * d - y) / (s * p - Shape::farRow * c));
        outer_ = outer;
        const double target = std::max(.1, (outer - Shape::sunRadius) / std::sqrt(double(horizon_)));
        scale_ = scale_ < 0 ? target : scale_ + (target - scale_) * Ease::approach(dt, Shape::radiusSeconds);
        centre_ = QVector3D(0, float(Shape::centreHeight), 0);
    }
    static double planetSize(double lengthMs)
    {
        const double share = std::clamp((lengthMs - Shape::shortSongMs) / (Shape::longSongMs - Shape::shortSongMs), 0.0, 1.0);
        return Shape::smallestPlanet + (Shape::largestPlanet - Shape::smallestPlanet) * std::sqrt(share);
    }
    // A comet's place on its ellipse, from its mean anomaly (Kepler's equation).
    QVector3D cometAt(double anomaly, double periapsis) const
    {
        const double e = Shape::cometEccentricity, a = Shape::cometReach * outer_;
        double E = anomaly;
        for (int i = 0; i < 6; ++i) E -= (E - e * std::sin(E) - anomaly) / (1 - e * std::cos(E));
        const double x = a * (std::cos(E) - e), y = a * std::sqrt(1 - e * e) * std::sin(E);
        return pointAt(std::hypot(x, y), periapsis + std::atan2(y, x));
    }

    // --- one frame -------------------------------------------------------

    QVector4D toClip(const QVector3D& world) const { return mvp_ * QVector4D(world, 1); }
    QPointF toScreen(const QVector4D& clip) const
    {
        return {(clip.x() / clip.w() + 1) / 2 * size_.width(), (1 - clip.y() / clip.w()) / 2 * size_.height()};
    }
    // The radius in pixels of a sphere of `radius` world units at `world`.
    double pixelsFor(const QVector3D& world, double radius) const
    {
        const double depth = std::max(.1, double(cubeViewDistance) - world.z());
        return radius * cube_->m_projection(1, 1) / depth * size_.height() / 2;
    }
    double coverLevel(const QString& url) const
    {
        const auto i = textures_.find(url);
        return i == textures_.end() ? 0.0 : i->second.shown.value();
    }

    void prepare()
    {
        if (QOpenGLContext::currentContext() != owner_) return;
        QElapsedTimer timing; timing.start();
        const double dt = std::min(longestStep, scene::lapSeconds(clock_));
        time_ += dt; ++frames_;
        size_ = cube_->size();
        QMatrix4x4 view; view.translate(0, 0, -cubeViewDistance);
        mvp_ = cube_->m_projection * view;
        fitScale(dt);
        readState();
        shown_.advance(enabled_, dt);
        if (gone() && !removing_) {
            // The fade has ended: the system leaves at the start of the next
            // frame, outside the scene's walk over its owners.
            removing_ = true;
            cube_->enqueueRenderCallback([cube = cube_] { finishRemoval(cube); });
        }
        advanceSun(dt);
        advanceBodies(dt);
        keepCovers(dt);
        prepareMs_ = timing.nsecsElapsed() / 1e6;
    }

    void advanceSun(double dt)
    {
        sun_.change.advance(true, dt);
        sun_.lit.advance(sun_.playing, dt);
        sun_.flash = std::min(1.0, sun_.flash + dt / Shape::flashSeconds);
        if (sun_.change.shown()) sun_.previousCover.clear();
        sun_.at = centre_;
        sun_.screen = toScreen(toClip(sun_.at));
        sun_.pixelRadius = pixelsFor(sun_.at, Shape::sunRadius);
    }

    void advanceBodies(double dt)
    {
        const double remaining = sun_.known ? std::max(0.0, sun_.lengthMs - position()) : 0.0;
        double startsIn = remaining;
        int labeled = 0;
        for (Body& body : bodies_) {
            body.shown.advance(body.seen || body.move == Body::Move::Absorbed, dt);
            if (body.move != Body::Move::None) body.moveProgress = std::min(1.0, body.moveProgress + dt / Fade::seconds);
            if (body.comet) {
                body.anomaly = std::fmod(body.anomaly + 2 * pi / Shape::cometPeriod * dt, 2 * pi);
                body.at = cometAt(body.anomaly, body.periapsis);
                body.size = Shape::cometHead;
            } else {
                if (body.seen) { body.startsInMs = startsIn; startsIn += body.lengthMs; }
                body.target = body.move == Body::Move::Absorbed ? Shape::sunRadius : radiusFor(body.startsInMs);
                body.radius = body.radius < 0 ? body.target
                    : body.radius + (body.target - body.radius) * Ease::approach(dt, Shape::radiusSeconds);
                body.angle = std::fmod(body.angle + 2 * pi / period(body.radius) * dt, 2 * pi);
                body.size = planetSize(body.lengthMs);
                body.at = pointAt(body.radius, body.angle);
            }
            body.opacity = body.shown.value();
            if (body.move != Body::Move::None && body.moveProgress < 1) {
                // One continuous move, dimming on its way (Fade::pass); a
                // planet taken into the sun fades out as it goes.
                const auto passage = Fade::pass({0, 0}, {1, 0}, body.moveProgress,
                                                body.move == Body::Move::Absorbed ? Fade::Way::Leaves : Fade::Way::Moves);
                const QVector3D to = body.move == Body::Move::Absorbed ? centre_ : body.at;
                body.at = body.moveFrom + (to - body.moveFrom) * float(passage.at.x());
                body.opacity *= passage.strength;
                if (body.move == Body::Move::Absorbed) body.size *= 1 - .6 * passage.at.x();
            } else if (body.move == Body::Move::Captured) {
                body.move = Body::Move::None;
            }
            body.screen = toScreen(toClip(body.at));
            body.pixelRadius = pixelsFor(body.at, body.size);
            body.labeled = body.seen && body.move != Body::Move::Absorbed
                && (body.comet ? body.guest : labeled++ < Shape::labeledPlanets);
        }
        bodies_.erase(std::remove_if(bodies_.begin(), bodies_.end(), [](const Body& body) {
            return (body.move == Body::Move::Absorbed && body.moveProgress >= 1) || (!body.seen && body.move != Body::Move::Absorbed && body.shown.hidden());
        }), bodies_.end());
    }

    // Reads the covers of the sun and of every body, and moves each cover
    // that has arrived into a texture.
    void keepCovers(double dt)
    {
        QSet<QString> wanted;
        if (!sun_.cover.isEmpty()) wanted.insert(sun_.cover);
        if (!sun_.previousCover.isEmpty()) wanted.insert(sun_.previousCover);
        for (const Body& body : bodies_) if (!body.cover.isEmpty()) wanted.insert(body.cover);
        covers_.keep(wanted);
        for (auto i = textures_.begin(); i != textures_.end();) {
            if (wanted.contains(i->first)) { ++i; continue; }
            if (i->second.id) gl_->glDeleteTextures(1, &i->second.id);
            i = textures_.erase(i);
        }
        for (const QString& url : wanted) {
            auto& texture = textures_[url];
            if (!texture.id) if (const QImage* image = covers_.image(url)) upload(texture, *image);
            texture.shown.advance(texture.id != 0, dt);
        }
    }
    void upload(Texture& texture, const QImage& image)
    {
        const QImage pixels = image.convertToFormat(QImage::Format_RGBA8888);
        gl_->glGenTextures(1, &texture.id);
        gl_->glBindTexture(GL_TEXTURE_2D, texture.id);
        gl_->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        gl_->glPixelStorei(GL_UNPACK_ALIGNMENT, 4); gl_->glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        gl_->glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0); gl_->glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
        gl_->glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, pixels.width(), pixels.height(), 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.constBits());
        gl_->glGenerateMipmap(GL_TEXTURE_2D);
        gl_->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        gl_->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        gl_->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        gl_->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        gl_->glBindTexture(GL_TEXTURE_2D, 0);
        texture.size = pixels.size();
        // The cover's mean colour, brightened, lights the planet's rim and
        // its trail.
        QColor mean = QColor(image.scaled(1, 1, Qt::IgnoreAspectRatio, Qt::SmoothTransformation).pixel(0, 0)).toHsv();
        mean.setHsv(mean.hue(), std::min(255, int(mean.saturation() * 1.2)), std::max(190, mean.value()));
        texture.average = rgb(mean);
    }
    QVector3D tintOf(const QString& url, const QColor& fallback) const
    {
        const auto i = textures_.find(url);
        return i == textures_.end() || !i->second.id ? rgb(fallback) : i->second.average;
    }

    // --- drawing ---------------------------------------------------------

    // Adds a line through `points` to the far or the near list, by the side
    // of the sun each segment lies on; `tint` is premultiplied.
    void addLine(const std::vector<QVector3D>& points, const std::vector<QVector4D>& tint, const std::vector<float>& widths, bool soft)
    {
        const std::size_t n = points.size();
        if (n < 2) return;
        std::vector<QVector4D> clip(n);
        std::vector<QVector2D> pixel(n);
        for (std::size_t i = 0; i < n; ++i) {
            clip[i] = toClip(points[i]);
            pixel[i] = QVector2D(clip[i].x() / clip[i].w() * size_.width() / 2, clip[i].y() / clip[i].w() * size_.height() / 2);
        }
        std::vector<QVector4D> left(n), right(n);
        std::vector<float> half(n);
        for (std::size_t i = 0; i < n; ++i) {
            QVector2D direction = pixel[std::min(i + 1, n - 1)] - pixel[i == 0 ? 0 : i - 1];
            if (direction.lengthSquared() < 1e-6f) direction = QVector2D(1, 0);
            direction.normalize();
            half[i] = widths[i] / 2 + (soft ? 0.F : 1.F);
            const QVector2D normal(-direction.y(), direction.x());
            const QVector4D offset(normal.x() * half[i] * 2 / size_.width() * clip[i].w(), normal.y() * half[i] * 2 / size_.height() * clip[i].w(), 0, 0);
            left[i] = clip[i] + offset; right[i] = clip[i] - offset;
        }
        const auto vertex = [&](const QVector4D& at, std::size_t i, float side) {
            return LineVertex{{at.x(), at.y(), at.z(), at.w()}, {tint[i].x(), tint[i].y(), tint[i].z(), tint[i].w()},
                              {side * half[i], widths[i] / 2, soft ? 1.F : 0.F}};
        };
        for (std::size_t i = 0; i + 1 < n; ++i) {
            const bool near = QVector3D::dotProduct((points[i] + points[i + 1]) / 2 - centre_, toward()) > 0;
            auto& out = near ? nearLines_ : farLines_;
            out.push_back(vertex(left[i], i, 1)); out.push_back(vertex(right[i], i, -1)); out.push_back(vertex(left[i + 1], i + 1, 1));
            out.push_back(vertex(right[i], i, -1)); out.push_back(vertex(right[i + 1], i + 1, -1)); out.push_back(vertex(left[i + 1], i + 1, 1));
        }
    }
    static QVector4D premultiplied(const QVector3D& color, double alpha)
    {
        const float a = float(std::clamp(alpha, 0.0, 1.0));
        return {color.x() * a, color.y() * a, color.z() * a, a};
    }

    void buildLines()
    {
        farLines_.clear(); nearLines_.clear();
        const double u = size_.height() / 1600.0, shown = shown_.value();
        // The time rings, dashed.
        const QVector3D ink = rgb(ringInk());
        for (const int minutes : Shape::ringMinutes) {
            if (minutes > horizon_) break;
            const double radius = radiusFor(minutes * 60000.0);
            for (int dash = 0; dash < Shape::ringDashes; dash += 2) {
                std::vector<QVector3D> points;
                for (int k = 0; k <= 2; ++k) points.push_back(pointAt(radius, 2 * pi * (dash + k * .5) / Shape::ringDashes));
                addLine(points, std::vector<QVector4D>(points.size(), premultiplied(ink, .34 * shown)), std::vector<float>(points.size(), float(1.8 * u)), false);
            }
        }
        for (const Body& body : bodies_) {
            if (body.opacity <= .01) continue;
            if (!body.comet) {
                // The trail behind a planet: where it was in the last
                // trailSeconds.
                const double sweep = std::min(2 * pi * Shape::trailTurn, 2 * pi / period(body.radius) * Shape::trailSeconds);
                std::vector<QVector3D> points; std::vector<QVector4D> tint; std::vector<float> widths;
                const QVector3D color = tintOf(body.cover, ringInk());
                for (int k = 0; k <= Shape::trailPoints; ++k) {
                    const double share = double(k) / Shape::trailPoints;
                    points.push_back(body.move == Body::Move::None ? pointAt(body.radius, body.angle - sweep * (1 - share)) : body.at);
                    tint.push_back(premultiplied(color, .7 * share * share * body.opacity * shown));
                    widths.push_back(float((1.2 + 3 * share) * u));
                }
                if (body.move == Body::Move::None) addLine(points, tint, widths, false);
            } else {
                // Two tails point away from the sun: a straight blue one and
                // a curved one in the cover's colour, longer near the sun.
                const QVector3D out = (body.at - centre_).normalized();
                const double distance = (body.at - centre_).length();
                const double length = std::clamp(1.1 / std::max(.3, distance), .25, 1.0);
                const QVector3D ahead = (cometAt(body.anomaly + .02, body.periapsis) - body.at).normalized();
                const QVector3D dust = tintOf(body.cover, coolAccent());
                for (const bool ion : {true, false}) {
                    std::vector<QVector3D> points; std::vector<QVector4D> tint; std::vector<float> widths;
                    for (int k = 0; k <= Shape::tailPoints; ++k) {
                        const double s = double(k) / Shape::tailPoints;
                        const QVector3D bend = ion ? QVector3D() : -ahead * float(.35 * s * s * length);
                        points.push_back(body.at + out * float(s * length * (ion ? 1.0 : .8)) + bend);
                        const double fade = (1 - s) * (1 - s);
                        tint.push_back(premultiplied(ion ? rgb(coolAccent()) : dust, (ion ? .55 : .7) * fade * body.opacity * shown));
                        widths.push_back(float(std::max(1.0, body.pixelRadius * (ion ? 1.2 : 2.4) * (1 - .7 * s) + 6 * s * u)));
                    }
                    addLine(points, tint, widths, true);
                }
            }
        }
    }

    void drawLines(const std::vector<LineVertex>& lines)
    {
        if (lines.empty()) return;
        lineProgram_.bind();
        gl_->glBindVertexArray(lineArray_);
        gl_->glBindBuffer(GL_ARRAY_BUFFER, lineBuffer_);
        gl_->glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(lines.size() * sizeof(LineVertex)), lines.data(), GL_STREAM_DRAW);
        gl_->glDrawArrays(GL_TRIANGLES, 0, GLsizei(lines.size()));
        gl_->glBindVertexArray(0);
    }

    struct Quad {
        int kind;                     // 0 planet, 1 sun, 2 comet head
        QVector3D at;
        double radius, extent, opacity;
        QString coverA, coverB;
        double mixB;
        QVector3D placeholder, glow;
    };
    void drawQuad(const Quad& quad)
    {
        const QVector4D centre = toClip(quad.at);
        const QMatrix4x4& projection = cube_->m_projection;
        const float reach = float(quad.radius * quad.extent);
        bodyProgram_.bind();
        bodyProgram_.setUniformValue("centerClip", centre);
        bodyProgram_.setUniformValue("halfClip", QVector2D(reach * projection(0, 0), reach * projection(1, 1)));
        bodyProgram_.setUniformValue("extent", float(quad.extent));
        bodyProgram_.setUniformValue("kind", quad.kind);
        const QVector3D light = quad.kind == 1 ? QVector3D(0, 0, 1) : (centre_ - quad.at).normalized();
        bodyProgram_.setUniformValue("light", light);
        bodyProgram_.setUniformValue("glow", quad.glow);
        bodyProgram_.setUniformValue("accent", rgb(warmAccent(palette_)));
        bodyProgram_.setUniformValue("placeholder", quad.placeholder);
        bodyProgram_.setUniformValue("opacity", float(quad.opacity));
        const double pixels = std::max(1.0, pixelsFor(quad.at, quad.radius));
        bodyProgram_.setUniformValue("pixels", float(pixels));
        // A cover of coverSide texels spans the disk's diameter.
        bodyProgram_.setUniformValue("coverLod", float(std::max(0.0, std::log2(coverSide / (2 * pixels)))));
        bodyProgram_.setUniformValue("time", float(time_));
        bodyProgram_.setUniformValue("progress", float(sun_.lengthMs > 0 ? std::clamp(position() / sun_.lengthMs, 0.0, 1.0) : 0.0));
        bodyProgram_.setUniformValue("lit", float(.35 + .65 * sun_.lit.value()));
        bodyProgram_.setUniformValue("flash", float(sun_.flash));
        const auto bind = [this](int unit, const QString& url, const char* sampler, const char* level) {
            const auto i = textures_.find(url);
            const bool held = i != textures_.end() && i->second.id;
            gl_->glActiveTexture(GL_TEXTURE0 + unit);
            gl_->glBindTexture(GL_TEXTURE_2D, held ? i->second.id : blank_);
            bodyProgram_.setUniformValue(sampler, unit);
            bodyProgram_.setUniformValue(level, float(held ? i->second.shown.value() : 0.0));
        };
        bind(0, quad.coverA, "coverA", "shownA");
        bind(1, quad.coverB, "coverB", "shownB");
        bodyProgram_.setUniformValue("mixB", float(quad.mixB));
        gl_->glBindVertexArray(quadArray_);
        gl_->glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        gl_->glBindVertexArray(0);
        gl_->glActiveTexture(GL_TEXTURE1); gl_->glBindTexture(GL_TEXTURE_2D, 0);
        gl_->glActiveTexture(GL_TEXTURE0); gl_->glBindTexture(GL_TEXTURE_2D, 0);
    }
    Quad bodyQuad(const Body& body) const
    {
        const QVector3D glow = tintOf(body.cover, body.comet ? coolAccent() : ringInk());
        return {body.comet ? 2 : 0, body.at, body.size, body.comet ? Shape::cometGlow : Shape::planetGlow, body.opacity * shown_.value(),
                body.cover, body.cover, 0, QVector3D(.24F, .28F, .36F), glow};
    }

    void draw()
    {
        if (QOpenGLContext::currentContext() != owner_ || shown_.hidden()) return;
        QElapsedTimer timing; timing.start();
        buildLines();
        gl_->glEnable(GL_DEPTH_TEST); gl_->glDepthFunc(GL_LEQUAL); gl_->glDepthMask(GL_FALSE);
        gl_->glDisable(GL_CULL_FACE); gl_->glDisable(GL_SCISSOR_TEST);
        gl_->glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        gl_->glEnable(GL_BLEND); gl_->glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
        gl_->glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
        // Behind the sun, the sun, and in front of it; within each side the
        // bodies from far to near.
        std::vector<const Body*> far, near;
        for (const Body& body : bodies_) {
            if (body.opacity <= .01) continue;
            (QVector3D::dotProduct(body.at - centre_, toward()) > 0 ? near : far).push_back(&body);
        }
        const auto farther = [](const Body* a, const Body* b) { return a->at.z() < b->at.z(); };
        std::sort(far.begin(), far.end(), farther); std::sort(near.begin(), near.end(), farther);
        drawLines(farLines_);
        for (const Body* body : far) drawQuad(bodyQuad(*body));
        if (sun_.known || !sun_.previousCover.isEmpty()) {
            const double change = sun_.change.value();
            drawQuad({1, sun_.at, Shape::sunRadius, Shape::corona, shown_.value(), sun_.previousCover.isEmpty() ? sun_.cover : sun_.previousCover,
                      sun_.cover, sun_.previousCover.isEmpty() ? 0.0 : change, rgb(warmAccent(palette_).darker(160)), QVector3D()});
        }
        drawLines(nearLines_);
        for (const Body* body : near) drawQuad(bodyQuad(*body));
        drawMs_ = timing.nsecsElapsed() / 1e6;
    }

    // --- the actors: the tags and the rings' labels -----------------------

    // The actors come and go through fade groups (scene::Frame::group): the
    // rings' labels in one, each tag with its ring in a group of its own. A
    // switched-off system stops submitting them at once, so the scene fades
    // them out at the same pace as the system's own fade.
    void submit(scene::Frame& frame)
    {
        actorNames_.clear();
        if (!enabled_ || size_.isEmpty()) return;
        const double u = size_.height() / 1600.0;
        // Each ring is labelled where it leaves the sun's right side.
        const QFont ringFont = tagFont(16 * u, false);
        const auto rings = frame.group(QStringLiteral("songOrbits.rings"));
        for (const int minutes : Shape::ringMinutes) {
            if (minutes > horizon_) break;
            const QVector3D at = pointAt(radiusFor(minutes * 60000.0), -.2);
            const QPointF place = toScreen(toClip(at));
            const QString words = QStringLiteral("%1 min").arg(minutes);
            const QString name = QStringLiteral("songOrbits.ring.%1").arg(minutes);
            const QRectF box(place.x() - 60 * u, place.y() - 26 * u, 120 * u, 22 * u);
            const auto fitted = text_fit::fit(words, ringFont, box, Qt::AlignCenter, 1, 10);
            frame.add(name, float(cubeViewDistance - at.z()), [&](QPainter& p) {
                p.setOpacity(.8); p.setPen(ringInk()); text_fit::draw(p, fitted);
            });
            actorNames_ << name;
        }
        std::vector<QRectF> avoid;
        if (formations_) {
            for (const auto& panel : formations_->panels()) if (panel.shown && !panel.box.isEmpty()) avoid.push_back(panel.box);
            for (const auto& region : formations_->current().keepClear)
                if (region.shown && region.kind == QStringLiteral("text")) avoid.push_back(region.box);
        }
        const QRectF limit(QPointF(0, 0), QSizeF(size_));
        const QColor edge = warmAccent(palette_);
        for (const Body& body : bodies_) {
            if (!body.labeled || body.opacity <= .01 || body.title.isEmpty()) continue;
            const auto tag = frame.group(QStringLiteral("songOrbits.tag.") + body.key);
            const float depth = float(std::clamp(double(cubeViewDistance) - body.at.z(), double(scene::nearestActorDepth) + .01,
                                                 double(scene::farthestActorDepth) - .01));
            // A thin ring marks the labelled body, and the tag is placed
            // against it (scene::placeTag).
            const QString halo = QStringLiteral("songOrbits.halo.") + body.key;
            const double r = body.pixelRadius + 4 * u;
            frame.add(halo, depth, [&](QPainter& p) {
                p.setOpacity(.7); p.setBrush(Qt::NoBrush);
                p.setPen(QPen(body.comet ? coolAccent() : edge, std::max(1.0, 1.6 * u)));
                p.drawEllipse(body.screen, r, r);
            });
            actorNames_ << halo;
            const QFont font = tagFont((body.comet ? 19 : 18) * u, true);
            const double widest = font.pixelSize() * 18;
            const QString name = QStringLiteral("songOrbits.tag.") + body.key;
            const QColor rim(edge.red(), edge.green(), edge.blue(), 150);
            if (!body.comet || body.dedication.isEmpty()) {
                const auto placed = scene::placeTag(frame, name, halo, body.screen.x(), scene::tagSize(font, body.title, widest),
                                                    scene::TagSide::Below, 6 * u, limit, avoid);
                if (placed.box.isEmpty()) continue;
                scene::addTag(frame, name, depth, QPointF(placed.box.center().x(), placed.box.top()), body.title, font, stageWords(), rim, widest);
                actorNames_ << name;
                continue;
            }
            // A guest's comet: the title, and the dedication under it, in one
            // tag with the scene's tag backing and insets.
            const QFont small = tagFont(15 * u, false);
            const QFontMetricsF titleMetrics(font), lineMetrics(small);
            const double titleHeight = titleMetrics.height() * scene::tagHeight, inset = titleHeight * scene::tagInset;
            const QSizeF titleSize = scene::tagSize(font, body.title, widest), lineSize = scene::tagSize(small, body.dedication, widest);
            const QSizeF size(std::max(titleSize.width(), lineSize.width()), titleHeight + lineMetrics.height());
            const auto placed = scene::placeTag(frame, name, halo, body.screen.x(), size, scene::TagSide::Below, 6 * u, limit, avoid);
            if (placed.box.isEmpty()) continue;
            const QRectF box = placed.box;
            const auto title = text_fit::fit(body.title, font, QRectF(box.left() + inset, box.top(), box.width() - 2 * inset, titleHeight),
                                             Qt::AlignCenter, 1, scene::tagSmallestText(font));
            const auto words = text_fit::fit(body.dedication, small, QRectF(box.left() + inset, box.top() + titleHeight * .82,
                                             box.width() - 2 * inset, lineMetrics.height()), Qt::AlignCenter, 1, scene::tagSmallestText(small));
            frame.add(name, depth, [&](QPainter& p) {
                p.setPen(QPen(rim, std::max(1.0, titleHeight * scene::tagEdge))); p.setBrush(scene::tagBacking());
                p.drawRoundedRect(box, titleHeight / 2, titleHeight / 2);
                p.setPen(stageWords()); text_fit::draw(p, title);
                p.setPen(ringInk()); text_fit::draw(p, words);
            });
            frame.text.insert(name, text_fit::record(title));
            frame.text.insert(name + QStringLiteral(".dedication"), text_fit::record(words));
            actorNames_ << name;
        }
    }

    static void finishRemoval(CubeWidget* cube);

    CubeWidget* cube_;
    booth::CoverReads covers_;
    QObject* geometryOwner_ = nullptr;
    QObject* actorOwner_ = nullptr;
    QPointer<scene::Scene> scene_;
    QPointer<party::Formations> formations_;
    QOpenGLContext* owner_ = nullptr;
    QOpenGLFunctions_3_3_Core* gl_ = nullptr;
    QOpenGLShaderProgram bodyProgram_, lineProgram_;
    GLuint quadArray_ = 0, quadBuffer_ = 0, lineArray_ = 0, lineBuffer_ = 0, blank_ = 0;
    std::map<QString, Texture> textures_;
    std::vector<LineVertex> farLines_, nearLines_;

    bool enabled_ = true, removing_ = false, firstRead_ = true;
    Fade::Level shown_;
    QString stateFile_, stateError_, palette_;
    qint64 nextReadMs_ = 0, reads_ = 0, frames_ = 0;
    QElapsedTimer clock_;
    double time_ = 0, prepareMs_ = 0, drawMs_ = 0, scale_ = -1, outer_ = 2;
    int horizon_ = Shape::horizons.front();
    QSize size_;
    QMatrix4x4 mvp_;
    QVector3D centre_;
    Sun sun_;
    std::vector<Body> bodies_;
    QJsonObject handedPhases_;
    int phasesTaken_ = 0;
    QString absorbed_;   // the key of the last planet taken into the sun
    QStringList actorNames_;
};

Orbits* orbits = nullptr;
QAction* toggleAction = nullptr;
// The state file and whether the system is on are kept outside the system
// while it is off, so switching it on again uses the same file.
QString stateFile;
bool cameUp = false;
module_handover::Keeper keeper;
constexpr const char* descriptorName = "songs ahead orbiting the playing song";

QJsonObject handover()
{
    return {{QStringLiteral("installed"), orbits != nullptr && orbits->enabled()}, {QStringLiteral("stateFile"), stateFile},
            {QStringLiteral("phases"), orbits ? orbits->phases() : QJsonObject()}};
}

void syncToggleAction()
{
    if (toggleAction) { const QSignalBlocker blocker(toggleAction); toggleAction->setChecked(orbits && orbits->enabled()); }
    if (cameUp) keeper.write(handover());
}

// The widget's OpenGL context must be current.
void removeOrbits(CubeWidget* cube)
{
    if (!orbits) return;
    orbits->destroyGl();
    delete orbits;
    orbits = nullptr;
    cube->update();
}

void Orbits::finishRemoval(CubeWidget* cube)
{
    if (orbits && orbits->gone()) { removeOrbits(cube); syncToggleAction(); }
    else if (orbits) orbits->removing_ = false;
}

// Switches the system on or off. Returns false only when switching on failed.
// The widget's OpenGL context must be current.
bool setOrbitsEnabled(CubeWidget* cube, bool enabled, QString& error, bool atOnce = false, const QJsonObject& phases = {})
{
    if (enabled && !orbits) {
        auto* created = new Orbits(cube);
        created->setStateFile(stateFile);
        created->takePhases(phases);
        if (!created->install(error)) { created->destroyGl(); delete created; return false; }
        orbits = created;
        orbits->setEnabled(true, atOnce);
    } else if (orbits) {
        orbits->setEnabled(enabled);
    }
    syncToggleAction();
    return true;
}

void ensureToggleAction(CubeWidget* cube)
{
    if (toggleAction) return;
    toggleAction = scene_toggle::install(cube, QStringLiteral("actionSongOrbits"), QStringLiteral("Song &orbits"),
                                         QStringLiteral("Ctrl+Shift+Q"), [cube](bool enabled) {
        // The menu runs without a current context, and switching on needs
        // one, so the change waits for the next frame unless the cube's own
        // context is current.
        if (scene_toggle::ownContextIsCurrent(cube)) { QString ignored; setOrbitsEnabled(cube, enabled, ignored); return; }
        cube->enqueueRenderCallback([cube, enabled] { QString deferred; setOrbitsEnabled(cube, enabled, deferred); });
    });
    syncToggleAction();
}

QJsonObject statusOf()
{
    QJsonObject result = orbits ? orbits->status() : QJsonObject{{QStringLiteral("installed"), false}, {QStringLiteral("stateFile"), stateFile}};
    result.insert(QStringLiteral("menuToggle"), toggleAction != nullptr);
    result.insert(QStringLiteral("menuChecked"), toggleAction && toggleAction->isChecked());
    return result;
}

void release(const RuntimeAgentHost* host)
{
    if (!host || host->abi_version != RUNTIME_AGENT_ABI) return;
    auto* cube = static_cast<CubeWidget*>(host->find_qobject(host->agent_context, "cubeView"));
    if (!cube) { host->fail(host->invocation_context, "cubeView was not found"); return; }
    if (orbits && !scene_toggle::ownContextIsCurrent(cube)) {
        host->fail(host->invocation_context, "the cube's OpenGL context is not current in its paint; an earlier call in this frame left "
                                             "another context current, so the release did not run");
        return;
    }
    if (cameUp) keeper.writeLast(handover());
    const bool removed = orbits != nullptr;
    removeOrbits(cube);
    if (toggleAction) { const QSignalBlocker blocker(toggleAction); toggleAction->setChecked(false); }
    module_handover::markReleased(host, descriptorName);
    cameUp = false;
    module_handover::complete(host, QJsonObject{{QStringLiteral("removed"), removed}});
}

void run(const RuntimeAgentHost* host)
{
    if (!host || host->abi_version != RUNTIME_AGENT_ABI) return;
    QJsonObject request = module_handover::request(host);
    keeper.attach(host, descriptorName);
    auto* cube = static_cast<CubeWidget*>(host->find_qobject(host->agent_context, "cubeView"));
    if (!cube) { host->fail(host->invocation_context, "cubeView was not found"); return; }
    if (!scene_toggle::ownContextIsCurrent(cube)) {
        host->fail(host->invocation_context, "the cube's OpenGL context is not current in its paint; an earlier call in this frame left "
                                             "another context current, and GL work here would reach that one");
        return;
    }
    if (request.value(QStringLiteral("handover")).toBool()) {
        module_handover::complete(host, cameUp ? handover() : module_handover::handed(host, descriptorName));
        return;
    }
    if (request.value(QStringLiteral("status")).toBool()) { module_handover::complete(host, statusOf()); return; }
    // A generation that comes up takes the state handed over by the previous
    // one as defaults; the request's own fields override them. A system that
    // was shown comes up shown at once, where the previous one left it.
    bool atOnce = false;
    QJsonObject phases;
    if (!cameUp) {
        QJsonObject handed = module_handover::handed(host, descriptorName);
        if (handed.contains(QStringLiteral("installed"))) {
            atOnce = handed.value(QStringLiteral("installed")).toBool();
            if (!atOnce) handed.insert(QStringLiteral("restore"), true);
        }
        phases = handed.value(QStringLiteral("phases")).toObject();
        handed.remove(QStringLiteral("installed")); handed.remove(QStringLiteral("phases"));
        request = module_handover::withHandover(handed, request);
    }
    if (request.contains(QStringLiteral("stateFile"))) {
        stateFile = request.value(QStringLiteral("stateFile")).toString();
        if (orbits) orbits->setStateFile(stateFile);
    }
    ensureToggleAction(cube);
    const bool off = request.value(QStringLiteral("restore")).toBool() || request.value(QStringLiteral("remove")).toBool()
        || (request.value(QStringLiteral("toggle")).toBool() && orbits && orbits->enabled());
    QString error;
    if (!setOrbitsEnabled(cube, !off, error, atOnce, phases)) { host->fail(host->invocation_context, error.toLocal8Bit().constData()); return; }
    module_handover::markInstalled(host, descriptorName);
    cameUp = true;
    keeper.write(handover());
    module_handover::complete(host, statusOf());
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
