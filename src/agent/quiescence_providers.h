#pragma once

// Quiescers for the simple answers to "is it safe to write this entry now": the
// caller's assertion that the threads which could reach the target are not
// running, a check that the process has one thread, and a refusal.
//
// The caller that arranges the patch chooses which quiescer applies and passes
// exactly one to the patch manager. A manager that tried several in turn would
// make the failures and the side effects of each attempt harder to account
// for.

#include "agent/quiescence.h"

#include <cstddef>
#include <memory>
#include <optional>
#include <string>

namespace runtime_agent {

// The number of threads this process has now, counted in /proc/self/task, or
// nullopt when that directory cannot be read.
//
// A failure is nullopt and not zero: a live process always has at least one
// thread, so a zero count would put an error into a field meant for an answer,
// and every caller would have to know that.
//
// The count is a snapshot and not a proof. A count of one shows that the
// caller was the only thread when the count was read, and so the only thread
// that could be inside the function. A larger count leaves the question open,
// because the other threads may never call the function.
[[nodiscard]] std::optional<std::size_t> observedThreadCount();

// AlreadyQuiescent takes the caller's assertion that the threads which could
// reach the target are not running.
//
// It is meant for a process patched before the threads that would call the
// target exist, and for a test whose only thread is the one patching. Its
// lease does not restore anything, because acquire does not stop any thread.
// acquire does not check the assertion either, so a caller that uses this
// quiescer without knowing the assertion to be true records "already-quiescent"
// as the reason the write was safe, and the host has not verified it.
class AlreadyQuiescent final : public Quiescer {
public:
    [[nodiscard]] std::unique_ptr<QuiescenceLease> acquire(const WriteRegion& region,
                                                           std::string& error) override;
    [[nodiscard]] const char* name() const noexcept override { return "already-quiescent"; }
};

// SingleThreadQuiescer checks the same claim: acquire succeeds only when the
// calling thread is the only thread of this process.
class SingleThreadQuiescer final : public Quiescer {
public:
    [[nodiscard]] std::unique_ptr<QuiescenceLease> acquire(const WriteRegion& region,
                                                           std::string& error) override;
    [[nodiscard]] const char* name() const noexcept override { return "single-thread"; }
};

// RefusingQuiescer refuses every write and says why.
//
// It is meant for a process with threads that are not accounted for by any of
// the caller's other quiescers. The refusal is the useful answer: the
// alternative is writing several bytes into code another thread may be
// executing, and the caller can act on a refusal by installing before the
// threads start.
class RefusingQuiescer final : public Quiescer {
public:
    [[nodiscard]] std::unique_ptr<QuiescenceLease> acquire(const WriteRegion& region,
                                                           std::string& error) override;
    [[nodiscard]] const char* name() const noexcept override { return "refusing"; }
};

} // namespace runtime_agent
