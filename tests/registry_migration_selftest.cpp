#include "agent/historical_module_handover.h"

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
#include <mutex>
#include <stdexcept>
#include <thread>

#if defined(__SANITIZE_ADDRESS__)
#include <sanitizer/asan_interface.h>
#endif

namespace {
using OldRegistry = runtime_agent::HistoricalModuleRegistry;
using NewRegistry = runtime_agent::ModuleRegistry;
using Old = OldRegistry::LoadedModule;
using New = NewRegistry::LoadedModule;
using Handover = runtime_agent::HistoricalModuleHandover<OldRegistry>;

#define CHECK(condition) do { if (!(condition)) qFatal("line %d: %s", __LINE__, #condition); } while (false)

// Represent the old callback's pointer access and the new callback's slot
// access separately. The artifact check identifies the actual old readers.
struct OldContext {
    std::shared_ptr<int> lifetime;
    const Old* module;
};
static_assert(offsetof(OldContext, module) == 0x10);

quint64 oldCallbackId(const OldContext& context)
{
    return context.module->id;
}

class OldReaders {
public:
    struct Borrow {
        OldReaders& readers;
        Old* record;
        Borrow(OldReaders& readers, Old* record) : readers(readers), record(record) {}
        Borrow(const Borrow&) = delete;
        ~Borrow()
        {
            std::lock_guard lock(readers.mutex);
            --readers.active;
        }
    };

    std::shared_ptr<Borrow> borrow(Old* record)
    {
        std::lock_guard lock(mutex);
        CHECK(!closed);
        auto lease = std::make_shared<Borrow>(*this, record);
        ++active;
        return lease;
    }

    void closeWriters()
    {
        std::lock_guard lock(mutex);
        if (!closed) ++epoch;
        closed = true;
    }

    Handover::Access access()
    {
        std::lock_guard lock(mutex);
        return {closed && active == 0 ? epoch : 0, readersDrained};
    }

    void finishReaders()
    {
        std::lock_guard lock(mutex);
        readersDrained = true;
    }

    void reopen()
    {
        std::lock_guard lock(mutex);
        closed = false;
    }

private:
    std::mutex mutex;
    std::size_t active = 0;
    std::uint64_t epoch = 0;
    bool closed = false;
    bool readersDrained = false;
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
        .id = OldRegistry::nextId(), .path = path, .name = QStringLiteral("historical record"),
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
        auto history = std::make_unique<OldRegistry>();
        std::unique_ptr<NewRegistry> current;
        OldReaders readers;
        Handover handover(*history, &OldRegistry::nextId, current, [&] { return readers.access(); });
        QString error;
        const NewRegistry::Validator accept = [](const QJsonArray&, QString&) { return true; };
        CHECK(handover.retire(&history) == Handover::Retirement::NotPublished);
        auto* before = history->adopt(oldRecord(handles[0], original, &prefix, target.get(), target.get()));
        const auto id = before->id;
        auto patch = oldRecord(handles[1], second, nullptr, gone.get(), target.get());
        patch->kind = QStringLiteral("entry patch");
        patch->descriptor = &patchDescriptor;
        auto* originalPatch = history->adopt(std::move(patch));
        const auto otherId = originalPatch->id;
        auto context = std::make_unique<OldContext>(OldContext{std::make_shared<int>(0), before});
        auto other = std::make_unique<OldContext>(OldContext{context->lifetime, originalPatch});
        const void* oldAddress = before;
        const void* otherAddress = originalPatch;
        gone.reset();
        CHECK(originalPatch->lastTarget.isNull());
        CHECK(history->module(id) == before && history->moduleForHandle(handles[0]) == before);

