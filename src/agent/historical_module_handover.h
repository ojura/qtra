#pragma once

#include "agent/module_registry.h"
#include "agent/module_listing.h"
#include "agent/module_handover.h"

#include <QJsonObject>
#include <cstdint>
#include <exception>
#include <functional>
#include <limits>
#include <optional>
#include <QJsonDocument>
#include <utility>

namespace runtime_agent {

// Application-thread handover from a registry compiled with its original
// declarations. The application owns the dispatch and must switch every
// registry consumer to it. A null selection dispatches to the old registry.
// A historical dispatch adapter chooses its old entry points whenever
// historicalSelection() is null. Merely calling the current methods with the
// historical fallback would access fields of the wrong type.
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
    HistoricalModuleHandover(HistoricalRegistry& historical, ModuleRegistry::IdSource ids, ReadAccess readAccess)
        : HistoricalModuleHandover(historical, ids, ModuleRegistry::processSelection(), std::move(readAccess)) {}
    HistoricalModuleHandover(const HistoricalModuleHandover&) = delete;
    HistoricalModuleHandover& operator=(const HistoricalModuleHandover&) = delete;

    // Install from the same module as the publisher. Read the installed mark
    // writer from the host's stash metadata, not from the mark's payload.
    // Keep this handover alive until the layer has been removed.
    [[nodiscard]] bool installListing(const RuntimeAgentHost& host)
    {
        if (m_listingLayer
            || host.struct_size < offsetof(RuntimeAgentHost, command_continue) + sizeof(host.command_continue)
            || !host.command_install || !host.command_remove || !host.command_answer || !host.command_continue
            || !host.stash_list) {
            return false;
        }
        std::uint64_t layer = 0;
        if (host.command_install(host.agent_context, "module.list", nullptr, &answerListing, this, &layer))
            return false;
        m_stashList = host.stash_list;
        m_listingContext = host.agent_context;
        m_answer = host.command_answer;
        m_continue = host.command_continue;
        m_listingLayer = layer;
        return true;
    }

    [[nodiscard]] bool removeListing(const RuntimeAgentHost& host)
    {
        if (!m_listingLayer) return true;
        if (m_checking || m_published || !host.command_remove
            || host.command_remove(host.agent_context, m_listingLayer)) return false;
        m_listingLayer = 0;
        m_stashList = nullptr;
        m_listingContext = nullptr;
        return true;
    }

    [[nodiscard]] Stage prepare(QString& error)
    {
        error.clear();
        if (m_published) return Stage::Published;
        if (m_checking) return Stage::Busy;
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

    // The candidate becomes the selected owner with admission still closed.
    // A failed check restores the previous selection before destroying the
    // candidate. The application may then reopen the same historical writers.
    [[nodiscard]] Publication publish(const ModuleRegistry::Validator& validate, QString& error)
    {
        error.clear();
        if (m_published) return Publication::AlreadyPublished;
        if (m_checking) {
            error = QStringLiteral("registry validation is already running");
            return Publication::Refused;
        }
        if (!m_staged || m_readAccess().writerEpoch != m_stagedEpoch || m_selection) {
            m_staged.reset();
            error = QStringLiteral("publication requires a staged registry, drained historical writers and an unchanged selection");
            return Publication::Refused;
        }
        // The normal new-build registry is the fallback for current app code.
        // Refuse to replace an initialized fallback: that would leave its
        // retained contexts and records outside the selected registry.
        auto& fallback = ModuleRegistry::defaultRegistry();
        auto fallbackClosed = fallback.beginMigration();
        if (!fallbackClosed || !fallback.isDrained() || !fallback.list().isEmpty()) {
            m_staged.reset();
            error = QStringLiteral("historical publication requires an unused fallback registry");
            return Publication::Refused;
        }
        bool accepted = false;
        {
            auto candidateClosed = m_staged->beginMigration();
            if (!candidateClosed) {
                m_staged.reset();
                error = QStringLiteral("close candidate admission on the application thread");
                return Publication::Refused;
            }
            m_selection = std::move(m_staged);
            m_checking = true;
            try {
                accepted = validate(m_selection->list(), error);
                if (m_readAccess().writerEpoch != m_stagedEpoch) {
                    error = QStringLiteral("historical writer admission changed during validation");
                    accepted = false;
                }
            } catch (const std::exception& exception) {
                error = QString::fromUtf8(exception.what());
                accepted = false;
            } catch (...) {
                error = QStringLiteral("historical registry validation threw an unknown exception");
                accepted = false;
            }
            m_checking = false;
            if (!accepted) {
                m_staged = std::move(m_selection);
            } else {
                // Commit. candidateClosed reopens the new owner on scope
                // exit. From then on recovery must preserve its new writes.
                m_published = true;
            }
        }
        if (!accepted) {
            m_staged.reset();
            if (error.isEmpty()) error = QStringLiteral("historical registry validation refused publication");
            return Publication::Refused;
        }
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
    static void answerListing(void* opaque, void* request, const char*)
    {
        auto& self = *static_cast<HistoricalModuleHandover*>(opaque);
        if (!self.m_selection) {
            self.m_continue(request, nullptr);
            return;
        }
        const auto borrow = self.m_selection->borrow();
        if (!borrow) {
            self.m_answer(request, nullptr, "registry_draining", "the module registry is waiting to publish its records");
            return;
        }
        const auto length = self.m_stashList(self.m_listingContext, nullptr, 0);
        QJsonDocument metadata;
        if (length > 0 && length < std::numeric_limits<qsizetype>::max()) {
            QByteArray bytes(static_cast<qsizetype>(length), Qt::Uninitialized);
            if (self.m_stashList(self.m_listingContext, bytes.data(), length) == length)
                metadata = QJsonDocument::fromJson(bytes);
        }
        if (!metadata.isArray()) {
            self.m_answer(request, nullptr, "registry_stash_unavailable", "the host did not supply a complete stash listing");
            return;
        }
        const auto entries = metadata.array();
        const auto writer = [&](const QString& name) -> std::optional<quint64> {
            const auto key = QString::fromUtf8(module_handover::key(name.toUtf8().constData(), "installed"));
            for (const auto entry : entries) {
                const auto record = entry.toObject();
                if (record.value(QStringLiteral("key")).toString() == key)
                    return record.value(QStringLiteral("moduleId")).toString().toULongLong();
            }
            return std::nullopt;
        };
        const auto json = QJsonDocument(moduleListWithShares(self.m_selection->list(), writer))
                              .toJson(QJsonDocument::Compact);
        self.m_answer(request, json.constData(), nullptr, nullptr);
    }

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
    bool m_checking = false;
    std::uint64_t m_listingLayer = 0;
    void* m_listingContext = nullptr;
    decltype(RuntimeAgentHost::stash_list) m_stashList = nullptr;
    decltype(RuntimeAgentHost::command_answer) m_answer = nullptr;
    decltype(RuntimeAgentHost::command_continue) m_continue = nullptr;
};

} // namespace runtime_agent
