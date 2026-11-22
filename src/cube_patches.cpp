#include "cube_patches.h"

#include "agent/address_text.h"
#include "agent/patch_area.h"
#include "agent/patch_registry.h"
#include "agent/patch_service.h"
#include "cube_widget.h"
#include "demo/cube_step_abi.h"

#include <QFileInfo>

#include <dlfcn.h>

namespace {

void* stepEntry()
{
    return reinterpret_cast<void*>(&cube_step_builtin);
}

} // namespace

CubePatches::CubePatches(CubeWidget* cube)
    : m_cube(cube)
    , m_registry(runtime_agent::ModuleRegistry::instance())
    , m_patches(runtime_agent::PatchRegistry::instance().forEntry(stepEntry()))
{
    runtime_agent::PatchService::instance().setObserver([this](void* entry) {
        if (entry == stepEntry()) {
            refreshLabel();
        }
    });
}

CubePatches::~CubePatches()
{
    runtime_agent::PatchService::instance().setObserver({});
    QString ignored;
    (void)resetActivePatch(ignored);
    // Modules are never closed: snippets may have installed callbacks whose
    // machine code and static storage live in them.
}

QJsonObject CubePatches::loadEntryPatch(const QString& path, QString& error)
{
    auto& registry = runtime_agent::ModuleRegistry::selected(m_registry);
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

void CubePatches::refreshLabel()
{
    if (m_cube == nullptr) {
        return;
    }
    // From one snapshot, so the state and the owner come from one instant.
    const runtime_agent::PatchStatus patch = m_patches.status();
    QString label = QStringLiteral("builtin");
    if (patch.state == runtime_agent::PatchState::GatewayReplacement) {
        auto& registry = runtime_agent::ModuleRegistry::selected(m_registry);
        const auto borrow = registry.borrow();
        const LoadedModule* owner = borrow ? registry.module(patch.selectedOwner) : nullptr;
        label = owner != nullptr
            ? QStringLiteral("entry: %1").arg(owner->name)
            : QStringLiteral("entry: binding %1").arg(patch.selectedBinding);
    }
    m_cube->setActivePatchLabel(label);
    m_cube->update();
}

QJsonObject CubePatches::coverage()
{
    const runtime_agent::CoverageDecision decision =
        runtime_agent::PatchService::instance().coverageFor(stepEntry());
    return QJsonObject{
        {QStringLiteral("coverage"), decision.present() ? QJsonValue(decision.coverage)
                                                        : QJsonValue()},
        {QStringLiteral("allow"), decision.allow},
        {QStringLiteral("reason"), decision.reason},
        {QStringLiteral("manifestBuildId"), decision.manifestBuildId.isEmpty()
            ? QJsonValue() : QJsonValue(decision.manifestBuildId)},
    };
}

bool CubePatches::activateEntryPatch(const quint64 id,
                                     const bool acceptIncompleteCoverage,
                                     QString& error)
{
    auto& registry = runtime_agent::ModuleRegistry::selected(m_registry);
    const auto borrow = registry.borrow();
    if (!borrow) {
        error = QStringLiteral("the module registry is waiting to migrate its records");
        return false;
    }
    LoadedModule* loaded = registry.module(id);
    if (loaded == nullptr || loaded->kind != QLatin1String("cubePatch")
        || loaded->descriptor == nullptr) {
        error = QStringLiteral("module %1 is not a cube patch").arg(id);
        return false;
    }
    void* const replacement = reinterpret_cast<void*>(
        static_cast<const CubeStepPatch*>(loaded->descriptor)->step);

    std::vector<runtime_agent::PatchBinding> bound;
    std::size_t failed = 0;
    const std::int32_t code = runtime_agent::PatchService::instance().bind(
        {runtime_agent::PatchRequest{stepEntry(), replacement}}, id, acceptIncompleteCoverage,
        bound, failed, error);
    if (code != RUNTIME_AGENT_PATCH_OK) {
        return false;
    }

    // The old binding goes only once the new one is selected, so a switch does
    // not pass through the built-in step.
    if (m_entryBinding != 0) {
        QString releaseError;
        if (runtime_agent::PatchService::instance().unbind({m_entryBinding}, m_activeEntryModule,
                                                           releaseError)
            != RUNTIME_AGENT_PATCH_OK) {
            QString undoError;
            (void)runtime_agent::PatchService::instance().unbind({bound.front().id}, id,
                                                                 undoError);
            error = releaseError;
            return false;
        }
    }
    m_entryBinding = bound.front().id;
    m_activeEntryModule = id;
    refreshLabel();
    return true;
}

bool CubePatches::rollback(QString& error)
{
    return resetActivePatch(error);
}

QJsonObject CubePatches::patchStatus()
{
    const runtime_agent::PatchStatus patch = m_patches.status();
    const bool replacing = m_patches.replacementSelected();
    const quint64 moduleId = replacing ? patch.selectedOwner : 0;

    QJsonObject result{
        {QStringLiteral("mode"), replacing ? QStringLiteral("entry") : QStringLiteral("builtin")},
        {QStringLiteral("moduleId"), moduleId == 0 ? QJsonValue()
                                                   : QJsonValue(QString::number(moduleId))},
        {QStringLiteral("target"), runtime_agent::addressText(stepEntry())},
        {QStringLiteral("patchAddress"), patch.site.has_value()
            ? QJsonValue(runtime_agent::addressText(patch.site->patchAddress))
            : QJsonValue()},
        {QStringLiteral("reservedEntryBytes"),
         static_cast<qint64>(runtime_agent::patchAreaBytes)},
        {QStringLiteral("coverage"), coverage()},
        {QStringLiteral("entryState"),
         QString::fromLatin1(runtime_agent::describe(patch.state))},
        {QStringLiteral("gatewaySlot"), patch.slotAddress != nullptr
            ? QJsonValue(runtime_agent::addressText(patch.slotAddress))
            : QJsonValue()},
        {QStringLiteral("quiescedBy"), patch.installedUnder.has_value()
            ? QJsonValue(QString::fromStdString(patch.installedUnder->provider()))
            : QJsonValue()},
        {QStringLiteral("threadsAtInstall"), patch.threadsAtInstall.has_value()
            ? QJsonValue(static_cast<qint64>(*patch.threadsAtInstall))
            : QJsonValue()},
    };
    result.insert(QStringLiteral("mappingLeftWritable"), patch.mappingLeftWritable);
    if (patch.installedUnder.has_value()) {
        const runtime_agent::LiveTextWriteAdmission& admitted = *patch.installedUnder;
        result.insert(QStringLiteral("installedUnder"),
                      QJsonObject{
                          {QStringLiteral("basis"),
                           QString::fromLatin1(runtime_agent::describe(admitted.basis()))},
                          {QStringLiteral("provider"),
                           QString::fromStdString(admitted.provider())},
                          {QStringLiteral("target"), QString::fromStdString(admitted.target())},
                          {QStringLiteral("buildId"), admitted.buildId().empty()
                              ? QJsonValue()
                              : QJsonValue(QString::fromStdString(admitted.buildId()))},
                          {QStringLiteral("detail"), QString::fromStdString(admitted.detail())},
                      });
    }
    bool draining = false;
    const QJsonObject module = moduleStatus(moduleId, &draining);
    if (draining && moduleId != 0) {
        result.insert(QStringLiteral("moduleRegistryDraining"), true);
    }
    if (!module.isEmpty()) {
        result.insert(QStringLiteral("module"), module);
    }
    return result;
}

QJsonObject CubePatches::moduleStatus(const quint64 id, bool* draining) const
{
    auto& registry = runtime_agent::ModuleRegistry::selected(m_registry);
    const auto borrow = registry.borrow();
    if (draining != nullptr) {
        *draining = !borrow;
    }
    const LoadedModule* loaded = borrow ? registry.module(id) : nullptr;
    return loaded != nullptr ? runtime_agent::ModuleRegistry::describe(*loaded) : QJsonObject{};
}

bool CubePatches::resetActivePatch(QString& error)
{
    if (m_entryBinding != 0) {
        if (runtime_agent::PatchService::instance().unbind({m_entryBinding}, m_activeEntryModule,
                                                           error)
            != RUNTIME_AGENT_PATCH_OK) {
            return false;
        }
        m_entryBinding = 0;
    }
    m_activeEntryModule = 0;
    refreshLabel();
    return true;
}