        auto invocation = readers.borrow(before);
        readers.closeWriters();
        CHECK(handover.prepare(error) == Handover::Stage::Busy); // queued
        std::promise<void> entered, resume;
        auto mayFinish = resume.get_future();
        std::thread executor([&, invocation = std::move(invocation)] {
            auto* module = invocation->record;
            CHECK(module == before && module->lastExecutor == QStringLiteral("old-success"));
            entered.set_value();
            mayFinish.get();
            RuntimeAgentHost host{};
            host.invocation_context = &calls;
            module->snippet->run(&host);
            CHECK(QMetaObject::invokeMethod(&application, [&, invocation = std::move(invocation)] {
                auto* finishing = invocation->record;
                finishing->lastExecutor = finishing->lastAttemptedExecutor = QStringLiteral("invoked");
                CHECK(finishing == before);
            }, Qt::QueuedConnection));
        });
        entered.get_future().get();
        CHECK(handover.prepare(error) == Handover::Stage::Busy); // active
        resume.set_value();
        executor.join();
        CHECK(handover.prepare(error) == Handover::Stage::Busy); // posted completion
        QCoreApplication::sendPostedEvents(&application, QEvent::MetaCall);
        CHECK(calls == 1 && before->lastExecutor == QStringLiteral("invoked"));
        CHECK(readers.access().writerEpoch != 0);

        // Break the second index lookup by changing the handle on the record
        // listed last. Staging must destroy the copy it already made without
        // consuming any installed loader reference or changing the selection.
        const auto last = history->list().last().toObject().value(QStringLiteral("id")).toString().toULongLong();
        auto* inconsistent = history->module(last);
        CHECK(inconsistent);
        void* savedHandle = inconsistent->handle;
        inconsistent->handle = handles[2];
        CHECK(handover.prepare(error) == Handover::Stage::Failed && !error.isEmpty());
        inconsistent->handle = savedHandle;
        CHECK(handover.publish(accept, error) == Handover::Publication::Refused && !error.isEmpty());
        CHECK(!current && context->module == before && oldCallbackId(*context) == id);
        CHECK(history->module(id) == before && history->moduleForHandle(handles[0]) == before);
        CHECK(history->module(otherId) == originalPatch && history->moduleForHandle(handles[1]) == originalPatch);
        CHECK(before->targetBuildId == QStringLiteral("f0369bc") && before->stamped && observer);
        CHECK(destroyed == 0);

        CHECK(handover.prepare(error) == Handover::Stage::Ready && error.isEmpty());
        readers.reopen();
        CHECK(handover.publish(accept, error) == Handover::Publication::Refused && !error.isEmpty());
        CHECK(!current && oldCallbackId(*other) == otherId);
        {
            auto writableAgain = readers.borrow(before);
            writableAgain->record->lastAttemptedExecutor = QStringLiteral("changed after refusal");
        }
        readers.closeWriters();
        CHECK(handover.publish(accept, error) == Handover::Publication::Refused);
        CHECK(handover.prepare(error) == Handover::Stage::Ready);
        readers.reopen();
        readers.closeWriters();
        CHECK(handover.publish(accept, error) == Handover::Publication::Refused); // stale drain epoch
        CHECK(!current && history->module(id) == before && oldCallbackId(*context) == id);
        CHECK(handover.prepare(error) == Handover::Stage::Ready);
        // A competing selection is independent of the staged candidate. A
        // refused switch must not replace it or alter the historical owner.
        current = std::make_unique<NewRegistry>(&OldRegistry::nextId);
        auto competing = std::make_unique<New>();
        const auto competingId = current->allocateId();
        competing->id = competingId;
        competing->handle = handles[2];
        const auto* selected = current->adopt(std::move(competing));
        CHECK(handover.publish(accept, error) == Handover::Publication::Refused);
        CHECK(current->module(competingId) == selected && current->moduleForHandle(handles[2]) == selected);
        CHECK(history->module(id) == before && oldCallbackId(*context) == id);
        current.reset(); // The fixture did not dispatch calls to this selection.
        CHECK(handover.prepare(error) == Handover::Stage::Ready);

