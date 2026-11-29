#pragma once

#include "agent/module_registry.h"
#include "demo/cube_step_abi.h"

#include <QFileInfo>
#include <QJsonObject>

#include <dlfcn.h>
#include <memory>

// The patch.load command passes in the module registry. Loading a record does
// not need a CubePatches object or access to the entry bound by CubePatches.
inline QJsonObject loadCubeEntryPatch(runtime_agent::ModuleRegistry& registry,
                                      const QString& path, QString& error)
{
    using LoadedModule = runtime_agent::ModuleRegistry::LoadedModule;
    const auto borrow = registry.borrow();
    if (!borrow) {
        error = QStringLiteral("the module registry is waiting to migrate its records");
        return {};
    }
    const auto describe = [](const LoadedModule& record) {
        return QJsonObject{{QStringLiteral("moduleId"), QString::number(record.id)},
                           {QStringLiteral("name"), record.name},
                           {QStringLiteral("path"), record.path}};
    };
    runtime_agent::ModuleRegistry::Admission admission;
    void* handle = registry.open(path, error, {}, &admission);
    if (handle == nullptr) {
        return {};
    }
    if (LoadedModule* existing = registry.moduleForHandle(handle); existing != nullptr) {
        runtime_agent::ModuleRegistry::closeUnadopted(handle);
        if (existing->kind == QLatin1String("cubePatch")) {
            return describe(*existing);
        }
        error = QStringLiteral(
                    "this loaded object is already registered as module %1 of kind %2")
                    .arg(QString::number(existing->id), existing->kind);
        return {};
    }

    ::dlerror();
    auto init = reinterpret_cast<CubeStepPatchInit>(::dlsym(handle, "cube_step_patch_init"));
    if (init == nullptr) {
        error = QStringLiteral("cube patch init symbol not found");
        runtime_agent::ModuleRegistry::closeUnadopted(handle);
        return {};
    }

    const CubeStepPatch* descriptor = init();
    if (descriptor == nullptr
        || descriptor->abi_version != CUBE_STEP_ABI
        || descriptor->struct_size < sizeof(CubeStepPatch)
        || descriptor->step == nullptr) {
        error = QStringLiteral("invalid CubeStepPatch descriptor");
        runtime_agent::ModuleRegistry::closeUnadopted(handle);
        return {};
    }

    auto module = std::make_unique<LoadedModule>();
    module->id = registry.allocateId();
    module->path = QFileInfo(path).absoluteFilePath();
    module->name = QString::fromUtf8(descriptor->name_utf8 != nullptr
                                         ? descriptor->name_utf8
                                         : "unnamed cube patch");
    module->kind = QStringLiteral("cubePatch");
    module->handle = handle;
    module->descriptor = descriptor;
    module->admittedBy = admission.by;
    module->interfaceCompared = admission.compared;
    module->acceptedHeaders = admission.accepted;
    return describe(*registry.adopt(std::move(module)));
}
