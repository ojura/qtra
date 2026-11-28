// The build's coverage decision answers two questions.
//
// Whether this replacement may be the function that runs is a question of
// coverage, and acceptIncompleteCoverage accepts a replacement that some
// callers do not reach. Whether the entry's bytes may be rewritten while the
// process runs depends on the recorded claim about the threads that reach the
// function, and the code does not offer a flag that overrides a refusal of the
// write. Both questions are refused first when the manifest is about another
// build or another function, and the flag does not override that refusal
// either.
//
// The two answers can differ: a manifest with complete coverage and a domain
// that was only observed admits the replacement and refuses the write.
//
// These cases read manifests written into a temporary directory, so they do
// not touch a build artifact, and a test process that is killed leaves the
// build as it was. Neither function needs more than the file, so both are
// separate from PatchService.

#include "agent/coverage_manifest.h"

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

#include <cstdio>

namespace {

int failures = 0;

void check(const bool condition, const char* what)
{
    if (!condition) {
        std::printf("  FAIL %s\n", what);
        ++failures;
        return;
    }
    std::printf("  ok   %s\n", what);
}

const QString kBuildId = QStringLiteral("abcdef0123456789");
const QString kTarget = QStringLiteral("cube_step_builtin");

// Return a manifest that would be admitted; each case spoils one field of it.
QJsonObject admissible()
{
    QJsonObject domain;
    domain.insert(QStringLiteral("strength"), QStringLiteral("declared"));
    domain.insert(QStringLiteral("authorizesRequestBoundary"), true);

    QJsonObject report;
    report.insert(QStringLiteral("buildId"), kBuildId);
    report.insert(QStringLiteral("target"), kTarget);
    report.insert(QStringLiteral("coverage"), QStringLiteral("complete"));
    report.insert(QStringLiteral("callerExecutionDomain"), domain);
    return report;
}

QString write(const QDir& directory, const QString& name, const QJsonObject& report)
{
    const QString path = directory.filePath(name);
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        std::printf("  FAIL could not write %s\n", qPrintable(path));
        ++failures;
        return path;
    }
    // A manifest holds one report per target, under the build id described by
    // the reports.
    QJsonObject targets;
    QJsonObject entry = report;
    const QString target = entry.value(QStringLiteral("target")).toString();
    entry.remove(QStringLiteral("buildId"));
    targets.insert(target, entry);
    const QJsonObject manifest{
        {QStringLiteral("buildId"), report.value(QStringLiteral("buildId"))},
        {QStringLiteral("targets"), targets},
    };
    file.write(QJsonDocument(manifest).toJson());
    return path;
}

// The answers to both questions for one manifest. The coverage question is
// asked twice, without and with acceptIncompleteCoverage.
struct Answer {
    bool effect = false;
    bool effectAccepting = false;
    bool write = false;
    QString effectError;
    QString effectAcceptingError;
    QString writeError;
};

Answer ask(const QString& manifestPath)
{
    const runtime_agent::CoverageDecision decision =
        runtime_agent::readCoverageManifest(manifestPath, kBuildId, kTarget);
    Answer answer;
    answer.effect =
        runtime_agent::admitsReplacementEffect(decision, false, answer.effectError);
    answer.effectAccepting =
        runtime_agent::admitsReplacementEffect(decision, true, answer.effectAcceptingError);
    answer.write = runtime_agent::authorizesLiveTextWrite(decision, answer.writeError);
    return answer;
}

QJsonObject withDomain(QJsonObject report, const QString& strength, const bool authorizes)
{
    QJsonObject domain;
    domain.insert(QStringLiteral("strength"), strength);
    domain.insert(QStringLiteral("authorizesRequestBoundary"), authorizes);
    report.insert(QStringLiteral("callerExecutionDomain"), domain);
    return report;
}

QJsonObject withCoverage(QJsonObject report, const QString& coverage)
{
    report.insert(QStringLiteral("coverage"), coverage);
    return report;
}

} // namespace

