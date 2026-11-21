#pragma once

// How a loaded module was let in, in one place: the three fields module.list
// and snippet.load report, and where a host whose module record cannot hold
// them keeps them.
//
// A host with the module check keeps the verdict in its record of the module
// (ModuleRegistry::LoadedModule), and its describe writes it with insert().
// A host built before that check keeps it in its stash, one entry per module,
// under stashKey(): the patch-service module (patch_bind_bridge.cpp) writes
// the entry when its check decides, and the admission-report module
// (modules/admission_report.cpp) reads it and adds the fields to module.list.
// The entry's bytes are those of fields(). The entries are in memory only: a
// handle names a module loaded into this process, and a host started again
// loads its modules anew and gets new verdicts. A host with the check does
// not write them.
//
// Qt Core only and inline, so a module for an older host includes it.

#include <QByteArray>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>
#include <QStringList>

namespace runtime_agent {

// "interface" when the module's interface record agreed with the host's,
// "accepted" when it agreed except for headers the load accepted, and for a
// module without a record: "unchecked" when the host loaded it without a
// comparison, "stamp" when a host built before records compared its build id
// with its own.
struct ModuleAdmission {
    QString by;
    int compared = 0;
    QStringList accepted;
};

namespace module_admission {

// The descriptor name of the patch-service module, whose check writes the
// stash entries of an older host (patch_bind_bridge.cpp uses it as its name).
inline constexpr const char* checkModuleName = "general patch_bind bridge";

inline const QString admittedBy = QStringLiteral("admittedBy");
inline const QString headersCompared = QStringLiteral("interfaceHeadersCompared");
inline const QString acceptedHeaders = QStringLiteral("acceptedHeaders");

// The stash key of a module's verdict: checkModule is the descriptor name of
// the module whose check decided (the stash keeps an entry for the name that
// wrote it), handle the module's handle as module.list writes it.
inline QString stashKey(const QString& checkModule, const QString& handle)
{
    return QStringLiteral("%1/admission/%2").arg(checkModule, handle);
}

inline QJsonObject fields(const ModuleAdmission& admission)
{
    return QJsonObject{{admittedBy, admission.by},
                       {headersCompared, admission.compared},
                       {acceptedHeaders, QJsonArray::fromStringList(admission.accepted)}};
}

// Adds the three fields to a module.list or snippet.load entry.
inline void insert(QJsonObject& entry, const ModuleAdmission& admission)
{
    const QJsonObject written = fields(admission);
    for (auto it = written.begin(); it != written.end(); ++it) {
        entry.insert(it.key(), it.value());
    }
}

// A stash entry's bytes, and the verdict back from them; false for bytes that
// are not such an entry.
inline QByteArray entryBytes(const ModuleAdmission& admission)
{
    return QJsonDocument(fields(admission)).toJson(QJsonDocument::Compact);
}

inline bool fromEntry(const QByteArray& bytes, ModuleAdmission& admission)
{
    const QJsonObject object = QJsonDocument::fromJson(bytes).object();
    if (!object.value(admittedBy).isString() || object.value(admittedBy).toString().isEmpty()) {
        return false;
    }
    admission.by = object.value(admittedBy).toString();
    admission.compared = object.value(headersCompared).toInt();
    admission.accepted.clear();
    for (const QJsonValue& header : object.value(acceptedHeaders).toArray()) {
        admission.accepted.append(header.toString());
    }
    return true;
}

// Whether an entry already reports how its module was let in.
inline bool reported(const QJsonObject& entry)
{
    return entry.contains(admittedBy);
}

} // namespace module_admission
} // namespace runtime_agent
