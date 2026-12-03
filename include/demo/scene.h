#pragma once

// This header is shared by the separately loaded modules that draw into the
// cube's scene: the cube demo's audio pulse, orbit and Möbius ring, and the
// booth's stage and dance. The registry is a child in the cube's QObject tree,
// one object per identity of its code (registries.h), and not a static local
// to one module. The host keeps loaded modules mapped, so the inline vtable of
// the module that created the registry remains valid across independent
// reloads.
#include "cube_widget.h"
#include "gpu_timeline.h"
#include "demo/registries.h"
#include "demo/text_fit.h"

#include <QAbstractAnimation>
#include <QPropertyAnimation>
#include <QByteArray>
#include <QCoreApplication>
#include <QEasingCurve>
#include <QElapsedTimer>
#include <QEvent>
#include <QFontMetricsF>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QOpenGLContext>
#include <QOpenGLFramebufferObject>
#include <QOpenGLFunctions>
#include <QOpenGLFunctions_3_3_Core>
#include <QOpenGLPaintDevice>
#include <QOpenGLShaderProgram>
#include <QOpenGLVersionFunctionsFactory>
#include <QOpenGLWidget>
#include <QPaintEngine>
#include <QPainter>
#include <QPainterPath>
#include <QPicture>
#include <QPixmap>
#include <QPointF>
#include <QRegion>
#include <QStringList>
#include <QSet>
#include <QPointer>
#include <QTimer>
#include <QVariant>
#include <QVector2D>
#include <QVector4D>

#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <functional>
#include <map>
#include <memory>
#include <numbers>
#include <numeric>
#include <utility>
#include <vector>

namespace scene {


// QPainter's arcs measure angles in sixteenths of a degree.
inline constexpr int arcUnits = 16;
// Time units: the clocks of the modules that share the scene count
// milliseconds or nanoseconds.
inline constexpr int msPerSecond = 1000;
inline constexpr double nsPerMs = 1e6;
// Returns the seconds since the clock's last lap and restarts the clock; the
// first call starts it and returns 0.
inline double lapSeconds(QElapsedTimer& clock) { return clock.isValid() ? clock.restart() / double(msPerSecond) : (clock.start(), 0.0); }

// This header defines how things change over time, in three parts used by
// every module that draws on this screen: Ease, the curve of each kind of
// change; Fade, how things come onto the screen, leave it, pass to another
// place and wait; and motion, how a performer or a prop moves out of the way.
//
// Ease is the one rule for how a change eases over time, in the painting of
// the booth stage, the dance and the board and in the Qt animations of the
// stage's panels. Each kind of change takes its curve from here; its duration
// stays with the change, and a fade takes Fade's pace.
//
// Painted changes:
//  - inOut: a change that starts and ends at rest, such as every fade and
//    crossfade, a queue card travelling to its next place, the lens's zoom,
//    and the board's rings growing and its lights and tours coming and
//    going. It speeds up gently and slows down to a stop (smoothstep).
//  - steady: a change at a constant rate, for a fade that runs along with a
//    motion or a flash and ends with it: the confetti pieces, the delivered
//    record on the deck, the board's rings and flashes and the ripples on
//    its floor; and the stadium card's fade.
//  - approach: a position that chases a target that may change at any time,
//    covering the same share of the remaining way in the same time
//    (exponential), as the board's docks do. A performer or a prop moving out
//    of the way uses motion (below) instead; motion limits its speed and
//    eases it at both ends.
// Qt animations:
//  - settle: a change that responds to the user's own input, such as the
//    Magic box panel growing to its content or its list scrolling to the
//    chosen row. It starts at full speed, so the response is not held back,
//    and slows down to a stop (cubic, out).
//  - spring: the Magic box's highlight moving to its row. It passes the row
//    and comes back; springOvershoot is the curve's overshoot parameter, and
//    1.05 passes the row by about 4% of the move (back, out).
//  - responseFade: the Magic box panel fading in or out as the user opens or
//    leaves it, at Fade::responseSeconds (quadratic, in and out).
//  - scrollToNew: the chat scrolling to content that arrived (cubic, in and
//    out).
struct Ease {
    static double inOut(double x) { x = std::clamp(x, 0.0, 1.0); return x * x * (3 - 2 * x); }
    static double steady(double x) { return std::clamp(x, 0.0, 1.0); }
    // Returns the share of the remaining way covered by an approach in
    // `elapsed` seconds, when it covers most of it (1 - 1/e) in `seconds`.
    static double approach(double elapsed, double seconds) { return 1 - std::exp(-std::max(0.0, elapsed) / seconds); }
    static constexpr double springOvershoot = 1.05;
    static QEasingCurve settle() { return QEasingCurve::OutCubic; }
    static QEasingCurve spring()
    {
        QEasingCurve result(QEasingCurve::OutBack);
        result.setOvershoot(springOvershoot);
        return result;
    }
    static QEasingCurve responseFade() { return QEasingCurve::InOutQuad; }
    static QEasingCurve scrollToNew() { return QEasingCurve::InOutCubic; }
};

// Fade is the one rule for how things come onto the screen and leave it,
// whether the scene composites the fade (a fade group, Frame::group) or the
// stage paints it over the scene (Fade::Level). A fade takes `seconds` from
// hidden to shown and back, eased at both ends (Ease::inOut).
struct Fade {
    static constexpr double seconds = .8;
    // The pace of an element that responds to the user's own input, such as a
    // panel opening as the user types: shorter, so the response is not held
    // back.
    static constexpr double responseSeconds = .17;
    // An element that moves to another place goes there in one continuous move,
    // eased at both ends, so the eye can follow it from where it leaves to
    // where it lands. A move along the screen is a large motion for someone
    // watching it, so on its way the element dims to passStrength at the middle
    // and comes back: the viewer still sees where the element went, and the
    // motion draws less attention. An element that comes onto the screen as it
    // moves fades in on its way (Way::Arrives), and one that leaves it fades
    // out (Way::Leaves). An element that changes as it moves, such as a
    // numbered card, crossfades its two looks on the way (Passage::before,
    // after).
    static constexpr double passStrength = .35;
    // A panel that unfolds as it comes in, such as the Magic box's, grows
    // from 1 - unfoldShare of its size.
    static constexpr double unfoldShare = .4;
    enum class Way { Moves, Arrives, Leaves };
    // Passage holds the position of an element moving from `from` to `to` at
    // `progress` (0 to 1) of a fade, its strength, and the shares of that
    // strength taken by its look before the move and by its look after it.
    struct Passage {
        QPointF at; double strength;
        double before, after;
    };
    static Passage pass(QPointF from, QPointF to, double progress, Way way = Way::Moves)
    {
        const double e = Ease::inOut(progress);
        const double strength = way == Way::Arrives ? e : way == Way::Leaves ? 1 - e
            : 1 - (1 - passStrength) * std::sin(std::numbers::pi * e);
        return {from + (to - from) * e, strength, strength * (1 - e), strength * e};
    }
    // A level that moves towards shown or hidden at the fade's pace, from its
    // current value, so a change of mind halfway does not jump.
    class Level {
    public:
        explicit Level(bool shown = false) : level_(shown ? 1 : 0) {}
        // Moves the level by `elapsed` seconds towards `shown`. Returns true
        // while the level is still moving: until it has reached `shown`'s
        // end, and in the step that reaches it. A step of zero elapsed time,
        // such as the first one after a frame clock starts, leaves a level
        // that has yet to move in the moving state.
        bool advance(bool shown, double elapsed)
        {
            const double before = level_, step = std::max(0.0, elapsed) / seconds, end = shown ? 1 : 0;
            level_ = std::clamp(level_ + (shown ? step : -step), 0.0, 1.0);
            return level_ != before || level_ != end;
        }
        double value() const { return Ease::inOut(level_); }   // eased, 0 hidden to 1 shown
        bool hidden() const { return level_ <= 0; }
        bool shown() const { return level_ >= 1; }
    private:
        double level_;
    };
    // The timing of the last transition, including the first frame that drew
    // it at intermediate opacity. The record is kept after the fade finishes.
    struct Transition {
        bool target = false;
        qint64 start = 0, partialAt = 0, end = 0;
        double partial = 0;
        int retained = 0;
        bool advance(Level& level, bool shown, double elapsed, qint64 frame, int actors = 0)
        {
            if (target != shown) *this = {shown, frame};
            const bool moving = level.advance(shown, elapsed);
            if (!start || end) return moving;
            if (level.hidden() || level.shown()) {
                if (shown ? level.shown() : level.hidden()) end = frame;
            } else if (!partialAt) {
                partialAt = frame; partial = level.value(); retained = actors;
            }
            return moving;
        }
        QJsonObject status() const
        {
            return {{QStringLiteral("target"), target}, {QStringLiteral("start"), start},
                    {QStringLiteral("partialAt"), partialAt}, {QStringLiteral("partial"), partial},
                    {QStringLiteral("end"), end}, {QStringLiteral("retained"), retained}};
        }
    };
    // Wait describes a waiting period of the screen: a command being
    // confirmed, content being read, a fresh state being awaited. A wait that
    // ends within waitSeconds is not shown at all: the screen keeps its
    // content until the outcome replaces it, and a control keeps its look. A
    // wait that lasts longer comes onto the screen and leaves it like anything
    // else, as a Level at the fade's pace, so the outcome that ends it
    // crossfades with it. Content for a screen is read before anyone asks for
    // it wherever possible, so a wait is the exception.
    static constexpr double waitSeconds = 1;
    class Wait {
    public:
        // Moves the wait by `elapsed` seconds; `waiting` is true while the wait
        // is under way. Returns true while the shown level is moving.
        bool advance(bool waiting, double elapsed)
        {
            lasted_ = waiting ? lasted_ + std::max(0.0, elapsed) : 0;
            return level_.advance(shown(), elapsed);
        }
        double value() const { return level_.value(); } // eased, 0 hidden to 1 shown
        bool shown() const { return lasted_ > waitSeconds; } // under way, and for longer than waitSeconds
        bool hidden() const { return level_.hidden(); }
        double lasted() const { return lasted_; } // seconds since the wait began, 0 outside a wait
    private:
        double lasted_ = 0;
        Level level_;
    };
};

// motion is the third part, beside Ease and Fade: how a performer or a prop
// moves out of the way, or changes its size. Every such move goes through
// these functions, so the speed is set here once, and each module that moves
// something reports the rule in its status (report).
//
// A move follows its target at no more than `speed` pixels per second on a
// pane `referenceWidth` pixels wide, and proportionally faster or slower on a
// wider or narrower pane; the target may change every frame. It speeds up
// over `rampSeconds` and slows down so that it stops at the target, so it
// eases at both ends; a 100-pixel step takes about 0.8 s. A size follows the
// same law on a logarithmic scale, changing by no more than `scaleRate` of
// itself per second. A long pause between frames moves a step of at most
// `longestStep` seconds, so a pane that was hidden does not jump either.
//
// The only instant move is the caller's guard for text: a performer that
// would cover text that is shown already, as when an act changes and its
// text appears shown, is placed clear of it at once (`place`).
namespace motion {

inline constexpr double speed = 180;            // pixels per second on a pane of referenceWidth
inline constexpr double referenceWidth = 1440;  // pixels
inline constexpr double rampSeconds = .25;      // time to reach full speed, and to stop from it
inline constexpr double scaleRate = .6;         // fraction of the scale per second
inline constexpr double longestStep = .1;       // seconds a single frame may move

// A position that follows a target. `velocity` is per second.
struct Follower {
    QPointF at, velocity;
    double time = -1;
    bool placed() const { return time >= 0; }
};

// Returns the top speed of a position on a pane `paneWidth` pixels wide, in
// the caller's coordinates, with `unitPixels` pane pixels per unit.
inline double topSpeed(double paneWidth, double unitPixels = 1)
{
    return speed * paneWidth / referenceWidth / std::max(1e-6, unitPixels);
}

// Places `follower` at `target` at once: its first step, and the guard for
// shown text.
inline QPointF place(Follower& follower, QPointF target, double now)
{
    follower.at = target; follower.velocity = {}; follower.time = now;
    return target;
}

// Moves `follower` toward `target` for the time since its last step, at no
// more than `top` units per second, and returns where it is.
inline QPointF step(Follower& follower, QPointF target, double now, double top)
{
    if (!follower.placed()) return place(follower, target, now);
    const double dt = std::clamp(now - follower.time, 0.0, longestStep);
    follower.time = now;
    const QPointF offset = target - follower.at;
    const double distance = std::hypot(offset.x(), offset.y()), accel = top / rampSeconds;
    // A step that reaches the target, at once or by moving, sets the
    // follower's velocity to the offset covered in that step divided by the
    // step's time, so a target that moves on a little each frame, as a drift
    // back to a mark does down to its last pixels, keeps the follower's speed
    // above zero while it follows; a target that stays still leaves the speed
    // at zero. The velocity is capped at `top`, so two steps a moment apart do
    // not make the speed exceed it.
    const auto reach = [&] {
        follower.at = target; follower.velocity = dt > 0 ? offset / dt : QPointF();
        if (const double speed = std::hypot(follower.velocity.x(), follower.velocity.y()); speed > top)
            follower.velocity *= top / speed;
        return target;
    };
    if (distance < 1e-3 * top) return reach();
    // The largest speed that still lets the follower stop at the target, at
    // most top.
    const QPointF wanted = offset / distance * std::min(top, std::sqrt(2 * accel * distance));
    QPointF change = wanted - follower.velocity;
    const double length = std::hypot(change.x(), change.y());
    if (length > accel * dt) change *= accel * dt / length;
    follower.velocity += change;
    const QPointF moved = follower.velocity * dt;
    if (std::hypot(moved.x(), moved.y()) >= distance) return reach();
    follower.at += moved;
    return follower.at;
}

// Steps a follower on a pane `paneWidth` pixels wide, in coordinates with
// `unitPixels` pane pixels per unit, at that pane's top speed.
inline QPointF follow(Follower& follower, QPointF target, double now, double paneWidth, double unitPixels = 1)
{
    return step(follower, target, now, topSpeed(paneWidth, unitPixels));
}

// Returns the duration of a step of `follower` at `now`: the time since its
// last step, at most longestStep, and 0 for its first step.
inline double stepSeconds(const Follower& follower, double now)
{
    return follower.placed() ? std::clamp(now - follower.time, 0.0, longestStep) : 0.0;
}

// A spring that draws `offset` back toward zero; springBack returns how far it
// moves the offset in `seconds`. The offset shrinks by the share 1 - exp(-rate
// * seconds), so a second of steps draws it back as far at any step rate, and
// by no more than `most` pixels per second on each axis, so far from zero it
// drifts at that constant speed. An offset that would be left within springRest
// of zero on both axes is drawn all the way, so the drift ends and a follower
// of it stops, instead of following an exponential tail that never reaches
// zero.
inline constexpr double springRest = .01;   // pixels
inline QPointF springBack(QPointF offset, double rate, QPointF most, double seconds)
{
    const QPointF pull = -offset * (1 - std::exp(-rate * seconds));
    const QPointF moved{std::clamp(pull.x(), -most.x() * seconds, most.x() * seconds),
                        std::clamp(pull.y(), -most.y() * seconds, most.y() * seconds)};
    const QPointF left = offset + moved;
    return std::abs(left.x()) < springRest && std::abs(left.y()) < springRest ? -offset : moved;
}

// Returns the current speed of a follower, in pane pixels per second: the
// speed of its last step, zero once it has arrived.
inline double pixelsPerSecond(const Follower& follower, double unitPixels = 1)
{
    return std::hypot(follower.velocity.x(), follower.velocity.y()) * unitPixels;
}

// A scale that follows a target scale, through its logarithm.
struct Scale {
    Follower log;
    double value = 1;
    bool placed() const { return log.placed(); }
    // The current rate of change, as a fraction of the scale per second.
    double rate() const { return std::abs(log.velocity.x()); }
};

inline double place(Scale& scale, double target, double now)
{
    place(scale.log, QPointF(std::log(std::max(1e-6, target)), 0), now);
    return scale.value = target;
}

inline double follow(Scale& scale, double target, double now)
{
    if (!scale.placed() || !std::isfinite(scale.value)) return place(scale, target, now);
    step(scale.log, QPointF(std::log(std::max(1e-6, target)), 0), now, scaleRate);
    return scale.value = std::exp(scale.log.at.x());
}

// Returns the rule in the form used in each module's status, with the top
// speed on a pane `paneWidth` pixels wide.
inline QJsonObject report(double paneWidth)
{
    return {{QStringLiteral("speed"), speed}, {QStringLiteral("referenceWidth"), referenceWidth},
            {QStringLiteral("topSpeed"), topSpeed(paneWidth)}, {QStringLiteral("rampSeconds"), rampSeconds},
            {QStringLiteral("scaleRate"), scaleRate}, {QStringLiteral("longestStep"), longestStep}};
}

} // namespace motion

// GroundPlane describes one tilted ground plane under the host's perspective
// camera. Its reciprocal view depth is affine in screen y (a fraction of the
// height): at cubeRow it is the cube's depth, it grows by slope per height, and
// it stays between farthest and nearest. The fragment shaders'
// sceneGroundDepth() (withDepthSlice) and the scene's ground rows read these
// values too.
struct GroundPlane { static constexpr double cubeRow = .65, slope = .40, farthest = 18, nearest = 2.5; };
inline float groundDepth(double y)
{
    using G = GroundPlane;
    return static_cast<float>(1.0 / std::clamp(1.0 / cubeViewDistance + (y - G::cubeRow) * G::slope, 1.0 / G::farthest, 1.0 / G::nearest));
}
// Returns the row, as a fraction of the height, where the ground plane is at
// `depth`.
inline double groundRow(double depth) { return GroundPlane::cubeRow + (1.0 / depth - 1.0 / cubeViewDistance) / GroundPlane::slope; }
// The depths a scene actor may have: nearer or farther is refused.
inline constexpr float nearestActorDepth = .1F, farthestActorDepth = 100.F;


struct DepthSlice {
    enum Part { Whole = 0, FarOfGround = 1, NearOfGround = 2 };
    float farDepth = farthestActorDepth, nearDepth = nearestActorDepth;
    Part part = Whole;
    QMatrix4x4 projection;
    QVector4D viewport;
    QVector2D depthRange{0.F, 1.F};
    void apply(QOpenGLShaderProgram& program) const
    {
        program.setUniformValue("sceneClipEnabled", 1);
        program.setUniformValue("sceneClipPart", int(part));
        program.setUniformValue("sceneClipBounds", QVector2D(nearDepth, farDepth));
        program.setUniformValue("sceneProjection", QVector2D(projection(2, 2), projection(2, 3)));
        program.setUniformValue("sceneViewport", viewport);
        program.setUniformValue("sceneDepthRange", depthRange);
        program.setUniformValue("sceneCameraDistance", cubeViewDistance);
    }
    static void disable(QOpenGLShaderProgram& program) { program.setUniformValue("sceneClipEnabled", 0); }
};

inline QByteArray withDepthSlice(const char* fragmentSource)
{
    static constexpr auto declarations = R"glsl(
uniform int sceneClipEnabled;
uniform int sceneClipPart;
uniform vec2 sceneClipBounds;
uniform vec2 sceneProjection;
uniform vec4 sceneViewport;
uniform vec2 sceneDepthRange;
uniform float sceneCameraDistance;
float sceneGroundDepth() {
    float y = 1.0 - (gl_FragCoord.y - sceneViewport.y) / sceneViewport.w;
    return 1.0 / clamp(1.0 / sceneCameraDistance + (y - SCENE_GROUND_ROW) * SCENE_GROUND_SLOPE, 1.0 / SCENE_GROUND_FARTHEST, 1.0 / SCENE_GROUND_NEAREST);
}
bool sceneOutsideGroundInterval() {
    if (sceneClipEnabled == 0) return false;
    float g = sceneGroundDepth();
    return !(g > sceneClipBounds.x && g <= sceneClipBounds.y);
}
bool sceneOutsideDepthSlice() {
    if (sceneClipEnabled == 0) return false;
    float z = (gl_FragCoord.z - sceneDepthRange.x) / (sceneDepthRange.y - sceneDepthRange.x);
    float d = sceneProjection.y / (2.0 * z - 1.0 + sceneProjection.x);
    float n = sceneClipBounds.x, f = sceneClipBounds.y;
    float b = clamp(sceneGroundDepth(), n, f);
    if (sceneClipPart == 1) n = b;
    if (sceneClipPart == 2) f = b;
    return !(d > n && d <= f);
}
)glsl";
    // The ground plane's values come from GroundPlane, written as GLSL floats.
    const auto glsl = [](double value) { return QByteArray::number(value, 'f', 6); };
    QByteArray ground(declarations);
    ground.replace("SCENE_GROUND_ROW", glsl(GroundPlane::cubeRow)).replace("SCENE_GROUND_SLOPE", glsl(GroundPlane::slope))
          .replace("SCENE_GROUND_FARTHEST", glsl(GroundPlane::farthest)).replace("SCENE_GROUND_NEAREST", glsl(GroundPlane::nearest));
    QByteArray result(fragmentSource);
    const auto version = result.indexOf("#version");
    const auto end = version < 0 ? -1 : result.indexOf('\n', version);
    result.insert(end < 0 ? 0 : end + 1, ground);
    return result;
}

