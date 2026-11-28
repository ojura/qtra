#pragma once

// How a loaded module was admitted, in one place: the three fields reported by
// module.list and snippet.load. The host keeps the verdict in its record of the
// module (ModuleRegistry::LoadedModule), and ModuleRegistry::describe and the
// answer of snippet.load write it with insert().

#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>

namespace runtime_agent {

// "interface" when the module's interface record agreed with the host's,
// "accepted" when it agreed except for headers accepted by the load, and
// "unchecked" when the host loaded a module without a comparison, because the
// load request asked for that.
struct ModuleAdmission {
    QString by;
    int compared = 0;
    QStringList accepted;
};

namespace module_admission {

inline const QString admittedBy = QStringLiteral("admittedBy");
inline const QString headersCompared = QStringLiteral("interfaceHeadersCompared");
inline const QString acceptedHeaders = QStringLiteral("acceptedHeaders");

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

} // namespace module_admission
} // namespace runtime_agent
