#include <QCoreApplication>
#include <QThread>
#include "agent/module_registry.h"

#include "agent/address_text.h"
#include "agent/module_interface.h"

#include <QDebug>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>

#include <atomic>
#include <cstddef>
#include <exception>
#include <utility>
#include <vector>

#include <dlfcn.h>

namespace runtime_agent {
namespace {

QString dynamicLoaderError(const QString& prefix)
{
    const char* message = ::dlerror();
    return message != nullptr
        ? QStringLiteral("%1: %2").arg(prefix, QString::fromLocal8Bit(message))
        : prefix;
}

thread_local const ModuleRegistry::Borrow* nativeBorrow = nullptr;
thread_local const ModuleRegistry::Slot* nativeSlot = nullptr;

bool onApplicationThread()
{
    const auto* app = QCoreApplication::instance();
    return app != nullptr && QThread::currentThread() == app->thread();
}

} // namespace

ModuleRegistry::Borrow::Borrow(Borrow&& other) noexcept
    : owner(std::exchange(other.owner, nullptr))
{
}

ModuleRegistry::Borrow::~Borrow()
{
    if (owner != nullptr) {
        owner->releaseBorrow();
    }
}

ModuleRegistry::Borrow::NativeCall::NativeCall(const Borrow& borrow, const Slot* slot)
    : previous(std::exchange(nativeBorrow, &borrow))
    , previousSlot(std::exchange(nativeSlot, slot))
{
    Q_ASSERT(borrow);
}

ModuleRegistry::Borrow::NativeCall::~NativeCall()
{
    nativeBorrow = previous;
    nativeSlot = previousSlot;
}

ModuleRegistry::Borrow ModuleRegistry::borrow()
{
    return acquire(false);
}

ModuleRegistry::Borrow ModuleRegistry::borrowForCallback(const Slot* slot)
{
    return acquire(slot != nullptr && nativeSlot == slot
                   && nativeBorrow != nullptr && nativeBorrow->owner == this);
}

ModuleRegistry::Borrow ModuleRegistry::acquire(const bool inherited)
{
    std::lock_guard lock(m_access);
    if (m_draining && !inherited) {
        return {};
    }
    ++m_borrows;
    return Borrow(this);
}

void ModuleRegistry::releaseBorrow()
{
    std::lock_guard lock(m_access);
    Q_ASSERT(m_borrows > 0);
    --m_borrows;
}

ModuleRegistry::Migration::Migration(Migration&& other) noexcept
    : owner(std::exchange(other.owner, nullptr))
{
}

ModuleRegistry::Migration::~Migration()
{
    if (owner != nullptr) {
        owner->endMigration();
    }
}

ModuleRegistry::Migration ModuleRegistry::beginMigration()
{
    if (!onApplicationThread()) {
        return {};
    }
    std::lock_guard lock(m_access);
    if (m_draining) {
        return {};
    }
    m_draining = true;
    return Migration(this);
}

void ModuleRegistry::endMigration()
{
    std::lock_guard lock(m_access);
    m_publishing = false;
    m_draining = false;
}

ModuleRegistry::Publish ModuleRegistry::Migration::tryPublish(const Converter& convert,
                                                              const Validator& validate, QString& error)
{
    if (owner == nullptr) {
        error = QStringLiteral("the module registry migration is not active");
        return Publish::Refused;
    }
    if (!onApplicationThread()) {
        error = QStringLiteral("publish the module registry on the application thread");
        return Publish::Refused;
    }
    const Publish result = owner->publish(convert, validate, error);
    if (result != Publish::Waiting) {
        std::exchange(owner, nullptr)->endMigration();
    }
    return result;
}

ModuleRegistry::Publish ModuleRegistry::publish(const Converter& convert, const Validator& validate, QString& error)
{
    {
        std::lock_guard lock(m_access);
        if (m_borrows != 0 || m_publishing) {
            return Publish::Waiting;
        }
        m_publishing = true;
    }
    error.clear();
    try {
        std::vector<std::pair<Slot*, Slot>> staged;
        staged.reserve(m_modules.size());
        if (m_modules.size() != m_modulesByHandle.size()) {
            error = QStringLiteral("the module ID and handle indexes differ in size");
            return Publish::Refused;
        }
        for (auto& [id, slot] : m_modules) {
            const auto indexed = m_modulesByHandle.find(slot->handle);
            if (slot->id != id || indexed == m_modulesByHandle.end() || indexed->second != &slot) {
                error = QStringLiteral("module %1 has inconsistent registry indexes").arg(id);
                return Publish::Refused;
            }
            auto next = convert(*slot);
            if (!next || next->id != slot->id || next->name != slot->name || next->path != slot->path
                || next->kind != slot->kind || next->handle != slot->handle
                || next->snippet != slot->snippet || next->descriptor != slot->descriptor) {
                error = QStringLiteral("conversion failed or changed the identity of module %1").arg(id);
                return Publish::Refused;
            }
            staged.emplace_back(&slot, std::move(next));
        }
        for (auto& [slot, next] : staged) {
            slot->swap(next);
        }
        // The original records stay in `staged` until the checked selection is
        // accepted. A borrow is refused here even to validation that reenters
        // the application.
        bool accepted = false;
        try {
            accepted = validate(list(), error);
        } catch (const std::exception& exception) {
            error = QString::fromUtf8(exception.what());
        } catch (...) {
            error = QStringLiteral("module registry validation threw an unknown exception");
        }
        if (!accepted) {
            for (auto& [slot, before] : staged) slot->swap(before);
            if (error.isEmpty()) error = QStringLiteral("module registry validation refused publication");
            return Publish::Refused;
        }
        // Publish. The old records in `staged` are destroyed when this
        // function returns, before tryPublish reopens admission.
        return Publish::Published;
    } catch (const std::exception& exception) {
        error = QString::fromUtf8(exception.what());
    } catch (...) {
        error = QStringLiteral("module registry conversion threw an unknown exception");
    }
    return Publish::Refused;
}

bool ModuleRegistry::isDrained() const
{
    std::lock_guard lock(m_access);
    return m_draining && m_borrows == 0;
}

std::unique_ptr<ModuleRegistry>& ModuleRegistry::processSelection()
{
    static auto* const selection = new std::unique_ptr<ModuleRegistry>();
    return *selection;
}

ModuleRegistry& ModuleRegistry::instance()
{
    return selected(defaultRegistry());
}

ModuleRegistry* ModuleRegistry::historicalSelection()
{
    return processSelection().get();
}

ModuleRegistry& ModuleRegistry::selected(ModuleRegistry& fallback)
{
    auto* choice = historicalSelection();
    return choice ? *choice : fallback;
}

ModuleRegistry& ModuleRegistry::defaultRegistry()
{
    // Never destroyed, because patched entries that outlive every adapter
    // refer to the records that it holds (instance() in the header).
    static ModuleRegistry* const registry = new ModuleRegistry();
    return *registry;
}

quint64 ModuleRegistry::nextId()
{
    static std::atomic<quint64> counter{1};
    return counter.fetch_add(1, std::memory_order_relaxed);
}

void ModuleRegistry::closeUnadopted(void* const handle)
{
    if (handle != nullptr) {
        (void)::dlclose(handle);
    }
}

void* ModuleRegistry::open(const QString& path,
                           QString& error,
                           const Acceptance& accept,
                           Admission* admission)
{
    const QString absolutePath = QFileInfo(path).absoluteFilePath();
    if (path.isEmpty() || !QFileInfo(absolutePath).isFile()) {
        error = QStringLiteral("module is not a regular file: %1").arg(absolutePath);
        return nullptr;
    }
    const QByteArray encodedPath = QFile::encodeName(absolutePath);

    // For an object that is already registered, the answer comes from its
    // record. The caller must close the extra loader reference that this
    // dlopen takes.
    if (void* loaded = ::dlopen(encodedPath.constData(), RTLD_NOW | RTLD_LOCAL | RTLD_NOLOAD)) {
        if (LoadedModule* existing = moduleForHandle(loaded); existing != nullptr) {
            if (admission != nullptr) {
                *admission = Admission{existing->admittedBy, existing->interfaceCompared,
                                       existing->acceptedHeaders};
            }
            return loaded;
        }
        ::dlclose(loaded);
    }

    // The decision is made from the file, before dlopen runs any code of the
    // module, so the static constructors of a refused module do not run in
    // this process.
    const InterfaceRecord record = readInterfaceRecord(absolutePath);
    const InterfaceRecord& own = hostInterface();
    Admission decided;
    if (record.present && own.present) {
        const InterfaceVerdict verdict = compareInterfaces(record, own, accept.headers);
        if (!verdict.agrees) {
            error = interfaceRefusal(record, verdict, absolutePath);
            return nullptr;
        }
        decided = Admission{verdict.accepted.isEmpty() ? QStringLiteral("interface")
                                                       : QStringLiteral("accepted"),
                            verdict.compared, verdict.accepted};
    } else if (!accept.unchecked) {
        error = record.present
            ? QStringLiteral(
                  "this process does not contain a record of the interface it was built from (%1), "
                  "so the module's record cannot be compared with it. Load it with "
                  "acceptUnchecked to take it without the comparison")
                  .arg(own.absence)
            : QStringLiteral(
                  "%1, so the host interface used to compile it is unknown. Build "
                  "it with a CMake module target or python3 tools/agentctl.py compile <source> "
                  "--host <pid>; both record the interface, and the module then loads into this running process when "
                  "its headers match. Load it with acceptUnchecked to take it without the "
                  "comparison")
                  .arg(record.absence);
        return nullptr;
    } else {
        decided = Admission{QStringLiteral("unchecked"), 0, {}};
    }

    ::dlerror();
    void* handle = ::dlopen(encodedPath.constData(), RTLD_NOW | RTLD_LOCAL);
    if (handle == nullptr) {
        error = dynamicLoaderError(QStringLiteral("dlopen(%1) failed").arg(absolutePath));
        return nullptr;
    }
    if (decided.by == QLatin1String("unchecked")) {
        qWarning().noquote() << "runtime-agent: loaded" << absolutePath
                             << "without comparing its interface with this process, as asked";
    }
    if (admission != nullptr) {
        *admission = decided;
    }
    return handle;
}

ModuleRegistry::LoadedModule* ModuleRegistry::adopt(std::unique_ptr<LoadedModule> module)
{
    Q_ASSERT(module != nullptr);
    Q_ASSERT(module->handle != nullptr);
    LoadedModule* existing;
    {
        std::lock_guard lock(m_access);
        const auto found = m_modulesByHandle.find(module->handle);
        if (found == m_modulesByHandle.end()) {
            const quint64 id = module->id;
            const auto [entry, inserted] = m_modules.emplace(id, std::move(module));
            Q_ASSERT(inserted);
            const Slot& slot = entry->second;
            m_modulesByHandle.emplace(slot->handle, &slot);
            return slot.get();
        }
        existing = found->second->get();
    }
    closeUnadopted(module->handle);
    return existing;
}

ModuleRegistry::LoadedModule* ModuleRegistry::loadSnippet(const QString& path,
                                                           QString& error,
                                                           const Acceptance& accept)
{
    Admission admission;
    void* handle = open(path, error, accept, &admission);
    if (handle == nullptr) {
        return nullptr;
    }
    if (LoadedModule* existing = moduleForHandle(handle); existing != nullptr) {
        closeUnadopted(handle);
        if (existing->kind == QLatin1String("snippet")) {
            return existing;
        }
        error = QStringLiteral(
                    "this loaded object is already registered as module %1 of kind %2")
                    .arg(QString::number(existing->id), existing->kind);
        return nullptr;
    }

    ::dlerror();
    auto init = reinterpret_cast<RuntimeAgentSnippetInit>(
        ::dlsym(handle, "runtime_agent_snippet_init"));
    if (init == nullptr) {
        error = dynamicLoaderError(QStringLiteral("snippet init symbol not found"));
        closeUnadopted(handle);
        return nullptr;
    }

    // The required part of the descriptor ends with executor_utf8. The
    // optional replacement field after it is read only for a descriptor whose
    // struct_size includes it.
    const RuntimeAgentSnippet* descriptor = init();
    if (descriptor == nullptr
        || descriptor->abi_version != RUNTIME_AGENT_ABI
        || descriptor->struct_size < offsetof(RuntimeAgentSnippet, executor_utf8) + sizeof(const char*)
        || descriptor->run == nullptr) {
        error = QStringLiteral("invalid RuntimeAgentSnippet descriptor");
        closeUnadopted(handle);
        return nullptr;
    }

    auto module = std::make_unique<LoadedModule>();
    module->id = allocateId();
    module->path = QFileInfo(path).absoluteFilePath();
    module->name = QString::fromUtf8(descriptor->name_utf8 != nullptr
                                         ? descriptor->name_utf8
                                         : "unnamed snippet");
    module->kind = QStringLiteral("snippet");
    module->handle = handle;
    module->snippet = descriptor;
    module->descriptor = descriptor;
    module->admittedBy = admission.by;
    module->interfaceCompared = admission.compared;
    module->acceptedHeaders = admission.accepted;
    if (descriptor->executor_utf8 != nullptr) {
        module->declaredExecutor = QString::fromUtf8(descriptor->executor_utf8);
    }
    return adopt(std::move(module));
}

const ModuleRegistry::Slot* ModuleRegistry::slot(const quint64 id) const
{
    std::lock_guard lock(m_access);
    const auto it = m_modules.find(id);
    return it != m_modules.end() ? &it->second : nullptr;
}

ModuleRegistry::LoadedModule* ModuleRegistry::module(const quint64 id) const
{
    const Slot* const found = slot(id);
    return found != nullptr ? found->get() : nullptr;
}

ModuleRegistry::LoadedModule* ModuleRegistry::moduleForHandle(void* const handle) const
{
    std::lock_guard lock(m_access);
    const auto it = m_modulesByHandle.find(handle);
    return it != m_modulesByHandle.end() ? it->second->get() : nullptr;
}

QJsonObject ModuleRegistry::describe(const LoadedModule& module)
{
    QJsonObject json{
        {QStringLiteral("id"), QString::number(module.id)},
        {QStringLiteral("name"), module.name},
        {QStringLiteral("path"), module.path},
        {QStringLiteral("kind"), module.kind},
        {QStringLiteral("handle"), addressText(module.handle)},
        {QStringLiteral("declaresRelease"), module.declaresRelease()},
        // The executor declared by the module's descriptor, or null when it
        // does not declare one. Run and release keep to this executor.
        {QStringLiteral("declaredExecutor"), module.declaredExecutor.isEmpty()
             ? QJsonValue() : QJsonValue(module.declaredExecutor)},
        {QStringLiteral("hadSuccessfulRun"), module.hadSuccessfulRun},
        {QStringLiteral("hadAttemptedRun"), module.hadAttemptedRun},
    };
    if (const auto* r = module.replacement()) {
        json.insert(QStringLiteral("retainedRuntime"), QString::fromLatin1(r->runtime_identity));
        if (r->active_runtime && QCoreApplication::instance() && QThread::currentThread() == QCoreApplication::instance()->thread()) {
            Dl_info origin{};
            if (void* runtime = r->active_runtime(); runtime && dladdr(runtime, &origin) && origin.dli_fname)
                json.insert(QStringLiteral("runtimePath"), QString::fromLocal8Bit(origin.dli_fname));
        }
    }
    module_admission::insert(json, ModuleAdmission{module.admittedBy, module.interfaceCompared,
                                                   module.acceptedHeaders});
    if (module.hadSuccessfulRun) {
        json.insert(QStringLiteral("lastExecutor"), module.lastExecutor);
        json.insert(QStringLiteral("lastTargetAlive"), !module.lastTarget.isNull());
    }
    if (module.hadAttemptedRun) {
        json.insert(QStringLiteral("lastAttemptedExecutor"), module.lastAttemptedExecutor);
        // The same diagnosis as for the successful record: a release that
        // takes its target from this record fails when the object is gone, and
        // this field lets a caller see that before the release.
        json.insert(QStringLiteral("lastAttemptedTargetAlive"),
                    !module.lastAttemptedTarget.isNull());
    }
    return json;
}

QJsonArray ModuleRegistry::list() const
{
    std::vector<const LoadedModule*> records;
    {
        std::lock_guard lock(m_access);
        records.reserve(m_modules.size());
        for (const auto& [id, module] : m_modules) {
            records.push_back(module.get());
        }
    }
    QJsonArray array;
    for (const auto* record : records) {
        array.append(describe(*record));
    }
    return array;
}

} // namespace runtime_agent