struct GeometryPasses {
    // The prepare pass advances the provider once per real frame. The draw
    // callbacks reuse that prepared state and must not advance clocks or emit
    // events.
    std::function<void()> prepare, background, opaque;
    std::function<bool()> translucentActive;
    std::function<void(const DepthSlice&)> translucent;
};

namespace detail {

// Records one actor's QPainter commands in memory, with shared copies of their
// paths, pens and fonts, and measures their device bounds as it goes, text
// included. Replaying does not need decoding, and the bounds do not need a
// second pass.
class Recording {
public:
    void replay(QPainter& painter, const QTransform& base, const QRect& slot) const;
    QRectF bounds;
private:
    friend class RecordingEngine;
    struct State {
        QPaintEngine::DirtyFlags dirty;
        QPen pen; QBrush brush, background; QPointF brushOrigin; QFont font;
        Qt::BGMode backgroundMode = Qt::TransparentMode; QTransform transform;
        Qt::ClipOperation clipOperation = Qt::NoClip; QRegion clipRegion; QPainterPath clipPath; bool clipEnabled = false;
        QPainter::RenderHints hints; QPainter::CompositionMode composition = QPainter::CompositionMode_SourceOver;
        qreal opacity = 1;
    };
    struct Command {
        enum Kind : quint8 { Apply, Path, Polygon, Polyline, ConvexPolygon, Rects, Lines, Ellipse, Points, Text, Image, Pixmap, TiledPixmap };
        Kind kind;
        int index = 0;   // into the matching store below
        int extra = 0;   // winding fill for polygons; image or pixmap index for images
    };
    std::vector<Command> commands;
    std::vector<State> states;
    std::vector<QPainterPath> paths;
    std::vector<QPolygonF> polygons;
    std::vector<std::pair<QRectF, QRectF>> rects;   // target and source, or one rectangle
    struct TextRun { QPointF origin; QString text; QFont font; };
    std::vector<TextRun> texts;
    std::vector<QImage> images;
    std::vector<QPixmap> pixmaps;
    std::vector<Qt::ImageConversionFlags> imageFlags;
};

class RecordingEngine final : public QPaintEngine {
public:
    RecordingEngine() : QPaintEngine(QPaintEngine::AllFeatures) {}
    bool begin(QPaintDevice*) override { transform_ = QTransform(); pen_ = QPen(); return true; }
    bool end() override { return true; }
    Type type() const override { return QPaintEngine::User; }
    void updateState(const QPaintEngineState& state) override
    {
        Recording::State copy; copy.dirty = state.state();
        if (copy.dirty & DirtyPen) pen_ = copy.pen = state.pen();
        if (copy.dirty & DirtyBrush) copy.brush = state.brush();
        if (copy.dirty & DirtyBrushOrigin) copy.brushOrigin = state.brushOrigin();
        if (copy.dirty & DirtyFont) copy.font = state.font();
        if (copy.dirty & DirtyBackground) copy.background = state.backgroundBrush();
        if (copy.dirty & DirtyBackgroundMode) copy.backgroundMode = state.backgroundMode();
        if (copy.dirty & DirtyTransform) transform_ = copy.transform = state.transform();
        if (copy.dirty & (DirtyClipRegion | DirtyClipPath)) copy.clipOperation = state.clipOperation();
        if (copy.dirty & DirtyClipRegion) copy.clipRegion = state.clipRegion();
        if (copy.dirty & DirtyClipPath) copy.clipPath = state.clipPath();
        if (copy.dirty & DirtyClipEnabled) copy.clipEnabled = state.isClipEnabled();
        if (copy.dirty & DirtyHints) copy.hints = state.renderHints();
        if (copy.dirty & DirtyCompositionMode) copy.composition = state.compositionMode();
        if (copy.dirty & DirtyOpacity) copy.opacity = state.opacity();
        push(Recording::Command::Apply, int(target->states.size())); target->states.push_back(std::move(copy));
    }
    void drawPath(const QPainterPath& path) override
    {
        stroke(path.controlPointRect()); push(Recording::Command::Path, int(target->paths.size())); target->paths.push_back(path);
    }
    void drawPolygon(const QPointF* points, int count, PolygonDrawMode mode) override
    {
        QPolygonF polygon(count); std::copy(points, points + count, polygon.begin());
        addPolygon(std::move(polygon), mode);
    }
    void drawPolygon(const QPoint* points, int count, PolygonDrawMode mode) override
    {
        QPolygonF polygon(count); for (int i = 0; i < count; ++i) polygon[i] = points[i];
        addPolygon(std::move(polygon), mode);
    }
    void drawRects(const QRectF* rects, int count) override
    {
        for (int i = 0; i < count; ++i) { stroke(rects[i]); push(Recording::Command::Rects, int(target->rects.size())); target->rects.push_back({rects[i], {}}); }
    }
    void drawRects(const QRect* rects, int count) override
    {
        for (int i = 0; i < count; ++i) { const QRectF rect(rects[i]); drawRects(&rect, 1); }
    }
    void drawLines(const QLineF* lines, int count) override
    {
        QPolygonF points; points.reserve(count * 2);
        for (int i = 0; i < count; ++i) points << lines[i].p1() << lines[i].p2();
        stroke(points.boundingRect()); push(Recording::Command::Lines, int(target->polygons.size())); target->polygons.push_back(std::move(points));
    }
    void drawLines(const QLine* lines, int count) override
    {
        for (int i = 0; i < count; ++i) { const QLineF line(lines[i]); drawLines(&line, 1); }
    }
    void drawEllipse(const QRectF& rect) override
    {
        stroke(rect); push(Recording::Command::Ellipse, int(target->rects.size())); target->rects.push_back({rect, {}});
    }
    void drawEllipse(const QRect& rect) override { drawEllipse(QRectF(rect)); }
    void drawPoints(const QPointF* points, int count) override
    {
        QPolygonF polygon(count); std::copy(points, points + count, polygon.begin());
        stroke(polygon.boundingRect()); push(Recording::Command::Points, int(target->polygons.size())); target->polygons.push_back(std::move(polygon));
    }
    void drawPoints(const QPoint* points, int count) override
    {
        for (int i = 0; i < count; ++i) { const QPointF point(points[i]); drawPoints(&point, 1); }
    }
    void drawTextItem(const QPointF& origin, const QTextItem& item) override
    {
        measure(transform_.mapRect(QRectF(origin.x(), origin.y() - item.ascent(), item.width(), item.ascent() + item.descent())), 2);
        // QPainter draws underline, overline and strike-out as separate lines,
        // so the replayed font must not draw them again.
        QFont font = item.font(); font.setUnderline(false); font.setOverline(false); font.setStrikeOut(false);
        push(Recording::Command::Text, int(target->texts.size())); target->texts.push_back({origin, item.text(), font});
    }
    void drawPixmap(const QRectF& rect, const QPixmap& pixmap, const QRectF& source) override
    {
        measure(transform_.mapRect(rect), 1);
        push(Recording::Command::Pixmap, int(target->rects.size()), int(target->pixmaps.size()));
        target->rects.push_back({rect, source}); target->pixmaps.push_back(pixmap);
    }
    void drawTiledPixmap(const QRectF& rect, const QPixmap& pixmap, const QPointF& offset) override
    {
        measure(transform_.mapRect(rect), 1);
        push(Recording::Command::TiledPixmap, int(target->rects.size()), int(target->pixmaps.size()));
        target->rects.push_back({rect, QRectF(offset, QSizeF())}); target->pixmaps.push_back(pixmap);
    }
    void drawImage(const QRectF& rect, const QImage& image, const QRectF& source, Qt::ImageConversionFlags flags) override
    {
        measure(transform_.mapRect(rect), 1);
        push(Recording::Command::Image, int(target->rects.size()), int(target->images.size()));
        target->rects.push_back({rect, source}); target->images.push_back(image); target->imageFlags.push_back(flags);
    }
    Recording* target = nullptr;
private:
    void push(Recording::Command::Kind kind, int index, int extra = 0) { target->commands.push_back({kind, index, extra}); }
    void addPolygon(QPolygonF polygon, PolygonDrawMode mode)
    {
        stroke(polygon.boundingRect());
        push(mode == PolylineMode ? Recording::Command::Polyline : mode == ConvexMode ? Recording::Command::ConvexPolygon
             : Recording::Command::Polygon, int(target->polygons.size()), mode == WindingMode);
        target->polygons.push_back(std::move(polygon));
    }
    void measure(const QRectF& device, double margin) { target->bounds |= device.adjusted(-margin, -margin, margin, margin); }
    // Strokes extend by their width: logically for normal pens, in device
    // pixels for cosmetic ones. A full width also covers miter joins and caps.
    void stroke(const QRectF& logical)
    {
        if (pen_.style() == Qt::NoPen) { measure(transform_.mapRect(logical), 1); return; }
        const double width = pen_.widthF();
        if (pen_.isCosmetic() || width <= 0) { measure(transform_.mapRect(logical), std::max(1.0, width) + 1); return; }
        measure(transform_.mapRect(logical.adjusted(-width, -width, width, width)), 1);
    }
    QTransform transform_;
    QPen pen_;
};

// A paint device for recording. Its metrics match QPicture's, and QPicture's
// logical DPI is the application default, the same DPI as
// QOpenGLPaintDevice's, so text keeps its size when replayed.
inline constexpr double millimetresPerInch = 25.4;
class RecordingDevice final : public QPaintDevice {
public:
    explicit RecordingDevice(QSize size) : size_(size) {}
    QPaintEngine* paintEngine() const override { return &engine; }
    mutable RecordingEngine engine;
protected:
    int metric(PaintDeviceMetric metric) const override
    {
        static const QPicture reference;
        switch (metric) {
        case PdmWidth: return size_.width();
        case PdmHeight: return size_.height();
        case PdmWidthMM: return qRound(size_.width() * millimetresPerInch / reference.logicalDpiX());
        case PdmHeightMM: return qRound(size_.height() * millimetresPerInch / reference.logicalDpiY());
        case PdmDpiX: case PdmPhysicalDpiX: return reference.logicalDpiX();
        case PdmDpiY: case PdmPhysicalDpiY: return reference.logicalDpiY();
        case PdmNumColors: return INT_MAX;
        case PdmDepth: return 32;
        case PdmDevicePixelRatio: return 1;
        case PdmDevicePixelRatioScaled: return int(devicePixelRatioFScale());
        default: return QPaintDevice::metric(metric);
        }
    }
private:
    QSize size_;
};

// Returns the area covered by `draw` on `device`, in device coordinates, text
// included.
inline QRectF measureOn(RecordingDevice& device, const std::function<void(QPainter&)>& draw)
{
    Recording drawing;
    device.engine.target = &drawing;
    { QPainter painter(&device); painter.setRenderHint(QPainter::Antialiasing);
      painter.setRenderHint(QPainter::TextAntialiasing); draw(painter); }
    device.engine.target = nullptr;
    return drawing.bounds;
}

// Qt's glyph caches place a text run on whole device pixels, while the shapes
// around it move by fractions of a pixel, so a title on the swaying tram or a
// tag on a walking robot would step against its own shapes. A run is therefore
// drawn from a cached image of its text, at its exact position with bilinear
// filtering. The paint engine keeps that image's texture between frames.
struct TextImage { QImage image; QPointF baseline; };   // baseline: the run's origin in image pixels
// Each module has its own cache: modules export only the agent's entry points
// (limit_module_exports in CMakeLists.txt), so this static is local to the
// module that compiles it.
inline const TextImage* textImage(const QString& text, const QFont& font, const QColor& color, qreal scaleX, qreal scaleY)
{
    static QHash<QString, TextImage> cache;
    const QString key = font.key() + QLatin1Char('\x1f') + QString::number(color.rgba(), 16) + QLatin1Char('\x1f')
        + QString::number(scaleX, 'g', 6) + QLatin1Char('\x1f') + QString::number(scaleY, 'g', 6) + QLatin1Char('\x1f') + text;
    if (const auto found = cache.constFind(key); found != cache.constEnd()) return &found.value();
    constexpr int cacheSize = 256;   // the number of images kept; a full cache is emptied and fills again
    if (cache.size() >= cacheSize) cache.clear();
    // Measure and paint at the recording device's DPI, so point-sized fonts
    // keep the size they were recorded with.
    static const QPicture reference;
    constexpr double metresPerInch = .0254;
    const int dotsX = qRound(reference.logicalDpiX() / metresPerInch), dotsY = qRound(reference.logicalDpiY() / metresPerInch);
    QImage probe(1, 1, QImage::Format_ARGB32_Premultiplied); probe.setDotsPerMeterX(dotsX); probe.setDotsPerMeterY(dotsY);
    const QFontMetricsF metrics(font, &probe);
    const QRectF box = metrics.boundingRect(text)
        | QRectF(0, -metrics.ascent(), metrics.horizontalAdvance(text), metrics.ascent() + metrics.descent());
    const int pad = 2;
    const QSize size(int(std::ceil(box.width() * scaleX)) + 2 * pad, int(std::ceil(box.height() * scaleY)) + 2 * pad);
    constexpr int largestImage = 4096;   // pixels each way; larger text is not drawn as an image
    if (box.isEmpty() || size.width() > largestImage || size.height() > largestImage) return nullptr;
    QImage image(size, QImage::Format_ARGB32_Premultiplied);
    image.setDotsPerMeterX(dotsX); image.setDotsPerMeterY(dotsY); image.fill(Qt::transparent);
    {
        QPainter painter(&image);
        painter.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing);
        painter.translate(pad, pad); painter.scale(scaleX, scaleY); painter.translate(-box.left(), -box.top());
        painter.setFont(font); painter.setPen(color); painter.drawText(QPointF(), text);
    }
    return &cache.insert(key, {image, QPointF(pad - box.left() * scaleX, pad - box.top() * scaleY)}).value();
}

