// Checks how things change over time on the scene (include/demo/scene.h).
// The fade level (scene::Fade::Level and Fade::Wait) moves at the fade's pace
// towards shown or hidden from where it stands, and reports itself moving
// until it has reached its end and in the step that reaches it, also in a step
// with no time elapsed, as the first step after a frame clock starts, so a
// caller that stops stepping when nothing moves does not stop a level before
// it has begun. A follower (scene::motion) reports the speed of its last step
// while it follows a target that moves on a little each frame, so a slow
// drift counts as motion, and zero once it has arrived. A performer among
// other actors (scene::OverlapSides) changes sides of one only beside it, and
// takes the side of an actor it begins to overlap from where it was drawn;
// fellows keep one side between them, and a cycle of them resolves the same
// way in every frame.
#include "demo/scene.h"

#include <cstdio>
#include <map>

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

    // A performer among other actors (scene::OverlapSides) passes them by
    // depth and changes sides of one only beside it. Larger depth is farther.
    {
        const auto actor = [](const char* name, float depth, QRect bounds) {
            scene::Sprite sprite;
            sprite.name = QString::fromLatin1(name);
            sprite.depth = depth;
            sprite.bounds = bounds;
            return sprite;
        };
        const QRectF over(0, 0, 40, 40);
        const auto conflicts = [](const scene::OverlapSides& sides, const char* performer) {
            return sides.status().value(QString::fromLatin1(performer)).toObject().value(QStringLiteral("conflicts")).toInt();
        };
        const auto refused = [](const scene::OverlapSides& sides, const char* performer) {
            return sides.status().value(QString::fromLatin1(performer)).toObject().value(QStringLiteral("refused")).toInt();
        };
        // Beside an actor, a performer stands at its own depth on either side.
        scene::OverlapSides beside;
        const std::vector<scene::Sprite> far{actor("fan", 5, QRect(100, 0, 40, 40))};
        beside.beginFrame();
        check(beside.hold("robot", 4, over, far, "robot") == 4, "beside an actor a performer stands at its own depth");
        beside.beginFrame();
        check(beside.hold("robot", 6, over, far, "robot") == 6, "beside an actor a performer changes sides freely");

        // Over an actor it keeps the side it was drawn on when the overlap
        // began, and counts the change its floor point asks for once.
        scene::OverlapSides held;
        const std::vector<scene::Sprite> fan{actor("fan", 5, QRect(10, 10, 40, 40))};
        held.beginFrame();
        check(held.hold("robot", 6, over, fan, "robot") == 6, "a performer behind an actor stays at its own depth");
        held.beginFrame();
        const float kept = held.hold("robot", 4, over, fan, "robot");
        check(kept > 5, "over an actor a performer stays behind it when its floor point asks for the front");
        held.beginFrame();
        held.hold("robot", 4, over, fan, "robot");
        check(refused(held, "robot") == 1, "a change of side asked for over several frames counts once as refused");

        // A held performer that begins to overlap a second actor takes that
        // actor's side from where it was drawn, not from its floor point:
        // held behind the fan, it is behind the tram nearer than the fan too,
        // so both holds are kept and none conflicts.
        const std::vector<scene::Sprite> both{actor("fan", 5, QRect(10, 10, 40, 40)), actor("tram", 4.5F, QRect(-10, 20, 40, 40))};
        held.beginFrame();
        const float behindBoth = held.hold("robot", 4, over, both, "robot");
        check(behindBoth > 5, "a performer held behind one actor stays behind a nearer one it begins to overlap");
        check(conflicts(held, "robot") == 0, "holds taken from the drawn depth do not conflict");
        check(refused(held, "robot") == 2, "the second actor's side its floor point asks to change counts as refused");

        // A performer absent from the frame before begins afresh, from its
        // own depth.
        held.beginFrame();
        held.beginFrame();
        check(held.hold("robot", 4, over, both, "robot") == 4, "a performer that begins afresh takes its sides from its own depth");

        // Two performers of the rule (fellows) that overlap each other and
        // the same two dancers, as two robots on the floor in the kolo do,
        // while their floor points cross: each frame the owner passes them
        // through hold() in the same order, against the frame before. The
        // one in front stays in front, both stay between the dancers, and
        // neither jumps: each follows its own depth within its bounds.
        {
            scene::OverlapSides sides;
            const QRect overlapping(0, 0, 40, 40);
            float a = 5, b = 7;
            bool order = true, between = true, smooth = true;
            for (int frame = 0; frame < 60; ++frame) {
                const float ownA = 5 + frame * .05F, ownB = 7 - frame * .05F;
                const std::vector<scene::Sprite> before{actor("dancer.front", 4, overlapping), actor("dancer.back", 8, overlapping),
                                                        actor("A", a, overlapping), actor("B", b, overlapping)};
                sides.beginFrame();
                const float nextA = sides.hold("A", ownA, over, before, "A"), nextB = sides.hold("B", ownB, over, before, "B");
                order = order && nextA < nextB;
                between = between && nextA > 4 && nextB < 8;
                smooth = smooth && (frame == 0 || (std::abs(nextA - a) < .1F && std::abs(nextB - b) < .1F));
                a = nextA; b = nextB;
            }
            check(order, "of two fellows that overlap, the one in front stays in front");
            check(between, "two fellows stay between the dancers they overlap");
            check(smooth, "two fellows that hold each other's side do not jump from frame to frame");
            check(conflicts(sides, "A") == 0 && conflicts(sides, "B") == 0, "two fellows that hold each other's side do not conflict");
        }

        // Two dancers circling past each other while a performer overlaps
        // both, as in the kolo: the performer stands behind the front dancer
        // and in front of the back one, its floor point asks for the front,
        // and the dancers' depths cross. When both sides cannot be kept, the
        // performer keeps the one that leaves it nearest to where it was
        // drawn, behind the dancer it was pressed against, gives up its side
        // of the other one, and passes it once; it does not jump.
        {
            scene::OverlapSides sides;
            const QRect overlapping(0, 0, 40, 40);
            float drawn = 5.5F, largest = 0;
            bool behindFront = true;
            for (int frame = 0; frame < 60; ++frame) {
                const float front = 5 + frame * .02F, back = 6 - frame * .02F;
                const std::vector<scene::Sprite> before{actor("dancer.1", front, overlapping), actor("dancer.2", back, overlapping),
                                                        actor("P", drawn, overlapping)};
                sides.beginFrame();
                // Its floor point walks towards the front, 0.05 a frame.
                const float next = sides.hold("P", std::max(4.F, 5.5F - frame * .05F), over, before, "P");
                if (frame > 0) largest = std::max(largest, std::abs(next - drawn));
                behindFront = behindFront && next > front;
                drawn = next;
            }
            check(largest < .1F, "a performer between two dancers that circle past each other does not jump");
            check(behindFront, "a performer keeps its side of the dancer it can still hold");
            check(conflicts(sides, "P") == 1, "a performer gives up its side of the other dancer once, and its holds agree again");
            const auto gaveUp = sides.status().value(QStringLiteral("P")).toObject().value(QStringLiteral("lastConflict")).toObject()
                                    .value(QStringLiteral("gaveUp")).toArray();
            check(gaveUp.size() == 1 && gaveUp.first().toObject().value(QStringLiteral("actor")).toString() == QStringLiteral("dancer.2"),
                  "the conflict record says which dancer's side was given up");
        }

        // A fellow carried in front of another by a dancer: A is in front of
        // B and B in front of C, and C must stay in front of a dancer that
        // comes nearer than A. C keeps its side of the dancer and gives up its
        // side of B, which becomes the side it is drawn on, in front of B.
        // When C then begins to overlap A in front of it, every side agrees
        // with where the three are drawn (C, A, B from the front), so they
        // stay where they are in every frame and none of them conflicts.
        {
            scene::OverlapSides sides;
            // A overlaps B, and B overlaps A and C, side by side; the dancer
            // stands apart, where C begins.
            const QRect dancerAt(300, 0, 40, 40);
            std::map<QString, float> at{{"A", 5}, {"B", 6}, {"C", 7}};
            std::map<QString, QRect> where{{"A", QRect(0, 0, 40, 40)}, {"B", QRect(30, 0, 40, 40)}, {"C", dancerAt}};
            const auto step = [&](float dancer, bool dancerThere, float ownC) {
                std::vector<scene::Sprite> before;
                for (const auto& [name, depth] : at) before.push_back(actor(name.toLatin1().constData(), depth, where[name]));
                if (dancerThere) before.push_back(actor("dancer", dancer, dancerAt));
                sides.beginFrame();
                at["A"] = sides.hold("A", 5, where["A"], before, "A");
                at["B"] = sides.hold("B", 6, where["B"], before, "B");
                at["C"] = sides.hold("C", ownC, where["C"], before, "C");
            };
            // A and B overlap: A in front. C, apart, overlaps a dancer behind it.
            step(9, true, 7);
            step(9, true, 7);
            // C stretches to overlap B as well, behind it, but not A.
            where["C"] = QRect(60, 0, 280, 40);
            step(9, true, 7);
            // C's floor point moves to the front; B holds it behind. The
            // dancer it stays in front of comes nearer than A, and C keeps its
            // side of the dancer: the side it held of B gives way.
            for (float dancer = 9; dancer > 4; dancer -= .25F) step(dancer, true, 3);
            check(at["C"] < at["A"], "a fellow keeps its side of a dancer and lets the side it held of a fellow give way");
            // C now overlaps A in front of it, and the dancer leaves.
            where["C"] = QRect(0, 0, 340, 40);
            step(4, false, 3);
            std::vector<std::map<QString, float>> frames;
            const int conflictsBefore = conflicts(sides, "C");
            for (int frame = 0; frame < 10; ++frame) { step(4, false, 3); frames.push_back(at); }
            bool same = true;
            for (const auto& frame : frames) same = same && frame == frames.front();
            check(same, "fellows whose sides agree stay where they are in every frame");
            check(at["C"] < at["A"] && at["A"] < at["B"], "a side given up becomes the side the fellow is drawn on");
            check(at["C"] == 3, "a fellow in front of the others stands at its own depth");
            check(conflicts(sides, "A") == 0 && conflicts(sides, "B") == 0 && conflicts(sides, "C") == conflictsBefore,
                  "after a side is given up, the fellows' sides agree and none conflicts");
        }

        // Three fellows whose sides form a cycle: A in front of B, B in front
        // of C, and C in front of A, in the order they go through hold(). The
        // cycle cannot be kept. It resolves in the first frame and the same
        // way in every frame after it: A and B keep their side, and C, last in
        // the frame, keeps the side that leaves it where it was drawn (behind
        // B), gives up its side of A, and from then on stands behind A.
        {
            scene::OverlapSides sides;
            const QRect overlapping(0, 0, 40, 40);
            std::map<QString, float> at{{"A", 5}, {"B", 6}, {"C", 7}};
            const auto step = [&] {
                std::vector<scene::Sprite> before;
                for (const auto& [name, depth] : at) before.push_back(actor(name.toLatin1().constData(), depth, overlapping));
                sides.beginFrame();
                for (const auto& name : {QStringLiteral("A"), QStringLiteral("B"), QStringLiteral("C")})
                    at[name] = sides.hold(name, name == QLatin1String("A") ? 5 : name == QLatin1String("B") ? 6 : 7, over, before, name);
            };
            step();
            step();
            // The side between A and C turned around: C is to stay in front.
            sides.pairs_[std::minmax(QStringLiteral("A"), QStringLiteral("C"))].nearer = QStringLiteral("C");
            std::vector<std::map<QString, float>> frames;
            for (int frame = 0; frame < 10; ++frame) { step(); frames.push_back(at); }
            bool same = true;
            for (const auto& frame : frames) same = same && frame == frames.front();
            check(same, "a cycle of fellows resolves the same way in every frame");
            check(at["A"] < at["B"] && at["B"] < at["C"], "in a cycle the fellows earlier in the frame keep their side");
            check(conflicts(sides, "A") == 0 && conflicts(sides, "B") == 0 && conflicts(sides, "C") == 1,
                  "in a cycle the last fellow gives up one side once, and the sides agree again");
            const auto gaveUp = sides.status().value(QStringLiteral("C")).toObject().value(QStringLiteral("lastConflict")).toObject()
                                    .value(QStringLiteral("gaveUp")).toArray();
            check(gaveUp.size() == 1 && gaveUp.first().toObject().value(QStringLiteral("actor")).toString() == QStringLiteral("A"),
                  "in a cycle the last fellow gives up its side of the fellow that would move it furthest");
        }
    }

    if (failures) return 1;
    std::puts("scene changes over time: every check passed");
    return 0;
}
