#pragma once

#include <algorithm>
#include <cstdint>
#include <deque>
#include <unordered_map>

namespace qtra {

// Associate an input with the state presented when it arrived. The window
// supplies timestamps from one clock, in milliseconds. Identical timestamps
// are ambiguous because input timestamps do not distinguish order within a
// millisecond. A submitted frame is not a presentation until feedback says so.
class PresentedInput final {
public:
    using Id = std::uint64_t;
    using Milliseconds = std::uint64_t;
    enum class Outcome { resolved, pending, unknown };
    struct Result { Outcome outcome; Id intent = 0; };

    void submitted(Id frame, Milliseconds at, Id intent)
    {
        pending_.emplace(frame, State{at, intent});
    }

    void presented(Id frame, Milliseconds at)
    {
        auto submission = pending_.extract(frame);
        if (submission.empty()) return;
        const State shown{at, submission.mapped().intent};
        auto position = std::upper_bound(shown_.begin(), shown_.end(), at,
                                         [](Milliseconds t, const State& s) { return t < s.at; });
        shown_.insert(position, shown);
        if (shown_.size() > 128) shown_.pop_front();
    }

    void discarded(Id frame) { pending_.erase(frame); }

    [[nodiscard]] Result at(Milliseconds press) const
    {
        for (const auto& [frame, state] : pending_) {
            (void)frame;
            if (state.at <= press) return {Outcome::pending};
        }
        const auto after = std::lower_bound(shown_.begin(), shown_.end(), press,
                                           [](const State& s, Milliseconds t) { return s.at < t; });
        if (after == shown_.begin() || (after != shown_.end() && after->at == press)) return {Outcome::unknown};
        const auto& shown = *(after - 1);
        // Feedback for distinct states may land in the same millisecond.
        // Do not guess their order when this is the last timestamp at press.
        for (auto at = after - 1; at != shown_.begin() && (at - 1)->at == shown.at; --at)
            if ((at - 1)->intent != shown.intent) return {Outcome::unknown};
        return {Outcome::resolved, shown.intent};
    }

private:
    struct State { Milliseconds at; Id intent; };
    std::unordered_map<Id, State> pending_;
    std::deque<State> shown_;
};

} // namespace qtra