// Replays into a painter whose base transform places the actor in its atlas
// slot. The slot stays clipped: an actor's own clip intersects it, and an actor
// that removes its clip returns to the slot.
inline void Recording::replay(QPainter& painter, const QTransform& base, const QRect& slot) const
{
    QTransform transform;
    const auto slotClip = [&] {
        painter.setWorldTransform(QTransform()); painter.setClipRect(slot, Qt::ReplaceClip); painter.setWorldTransform(transform * base);
    };
    painter.save();
    painter.setWorldTransform(base); slotClip();
    for (const auto& command : commands) {
        const int index = command.index;
        switch (command.kind) {
        case Command::Apply: {
            const auto& state = states[index];
            if (state.dirty & QPaintEngine::DirtyTransform) { transform = state.transform; painter.setWorldTransform(transform * base); }
            if (state.dirty & (QPaintEngine::DirtyClipRegion | QPaintEngine::DirtyClipPath)) {
                if (state.clipOperation == Qt::NoClip || state.clipOperation == Qt::ReplaceClip) slotClip();
                if (state.clipOperation != Qt::NoClip) {
                    if (state.dirty & QPaintEngine::DirtyClipPath) painter.setClipPath(state.clipPath, Qt::IntersectClip);
                    else painter.setClipRegion(state.clipRegion, Qt::IntersectClip);
                }
            } else if ((state.dirty & QPaintEngine::DirtyClipEnabled) && !state.clipEnabled) slotClip();
            if (state.dirty & QPaintEngine::DirtyPen) painter.setPen(state.pen);
            if (state.dirty & QPaintEngine::DirtyBrush) painter.setBrush(state.brush);
            if (state.dirty & QPaintEngine::DirtyBrushOrigin) painter.setBrushOrigin(state.brushOrigin);
            if (state.dirty & QPaintEngine::DirtyFont) painter.setFont(state.font);
            if (state.dirty & QPaintEngine::DirtyBackground) painter.setBackground(state.background);
            if (state.dirty & QPaintEngine::DirtyBackgroundMode) painter.setBackgroundMode(state.backgroundMode);
            if (state.dirty & QPaintEngine::DirtyHints) {
                painter.setRenderHints(painter.renderHints(), false); painter.setRenderHints(state.hints, true);
            }
            if (state.dirty & QPaintEngine::DirtyCompositionMode) painter.setCompositionMode(state.composition);
            if (state.dirty & QPaintEngine::DirtyOpacity) painter.setOpacity(state.opacity);
            break;
        }
        case Command::Path: painter.drawPath(paths[index]); break;
        case Command::Polygon: painter.drawPolygon(polygons[index], command.extra ? Qt::WindingFill : Qt::OddEvenFill); break;
        case Command::ConvexPolygon: painter.drawConvexPolygon(polygons[index]); break;
        case Command::Polyline: painter.drawPolyline(polygons[index]); break;
        case Command::Rects: painter.drawRect(rects[index].first); break;
        case Command::Lines: {
            const auto& points = polygons[index];
            for (qsizetype i = 0; i + 1 < points.size(); i += 2) painter.drawLine(points[i], points[i + 1]);
            break;
        }
        case Command::Ellipse: painter.drawEllipse(rects[index].first); break;
        case Command::Points: painter.drawPoints(polygons[index]); break;
        case Command::Text: {
            const auto& run = texts[index];
            const QTransform device = painter.combinedTransform();
            const QPen pen = painter.pen();
            const TextImage* cached = device.type() <= QTransform::TxScale && device.m11() > 0 && device.m22() > 0
                && pen.style() != Qt::NoPen && pen.brush().style() == Qt::SolidPattern
                ? textImage(run.text, run.font, pen.color(), device.m11(), device.m22()) : nullptr;
            if (cached) {
                painter.save();
                painter.setWorldTransform(QTransform()); painter.setRenderHint(QPainter::SmoothPixmapTransform);
                painter.drawImage(device.map(run.origin) - cached->baseline, cached->image);
                painter.restore();
            } else {
                // Rotated, sheared or patterned text keeps Qt's own text path.
                if (painter.font() != run.font) painter.setFont(run.font);
                painter.drawText(run.origin, run.text);
            }
            break;
        }
        case Command::Image:
            painter.drawImage(rects[index].first, images[command.extra], rects[index].second, imageFlags[command.extra]); break;
        case Command::Pixmap: painter.drawPixmap(rects[index].first, pixmaps[command.extra], rects[index].second); break;
        case Command::TiledPixmap: painter.drawTiledPixmap(rects[index].first, pixmaps[command.extra], rects[index].second.topLeft()); break;
        }
    }
    painter.restore();
}

// Paints into the atlas page's multisampled framebuffer. The page is bound
// through QOpenGLFramebufferObject, and QOpenGLFramebufferObject also records
// it as the context's current framebuffer: Qt's glyph cache copies through a
// framebuffer of its own
// and then rebinds that recorded one, so a raw glBindFramebuffer would send all
// following text and shapes to the cube's framebuffer.
class PageDevice final : public QOpenGLPaintDevice {
public:
    explicit PageDevice(QOpenGLFramebufferObject* page) : QOpenGLPaintDevice(page->size()), page_(page) { setPaintFlipped(true); }
    void ensureActiveTarget() override { page_->bind(); }
private:
    QOpenGLFramebufferObject* page_;
};

} // namespace detail

// Returns the area covered by `draw` on a pane of `size`, measured the same
// way as a frame's measure() and add() measure it, outside any frame.
inline QRectF measureDrawing(QSize size, const std::function<void(QPainter&)>& draw)
{
    detail::RecordingDevice device(size);
    return detail::measureOn(device, draw);
}

struct Sprite {
    QString name;
    // The area rasterized for the actor, in logical window pixels: the
    // bounds of its drawing (drawing->bounds), rounded out to whole pixels
    // with a margin of two pixels, within the frame.
    QRect bounds;
    std::shared_ptr<const detail::Recording> drawing;
    float depth = cubeViewDistance;
    bool ground = false;
    bool front = false;     // drawn above every widget of the stage pane, not in scene depth
    bool stands = false;    // drawn above its own floor point, whose row gives its depth (Frame::stand)
    QString group;          // the fade group open when it was added (Frame::group), or empty
    float opacity = 1;      // multiplies the drawing's alpha when the scene composites it
    int page = -1;          // atlas page and its device-pixel rectangle
    QRect slot;
};

enum class TagSide { Above, Below };
// TagPlacement records where a name tag was placed this frame and against
// which owner, for the stage's status and for tests.
struct TagPlacement {
    QString name, owner;
    QRectF box, ownerBounds;
    TagSide side = TagSide::Below;
    bool overlaps = false;
    // When the kept side overlaps, the tags placed before it and the avoided
    // regions under it.
    QStringList coveredTags;
    std::vector<QRectF> coveredRegions;
};

class Frame {
public:
    static constexpr int maxSprites = 96;
    // Front actors have a budget of their own: a confetti burst submits one
    // actor per piece, and each takes only a slot of its own size in the atlas.
    static constexpr int maxFrontSprites = 192;
    explicit Frame(QSize size) : size_(size), device_(size) {}
    // Records the drawing immediately: callers may capture loop locals.
    void add(const QString& name, float depth, const std::function<void(QPainter&)>& draw, bool ground = false)
    { record(name, depth, draw, ground, false); }
    void ground(const QString& name, const std::function<void(QPainter&)>& draw)
    { record(name, cubeViewDistance, draw, true, false); }
    // Adds an actor that stands on the floor, drawn above its floor point at
    // `footRow` (a fraction of the height); the floor point gives its depth.
    // Where two standing drawings overlap, their floor points decide their
    // order (OverlapSides).
    void stand(const QString& name, double footRow, const std::function<void(QPainter&)>& draw)
    { record(name, groundDepth(footRow), draw, false, false, true); }
    // A front actor is drawn above the whole stage pane, over the scene and over
    // every widget on it: photographs, captions, panels and buttons. Front
    // actors keep their submission order and do not take part in scene depth.
    void front(const QString& name, const std::function<void(QPainter&)>& draw)
    { record(name, cubeViewDistance, draw, false, true); }
    // Actors added while a group is open belong to it, until the returned
    // guard closes it. The scene fades a group in when it starts to appear and
    // fades out the group's last actors when it stops appearing (Fade), so
    // when an owner stops submitting a group, such as a dance changing its
    // act, the group leaves gradually, and the owner does not have to draw it
    // any more. Actors outside every group appear and go at once.
    class [[nodiscard]] Group {
    public:
        Group(Frame& frame, QString name) : frame_(frame), previous_(std::exchange(frame.group_, std::move(name))) {}
        ~Group() { frame_.group_ = std::move(previous_); }
        Group(const Group&) = delete;
        Group& operator=(const Group&) = delete;
    private:
        Frame& frame_;
        QString previous_;
    };
    Group group(const QString& name) { return Group(*this, name); }
    QSize size() const { return size_; }
    // Returns the area covered by `draw`, measured as add() records it,
    // without adding an actor. A cast measures a performer this way before it
    // places the performer.
    QRectF measure(const std::function<void(QPainter&)>& draw) { return detail::measureOn(device_, draw); }
    // Returns the newest actor submitted under this name, or null.
    const Sprite* sprite(const QString& name) const
    {
        for (auto i = sprites.rbegin(); i != sprites.rend(); ++i) if (i->name == name) return &*i;
        return nullptr;
    }
    std::vector<Sprite> sprites;
    std::vector<TagPlacement> tags;
    QString error;
    QJsonObject text;       // fitted text items by name (text_fit::record)
private:
    void record(const QString& name, float depth, const std::function<void(QPainter&)>& draw, bool ground, bool front, bool stands = false)
    {
        const bool full = front ? fronts_ >= maxFrontSprites : int(sprites.size()) - fronts_ >= maxSprites;
        if (full || !std::isfinite(depth) || depth <= nearestActorDepth || depth >= farthestActorDepth) {
            error = QStringLiteral("Invalid or excessive scene submission"); return;
        }
        auto drawing = std::make_shared<detail::Recording>();
        device_.engine.target = drawing.get();
        { QPainter painter(&device_); painter.setRenderHint(QPainter::Antialiasing);
          painter.setRenderHint(QPainter::TextAntialiasing); draw(painter); }
        device_.engine.target = nullptr;
        const QRect bounds = drawing->bounds.toAlignedRect().adjusted(-2, -2, 2, 2).intersected(QRect(QPoint(), size_));
        if (bounds.isEmpty()) return;
        Sprite sprite{name, bounds, std::move(drawing), depth, ground};
        sprite.front = front; sprite.stands = stands; sprite.group = group_; fronts_ += front ? 1 : 0;
        sprites.push_back(std::move(sprite));
    }
    QSize size_;
    int fronts_ = 0;
    QString group_;
    detail::RecordingDevice device_;
};

namespace detail {

// One front actor's quad: where it goes in the layer, in logical pixels, and
// where the scene rasterized it, in atlas texture coordinates.
struct FrontQuad { QRectF target; QRectF source; float opacity = 1; };

// FrontLayer is the stage pane's top layer. The stage's widgets are in Qt's
// backing store, and Qt composites the backing store above the cube's OpenGL
// frame, so drawings inside that frame stay below the widgets. An
// always-on-top OpenGL widget is composited after the backing store; this one
// copies the scene's front actors out of the scene's atlas, where they were
// rasterized and antialiased with the other actors, and lets every mouse
// event through. Its own framebuffer is single sampled, without a depth or
// stencil buffer, so a frame costs one clear and one draw call. It is a child
// of the window, kept over the cube's rectangle, and not a widget nested in
// the cube. Qt shares the OpenGL contexts of the widgets in one window, and
// that sharing lets this layer sample the cube's atlas texture.
class FrontLayer final : public QOpenGLWidget {
public:
    // Floats per vertex: position, atlas coordinates, opacity.
    static constexpr int frontVertexFloats = 5;
    explicit FrontLayer(QWidget* parent) : QOpenGLWidget(parent)
    {
        setObjectName(QStringLiteral("sceneFront"));
        setAttribute(Qt::WA_AlwaysStackOnTop); setAttribute(Qt::WA_TransparentForMouseEvents);
        setAttribute(Qt::WA_NoSystemBackground); setAutoFillBackground(false); setFocusPolicy(Qt::NoFocus);
        QSurfaceFormat surface = format();
        surface.setSamples(0); surface.setDepthBufferSize(0); surface.setStencilBufferSize(0); surface.setAlphaBufferSize(8);
        setFormat(surface);
        hide();
    }
    ~FrontLayer() override { releaseGl(); }
    // Shows the layer while it has quads; while the layer is hidden, Qt does
    // not composite it. present() is called while the cube paints, right after
    // the atlas was written. The atlas is written in the cube's context and
    // read in this one, so before sampling, the layer waits on the fence set
    // by the scene after the write. The scene owns the fence and replaces it
    // only together with this call. A QOpenGLWidget first shown inside another
    // widget's paint does not join the window's composition, so the visibility
    // change runs from the event loop after that paint.
    void present(std::vector<FrontQuad> quads, GLuint atlas, QOpenGLContext* atlasContext, GLsync written)
    {
        quads_ = std::move(quads); atlas_ = atlas; atlasContext_ = atlasContext; written_ = written; ++frames_;
    }
    // Shows the layer while it has quads. present() runs inside the cube's
    // paint, where a widget that is shown or hidden is repainted in a pass of
    // its own, so the scene's frame step applies the visibility
    // (Scene::stepFrame).
    void applyVisibility()
    {
        if (!quads_.empty() && isHidden()) { show(); raise(); update(); }
        else if (quads_.empty() && !isHidden()) hide();
    }
    quint64 frames() const { return frames_; }
    quint64 paints() const { return paints_; }
    int quads() const { return int(quads_.size()); }
    QJsonObject gpuStatus() const { return timeline_.status(); }
    bool sharesAtlas() const { return sharesAtlas_; }
protected:
    void initializeGL() override
    {
        disconnect(contextGone_);
        contextGone_ = connect(context(), &QOpenGLContext::aboutToBeDestroyed, this, [this] { releaseGl(); }, Qt::DirectConnection);
        if (auto* gl = QOpenGLVersionFunctionsFactory::get<QOpenGLFunctions_3_3_Core>(context()); gl && gl->initializeOpenGLFunctions())
            timeline_.initialize(gl, false);
    }
    void paintGL() override
    {
        timeline_.beginFrame();
        paintQuads();
        timeline_.endFrame(QStringLiteral("front layer"));
    }
    void paintQuads()
    {
        auto* gl = QOpenGLVersionFunctionsFactory::get<QOpenGLFunctions_3_3_Core>(context());
        if (!gl || !gl->initializeOpenGLFunctions()) return;
        gl->glDisable(GL_SCISSOR_TEST); gl->glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        gl->glClearColor(0, 0, 0, 0); gl->glClear(GL_COLOR_BUFFER_BIT);
        ++paints_;
        sharesAtlas_ = atlasContext_ && QOpenGLContext::areSharing(context(), atlasContext_);
        if (quads_.empty() || !atlas_ || !sharesAtlas_ || !ensureProgram(gl)) return;
        if (written_) gl->glWaitSync(written_, 0, GL_TIMEOUT_IGNORED);
        const double width = std::max(1, this->width()), height = std::max(1, this->height());
        vertices_.clear();
        for (const auto& quad : quads_) {
            const float left = float(2 * quad.target.left() / width - 1), right = float(2 * quad.target.right() / width - 1);
            const float top = float(1 - 2 * quad.target.top() / height), bottom = float(1 - 2 * quad.target.bottom() / height);
            const float u0 = float(quad.source.left()), u1 = float(quad.source.right());
            const float v0 = float(quad.source.top()), v1 = float(quad.source.bottom());
            const float a = quad.opacity;
            vertices_.insert(vertices_.end(), {left, top, u0, v0, a, left, bottom, u0, v1, a, right, bottom, u1, v1, a,
                                               left, top, u0, v0, a, right, bottom, u1, v1, a, right, top, u1, v0, a});
        }
        gl->glDisable(GL_DEPTH_TEST); gl->glDisable(GL_CULL_FACE); gl->glDisable(GL_STENCIL_TEST);
        // The atlas holds premultiplied colour, as Qt's paint engine writes it,
        // but Qt blends a QOpenGLWidget's texture over the window as straight
        // colour, multiplying it by its alpha once more; premultiplied pixels
        // would come out darker the fainter they are. The shader divides the
        // alpha back out, so a piece over an empty pixel keeps its own colour.
        // Where pieces overlap the result is exact when the upper piece is
        // opaque; a fainter upper piece comes out brighter than it should.
        gl->glEnable(GL_BLEND); gl->glBlendEquation(GL_FUNC_ADD);
        gl->glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        program_->bind(); program_->setUniformValue("image", 0);
        gl->glActiveTexture(GL_TEXTURE0); gl->glBindSampler(0, 0); gl->glBindTexture(GL_TEXTURE_2D, atlas_);
        gl->glBindVertexArray(vao_); gl->glBindBuffer(GL_ARRAY_BUFFER, vbo_);
        gl->glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(vertices_.size() * sizeof(float)), vertices_.data(), GL_STREAM_DRAW);
        gl->glDrawArrays(GL_TRIANGLES, 0, GLsizei(vertices_.size() / frontVertexFloats));
        gl->glBindVertexArray(0); gl->glBindTexture(GL_TEXTURE_2D, 0); program_->release();
    }
private:
    bool ensureProgram(QOpenGLFunctions_3_3_Core* gl)
    {
        if (program_) return true;
        auto program = std::make_unique<QOpenGLShaderProgram>();
        static constexpr auto vertex = R"glsl(
#version 330 core
layout(location=0) in vec2 position;
layout(location=1) in vec2 uv;
layout(location=2) in float fade;
noperspective out vec2 texCoord;
noperspective out float opacity;
void main() { gl_Position = vec4(position, 0.0, 1.0); texCoord = uv; opacity = fade; }
)glsl";
        static constexpr auto fragment = R"glsl(
#version 330 core
uniform sampler2D image;
noperspective in vec2 texCoord;
noperspective in float opacity;
out vec4 color;
void main() {
    vec4 sampled = texture(image, texCoord);
    if (sampled.a * opacity < 0.002) discard;
    color = vec4(min(sampled.rgb / sampled.a, vec3(1.0)), sampled.a * opacity);
}
)glsl";
        if (!program->addShaderFromSourceCode(QOpenGLShader::Vertex, vertex)
            || !program->addShaderFromSourceCode(QOpenGLShader::Fragment, fragment) || !program->link()) return false;
        program_ = std::move(program);
        gl->glGenVertexArrays(1, &vao_); gl->glGenBuffers(1, &vbo_);
        gl->glBindVertexArray(vao_); gl->glBindBuffer(GL_ARRAY_BUFFER, vbo_);
        constexpr GLsizei stride = frontVertexFloats * sizeof(float);
        gl->glEnableVertexAttribArray(0); gl->glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, stride, nullptr);
        gl->glEnableVertexAttribArray(1);
        gl->glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(2 * sizeof(float)));
        gl->glEnableVertexAttribArray(2);
        gl->glVertexAttribPointer(2, 1, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(4 * sizeof(float)));
        gl->glBindVertexArray(0);
        return true;
    }
    // Frees this layer's own objects in its own context. The atlas belongs to
    // the scene and is not freed here.
    void releaseGl()
    {
        disconnect(contextGone_);
        timeline_.release();
        if (!program_ && !vao_ && !vbo_) return;
        makeCurrent();
        if (auto* gl = context() ? QOpenGLVersionFunctionsFactory::get<QOpenGLFunctions_3_3_Core>(context()) : nullptr;
            gl && gl->initializeOpenGLFunctions()) {
            if (vbo_) gl->glDeleteBuffers(1, &vbo_);
            if (vao_) gl->glDeleteVertexArrays(1, &vao_);
        }
        vao_ = vbo_ = 0; program_.reset();
        doneCurrent();
    }
    std::vector<FrontQuad> quads_;
    std::vector<float> vertices_;
    GLuint atlas_ = 0, vao_ = 0, vbo_ = 0;
    GLsync written_ = nullptr;
    QPointer<QOpenGLContext> atlasContext_;
    std::unique_ptr<QOpenGLShaderProgram> program_;
    QMetaObject::Connection contextGone_;
    quint64 frames_ = 0, paints_ = 0;
    GpuTimeline timeline_;
    bool sharesAtlas_ = false;
};

} // namespace detail

