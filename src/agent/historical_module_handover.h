#pragma once

#include "agent/module_registry.h"

#include <QJsonObject>
#include <cstdint>
#include <exception>
#include <functional>
#include <utility>

namespace runtime_agent {

// Application-thread handover from a registry compiled with its original
// declarations. The application owns the dispatch and must switch every
// registry consumer to it. A null selection dispatches to the old registry.
// An old context and the record it points to are never changed by this class.
// Existing callbacks may still read immutable old fields after publication.
// The application changes the access state on this same thread and keeps the
// selected registry alive for the lifetime of any context that refers to it.
template<class HistoricalRegistry>
class HistoricalModuleHandover final {
public:
    struct Access {
        // Zero until historical writers are closed and drained, including
        // queued and completion-posted invocations. The application supplies
        // a different nonzero epoch each time it closes admission again.
        std::uint64_t writerEpoch = 0;
        // Older code can neither be in, nor start, a read through any old pointer.
        bool readersDrained = false;
    };
    using ReadAccess = std::function<Access()>;
    enum class Stage { Busy, Failed, Ready, Published };
    enum class Publication { Refused, Published, AlreadyPublished };
    enum class Retirement { NotPublished, ReadersRemain, Retained, WrongOwner, Destroyed };

    // ids must be the allocator used by this host, not a copy compiled into
    // the delivery. Its counter remains in use after the old records retire.
    HistoricalModuleHandover(HistoricalRegistry& historical, ModuleRegistry::IdSource ids,
                             std::unique_ptr<ModuleRegistry>& selection, ReadAccess readAccess)
        : m_historical(&historical), m_ids(ids), m_selection(selection), m_readAccess(std::move(readAccess)) {}
    HistoricalModuleHandover(const HistoricalModuleHandover&) = delete;
    HistoricalModuleHandover& operator=(const HistoricalModuleHandover&) = delete;

    [[nodiscard]] Stage prepare(QString& error)
    {
        error.clear();
        if (m_published) return Stage::Published;
        m_staged.reset();
        const auto epoch = m_readAccess().writerEpoch;
        if (epoch == 0) return Stage::Busy;
        try {
            // Keep the old process-wide ID allocator. A counter in the new
            // code could reuse the ID of a module that still owns a binding.
            if (!m_ids) {
                error = QStringLiteral("historical module ID allocator is required");
                return Stage::Failed;
            }
            auto staged = std::make_unique<ModuleRegistry>(m_ids);
            // The historical public API lists IDs as JSON. Resolve and copy
            // the actual C++ records, not their status representations.
            for (const auto entry : m_historical->list()) {
                bool validId = false;
                const auto id = entry.toObject().value(QStringLiteral("id")).toString().toULongLong(&validId);
                const auto* old = validId && id != 0 ? m_historical->module(id) : nullptr;
                if (!old || old->id != id || !old->handle || m_historical->moduleForHandle(old->handle) != old
                    || staged->module(id) || staged->moduleForHandle(old->handle)) {
                    error = QStringLiteral("historical module indexes disagree");
                    return Stage::Failed;
                }
                // Do not enter adopt's duplicate-handle path: it would drop
                // a loader reference this copy never acquired.
                const auto* copied = staged->adopt(copy(*old));
                if (staged->module(id) != copied || staged->moduleForHandle(old->handle) != copied) {
                    error = QStringLiteral("staged module indexes disagree");
                    return Stage::Failed;
                }
            }
            m_stagedEpoch = epoch;
            m_staged = std::move(staged);
            return Stage::Ready;
        } catch (const std::exception& exception) {
            error = QString::fromUtf8(exception.what());
            return Stage::Failed;
        }
    }

    // Keep historical writes closed from preparation through publication.
    // On refusal discard the candidate so the application may reopen the old
    // registry and retry from a fresh snapshot. On success new calls may
    // change the new registry immediately; switching back is not a rollback.
    [[nodiscard]] Publication publish(QString& error)
    {
        error.clear();
        if (m_published) return Publication::AlreadyPublished;
        if (!m_staged || m_readAccess().writerEpoch != m_stagedEpoch || m_selection) {
            m_staged.reset();
            error = QStringLiteral("publication requires a staged registry, drained historical writers and an unchanged selection");
            return Publication::Refused;
        }
        m_selection = std::move(m_staged);
        m_published = true;
        return Publication::Published;
    }

    // For a process-lifetime singleton, retain the original allocation. An
    // application that owns a destroyable historical registry may use its
    // typed owner once all old readers and references have been eliminated.
    [[nodiscard]] Retirement retire(std::unique_ptr<HistoricalRegistry>* owner = nullptr)
    {
        if (!m_published) return Retirement::NotPublished;
        if (m_historical == nullptr) return Retirement::Destroyed;
        const auto access = m_readAccess();
        if (access.writerEpoch != m_stagedEpoch || !access.readersDrained) return Retirement::ReadersRemain;
        if (!owner) return Retirement::Retained;
        if (owner->get() != m_historical) return Retirement::WrongOwner;
        m_historical = nullptr;
        owner->reset();
        return Retirement::Destroyed;
    }

private:
    static std::unique_ptr<ModuleRegistry::LoadedModule> copy(const typename HistoricalRegistry::LoadedModule& old)
    {
        return std::make_unique<ModuleRegistry::LoadedModule>(ModuleRegistry::LoadedModule{
            .id = old.id,
            .path = old.path,
            .name = old.name,
            .kind = old.kind,
            .handle = old.handle,
            .snippet = old.snippet,
            .descriptor = old.descriptor,
            .lastExecutor = old.lastExecutor,
            .lastTarget = old.lastTarget,
            .hadSuccessfulRun = old.hadSuccessfulRun,
            .lastAttemptedExecutor = old.lastAttemptedExecutor,
            .lastAttemptedTarget = old.lastAttemptedTarget,
            .hadAttemptedRun = old.hadAttemptedRun,
            .admittedBy = old.admittedBy,
            .interfaceCompared = old.interfaceCompared,
            .acceptedHeaders = old.acceptedHeaders,
            .declaredExecutor = old.declaredExecutor,
        });
    }

    HistoricalRegistry* m_historical;
    const ModuleRegistry::IdSource m_ids;
    std::unique_ptr<ModuleRegistry>& m_selection;
    const ReadAccess m_readAccess;
    std::unique_ptr<ModuleRegistry> m_staged;
    std::uint64_t m_stagedEpoch = 0;
    bool m_published = false;
};

} // namespace runtime_agent
