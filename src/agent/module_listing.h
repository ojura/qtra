#pragma once

#include "agent/shared_object.h"

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QSet>

namespace runtime_agent {

// installedWriter(name) returns the id of the module that wrote the installed
// mark of the descriptor name `name`, as recorded in the host's stash, or
// std::nullopt when the stash does not contain that mark.
template<class InstalledWriter>
QJsonArray moduleListWithShares(const QJsonArray& modules, InstalledWriter installedWriter)
{
    // The joins of each module are read from the core's index of joins
    // (include/agent/shared_object.h), so the cost grows with the number of
    // joins. Every object name must be joined at one identity: a name joined
    // at two identities is split. A join whose identity was never written is
    // reported as a module built without the record step. A join held by a
    // generation that was replaced as the installed generation of its name
    // (by the "<name>/installed" mark, include/agent/module_handover.h) is
    // reported as a fault of that module, because its keeper outlived its
    // release. Neither kind of join counts towards a split.
    const QList<qtra::Join> joins = qtra::joins();
    if (joins.isEmpty()) return modules;
    const auto superseded = [&](const QJsonObject& module) {
        const auto writer = installedWriter(module.value(QStringLiteral("name")).toString());
        return writer && QString::number(*writer) != module.value(QStringLiteral("id")).toString();
    };
    const auto unrecorded = [](const qtra::Join& join) {
        return join.identity.startsWith(QLatin1String(qtra::unrecordedPrefix));
    };
    QHash<QString, QJsonObject> byPath;
    for (const QJsonValue& value : modules) {
        const QJsonObject module = value.toObject();
        byPath.insert(module.value(QStringLiteral("path")).toString(), module);
    }
    // A generation that took over a runtime (snippet.replace) still calls the
    // code in the runtime's file for the state that did not change, so the
    // runtime's joins have that file's path. They are attributed to the
    // installed generation, and module.list still shows that file as
    // runtimePath.
    for (const QJsonValue& value : modules) {
        const auto module = value.toObject();
        const auto runtime = module.value(QStringLiteral("runtimePath")).toString();
        if (!runtime.isEmpty() && !superseded(module)) byPath.insert(runtime, module);
    }
    QHash<QString, QSet<QString>> identities;
    for (const qtra::Join& join : joins) {
        const auto module = byPath.constFind(join.path);
        if (!unrecorded(join) && module != byPath.constEnd() && !superseded(*module))
            identities[join.object].insert(join.identity);
    }
    QJsonArray result;
    for (const QJsonValue& value : modules) {
        QJsonObject module = value.toObject();
        const bool replaced = superseded(module);
        QJsonArray shares;
        for (const qtra::Join& join : joins) {
            if (byPath.value(join.path).value(QStringLiteral("id")) != module.value(QStringLiteral("id"))) continue;
            QJsonObject share{{QStringLiteral("object"), join.object}, {QStringLiteral("identity"), join.identity},
                              {QStringLiteral("split"), !unrecorded(join) && !replaced
                                                            && identities.value(join.object).size() > 1}};
            if (unrecorded(join))
                share.insert(QStringLiteral("problem"),
                             QStringLiteral("built without the step that writes the interface record, so it "
                                            "does not share the object with another module"));
            else if (replaced)
                share.insert(QStringLiteral("problem"),
                             QStringLiteral("another generation of this module is installed, and this one still "
                                            "holds its join: its keeper outlived its release"));
            shares.append(share);
        }
        if (!shares.isEmpty()) module.insert(QStringLiteral("shares"), shares);
        result.append(module);
    }
    return result;
}

} // namespace runtime_agent