        std::promise<void> legacyEntered, legacyMayFinish;
        auto legacyWait = legacyMayFinish.get_future();
        std::thread legacyCallback([&] {
            const auto* old = context->module;
            legacyEntered.set_value();
            legacyWait.get();
            CHECK(context->module == old && oldCallbackId(*context) == id);
        });
        legacyEntered.get_future().get();
        CHECK(handover.publish(accept, error) == Handover::Publication::Published && error.isEmpty());
        CHECK(current && handover.publish(accept, error) == Handover::Publication::AlreadyPublished);

        CHECK(handover.retire(&history) == Handover::Retirement::ReadersRemain);
        CHECK(history->module(id) == context->module && oldCallbackId(*context) == id);
        CHECK(history->module(otherId) == other->module && oldCallbackId(*other) == otherId);
        auto* after = current->module(id);
        auto* secondRecord = current->module(otherId);
        CHECK(after == current->moduleForHandle(handles[0]));
        CHECK(secondRecord == current->moduleForHandle(handles[1]));
        CHECK(secondRecord->lastTarget.isNull() && secondRecord->lastAttemptedTarget == target.get());
        CHECK(secondRecord->lastExecutor == QStringLiteral("old-success"));
        CHECK(secondRecord->lastAttemptedExecutor == QStringLiteral("old-attempt"));
        CHECK(secondRecord->kind == QStringLiteral("entry patch") && !secondRecord->snippet);
        CHECK(secondRecord->descriptor == &patchDescriptor && !secondRecord->declaresRelease());
        CHECK(after->lastAttemptedExecutor == QStringLiteral("changed after refusal"));
        {
            const auto* slot = current->slot(id);
            const auto later = current->borrowForCallback(slot);
            CHECK(later && slot->get() == after && (*slot)->id == oldCallbackId(*context));
            RuntimeAgentHost host{};
            host.invocation_context = &calls;
            (*slot)->snippet->run(&host);
            after->lastAttemptedExecutor = QStringLiteral("invoked");
        }
        CHECK(calls == 2);
        // New writes do not update the old records. The records stay alive
        // for immutable legacy callback attribution, not as a rollback copy.
        CHECK(before->lastAttemptedExecutor == QStringLiteral("changed after refusal"));
        checkSaved(*after, id, handles[0], original, &prefix, target.get(), target.get());
        target.reset();
        CHECK(destroyed == 1 && observer.isNull() && secondRecord->lastAttemptedTarget.isNull());
        CHECK(before->lastTarget.isNull() && originalPatch->lastAttemptedTarget.isNull());
        checkSaved(*after, id, handles[0], original, &prefix, nullptr, nullptr);

        legacyMayFinish.set_value();
        legacyCallback.join();
        context.reset();
        other.reset();
        readers.finishReaders();
        CHECK(handover.retire() == Handover::Retirement::Retained);
        std::unique_ptr<OldRegistry> wrongOwner;
        CHECK(handover.retire(&wrongOwner) == Handover::Retirement::WrongOwner);
        CHECK(handover.retire(&history) == Handover::Retirement::Destroyed);
        CHECK(!history);
        checkFreed(oldAddress);
        checkFreed(otherAddress);

        auto added = std::make_unique<New>();
        added->id = current->allocateId();
        added->path = third;
        added->handle = handles[2];
        const auto init = reinterpret_cast<RuntimeAgentSnippetInit>(
            ::dlsym(added->handle, "runtime_agent_snippet_init"));
        CHECK(init);
        const RuntimeAgentSnippet* descriptor = init();
        added->snippet = descriptor;
        const auto newId = added->id;
        auto* created = current->adopt(std::move(added));
        CHECK(newId > id && newId > otherId);
        CHECK(created == current->module(newId) && created == current->moduleForHandle(handles[2]));
        CHECK(created->snippet == descriptor && current->list().size() == 3);
        lastAllocation = created;

