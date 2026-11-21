#pragma once

#include "agent/module_registry.h"
#include "agent/patch_manager.h"

#include <QJsonObject>
#include <QString>

#include <cstdint>

class CubeWidget;

// The cube's patch commands: loading a module that offers a replacement for
// the step function (a CubeStepPatch descriptor), selecting it, rolling it
// back, reporting it, and the label the window shows for it.
//
// Binding goes through the core's PatchService, the path a module's
// patch_bind takes, so what admits the write and what the entry reaches are
// decided in one place for both.
class CubePatches final {
public:
    using LoadedModule = runtime_agent::ModuleRegistry::LoadedModule;

    // Registers itself as the core's patch observer, so the label follows any
    // binding of the step function, whoever made it.
    explicit CubePatches(CubeWidget* cube);
    ~CubePatches();

    CubePatches(const CubePatches&) = delete;
    CubePatches& operator=(const CubePatches&) = delete;

    [[nodiscard]] LoadedModule* loadEntryPatch(const QString& path, QString& error);
    [[nodiscard]] LoadedModule* module(const quint64 id) const { return m_registry.module(id); }

    // acceptIncompleteCoverage proceeds when the build could not establish that
    // replacing the target reaches every call.
    [[nodiscard]] bool activateEntryPatch(quint64 id,
                                          bool acceptIncompleteCoverage,
                                          QString& error);
    [[nodiscard]] bool rollback(QString& error);
    [[nodiscard]] QJsonObject coverage();
    [[nodiscard]] QJsonObject patchStatus();

private:
    // Puts the label back in step with what the entry reaches.
    void refreshLabel();
    [[nodiscard]] bool resetActivePatch(QString& error);

    CubeWidget* m_cube = nullptr;
    runtime_agent::ModuleRegistry& m_registry;
    // The step function's entry state, which the core's registry owns.
    runtime_agent::PatchManager& m_patches;
    // The protocol's own binding and the module it belongs to, kept so
    // rollback releases exactly that one.
    quint64 m_activeEntryModule = 0;
    std::uint64_t m_entryBinding = 0;
};