// A name tag is text on its own dark rounded backing, so it stays readable
// over any scene content. Its text follows the shared fitting rule
// (include/demo/text_fit.h), in one line no wider than maxWidth; the tag is
// as wide as its fitted text.
// A tag is tagHeight of its font's height tall; its text shrinks to at least
// tagSmallestShare of the font's size, and not below tagSmallestPixels; the
// text sits tagInset of the tag's height inside each end; its edge is
// tagEdge of its height wide, at least one pixel.
inline constexpr double tagHeight = 1.32, tagSmallestShare = .75, tagSmallestPixels = 10, tagInset = .35, tagEdge = .05, tagUnbounded = text_fit::unbounded;
inline QColor tagBacking() { return QColor(7, 12, 24, 216); }
inline double tagSmallestText(const QFont& font) { return std::max(tagSmallestPixels, font.pixelSize() * tagSmallestShare); }
inline QSizeF tagSize(const QFont& font, const QString& text, double maxWidth = tagUnbounded)
{
    const QFontMetricsF metrics(font);
    const auto words = text_fit::fit(text, font, QRectF(0, 0, maxWidth, metrics.height() * tagHeight), Qt::AlignCenter, 1, tagSmallestText(font));
    return {words.bounds.width() + metrics.height(), metrics.height() * tagHeight};
}

// Places a tag against the bounds of its owner's drawing in this frame, as
// measured by the recorder, `gap` pixels away on the given side and centred on
// `anchorX`. A prop carried by the owner, a pose or a change to its drawing
// therefore cannot separate the tag from its owner. The other side is used when
// the preferred one leaves `limit`, covers a tag placed earlier in the frame or
// covers one of the `avoid` regions (an act's text, see
// booth/stage/formation.h); when both do, the preferred side is kept and the
// placement is reported as overlapping, as long as that box still reaches into
// `limit`. Returns the placement with an empty box, not recorded in the frame,
// when the owner's drawing is empty or when neither side reaches into `limit`,
// and the tag is then not drawn.
inline TagPlacement placeTag(Frame& frame, const QString& name, const QString& owner, double anchorX, QSizeF size,
                             TagSide preferred, double gap, const QRectF& limit, const std::vector<QRectF>& avoid = {})
{
    TagPlacement placement{name, owner, {}, {}, preferred, false};
    const Sprite* actor = frame.sprite(owner);
    if (!actor || !actor->drawing || actor->drawing->bounds.isEmpty()) return placement;
    placement.ownerBounds = actor->drawing->bounds;
    // Across, the tag stays inside `limit`: when its owner is partly past the
    // left or right edge, the tag sits at that edge, against the part still
    // drawn, instead of outside the frame, where it would not be visible.
    const auto box = [&](TagSide side) {
        const double top = side == TagSide::Above ? placement.ownerBounds.top() - gap - size.height()
                                                  : placement.ownerBounds.bottom() + gap;
        const double left = std::clamp(anchorX - size.width() / 2, limit.left(), std::max(limit.left(), limit.right() - size.width()));
        return QRectF(left, top, size.width(), size.height());
    };
    const auto covers = [&](const QRectF& candidate) {
        return std::any_of(frame.tags.begin(), frame.tags.end(), [&](const TagPlacement& t) { return t.box.intersects(candidate); })
            || std::any_of(avoid.begin(), avoid.end(), [&](const QRectF& r) { return r.intersects(candidate); });
    };
    const TagSide other = preferred == TagSide::Above ? TagSide::Below : TagSide::Above;
    for (const TagSide side : {preferred, other}) {
        const QRectF candidate = box(side);
        if (limit.contains(candidate) && !covers(candidate)) { placement.box = candidate; placement.side = side; break; }
    }
    if (placement.box.isEmpty()) {
        const QRectF fallback = box(preferred);
        if (!limit.intersects(fallback)) return placement;
        placement.box = fallback; placement.overlaps = covers(placement.box);
        for (const auto& tag : frame.tags) if (tag.box.intersects(fallback)) placement.coveredTags << tag.name;
        for (const auto& region : avoid) if (region.intersects(fallback)) placement.coveredRegions.push_back(region);
    }
    frame.tags.push_back(placement);
    return placement;
}
inline void addTag(Frame& frame, const QString& name, float depth, QPointF topCenter, const QString& text,
                   const QFont& font, const QColor& ink, const QColor& edge, double maxWidth = tagUnbounded)
{
    const QSizeF size = tagSize(font, text, maxWidth);
    const QRectF box(topCenter.x() - size.width() / 2, topCenter.y(), size.width(), size.height());
    const auto words = text_fit::fit(text, font, box.adjusted(size.height() * tagInset, 0, -size.height() * tagInset, 0), Qt::AlignCenter, 1,
                                       tagSmallestText(font));
    const auto recorded = frame.sprites.size();
    frame.add(name, depth, [&](QPainter& p) {
        p.setPen(QPen(edge, std::max(1.0, size.height() * tagEdge))); p.setBrush(tagBacking());
        p.drawRoundedRect(box, size.height() / 2, size.height() / 2);
        p.setPen(ink); text_fit::draw(p, words);
    });
    // A tag outside the frame does not record a sprite, and its text is not
    // reported.
    if (frame.sprites.size() > recorded) frame.text.insert(name, text_fit::record(words));
}

// OverlapSides is the rule for a performer that moves among other actors,
// flying or on the floor. The draw order comes from depth, and a performer's
// depth from its floor point. Where the performer and an overlapped actor both
// stand on the floor, each drawn above its own floor point (a robot on its
// wheels, an actor added with Frame::stand), their floor points give their
// true order: the performer takes that side in every frame, and the side
// changes only as one walks past the other. Where one of the two does not
// stand on its floor point (a flyer above its shadow, a record in the air,
// scenery hung over the stage or set behind it), its depth does not determine
// which of the two is in front where they overlap, and following the floor
// points would make one jump through the other as they move. For such a pair
// the performer holds a side for as long as they overlap, and changes it only
// beside the actor, not while it is drawn over the actor. A hold starts on
// the side given by the floor points, unless the sides already kept by the
// performer rule that side out; then it starts on the allowed side.
//
// An owner passes every performer's depth through hold() once per frame, in the
// same order every frame, with the scene's actors of the frame before
// (Scene::composed). Each side kept is a bound on the performer's depth, just in
// front of or just behind the actor:
// - an actor of the act is taken where it will be if it goes on as it moved in
//   the frame before, with `margin` plus how far it moved;
// - another performer of the rule, a fellow, is taken where hold() put it: at
//   its depth of this frame when it went through hold() earlier in this frame,
//   else at its depth of the frame before, with `margin` alone. The one that
//   goes through hold() later in the frame keeps the side of the pair, and a
//   held side between two fellows is one record read by both, so neither
//   moves for the other's depth of a frame before and two fellows cannot push
//   each other back and forth.
// Where the bounds do not constrain it, the performer keeps its own depth. A
// change of side requested by its floor point while it holds a side counts
// once as refused, until the floor point agrees again.
// Bounds that cannot all be kept count as a conflict in that frame. The
// performer then keeps those that can still be kept together: as many floor
// orders as it can, then as many holds of the act's actors, then of fellows,
// and of the sets that keep as many, the one that leaves its depth nearest to
// its drawn depth. It passes the actors whose side it gives up in that frame,
// and when it gives up a held side, its drawn side becomes the held side, so
// its holds agree again. It takes its own depth only when it cannot keep any
// bound. The outcome follows from the frame's depths and the held sides
// alone, so a cycle of held sides between fellows resolves the same way in
// every frame. The performer's own parts (names that start with `own`),
// ground actors and front actors do not take part.
//
// hold() takes the performer to overlap an actor where the bounds of the
// performer's drawing in this frame intersect the actor's Sprite::bounds of
// the frame before, which add a margin of two pixels round the actor's
// drawing. A held side therefore lasts until the two drawings are at least
// that margin apart. watch() checks the outcome in every frame drawn: where
// the bounds of a performer's recorded drawing and of an actor's intersect in
// two frames in a row, and one of the two does not stand, the performer is
// drawn on the same side of the actor in both frames, unless it gave up that
// side in a conflict. status() reports how many such pairs were compared and
// how many changed sides.
class OverlapSides {
public:
    static constexpr float margin = .002F;
    // Starts a frame: a performer absent from the frame before begins afresh,
    // and so does a side between fellows that no longer overlap. `drawn` is
    // the frame drawn last (Scene::composed), and the rule's outcome in it is
    // checked against the frame drawn before it (watch).
    void beginFrame(const std::vector<Sprite>& drawn)
    {
        watch(drawn);
        ++frame_;
        for (auto it = pairs_.begin(); it != pairs_.end();) it = it->second.lastFrame + 1 < frame_ ? pairs_.erase(it) : std::next(it);
    }
    // Returns the drawing depth of `performer` in this frame: `depth` is its
    // floor point's depth, and `stands` is true when it is drawn above that
    // floor point.
    float hold(const QString& performer, float depth, bool stands, const QRectF& bounds, const std::vector<Sprite>& others, const QString& own)
    {
        auto& state = performers_[performer];
        const bool continuing = state.lastFrame + 1 == frame_;
        if (!continuing) state.holds.clear();
        state.lastFrame = frame_;
        state.stands = stands; state.floor = depth; state.own = own;
        // Its depth in the frame before; the actors in `others` were drawn
        // against it. A performer that begins afresh starts from its own
        // depth.
        const float drawn = continuing ? state.drawn : depth;
        state.before = drawn;
        // The overlapped actors: each actor's current position, the depth of
        // its floor point, whether it is a fellow and has gone through hold()
        // in this frame, and whether the floor points give the side.
        struct Overlap { const Sprite* other; float at, floor; bool fellow, placed, floorOrder; };
        std::vector<Overlap> overlaps;
        for (const auto& other : others) {
            if (other.ground || other.front || other.name.startsWith(own) || !bounds.intersects(QRectF(other.bounds))) continue;
            const auto found = performers_.find(other.name);
            const Performer* fellow = found != performers_.end() && found->second.lastFrame + 1 >= frame_ ? &found->second : nullptr;
            overlaps.push_back({&other, fellow ? fellow->drawn : other.depth, fellow ? fellow->floor : other.depth, fellow != nullptr,
                                fellow && fellow->lastFrame == frame_, stands && (fellow ? fellow->stands : other.stands)});
        }
        std::map<QString, Hold> held;
        std::vector<Limit> limits;
        float lowest = nearestActorDepth, highest = farthestActorDepth;   // the bounds kept so far
        const auto keep = [&](const Overlap& overlap, bool nearer, float moved, Kind kind) {
            const float gap = margin + std::abs(moved), ahead = overlap.at + moved;
            const float value = nearer ? std::min(overlap.at, ahead) - gap : std::max(overlap.at, ahead) + gap;
            limits.push_back({value, !nearer, Bound{overlap.other->name, overlap.at, moved, overlap.fellow}, kind});
            if (nearer) highest = std::min(highest, value); else lowest = std::max(lowest, value);
        };
        // The floor points' order, and the holds kept from the frame before.
        // Of a pair of fellows, the one later in the frame keeps the side.
        std::vector<const Overlap*> starting;
        for (const auto& overlap : overlaps) {
            const QString& name = overlap.other->name;
            const bool enforced = !overlap.fellow || overlap.placed;
            if (overlap.floorOrder) {
                Hold side; side.floor = true; side.nearer = depth < overlap.floor; side.depth = overlap.at;
                held.emplace(name, side);
                if (enforced) keep(overlap, side.nearer, 0, Kind::Floor);
                continue;
            }
            const auto before = state.holds.find(name);
            const Pair* pair = nullptr;
            if (overlap.fellow)
                if (const auto found = pairs_.find(std::minmax(performer, name)); found != pairs_.end() && found->second.lastFrame + 1 >= frame_)
                    pair = &found->second;
            if (overlap.fellow ? pair == nullptr : before == state.holds.end() || before->second.floor) { starting.push_back(&overlap); continue; }
            Hold side; side.nearer = pair ? pair->nearer == performer : before->second.nearer; side.depth = overlap.at;
            side.refusing = before != state.holds.end() && before->second.refusing;
            held.emplace(name, side);
            if (enforced) keep(overlap, side.nearer, overlap.fellow ? 0.F : overlap.at - before->second.depth, overlap.fellow ? Kind::Fellow : Kind::Actor);
        }
        // A hold starts on the side given by the floor points, unless the
        // bounds kept so far rule it out and allow the other side.
        for (const Overlap* overlap : starting) {
            const QString& name = overlap->other->name;
            const bool frontFits = lowest < overlap->at - margin, behindFits = highest > overlap->at + margin;
            bool nearer = depth < overlap->floor;
            if (nearer ? !frontFits && behindFits : !behindFits && frontFits) nearer = !nearer;
            if (overlap->fellow) {
                auto& pair = pairs_[std::minmax(performer, name)];
                pair.nearer = nearer ? performer : name;
            }
            Hold side; side.nearer = nearer; side.depth = overlap->at;
            held.emplace(name, side);
            if (!overlap->fellow || overlap->placed) keep(*overlap, nearer, 0, overlap->fellow ? Kind::Fellow : Kind::Actor);
        }
        for (const auto& overlap : overlaps) {
            const QString& name = overlap.other->name;
            auto& side = held[name];
            if (side.floor) continue;
            if (overlap.fellow) pairs_[std::minmax(performer, name)].lastFrame = frame_;
            if ((depth < overlap.at) != side.nearer) { if (!side.refusing) ++state.refused; side.refusing = true; }
            else side.refusing = false;
        }
        const Choice choice = choose(limits, depth, drawn);
        state.conflicting = !choice.gaveUp.empty();
        if (state.conflicting) {
            ++state.conflicts;
            state.lastConflict = {choice.gaveUp, choice.lowest, choice.highest};
            // When the performer gave up a held side, its drawn side becomes
            // the held side; a floor order is taken afresh in every frame.
            for (const auto& given : choice.gaveUp) {
                if (given.kind == Kind::Floor) continue;
                auto& side = held[given.bound.actor];
                side.nearer = !side.nearer;
                if (given.bound.fellow) pairs_[std::minmax(performer, given.bound.actor)].nearer = side.nearer ? performer : given.bound.actor;
            }
        }
        state.holds = std::move(held);
        return state.drawn = choice.depth;
    }
    // Returns, for each performer: whether it stands on the floor, the depth
    // of its floor point, its kept sides (for each actor, the side, and
    // whether the floor points give that side (`floor`) or it is held), the
    // number of refused side changes, the number of frames with
    // conflicting bounds since the owner came up, and watch()'s counts since
    // then: the pairs drawn over each other in two frames in a row
    // (`comparedOver`) and those of them drawn on different sides
    // (`swappedOver`).
    QJsonObject status() const
    {
        QJsonObject result;
        for (const auto& [name, state] : performers_) {
            QJsonArray holds;
            for (const auto& [actor, hold] : state.holds)
                holds.append(QJsonObject{{QStringLiteral("actor"), actor},
                                         {QStringLiteral("side"), hold.nearer ? QStringLiteral("front") : QStringLiteral("behind")},
                                         {QStringLiteral("floor"), hold.floor}, {QStringLiteral("refusing"), hold.refusing}});
            QJsonObject entry{{QStringLiteral("stands"), state.stands}, {QStringLiteral("floor"), state.floor},
                              {QStringLiteral("holds"), holds}, {QStringLiteral("refused"), state.refused},
                              {QStringLiteral("conflicts"), state.conflicts}, {QStringLiteral("conflicting"), state.conflicting},
                              {QStringLiteral("current"), state.lastFrame == frame_},
                              {QStringLiteral("comparedOver"), state.comparedOver}, {QStringLiteral("swappedOver"), state.swappedOver}};
            // The last change of side found by watch(): the actor, the side
            // before and after it, and the bounds of both drawings after it.
            if (state.swappedOver > 0)
                entry.insert(QStringLiteral("lastSwappedOver"), QJsonObject{
                    {QStringLiteral("actor"), state.lastSwap.actor},
                    {QStringLiteral("from"), state.lastSwap.nearer ? QStringLiteral("behind") : QStringLiteral("front")},
                    {QStringLiteral("to"), state.lastSwap.nearer ? QStringLiteral("front") : QStringLiteral("behind")},
                    {QStringLiteral("bounds"), text_fit::rectJson(state.lastSwap.bounds)},
                    {QStringLiteral("actorBounds"), text_fit::rectJson(state.lastSwap.actorBounds)}});
            // The last conflict: each actor whose side the performer gave up,
            // with the previously kept side, whether the floor points gave it,
            // the actor's depth, its movement in depth in the frame before and
            // whether it is a fellow, and the bounds of the kept sides.
            if (state.conflicts > 0) {
                QJsonArray gaveUp;
                for (const auto& given : state.lastConflict.gaveUp)
                    gaveUp.append(QJsonObject{{QStringLiteral("actor"), given.bound.actor},
                                              {QStringLiteral("side"), given.above ? QStringLiteral("behind") : QStringLiteral("front")},
                                              {QStringLiteral("floor"), given.kind == Kind::Floor},
                                              {QStringLiteral("depth"), given.bound.depth}, {QStringLiteral("moved"), given.bound.moved},
                                              {QStringLiteral("fellow"), given.bound.fellow}});
                entry.insert(QStringLiteral("lastConflict"), QJsonObject{
                    {QStringLiteral("gaveUp"), gaveUp},
                    {QStringLiteral("lowest"), state.lastConflict.lowest}, {QStringLiteral("highest"), state.lastConflict.highest}});
            }
            result.insert(name, entry);
        }
        return result;
    }
private:
    // A kept side of an actor: nearer or not, whether the floor points give
    // it (`floor`, taken afresh every frame) or it is held, and the actor's
    // depth.
    struct Hold { bool nearer = false, refusing = false, floor = false; float depth = 0; };
    // The source of a bound, in the chooser's order of preference: the floor
    // points' order of two standing drawings, a hold of an act's actor, a hold
    // of a fellow.
    enum class Kind { Floor, Actor, Fellow };
    // An actor that limits the depth, its assumed depth and movement, and
    // whether it is a fellow.
    struct Bound { QString actor; float depth = 0, moved = 0; bool fellow = false; };
    // A side as a bound on the depth: behind the actor (`above`) the depth
    // must exceed `value`, in front of it stay below it.
    struct Limit { float value = 0; bool above = false; Bound bound; Kind kind = Kind::Actor; };
    // The depth chosen, the bounds of the holds kept, and the holds given up.
    struct Choice { float depth = 0, lowest = nearestActorDepth, highest = farthestActorDepth; std::vector<Limit> gaveUp; };
    struct Conflict { std::vector<Limit> gaveUp; float lowest = 0, highest = 0; };
    // Returns the depth for a performer that asks for `depth` and was drawn
    // at `drawn`. When every bound can be kept, its depth is moved just inside
    // them. Otherwise each stretch of depth between two neighbouring bounds
    // keeps each bound when it lies on that bound's correct side; the stretch
    // chosen keeps the most floor orders, then the most holds of the act's
    // actors, then of fellows, and then leaves the depth nearest to `drawn`,
    // and the bounds outside the chosen stretch are given up.
    static Choice choose(const std::vector<Limit>& limits, float depth, float drawn)
    {
        // Strictly inside the bounds, as Frame::add accepts.
        const auto place = [depth](float lowest, float highest) {
            return std::clamp(depth, std::nextafter(lowest, highest), std::nextafter(highest, lowest));
        };
        float lowest = nearestActorDepth, highest = farthestActorDepth;
        for (const auto& limit : limits) {
            if (limit.above) lowest = std::max(lowest, limit.value);
            else highest = std::min(highest, limit.value);
        }
        if (lowest < highest) return {place(lowest, highest), lowest, highest, {}};
        std::vector<float> edges{nearestActorDepth, farthestActorDepth};
        for (const auto& limit : limits)
            if (limit.value > nearestActorDepth && limit.value < farthestActorDepth) edges.push_back(limit.value);
        std::sort(edges.begin(), edges.end());
        edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
        Choice best;
        std::array<int, 3> bestKept{-1, -1, -1};
        float bestDistance = 0;
        for (std::size_t i = 0; i + 1 < edges.size(); ++i) {
            Choice choice;
            std::array<int, 3> kept{0, 0, 0};   // by Kind
            for (const auto& limit : limits) {
                // A depth between edges[i] and edges[i + 1] keeps this bound.
                if (limit.above ? limit.value <= edges[i] : limit.value >= edges[i + 1]) {
                    ++kept[std::size_t(limit.kind)];
                    if (limit.above) choice.lowest = std::max(choice.lowest, limit.value);
                    else choice.highest = std::min(choice.highest, limit.value);
                } else {
                    choice.gaveUp.push_back(limit);
                }
            }
            choice.depth = place(choice.lowest, choice.highest);
            const float distance = std::abs(choice.depth - drawn);
            if (kept > bestKept || (kept == bestKept && distance < bestDistance)) {
                best = std::move(choice);
                bestKept = kept; bestDistance = distance;
            }
        }
        return best;
    }
    // A change of side found by watch(): the actor, whether the performer
    // was drawn nearer after it, and the bounds of both drawings then.
    struct Swap { QString actor; bool nearer = false; QRectF bounds, actorBounds; };
    // A performer's drawn side of an actor (watch): whether it was drawn
    // nearer, and whether the side is released by a conflict.
    struct DrawnSide { bool nearer = false, released = false; };
    // `drawn` is the depth that hold() returned for it last, `before` the
    // depth of the frame before that call, `floor` its floor point's depth
    // then, and `own` the prefix of its own parts. `drawnSides` holds its
    // drawn side of each actor drawn over it in the frame drawn last, by fade
    // group and name; watch() keeps it and the counts after it.
    struct Performer {
        std::map<QString, Hold> holds;
        int refused = 0, conflicts = 0, comparedOver = 0, swappedOver = 0;
        bool conflicting = false, stands = false;
        quint64 lastFrame = 0;
        float drawn = 0, before = 0, floor = 0;
        Conflict lastConflict;
        QString own;
        std::map<std::pair<QString, QString>, DrawnSide> drawnSides;
        Swap lastSwap;
    };
    // Returns true when `performer` went through hold() in the frame drawn
    // last and gave up its side of `actor` there.
    bool gaveUp(const QString& performer, const QString& actor) const
    {
        const auto found = performers_.find(performer);
        if (found == performers_.end() || found->second.lastFrame != frame_ || !found->second.conflicting) return false;
        const auto& given = found->second.lastConflict.gaveUp;
        return std::any_of(given.begin(), given.end(), [&](const Limit& limit) { return limit.bound.actor == actor; });
    }
    // Checks the rule's outcome in the frame drawn last (`drawn`), as the
    // scene drew it. Where a performer that went through hold() for that
    // frame and an actor are drawn over each other there, the bounds of
    // their recorded drawings intersecting, and one of the two does not
    // stand, the performer's side of the actor is compared with its side in
    // the frame drawn before, when the two were drawn over each other there
    // too. Each such pair counts under comparedOver, and each pair drawn on
    // different sides under swappedOver, unless the side was released. A
    // side is released when the performer, or the fellow on the other side,
    // gives it up in a conflict. hold() gives it up against the actor's
    // depth of the frame before, so the drawings can pass each other in
    // that frame or in a later one, and the release lasts while the two stay
    // drawn over each other until the performer is drawn on the side it
    // holds. An actor is told apart by its fade group and name, because an
    // act that leaves keeps its last actors in the frame while the next act
    // adds actors of the same names.
    void watch(const std::vector<Sprite>& drawn)
    {
        for (auto& [name, state] : performers_) {
            std::map<std::pair<QString, QString>, DrawnSide> sides;
            const auto self = state.lastFrame != frame_ ? drawn.end()
                : std::find_if(drawn.begin(), drawn.end(), [&name](const Sprite& sprite) { return sprite.name == name; });
            if (self != drawn.end() && self->drawing) for (const auto& other : drawn) {
                if (other.ground || other.front || other.name.startsWith(state.own) || !other.drawing
                    || !self->drawing->bounds.intersects(other.drawing->bounds)) continue;
                const auto fellow = performers_.find(other.name);
                const bool placed = fellow != performers_.end() && fellow->second.lastFrame == frame_;
                if (state.stands && (placed ? fellow->second.stands : other.stands)) continue;
                const auto key = std::make_pair(other.group, other.name);
                const auto before = state.drawnSides.find(key);
                const bool known = before != state.drawnSides.end();
                DrawnSide side{self->depth < other.depth,
                               (known && before->second.released) || gaveUp(name, other.name) || (placed && gaveUp(other.name, name))};
                if (known) {
                    ++state.comparedOver;
                    if (before->second.nearer != side.nearer && !side.released) {
                        ++state.swappedOver;
                        state.lastSwap = {other.name, side.nearer, self->drawing->bounds, other.drawing->bounds};
                    }
                }
                const auto held = state.holds.find(other.name);
                if (held != state.holds.end() && !held->second.floor && held->second.nearer == side.nearer) side.released = false;
                sides.emplace(key, side);
            }
            state.drawnSides = std::move(sides);
        }
    }
    std::map<QString, Performer> performers_;
    // The side kept between two overlapping fellows: the nearer one, and the
    // last frame of their overlap.
    struct Pair { QString nearer; quint64 lastFrame = 0; };
    std::map<std::pair<QString, QString>, Pair> pairs_;
    quint64 frame_ = 1;
};

