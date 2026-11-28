#pragma once

#include "agent/module_registry.h"
#include "demo/cube_step_abi.h"

#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>

#include <dlfcn.h>
#include <memory>

// The patch.load command passes in the currently selected registry. Loading
// a record does not need a CubePatches object or access to the entry that
// CubePatches binds.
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

// A command layer over patch.load. Its owner is the application adapter that
// is in the same image as the code that publishes the migrated registry. Until
// a candidate registry is selected, the layer hands every request on to the
// patch.load command below it.
class CubePatchLoadLayer final {
public:
    CubePatchLoadLayer() = default;
    CubePatchLoadLayer(const CubePatchLoadLayer&) = delete;
    CubePatchLoadLayer& operator=(const CubePatchLoadLayer&) = delete;

    [[nodiscard]] bool install(const RuntimeAgentHost& host)
    {
        if (m_layer || host.struct_size < offsetof(RuntimeAgentHost, command_continue) + sizeof(host.command_continue)
            || !host.command_install || !host.command_remove || !host.command_answer || !host.command_continue
            || !host.emit_event_json) return false;
        if (host.command_install(host.agent_context, "patch.load", nullptr, &load, this, &m_layer)) return false;
        m_host = host;
        m_host.invocation_context = nullptr;
        return true;
    }

    [[nodiscard]] bool remove()
    {
        if (!m_layer) return true;
        if (runtime_agent::ModuleRegistry::historicalSelection()
            || m_host.command_remove(m_host.agent_context, m_layer)) return false;
        m_layer = 0;
        return true;
    }

private:
    static void load(void* opaque, void* request, const char* parameters)
    {
        auto& self = *static_cast<CubePatchLoadLayer*>(opaque);
        auto* registry = runtime_agent::ModuleRegistry::historicalSelection();
        if (!registry) {
            self.m_host.command_continue(request, nullptr);
            return;
        }
        // The candidate registry refuses every borrow during validation, so
        // loadCubeEntryPatch returns an error there before it admits or loads
        // a module.
        const auto params = QJsonDocument::fromJson(parameters).object();
        QString error;
        const auto result = loadCubeEntryPatch(*registry, params.value(QStringLiteral("path")).toString(), error);
        if (result.isEmpty()) {
            self.m_host.command_answer(request, nullptr, "load_failed", error.toUtf8().constData());
            return;
        }
        const auto json = QJsonDocument(result).toJson(QJsonDocument::Compact);
        self.m_host.emit_event_json(self.m_host.agent_context, "patch.loaded", json.constData());
        self.m_host.command_answer(request, json.constData(), nullptr, nullptr);
    }

    // The command layer holds a pointer to this object until remove() takes
    // the layer away. remove() refuses while historicalSelection() returns a
    // registry, so once a registry is published, this object must stay alive
    // as long as that registry is selected.
    RuntimeAgentHost m_host{};
    std::uint64_t m_layer = 0;
};
