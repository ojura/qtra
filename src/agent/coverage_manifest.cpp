#include "agent/coverage_manifest.h"

// The name of the folder beside the executable that holds its coverage
// manifests is defined once, as RUNTIME_AGENT_COVERAGE_FOLDER in
// CMakeLists.txt, and CMakeLists.txt passes it to this file. Compiling this
// file without that definition fails here, and the file does not keep a
// fallback copy of the name.
#ifndef RUNTIME_AGENT_COVERAGE_FOLDER
#error "RUNTIME_AGENT_COVERAGE_FOLDER is set by CMakeLists.txt for this file"
#endif

#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QJsonArray>
#include <QJsonDocument>
#include <QStringList>

namespace runtime_agent {

CoverageDecision readCoverageManifest(const QString& manifestPath,
                                      const QString& objectBuildId,
                                      const QString& target)
{
    CoverageDecision decision;

    QFile file(manifestPath);
    if (!file.exists() || !file.open(QIODevice::ReadOnly)) {
        decision.reason = QStringLiteral(
            "there is no coverage manifest at %1, so the build did not record whether replacing this "
            "function reaches every call. Build with PATCH_READY=ON: it keeps the "
            "split debug information and the clone dumps needed for that decision")
            .arg(manifestPath);
        return decision;
    }

    QJsonParseError parse{};
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parse);
    if (parse.error != QJsonParseError::NoError || !document.isObject()) {
        decision.reason = QStringLiteral("the coverage manifest at %1 could not be read: %2")
                              .arg(manifestPath, parse.errorString());
        return decision;
    }

    // The manifest holds one report for each target analysed by the build,
    // and one build id for all of them. The build id is copied into the
    // target's report.
    const QJsonObject manifest = document.object();
    const QJsonObject targets = manifest.value(QStringLiteral("targets")).toObject();
    QJsonObject report = targets.value(target).toObject();
    report.insert(QStringLiteral("buildId"), manifest.value(QStringLiteral("buildId")));
    if (!targets.contains(target)) {
        report.insert(QStringLiteral("target"), QJsonValue());
    } else if (!report.contains(QStringLiteral("target"))) {
        report.insert(QStringLiteral("target"), target);
    }
    decision.report = report;
    decision.coverage = report.value(QStringLiteral("coverage")).toString();
    decision.target = report.value(QStringLiteral("target")).toString();
    decision.manifestBuildId = report.value(QStringLiteral("buildId")).toString();

    // The build id is checked first. A verdict about another build describes
    // the entries and offsets of another binary, and acting on it would be
    // worse than refusing for lack of a verdict.
    if (decision.manifestBuildId.isEmpty() || objectBuildId.isEmpty()
        || decision.manifestBuildId != objectBuildId) {
        decision.allow = false;
        decision.reason = QStringLiteral(
            "the coverage manifest describes build %1 and the object the target is in is "
            "build %2, so its verdict is about a different binary")
            .arg(decision.manifestBuildId.isEmpty() ? QStringLiteral("(none)")
                                                    : decision.manifestBuildId,
                 objectBuildId.isEmpty() ? QStringLiteral("(none)") : objectBuildId);
        return decision;
    }

    if (decision.target != target) {
        decision.allow = false;
        decision.reason = decision.target.isEmpty()
            ? QStringLiteral("the coverage manifest for build %1 does not mention %2, so it is not "
                             "established whether replacing it reaches every call")
                  .arg(decision.manifestBuildId, target)
            : QStringLiteral("the coverage manifest decided about %1, and this is a request "
                             "about %2")
                  .arg(decision.target, target);
        return decision;
    }

    // From here on the verdict is about this binary and this function, so its
    // fields apply to them.
    decision.describesThisTarget = true;

    const QJsonObject domain =
        report.value(QStringLiteral("callerExecutionDomain")).toObject();
    decision.domainStrength = domain.value(QStringLiteral("strength")).toString();
    decision.authorizesRequestBoundary =
        domain.value(QStringLiteral("authorizesRequestBoundary")).toBool(false);

    if (decision.coverage != QStringLiteral("complete")) {
        decision.allow = false;
        const QJsonArray unknown = report.value(QStringLiteral("unknown")).toArray();
        QStringList names;
        for (const QJsonValue& value : unknown) {
            names.append(value.toString());
        }
        decision.reason = QStringLiteral("coverage is %1").arg(decision.coverage);
        if (!names.isEmpty()) {
            decision.reason += QStringLiteral(", unanswered: %1").arg(names.join(", "));
        }
        const QJsonArray skipped = report.value(QStringLiteral("skipped")).toArray();
        if (!skipped.isEmpty()) {
            decision.reason += QStringLiteral(
                ". %1 copy or copies of this function would keep running the original")
                .arg(skipped.size());
        }
        return decision;
    }

    decision.allow = true;
    decision.reason = QStringLiteral("coverage is complete for %1 in build %2")
                          .arg(decision.target, decision.manifestBuildId);
    return decision;
}

bool admitsReplacementEffect(const CoverageDecision& decision,
                             const bool acceptIncompleteCoverage,
                             QString& error)
{
    if (!decision.allow) {
        if (acceptIncompleteCoverage) {
            return true;
        }
        error = QStringLiteral("%1. Accepting incomplete coverage proceeds anyway and "
                               "installs a replacement that may not reach every caller")
                    .arg(decision.reason);
        return false;
    }
    return true;
}

bool authorizesLiveTextWrite(const CoverageDecision& decision, QString& error)
{
    if (!decision.describesThisTarget) {
        error = decision.reason;
        return false;
    }

    // A write at a request boundary relies on the manifest's claim that the
    // patching thread is the only thread that reaches the target. A claim
    // that was only observed does not support the write: a run that saw one
    // thread arrive does not show which threads arrive under conditions that
    // the run did not exercise.
    if (!decision.authorizesRequestBoundary) {
        error = QStringLiteral(
            "the recorded claim about which threads reach this function is %1, and that "
            "claim does not support writing its entry while the process runs. Only a proved "
            "or declared claim does")
            .arg(decision.domainStrength.isEmpty() ? QStringLiteral("absent")
                                                   : decision.domainStrength);
        return false;
    }
    return true;
}

QString coverageManifestPath(const QString& buildId)
{
    // /proc/self/exe still links to the running executable's path after a
    // rebuild has replaced the file, and then appends " (deleted)" to it. The
    // suffix is removed to get the executable's directory.
    QString executable = QFile::symLinkTarget(QStringLiteral("/proc/self/exe"));
    executable.remove(QRegularExpression(QStringLiteral(" \\(deleted\\)$")));
    return QStringLiteral("%1/%2/%3.json")
        .arg(QFileInfo(executable).absolutePath(),
             QStringLiteral(RUNTIME_AGENT_COVERAGE_FOLDER), buildId);
}

CoverageEvidence& CoverageEvidence::instance()
{
    // Never deleted, like PatchRegistry: the gateways described by the held
    // verdicts stay in place until the process ends, so the verdicts have to
    // stay available to every later request.
    static CoverageEvidence* const evidence = new CoverageEvidence();
    return *evidence;
}

void CoverageEvidence::forget(const QString& target)
{
    m_held.remove(target);
}

CoverageDecision CoverageEvidence::refresh(const QString& target, const CoverageDecision& reading)
{
    if (reading.describesThisTarget) {
        m_held.insert(target, reading);
        return reading;
    }
    const auto held = m_held.constFind(target);
    return held != m_held.constEnd() ? *held : reading;
}

} // namespace runtime_agent
