#pragma once

#include "agent/shared_object.h"

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QSet>

namespace runtime_agent {

// The caller supplies the installed mark's writer from the typed stash owner.
template<class InstalledWriter>
QJsonArray moduleListWithShares(const QJsonArray& modules, InstalledWriter installedWriter)
{
    // The shared objects each module joins, from the core's index of joins
    // (include/agent/shared_object.h), so the cost is the number of joins.
    // The rule is equality of one identity per object name: a name joined at
    // two identities is split. A join whose identity was never written is
    // reported as a module built without the record step, and a join held by
    // a generation that another generation of its name has replaced as the
    // installed one (its "<name>/installed" mark, include/agent/module_handover.h)
    // is a fault of that module, whose keeper outlived its release; neither
    // counts towards a split.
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
    // A successor still calls the resident implementation for unchanged state.
    // Its joins have the resident file's path. Attribute them to the installed
    // owner, while keeping the physical file visible as runtimePath.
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
                                            "shares the object with no other module"));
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
