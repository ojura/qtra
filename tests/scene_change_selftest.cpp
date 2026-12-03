// This test checks how things on the scene (include/demo/scene.h) change over
// time.
//
// A fade level (scene::Fade::Level, and the level inside Fade::Wait) moves
// toward shown or hidden at the fade's pace, starting from its current value.
// advance() reports the level as moving until it reaches its end, even in a
// step of zero seconds such as the first step after a frame clock starts, and
// in the step that reaches the end. A caller that stops stepping once every
// level is at rest therefore does not stop a level before the level has
// started to move.
//
// A follower (scene::motion) reports the speed of its last step while it
// follows a target that moves a little each frame, so a slow drift counts as
// motion. Once the follower has arrived, it reports a speed of zero.
//
// A performer among other actors (scene::OverlapSides) takes the floor points'
// side of a standing actor when the performer stands too. Otherwise it holds a
// side while the two overlap, and the hold starts on the floor points' side
// unless the performer's held sides rule that side out. Two fellows read one
// record of the side held between them, and a cycle of held sides between
// fellows resolves the same way in every frame. The rule counts, in the frames
// drawn, each change of side while a performer and an actor overlap, and
// leaves out a change made beside the actor or by a side given up.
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

    // A hidden level that is asked to show reports moving in a step of zero
    // seconds, although it stays hidden.
    Fade::Level opening;
    check(opening.advance(true, 0), "a level that is to show and has not moved reports moving");
    check(opening.hidden(), "zero elapsed time leaves it where it was");
    // The level then takes one step to halfway and one past its end. It
    // reports moving in every step up to and including the one that reaches
    // shown, and it is at rest after that.
    check(opening.advance(true, whole / 2), "halfway it is moving");
    check(!opening.hidden() && !opening.shown(), "halfway it is between");
    check(opening.advance(true, whole), "the step that reaches shown reports moving");
    check(opening.shown(), "it reached shown");
    check(!opening.advance(true, whole), "a shown level asked to show is at rest");
    check(!opening.advance(true, 0), "a shown level asked to show is at rest when zero time has elapsed");

    // A shown level that is asked to hide reports moving in a step of zero
    // seconds. A change of mind a quarter of the way turns the level back from
    // its current value.
    Fade::Level closing(true);
    check(closing.advance(false, 0), "a level that is to hide and has not moved reports moving");
    check(closing.advance(false, whole / 4), "a quarter of the way it is moving");
    const double quarter = closing.value();
    check(closing.advance(true, whole / 8), "turning back it is moving");
    check(closing.value() > quarter && !closing.shown(), "it turns back from its current value");
    check(closing.advance(false, 2 * whole), "the step that reaches hidden reports moving");
    check(closing.hidden() && !closing.advance(false, 0), "a hidden level asked to hide is at rest");

    // A wait shows only once it has lasted longer than Fade::waitSeconds, so
    // until then its level stays hidden and at rest. The step that takes the
    // wait past waitSeconds starts its level moving.
    Fade::Wait wait;
    check(!wait.advance(true, Fade::waitSeconds / 2), "a short wait does not show and is at rest");
    check(wait.hidden(), "a short wait stays hidden");
    check(wait.advance(true, Fade::waitSeconds), "a wait that has lasted starts to show");
    check(wait.advance(false, 0) && !wait.hidden(), "an ended wait starts to fade out before any time has elapsed");

    // The target of this follower moves 2.4 pixels a frame at 10 frames a
    // second, as a drift back to a mark does on a slow host. The follower
    // reaches the target in each step, moves at 24 pixels a second and reports
    // that speed.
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
    // step() places a follower on its target at once when the target is closer
    // than top / 1000 pixels, where top is the top speed (0.18 pixels here).
    // In the last pixels of a drift the target moves 0.05 pixels a frame, so
    // the follower is placed on it in every step, and the follower still
    // reports the speed of that motion.
    for (int frame = 0; frame < 5; ++frame) {
        now += .1; target -= QPointF(.05, 0);
        motion::follow(follower, target, now, 1440);
        check(std::abs(motion::pixelsPerSecond(follower) - .5) < 1e-6, "a follower creeping after its target reports its speed");
    }
    // Once the target stops moving, the follower arrives and reports a speed
    // of zero.
    now += .1; motion::follow(follower, target, now, 1440);
    now += .1; motion::follow(follower, target, now, 1440);
    check(motion::pixelsPerSecond(follower) == 0, "an arrived follower reports a speed of zero");
    // The speed of a follower that approaches a distant target stays at or
    // below the top speed.
    follower = {};
    motion::follow(follower, QPointF(), 0, 1440);
    for (int frame = 1; frame <= 30; ++frame) motion::follow(follower, QPointF(1000, 0), frame * .05, 1440);
    check(motion::pixelsPerSecond(follower) <= motion::topSpeed(1440) + 1e-9, "a far target is approached at most at the top speed");
    check(motion::pixelsPerSecond(follower) > 0, "a follower on its way to a far target is moving");

    // springBack() draws an offset back toward zero by the same distance in a
    // second, to within half a pixel, at 10 steps a second as at 60. Far from
    // zero the offset moves at the drift's top speed (`most`), and near zero
    // it shrinks by the share 1 - exp(-rate * seconds) in each step.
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
    // The drift ends: within four seconds the offset reaches exactly zero, and
    // a follower of the offset reports a speed of zero.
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
        check(motion::pixelsPerSecond(follower) == 0, "a follower of an ended drift reports a speed of zero");
    }
    // A step lasts the time since the follower's last step, at most
    // longestStep, and a follower's first step lasts zero seconds.
    motion::Follower timed;
    check(motion::stepSeconds(timed, 5) == 0, "a follower's first step lasts zero seconds");
    motion::follow(timed, QPointF(), 5, 1440);
    check(std::abs(motion::stepSeconds(timed, 5.02) - .02) < 1e-9, "a step lasts the time since the last one");
    check(motion::stepSeconds(timed, 9) == motion::longestStep, "a step lasts at most longestStep");

    // These cases check a performer among other actors (scene::OverlapSides).
    // Where both drawings stand on the floor, their floor points give their
    // order in every frame. Where one of them does not stand, the performer
    // holds a side while the two overlap, and the hold starts on the floor
    // points' side unless the performer's held sides rule that side out. Each
    // case below follows from these two rules. A larger depth is farther away.
    // The performers called "drone" do not stand, and those called "walker"
    // do.
    {
        const auto actor = [](const char* name, float depth, QRect bounds, bool stands = false) {
            scene::Sprite sprite;
            sprite.name = QString::fromLatin1(name);
            sprite.depth = depth;
            sprite.bounds = bounds;
            sprite.stands = stands;
            return sprite;
        };
        const QRectF over(0, 0, 40, 40);
        const auto report = [](const scene::OverlapSides& sides, const char* performer) {
            return sides.status().value(QString::fromLatin1(performer)).toObject();
        };
        const auto conflicts = [&](const scene::OverlapSides& sides, const char* performer) {
            return report(sides, performer).value(QStringLiteral("conflicts")).toInt();
        };
        const auto refused = [&](const scene::OverlapSides& sides, const char* performer) {
            return report(sides, performer).value(QStringLiteral("refused")).toInt();
        };
        const auto gaveUp = [&](const scene::OverlapSides& sides, const char* performer) {
            QStringList actors;
            for (const auto& given : report(sides, performer).value(QStringLiteral("lastConflict")).toObject().value(QStringLiteral("gaveUp")).toArray())
                actors << given.toObject().value(QStringLiteral("actor")).toString();
            return actors;
        };
        // A performer that does not overlap an actor is drawn at its own
        // depth, in front of the actor or behind it.
        scene::OverlapSides beside;
        const std::vector<scene::Sprite> far{actor("ball", 5, QRect(100, 0, 40, 40))};
        beside.beginFrame(far);
        check(beside.hold("drone", 4, false, over, far, "drone") == 4, "beside an actor a performer is drawn at its own depth");
        beside.beginFrame(far);
        check(beside.hold("drone", 6, false, over, far, "drone") == 6, "beside an actor a performer changes sides freely");

        // A drone over a hanging ball keeps the side given by the floor points
        // when the overlap began. Its floor point then asks for the other side
        // in each of the next two frames, and the drone counts that change
        // once as refused.
        scene::OverlapSides held;
        const std::vector<scene::Sprite> ball{actor("ball", 5, QRect(10, 10, 40, 40))};
        held.beginFrame(ball);
        check(held.hold("drone", 6, false, over, ball, "drone") == 6, "a drone behind a ball stays at its own depth");
        held.beginFrame(ball);
        check(held.hold("drone", 4, false, over, ball, "drone") > 5, "over a ball a drone stays behind it when its floor point asks for the front");
        held.beginFrame(ball);
        held.hold("drone", 4, false, over, ball, "drone");
        check(refused(held, "drone") == 1, "a change of side asked for over several frames counts once as refused");

        // The drone, held behind the ball, begins to overlap a record that is
        // nearer than the ball. The floor points would put the drone in front
        // of the record, but that would also take it in front of the ball, and
        // the drone holds the side behind the ball. Its hold on the record
        // therefore starts behind the record, on the side allowed by its
        // holds, and its bounds do not conflict.
        const std::vector<scene::Sprite> both{actor("ball", 5, QRect(10, 10, 40, 40)), actor("record", 4.5F, QRect(-10, 20, 40, 40))};
        held.beginFrame(both);
        check(held.hold("drone", 4, false, over, both, "drone") > 5, "a hold that the held sides rule out starts on the side they allow");
        check(conflicts(held, "drone") == 0, "a hold started on the allowed side does not conflict");
        check(refused(held, "drone") == 2, "the record's side its floor point asks to change counts as refused");

        // A hold ends with its overlap and does not constrain a new hold. Once
        // the drone stops overlapping the ball and begins to overlap a record,
        // its hold on the record starts on the floor points' side, in front,
        // although its depth in the frame before was behind both the ball and
        // the record.
        scene::OverlapSides ended;
        ended.beginFrame(ball);
        ended.hold("drone", 6, false, over, ball, "drone");
        ended.beginFrame(ball);
        check(ended.hold("drone", 4, false, over, ball, "drone") > 5, "the drone is held behind the ball");
        const std::vector<scene::Sprite> record{actor("record", 4.5F, QRect(10, 10, 40, 40))};
        ended.beginFrame(record);
        check(ended.hold("drone", 4, false, over, record, "drone") == 4, "a new hold starts on the floor points' side");

        // A performer that was absent from the frame before starts afresh: its
        // holds are cleared, and it takes its sides from its floor point.
        held.beginFrame({});
        held.beginFrame(both);
        check(held.hold("drone", 4, false, over, both, "drone") == 4, "a performer that begins afresh takes its sides from its floor point");

        // A walker passing a standing dancer takes the floor points' side in
        // every frame. It is drawn at its own depth (within `margin` of the
        // dancer's depth while the two floor points are level): behind the
        // dancer while its floor point is behind, and in front once its floor
        // point is in front. Its refused and conflict counts stay at zero.
        {
            scene::OverlapSides sides;
            const std::vector<scene::Sprite> dancer{actor("dancer", 5, QRect(10, 10, 40, 40), true)};
            bool own = true;
            for (int frame = 0; frame < 20; ++frame) {
                const float floor = 5.5F - frame * .05F;
                sides.beginFrame(dancer);
                own = own && std::abs(sides.hold("walker", floor, true, over, dancer, "walker") - floor) <= scene::OverlapSides::margin * 1.01F;
            }
            check(own, "a walker over a standing dancer is drawn at its floor point's depth in every frame");
            check(refused(sides, "walker") == 0 && conflicts(sides, "walker") == 0, "a walker passing a standing dancer does not refuse a side or conflict");
        }

        // A walker is drawn behind a standing dancer of the kolo, at the back
        // of the ring, when the act changes, and the standing body of the tram
        // arrives while the dancer is still fading out. Standing drawings take
        // the floor points' side, so in every frame after the body arrives,
        // the walker is drawn at its floor point's depth in front of the body,
        // even though it was drawn behind the dancer before.
        {
            scene::OverlapSides sides;
            const QRect overlapping(0, 0, 40, 40);
            float drawn = 6.5F;
            bool inFront = true;
            for (int frame = 0; frame < 30; ++frame) {
                std::vector<scene::Sprite> before{actor("walker", drawn, overlapping, true)};
                if (frame < 20) before.push_back(actor("kolo.dancer", 6.F, overlapping, true));
                if (frame >= 10) before.push_back(actor("tram.body", 4.146F, QRect(-200, 0, 400, 40), true));
                sides.beginFrame(before);
                const float floor = std::max(3.775F, 6.5F - frame * .25F);
                drawn = sides.hold("walker", floor, true, over, before, "walker");
                if (frame >= 10) inFront = inFront && drawn < 4.146F;
            }
            check(inFront, "a walker in front of the standing tram body stays in front of it");
        }

        // A walker is held behind a set piece that does not stand (the city
        // behind the tram) while its floor point moves to the front. Then the
        // standing body of the tram arrives between the walker's floor point
        // and the city. OverlapSides gives the floor points' order precedence
        // over any hold, so the walker gives up its side of the set piece
        // once, is drawn in front of both, and from then on holds its new
        // side, in front of the set piece.
        {
            scene::OverlapSides sides;
            const QRect overlapping(0, 0, 40, 40);
            float drawn = 9;
            for (int frame = 0; frame < 40; ++frame) {
                std::vector<scene::Sprite> before{actor("walker", drawn, overlapping, true), actor("city", 8.25F, QRect(-400, 0, 800, 40))};
                if (frame >= 30) before.push_back(actor("tram.body", 4.146F, QRect(-200, 0, 400, 40), true));
                sides.beginFrame(before);
                drawn = sides.hold("walker", std::max(3.775F, 9.F - frame * .25F), true, over, before, "walker");
                if (frame == 29) check(drawn > 8.25F, "the walker is held behind the city while its floor point walks to the front");
            }
            check(drawn < 4.146F, "the floor order of the walker and the tram body is kept before the hold of the city");
            check(conflicts(sides, "walker") == 1 && gaveUp(sides, "walker") == QStringList{QStringLiteral("city")},
                  "the walker gives up its side of the city once");
        }

        // A walker over a ground actor, such as the rails, is drawn at its own
        // depth: the ground lies under every standing drawing, so hold()
        // leaves ground actors out and does not hold a side of them.
        {
            scene::OverlapSides sides;
            scene::Sprite rails = actor("rails", cubeViewDistance, QRect(0, 0, 400, 40));
            rails.ground = true;
            sides.beginFrame({rails});
            check(sides.hold("walker", 3.775F, true, over, {rails}, "walker") == 3.775F, "a walker over the rails is drawn at its own depth");
            check(report(sides, "walker").value(QStringLiteral("holds")).toArray().isEmpty(), "a walker does not keep a side of a ground actor");
        }

        // Two walkers passing each other take the floor points' side in every
        // frame. Each is drawn at its own depth (within `margin` of the
        // other's depth while the two floor points are level), and
        // OverlapSides does not record a held side between them.
        {
            scene::OverlapSides sides;
            const QRect overlapping(0, 0, 40, 40);
            float a = 5, b = 6;
            bool own = true;
            for (int frame = 0; frame < 20; ++frame) {
                const std::vector<scene::Sprite> before{actor("A", a, overlapping, true), actor("B", b, overlapping, true)};
                const float floorA = 5 + frame * .1F, floorB = 6 - frame * .1F;
                sides.beginFrame(before);
                a = sides.hold("A", floorA, true, over, before, "A");
                b = sides.hold("B", floorB, true, over, before, "B");
                own = own && a == floorA && std::abs(b - floorB) <= scene::OverlapSides::margin * 1.01F;
            }
            check(own, "two walkers passing each other are drawn at their floor points' depths");
            check(sides.pairs_.empty(), "two walkers do not hold a side between them");
        }

        // Two drones (fellows) overlap each other and the same two dancers
        // while their floor points cross. In each frame the test passes them
        // through hold() in the same order, as an owner does, with the actors'
        // depths of the frame before. The drone in front stays in front, both
        // stay between the dancers, and neither jumps: each is drawn at its
        // own depth, clamped to its bounds.
        {
            scene::OverlapSides sides;
            const QRect overlapping(0, 0, 40, 40);
            float a = 5, b = 7;
            bool order = true, between = true, smooth = true;
            for (int frame = 0; frame < 60; ++frame) {
                const float ownA = 5 + frame * .05F, ownB = 7 - frame * .05F;
                const std::vector<scene::Sprite> before{actor("dancer.front", 4, overlapping), actor("dancer.back", 8, overlapping),
                                                        actor("A", a, overlapping), actor("B", b, overlapping)};
                sides.beginFrame(before);
                const float nextA = sides.hold("A", ownA, false, over, before, "A"), nextB = sides.hold("B", ownB, false, over, before, "B");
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

        // Two dancers circle past each other while a drone overlaps both, as
        // EagleRed does in the kolo. The drone starts behind dancer.1, the
        // dancer in front, and in front of dancer.2. Its floor point asks for
        // the front, so it is soon drawn at the bound just behind dancer.1. As
        // the dancers' depths cross, the drone's two sides conflict. The drone
        // keeps its side of dancer.1, because that side leaves it nearest to
        // its depth in the frame before. It gives up its side of dancer.2 and
        // passes dancer.2 once, without a jump.
        {
            scene::OverlapSides sides;
            const QRect overlapping(0, 0, 40, 40);
            float drawn = 5.5F, largest = 0;
            bool behindFront = true;
            for (int frame = 0; frame < 60; ++frame) {
                const float front = 5 + frame * .02F, back = 6 - frame * .02F;
                const std::vector<scene::Sprite> before{actor("dancer.1", front, overlapping, true), actor("dancer.2", back, overlapping, true),
                                                        actor("P", drawn, overlapping)};
                sides.beginFrame(before);
                // Its floor point moves toward the front by 0.05 a frame until
                // it reaches depth 4.
                const float next = sides.hold("P", std::max(4.F, 5.5F - frame * .05F), false, over, before, "P");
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

        // A dancer that comes nearer pushes one drone in front of another. A
        // is in front of B, B is in front of C, and C holds its side in front
        // of a dancer that comes nearer than A. C keeps its side of the dancer
        // and gives up its side of B; from then on C is drawn in front of B
        // and holds that side. When C then widens to overlap A as well, C is
        // already in front of A, so every side agrees with the depths of the
        // three drones (C, A, B from the front). The drones stay at the same
        // depths in every frame, and their conflict counts do not grow.
        {
            scene::OverlapSides sides;
            // A and B overlap side by side, and C starts apart from them, on
            // the same rectangle as the dancer.
            const QRect dancerAt(300, 0, 40, 40);
            std::map<QString, float> at{{"A", 5}, {"B", 6}, {"C", 7}};
            std::map<QString, QRect> where{{"A", QRect(0, 0, 40, 40)}, {"B", QRect(30, 0, 40, 40)}, {"C", dancerAt}};
            const auto step = [&](float dancer, bool dancerThere, float ownC) {
                std::vector<scene::Sprite> before;
                for (const auto& [name, depth] : at) before.push_back(actor(name.toLatin1().constData(), depth, where[name]));
                if (dancerThere) before.push_back(actor("dancer", dancer, dancerAt));
                sides.beginFrame(before);
                at["A"] = sides.hold("A", 5, false, where["A"], before, "A");
                at["B"] = sides.hold("B", 6, false, where["B"], before, "B");
                at["C"] = sides.hold("C", ownC, false, where["C"], before, "C");
            };
            // A and B overlap, with A in front. C, apart from them, overlaps a
            // dancer behind it.
            step(9, true, 7);
            step(9, true, 7);
            // C widens to overlap B as well, behind B, but not A.
            where["C"] = QRect(60, 0, 280, 40);
            step(9, true, 7);
            // C's floor point moves to the front (depth 3), and the hold
            // between B and C keeps C behind B. The dancer comes nearer than
            // A, and C stays in front of the dancer. A hold of an act's actor
            // takes precedence over a hold of a fellow, so C keeps its side of
            // the dancer and gives up its side of B.
            for (float dancer = 9; dancer > 4; dancer -= .25F) step(dancer, true, 3);
            check(at["C"] < at["A"], "a fellow keeps its side of a dancer and lets the side it held of a fellow give way");
            // C now widens to overlap A as well, in front of A, and the dancer
            // leaves.
            where["C"] = QRect(0, 0, 340, 40);
            step(4, false, 3);
            std::vector<std::map<QString, float>> frames;
            const int conflictsBefore = conflicts(sides, "C");
            for (int frame = 0; frame < 10; ++frame) { step(4, false, 3); frames.push_back(at); }
            bool same = true;
            for (const auto& frame : frames) same = same && frame == frames.front();
            check(same, "fellows whose sides agree stay where they are in every frame");
            check(at["C"] < at["A"] && at["A"] < at["B"], "a side given up becomes the side the fellow is drawn on");
            check(at["C"] == 3, "a fellow in front of the others is drawn at its own depth");
            check(conflicts(sides, "A") == 0 && conflicts(sides, "B") == 0 && conflicts(sides, "C") == conflictsBefore,
                  "after a side is given up, the fellows' sides agree and do not conflict");
        }

        // The sides held between three drones form a cycle: A is in front of
        // B, B in front of C, and C in front of A. The drones go through
        // hold() in the order A, B, C. The three sides contradict each other,
        // so the cycle cannot be kept. It resolves in the first frame and the
        // same way in every frame after it: A and B keep their sides, and C,
        // last in the frame, keeps the side that leaves it at its depth in the
        // frame before (behind B), gives up its side of A, and from then on is
        // drawn behind A.
        {
            scene::OverlapSides sides;
            const QRect overlapping(0, 0, 40, 40);
            std::map<QString, float> at{{"A", 5}, {"B", 6}, {"C", 7}};
            const auto step = [&] {
                std::vector<scene::Sprite> before;
                for (const auto& [name, depth] : at) before.push_back(actor(name.toLatin1().constData(), depth, overlapping));
                sides.beginFrame(before);
                for (const auto& name : {QStringLiteral("A"), QStringLiteral("B"), QStringLiteral("C")})
                    at[name] = sides.hold(name, name == QLatin1String("A") ? 5 : name == QLatin1String("B") ? 6 : 7, false, over, before, name);
            };
            step();
            step();
            // The test reverses the side held between A and C, so that C is to
            // stay in front of A.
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

        // The rule checks its outcome in every frame drawn (watch). The cases
        // below build each frame drawn from the depths returned by hold(), as
        // the scene records them: each drawing with its own bounds, and
        // Sprite::bounds rounded out with two pixels more.
        const auto drawing = [](const char* name, float depth, QRectF bounds, bool stands = false) {
            scene::Sprite sprite;
            sprite.name = QString::fromLatin1(name);
            sprite.depth = depth;
            sprite.bounds = bounds.toAlignedRect().adjusted(-2, -2, 2, 2);
            sprite.stands = stands;
            auto recording = std::make_shared<scene::detail::Recording>();
            recording->bounds = bounds;
            sprite.drawing = std::move(recording);
            return sprite;
        };
        const auto count = [&](const scene::OverlapSides& sides, const char* performer, const char* key) {
            return report(sides, performer).value(QString::fromLatin1(key)).toInt();
        };

        // A drone passes over a hanging ball and leaves it on the other side,
        // as EagleRed passes the disco ball. Over the ball it holds the front
        // for two frames. In the next frame its drawing ends 2.5 pixels short
        // of the ball's drawing, half a pixel short of the ball's
        // Sprite::bounds, so it is beside the ball and takes the side of its
        // floor point, behind. The two Sprite::bounds still overlap by two
        // pixels in that frame. It then comes back over the ball behind it
        // and holds that side. The drone was drawn over the ball on one side
        // in every frame, so the pairs are compared and none changed sides.
        {
            scene::OverlapSides sides;
            const QRectF ballAt(10, 10, 40, 40), clear(-32.5, 0, 40, 40);
            std::vector<scene::Sprite> drawn{drawing("ball", 5, ballAt)};
            const auto frame = [&](float floor, const QRectF& at) {
                sides.beginFrame(drawn);
                const float depth = sides.hold("drone", floor, false, at, drawn, "drone");
                drawn = {drawing("ball", 5, ballAt), drawing("drone", depth, at)};
                return depth;
            };
            check(frame(4, over) < 5 && frame(6, over) < 5, "over the ball the drone holds the front");
            check(frame(6, clear) > 5, "beside the ball the drone takes its floor point's side");
            check(drawn[1].bounds.intersects(drawn[0].bounds) && !drawn[1].drawing->bounds.intersects(drawn[0].drawing->bounds),
                  "there the Sprite::bounds overlap and the drawings do not");
            check(frame(6, over) > 5 && frame(4, over) > 5, "back over the ball the drone holds the side behind it");
            sides.beginFrame(drawn);
            check(count(sides, "drone", "comparedOver") == 2 && count(sides, "drone", "swappedOver") == 0,
                  "a drone that changes sides beside an actor is drawn on one side while over it");

            // The owner then draws the drone in front of the ball, against
            // the side it holds, while the two still overlap.
            sides.hold("drone", 4, false, over, drawn, "drone");
            drawn = {drawing("ball", 5, ballAt), drawing("drone", 4, over)};
            sides.beginFrame(drawn);
            const auto swap = report(sides, "drone").value(QStringLiteral("lastSwappedOver")).toObject();
            check(count(sides, "drone", "swappedOver") == 1 && swap.value(QStringLiteral("actor")).toString() == QStringLiteral("ball")
                      && swap.value(QStringLiteral("from")).toString() == QStringLiteral("behind")
                      && swap.value(QStringLiteral("to")).toString() == QStringLiteral("front"),
                  "a change of side over an actor is counted, with the actor and the sides");
        }

        // A drone over two dancers that circle past each other gives up its
        // side of one of them once (as in the case above with dancer.1 and
        // dancer.2). hold() gives the side up against the dancers' depths of
        // the frame before, and the drone is drawn past that dancer one frame
        // later, while the two are drawn over each other. That change of side
        // is not counted.
        {
            scene::OverlapSides sides;
            const QRectF overlapping(0, 0, 40, 40);
            std::vector<scene::Sprite> drawn{drawing("dancer.1", 5, overlapping, true), drawing("dancer.2", 6, overlapping, true)};
            for (int frame = 1; frame < 60; ++frame) {
                sides.beginFrame(drawn);
                const float depth = sides.hold("P", std::max(4.F, 5.5F - frame * .05F), false, over, drawn, "P");
                drawn = {drawing("dancer.1", 5 + frame * .02F, overlapping, true), drawing("dancer.2", 6 - frame * .02F, overlapping, true),
                         drawing("P", depth, over)};
            }
            sides.beginFrame(drawn);
            check(conflicts(sides, "P") == 1 && count(sides, "P", "comparedOver") > 0 && count(sides, "P", "swappedOver") == 0,
                  "a side given up in a conflict is not counted as a change of side");
        }
    }

    if (failures) return 1;
    std::puts("scene changes over time: every check passed");
    return 0;
}