// Scene is the compositor of one registry layout. While scenes of two layouts
// exist, each draws its own owners in every frame rendered by the cube, in the
// order the scenes were created, with its own timer, front layer, atlas, fence
// and GL objects, and each restores any GL state after changing it. Each
// scene's front layer copies only that scene's front actors out of that scene's
// atlas, after that scene's fence; the layer shown last lies above the other.
// Each scene's Frame has its own budget of actors and front actors, so one cube
// frame can hold twice as many and rasterize two atlases. Each scene sorts only
// its own actors and slices only its own geometry owners' translucent passes,
// so the depth buffer alone orders the two scenes' pixels. Opaque pixels are
// ordered correctly. Translucent pixels do not write depth, so a pixel of the
// later scene is drawn over a translucent pixel of the earlier one even where
// it lies behind it, and a geometry owner's background pass draws after every
// actor of the earlier scene (the audio module draws its linear acts there with
// depth testing off). That holds from the first to the last module of a rolling
// reload that changes a layout.
class Scene final : public QObject {
    // The scene is one object shared by the modules that draw into it
    // (include/agent/shared_object.h).
    QTRA_SHARED_OBJECT("sceneDepth");
public:
    using Provider = std::function<void(Frame&)>;
    // Returns the cube's scene made from this module's code, and creates it
    // when it does not exist yet; `keeper` is the joining module's object that
    // exists as long as its join (qtra::join). The scene deletes itself when
    // its last owner leaves; add first removes the owner without that check,
    // so a module that has acquired the scene keeps it until its own first
    // registration.
    static Scene* acquire(CubeWidget* cube, QObject* keeper)
    {
        return qtra::join<Scene>(cube, keeper, [cube](const QList<QObject*>&) { return new Scene(cube); });
    }
    void addOwner(QObject* owner, Provider provider) { add(owner, std::move(provider), {}); }
    // The scene's frame clock. Whatever changes on the screen from frame to
    // frame outside the cube's paint, an overlay painted over the scene as well
    // as the scene's own front layer, steps here: on the cube's animation
    // timer, right after the cube asks for its next frame, so Qt paints those
    // changes and the cube's frame in one pass and composites the window once
    // per frame. A step taken anywhere else, as after the cube's paint, asks Qt
    // for a pass of its own between two of the cube's frames, and the window
    // composites twice. While the cube's timer is stopped, the scene's idle
    // timer steps. A step belongs to its owner and ends when the owner is
    // destroyed or removed with removeOwner. Qt's own animations step here as
    // well (see joinAnimationDriver), and the scene counts the window's passes
    // against its frames, so a repaint that bypasses the clock shows in its
    // status (`window`).
    void onFrame(QObject* owner, std::function<void()> step)
    {
        removeFrameStep(owner);
        FrameStep entry; entry.owner = owner; entry.step = std::move(step);
        entry.destroyed = connect(owner, &QObject::destroyed, this, [this, owner] { removeFrameStep(owner); });
        steps_.push_back(std::move(entry));
    }
    void removeFrameStep(QObject* owner)
    {
        for (auto i = steps_.begin(); i != steps_.end();) {
            if (!i->owner || i->owner == owner) { disconnect(i->destroyed); i = steps_.erase(i); }
            else ++i;
        }
    }
    void addGeometryOwner(QObject* owner, GeometryPasses passes) { add(owner, {}, std::move(passes)); }
    void removeOwner(QObject* owner, bool destroyEmpty = true)
    {
        for (auto i = owners_.begin(); i != owners_.end();) {
            if (!i->object || i->object == owner) { disconnect(i->destroyed); i = owners_.erase(i); }
            else ++i;
        }
        removeFrameStep(owner);
        forceRecord_ = true;
        if (destroyEmpty && owners_.empty()) { delete this; return; }
        if (cube_) cube_->update();
    }
    void invalidate() { forceRecord_ = true; if (cube_) cube_->update(); }
    // The actors of the last recorded frame in scene depth, front actors not
    // included. While owners record a frame they still hold the frame before,
    // and an owner orders its performers against that frame (OverlapSides).
    const std::vector<Sprite>& composed() const { return sprites_; }
    QJsonObject status() const
    {
        QJsonArray actors;
        const auto list = [&actors](const std::vector<Sprite>& sprites) {
            for (const auto& sprite : sprites) actors.append(QJsonObject{
                {QStringLiteral("name"), sprite.name}, {QStringLiteral("depth"), sprite.depth},
                {QStringLiteral("ground"), sprite.ground}, {QStringLiteral("front"), sprite.front},
                {QStringLiteral("stands"), sprite.stands},
                {QStringLiteral("group"), sprite.group}, {QStringLiteral("opacity"), sprite.opacity},
                {QStringLiteral("bounds"), text_fit::rectJson(sprite.bounds)},
                {QStringLiteral("drawn"), text_fit::rectJson(sprite.drawing ? sprite.drawing->bounds : QRectF())}});
        };
        list(sprites_);
        list(frontSprites_);
        QJsonArray tags;
        for (const auto& tag : tags_) tags.append(QJsonObject{
            {QStringLiteral("name"), tag.name}, {QStringLiteral("owner"), tag.owner},
            {QStringLiteral("side"), tag.side == TagSide::Above ? QStringLiteral("above") : QStringLiteral("below")},
            {QStringLiteral("gap"), tag.side == TagSide::Above ? tag.ownerBounds.top() - tag.box.bottom()
                                                               : tag.box.top() - tag.ownerBounds.bottom()},
            {QStringLiteral("overlaps"), tag.overlaps}, {QStringLiteral("box"), text_fit::rectJson(tag.box)},
            {QStringLiteral("covers"), QJsonObject{{QStringLiteral("tags"), QJsonArray::fromStringList(tag.coveredTags)},
                                                   {QStringLiteral("regions"), [&] { QJsonArray boxes; for (const auto& r : tag.coveredRegions) boxes.append(text_fit::rectJson(r)); return boxes; }()}}},
            {QStringLiteral("ownerBounds"), text_fit::rectJson(tag.ownerBounds)}});
        QJsonObject fades;
        for (const auto& [name, group] : groups_)
            fades.insert(name, QJsonObject{{QStringLiteral("shown"), group.level.value()}, {QStringLiteral("present"), group.present},
                                           {QStringLiteral("retained"), group.present ? 0 : int(group.last.size())}});
        QJsonObject fadeTransitions;
        for (const auto& [name, transition] : finishedFades_) fadeTransitions.insert(name, transition.status());
        for (const auto& [name, group] : groups_) fadeTransitions.insert(name, group.transition.status());
        return {{QStringLiteral("owners"), int(owners_.size())}, {QStringLiteral("frames"), qint64(frames_)},
                {QStringLiteral("frameSteps"), qint64(frameSteps_)}, {QStringLiteral("frameStepOwners"), int(steps_.size())},
                {QStringLiteral("window"), windowStatus()}, {QStringLiteral("providerWidgetChanges"), providerChangeStatus()},
                {QStringLiteral("animationDriver"), QJsonObject{{QStringLiteral("present"), !driver_.isNull()},
                    {QStringLiteral("running"), driver_ && driver_->isRunning()}, {QStringLiteral("steps"), qint64(driverSteps_)},
                    {QStringLiteral("scenes"), driver_ ? int(driver_->findChildren<QObject*>(QString::fromLatin1(driverUserName),
                                                                                             Qt::FindDirectChildrenOnly).size()) : 0}}},
                {QStringLiteral("tags"), tags}, {QStringLiteral("fades"), fades}, {QStringLiteral("fadeTransitions"), fadeTransitions},
                {QStringLiteral("rasterFrames"), qint64(rasterFrames_)}, {QStringLiteral("rasterPixels"), rasterPixels_},
                {QStringLiteral("rasterScale"), rasterScale_}, {QStringLiteral("transparentDraws"), transparentDraws_},
                {QStringLiteral("atlas"), QJsonObject{{QStringLiteral("pages"), pagesUsed_}, {QStringLiteral("capacity"), atlasPages_},
                    {QStringLiteral("width"), pageSize_.width()}, {QStringLiteral("pageHeight"), pageSize_.height()},
                    {QStringLiteral("samples"), samples_}}},
                {QStringLiteral("front"), QJsonObject{{QStringLiteral("visible"), front_ && front_->isVisible()},
                    {QStringLiteral("frames"), qint64(front_ ? front_->frames() : 0)},
                    {QStringLiteral("paints"), qint64(front_ ? front_->paints() : 0)},
                    {QStringLiteral("quads"), front_ ? front_->quads() : 0},
                    {QStringLiteral("sharesAtlas"), front_ && front_->sharesAtlas()}}},
                {QStringLiteral("gpu"), QJsonObject{{QStringLiteral("cube"), cube_ ? QJsonValue(cube_->gpuTimeline().status()) : QJsonValue()},
                    {QStringLiteral("front"), front_ ? QJsonValue(front_->gpuStatus()) : QJsonValue()}}},
                {QStringLiteral("timingMs"), QJsonObject{{QStringLiteral("record"), recordMs_},
                    {QStringLiteral("raster"), rasterMs_}, {QStringLiteral("composite"), compositeMs_}}},
                {QStringLiteral("error"), error_}, {QStringLiteral("actors"), actors}, {QStringLiteral("text"), text_}};
    }
    ~Scene() override
    {
        disconnect(drawConnection_); disconnect(contextConnection_); disconnect(frontTick_); timer_.stop();
        if (cube_) cube_->removeEventFilter(this);
        if (auto* app = QCoreApplication::instance()) app->removeEventFilter(this);
        leaveAnimationDriver();
        if (front_) { front_->hide(); front_->deleteLater(); }
        for (const auto& owner : owners_) disconnect(owner.destroyed);
        owners_.clear();
        for (const auto& step : steps_) disconnect(step.destroyed);
        steps_.clear();
        cleanupWithContext();
    }
protected:
    bool eventFilter(QObject* object, QEvent* event) override
    {
        if (object == cube_ && (event->type() == QEvent::Resize || event->type() == QEvent::Move)) placeFront();
        // Each update request to the window is one pass of its repaint
        // manager, and the repaint manager composites the dirty regions. A
        // pass without a paint of the cube composited the window apart from
        // the cube's frames: something repainted outside the frame clock. A
        // request that finds every region clean does not composite anything
        // and is counted all the same. The scene records the widgets painted
        // in each pass and the events before it, so the record of a pass
        // without a cube frame identifies the widgets that painted in it and
        // the events that caused it (offFrame). The scene watches the
        // application's events for that, and for any other event it reads
        // only the event's type.
        if (providerOwner_ && object->isWidgetType())
            if (const char* change = widgetChange(event->type())) noteProviderChange(change, object);
        if (event->type() == QEvent::MetaCall) noteAnimationTimer(object);
        if (event->type() == QEvent::Paint && object->isWidgetType()) {
            auto* widget = static_cast<QWidget*>(object);
            if (widget->window() == window_ && widget != cube_) passPainted_.insert(objectLabel(widget));
        } else if (const char* kind = causeKind(event->type())) {
            noteCause(kind, event->type(), object);
        }
        if (object == window_ && event->type() == QEvent::UpdateRequest) {
            if (windowPasses_ > 0 && !cubePaintedSincePass_) {
                ++passesWithoutCubeFrame_;
                recordOffFrame();
            }
            ++windowPasses_; cubePaintedSincePass_ = false; passPainted_.clear();
            passCauses_ = std::exchange(sinceRequest_, {}); passCausesMore_ = std::exchange(sinceRequestMore_, 0); sinceRequestKeys_.clear();
        }
        return QObject::eventFilter(object, event);
    }
private:
    struct Owner { QPointer<QObject> object; Provider paint; GeometryPasses geometry; QMetaObject::Connection destroyed; };
    // At most four window-sized atlas pages; the scale shrinks before that is exceeded.
    static constexpr int pageLimit = 4;
    // A sprite is drawn in at most three bands of the ground plane, two
    // triangles each: position (x, y, z) and texture coordinate per vertex.
    static constexpr int positionFloats = 3, uvFloats = 2, vertexFloats = positionFloats + uvFloats, bandVertices = 3 * 6;
    static constexpr int spriteFloats = bandVertices * vertexFloats;
    static constexpr int mostSamples = 4, leastTextureSize = 1024;
    static constexpr int packAttempts = 16;       // when the actors do not fit the atlas, they are drawn smaller this often,
    static constexpr double packShrink = .85;     // by this factor each time
    static constexpr double timingWeight = .1;    // the weight of a new sample in the scene's averaged timings
    static constexpr int idleFrameMs = 16;        // the frame interval while the cube's own timer is stopped
    // Qt's animations step on the frame clock through one driver for the
    // application. The driver has an object name, so a scene of any identity
    // finds it, and it has one child per scene that uses it.
    static constexpr const char* driverName = "sceneFrameAnimationDriver";
    static constexpr const char* driverUserName = "sceneFrameAnimationDriverUser";
    // Two cube updates closer than this reuse the recorded actors.
    static constexpr qint64 minimumRecordNs = 6000000;
    void add(QObject* owner, Provider provider, GeometryPasses geometry)
    {
        removeOwner(owner, false);
        Owner entry; entry.object = owner; entry.paint = std::move(provider); entry.geometry = std::move(geometry);
        entry.destroyed = connect(owner, &QObject::destroyed, this, [this, owner] { removeOwner(owner); });
        owners_.push_back(std::move(entry)); forceRecord_ = true; cube_->update();
    }
    explicit Scene(CubeWidget* cube) : QObject(cube), cube_(cube)
    {
        recordClock_.start();
        // The cube's own animation timer starts the frames. This timer keeps
        // the actors moving only while the cube's timer is stopped.
        timer_.setInterval(idleFrameMs); timer_.setTimerType(Qt::PreciseTimer);
        connect(&timer_, &QTimer::timeout, this, [this] {
            if (cube_ && !cube_->m_timer.isActive()) { cube_->update(); stepFrame(); }
        });
        timer_.start();
        drawConnection_ = connect(cube, &CubeWidget::frameRendered, this, [this](qulonglong, float) {
            cubePaintedSincePass_ = true; render();
        }, Qt::DirectConnection);
        // The scene's frame clock (onFrame) steps on the cube's animation
        // timer, after the cube's own step; see stepFrame.
        cube->installEventFilter(this);
        // One filter on the application sees the window's update requests and
        // every widget's paint. A second filter on the window itself would see
        // each request twice, and count the second as a pass without a frame.
        window_ = cube->window();
        if (auto* app = QCoreApplication::instance()) app->installEventFilter(this);
        passClock_.start();
        joinAnimationDriver();
        frontTick_ = connect(&cube->m_timer, &QTimer::timeout, this, [this] { stepFrame(); });
    }
    void cleanup()
    {
        if (gl_ && owner_ == QOpenGLContext::currentContext()) {
            device_.reset(); page_.reset();
            if (atlasTexture_) gl_->glDeleteTextures(1, &atlasTexture_);
            if (atlasFramebuffer_) gl_->glDeleteFramebuffers(1, &atlasFramebuffer_);
            if (vbo_) gl_->glDeleteBuffers(1, &vbo_);
            if (vao_) gl_->glDeleteVertexArrays(1, &vao_);
            if (atlasWritten_) gl_->glDeleteSync(atlasWritten_);
        } else {
            // Qt's paint engine and framebuffer object free GL objects in their
            // destructors. Without their context current those calls would
            // reach GL without a context, so the objects are released from
            // their owners without being destroyed.
            (void)device_.release(); (void)page_.release();
        }
        atlasTexture_ = atlasFramebuffer_ = vbo_ = vao_ = 0; atlasWritten_ = nullptr;
        pageSize_ = QSize(); atlasPages_ = pagesUsed_ = 0;
        if (front_) front_->present({}, 0, nullptr, nullptr);
        program_.reset(); gl_ = nullptr; owner_.clear();
    }
    void cleanupWithContext()
    {
        auto* previous = QOpenGLContext::currentContext();
        auto* surface = previous ? previous->surface() : nullptr;
        if (cube_ && owner_ && cube_->context() == owner_) {
            cube_->makeCurrent(); cleanup(); cube_->doneCurrent();
            if (previous && surface) previous->makeCurrent(surface);
        } else cleanup();
    }
    bool initialize()
    {
        auto* context = QOpenGLContext::currentContext();
        if (!context || !cube_ || context != cube_->context()) return false;
        if (owner_ == context && program_) return true;
        cleanup();
        owner_ = context; gl_ = QOpenGLVersionFunctionsFactory::get<QOpenGLFunctions_3_3_Core>(context);
        if (!gl_ || !gl_->initializeOpenGLFunctions()) { error_ = QStringLiteral("Scene needs OpenGL 3.3"); return false; }
        program_ = std::make_unique<QOpenGLShaderProgram>();
        static constexpr auto vertex = R"glsl(
#version 330 core
layout(location=0) in vec3 position;
layout(location=1) in vec2 uv;
uniform mat4 projection;
uniform vec4 uvRect;
noperspective out vec2 texCoord;
void main() { gl_Position = projection * vec4(position, 1.0); texCoord = uvRect.xy + uv * uvRect.zw; }
)glsl";
        static constexpr auto fragment = R"glsl(
#version 330 core
uniform sampler2D image;
uniform int translucent;
uniform int groundSurface;
uniform float opacity;
noperspective in vec2 texCoord;
out vec4 color;
void main() {
    if (groundSurface != 0 ? sceneOutsideGroundInterval() : sceneOutsideDepthSlice()) discard;
    // The atlas holds premultiplied colour, so the sprite's opacity scales
    // all four channels. A fading sprite has no opaque pixels: it is drawn
    // in the translucent passes only.
    vec4 sampled = texture(image, texCoord) * opacity;
    if (sampled.a < 0.01 || (translucent == 0 && sampled.a < 0.98) || (translucent != 0 && sampled.a >= 0.98)) discard;
    color = sampled;
}
)glsl";
        if (!program_->addShaderFromSourceCode(QOpenGLShader::Vertex, vertex)
            || !program_->addShaderFromSourceCode(QOpenGLShader::Fragment, withDepthSlice(fragment)) || !program_->link()) {
            error_ = program_->log(); cleanup(); return false;
        }
        gl_->glGenVertexArrays(1, &vao_); gl_->glGenBuffers(1, &vbo_);
        gl_->glBindVertexArray(vao_); gl_->glBindBuffer(GL_ARRAY_BUFFER, vbo_);
        gl_->glBufferData(GL_ARRAY_BUFFER, spriteFloats * sizeof(float), nullptr, GL_STREAM_DRAW);
        gl_->glEnableVertexAttribArray(0);
        gl_->glVertexAttribPointer(0, positionFloats, GL_FLOAT, GL_FALSE, vertexFloats * sizeof(float), nullptr);
        gl_->glEnableVertexAttribArray(1);
        gl_->glVertexAttribPointer(1, uvFloats, GL_FLOAT, GL_FALSE, vertexFloats * sizeof(float), reinterpret_cast<void*>(positionFloats * sizeof(float)));
        GLint samples = 0, textureSize = 0;
        gl_->glGetIntegerv(GL_MAX_SAMPLES, &samples); gl_->glGetIntegerv(GL_MAX_TEXTURE_SIZE, &textureSize);
        samples_ = std::clamp(samples, 1, mostSamples); maxTextureSize_ = std::max(textureSize, leastTextureSize);
        disconnect(contextConnection_);
        contextConnection_ = connect(context, &QOpenGLContext::aboutToBeDestroyed, this, [this] { cleanupWithContext(); }, Qt::DirectConnection);
        forceRecord_ = true;
        return true;
    }
    struct GlState {
        QOpenGLFunctions_3_3_Core* gl;
        GLint program, vao, buffer, unpackBuffer, activeTexture, texture, depthFunction, srcRgb, dstRgb, srcAlpha, dstAlpha, eqRgb, eqAlpha;
        GLint unpackAlignment, unpackRowLength, unpackSkipPixels, unpackSkipRows, sampler, polygon[2];
        GLboolean depthMask, depthTest, blend, cull, scissor, pointSize, colorMask[4];
        GLdouble depthRange[2];
        explicit GlState(QOpenGLFunctions_3_3_Core* functions) : gl(functions)
        {
            gl->glGetIntegerv(GL_CURRENT_PROGRAM, &program); gl->glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
            gl->glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &buffer); gl->glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &unpackBuffer);
            gl->glGetIntegerv(GL_ACTIVE_TEXTURE, &activeTexture); gl->glActiveTexture(GL_TEXTURE0);
            gl->glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture); gl->glGetIntegerv(GL_DEPTH_FUNC, &depthFunction);
            gl->glGetIntegerv(GL_BLEND_SRC_RGB, &srcRgb); gl->glGetIntegerv(GL_BLEND_DST_RGB, &dstRgb);
            gl->glGetIntegerv(GL_BLEND_SRC_ALPHA, &srcAlpha); gl->glGetIntegerv(GL_BLEND_DST_ALPHA, &dstAlpha);
            gl->glGetIntegerv(GL_BLEND_EQUATION_RGB, &eqRgb); gl->glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &eqAlpha);
            gl->glGetIntegerv(GL_UNPACK_ALIGNMENT, &unpackAlignment); gl->glGetIntegerv(GL_UNPACK_ROW_LENGTH, &unpackRowLength);
            gl->glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &unpackSkipPixels); gl->glGetIntegerv(GL_UNPACK_SKIP_ROWS, &unpackSkipRows);
            gl->glGetIntegeri_v(GL_SAMPLER_BINDING, 0, &sampler);
            gl->glGetIntegerv(GL_POLYGON_MODE, polygon); gl->glGetBooleanv(GL_DEPTH_WRITEMASK, &depthMask);
            depthTest = gl->glIsEnabled(GL_DEPTH_TEST); blend = gl->glIsEnabled(GL_BLEND);
            cull = gl->glIsEnabled(GL_CULL_FACE); scissor = gl->glIsEnabled(GL_SCISSOR_TEST);
            gl->glGetBooleanv(GL_COLOR_WRITEMASK, colorMask);
            pointSize = gl->glIsEnabled(GL_PROGRAM_POINT_SIZE); gl->glGetDoublev(GL_DEPTH_RANGE, depthRange);
        }
        ~GlState()
        {
            gl->glUseProgram(program); gl->glBindVertexArray(vao); gl->glBindBuffer(GL_ARRAY_BUFFER, buffer);
            gl->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, unpackBuffer); gl->glActiveTexture(GL_TEXTURE0);
            gl->glBindTexture(GL_TEXTURE_2D, texture); gl->glActiveTexture(activeTexture);
            gl->glDepthFunc(depthFunction); gl->glDepthMask(depthMask);
            gl->glBlendFuncSeparate(srcRgb, dstRgb, srcAlpha, dstAlpha); gl->glBlendEquationSeparate(eqRgb, eqAlpha);
            gl->glPixelStorei(GL_UNPACK_ALIGNMENT, unpackAlignment); gl->glPixelStorei(GL_UNPACK_ROW_LENGTH, unpackRowLength);
            gl->glPixelStorei(GL_UNPACK_SKIP_PIXELS, unpackSkipPixels); gl->glPixelStorei(GL_UNPACK_SKIP_ROWS, unpackSkipRows);
            gl->glBindSampler(0, sampler);
            gl->glPolygonMode(GL_FRONT_AND_BACK, polygon[0]); gl->glColorMask(colorMask[0], colorMask[1], colorMask[2], colorMask[3]);
            set(GL_DEPTH_TEST, depthTest); set(GL_BLEND, blend); set(GL_CULL_FACE, cull); set(GL_SCISSOR_TEST, scissor);
            set(GL_PROGRAM_POINT_SIZE, pointSize); gl->glDepthRange(depthRange[0], depthRange[1]);
        }
        void set(GLenum flag, bool enabled) { enabled ? gl->glEnable(flag) : gl->glDisable(flag); }
    };
    // Offscreen rasterization changes the target, viewport, stencil, clear values
    // and the paint engine's second texture unit as well.
    struct TargetState : GlState {
        GLint drawFramebuffer, readFramebuffer, renderbuffer, viewport[4], scissorBox[4], secondTexture, secondSampler;
        GLint stencilFunction, stencilReference, stencilValueMask, stencilFail, stencilDepthFail, stencilDepthPass, stencilWriteMask, clearStencil;
        GLfloat clearColor[4]; GLdouble clearDepth; GLboolean stencil, multisample;
        explicit TargetState(QOpenGLFunctions_3_3_Core* functions) : GlState(functions)
        {
            gl->glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &drawFramebuffer); gl->glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &readFramebuffer);
            gl->glGetIntegerv(GL_RENDERBUFFER_BINDING, &renderbuffer);
            gl->glGetIntegerv(GL_VIEWPORT, viewport); gl->glGetIntegerv(GL_SCISSOR_BOX, scissorBox);
            gl->glActiveTexture(GL_TEXTURE1); gl->glGetIntegerv(GL_TEXTURE_BINDING_2D, &secondTexture);
            gl->glGetIntegeri_v(GL_SAMPLER_BINDING, 1, &secondSampler); gl->glActiveTexture(GL_TEXTURE0);
            gl->glGetIntegerv(GL_STENCIL_FUNC, &stencilFunction); gl->glGetIntegerv(GL_STENCIL_REF, &stencilReference);
            gl->glGetIntegerv(GL_STENCIL_VALUE_MASK, &stencilValueMask); gl->glGetIntegerv(GL_STENCIL_FAIL, &stencilFail);
            gl->glGetIntegerv(GL_STENCIL_PASS_DEPTH_FAIL, &stencilDepthFail); gl->glGetIntegerv(GL_STENCIL_PASS_DEPTH_PASS, &stencilDepthPass);
            gl->glGetIntegerv(GL_STENCIL_WRITEMASK, &stencilWriteMask); gl->glGetIntegerv(GL_STENCIL_CLEAR_VALUE, &clearStencil);
            gl->glGetFloatv(GL_COLOR_CLEAR_VALUE, clearColor); gl->glGetDoublev(GL_DEPTH_CLEAR_VALUE, &clearDepth);
            stencil = gl->glIsEnabled(GL_STENCIL_TEST); multisample = gl->glIsEnabled(GL_MULTISAMPLE);
        }
        ~TargetState()
        {
            gl->glBindFramebuffer(GL_DRAW_FRAMEBUFFER, drawFramebuffer); gl->glBindFramebuffer(GL_READ_FRAMEBUFFER, readFramebuffer);
            gl->glBindRenderbuffer(GL_RENDERBUFFER, renderbuffer);
            gl->glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
            gl->glScissor(scissorBox[0], scissorBox[1], scissorBox[2], scissorBox[3]);
            gl->glActiveTexture(GL_TEXTURE1); gl->glBindTexture(GL_TEXTURE_2D, secondTexture); gl->glBindSampler(1, secondSampler);
            gl->glActiveTexture(GL_TEXTURE0);
            gl->glStencilFunc(stencilFunction, stencilReference, stencilValueMask);
            gl->glStencilOp(stencilFail, stencilDepthFail, stencilDepthPass); gl->glStencilMask(stencilWriteMask);
            gl->glClearStencil(clearStencil); gl->glClearColor(clearColor[0], clearColor[1], clearColor[2], clearColor[3]);
            gl->glClearDepth(clearDepth);
            set(GL_STENCIL_TEST, stencil); set(GL_MULTISAMPLE, multisample);
        }
    };
    // Shelf packing in device pixels. Returns the number of pages used, or 0
    // when the actors do not fit at this scale.
    int pack(QSize page, double scale, int pages)
    {
        std::vector<Sprite*> order = rastered();
        std::stable_sort(order.begin(), order.end(), [](const Sprite* a, const Sprite* b) {
            return a->bounds.height() > b->bounds.height();
        });
        int index = 0, x = 0, y = 0, shelf = 0;
        for (Sprite* item : order) {
            auto& sprite = *item;
            const QSize slot(std::max(1, int(std::ceil(sprite.bounds.width() * scale))),
                             std::max(1, int(std::ceil(sprite.bounds.height() * scale))));
            if (slot.width() > page.width() || slot.height() > page.height()) return 0;
            if (x + slot.width() > page.width()) { x = 0; y += shelf; shelf = 0; }
            if (y + slot.height() > page.height()) { if (++index >= pages) return 0; x = y = shelf = 0; }
            sprite.page = index; sprite.slot = QRect(QPoint(x, y), slot);
            x += slot.width() + 1; shelf = std::max(shelf, slot.height() + 1);
        }
        return index + 1;
    }
    bool ensureTargets(QSize page, int pages)
    {
        if (page != pageSize_ || !page_) {
            device_.reset(); page_.reset(); atlasPages_ = 0; pageSize_ = QSize();
            QOpenGLFramebufferObjectFormat format;
            format.setSamples(samples_); format.setAttachment(QOpenGLFramebufferObject::CombinedDepthStencil);
            format.setInternalTextureFormat(GL_RGBA8);
            page_ = std::make_unique<QOpenGLFramebufferObject>(page, format);
            if (!page_->isValid()) { page_.reset(); error_ = QStringLiteral("Scene page framebuffer is incomplete"); return false; }
            page_->release();
            pageSize_ = page;
            device_ = std::make_unique<detail::PageDevice>(page_.get());
        }
        if (pages > atlasPages_) {
            if (!atlasTexture_) { gl_->glGenTextures(1, &atlasTexture_); gl_->glGenFramebuffers(1, &atlasFramebuffer_); }
            gl_->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
            gl_->glBindTexture(GL_TEXTURE_2D, atlasTexture_);
            gl_->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            gl_->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            gl_->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            gl_->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            gl_->glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, page.width(), page.height() * pages, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            gl_->glBindFramebuffer(GL_FRAMEBUFFER, atlasFramebuffer_);
            gl_->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, atlasTexture_, 0);
            if (gl_->glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
                error_ = QStringLiteral("Scene atlas framebuffer is incomplete"); atlasPages_ = 0; return false;
            }
            atlasPages_ = pages;
        }
        return true;
    }
    // Returns the scene's actors and then the front actors: the atlas's full
    // contents.
    std::vector<Sprite*> rastered()
    {
        std::vector<Sprite*> all;
        all.reserve(sprites_.size() + frontSprites_.size());
        for (auto& sprite : sprites_) all.push_back(&sprite);
        for (auto& sprite : frontSprites_) all.push_back(&sprite);
        return all;
    }
    // Replays every actor, front actors included, through Qt's OpenGL paint
    // engine into a multisampled page and resolves the page into the atlas.
    // Rasterization stays on the GPU, and the CPU does not upload any pixels.
    bool rasterize(QSize size)
    {
        const double ratio = std::max(1.0, cube_->devicePixelRatioF());
        const QSize page(std::max(1, int(std::ceil(size.width() * ratio))), std::max(1, int(std::ceil(size.height() * ratio))));
        if (page.width() > maxTextureSize_) { error_ = QStringLiteral("Scene page exceeds the texture limit"); return false; }
        const int pages = std::clamp(maxTextureSize_ / page.height(), 1, pageLimit);
        double scale = ratio; int used = 0;
        for (int attempt = 0; attempt < packAttempts && !(used = pack(page, scale, pages)); ++attempt) scale *= packShrink;
        if (!used) { error_ = QStringLiteral("Scene actors exceed the atlas"); return false; }
        TargetState state(gl_);
        if (!ensureTargets(page, used)) return false;
        // Qt's paint engine sets the state it uses and assumes defaults for the
        // rest. The cube enables back-face culling, and painting flipped
        // reverses the winding of every glyph quad, so culling would drop all text.
        gl_->glDisable(GL_CULL_FACE); gl_->glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
        gl_->glBindSampler(0, 0); gl_->glBindSampler(1, 0); gl_->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        qint64 pixels = 0;
        for (int index = 0; index < used; ++index) {
            page_->bind();
            gl_->glViewport(0, 0, page.width(), page.height());
            gl_->glDisable(GL_SCISSOR_TEST); gl_->glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            gl_->glDepthMask(GL_TRUE); gl_->glStencilMask(0xff);
            gl_->glClearColor(0, 0, 0, 0); gl_->glClearDepth(1); gl_->glClearStencil(0);
            gl_->glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
            cube_->gpuTimeline().mark(QStringLiteral("scene raster: clear page"));
            int rows = 0;
            {
                QPainter painter(device_.get());
                painter.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing | QPainter::SmoothPixmapTransform);
                for (const Sprite* item : rastered()) {
                    const auto& sprite = *item;
                    if (sprite.page != index) continue;
                    QTransform base;
                    base.translate(sprite.slot.x(), sprite.slot.y());
                    base.scale(double(sprite.slot.width()) / sprite.bounds.width(), double(sprite.slot.height()) / sprite.bounds.height());
                    base.translate(-sprite.bounds.x(), -sprite.bounds.y());
                    sprite.drawing->replay(painter, base, sprite.slot);
                    rows = std::max(rows, sprite.slot.y() + sprite.slot.height());
                    pixels += qint64(sprite.slot.width()) * sprite.slot.height();
                }
            }
            page_->release();
            if (rows <= 0) continue;
            // The page is painted flipped, so its rows are already in top-down order.
            gl_->glBindFramebuffer(GL_READ_FRAMEBUFFER, page_->handle()); gl_->glBindFramebuffer(GL_DRAW_FRAMEBUFFER, atlasFramebuffer_);
            gl_->glDisable(GL_SCISSOR_TEST);
            cube_->gpuTimeline().mark(QStringLiteral("scene raster: draw actors"));
            gl_->glBlitFramebuffer(0, 0, page.width(), rows, 0, index * page.height(), page.width(), index * page.height() + rows,
                                   GL_COLOR_BUFFER_BIT, GL_NEAREST);
            cube_->gpuTimeline().mark(QStringLiteral("scene raster: resolve into the atlas"));
        }
        pagesUsed_ = used; rasterPixels_ = pixels; rasterScale_ = scale / ratio; ++rasterFrames_;
        return true;
    }
    void render()
    {
        auto* context = QOpenGLContext::currentContext();
        if (!context || !cube_ || context != cube_->context() || owners_.empty()) return;
        auto* functions = QOpenGLVersionFunctionsFactory::get<QOpenGLFunctions_3_3_Core>(context);
        if (!functions || !functions->initializeOpenGLFunctions()) return;
        GlState saved(functions);
        if (!initialize()) return;
        // The GPU time of the scene's phases, on the cube's timeline: the
        // interval up to here belongs to the frameRendered receivers that ran
        // before the scene.
        GpuTimeline& timeline = cube_->gpuTimeline();
        timeline.mark(QStringLiteral("frameRendered receivers"));
        const QSize size = cube_->size();
        if (size.isEmpty()) return;
        const auto isolated = [this](const Owner& owner, const std::function<void()>& callback) {
            if (callback) { GlState state(gl_); const ProviderScope running(this, owner.object); callback(); }
        };
        QElapsedTimer phase; phase.start();
        const auto lap = [&phase] { const double ms = double(phase.nsecsElapsed()) / nsPerMs; phase.restart(); return ms; };
        const auto average = [](double& value, double sample) { value = value * (1 - timingWeight) + sample * timingWeight; };
        // All providers take part in the same ordered passes, whatever the
        // order of connection or reload of the modules.
        for (const auto& owner : owners_) if (owner.object) isolated(owner, owner.geometry.prepare);
        // Actors are recorded and drawn for every rendered frame, so their motion
        // follows the cube's frame rate.
        if (forceRecord_ || size != size_ || recordClock_.nsecsElapsed() >= minimumRecordNs) {
            recordClock_.restart(); phase.restart();
            Frame frame(size);
            for (const auto& owner : owners_) if (owner.object && owner.paint) { const ProviderScope running(this, owner.object); owner.paint(frame); }
            fadeGroups(frame.sprites);
            std::stable_sort(frame.sprites.begin(), frame.sprites.end(), [](const Sprite& a, const Sprite& b) {
                return a.depth > b.depth;
            });
            // Front actors share the atlas but leave the scene's depth passes;
            // the front layer draws them, in the order they were submitted.
            const auto split = std::stable_partition(frame.sprites.begin(), frame.sprites.end(),
                                                     [](const Sprite& sprite) { return !sprite.front; });
            frontSprites_.assign(std::make_move_iterator(split), std::make_move_iterator(frame.sprites.end()));
            frame.sprites.erase(split, frame.sprites.end());
            sprites_ = std::move(frame.sprites); tags_ = std::move(frame.tags); error_ = frame.error; text_ = frame.text;
            // Only tags whose sprite was recorded are drawn, so only those are
            // reported; a placement whose box missed the frame is dropped here.
            tags_.erase(std::remove_if(tags_.begin(), tags_.end(), [this](const TagPlacement& tag) {
                return std::none_of(sprites_.begin(), sprites_.end(), [&](const Sprite& sprite) { return sprite.name == tag.name; });
            }), tags_.end());
            size_ = size; forceRecord_ = false;
            average(recordMs_, lap());
            timeline.mark(QStringLiteral("scene prepare and record"));
            if ((!sprites_.empty() || !frontSprites_.empty()) && !rasterize(size)) { sprites_.clear(); frontSprites_.clear(); }
            average(rasterMs_, lap());
            presentFront();
            timeline.mark(QStringLiteral("scene raster"));
        }
        phase.restart();
        // Each owner's background and opaque passes are marked under its own
        // name, so the timeline shows which geometry the GPU spends its time on.
        for (const auto& owner : owners_) if (owner.object && owner.geometry.background) {
            isolated(owner, owner.geometry.background);
            timeline.mark(QStringLiteral("geometry background: ") + objectLabel(owner.object));
        }
        gl_->glEnable(GL_DEPTH_TEST); gl_->glDepthFunc(GL_LEQUAL); gl_->glDepthMask(GL_TRUE);
        for (const auto& owner : owners_) if (owner.object && owner.geometry.opaque) {
            isolated(owner, owner.geometry.opaque);
            timeline.mark(QStringLiteral("geometry opaque: ") + objectLabel(owner.object));
        }
        timeline.mark(QStringLiteral("scene background and opaque geometry"));

        GLint viewport[4]; GLdouble range[2];
        gl_->glGetIntegerv(GL_VIEWPORT, viewport); gl_->glGetDoublev(GL_DEPTH_RANGE, range);
        DepthSlice slice;
        slice.projection = cube_->m_projection;
        slice.viewport = QVector4D(viewport[0], viewport[1], viewport[2], viewport[3]);
        slice.depthRange = QVector2D(range[0], range[1]);
        const float cameraNear = cube_->m_projection(2, 3) / (-1.F + cube_->m_projection(2, 2));
        const float cameraFar = cube_->m_projection(2, 3) / (1.F + cube_->m_projection(2, 2));
        const double width = size.width(), height = size.height();
        const double atlasWidth = pageSize_.width(), atlasHeight = double(pageSize_.height()) * std::max(1, atlasPages_);
        const auto drawSprite = [&](std::size_t index, bool translucent, const DepthSlice* clip) {
            const auto& sprite = sprites_[index]; if (sprite.page < 0) return;
            // A ground sprite drawn for one depth interval only covers the rows
            // whose floor depth lies in that interval (plus a row of margin; the
            // shader decides exactly). Without this, a large floor would be
            // drawn in full once per interval.
            double first = sprite.bounds.top(), last = sprite.bounds.y() + sprite.bounds.height();
            const auto floorRow = [height](double depth) { return groundRow(depth) * height; };
            if (sprite.ground && clip) {
                if (clip->farDepth < GroundPlane::farthest) first = std::max(first, floorRow(clip->farDepth) - 1);
                if (clip->nearDepth > GroundPlane::nearest) last = std::min(last, floorRow(clip->nearDepth) + 1);
                if (first >= last) return;
            }
            // A geometry owner's translucent pass may bind a different
            // program, vertex array object or blend mode. Set the actor state
            // explicitly, as well as isolating each call.
            gl_->glActiveTexture(GL_TEXTURE0); gl_->glBindSampler(0, 0);
            gl_->glEnable(GL_DEPTH_TEST); gl_->glDepthFunc(GL_LEQUAL); gl_->glDepthMask(translucent ? GL_FALSE : GL_TRUE);
            gl_->glDisable(GL_CULL_FACE); gl_->glDisable(GL_SCISSOR_TEST);
            gl_->glPolygonMode(GL_FRONT_AND_BACK, GL_FILL); gl_->glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            gl_->glEnable(GL_BLEND); gl_->glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
            gl_->glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
            program_->bind(); program_->setUniformValue("projection", cube_->m_projection); program_->setUniformValue("image", 0);
            program_->setUniformValue("translucent", translucent ? 1 : 0); program_->setUniformValue("groundSurface", sprite.ground ? 1 : 0);
            program_->setUniformValue("opacity", sprite.opacity);
            program_->setUniformValue("uvRect", QVector4D(sprite.slot.x() / atlasWidth,
                (double(sprite.page) * pageSize_.height() + sprite.slot.y()) / atlasHeight,
                sprite.slot.width() / atlasWidth, sprite.slot.height() / atlasHeight));
            if (clip) clip->apply(*program_); else DepthSlice::disable(*program_);
            gl_->glBindVertexArray(vao_); gl_->glBindBuffer(GL_ARRAY_BUFFER, vbo_);
            gl_->glBindTexture(GL_TEXTURE_2D, atlasTexture_);
            // The reciprocal depth is affine between the breakpoints of the
            // ground clamp. The subdivision keeps the rasterized plane equal to
            // the shader's G(y).
            std::vector<double> ys{first, last};
            if (sprite.ground) for (const double breakpoint : {GroundPlane::farthest, GroundPlane::nearest}) {
                const double y = floorRow(breakpoint);
                if (y > first && y < last) ys.push_back(y);
            }
            std::sort(ys.begin(), ys.end());
            float vertices[spriteFloats]; int offset = 0;
            for (std::size_t band = 1; band < ys.size(); ++band) {
                const double top = ys[band - 1], bottom = ys[band];
                for (const auto& point : {QPointF(0, top), QPointF(0, bottom), QPointF(1, bottom),
                                          QPointF(0, top), QPointF(1, bottom), QPointF(1, top)}) {
                    const double x = sprite.bounds.x() + point.x() * sprite.bounds.width(), y = point.y();
                    const float depth = sprite.ground ? groundDepth(y / height) : sprite.depth;
                    vertices[offset++] = (2 * x / width - 1) * depth / cube_->m_projection(0, 0);
                    vertices[offset++] = (1 - 2 * y / height) * depth / cube_->m_projection(1, 1);
                    vertices[offset++] = -depth; vertices[offset++] = point.x();
                    vertices[offset++] = (y - sprite.bounds.y()) / sprite.bounds.height();
                }
            }
            gl_->glBufferSubData(GL_ARRAY_BUFFER, 0, offset * sizeof(float), vertices); gl_->glDrawArrays(GL_TRIANGLES, 0, offset / vertexFloats);
        };
        // Finish the opaque depth first. Transparent padding does not write
        // depth.
        for (std::size_t index = 0; index < sprites_.size(); ++index) drawSprite(index, false, nullptr);
        std::vector<const Owner*> transparent;
        for (const auto& owner : owners_) {
            if (!owner.object || !owner.geometry.translucent) continue;
            const ProviderScope running(this, owner.object);
            if (!owner.geometry.translucentActive || owner.geometry.translucentActive()) transparent.push_back(&owner);
        }
        transparentDraws_ = 0;
        const auto translucentPasses = [&](float far, float near, DepthSlice::Part part) {
            if (far <= near) return;
            slice.farDepth = far; slice.nearDepth = near; slice.part = part;
            for (const auto* owner : transparent) {
                GlState isolatedState(gl_);
                gl_->glEnable(GL_DEPTH_TEST); gl_->glDepthFunc(GL_LEQUAL); gl_->glDepthMask(GL_FALSE);
                const ProviderScope running(this, owner->object);
                owner->geometry.translucent(slice); ++transparentDraws_;
            }
        };
        const auto interval = [&](float far, float near) {
            if (far <= near) return;
            std::vector<std::size_t> grounds;
            for (std::size_t index = 0; index < sprites_.size(); ++index) if (sprites_[index].ground) {
                const auto& bounds = sprites_[index].bounds;
                if (groundDepth(bounds.top() / height) > near
                    && groundDepth((bounds.y() + bounds.height()) / height) <= far) grounds.push_back(index);
            }
            if (grounds.empty()) { translucentPasses(far, near, DepthSlice::Whole); return; }
            translucentPasses(far, near, DepthSlice::FarOfGround);
            slice.farDepth = far; slice.nearDepth = near; slice.part = DepthSlice::Whole;
            for (const auto index : grounds) drawSprite(index, true, &slice);
            translucentPasses(far, near, DepthSlice::NearOfGround);
        };
        float far = cameraFar;
        for (std::size_t index = 0; index < sprites_.size();) {
            if (sprites_[index].ground) { ++index; continue; }
            const float depth = sprites_[index].depth;
            interval(far, depth);
            do {
                if (!sprites_[index].ground) drawSprite(index, true, nullptr);
                ++index;
            } while (index < sprites_.size() && sprites_[index].depth == depth);
            far = depth;
        }
        interval(far, cameraNear);
        average(compositeMs_, lap());
        timeline.mark(QStringLiteral("scene composite"));
        ++frames_;
    }
    // A fade group's level, whether it appeared in the last frame, and the
    // actors it had then; the group shows those actors fading out once it
    // stops appearing.
    struct FadeGroup { Fade::Level level; Fade::Transition transition; bool present = false; std::vector<Sprite> last; };
    // Fades each group of `sprites` in from its current level, and adds the
    // last actors of each group that stopped appearing, fading out, until the
    // group has gone. The groups' pace is the scene's own record clock.
    void fadeGroups(std::vector<Sprite>& sprites)
    {
        const double elapsed = lapSeconds(fadeClock_);
        for (auto& [name, group] : groups_) group.present = false;
        for (const auto& sprite : sprites) if (!sprite.group.isEmpty()) groups_[sprite.group].present = true;
        std::vector<Sprite> leaving;
        for (auto it = groups_.begin(); it != groups_.end();) {
            FadeGroup& group = it->second;
            group.transition.advance(group.level, group.present, elapsed, qint64(frames_) + 1, group.present ? 0 : int(group.last.size()));
            const float shown = float(group.level.value());
            if (group.present) {
                group.last.clear();
                for (auto& sprite : sprites) if (sprite.group == it->first) { group.last.push_back(sprite); sprite.opacity *= shown; }
            } else if (group.level.hidden()) {
                if (finishedFades_.size() == 16) finishedFades_.erase(finishedFades_.begin());
                finishedFades_.emplace_back(it->first, group.transition);
                it = groups_.erase(it); continue;
            }
            else for (Sprite sprite : group.last) { sprite.opacity *= shown; leaving.push_back(std::move(sprite)); }
            ++it;
        }
        sprites.insert(sprites.end(), std::make_move_iterator(leaving.begin()), std::make_move_iterator(leaving.end()));
    }
    // Hands the front actors' atlas rectangles to the front layer. The layer is
    // created when the first front actor arrives, not with the scene: a child
    // widget created while the stage builds its window would make the window's
    // later fullscreen relayout paint the cube without a current OpenGL
    // context.
    void presentFront()
    {
        if (!front_ && frontSprites_.empty()) return;
        if (!front_) { front_ = new detail::FrontLayer(cube_->window()); placeFront(); }
        const double atlasWidth = pageSize_.width(), atlasHeight = double(pageSize_.height()) * std::max(1, atlasPages_);
        std::vector<detail::FrontQuad> quads;
        quads.reserve(frontSprites_.size());
        for (const auto& sprite : frontSprites_) {
            if (sprite.page < 0 || atlasWidth <= 0 || atlasHeight <= 0) continue;
            quads.push_back({QRectF(sprite.bounds),
                             QRectF(sprite.slot.x() / atlasWidth, (double(sprite.page) * pageSize_.height() + sprite.slot.y()) / atlasHeight,
                                    sprite.slot.width() / atlasWidth, sprite.slot.height() / atlasHeight),
                             sprite.opacity});
        }
        // A fence after the atlas writes, flushed so that it is submitted,
        // orders the layer's reads after them. The previous fence is deleted
        // in the same step that hands the layer the new one.
        if (gl_) {
            if (atlasWritten_) gl_->glDeleteSync(atlasWritten_);
            atlasWritten_ = quads.empty() ? nullptr : gl_->glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
            if (atlasWritten_) gl_->glFlush();
        }
        front_->present(std::move(quads), atlasTexture_, owner_, gl_ ? atlasWritten_ : nullptr);
    }
    void repaintFront() { if (front_ && front_->isVisible()) front_->update(); }
    // One step of the frame clock: the front layer's repaint and every
    // owner's step. A step may remove itself or another, so it runs over a copy.
    void stepFrame()
    {
        ++frameSteps_;
        if (driver_ && driver_->isRunning()) { driver_->advance(); ++driverSteps_; }
        if (front_) front_->applyVisibility();
        repaintFront();
        std::vector<std::pair<QPointer<QObject>, std::function<void()>>> due;
        for (const auto& step : steps_) due.emplace_back(step.owner, step.step);
        for (const auto& [owner, step] : due) if (owner) step();
        // A frame's work can change a widget's size or place, as rows that
        // open and a panel that follows them do, and can start or retarget
        // an animation. Qt runs both later from the event loop: the layouts
        // that follow a change are posted, and an animation is taken into
        // Qt's running animations by a queued call to its animation timer,
        // whose first step sets the animated value. A repaint from there would
        // make a pass of the window apart from the cube's frame, so the frame
        // step runs them itself: the layouts, the animations started by those
        // layouts, and the layouts changed by the animations' first step, and
        // each of them can post the next (a dock's new size posts its main
        // window's layout). postedRounds bounds the chain.
        for (int round = 0; round < postedRounds; ++round) {
            QCoreApplication::sendPostedEvents(nullptr, QEvent::LayoutRequest);
            for (const QPointer<QObject>& timer : animationTimers_)
                if (timer) QCoreApplication::sendPostedEvents(timer, QEvent::MetaCall);
            finishPlacements();
        }
    }
    // A main window places its docks and its central widget through
    // QWidgetAnimator. When the style gives widgets an animation duration,
    // the animator sets each new geometry with a QPropertyAnimation on the
    // widget's "geometry", a child of the widget that is deleted when it stops
    // (with a duration of 0 when the window does not animate its docks). In Qt
    // 6.12.1 the animator learns that the placement ended from the animation's
    // destroyed() signal, and QMainWindowLayout::animationFinished then
    // repaints the window's dock separators. The deletion is a deferred
    // delete, so the event loop would run it after the frame, and the repaint
    // would make a pass of its own. The frame step delivers the deferred
    // deletes of those animations itself, so the placement ends in the frame.
    // An animation that is still running does not have a deferred delete, and
    // delivering the deletes of the window's direct child widgets' geometry
    // animations does not touch any other object. A delete changes the lists
    // of children and can make the layout start other placements, so the step
    // collects the animations first.
    void finishPlacements()
    {
        if (!window_) return;
        std::vector<QPointer<QPropertyAnimation>> placements;
        for (QObject* child : window_->children()) {
            if (!child->isWidgetType()) continue;
            for (QObject* object : child->children())
                if (auto* animation = qobject_cast<QPropertyAnimation*>(object))
                    if (animation->propertyName() == QByteArrayLiteral("geometry")) placements.emplace_back(animation);
        }
        for (const QPointer<QPropertyAnimation>& animation : placements)
            if (animation) QCoreApplication::sendPostedEvents(animation, QEvent::DeferredDelete);
    }
    struct FrameStep { QPointer<QObject> owner; std::function<void()> step; QMetaObject::Connection destroyed; };
    std::vector<FrameStep> steps_;
    quint64 frameSteps_ = 0;
    // Qt advances its animations (QPropertyAnimation, QVariantAnimation, as
    // a popup's slide or a list's highlight) on the installed animation
    // driver. Its default driver ticks on a timer of its own, so every
    // animation asks for passes of the window between two of the cube's
    // frames. The scene installs a plain QAnimationDriver; that driver does
    // not have a timer and advances only when called, and every scene's frame
    // step advances it, so Qt's animations change on the frame clock and are
    // painted in the frame's pass. The driver is Qt's own class and does not
    // contain code of any module: a scene of any identity uses the driver made
    // by the first scene. Each scene marks its use with a child of the driver,
    // and the scene that leaves last uninstalls it, so Qt's default driver
    // takes over again when the last scene is gone. During a reload of the
    // scene's identity two scenes step the driver, each in its frame step.
    void joinAnimationDriver()
    {
        QCoreApplication* app = QCoreApplication::instance();
        if (!app) return;
        driver_ = app->findChild<QAnimationDriver*>(QString::fromLatin1(driverName), Qt::FindDirectChildrenOnly);
        if (!driver_) {
            driver_ = new QAnimationDriver(app);
            driver_->setObjectName(QString::fromLatin1(driverName));
            driver_->install();
        }
        driverUse_ = new QObject(driver_);
        driverUse_->setObjectName(QString::fromLatin1(driverUserName));
    }
    // Qt's per-thread animation timers (QAnimationTimer, QUnifiedTimer) are
    // not reachable through Qt's public API, so the scene learns each one from
    // the first queued call delivered to it by the application.
    void noteAnimationTimer(QObject* object)
    {
        const char* name = object->metaObject()->className();
        if (qstrcmp(name, "QAnimationTimer") != 0 && qstrcmp(name, "QUnifiedTimer") != 0) return;
        for (const QPointer<QObject>& known : animationTimers_) if (known == object) return;
        animationTimers_.emplace_back(object);
    }
    std::vector<QPointer<QObject>> animationTimers_;
    // A frame step runs posted layouts and animation starts this many times
    // over: a widget's layout, its parent's, the main window's, and an
    // animation that one of them starts.
    static constexpr int postedRounds = 4;
    void leaveAnimationDriver()
    {
        delete driverUse_;
        if (driver_ && driver_->findChildren<QObject*>(QString::fromLatin1(driverUserName), Qt::FindDirectChildrenOnly).isEmpty()) {
            driver_->uninstall();
            delete driver_;
        }
    }
    QPointer<QAnimationDriver> driver_;
    // The number of this scene's frame steps that advanced Qt's running
    // animations.
    quint64 driverSteps_ = 0;
    QPointer<QObject> driverUse_;
    QPointer<QWidget> window_;
    quint64 windowPasses_ = 0, passesWithoutCubeFrame_ = 0;
    bool cubePaintedSincePass_ = false;
    // The record of the passes without a cube frame and of the events before
    // them: the last offFrameRecords such passes, each with the widgets it
    // painted and the events since the window's previous update request, and
    // a count per widget and per event since the scene began. At the rate of
    // four such passes a second measured in the party, 16 records span about
    // four seconds, enough to show a source that repeats each second or
    // faster, and the status stays small. The counts keep at most offFrameNames
    // names each, the rest counted under "other", since a window holds a
    // bounded set of widgets and timers.
    //
    // Each record keeps the first offFrameCauses events (by kind and
    // receiver, each pair once) and counts the rest (moreEvents). The time
    // between two update requests is a frame or two. In it the host delivers
    // the cube's and the scene's timer ticks, the other timers that are due,
    // socket activity, and the cause of the pass; a layout that runs through
    // a dock's widgets sends each of them a layout request, and a move and a
    // resize to each that changes place. 24 pairs hold that with room, and
    // the 16 records then hold at most 384 names.
    static constexpr int offFrameRecords = 16, offFrameNames = 64, offFrameCauses = 24;
    struct OffFramePass { qint64 atMs; QStringList painted, before; int moreEvents; };
    QSet<QString> passPainted_;
    // The events since the window's last update request (sinceRequest_), and
    // those that came before the pass now painting (passCauses_). A
    // receiver's label is recorded when its event arrives: a network reply or
    // a queued call's target may be gone by the time its pass is known to lack
    // a cube frame.
    struct CauseKey { QEvent::Type type; const QObject* object; };
    std::vector<CauseKey> sinceRequestKeys_;
    QStringList sinceRequest_, passCauses_;
    int sinceRequestMore_ = 0, passCausesMore_ = 0;
    std::vector<OffFramePass> offFramePasses_;
    QHash<QString, quint64> offFramePainters_, offFrameCauses_;
    QElapsedTimer passClock_;
    // Returns a label for a widget or object: its object name, or else its
    // class inside the nearest ancestor with an object name; a QTimer also
    // gets its interval, because a member timer usually has neither an object
    // name nor a parent.
    static QString objectLabel(const QObject* object)
    {
        if (!object->objectName().isEmpty()) return object->objectName();
        QString label = QString::fromLatin1(object->metaObject()->className());
        if (const auto* timer = qobject_cast<const QTimer*>(object)) label += QStringLiteral(" %1 ms").arg(timer->interval());
        const QObject* named = object->parent();
        while (named && named->objectName().isEmpty()) named = named->parent();
        return named ? label + QStringLiteral(" in ") + named->objectName() : label;
    }
    // The events that make a window repaint or run the code that does: a
    // timer or a queued call that runs code, a socket that delivers a network
    // reply, and the layout, geometry, visibility, style and stacking changes
    // that mark a widget's region for repainting.
    static const char* causeKind(QEvent::Type type)
    {
        switch (type) {
        case QEvent::Timer: return "timer";
        case QEvent::MetaCall: return "queued call";
        case QEvent::SockAct: return "socket";
        case QEvent::LayoutRequest: return "layout";
        default: return widgetChange(type);
        }
    }
    // Classifies the events sent by Qt to a widget as it is shown, hidden,
    // moved, resized, restyled or restacked; each of these events marks the
    // widget's region for repainting.
    static const char* widgetChange(QEvent::Type type)
    {
        switch (type) {
        case QEvent::Move: return "move";
        case QEvent::Resize: return "resize";
        case QEvent::Show: return "show";
        case QEvent::Hide: return "hide";
        case QEvent::StyleChange: return "style";
        case QEvent::FontChange: return "font";
        case QEvent::PaletteChange: return "palette";
        case QEvent::ZOrderChange: return "raise";
        default: return nullptr;
        }
    }
    void noteCause(const char* kind, QEvent::Type type, const QObject* object)
    {
        for (const auto& key : sinceRequestKeys_) if (key.type == type && key.object == object) return;
        if (int(sinceRequestKeys_.size()) >= offFrameCauses) { ++sinceRequestMore_; return; }
        sinceRequestKeys_.push_back({type, object});
        sinceRequest_.append(QString::fromLatin1(kind) + QStringLiteral(": ") + objectLabel(object));
    }
    // A provider runs inside the cube's paint. A widget shown, hidden, moved,
    // resized, restyled or raised by it there is repainted in a pass of the
    // window of its own, after the frame's pass: a module changes its widgets
    // in its frame step (onFrame) instead. Each such change is counted by the
    // provider's owner and by the change, with the last providerChangeRecords
    // of them, so the fault is visible in the status (providerWidgetChanges)
    // without reading the module's code. In a correct party, providers do not
    // change widgets; for a party that does, the record is bounded like
    // offFrame's.
    struct ProviderScope {
        Scene* scene; const QObject* previous;
        ProviderScope(Scene* running, const QObject* owner) : scene(running), previous(running->providerOwner_) { running->providerOwner_ = owner; }
        ~ProviderScope() { scene->providerOwner_ = previous; }
        ProviderScope(const ProviderScope&) = delete;
        ProviderScope& operator=(const ProviderScope&) = delete;
    };
    static constexpr int providerChangeRecords = 16;
    struct ProviderChange { qint64 atMs; QString owner, change; };
    const QObject* providerOwner_ = nullptr;
    quint64 providerChanges_ = 0;
    QHash<QString, quint64> providerChangeOwners_, providerChangeNames_;
    std::vector<ProviderChange> providerChangeLast_;
    void noteProviderChange(const char* kind, const QObject* widget)
    {
        const QString owner = objectLabel(providerOwner_), change = QString::fromLatin1(kind) + QStringLiteral(": ") + objectLabel(widget);
        ++providerChanges_;
        countName(providerChangeOwners_, owner); countName(providerChangeNames_, change);
        providerChangeLast_.push_back({passClock_.elapsed(), owner, change});
        if (int(providerChangeLast_.size()) > providerChangeRecords) providerChangeLast_.erase(providerChangeLast_.begin());
    }
    QJsonObject providerChangeStatus() const
    {
        const auto counts = [](const QHash<QString, quint64>& names) {
            QJsonObject result;
            for (auto i = names.constBegin(); i != names.constEnd(); ++i) result.insert(i.key(), qint64(i.value()));
            return result;
        };
        QJsonArray last;
        for (const auto& change : providerChangeLast_)
            last.append(QJsonObject{{QStringLiteral("atMs"), change.atMs}, {QStringLiteral("owner"), change.owner}, {QStringLiteral("change"), change.change}});
        return {{QStringLiteral("count"), qint64(providerChanges_)}, {QStringLiteral("owners"), counts(providerChangeOwners_)},
                {QStringLiteral("changes"), counts(providerChangeNames_)}, {QStringLiteral("last"), last},
                {QStringLiteral("records"), providerChangeRecords}};
    }
    static void countName(QHash<QString, quint64>& counts, const QString& name)
    {
        if (counts.contains(name) || counts.size() < offFrameNames) ++counts[name];
        else ++counts[QStringLiteral("other")];
    }
    void recordOffFrame()
    {
        QStringList painted(passPainted_.begin(), passPainted_.end());
        painted.sort();
        for (const auto& name : std::as_const(painted)) countName(offFramePainters_, name);
        if (painted.isEmpty()) ++offFramePainters_[QStringLiteral("nothing painted")];
        for (const auto& name : std::as_const(passCauses_)) countName(offFrameCauses_, name);
        offFramePasses_.push_back({passClock_.elapsed(), painted, passCauses_, passCausesMore_});
        if (int(offFramePasses_.size()) > offFrameRecords) offFramePasses_.erase(offFramePasses_.begin());
    }
    QJsonObject windowStatus() const
    {
        const auto counts = [](const QHash<QString, quint64>& names) {
            QJsonObject result;
            for (auto i = names.constBegin(); i != names.constEnd(); ++i) result.insert(i.key(), qint64(i.value()));
            return result;
        };
        QJsonArray last;
        for (const auto& pass : offFramePasses_)
            last.append(QJsonObject{{QStringLiteral("atMs"), pass.atMs}, {QStringLiteral("painted"), QJsonArray::fromStringList(pass.painted)},
                                    {QStringLiteral("before"), QJsonArray::fromStringList(pass.before)},
                                    {QStringLiteral("moreEvents"), pass.moreEvents}});
        return {{QStringLiteral("passes"), qint64(windowPasses_)}, {QStringLiteral("passesWithoutCubeFrame"), qint64(passesWithoutCubeFrame_)},
                {QStringLiteral("offFrame"), QJsonObject{{QStringLiteral("painters"), counts(offFramePainters_)},
                                                         {QStringLiteral("causes"), counts(offFrameCauses_)}, {QStringLiteral("last"), last},
                                                         {QStringLiteral("records"), offFrameRecords},
                                                         {QStringLiteral("eventsPerRecord"), offFrameCauses}}}};
    }
    // The layer is the window's child, not the cube's, and covers the cube's rectangle.
    void placeFront()
    {
        if (front_ && cube_) front_->setGeometry(QRect(cube_->mapTo(cube_->window(), QPoint(0, 0)), cube_->size()));
    }
    QPointer<CubeWidget> cube_;
    QPointer<detail::FrontLayer> front_;
    QMetaObject::Connection frontTick_;
    QPointer<QOpenGLContext> owner_;
    QOpenGLFunctions_3_3_Core* gl_ = nullptr;
    std::unique_ptr<QOpenGLShaderProgram> program_;
    std::unique_ptr<QOpenGLFramebufferObject> page_;
    std::unique_ptr<detail::PageDevice> device_;
    GLuint vao_ = 0, vbo_ = 0, atlasFramebuffer_ = 0, atlasTexture_ = 0;
    GLsync atlasWritten_ = nullptr;
    QSize pageSize_; int atlasPages_ = 0, pagesUsed_ = 0, samples_ = 4, maxTextureSize_ = 4096;
    std::vector<Owner> owners_;
    std::vector<Sprite> sprites_, frontSprites_;
    std::map<QString, FadeGroup> groups_;
    QElapsedTimer fadeClock_;
    std::vector<std::pair<QString, Fade::Transition>> finishedFades_;
    std::vector<TagPlacement> tags_;
    QMetaObject::Connection drawConnection_, contextConnection_;
    QTimer timer_; QElapsedTimer recordClock_; QSize size_;
    quint64 frames_ = 0, rasterFrames_ = 0; qint64 rasterPixels_ = 0; double rasterScale_ = 1;
    double recordMs_ = 0, rasterMs_ = 0, compositeMs_ = 0;
    int transparentDraws_ = 0;
    QString error_; bool forceRecord_ = true;
    QJsonObject text_;
};

} // namespace scene
