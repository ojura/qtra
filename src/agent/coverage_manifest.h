#pragma once

// Reads back at run time the build's verdict on replacing a function.
//
// Whether replacing a function reaches every call can be determined while the
// program is compiled, and the optimized binary does not contain the
// information needed for it. The build writes its verdict for each function
// into a coverage manifest. The functions here read the manifest and refuse
// to act on a verdict about a different build.
//
// The check compares build ids. A manifest that records a build id other than
// that of the object containing the target describes some other binary, and
// its verdict does not apply to the offsets and entries in this one.

#include <QHash>
#include <QJsonObject>
#include <QString>

namespace runtime_agent {

struct CoverageDecision {
    // Whether this verdict is about this build and this function. False when
    // the manifest is missing or unreadable, or records a different build id
    // or a different target. It is kept apart from allow because
    // authorizesLiveTextWrite refuses when it is false, regardless of
    // acceptIncompleteCoverage: the build then did not record a verdict about
    // the entry that is about to be written.
    bool describesThisTarget = false;

    // "complete", "incomplete" or "unknown", as the build found it. Empty when
    // the manifest is missing or unreadable or does not report on the target;
    // present() tells that case apart from the three answers.
    QString coverage;

    // True when the verdict is about this build and this function and the
    // coverage is complete, so the replacement may be selected without the
    // caller accepting incomplete coverage.
    bool allow = false;

    // The reason for the answer, written so that a caller can act on it.
    QString reason;

    // Whether the recorded claim about the threads that reach the target is
    // strong enough for the entry to be written at a request boundary, without
    // stopping or draining the other threads. A claim that was only observed
    // is not: one thread seen arriving does not exclude another.
    bool authorizesRequestBoundary = false;
    QString domainStrength;

    // The target and the build id as recorded in the manifest, and the
    // manifest's report for the target, kept for reporting.
    QString target;
    QString manifestBuildId;
    QJsonObject report;

    [[nodiscard]] bool present() const noexcept { return !coverage.isEmpty(); }
};

// Reads one target's report from a manifest and checks that the manifest
// describes the object that contains the target. A manifest covers one
// object, the host's executable or a loaded module, and has the form
// {"buildId": ..., "targets": {key: report}}. The key is the target's symbol
// name, or "<name>@0x<offset>" for a local function found in .symtab
// (PatchService::coverageFor). PatchService finds the manifest of the object
// that contains the target by that object's build id.
//
// The answer is a refusal whenever the reading does not establish complete
// coverage: when the manifest is missing or unreadable, records a different
// build id, does not report on the target, or reports a coverage other than
// complete. A missing report is a refusal because the build did not analyse
// the function then, and the manifest exists so that a function not analysed
// by the build is not treated as safe to replace.
[[nodiscard]] CoverageDecision readCoverageManifest(const QString& manifestPath,
                                                    const QString& objectBuildId,
                                                    const QString& target);

// The path of the manifest for one build id: a file named after the build id
// in a folder beside the running executable. The folder's name is
// RUNTIME_AGENT_COVERAGE_FOLDER, defined once in CMakeLists.txt, and the build
// writes the manifests into that folder. A rebuild writes a new file and
// leaves the older files in place, so a running process can still read the
// manifest of its own build.
//
// The path is computed here and is not taken from a request. A client that
// could choose the path could write a manifest with this build id, complete
// coverage and a declared caller domain, and so decide the verdict itself.
[[nodiscard]] QString coverageManifestPath(const QString& buildId);

// The build's verdict answers two questions, one for each function below. A
// caller asks the question that applies to its next step: selecting a
// replacement, or writing an entry's bytes.

// Whether this replacement may be selected to run in place of the function.
//
// The question is coverage: whether replacing the function reaches every
// call. acceptIncompleteCoverage accepts a replacement that some callers may
// not reach, and that is all the flag means. A manifest that is missing,
// describes another build or does not report on this target leaves the
// coverage unknown, so some callers may be missed in that case too, and the
// flag accepts it as well; the verdict of another build is not used. The
// question applies to every way of selecting a replacement, because a
// replacement that misses callers misses them however it was selected.
[[nodiscard]] bool admitsReplacementEffect(const CoverageDecision& decision,
                                           bool acceptIncompleteCoverage,
                                           QString& error);

// Whether the target's entry bytes may be written at a request boundary,
// without stopping or draining any thread.
//
// The answer comes from the recorded claim about the threads that reach the
// function: when that claim shows that every caller runs on the patching
// thread, the entry can be written without stopping the other threads. The
// check first requires that the verdict describes this build and this
// function (describesThisTarget), because a manifest about another build or
// another function describes a different entry. acceptIncompleteCoverage does
// not change this answer, because it accepts a different risk: a replacement
// that misses callers gives a wrong result, while writing the entry under a
// thread that is executing it can make that thread run a mix of old and new
// instructions. When the answer is no, PatchService writes the entry by
// spin-and-drain (EntryWrite in patch_service.cpp).
//
// PatchService asks this question when it installs or removes a gateway, when
// it answers patch.check, and when it installs a trap; for a trap, the answer
// says whether the manifest shows every caller on the binding thread
// (trap_gateway.h). Once a gateway exists, choosing what runs is one aligned
// store into its slot: every call reads the old destination or the new one,
// both stay valid because the host does not unload modules, and the target's
// bytes stay as they are. A store that freed a generation's code or state
// would need its own proof that every call has left that code, and that is a
// different question.
[[nodiscard]] bool authorizesLiveTextWrite(const CoverageDecision& decision,
                                           QString& error);

// For each target, the last verdict that described the running binary, kept
// for the life of the process.
//
// A verdict about a binary stays true when the manifest file it came from is
// replaced or removed. After the tree is rebuilt while the process runs, the
// manifest found may describe a different binary, and refusing because of it
// would let an unrelated build withdraw the verdict recorded by this binary's
// own build.
//
// It is kept for the life of the process, as PatchRegistry is, because a
// gateway outlives the module that installed it. A later module that asks
// about the same target has to find the verdict that admitted the first
// install; without it, after a rebuild, a bind through the running gateway
// would be refused.
//
// A write's admission record (LiveTextWriteAdmission, write_admission.h) is a
// different record with a different purpose. This verdict is looked up again
// on every request and decides what may run. An admission record is written
// once, records what admitted one write, and is not read to decide a later
// question.
class CoverageEvidence final {
public:
    // The single instance in the process, allocated once and never deleted.
    [[nodiscard]] static CoverageEvidence& instance();

    // Drops the verdict held for one target.
    //
    // Only tests call it, to start from an empty state. The agent does not: a
    // held verdict is replaced only by a reading that describes the same
    // binary. Dropping it would let the next reading of a replaced file
    // decide, and the verdict is held to prevent exactly that.
    void forget(const QString& target);

    // Records a new reading and returns the verdict that now applies to this
    // target.
    //
    // A reading that describes this build and this function replaces the held
    // verdict, whether it allows or refuses. It comes from an analysis of the
    // same binary, so it can withdraw a verdict as well as grant one. A
    // reading that describes another build or another target, or found no
    // manifest, leaves the held verdict in place and returns it; for a target
    // without a held verdict, it returns the reading itself.
    [[nodiscard]] CoverageDecision refresh(const QString& target,
                                           const CoverageDecision& reading);

private:
    QHash<QString, CoverageDecision> m_held;
};

} // namespace runtime_agent
