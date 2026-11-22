#include "agent/module_registry.h"

#define ModuleRegistry HistoricalModuleRegistry
#define ModuleAcceptance HistoricalModuleAcceptance
#include "registry-migration/history/agent/module_registry.h"
#undef ModuleAcceptance
#undef ModuleRegistry

#include <QCoreApplication>
#include <QEvent>
#include <QFile>
#include <QTemporaryDir>

#include <dlfcn.h>

#include <future>
#include <map>
#include <mutex>
#include <thread>
#include <variant>
#include <vector>

#if defined(__SANITIZE_ADDRESS__)
#include <sanitizer/asan_interface.h>
#endif

namespace {
using OldRegistry = runtime_agent::HistoricalModuleRegistry;
using NewRegistry = runtime_agent::ModuleRegistry;
using Old = OldRegistry::LoadedModule;
using New = NewRegistry::LoadedModule;
using Record = std::variant<Old*, New*>;

#define CHECK(condition) do { if (!(condition)) qFatal("line %d: %s", __LINE__, #condition); } while (false)

// Both records use the real registry's descriptor pointer and Qt member types.
// Assignments retain their C++ lifetimes, including the QPointer registrations.
std::unique_ptr<New> convert(const Old& old)
{
    return std::make_unique<New>(New{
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

// This owner is private to the fixture. The real registry's raw pointers are
// usable through a borrow; a retained context has a stable address, but its
// record pointer is read through the same admission check as a new invocation.
class Owner {
public:
    struct Context { const quint64 id; Record record; };
    struct Borrow {
        Owner& owner;
        Record record;
        Borrow(Owner& owner, Record record) : owner(owner), record(record) {}
        Borrow(const Borrow&) = delete;
        ~Borrow()
        {
            std::lock_guard lock(owner.mutex);
            --owner.active;
        }
    };
    enum class Outcome { Busy, Failed, Published, AlreadyPublished };

    Context& adoptOld(std::unique_ptr<Old> record)
    {
        const auto id = record->id;
        return *contexts.emplace(id, std::make_unique<Context>(Context{id, old->adopt(std::move(record))})).first->second;
    }

    Context& adoptNew(std::unique_ptr<New> record)
    {
        const auto id = record->id;
        return *contexts.emplace(id, std::make_unique<Context>(Context{id, current->adopt(std::move(record))})).first->second;
    }

    std::shared_ptr<Borrow> borrow(const Context& context)
    {
        std::lock_guard lock(mutex);
        auto lease = std::make_shared<Borrow>(*this, context.record);
        ++active;
        return lease;
    }

    Outcome migrate(bool failBeforePublication = false)
    {
        std::lock_guard lock(mutex);
        if (active != 0) return Outcome::Busy;
        if (!old) return Outcome::AlreadyPublished;
        CHECK(!current);
        auto staged = std::make_unique<NewRegistry>();
        std::vector<std::pair<Context*, New*>> rebind;
        for (const QJsonValue value : old->list()) {
            const auto id = value.toObject().value(QStringLiteral("id")).toString().toULongLong();
            const auto* original = old->module(id);
            CHECK(original && old->moduleForHandle(original->handle) == original);
            // adopt builds both indexes; it does not take another loader
            // reference for a new handle, and registry destruction does not
            // close an adopted handle.
            New* replacement = staged->adopt(convert(*original));
            CHECK(staged->module(id) == replacement && staged->moduleForHandle(original->handle) == replacement);
            if (auto it = contexts.find(id); it != contexts.end()) rebind.emplace_back(it->second.get(), replacement);
            if (failBeforePublication) return Outcome::Failed;
        }
        // After this point all operations are non-throwing and admission is
        // still closed. Readers see either all old records or all new ones.
        static_assert(noexcept(std::declval<Record&>() = std::declval<New*>()));
        current = std::move(staged);
        for (const auto& [context, replacement] : rebind) context->record = replacement;
        // Typed destruction, then allocation release, through the old owner.
        // After publication we do not save a reverse copy of the old records.
        old.reset();
        return Outcome::Published;
    }

    std::unique_ptr<OldRegistry> old = std::make_unique<OldRegistry>();
    std::unique_ptr<NewRegistry> current;

private:
    std::map<quint64, std::unique_ptr<Context>> contexts;
    std::mutex mutex;
    std::size_t active = 0;
};

void* openModule(const QString& path)
{
    void* handle = ::dlopen(QFile::encodeName(path).constData(), RTLD_NOW | RTLD_LOCAL);
    CHECK(handle);
    return handle;
}

std::unique_ptr<Old> oldRecord(void* handle, const QString& path,
                               const RuntimeAgentSnippet* snippet, QObject* last, QObject* attempted)
{
    return std::make_unique<Old>(Old{
        .id = NewRegistry::nextId(), .path = path, .name = QStringLiteral("historical record"),
        .kind = QStringLiteral("snippet"), .handle = handle, .snippet = snippet, .descriptor = snippet,
        .lastExecutor = QStringLiteral("old-success"), .lastTarget = last, .hadSuccessfulRun = true,
        .lastAttemptedExecutor = QStringLiteral("old-attempt"), .lastAttemptedTarget = attempted,
        .hadAttemptedRun = true, .targetBuildId = QString::number(0xf0369bc, 16), .stamped = true,
        .admittedBy = QStringLiteral("accepted"), .interfaceCompared = 17,
        .acceptedHeaders = {QStringLiteral("source:some_header.h"), QStringLiteral("source:another_header.h")},
        .declaredExecutor = QStringLiteral("object"),
    });
}

void checkSaved(const New& record, quint64 id, void* handle, const QString& path,
                const RuntimeAgentSnippet* snippet, QObject* target, QObject* attempted)
{
    CHECK(record.id == id && record.handle == handle && record.path == path);
    CHECK(record.name == QStringLiteral("historical record") && record.kind == QStringLiteral("snippet"));
    CHECK(record.snippet == snippet && record.descriptor == snippet && record.declaresRelease());
    CHECK(record.lastExecutor == QStringLiteral("invoked") && record.lastTarget == target && record.hadSuccessfulRun);
    CHECK(record.lastAttemptedExecutor == QStringLiteral("invoked") && record.lastAttemptedTarget == attempted
          && record.hadAttemptedRun);
    CHECK(record.admittedBy == QStringLiteral("accepted") && record.interfaceCompared == 17);
    CHECK(record.acceptedHeaders == QStringList({QStringLiteral("source:some_header.h"),
                                                  QStringLiteral("source:another_header.h")}));
    CHECK(record.declaredExecutor == QStringLiteral("object") && !record.replacement());
}

void checkFreed(const void* address)
{
#if defined(__SANITIZE_ADDRESS__)
    CHECK(__asan_address_is_poisoned(address));
#else
    (void)address;
#endif
}
} // namespace

int main(int argc, char** argv)
{
    QCoreApplication application(argc, argv);
    CHECK(argc == 2);
    CHECK(sizeof(Old) == 312 && sizeof(New) == 280);
    QTemporaryDir files;
    CHECK(files.isValid());
    const auto original = QString::fromLocal8Bit(argv[1]);
    const auto second = files.filePath(QStringLiteral("second.so"));
    const auto third = files.filePath(QStringLiteral("third.so"));
    CHECK(QFile::copy(original, second) && QFile::copy(original, third));
    void* handles[] = {openModule(original), openModule(second), openModule(third)};
    CHECK(handles[0] != handles[1] && handles[1] != handles[2] && handles[0] != handles[2]);
    unsigned calls = 0;
    const RuntimeAgentReplacement replacement{"fixture", nullptr, nullptr, nullptr};
    const RuntimeAgentSnippet prefix{
        RUNTIME_AGENT_ABI, offsetof(RuntimeAgentSnippet, replacement), "prefix",
        [](const RuntimeAgentHost* host) { ++*static_cast<unsigned*>(host->invocation_context); },
        [](const RuntimeAgentHost*) {}, "object", &replacement,
    };
    auto target = std::make_unique<QObject>();
    auto gone = std::make_unique<QObject>();
    unsigned destroyed = 0;
    QObject::connect(target.get(), &QObject::destroyed, [&] { ++destroyed; });
    QPointer<QObject> observer = target.get();
    const int patchDescriptor = 7;
    const void* lastAllocation = nullptr;
    {
        Owner owner;
        auto& context = owner.adoptOld(oldRecord(handles[0], original, &prefix, target.get(), target.get()));
        auto patch = oldRecord(handles[1], second, nullptr, gone.get(), target.get());
        patch->kind = QStringLiteral("entry patch");
        patch->descriptor = &patchDescriptor;
        auto& other = owner.adoptOld(std::move(patch));
        auto* before = std::get<Old*>(context.record);
        const void* oldAddress = before;
        const void* otherAddress = std::get<Old*>(other.record);
        gone.reset();
        CHECK(std::get<Old*>(other.record)->lastTarget.isNull());
        CHECK(owner.old->module(context.id) == before && owner.old->moduleForHandle(handles[0]) == before);

        auto invocation = owner.borrow(context);
        CHECK(owner.migrate() == Owner::Outcome::Busy); // reserved, not yet entered
        std::promise<void> entered, resume;
        auto mayFinish = resume.get_future();
        std::thread executor([&, invocation = std::move(invocation)] {
            auto* module = std::get<Old*>(invocation->record);
            CHECK(module == before && module->lastExecutor == QStringLiteral("old-success"));
            entered.set_value();
            mayFinish.get();
            RuntimeAgentHost host{};
            host.invocation_context = &calls;
            module->snippet->run(&host);
            CHECK(QMetaObject::invokeMethod(&application, [&, invocation = std::move(invocation)] {
                auto* finishing = std::get<Old*>(invocation->record);
                finishing->lastExecutor = finishing->lastAttemptedExecutor = QStringLiteral("invoked");
                CHECK(finishing == before);
            }, Qt::QueuedConnection));
        });
        entered.get_future().get();
        CHECK(owner.migrate() == Owner::Outcome::Busy); // executing off-thread
        resume.set_value();
        executor.join();
        CHECK(owner.migrate() == Owner::Outcome::Busy); // completion queued on owner thread
        QCoreApplication::sendPostedEvents(&application, QEvent::MetaCall);
        CHECK(calls == 1 && before->lastExecutor == QStringLiteral("invoked"));

        // A callback using a retained context is a reader even when the
        // invocation queue is empty.
        {
            auto retainedCallback = owner.borrow(other);
            CHECK(std::get<Old*>(retainedCallback->record)->id == other.id);
            CHECK(owner.migrate() == Owner::Outcome::Busy);
        }
        CHECK(owner.migrate(true) == Owner::Outcome::Failed);
        CHECK(!owner.current && std::get<Old*>(context.record) == before);
        CHECK(owner.old->module(context.id) == before && owner.old->moduleForHandle(handles[0]) == before);
        CHECK(owner.old->module(other.id) == std::get<Old*>(other.record));
        CHECK(owner.old->moduleForHandle(handles[1]) == std::get<Old*>(other.record));
        CHECK(before->targetBuildId == QStringLiteral("f0369bc") && before->stamped && observer);
        CHECK(destroyed == 0);
        CHECK(owner.migrate() == Owner::Outcome::Published);
        CHECK(!owner.old && owner.migrate() == Owner::Outcome::AlreadyPublished);
        checkFreed(oldAddress);
        checkFreed(otherAddress);
        auto* after = std::get<New*>(context.record);
        auto* secondRecord = std::get<New*>(other.record);
        CHECK(after == owner.current->module(context.id) && after == owner.current->moduleForHandle(handles[0]));
        CHECK(secondRecord == owner.current->module(other.id) && secondRecord == owner.current->moduleForHandle(handles[1]));
        CHECK(secondRecord->lastTarget.isNull() && secondRecord->lastAttemptedTarget == target.get());
        CHECK(secondRecord->lastExecutor == QStringLiteral("old-success"));
        CHECK(secondRecord->lastAttemptedExecutor == QStringLiteral("old-attempt"));
        CHECK(secondRecord->kind == QStringLiteral("entry patch") && !secondRecord->snippet);
        CHECK(secondRecord->descriptor == &patchDescriptor && !secondRecord->declaresRelease());
        checkSaved(*after, context.id, handles[0], original, &prefix, target.get(), target.get());
        {
            auto later = owner.borrow(context);
            CHECK(std::get<New*>(later->record) == after);
            RuntimeAgentHost host{};
            host.invocation_context = &calls;
            after->snippet->run(&host);
        }
        CHECK(calls == 2);
        // Destroying the target still clears both copied weak pointers.
        target.reset();
        CHECK(destroyed == 1 && observer.isNull() && secondRecord->lastAttemptedTarget.isNull());
        checkSaved(*after, context.id, handles[0], original, &prefix, nullptr, nullptr);

        auto added = std::make_unique<New>();
        added->id = NewRegistry::nextId();
        added->path = third;
        added->handle = handles[2];
        const auto init = reinterpret_cast<RuntimeAgentSnippetInit>(
            ::dlsym(added->handle, "runtime_agent_snippet_init"));
        CHECK(init);
        const RuntimeAgentSnippet* descriptor = init();
        added->snippet = descriptor;
        auto& newContext = owner.adoptNew(std::move(added));
        auto* created = std::get<New*>(newContext.record);
        CHECK(newContext.id > context.id && newContext.id > other.id);
        CHECK(created == owner.current->module(newContext.id) && created == owner.current->moduleForHandle(handles[2]));
        CHECK(created->snippet == descriptor && owner.current->list().size() == 3);
        lastAllocation = created;

        // The real registry must keep both indexes and the original loader
        // reference when a second dlopen returns the same handle.
        auto duplicate = std::make_unique<New>();
        duplicate->id = NewRegistry::nextId();
        duplicate->handle = openModule(original);
        CHECK(duplicate->handle == handles[0]);
        CHECK(owner.current->adopt(std::move(duplicate)) == after);
        CHECK(owner.current->list().size() == 3 && owner.current->module(context.id) == after);
    }
    checkFreed(lastAllocation);
    const QString paths[] = {original, second, third};
    for (int index = 0; index < 3; ++index) {
        CHECK(::dlsym(handles[index], "runtime_agent_snippet_init"));
        CHECK(::dlclose(handles[index]) == 0);
        CHECK(!::dlopen(QFile::encodeName(paths[index]).constData(), RTLD_NOW | RTLD_NOLOAD));
    }
}
