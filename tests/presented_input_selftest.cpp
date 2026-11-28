#include "agent/presented_input.h"

#include <cstdlib>

namespace {
void check(bool ok) { if (!ok) std::abort(); }
}

int main()
{
    qtra::PresentedInput h;
    using Outcome = qtra::PresentedInput::Outcome;
    h.submitted(1, 10, 100);
    h.presented(1, 12);
    h.submitted(2, 20, 200);
    check(h.at(19).intent == 100 && h.at(21).outcome == Outcome::pending);
    h.presented(2, 24);
    check(h.at(21).intent == 100 && h.at(24).outcome == Outcome::unknown && h.at(25).intent == 200);
    h.submitted(3, 27, 300);
    check(h.at(28).outcome == Outcome::pending);
    h.discarded(3);
    check(h.at(28).intent == 200);

    // The frame presented last counts as shown, even when its presentation
    // feedback arrives before the feedback of an earlier frame. Two frames
    // presented in the same millisecond with different intents make the
    // outcome unknown.
    h.submitted(4, 29, 400);
    h.submitted(5, 30, 500);
    h.presented(5, 35);
    h.presented(4, 34);
    check(h.at(36).intent == 500);
    h.submitted(6, 31, 600);
    h.presented(6, 35);
    check(h.at(36).outcome == Outcome::unknown);
}
