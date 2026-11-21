#include "agent/module_registry.h"

#include "agent/module_interface.h"

#include <QDebug>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>

#include <atomic>
#include <cstddef>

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

QString pointerString(const void* pointer)
{
    return QStringLiteral("0x%1").arg(reinterpret_cast<quintptr>(pointer), 0, 16);
}

} // namespace

ModuleRegistry& ModuleRegistry::instance()
{
    // Never destroyed. See the header: what it holds is referred to by patched
    // entries that outlive every adapter.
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
                           QString& buildId,
                           bool& stamped,
                           QString& error,
                           const Acceptance& accept,
                           Admission* admission)
{
    buildId.clear();
    stamped = false;
    const QString absolutePath = QFileInfo(path).absoluteFilePath();
    if (path.isEmpty() || !QFileInfo(absolutePath).isFile()) {
        error = QStringLiteral("module is not a regular file: %1").arg(absolutePath);
        return nullptr;
    }
    const QByteArray encodedPath = QFile::encodeName(absolutePath);

    // An object already registered is answered from its record. The extra
    // reference this takes is the caller's to close.
    if (void* loaded = ::dlopen(encodedPath.constData(), RTLD_NOW | RTLD_LOCAL | RTLD_NOLOAD)) {
        if (LoadedModule* existing = moduleForHandle(loaded); existing != nullptr) {
            buildId = existing->targetBuildId;
            stamped = existing->stamped;
            if (admission != nullptr) {
                *admission = Admission{existing->admittedBy, existing->interfaceCompared,
                                       existing->acceptedHeaders};
            }
            return loaded;
        }
        ::dlclose(loaded);
    }

    // Decided from the file, before dlopen runs anything in the module: a
    // refused module's static constructors never run in this process.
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
                  "this process contains no record of the interface it was built from (%1), "
                  "so the module's record cannot be compared with it. Load it with "
                  "acceptUnchecked to take it without the comparison")
                  .arg(own.absence)
            : QStringLiteral(
                  "%1, so nothing says which host interface it was compiled against. Build "
                  "it with a CMake module target or tools/compile_snippet.py, which record "
                  "that, and it loads into this running process when its headers match. Load "
                  "it with acceptUnchecked to take it without the comparison")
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
    // Reported, never decisive: the build a module was compiled in says
    // nothing the interface does not.
    if (auto report = reinterpret_cast<const char* (*)()>(
            ::dlsym(handle, "runtime_agent_target_build_id"));
        report != nullptr && report() != nullptr) {
        buildId = QString::fromLatin1(report());
    }
    stamped = decided.by != QLatin1String("unchecked");
    if (!stamped) {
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
    if (LoadedModule* existing = moduleForHandle(module->handle); existing != nullptr) {
        closeUnadopted(module->handle);
        return existing;
    }

    const quint64 id = module->id;
    LoadedModule* const stored = module.get();
    m_modules.emplace(id, std::move(module));
    m_modulesByHandle.emplace(stored->handle, stored);
    return stored;
}

ModuleRegistry::LoadedModule* ModuleRegistry::loadSnippet(const QString& path,
                                                           QString& error,
                                                           const Acceptance& accept)
{
    QString buildId;
    bool stamped = false;
    Admission admission;
    void* handle = open(path, buildId, stamped, error, accept, &admission);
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

    // A descriptor is versioned by struct_size: every field up to release is
    // required, and a field appended after it is read only when struct_size
    // covers it, so a module built before that field still loads.
    const RuntimeAgentSnippet* descriptor = init();
    if (descriptor == nullptr
        || descriptor->abi_version != RUNTIME_AGENT_ABI
        || descriptor->struct_size < offsetof(RuntimeAgentSnippet, executor_utf8)
        || descriptor->run == nullptr) {
        error = QStringLiteral("invalid RuntimeAgentSnippet descriptor");
        closeUnadopted(handle);
        return nullptr;
    }

    auto module = std::make_unique<LoadedModule>();
    module->id = nextId();
    module->path = QFileInfo(path).absoluteFilePath();
    module->name = QString::fromUtf8(descriptor->name_utf8 != nullptr
                                         ? descriptor->name_utf8
                                         : "unnamed snippet");
    module->kind = QStringLiteral("snippet");
    module->handle = handle;
    module->snippet = descriptor;
    module->descriptor = descriptor;
    module->targetBuildId = buildId;
    module->stamped = stamped;
    module->admittedBy = admission.by;
    module->interfaceCompared = admission.compared;
    module->acceptedHeaders = admission.accepted;
    if (descriptor->struct_size >= offsetof(RuntimeAgentSnippet, executor_utf8) + sizeof(const char*)
        && descriptor->executor_utf8 != nullptr) {
        module->declaredExecutor = QString::fromUtf8(descriptor->executor_utf8);
    }
    return adopt(std::move(module));
}

ModuleRegistry::LoadedModule* ModuleRegistry::module(const quint64 id) const
{
    const auto it = m_modules.find(id);
    return it != m_modules.end() ? it->second.get() : nullptr;
}

ModuleRegistry::LoadedModule* ModuleRegistry::moduleForHandle(void* const handle) const
{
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
        {QStringLiteral("handle"), pointerString(module.handle)},
        // A stamped module's interface agrees with the running executable's,
        // except for any acceptedHeaders; admittedBy says how it was let in.
        {QStringLiteral("stamped"), module.stamped},
        {QStringLiteral("admittedBy"), module.admittedBy},
        {QStringLiteral("interfaceHeadersCompared"), module.interfaceCompared},
        {QStringLiteral("acceptedHeaders"), QJsonArray::fromStringList(module.acceptedHeaders)},
        {QStringLiteral("declaresRelease"), module.declaresRelease()},
        // The executor the module's descriptor declares, which run and release
        // keep to; null when it declares none.
        {QStringLiteral("declaredExecutor"), module.declaredExecutor.isEmpty()
             ? QJsonValue() : QJsonValue(module.declaredExecutor)},
        {QStringLiteral("hadSuccessfulRun"), module.hadSuccessfulRun},
        {QStringLiteral("hadAttemptedRun"), module.hadAttemptedRun},
    };
    if (!module.targetBuildId.isEmpty()) {
        json.insert(QStringLiteral("targetBuildId"), module.targetBuildId);
    }
    if (module.hadSuccessfulRun) {
        json.insert(QStringLiteral("lastExecutor"), module.lastExecutor);
        json.insert(QStringLiteral("lastTargetAlive"), !module.lastTarget.isNull());
    }
    if (module.hadAttemptedRun) {
        json.insert(QStringLiteral("lastAttemptedExecutor"), module.lastAttemptedExecutor);
        // Same diagnosis the successful record offers: a release resolving
        // through this record fails when the object is gone, and a caller can
        // see that coming instead of being told after the fact.
        json.insert(QStringLiteral("lastAttemptedTargetAlive"),
                    !module.lastAttemptedTarget.isNull());
    }
    return json;
}

QJsonArray ModuleRegistry::list() const
{
    QJsonArray array;
    for (const auto& [id, module] : m_modules) {
        array.append(describe(*module));
    }
    return array;
}

} // namespace runtime_agent
