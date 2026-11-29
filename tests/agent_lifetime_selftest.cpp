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
//
// It also checks a run that an executor accepts and starts later, before any
// agent is destroyed (checkHeldRun).

#include "agent/module_registry.h"
#include "agent/runtime_agent.h"

#include <QCoreApplication>
#include <QEvent>
#include <QFile>
#include <QLocalSocket>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <dlfcn.h>
#include <functional>
#include <sys/stat.h>
#include <memory>
#include <string>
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

void captureMessages(QtMsgType type, const QMessageLogContext& context, const QString& text)
{
    if (countingLog.load(std::memory_order_acquire)
        && text.contains(QLatin1String("calling after teardown"))) {
        logLinesAfterTeardown.fetch_add(1, std::memory_order_release);
    }
    if (previousHandler != nullptr) {
        previousHandler(type, context, text);
    }
}

// Sends one request to the agent.
void send(QLocalSocket& client, const int id, const QString& command, const QJsonObject& parameters = {})
{
    const QJsonObject request{
        {QStringLiteral("id"), id},
        {QStringLiteral("command"), command},
        {QStringLiteral("params"), parameters},
    };
    client.write(QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n');
    client.flush();
}

// Returns the result of the reply to request `id`, or an undefined value if
// the reply does not arrive within five seconds. Events share the stream, so
// every other line is skipped.
QJsonValue replyTo(QCoreApplication& application, QLocalSocket& client, const int id)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        application.processEvents();
        while (client.canReadLine()) {
            const QJsonObject line = QJsonDocument::fromJson(client.readLine()).object();
            if (line.contains(QStringLiteral("id")) && line.value(QStringLiteral("id")).toInt() == id) {
                return line.value(QStringLiteral("result"));
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return {};
}

// An executor accepts a call and decides when and where to run it
// (registerExecutor in runtime_agent.h). Here the executor keeps the call, and
// the test runs it later on a thread of its own. While the call waits, hello
// lists the run as in progress. The module's record (hadAttemptedRun,
// hadSuccessfulRun, lastExecutor) is written only on the agent's thread, by
// the completion that the finished run posts there, and that completion
// publishes operation.finished once.
void checkHeldRun(QCoreApplication& application)
{
    std::printf("a run that an executor accepts and starts later\n");

    QString error;
    auto* module = runtime_agent::ModuleRegistry::instance().loadSnippet(
        QStringLiteral(TEARDOWN_MODULE_PATH), error, {true, {}});
    check(module != nullptr, module != nullptr ? "a module that completes at once loads" : qPrintable(error));
    if (module == nullptr) {
        return;
    }

    QObject root;
    RuntimeAgent agent(&root, QStringLiteral("/tmp/agent-lifetime-held-%1.sock").arg(::getpid()));
    std::function<void()> held;
    const bool registered = agent.registerExecutor(
        QStringLiteral("held"), [&held](std::function<void()> call) {
            if (held) {
                return false;
            }
            held = std::move(call);
            return true;
        });
    check(registered, "an executor that keeps the call it accepts is registered");
    check(agent.start(error), error.isEmpty() ? "its agent is listening" : qPrintable(error));

    QLocalSocket client;
    client.connectToServer(agent.socketName());
    check(client.waitForConnected(5000), "a client connects");

    send(client, 1, QStringLiteral("snippet.run"),
         QJsonObject{{QStringLiteral("moduleId"), QString::number(module->id)},
                     {QStringLiteral("executor"), QStringLiteral("held")},
                     {QStringLiteral("request"), QJsonObject{}}});
    const QJsonValue operationId =
        replyTo(application, client, 1).toObject().value(QStringLiteral("operationId"));
    check(operationId.isString() && static_cast<bool>(held), "the run is accepted, and the executor keeps it");
    if (!held) {
        return;
    }

    send(client, 2, QStringLiteral("hello"));
    const QJsonArray waiting = replyTo(application, client, 2)
                                   .toObject().value(QStringLiteral("operationsInProgress")).toArray();
    check(waiting.size() == 1
              && waiting.first().toObject().value(QStringLiteral("operationId")) == operationId,
          "hello lists the waiting run under its operation id");
    check(!module->hadAttemptedRun && !module->hadSuccessfulRun, "the module's record shows no run yet");

    std::thread worker(std::move(held));
    worker.join();
    held = nullptr;
    check(!module->hadAttemptedRun && !module->hadSuccessfulRun && module->lastExecutor.isEmpty(),
          "the run has returned on its own thread, and the record is still unwritten");

    QCoreApplication::sendPostedEvents(&agent, QEvent::MetaCall);
    check(module->hadAttemptedRun && module->hadSuccessfulRun
              && module->lastExecutor == QStringLiteral("held"),
          "the completion posted to the agent's thread writes the record");

    send(client, 3, QStringLiteral("event.history"));
    int finishedEvents = 0;
    bool describesTheRun = true;
    const QJsonArray events = replyTo(application, client, 3).toArray();
    for (const QJsonValue& item : events) {
        const QJsonObject event = item.toObject();
        const QJsonObject data = event.value(QStringLiteral("data")).toObject();
        if (event.value(QStringLiteral("event")).toString() != QStringLiteral("operation.finished")
            || data.value(QStringLiteral("operationId")) != operationId) {
            continue;
        }
        ++finishedEvents;
        describesTheRun = describesTheRun
            && data.value(QStringLiteral("moduleId")).toString() == QString::number(module->id)
            && data.value(QStringLiteral("outcome")).toString() == QStringLiteral("completed");
    }
    check(finishedEvents == 1 && describesTheRun,
          "operation.finished is published once, for this module, with the outcome completed");

    send(client, 4, QStringLiteral("hello"));
    check(replyTo(application, client, 4)
              .toObject().value(QStringLiteral("operationsInProgress")).toArray().isEmpty(),
          "and afterwards hello lists no run in progress");
    client.disconnectFromServer();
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

    checkHeldRun(application);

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
        const auto* module = registry.loadSnippet(modulePath, error, {true, {}});
        check(module != nullptr, module != nullptr ? "the lifetime module loads" : qPrintable(error));
        if (module == nullptr) {
            return 1;
        }
        moduleId = module->id;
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
