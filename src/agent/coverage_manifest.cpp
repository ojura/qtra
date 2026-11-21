#include "agent/coverage_manifest.h"

// The folder beside the executable that holds its coverage manifests. Its one
// statement is RUNTIME_AGENT_COVERAGE_FOLDER in CMakeLists.txt, which passes it
// to this file; a build that compiles it without that definition is refused
// here, not given a second copy of the name.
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
            "no coverage manifest at %1, so nothing recorded whether replacing this "
            "function reaches every call. Build with PATCH_READY=ON, which keeps the "
            "split debug information and clone dumps that decision needs")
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

    // One report per target the build analysed, under the build id they all
    // describe.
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

    // Identity first. A verdict about another build describes another binary's
    // entries and offsets, and agreeing with it would be worse than having none.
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
            ? QStringLiteral("the coverage manifest for build %1 records nothing about %2, so "
                             "nothing established whether replacing it reaches every call")
                  .arg(decision.manifestBuildId, target)
            : QStringLiteral("the coverage manifest decided about %1, and this is a request "
                             "about %2")
                  .arg(decision.target, target);
        return decision;
    }

    // Past this point the verdict is about this binary and this function, so
    // what it says about them can be read.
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
        error = QStringLiteral("%1. Accept incomplete coverage to proceed anyway, which "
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

    // The write happens because this thread is the only one that reaches the
    // target, and that claim comes from the manifest. A claim that was only
    // observed does not support it: having seen one thread arrive says nothing
    // about one that arrives under a condition nobody exercised.
    if (!decision.authorizesRequestBoundary) {
        error = QStringLiteral(
            "the recorded claim about which threads reach this function is %1, which "
            "does not support writing its entry while the process runs. Only a proved "
            "or declared claim does")
            .arg(decision.domainStrength.isEmpty() ? QStringLiteral("absent")
                                                   : decision.domainStrength);
        return false;
    }
    return true;
}

QString coverageManifestPath(const QString& buildId)
{
    // The running executable's own directory, which /proc names even after a
    // rebuild has replaced the file, followed by " (deleted)".
    QString executable = QFile::symLinkTarget(QStringLiteral("/proc/self/exe"));
    executable.remove(QRegularExpression(QStringLiteral(" \\(deleted\\)$")));
    return QStringLiteral("%1/%2/%3.json")
        .arg(QFileInfo(executable).absolutePath(),
             QStringLiteral(RUNTIME_AGENT_COVERAGE_FOLDER), buildId);
}

CoverageEvidence& CoverageEvidence::instance()
{
    // Never destroyed, like the registry that owns patched entries, and for the
    // same reason: what it describes outlives everything that asks about it.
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
