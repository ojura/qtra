#pragma once

// One rule for how the booth moves a performer or a prop out of the way: the
// stage's robots stepping out of an act's text, props and panels, the
// delivery robot's size on its lane, and the dance's held props changing
// hand, height or size. Every such move goes through these functions, so
// their speed is set here once, and both modules report it in their status.
//
// A move follows its target, which may change every frame, at no more than
// `speed` pixels per second on a pane `referenceWidth` pixels wide, and
// proportionally faster or slower on a wider or narrower pane. It speeds up
// over `rampSeconds` and slows down so that it stops at the target, so it
// eases at both ends; a 100-pixel step takes about 0.8 s. A size follows the
// same law on a logarithmic scale, changing by no more than `scaleRate` of
// itself per second. A long pause between frames moves a step of at most
// `longestStep` seconds, so a pane that was hidden does not jump either.
//
// The one instant move left is the caller's guard for text: a performer that
// would cover an act's text that is shown already, as when the act changes
// and its text appears shown, is placed clear of it at once (`place`).
#include <QJsonObject>
#include <QPointF>
#include <algorithm>
#include <cmath>

namespace party_motion {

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

// The fastest a position may move on a pane `paneWidth` pixels wide, in the
// caller's coordinates, which have `unitPixels` pane pixels per unit.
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
    if (distance < 1e-3 * top) return place(follower, target, now);
    // The speed it may have here and still stop at the target, at most top.
    const QPointF wanted = offset / distance * std::min(top, std::sqrt(2 * accel * distance));
    QPointF change = wanted - follower.velocity;
    const double length = std::hypot(change.x(), change.y());
    if (length > accel * dt) change *= accel * dt / length;
    follower.velocity += change;
    const QPointF moved = follower.velocity * dt;
    if (std::hypot(moved.x(), moved.y()) >= distance) return place(follower, target, now);
    follower.at += moved;
    return follower.at;
}

// A position on a pane `paneWidth` pixels wide, in coordinates with
// `unitPixels` pane pixels per unit.
inline QPointF follow(Follower& follower, QPointF target, double now, double paneWidth, double unitPixels = 1)
{
    return step(follower, target, now, topSpeed(paneWidth, unitPixels));
}

// The current speed of a follower, in pane pixels per second.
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

// The rule as each module reports it in its status, with the top speed on a
// pane `paneWidth` pixels wide.
inline QJsonObject report(double paneWidth)
{
    return {{QStringLiteral("speed"), speed}, {QStringLiteral("referenceWidth"), referenceWidth},
            {QStringLiteral("topSpeed"), topSpeed(paneWidth)}, {QStringLiteral("rampSeconds"), rampSeconds},
            {QStringLiteral("scaleRate"), scaleRate}};
}

} // namespace party_motion