int main()
{
    QTemporaryDir temporary;
    if (!temporary.isValid()) {
        std::printf("could not make a temporary directory\n");
        return 1;
    }
    const QDir directory(temporary.path());

    std::printf("a manifest that answers every question\n");
    {
        const Answer answer = ask(write(directory, QStringLiteral("good.json"), admissible()));
        check(answer.effect, "the replacement is admitted without the flag");
        check(answer.effectAccepting, "and with it");
        check(answer.write, "and the entry may be written");
    }

    std::printf("a missing manifest\n");
    {
        const Answer answer = ask(directory.filePath(QStringLiteral("absent.json")));
        check(!answer.effect, "a replacement is not admitted without the flag");
        check(answer.effectAccepting,
              "accepting incomplete coverage admits it, because a missing record counts as "
              "unknown coverage");
        check(!answer.write, "and a write at a request boundary is not authorized");
        check(answer.effectError.contains(QStringLiteral("no coverage manifest")),
              "and it says that the build did not record the decision");
    }

    std::printf("a manifest that is not readable as JSON\n");
    {
        const QString path = directory.filePath(QStringLiteral("torn.json"));
        QFile file(path);
        check(file.open(QIODevice::WriteOnly), "wrote a torn file");
        file.write("{ this is not json");
        file.close();
        const Answer answer = ask(path);
        check(!answer.effect, "a replacement is not admitted without the flag");
        check(answer.effectAccepting, "accepting incomplete coverage admits it");
        check(!answer.write, "and a write at a request boundary is not authorized");
    }

    std::printf("a manifest about another build\n");
    {
        QJsonObject report = admissible();
        report.insert(QStringLiteral("buildId"), QStringLiteral("0000000000000000"));
        const Answer answer = ask(write(directory, QStringLiteral("other-build.json"), report));
        check(!answer.effect, "a replacement is not admitted without the flag");
        check(answer.effectAccepting,
              "accepting incomplete coverage admits it, without using the other build's "
              "verdict");
        check(!answer.write, "and a write at a request boundary is not authorized");
        check(answer.effectError.contains(QStringLiteral("different binary"))
                  && answer.writeError.contains(QStringLiteral("different binary")),
              "and both say whose verdict it is");
    }

    std::printf("a manifest about another function\n");
    {
        QJsonObject report = admissible();
        report.insert(QStringLiteral("target"), QStringLiteral("some_other_function"));
        const Answer answer = ask(write(directory, QStringLiteral("other-target.json"), report));
        check(!answer.effect, "a replacement is not admitted without the flag");
        check(answer.effectAccepting, "accepting incomplete coverage admits it");
        check(!answer.write, "and a write at a request boundary is not authorized");
        check(answer.effectError.contains(QStringLiteral("does not mention")),
              "and it says that the manifest does not mention this target");
    }

    std::printf("a domain claim that was only observed, with coverage complete\n");
    {
        const QJsonObject report = withDomain(admissible(), QStringLiteral("observed"), false);
        const Answer answer = ask(write(directory, QStringLiteral("observed.json"), report));
        check(!answer.write, "the entry may not be written");
        check(answer.writeError.contains(QStringLiteral("which threads reach this function")),
              "and it says which question failed");
        // Coverage is complete, so the replacement itself is admissible. On a
        // process whose gateway is already installed, choosing the replacement
        // does not write any bytes, so this answer is the only one that
        // matters there.
        check(answer.effect, "and the replacement is still admitted");
    }

    // Both questions fail, each for its own reason. The flag overrides the
    // coverage refusal and does not override the write refusal, and that is
    // the difference between the two questions.
    std::printf("an unauthorized domain and incomplete coverage together\n");
    {
        const QJsonObject report = withCoverage(
            withDomain(admissible(), QStringLiteral("observed"), false),
            QStringLiteral("incomplete"));
        const Answer answer =
            ask(write(directory, QStringLiteral("observed-incomplete.json"), report));
        check(!answer.write, "the entry may not be written");
        check(answer.writeError.contains(QStringLiteral("which threads reach this function")),
              "and the refusal concerns the domain, not the coverage");
        check(!answer.effect, "the replacement is refused without the flag");
        check(answer.effectAccepting, "and the flag accepts the coverage; that is its only meaning");
    }

    std::printf("incomplete coverage, the one case the flag covers\n");
    {
        const QJsonObject report = withCoverage(admissible(), QStringLiteral("incomplete"));
        const Answer answer = ask(write(directory, QStringLiteral("incomplete.json"), report));
        check(!answer.effect, "the replacement is refused without the flag");
        check(answer.effectError.contains(QStringLiteral("coverage is incomplete")),
              "and it says what is missing");
        check(answer.effectAccepting, "admitted with it");
        check(answer.write, "and coverage never decided whether the entry may be written");
    }

    std::printf("coverage the build could not decide\n");
    {
        const QJsonObject report = withCoverage(admissible(), QStringLiteral("unknown"));
        const Answer answer = ask(write(directory, QStringLiteral("unknown.json"), report));
        check(!answer.effect, "the replacement is refused without the flag");
        check(answer.effectAccepting, "admitted with it, the same as incomplete");
    }

    // CoverageEvidence answers a later request once a manifest has been read.
    // These cases also write into the temporary directory, so they do not
    // touch a build artifact, and a killed test process leaves the build as it
    // was.
    std::printf("evidence held for a target, refreshed by readings about it\n");
    {
        runtime_agent::CoverageEvidence& evidence = runtime_agent::CoverageEvidence::instance();
        evidence.forget(kTarget);

        const auto read = [&](const QString& path) {
            return runtime_agent::readCoverageManifest(path, kBuildId, kTarget);
        };

        const runtime_agent::CoverageDecision good =
            evidence.refresh(kTarget, read(write(directory, QStringLiteral("held.json"),
                                                 admissible())));
        check(good.allow, "a reading about this build is the one that applies");

        // A rebuild leaves a manifest that describes some other binary. That
        // manifest is about another binary, so the verdict held for this one
        // stays.
        QJsonObject elsewhere = admissible();
        elsewhere.insert(QStringLiteral("buildId"), QStringLiteral("0000000000000000"));
        const runtime_agent::CoverageDecision afterRebuild =
            evidence.refresh(kTarget, read(write(directory, QStringLiteral("rebuilt.json"),
                                                 elsewhere)));
        check(afterRebuild.allow, "a manifest about another build does not revoke it");

        const runtime_agent::CoverageDecision afterMissing =
            evidence.refresh(kTarget, read(directory.filePath(QStringLiteral("gone.json"))));
        check(afterMissing.allow, "and neither does a missing one");

        // A rerun of the analysis against this build is new evidence about the
        // same binary, and it replaces the held verdict in either direction.
        const runtime_agent::CoverageDecision withdrawn =
            evidence.refresh(kTarget, read(write(directory, QStringLiteral("withdrawn.json"),
                                                 withCoverage(admissible(),
                                                              QStringLiteral("incomplete")))));
        check(!withdrawn.allow, "a rerun about this build can withdraw its verdict");

        const runtime_agent::CoverageDecision restored =
            evidence.refresh(kTarget, read(write(directory, QStringLiteral("restored.json"),
                                                 admissible())));
        check(restored.allow, "and can put it back");

        // Held per target, so one function's verdict is not another's.
        const runtime_agent::CoverageDecision other = evidence.refresh(
            QStringLiteral("some_other_function"),
            read(directory.filePath(QStringLiteral("gone.json"))));
        check(!other.allow, "another target's record does not apply to this one");

        evidence.forget(kTarget);
    }

    std::printf("%s\n", failures == 0 ? "all admission checks passed"
                                      : "admission checks failed");
    return failures == 0 ? 0 : 1;
}
