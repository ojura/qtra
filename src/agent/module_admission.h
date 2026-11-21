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
// The entry's bytes are those of fields() and the path of the file the
// verdict was decided for (entryBytes). The entries are in memory only: a
// handle names a module loaded into this process, and a host started again
// loads its modules anew and gets new verdicts. A host with the check does
// not write them.
//
// An entry outlives its handle: the loader can give a closed module's handle
// to another file (the host closes a module it did not adopt, in
// ModuleRegistry::closeUnadopted), and the entry stays. Dropping it there
// would take a redirect of closeUnadopted, which the planner refuses in build
// 1b010c0c (code -1, a relative branch in its opening bytes;
// /tmp/patch-service/live/candidates-exported-*.json), until the relocator
// rewrites relative branches. The path in the entry is what tells a reader
// that the module holding the handle now is another file (notFor).
//
// Qt Core only and inline, so a module for an older host includes it.

#include "agent/agent_abi.h"

#include <QByteArray>
#include <QHash>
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

// The field of a stash entry that holds the path of the file the verdict was
// decided for: the module's absolute path, as module.list writes it.
inline const QString decidedFor = QStringLiteral("path");

// A stash entry's bytes: the verdict and the path it was decided for.
inline QByteArray entryBytes(const ModuleAdmission& admission, const QString& path)
{
    QJsonObject entry = fields(admission);
    entry.insert(decidedFor, path);
    return QJsonDocument(entry).toJson(QJsonDocument::Compact);
}

// The verdict and path back from an entry's bytes; false for bytes that are
// not such an entry. The path is empty for an entry written by a generation
// of the patch-service module that recorded none (7c20411 and before), which
// is not an entry of this form: notFor refuses it, and only the one-off
// conversion in patch_bind_bridge.cpp's admitLoadedModules reads it.
inline bool fromEntry(const QByteArray& bytes, ModuleAdmission& admission, QString& path)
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
    path = object.value(decidedFor).toString();
    return true;
}

// What reading a handle's entry found.
enum class EntryRead { absent, notAVerdict, read };

// Who wrote each stash entry, as the host stamps it: the writer's module id
// and descriptor name by key, from one stash_list (hosts from 7141818 on list
// both). The name is what the host compares to decide who may overwrite an
// entry, so an admission entry whose writer's name is not checkModuleName is
// one the check cannot write.
struct EntryWriter {
    QString moduleId;
    QString moduleName;
};

inline QHash<QString, EntryWriter> entryWriters(const RuntimeAgentHost& host)
{
    QHash<QString, EntryWriter> writers;
    const std::int64_t size = host.stash_list(host.agent_context, nullptr, 0);
    if (size <= 0) {
        return writers;
    }
    QByteArray listing(static_cast<qsizetype>(size), Qt::Uninitialized);
    host.stash_list(host.agent_context, listing.data(), size);
    for (const QJsonValue& value : QJsonDocument::fromJson(listing).array()) {
        const QJsonObject entry = value.toObject();
        writers.insert(entry.value(QStringLiteral("key")).toString(),
                       {entry.value(QStringLiteral("moduleId")).toString(),
                        entry.value(QStringLiteral("moduleName")).toString()});
    }
    return writers;
}

// The entry the stash holds for a handle under the patch-service module's
// name, read through a module's host struct (which may be a copy made at an
// install, for reads outside an invocation).
inline EntryRead readEntry(const RuntimeAgentHost& host, const QString& handle, ModuleAdmission& admission,
                           QString& path)
{
    const QByteArray key = stashKey(QString::fromLatin1(checkModuleName), handle).toUtf8();
    const std::int64_t size = host.stash_get(host.agent_context, key.constData(), nullptr, 0);
    if (size <= 0) {
        return EntryRead::absent;
    }
    QByteArray bytes(static_cast<qsizetype>(size), Qt::Uninitialized);
    host.stash_get(host.agent_context, key.constData(), bytes.data(), size);
    return fromEntry(bytes, admission, path) ? EntryRead::read : EntryRead::notAVerdict;
}

// Why an entry decided for entryPath is not the verdict of the module that
// module.list lists with that handle at listedPath, or empty when it is.
inline QString notFor(const QString& handle, const QString& entryPath, const QString& listedPath)
{
    if (entryPath.isEmpty()) {
        return QStringLiteral("the admission entry for handle %1 was written without the file it was decided "
                              "for, by a generation of the patch-service module before 0f2686d; a later "
                              "generation completes it at its install while that one is installed below")
            .arg(handle);
    }
    if (entryPath == listedPath) {
        return {};
    }
    return QStringLiteral("the admission entry for handle %1 was decided for %2, and the module with that "
                          "handle now is %3: the loader gave the handle to another file after the first was "
                          "closed")
        .arg(handle, entryPath, listedPath);
}

// Whether an entry already reports how its module was let in.
inline bool reported(const QJsonObject& entry)
{
    return entry.contains(admittedBy);
}

} // namespace module_admission
} // namespace runtime_agent
