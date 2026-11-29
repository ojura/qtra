// This test checks what destroying the agent does to module code that is still
// running.
//
// An executor runs a snippet where the application chooses, including on a
// thread of its own. So a snippet can be inside its run entry point at the
// moment the agent is destroyed, holding a host whose callbacks reach agent
// state. Freeing that state under running module code is worse than waiting
// for the code to finish, so destruction waits.
//
// The test is a binary of its own: it destroys an agent and races threads
// against the destruction, and other tests should not share a process that has
// done that.

#include "agent/module_registry.h"
#include "agent/runtime_agent.h"

#include <QCoreApplication>
#include <QEvent>
#include <QFile>
#include <QLocalSocket>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <dlfcn.h>
#include <sys/stat.h>
#include <memory>
#include <semaphore>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace {

int failures = 0;

void check(const bool condition, const char* what)
{
    if (!condition) {
        std::printf("  FAIL %s\n", what);
        ++failures;
        return;
    }
    std::printf("  ok   %s\n", what);
}

// The functions exported by the module so this test can run the race.
using BoolEntry = bool (*)();
using VoidEntry = void (*)();

// The process log is captured so the test can see that the call made after
// teardown reached it.
std::atomic<int> logLinesAfterTeardown{0};
std::atomic<bool> countingLog{false};
QtMessageHandler previousHandler = nullptr;
std::atomic<int> attributedRetainedLogs{0};
std::atomic<int> unattributedRetainedLogs{0};
std::atomic<int> attributedFinishLogs{0};
std::atomic<bool> holdRetainedLog{false};
std::atomic<bool> retainedLogEntered{false};
std::binary_semaphore releaseRetainedLog{0};

void captureMessages(QtMsgType type, const QMessageLogContext& context, const QString& text)
{
    if (countingLog.load(std::memory_order_acquire)
        && text.contains(QLatin1String("calling after teardown"))) {
        logLinesAfterTeardown.fetch_add(1, std::memory_order_release);
    }
    const bool attributed = text.startsWith(QLatin1String("[snippet:a module that runs until it is told to stop]"));
    if (text.contains(QLatin1String("calling after teardown"))) {
        (attributed ? attributedRetainedLogs : unattributedRetainedLogs).fetch_add(1);
        if (holdRetainedLog.exchange(false)) {
            retainedLogEntered.store(true);
            releaseRetainedLog.acquire();
        }
    }
    if (attributed && text.contains(QLatin1String("lifetime module finishing"))) {
        attributedFinishLogs.fetch_add(1);
    }
    if (previousHandler != nullptr) {
        previousHandler(type, context, text);
    }
}

