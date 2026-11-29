#include "agent/module_registry.h"

#include "agent/address_text.h"
#include "agent/module_interface.h"

#include <QCoreApplication>
#include <QDebug>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QThread>

#include <atomic>
#include <cstddef>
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

} // namespace

ModuleRegistry& ModuleRegistry::instance()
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
            LoadedModule* const record = entry->second.get();
            m_modulesByHandle.emplace(record->handle, record);
            return record;
        }
        existing = found->second;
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

ModuleRegistry::LoadedModule* ModuleRegistry::module(const quint64 id) const
{
    std::lock_guard lock(m_access);
    const auto it = m_modules.find(id);
    return it != m_modules.end() ? it->second.get() : nullptr;
}

ModuleRegistry::LoadedModule* ModuleRegistry::moduleForHandle(void* const handle) const
{
    std::lock_guard lock(m_access);
    const auto it = m_modulesByHandle.find(handle);
    return it != m_modulesByHandle.end() ? it->second : nullptr;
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
