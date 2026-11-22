// Checks the scene's fade level (scene::Fade::Level and Fade::Wait in
// include/demo/scene.h): it moves at the fade's pace towards shown or hidden
// from where it stands, and it reports itself moving until it has reached its
// end and in the step that reaches it, also in a step with no time elapsed,
// as the first step after a frame clock starts, so a caller that stops
// stepping when nothing moves does not stop a level before it has begun.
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

    if (failures) return 1;
    std::puts("scene fade level: every check passed");
    return 0;
}