bool until(const std::function<bool()>& ready, const bool processEvents = true)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        if (ready()) {
            return true;
        }
        if (processEvents) {
            QCoreApplication::processEvents();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

int registryMigration(const QString& ingressPath, const QString& modulePath, const quint64 id, void* handle, const BoolEntry isInside,
                      const VoidEntry release, const BoolEntry finished, const BoolEntry callAfter)
{
    using Registry = runtime_agent::ModuleRegistry;
    auto& registry = Registry::instance();
    auto hold = reinterpret_cast<VoidEntry>(::dlsym(handle, "lifetimeModuleHoldNext"));
    if (hold == nullptr) {
        return 1;
    }
    QObject root;
    RuntimeAgent agent(&root, QStringLiteral("/tmp/registry-lifetime-%1.sock").arg(::getpid()));
    std::function<void()> queued;
    int schedulingRefusals = 0;
    check(agent.registerExecutor(QStringLiteral("held"), [&](std::function<void()> call) {
        if (queued) {
            ++schedulingRefusals;
            return false;
        }
        queued = std::move(call);
        return true;
    }), "registered an executor whose queue the test controls");
    QString error;
    if (!agent.start(error)) {
        check(false, qPrintable(error));
        return 1;
    }
    QLocalSocket client;
    client.connectToServer(agent.socketName());
    if (!client.waitForConnected(5000)) {
        check(false, "connected to the registry fixture agent");
        return 1;
    }
    int requestId = 0;
    const QJsonObject runParams{{QStringLiteral("moduleId"), QString::number(id)},
                                {QStringLiteral("executor"), QStringLiteral("held")}};
    const auto send = [&](const QString& command, const QJsonObject& params = {}) {
        client.write(QJsonDocument(QJsonObject{{QStringLiteral("id"), ++requestId},
            {QStringLiteral("command"), command}, {QStringLiteral("params"), params}})
            .toJson(QJsonDocument::Compact) + '\n');
        client.flush();
        QJsonObject reply;
        if (!until([&] {
            while (client.canReadLine()) {
                auto message = QJsonDocument::fromJson(client.readLine()).object();
                if (message.value(QStringLiteral("id")) == requestId) {
                    reply = std::move(message);
                    return true;
                }
            }
            return false;
        })) {
            check(false, "received the fixture agent reply");
        }
        return reply;
    };
    const auto takeQueued = [&] { return std::exchange(queued, {}); };
    (void)send(QStringLiteral("snippet.run"), runParams);
    if (!queued) {
        check(false, "queued the seed invocation");
        return 1;
    }
    release();
    takeQueued()();
    check(finished(), "seed invocation installed a retained context");
    const int named = attributedRetainedLogs.load();
    check(callAfter() && attributedRetainedLogs.load() == named + 1,
          "an independent callback can read its record before drain");

    const Registry::Validator accept = [](const QJsonArray&, QString&) { return true; };
    {
        holdRetainedLog.store(true);
        std::thread retained([&] { (void)callAfter(); });
        const bool heldLog = until([] { return retainedLogEntered.load(); }, false);
        holdRetainedLog.store(false);
        auto logDrain = registry.beginMigration();
        const auto result = logDrain.tryPublish([](const Registry::LoadedModule&) {
            return std::unique_ptr<Registry::LoadedModule>{};
        }, accept, error);
        check(heldLog && result == Registry::Publish::Waiting,
              "an independent log holds a reference to its record before taking the agent lifetime lease");
        releaseRetainedLog.release();
        retained.join();
    }

    // A second real registry slot makes conversion fail after it has staged
    // one replacement. A shared QString lets the test observe retirement.
    const quint64 secondId = Registry::nextId();
    auto second = std::make_unique<Registry::LoadedModule>();
    second->id = secondId;
    second->name = QStringLiteral("retirement probe ") + QString::number(secondId);
    second->handle = ::dlopen(nullptr, RTLD_NOW);
    if (!second->handle) {
        return 1;
    }
    const QString probe = second->name;
    const Registry::Slot* slot = nullptr;
    std::uintptr_t oldAddress = 0;
    {
        const auto borrow = registry.borrow();
        (void)registry.adopt(std::move(second));
        slot = registry.slot(id);
        oldAddress = reinterpret_cast<std::uintptr_t>(slot->get());
    }
    check(!probe.isDetached(), "the original second record shares the test's string");

    hold();
    (void)send(QStringLiteral("snippet.run"), runParams);
    if (!queued) {
        check(false, "queued the invocation under test");
        return 1;
    }
    auto migration = registry.beginMigration();
    check(static_cast<bool>(migration), "began a nonblocking registry drain");
    int converted = 0;
    const Registry::Converter refuseSecond = [&](const Registry::LoadedModule& record) {
        if (++converted == 2) {
            return std::unique_ptr<Registry::LoadedModule>{};
        }
        return std::make_unique<Registry::LoadedModule>(record);
    };
    const auto waiting = [&] {
        return migration.tryPublish(refuseSecond, accept, error) == Registry::Publish::Waiting && converted == 0;
    };
    check(waiting(), "queued invocation holds the registry before native entry");
    const auto refused = send(QStringLiteral("snippet.run"), runParams);
    check(refused.value(QStringLiteral("error")).toObject().value(QStringLiteral("code"))
              == QStringLiteral("registry_draining"), "a new invocation is refused before scheduling");
    const int unnamed = unattributedRetainedLogs.load();
    check(callAfter() && unattributedRetainedLogs.load() == unnamed + 1,
          "a callback using the same retained context does not inherit a queued borrow");

    const int nested = attributedFinishLogs.load();
    std::thread worker(takeQueued());
    const bool active = until([&] { return isInside(); }, false);
    check(active && waiting(), "active invocation still holds the registry");
    check(callAfter() && unattributedRetainedLogs.load() == unnamed + 2,
          "an independent callback on the owner thread does not inherit the worker's borrow");
    release();
    worker.join();
    check(finished() && attributedFinishLogs.load() == nested + 1,
          "a nested logging callback on the executor retains its record during drain");
    check(waiting(), "completion queued back to the owner still holds the registry");
    QCoreApplication::sendPostedEvents(&agent, QEvent::MetaCall);
    check(migration.tryPublish(refuseSecond, accept, error) == Registry::Publish::Refused && converted == 2,
          "conversion failed after staging one record and reopened the registry");
    {
        const auto borrow = registry.borrow();
        const auto* old = registry.module(id);
        check(borrow && reinterpret_cast<std::uintptr_t>(old) == oldAddress && old->hadSuccessfulRun
                  && old->lastExecutor == QStringLiteral("held") && registry.moduleForHandle(handle) == old,
              "the original record, history and handle index survived the failed conversion");
    }
    check(!probe.isDetached(), "the refusal did not retire the original records");
    check(callAfter() && attributedRetainedLogs.load() == named + 3,
          "the retained context reads the old record again after refusal");

    const Registry::Converter copy = [](const Registry::LoadedModule& before) {
        auto replacement = std::make_unique<Registry::LoadedModule>(before);
        replacement->name.detach();
        return replacement;
    };
    const auto validateClosed = [&](const QJsonArray& snapshot, QString&) {
        check(snapshot.size() == 2 && reinterpret_cast<std::uintptr_t>(slot->get()) != oldAddress,
              "validation sees the candidate in the live registry owner");
        check(!registry.borrow(), "validation does not open ordinary admission");
        const auto reply = send(QStringLiteral("snippet.run"), runParams);
        check(reply.value(QStringLiteral("error")).toObject().value(QStringLiteral("code"))
                  == QStringLiteral("registry_draining"), "validation refuses a socket writer");
        const int logs = unattributedRetainedLogs.load();
        check(callAfter() && unattributedRetainedLogs.load() == logs + 1,
              "an independent retained callback cannot read the candidate during validation");
        return true;
    };
    const auto listedRecord = [&](const QJsonArray& rows) {
        for (const auto row : rows) {
            const auto record = row.toObject();
            if (record.value(QStringLiteral("id")).toString() == QString::number(id)) return record;
        }
        return QJsonObject{};
    };
    const auto listModules = [&] { return send(QStringLiteral("module.list")); };
    const auto beforeValidation = listedRecord(listModules().value(QStringLiteral("result")).toArray());
    check(!beforeValidation.isEmpty(), "the socket sees the original module record");
    const auto candidate = [&](const QString& attemptedExecutor) -> Registry::Converter {
        return [&, attemptedExecutor](const Registry::LoadedModule& before) {
            auto next = copy(before);
            if (before.id == id) next->lastAttemptedExecutor = attemptedExecutor;
            return next;
        };
    };
    const auto validateState = [&](const QJsonArray& snapshot, QString& why, const QString& attemptedExecutor) {
        validateClosed(snapshot, why);
        check(listedRecord(snapshot).value(QStringLiteral("lastAttemptedExecutor")).toString() == attemptedExecutor,
              "the validator observes the selected candidate's distinct state");
        check(listModules().value(QStringLiteral("error")).toObject().value(QStringLiteral("code"))
                  == QStringLiteral("registry_draining"),
              "the socket cannot read candidate state before validation accepts it");
    };
    auto rollback = registry.beginMigration();
    check(rollback.tryPublish(candidate(QStringLiteral("rejected")), [&](const QJsonArray& snapshot, QString& why) {
        validateState(snapshot, why, QStringLiteral("rejected"));
        why = QStringLiteral("fixture rejected the candidate");
        return false;
    }, error) == Registry::Publish::Refused && error == QStringLiteral("fixture rejected the candidate"),
          "validation can refuse before reopening writers");
    check(reinterpret_cast<std::uintptr_t>(slot->get()) == oldAddress && !probe.isDetached(),
          "failed validation restored the exact record without retiring it");
    check(callAfter() && attributedRetainedLogs.load() == named + 4,
          "rollback reopens the original record to independent callbacks");

    check(listedRecord(listModules().value(QStringLiteral("result")).toArray()) == beforeValidation,
          "after rollback the socket sees the original identity and state");

    auto commit = registry.beginMigration();
    check(commit.tryPublish(candidate(QStringLiteral("accepted")), [&](const QJsonArray& snapshot, QString& why) {
        validateState(snapshot, why, QStringLiteral("accepted"));
        return true;
    }, error) == Registry::Publish::Published,
          "a checked publication committed typed replacements and reopened admission");
    {
        const auto borrow = registry.borrow();
        const auto* after = registry.module(id);
        check(borrow && registry.slot(id) == slot && after == slot->get()
                  && reinterpret_cast<std::uintptr_t>(after) != oldAddress
                  && registry.moduleForHandle(handle) == after && after->hadSuccessfulRun
                  && after->lastExecutor == QStringLiteral("held"),
              "the stable slot and handle index reach the replacement with its run history");
    }
    auto expected = beforeValidation;
    expected.insert(QStringLiteral("lastAttemptedExecutor"), QStringLiteral("accepted"));
    check(listedRecord(listModules().value(QStringLiteral("result")).toArray()) == expected,
          "after retry the socket sees the same module identity with only the accepted state change");
    check(probe.isDetached(), "the old record was destroyed before the registry reopened");
    check(callAfter() && attributedRetainedLogs.load() == named + 5,
          "the same retained host callback now reads the replacement");
    // Exercise the ingress module on an application writer command:
    // fixture.patch.load is registered here in place of the cube's patch.load.
    int appLoads = 0;
    check(agent.registerCommand(QStringLiteral("fixture.patch.load"), {},
        [&](RuntimeAgent::Client client, const QJsonValue& id, const QJsonObject&) {
            ++appLoads;
            agent.sendSuccess(client, id, QJsonObject{});
        }), "registered the fixture app writer");
    const auto loaded = send(QStringLiteral("snippet.load"), {
        {QStringLiteral("path"), ingressPath}, {QStringLiteral("acceptUnchecked"), true}});
    const auto ingressId = loaded.value(QStringLiteral("result")).toObject().value(QStringLiteral("moduleId"));
    check(ingressId.isString(), "loaded the actual ingress module through the writer command");
    const auto install = send(QStringLiteral("snippet.run"), {
        {QStringLiteral("moduleId"), ingressId}, {QStringLiteral("request"), QJsonObject{
            {QStringLiteral("applicationWriters"), QJsonArray{QStringLiteral("fixture.patch.load")}}}}});
    check(install.value(QStringLiteral("result")).isObject(), "scheduled the cooperative ingress install");
    QJsonValue closedEpoch;
    const auto control = [&](const char* action) {
        QJsonObject params{{QStringLiteral("action"), QString::fromLatin1(action)}};
        if (std::string_view(action) == "open") params.insert(QStringLiteral("epoch"), closedEpoch);
        const auto response = send(QStringLiteral("registry.ingress"), params).value(QStringLiteral("result")).toObject();
        if (std::string_view(action) == "close") closedEpoch = response.value(QStringLiteral("epoch"));
        return response;
    };
    check(until([&] { return control("status").value(QStringLiteral("writers")).toArray().size() == 4; }),
          "all four writer layers are visible in status");
    const auto inProgress = [&] {
        return send(QStringLiteral("hello")).value(QStringLiteral("result")).toObject()
            .value(QStringLiteral("operationsInProgress")).toArray();
    };
    (void)send(QStringLiteral("fixture.patch.load"));
    check(appLoads == 1, "open ingress forwards the app writer");
    hold();
    (void)send(QStringLiteral("snippet.release"), runParams);
    check(queued && inProgress().size() == 1, "the old Release occupies its own executor lifetime");
    (void)send(QStringLiteral("snippet.run"), runParams); // the executor rejects a second request
    check(schedulingRefusals == 1 && inProgress().size() == 1,
          "scheduling failure finishes without leaving a second operation pending");
    const auto closed = control("close");
    check(closed.value(QStringLiteral("closed")).toBool() && closed.value(QStringLiteral("forwarding")).toInt(-1) == 0,
          "closing the ingress stops request forwarding");
    for (const auto& [name, params] : std::vector<std::pair<QString, QJsonObject>>{
             {QStringLiteral("snippet.load"), {{QStringLiteral("path"), ingressPath}}},
             {QStringLiteral("fixture.patch.load"), {}}, {QStringLiteral("snippet.run"), runParams},
             {QStringLiteral("snippet.release"), runParams}}) {
        const auto denied = send(name, params);
        check(denied.value(QStringLiteral("error")).toObject().value(QStringLiteral("code"))
              == QStringLiteral("registry_ingress_closed"), "a new writer is refused before dispatch");
    }
    check(appLoads == 1, "the closed app writer did not reach its handler");
    const auto oldLogs = attributedRetainedLogs.load();
    std::thread attribution([&] { (void)callAfter(); });
    attribution.join();
    check(attributedRetainedLogs.load() == oldLogs + 1,
          "read-only attribution still reaches its original record while ingress is closed");
    if (!queued) return 1;
    std::thread oldWorker(takeQueued());
    check(until([&] { return isInside(); }, false), "the pre-close Release still enters its executor");
    release();
    oldWorker.join();
    // Avoid servicing the socket here: its event pump would deliver finish.
    {
        auto pending = registry.beginMigration();
        check(pending.tryPublish(copy, accept, error) == Registry::Publish::Waiting,
              "the posted completion still holds a reference to its record before it delivers to the owner");
    }
    QCoreApplication::sendPostedEvents(&agent, QEvent::MetaCall);
    check(inProgress().isEmpty(), "the host's operation status drains after finish reaches the owner");
    auto ingressRollback = registry.beginMigration();
    check(ingressRollback.tryPublish(copy, [&](const QJsonArray&, QString& why) {
        check(control("status").value(QStringLiteral("closed")).toBool(),
              "ingress remains closed while the selected records are validated");
        why = QStringLiteral("fixture rejected the selected registry records");
        return false;
    }, error) == Registry::Publish::Refused && error == QStringLiteral("fixture rejected the selected registry records"),
          "validation rejects the selected records before ingress reopens");

    QTemporaryDir copies;
    check(copies.isValid(), "made a private directory for new module generations");
    const auto lifecycle = [&](const QString& label) {
        const auto path = copies.filePath(label + QStringLiteral(".so"));
        check(QFile::copy(modulePath, path), "copied a fresh module generation");
        const auto reply = send(QStringLiteral("snippet.load"), {
            {QStringLiteral("path"), path}, {QStringLiteral("acceptUnchecked"), true}});
        const auto loadedId = reply.value(QStringLiteral("result")).toObject().value(QStringLiteral("moduleId"));
        check(loadedId.isString(), "the reopened loader returns a new module ID");
        if (!loadedId.isString()) return;
        void* fixture = ::dlopen(QFile::encodeName(path).constData(), RTLD_NOW | RTLD_NOLOAD);
        check(fixture != nullptr, "the loaded generation has a resident image");
        if (!fixture) return;
        const auto unhold = reinterpret_cast<VoidEntry>(::dlsym(fixture, "lifetimeModuleRelease"));
        check(unhold != nullptr, "the fresh fixture exposes its wait control");
        if (unhold) unhold();
        ::dlclose(fixture);
        if (!unhold) return;
        const auto listed = [&] {
            for (const auto row : listModules().value(QStringLiteral("result")).toArray()) {
                const auto record = row.toObject();
                if (record.value(QStringLiteral("id")) == loadedId) return record;
            }
            return QJsonObject{};
        };
        check(listed().value(QStringLiteral("path")).toString() == path,
              "the listing sees the same generation the loader registered");
        for (const auto& command : {QStringLiteral("snippet.run"), QStringLiteral("snippet.release")}) {
            const auto started = send(command, {{QStringLiteral("moduleId"), loadedId},
                                                {QStringLiteral("executor"), QStringLiteral("held")}});
            const auto operationId = started.value(QStringLiteral("result")).toObject()
                                         .value(QStringLiteral("operationId"));
            check(operationId.isString() && queued, "the operation resolves the listed generation and queues it");
            if (!queued) return;
            std::thread executor(takeQueued());
            executor.join();
            // Do not pump the socket until deliberately delivering the posted completion.
            {
                auto pending = registry.beginMigration();
                check(pending.tryPublish(copy, accept, error) == Registry::Publish::Waiting,
                      "the new generation's posted completion still holds the registry");
            }
            QCoreApplication::sendPostedEvents(&agent, QEvent::MetaCall);
            const auto events = send(QStringLiteral("event.history"), {
                {QStringLiteral("prefixes"), QJsonArray{QStringLiteral("operation.finished")}}})
                    .value(QStringLiteral("result")).toArray();
            bool completed = false;
            for (const auto event : events) {
                const auto data = event.toObject().value(QStringLiteral("data")).toObject();
                if (data.value(QStringLiteral("operationId")) == operationId) {
                    completed = data.value(QStringLiteral("moduleId")) == loadedId
                        && data.value(QStringLiteral("outcome")).toString() == QStringLiteral("completed");
                }
            }
            check(completed, "completion reports success for the same module ID the loader returned");
        }
        check(listed().value(QStringLiteral("hadSuccessfulRun")).toBool()
                  && listed().value(QStringLiteral("lastExecutor")).toString() == QStringLiteral("held"),
              "the listed generation retains the completed run history");
    };
    const auto reopened = control("open");
    check(!reopened.value(QStringLiteral("closed")).toBool(true), "rollback reopens the original command path");
    (void)send(QStringLiteral("fixture.patch.load"));
    check(appLoads == 2, "the original app writer is compatible after reopening");
    lifecycle(QStringLiteral("after-rollback"));
    const auto closedAgain = control("close");
    check(closedAgain.value(QStringLiteral("epoch")) != closed.value(QStringLiteral("epoch")) && inProgress().isEmpty(),
          "a new drain epoch starts with the old work finished");
    const auto stale = send(QStringLiteral("registry.ingress"), {{QStringLiteral("action"), QStringLiteral("open")},
        {QStringLiteral("epoch"), closed.value(QStringLiteral("epoch"))}});
    check(stale.value(QStringLiteral("error")).toObject().value(QStringLiteral("code")) == QStringLiteral("registry_epoch_changed"),
          "an old reopen request cannot clear a new closure");
    auto ingressCommit = registry.beginMigration();
    check(ingressCommit.tryPublish(copy, [&](const QJsonArray&, QString&) {
        return control("status").value(QStringLiteral("closed")).toBool() && inProgress().isEmpty();
    }, error) == Registry::Publish::Published, "the checked owner switch succeeds with ingress closed and old work drained");
    (void)control("open");
    (void)send(QStringLiteral("fixture.patch.load"));
    check(appLoads == 3, "commit reopens the application writer");
    lifecycle(QStringLiteral("after-acceptance"));
    return failures == 0 ? 0 : 1;
}

} // namespace

