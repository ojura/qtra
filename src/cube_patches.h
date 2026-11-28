#pragma once

#include "agent/module_registry.h"
#include "agent/patch_manager.h"

#include <QJsonObject>
#include <QString>

#include <cstdint>

class CubeWidget;

// CubePatches implements the cube's patch commands. It loads a module that
// offers a replacement for the step function (a CubeStepPatch descriptor),
// selects the replacement, rolls it back, reports it, and keeps the window's
// label for it up to date.
//
// Binding goes through the core's PatchService, as a module's patch_bind call
// does, so the same code decides for both whether the write into the entry is
// admitted and which function is reached through the entry.
class CubePatches final {
public:
    using LoadedModule = runtime_agent::ModuleRegistry::LoadedModule;

    // Registers the object as the core's patch observer, so the label is
    // updated after every binding of the step function, whoever made it.
    explicit CubePatches(CubeWidget* cube);
    ~CubePatches();

    CubePatches(const CubePatches&) = delete;
    CubePatches& operator=(const CubePatches&) = delete;

    [[nodiscard]] QJsonObject loadPatchRecord(const QString& path, QString& error);

    // With acceptIncompleteCoverage set, the binding goes ahead even when the
    // build could not establish that replacing the target reaches every call.
    [[nodiscard]] bool activateEntryPatch(quint64 id,
                                          bool acceptIncompleteCoverage,
                                          QString& error);
    [[nodiscard]] bool rollback(QString& error);
    [[nodiscard]] QJsonObject coverage();
    [[nodiscard]] QJsonObject patchStatus();
    [[nodiscard]] QJsonObject moduleStatus(quint64 id, bool* draining = nullptr) const;

private:
    // Sets the label to show the function reached through the step function's
    // entry.
    void refreshLabel();
    [[nodiscard]] bool resetActivePatch(QString& error);

    CubeWidget* m_cube = nullptr;
    runtime_agent::ModuleRegistry& m_registry;
    // The core's PatchRegistry owns this record of the step function's entry
    // state.
    runtime_agent::PatchManager& m_patches;
    // The binding made by the patch commands and the id of the module that
    // owns it, kept so that rollback releases exactly this binding.
    quint64 m_activeEntryModule = 0;
    std::uint64_t m_entryBinding = 0;
};
