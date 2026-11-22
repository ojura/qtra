// Checks how things change over time on the scene (include/demo/scene.h).
// The fade level (scene::Fade::Level and Fade::Wait) moves at the fade's pace
// towards shown or hidden from where it stands, and reports itself moving
// until it has reached its end and in the step that reaches it, also in a step
// with no time elapsed, as the first step after a frame clock starts, so a
// caller that stops stepping when nothing moves does not stop a level before
// it has begun. A follower (scene::motion) reports the speed of its last step
// while it follows a target that moves on a little each frame, so a slow
// drift counts as motion, and zero once it has arrived.
#include "demo/scene.h"

#include <cstdio>

namespace {
int failures = 0;
void check(bool condition, const char* what)
{
    if (condition) return;
    ++failures;
    std::fprintf(stderr, "FAIL: %s\n", what);
}
} // namespace

int main()
{
    using scene::Fade;
    const double whole = Fade::seconds;

    // A hidden level asked to show, with no time elapsed yet: still moving.
    Fade::Level opening;
    check(opening.advance(true, 0), "a level that is to show and has not moved reports moving");
    check(opening.hidden(), "no time elapsed leaves it where it was");
    // Halfway, then past its end: moving in every step up to and including
    // the one that reaches shown, and then at rest.
    check(opening.advance(true, whole / 2), "halfway it is moving");
    check(!opening.hidden() && !opening.shown(), "halfway it is between");
    check(opening.advance(true, whole), "the step that reaches shown reports moving");
    check(opening.shown(), "it reached shown");
    check(!opening.advance(true, whole), "a shown level asked to show is at rest");
    check(!opening.advance(true, 0), "a shown level asked to show is at rest with no time elapsed");

    // A shown level asked to hide, with no time elapsed: still moving; a
    // change of mind halfway turns back from where it stands.
    Fade::Level closing(true);
    check(closing.advance(false, 0), "a level that is to hide and has not moved reports moving");
    check(closing.advance(false, whole / 4), "a quarter of the way it is moving");
    const double quarter = closing.value();
    check(closing.advance(true, whole / 8), "turning back it is moving");
    check(closing.value() > quarter && !closing.shown(), "it turns back from where it stood");
    check(closing.advance(false, 2 * whole), "the step that reaches hidden reports moving");
    check(closing.hidden() && !closing.advance(false, 0), "a hidden level asked to hide is at rest");

    // A wait shows only once it has lasted, so before then its level is at
    // rest at hidden; the step in which it has lasted starts it moving.
    Fade::Wait wait;
    check(!wait.advance(true, Fade::waitSeconds / 2), "a short wait shows nothing and is at rest");
    check(wait.hidden(), "a short wait stays hidden");
    check(wait.advance(true, Fade::waitSeconds), "a wait that has lasted starts to show");
    check(wait.advance(false, 0) && !wait.hidden(), "an ended wait starts to fade out, with no time elapsed yet");

    // A follower whose target moves on 2.4 pixels a frame at 10 frames a
    // second, as a drift back to a mark does on a slow host, reaches it each
    // step and moves at 24 pixels a second, which it reports.
    namespace motion = scene::motion;
    motion::Follower follower;
    double now = 0;
    QPointF target(200, 0);
    motion::follow(follower, target, now, 1440);
    for (int frame = 0; frame < 20; ++frame) {
        now += .1; target -= QPointF(2.4, 0);
        const QPointF at = motion::follow(follower, target, now, 1440);
        check(std::abs(at.x() - target.x()) < 1e-9, "a slow target is reached each step");
        check(std::abs(motion::pixelsPerSecond(follower) - 24) < 1e-6, "a follower reaching a slow target reports its speed");
    }
    // The last pixels of a drift: a target that moves on less than the
    // follower's arrival distance each frame still counts as motion.
    for (int frame = 0; frame < 5; ++frame) {
        now += .1; target -= QPointF(.05, 0);
        motion::follow(follower, target, now, 1440);
        check(std::abs(motion::pixelsPerSecond(follower) - .5) < 1e-6, "a follower creeping after its target reports its speed");
    }
    // Once the target stands still, the follower arrives and reports zero.
    now += .1; motion::follow(follower, target, now, 1440);
    now += .1; motion::follow(follower, target, now, 1440);
    check(motion::pixelsPerSecond(follower) == 0, "an arrived follower reports no speed");
    // A target far away is approached at no more than the top speed.
    follower = {};
    motion::follow(follower, QPointF(), 0, 1440);
    for (int frame = 1; frame <= 30; ++frame) motion::follow(follower, QPointF(1000, 0), frame * .05, 1440);
    check(motion::pixelsPerSecond(follower) <= motion::topSpeed(1440) + 1e-9, "a far target is approached at most at the top speed");
    check(motion::pixelsPerSecond(follower) > 0, "a follower on its way to a far target is moving");

    // A spring that draws an offset back toward zero draws it as far in a
    // second at 10 steps a second as at 60: at the drift's top speed far from
    // zero, and by its exponential share near it.
    const auto drift = [](QPointF offset, int stepsPerSecond) {
        for (int step = 0; step < stepsPerSecond; ++step)
            offset += motion::springBack(offset, 3, QPointF(144, 360), 1.0 / stepsPerSecond);
        return offset;
    };
    for (const QPointF start : {QPointF(200, 50), QPointF(-30, -400), QPointF(4, 0)}) {
        const QPointF slow = drift(start, 10), fast = drift(start, 60);
        check(std::abs(slow.x() - fast.x()) < .5 && std::abs(slow.y() - fast.y()) < .5,
              "a second of drift is the same at 10 and at 60 steps a second");
    }
    check(std::abs(drift(QPointF(200, 0), 60).x() - 56) < 1e-6, "far from its mark the drift moves at its top speed");
    // The drift ends: within a few seconds the offset is zero, and a follower
    // of it reports no speed.
    {
        QPointF offset(4, -3);
        motion::Follower follower;
        double when = 0;
        motion::follow(follower, offset, when, 1440);
        for (int step = 0; step < 60 * 4; ++step) {
            when += 1.0 / 60;
            offset += motion::springBack(offset, 3, QPointF(144, 360), 1.0 / 60);
            motion::follow(follower, offset, when, 1440);
        }
        check(offset == QPointF(), "a drift back to the mark ends at the mark");
        check(motion::pixelsPerSecond(follower) == 0, "a follower of an ended drift reports no speed");
    }
    // A step lasts the time since the follower's last one, at most longestStep.
    motion::Follower timed;
    check(motion::stepSeconds(timed, 5) == 0, "a follower's first step lasts no time");
    motion::follow(timed, QPointF(), 5, 1440);
    check(std::abs(motion::stepSeconds(timed, 5.02) - .02) < 1e-9, "a step lasts the time since the last one");
    check(motion::stepSeconds(timed, 9) == motion::longestStep, "a step lasts at most longestStep");

    if (failures) return 1;
    std::puts("scene changes over time: every check passed");
    return 0;
}
