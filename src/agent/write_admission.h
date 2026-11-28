#pragma once

// The record of what admitted a write into a live function's entry, kept with
// the gateway installed by the write.
//
// The record is called an admission and not an authorization because it
// states that a write was admitted, in the past, on stated grounds. It does
// not say that anything may be written now, and holding it does not make the
// entry safe to write at this instant.
//
// The record describes what was true at the moment of the write. The patch
// manager keeps it with the installed gateway and reports it in the entry's
// status (installedUnder in patch.entries), and the code does not read it
// again to decide a later question. The patch manager checks only that the
// record is complete (attributable, below) and does not judge its grounds:
// whether a write may happen is decided by the layer that read the evidence,
// and the patch manager does not have that evidence.

#include <string>
#include <utility>

namespace runtime_agent {

// The claim that made the write safe. The bases are separate claims, and a
// record that said only "authorized" would not tell a reader which one was
// made.
enum class WriteAdmissionBasis {
    // The threads that could reach the target were not running: the process
    // was patched before its threads started, or the only thread that reaches
    // the target is the one doing the writing, and that thread is between
    // requests.
    AlreadyQuiescent,

    // The build's coverage manifest records that every caller of the target
    // runs on the patching thread, and the record is strong enough to replace
    // stopping the threads: the patching thread wrote the entry between two
    // requests.
    RequestBoundary,

    // Threads arriving at the entry spun there while every other thread was
    // shown to be outside the bytes written (spin_drain.h). This basis does
    // not depend on a claim about the threads that reach the target.
    Drained,
};

[[nodiscard]] const char* describe(WriteAdmissionBasis basis) noexcept;

// The constructor requires the basis, the provider, the target and the detail,
// so a record cannot be partly stated, and a default value is not used in
// place of evidence that was not supplied. Only the build id may be left
// empty, for a basis that did not come from a build's decision. A test builds
// a record directly; a real record means something because of where it is
// built: in the layer that read the evidence, after the evidence allowed the
// write.
//
// The basis has no default value, because each basis is a substantive claim.
// AlreadyQuiescent claims that the threads that could reach the target were
// not running. That statement is as strong as the claims of the other bases,
// and it does not mean that the state of the threads is unknown. A default
// value that meant one of the bases would record a claim that the caller did
// not make.
//
// The class is copyable so that it can be reported, and its members can only
// be read, because the grounds of a write must not change after the write has
// happened.
class LiveTextWriteAdmission {
public:
    LiveTextWriteAdmission(const WriteAdmissionBasis basis,
                           std::string provider,
                           std::string target,
                           std::string detail,
                           std::string buildId = {})
        : m_basis(basis)
        , m_provider(std::move(provider))
        , m_target(std::move(target))
        , m_detail(std::move(detail))
        , m_buildId(std::move(buildId))
    {
    }

    [[nodiscard]] WriteAdmissionBasis basis() const noexcept { return m_basis; }

    // The name of the quiescer that was used (Quiescer::name).
    [[nodiscard]] const std::string& provider() const noexcept { return m_provider; }

    // The function that was patched and the build id of its binary, so that a
    // record read later can be attributed without asking anything that may have
    // changed since. The build id may be empty when the basis did not come from
    // a build's decision.
    [[nodiscard]] const std::string& target() const noexcept { return m_target; }
    [[nodiscard]] const std::string& buildId() const noexcept { return m_buildId; }

    // A sentence describing the evidence of the basis, for reports.
    [[nodiscard]] const std::string& detail() const noexcept { return m_detail; }

private:
    WriteAdmissionBasis m_basis;
    std::string m_provider;
    std::string m_target;
    std::string m_detail;
    std::string m_buildId;
};

// Returns whether the record says enough to attribute a write to it, and
// otherwise sets error to what is missing.
//
// The function is declared beside the fields it checks, so the rule and the
// data stay together, and every caller that installs a gateway asks the same
// function. It checks that the record is complete and does not judge the
// record's claims: whether the grounds were good is a question for the layer
// that read the evidence, and the patch manager does not have the evidence to
// weigh them again.
//
// Every basis requires the provider, the detail and the target: a record
// without them would say that a write was admitted by an unknown provider, on
// unstated grounds, at an unknown place. RequestBoundary also requires the
// build id, because it is a claim made by one build about one function, and a
// reader cannot evaluate the claim without knowing which build made it.
// AlreadyQuiescent and Drained do not require a build id, because no manifest
// is involved in either of them.
[[nodiscard]] bool attributable(const LiveTextWriteAdmission& admission, std::string& error);

} // namespace runtime_agent