int main(int argc, char** argv)
{
    QCoreApplication application(argc, argv);
    if (argc < 2) {
        std::printf("usage: agent_lifetime_selftest <lifetime module>\n");
        return 2;
    }
    const QString modulePath = QString::fromLocal8Bit(argv[1]);

    void* handle = ::dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (handle == nullptr) {
        std::printf("  FAIL the module could not be opened: %s\n", ::dlerror());
        return 1;
    }
    auto isInside = reinterpret_cast<BoolEntry>(::dlsym(handle, "lifetimeModuleIsInside"));
    auto release = reinterpret_cast<VoidEntry>(::dlsym(handle, "lifetimeModuleRelease"));
    auto finished = reinterpret_cast<BoolEntry>(::dlsym(handle, "lifetimeModuleFinished"));
    auto callAfter =
        reinterpret_cast<BoolEntry>(::dlsym(handle, "lifetimeModuleCallAfterwards"));
    if (isInside == nullptr || release == nullptr || finished == nullptr
        || callAfter == nullptr) {
        std::printf("  FAIL the module does not expose the entry points used by this test\n");
        return 1;
    }

    previousHandler = qInstallMessageHandler(&captureMessages);

    QString error;
    auto& registry = runtime_agent::ModuleRegistry::instance();
    quint64 moduleId = 0;
    {
        const auto borrow = registry.borrow();
        const auto* module = registry.loadSnippet(modulePath, error, {true, {}});
        check(module != nullptr, module != nullptr ? "the lifetime module loads" : qPrintable(error));
        if (module == nullptr) {
            return 1;
        }
        moduleId = module->id;
    }
    if (argc > 2 && std::string_view(argv[2]) == "--migration") {
        return argc == 4 ? registryMigration(QString::fromLocal8Bit(argv[3]), modulePath, moduleId, handle, isInside,
                                             release, finished, callAfter) : 2;
    }

    std::printf("destroying the agent while module code is running\n");

    QObject root;
    auto agent = std::make_unique<RuntimeAgent>(
        &root, QStringLiteral("/tmp/agent-lifetime-selftest-%1.sock").arg(::getpid()));

    // The module runs on a thread of its own, the case this test exists for:
    // the callback does not run on the agent's thread, so it can still be
    // inside the module when the agent is destroyed.
    std::thread worker;
    const bool registered = agent->registerExecutor(
        QStringLiteral("worker"), [&worker](std::function<void()> call) {
            if (worker.joinable()) {
                return false;
            }
            worker = std::thread(std::move(call));
            return true;
        });
    check(registered, "an executor backed by its own thread is registered");

    check(agent->start(error), error.isEmpty() ? "the agent is listening" : qPrintable(error));

    // The test sends its requests over the socket, because an application's
    // snippet runs are requested that way.
    QLocalSocket client;
    client.connectToServer(agent->socketName());
    check(client.waitForConnected(5000), "a client connects");

    const QJsonObject request{
        {QStringLiteral("id"), 1},
        {QStringLiteral("command"), QStringLiteral("snippet.run")},
        {QStringLiteral("params"),
         QJsonObject{{QStringLiteral("moduleId"), QString::number(moduleId)},
                     {QStringLiteral("executor"), QStringLiteral("worker")},
                     {QStringLiteral("request"), QJsonObject{}}}},
    };
    client.write(QJsonDocument(request).toJson(QJsonDocument::Compact) + "\n");
    check(client.waitForBytesWritten(5000), "the run request is sent");

    // The agent schedules the run on its own thread, so the test waits up to
    // ten seconds for the module to be entered.
    const auto enteredBy = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!isInside() && std::chrono::steady_clock::now() < enteredBy) {
        application.processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    check(isInside(), "the module is inside its run entry point");

    // The race must happen in this order: destruction starts and blocks, this
    // thread releases the module, and destruction returns.
    std::atomic<bool> destructionStarted{false};
    std::atomic<bool> destructionReturned{false};
    std::atomic<bool> stillBlockedWhileInside{false};

    std::thread releaser([&] {
        while (!destructionStarted.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        // Long enough that a destructor which does not wait would have
        // returned, and short enough not to stall the run.
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        stillBlockedWhileInside.store(!destructionReturned.load(std::memory_order_acquire),
                                      std::memory_order_release);
        release();
    });

    destructionStarted.store(true, std::memory_order_release);
    agent.reset();
    destructionReturned.store(true, std::memory_order_release);
    releaser.join();
    if (worker.joinable()) {
        worker.join();
    }

    check(stillBlockedWhileInside.load(std::memory_order_acquire),
          "destruction waits while module code is on the stack");
    check(finished(), "and the module's run entry point ran to the end");

    std::printf("a host kept by the module, used after the agent is gone\n");
    {
        countingLog.store(true, std::memory_order_release);
        const bool called = callAfter();
        check(called, "the saved host is still callable");
        check(logLinesAfterTeardown.load(std::memory_order_acquire) > 0,
              "and its log reaches the process log, and that log does not need a live agent");
    }

    std::printf("a reply sent after the client has gone\n");
    {
        // The comment on registerCommand in runtime_agent.h says that a
        // handler may answer later than it is called. A handler can therefore
        // keep the data for its answer across a disconnect, and the client
        // identified by that data can be deleted in between: removeClient
        // calls deleteLater, and the deletion runs on a later turn of the
        // event loop, the kind of turn where a deferred reply also runs.
        //
        // Holding a raw socket across that would let the reply write into
        // freed memory. Client keeps a QPointer, so the reply finds that the
        // socket is gone.
        QObject replyRoot;
        auto replying = std::make_unique<RuntimeAgent>(
            &replyRoot, QStringLiteral("/tmp/agent-lifetime-reply-%1.sock").arg(::getpid()));

        RuntimeAgent::Client held;
        QJsonValue heldId;
        bool handlerRan = false;
        const bool ok = replying->registerCommand(
            QStringLiteral("test.answerLater"), {},
            [&](RuntimeAgent::Client client, const QJsonValue& requestId,
                const QJsonObject&) {
                held = client;          // kept on purpose, to answer after the disconnect
                heldId = requestId;
                handlerRan = true;
            });
        check(ok, "a command that answers later is registered");

        QString why;
        check(replying->start(why), why.isEmpty() ? "it listens" : qPrintable(why));

        {
            QLocalSocket caller;
            caller.connectToServer(replying->socketName());
            check(caller.waitForConnected(5000), "a caller connects");
            const QJsonObject ask{
                {QStringLiteral("id"), 7},
                {QStringLiteral("command"), QStringLiteral("test.answerLater")},
                {QStringLiteral("params"), QJsonObject{}},
            };
            caller.write(QJsonDocument(ask).toJson(QJsonDocument::Compact) + "\n");
            check(caller.waitForBytesWritten(5000), "and asks");

            const auto ranBy = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (!handlerRan && std::chrono::steady_clock::now() < ranBy) {
                application.processEvents();
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            check(handlerRan, "the handler runs and keeps the data needed for its answer");
            caller.disconnectFromServer();
        }

        // The socket is deleted here, not when disconnect was called. The test
        // drains the deferred deletes, so the socket is really deleted before
        // the late reply.
        for (int turn = 0; turn < 50; ++turn) {
            application.processEvents(QEventLoop::AllEvents, 5);
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        }

        // The handler answers now, when the caller is gone. The call must
        // return without writing into freed storage.
        replying->sendSuccess(held, heldId, QJsonObject{{QStringLiteral("late"), true}});

        // Reaching this line shows that the late reply did not crash the
        // process, and under a sanitizer it also shows that the reply did not
        // touch freed memory. The test also checks that the agent still works:
        // a fresh caller must get a real answer.
        handlerRan = false;
        QLocalSocket after;
        after.connectToServer(replying->socketName());
        check(after.waitForConnected(5000), "the agent still accepts a new caller");
        const QJsonObject again{
            {QStringLiteral("id"), 8},
            {QStringLiteral("command"), QStringLiteral("test.answerLater")},
            {QStringLiteral("params"), QJsonObject{}},
        };
        after.write(QJsonDocument(again).toJson(QJsonDocument::Compact) + "\n");
        check(after.waitForBytesWritten(5000), "and takes a request from it");
        const auto answeredBy = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!handlerRan && std::chrono::steady_clock::now() < answeredBy) {
            application.processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        check(handlerRan, "and dispatches it");

        // The reply is read back and compared exactly with the expected reply.
        //
        // This check shows that the agent still serves callers, and it does
        // not rule out a stray write: a write into freed and reused storage
        // can leave a fresh caller working perfectly. The check looks where a
        // stray write would most likely end up. The next connection's own
        // objects most likely reuse the freed socket's memory, so corruption
        // would show first in the frame that connection receives, and
        // requiring the exact id and payload catches more than requiring that
        // something arrived.
        replying->sendSuccess(held, heldId, QJsonObject{{QStringLiteral("late"), false}});

        // Events share this stream, and one arrives on connect, so the reply
        // is the line that contains this request's id, not the first line
        // read.
        QByteArray stream;
        QJsonObject reply;
        const auto readBy = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (reply.isEmpty() && std::chrono::steady_clock::now() < readBy) {
            application.processEvents();
            if (after.waitForReadyRead(50)) {
                stream += after.readAll();
            }
            for (const QByteArray& line : stream.split('\n')) {
                if (line.isEmpty()) {
                    continue;
                }
                const QJsonObject candidate = QJsonDocument::fromJson(line).object();
                if (candidate.value(QStringLiteral("id")).toInt() == 8) {
                    reply = candidate;
                    break;
                }
            }
        }
        check(reply.value(QStringLiteral("id")).toInt() == 8,
              "the reply identifies the request that asked for it");
        check(reply.value(QStringLiteral("ok")).toBool(),
              "and reports success");
        check(reply.value(QStringLiteral("result")).toObject()
                  .contains(QStringLiteral("late")),
              "with the payload the handler sent, byte for byte from this socket");
        after.disconnectFromServer();

        replying.reset();
    }

    std::printf("something already at the socket path\n");
    {
        // Starting at a path that holds a regular file is refused, and the
        // file is left as it was. A socket path is ordinary filesystem
        // namespace, so the thing in the way can be a file that somebody
        // wants, and an agent that deleted it to get its own listener would
        // destroy data to start faster.
        const QString occupied =
            QStringLiteral("/tmp/agent-lifetime-occupied-%1").arg(::getpid());
        {
            QFile file(occupied);
            check(file.open(QIODevice::WriteOnly), "a regular file exists at the path");
            file.write("not a socket, and not the agent's to remove\n");
        }
        const QByteArray before = [&] {
            QFile file(occupied);
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
        }();
        check(!before.isEmpty(), "with contents to compare against");

        QObject anotherRoot;
        RuntimeAgent blocked(&anotherRoot, occupied);
        QString why;
        check(!blocked.start(why), "starting there is refused");
        check(!why.isEmpty(), why.isEmpty() ? "with a reason" : qPrintable(why));

        QFile after(occupied);
        check(after.exists(), "and the file is still there");
        if (after.open(QIODevice::ReadOnly)) {
            check(after.readAll() == before, "with its contents unchanged");
            after.close();
        }
        QFile::remove(occupied);
    }

    std::printf("the path replaced while the agent held it\n");
    {
        // Teardown removes the pathname bound by the agent. Between listen and
        // destruction, that path can be unlinked and something else put there,
        // and removing the path then deletes a file that was never the
        // agent's. Unlike the startup case, the agent does not have a request
        // to refuse here: from inside, deleting the file looks like cleaning
        // up after itself.
        const QString path =
            QStringLiteral("/tmp/agent-lifetime-replaced-%1.sock").arg(::getpid());
        QFile::remove(path);

        QObject thirdRoot;
        auto held = std::make_unique<RuntimeAgent>(&thirdRoot, path);
        QString why;
        check(held->start(why), why.isEmpty() ? "an agent binds the path" : qPrintable(why));

        // The test reads the mode of the socket node itself to see who can
        // reach the socket.
        //
        // The listener chmods the node before listening, so the socket is
        // reachable only by its own user, as README and docs/protocol.md both
        // promise. Every test here connects as that user, so a socket opened
        // to everyone would pass all of them, and only the mode shows the
        // difference.
        {
            struct stat bound {};
            const QByteArray encoded = QFile::encodeName(path);
            check(::lstat(encoded.constData(), &bound) == 0, "the socket node is there");
            check(S_ISSOCK(bound.st_mode), "and is a socket");
            check((bound.st_mode & 0777) == 0600,
                  "reachable only by its owner");
        }

        // The socket goes, and an ordinary file takes its place.
        check(QFile::remove(path), "its socket is unlinked out from under it");
        const QByteArray planted = "somebody else's file, at a path the agent once used\n";
        {
            QFile file(path);
            check(file.open(QIODevice::WriteOnly), "and a regular file takes that name");
            file.write(planted);
        }

        held.reset();

        QFile after(path);
        check(after.exists(), "destroying the agent leaves the replacement alone");
        if (after.open(QIODevice::ReadOnly)) {
            check(after.readAll() == planted, "with its contents untouched");
            after.close();
        }
        QFile::remove(path);
    }

    qInstallMessageHandler(previousHandler);
    std::printf("%s\n", failures == 0 ? "all agent lifetime checks passed"
                                      : "agent lifetime checks failed");
    return failures == 0 ? 0 : 1;
}