        // The real registry must keep both indexes and the original loader
        // reference when a second dlopen returns the same handle.
        auto duplicate = std::make_unique<New>();
        duplicate->id = current->allocateId();
        duplicate->handle = openModule(original);
        CHECK(duplicate->handle == handles[0]);
        CHECK(current->adopt(std::move(duplicate)) == after);
        CHECK(current->list().size() == 3 && current->module(id) == after);
    }
    checkFreed(lastAllocation);
    const QString paths[] = {original, second, third};
    for (int index = 0; index < 3; ++index) {
        CHECK(::dlsym(handles[index], "runtime_agent_snippet_init"));
        CHECK(::dlclose(handles[index]) == 0);
        CHECK(!::dlopen(QFile::encodeName(paths[index]).constData(), RTLD_NOW | RTLD_NOLOAD));
    }

    // Exercise the production selector used by RuntimeAgent and CubePatches,
    // independently of the destroyable owners tested above.
    auto& fallback = NewRegistry::instance();
    OldRegistry history;
    void* retainedHandle = openModule(original);
    auto* retained = history.adopt(oldRecord(retainedHandle, original, &prefix, nullptr, nullptr));
    const auto retainedId = retained->id;
    const OldContext retainedContext{std::make_shared<int>(0), retained};
    OldReaders oldWriters;
    oldWriters.closeWriters();
    Handover handover(history, &OldRegistry::nextId, [&] { return oldWriters.access(); });
    QString error;
    CHECK(handover.prepare(error) == Handover::Stage::Ready);
    const auto validate = [&](const QJsonArray& current, QString&) {
        auto& candidate = NewRegistry::instance();
        CHECK(&candidate != &fallback && !candidate.borrow());
        CHECK(!candidate.borrowForCallback(candidate.slot(retainedId)));
        CHECK(current.size() == 1 && history.module(retainedId) == retained);
        CHECK(retainedContext.module == retained && oldCallbackId(retainedContext) == retainedId);
        return true;
    };
    // An immutable historical callback can outlive both attempts. Its
    // record is not part of the staged registry or the writer drain.
    std::promise<void> readerEntered, readerMayFinish;
    auto finish = readerMayFinish.get_future();
    std::thread reader([&] {
        const auto id = oldCallbackId(retainedContext);
        readerEntered.set_value();
        finish.get();
        CHECK(oldCallbackId(retainedContext) == id && id == retainedId);
    });
    readerEntered.get_future().get();
    // A later participant in validation fails after the candidate became
    // visible. The selector must restore the old owner before writers resume.
    CHECK(handover.publish([&](const QJsonArray& current, QString& why) -> bool {
        validate(current, why);
        throw std::runtime_error("dependent state validation failed");
    }, error) == Handover::Publication::Refused);
    CHECK(error == QStringLiteral("dependent state validation failed"));
    CHECK(!NewRegistry::historicalSelection() && &NewRegistry::instance() == &fallback);
    CHECK(history.module(retainedId) == retained && oldCallbackId(retainedContext) == retainedId);
    oldWriters.reopen();
    {
        auto historicalWriter = oldWriters.borrow(retained);
        historicalWriter->record->lastExecutor = QStringLiteral("ran after rollback");
    }
    oldWriters.closeWriters();
    CHECK(handover.prepare(error) == Handover::Stage::Ready);
    CHECK(handover.publish(validate, error) == Handover::Publication::Published);
    auto& committed = NewRegistry::instance();
    const auto borrow = committed.borrow();
    CHECK(borrow && history.module(retainedId) == retained && oldCallbackId(retainedContext) == retainedId);
    const auto* converted = committed.module(retainedId);
    CHECK(converted && converted->lastExecutor == QStringLiteral("ran after rollback"));
    const auto issuedByOriginal = OldRegistry::nextId();
    auto* created = committed.loadSnippet(third, error, NewRegistry::Acceptance{.unchecked = true});
    CHECK(created && created->id == issuedByOriginal + 1 && committed.module(created->id) == created);
    CHECK(handover.retire() == Handover::Retirement::ReadersRemain);
    readerMayFinish.set_value();
    reader.join();
    oldWriters.finishReaders();
    CHECK(handover.retire() == Handover::Retirement::Retained);

}
