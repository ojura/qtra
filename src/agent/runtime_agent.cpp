#include "agent/runtime_agent.h"

#include "agent/address_text.h"
#include "agent/build_id.h"
#include "agent/declared_executor.h"
#include "agent/errno_text.h"
#include "agent/module_handover.h"
#include "agent/module_interface.h"
#include "agent/patch_service.h"
#include "agent/shared_object.h"
#include "agent/trap_gateway.h"

#include <QAbstractButton>
#include <QAction>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QLocalSocket>
#include <QMetaMethod>
#include <QMetaProperty>
#include <QSocketNotifier>
#include <QThread>
#include <QTimer>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <exception>
#include <mutex>
#include <utility>

#include <dlfcn.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

namespace {

constexpr qsizetype maximumRequestBytes = 1024 * 1024;
constexpr qsizetype maximumUnsafeTransferBytes = 64 * 1024;
// How many events one event.history answer holds when the request names no
// limit; a client reads the rest with afterSequence.
constexpr int defaultHistoryPage = 256;
constexpr double maximumExactJsonInteger = 9'007'199'254'740'991.0;

bool parseAddress(const QJsonValue& value, quintptr& address)
{
    bool ok = false;
    if (value.isString()) {
        QString text = value.toString().trimmed();
        int base = 10;
        if (text.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive)) {
            text.remove(0, 2);
            base = 16;
        }
        address = static_cast<quintptr>(text.toULongLong(&ok, base));
        return ok;
    }
    if (value.isDouble()) {
        const double number = value.toDouble();
        if (std::isfinite(number) && number >= 0.0
            && number <= maximumExactJsonInteger && std::floor(number) == number) {
            address = static_cast<quintptr>(number);
            return true;
        }
    }
    return false;
}

QJsonObject parseObjectOrRaw(const QByteArray& json)
{
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(json, &parseError);
    if (parseError.error == QJsonParseError::NoError && document.isObject()) {
        return document.object();
    }
    return QJsonObject{{QStringLiteral("raw"), QString::fromUtf8(json)}};
}

QString failedCall(const char* operation, const int errorNumber)
{
    return QStringLiteral("%1 failed: %2")
        .arg(QString::fromLatin1(operation),
             QString::fromStdString(runtime_agent::errnoText(errorNumber)));
}

QByteArray compactJsonValue(const QJsonValue& value)
{
    if (value.isUndefined()) {
        return "{}";
    }
    if (value.isObject()) {
        return QJsonDocument(value.toObject()).toJson(QJsonDocument::Compact);
    }
    if (value.isArray()) {
        return QJsonDocument(value.toArray()).toJson(QJsonDocument::Compact);
    }

    const QByteArray wrapped =
        QJsonDocument(QJsonArray{value}).toJson(QJsonDocument::Compact);
    return wrapped.mid(1, wrapped.size() - 2);
}

} // namespace

struct RuntimeAgent::CallbackLifetime {
    explicit CallbackLifetime(RuntimeAgent* owner)
        : agent(owner)
    {
    }

    RuntimeAgent* acquire()
    {
        std::lock_guard lock(mutex);
        if (stopping || agent == nullptr) {
            return nullptr;
        }
        ++active;
        return agent;
    }

    void release()
    {
        std::lock_guard lock(mutex);
        Q_ASSERT(active > 0);
        --active;
        if (stopping && active == 0) {
            idle.notify_all();
        }
    }

    void stop()
    {
        std::unique_lock lock(mutex);
        stopping = true;
        agent = nullptr;
        while (active != 0) {
            if (idle.wait_for(lock, std::chrono::seconds(5))
                == std::cv_status::timeout) {
                qWarning().noquote()
                    << "runtime-agent: shutdown is waiting for" << active
                    << "native callback or executor invocation(s) still using agent state";
            }
        }
    }

    std::mutex mutex;
    std::condition_variable idle;
    RuntimeAgent* agent = nullptr;
    std::size_t active = 0;
    bool stopping = false;
};

class RuntimeAgent::CallbackLease final {
public:
    CallbackLease() = default;

    explicit CallbackLease(std::shared_ptr<CallbackLifetime> lifetime)
        : m_lifetime(std::move(lifetime))
        , m_agent(m_lifetime != nullptr ? m_lifetime->acquire() : nullptr)
    {
        if (m_agent == nullptr) {
            m_lifetime.reset();
        }
    }

    CallbackLease(const CallbackLease&) = delete;
    CallbackLease& operator=(const CallbackLease&) = delete;

    CallbackLease(CallbackLease&& other) noexcept
        : m_lifetime(std::move(other.m_lifetime))
        , m_agent(std::exchange(other.m_agent, nullptr))
    {
    }

    CallbackLease& operator=(CallbackLease&& other) noexcept
    {
        if (this == &other) {
            return *this;
        }
        reset();
        m_lifetime = std::move(other.m_lifetime);
        m_agent = std::exchange(other.m_agent, nullptr);
        return *this;
    }

    ~CallbackLease()
    {
        reset();
    }

    [[nodiscard]] explicit operator bool() const noexcept
    {
        return m_agent != nullptr;
    }

    [[nodiscard]] RuntimeAgent* get() const noexcept
    {
        return m_agent;
    }

    RuntimeAgent* operator->() const noexcept
    {
        return m_agent;
    }

private:
    void reset()
    {
        if (m_lifetime != nullptr) {
            m_lifetime->release();
            m_lifetime.reset();
        }
        m_agent = nullptr;
    }

    std::shared_ptr<CallbackLifetime> m_lifetime;
    RuntimeAgent* m_agent = nullptr;
};

RuntimeAgent::Client::Client(RuntimeAgent* owner, QLocalSocket* socket)
    : m_owner(owner)
    , m_lifetime(owner != nullptr ? owner->m_callbackLifetime : nullptr)
    , m_socket(socket)
{
}

QString RuntimeAgent::defaultSocketName()
{
    const QString configured = qEnvironmentVariable("QT_RUNTIME_AGENT_SOCKET");
    if (!configured.isEmpty()) {
        return configured;
    }
    return QDir::temp().filePath(
        QStringLiteral("qtra-agent-%1.sock").arg(static_cast<qulonglong>(::getuid())));
}

RuntimeAgent::RuntimeAgent(QObject* root,
                           QString socketName,
                           QObject* parent)
    : QObject(parent)
    , m_modules(runtime_agent::ModuleRegistry::instance())
    , m_callbackLifetime(std::make_shared<CallbackLifetime>(this))
    , m_socketName(std::move(socketName))
    , m_registry(root, this)
    , m_unsafeEnabled(qEnvironmentVariableIntValue("QT_RUNTIME_AGENT_UNSAFE") == 1)
{
    setObjectName(QStringLiteral("runtimeAgent"));
    m_monotonicClock.start();
    registerCoreCommands();
    // Coalesces the stash file's writes: at most one per interval, and only
    // when a persisted entry changed. It runs once stash.persist names a file.
    m_stashWrite.setInterval(RUNTIME_AGENT_STASH_WRITE_INTERVAL_MS);
    connect(&m_stashWrite, &QTimer::timeout, this, [this] {
        if (m_stashDirty.exchange(false)) writeStashFile();
    });

    if (root == nullptr) {
        return;
    }
    for (QAction* action : root->findChildren<QAction*>()) {
        (void)m_registry.idFor(action);
        connect(action, &QAction::triggered, this, [this, action](const bool checked) {
            publishEvent(QStringLiteral("action.triggered"), QJsonObject{
                {QStringLiteral("objectName"), action->objectName()},
                {QStringLiteral("text"), action->text()},
                {QStringLiteral("checked"), checked},
            });
        });
    }
}

RuntimeAgent::~RuntimeAgent()
{
    // A clean exit leaves the stash file as current as the stash.
    m_stashWrite.stop();
    if (m_stashDirty.exchange(false)) writeStashFile();
    // Stop new native callbacks and executor work, then wait until anything that
    // already entered has stopped using agent-owned state.
    m_callbackLifetime->stop();

    // Accepted sockets are QObject children of this agent, so QObject deletes
    // them after the agent's members. Each socket aborts on the way out and emits
    // disconnected, which would reach removeClient after m_clients was gone. Cut
    // those connections while every member is still alive.
    for (auto iterator = m_clients.cbegin(); iterator != m_clients.cend(); ++iterator) {
        disconnect(iterator.key(), nullptr, this, nullptr);
    }
    m_clients.clear();

    m_listenNotifier.reset();
    if (m_listenSocket >= 0) {
        (void)::close(m_listenSocket);
        m_listenSocket = -1;
    }

    const std::optional<BoundSocketIdentity> boundSocket = m_boundSocket;
    m_boundSocket.reset();

    // The pathname may have been unlinked and reused while this server was
    // alive. Remove it only when it still names the socket this instance bound.
    if (boundSocket.has_value()) {
        const QByteArray encodedPath = QFile::encodeName(boundSocket->path);
        struct stat current {};
        if (::lstat(encodedPath.constData(), &current) == 0) {
            const bool sameSocket = S_ISSOCK(current.st_mode)
                && static_cast<std::uint64_t>(current.st_dev) == boundSocket->device
                && static_cast<std::uint64_t>(current.st_ino) == boundSocket->inode;
            if (sameSocket && ::unlink(encodedPath.constData()) != 0) {
                qWarning().noquote()
                    << "runtime-agent: could not remove its socket during shutdown:"
                    << failedCall("unlink(runtime-agent socket)", errno);
            }
        } else if (errno != ENOENT) {
            qWarning().noquote()
                << "runtime-agent: could not inspect its socket during shutdown:"
                << failedCall("lstat(runtime-agent socket)", errno);
        }
    }
}

bool RuntimeAgent::start(QString& error)
{
    if (m_socketName.isEmpty()) {
        error = QStringLiteral("socket name is empty");
        return false;
    }
    if (!QFileInfo(m_socketName).isAbsolute()) {
        error = QStringLiteral("runtime-agent socket path must be absolute: %1")
                    .arg(m_socketName);
        return false;
    }
    if (m_listenSocket >= 0) {
        error = QStringLiteral("runtime agent is already listening on %1").arg(m_socketName);
        return false;
    }

    const QByteArray encodedSocketName = QFile::encodeName(m_socketName);
    if (encodedSocketName.contains('\0')) {
        error = QStringLiteral("runtime-agent socket path contains a null byte");
        return false;
    }

    sockaddr_un address {};
    if (encodedSocketName.size() >= static_cast<qsizetype>(sizeof(address.sun_path))) {
        error = QStringLiteral("runtime-agent socket path is too long for AF_UNIX: %1")
                    .arg(m_socketName);
        return false;
    }

    // Only a filesystem socket that definitively has no listener may be removed.
    // A timeout or resource error says nothing about whether a live server owns
    // it, and unlinking a non-socket would destroy somebody else's file.
    struct stat endpointStatus {};
    if (::lstat(encodedSocketName.constData(), &endpointStatus) == 0) {
        if (!S_ISSOCK(endpointStatus.st_mode)) {
            error = QStringLiteral("runtime-agent socket path exists and is not a Unix socket: %1")
                        .arg(m_socketName);
            return false;
        }

        QLocalSocket probe;
        probe.connectToServer(m_socketName);
        if (probe.waitForConnected(100)) {
            probe.disconnectFromServer();
            error = QStringLiteral("runtime-agent socket is already in use: %1")
                        .arg(m_socketName);
            return false;
        }
        const QLocalSocket::LocalSocketError probeError = probe.error();
        if (probeError != QLocalSocket::ConnectionRefusedError
            && probeError != QLocalSocket::ServerNotFoundError) {
            error = QStringLiteral(
                        "could not prove that the existing runtime-agent socket is stale: %1")
                        .arg(probe.errorString());
            return false;
        }
        if (::unlink(encodedSocketName.constData()) != 0) {
            error = failedCall("unlink(stale runtime-agent socket)", errno);
            return false;
        }
    } else if (errno != ENOENT) {
        error = failedCall("lstat(runtime-agent socket)", errno);
        return false;
    }

    int listener = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listener < 0) {
        error = failedCall("socket(AF_UNIX)", errno);
        return false;
    }

    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path,
                encodedSocketName.constData(),
                static_cast<std::size_t>(encodedSocketName.size()));
    const socklen_t addressLength = static_cast<socklen_t>(
        offsetof(sockaddr_un, sun_path) + encodedSocketName.size() + 1);
    if (::bind(listener, reinterpret_cast<const sockaddr*>(&address), addressLength) != 0) {
        error = failedCall("bind(runtime-agent socket)", errno);
        (void)::close(listener);
        return false;
    }

    struct stat boundStatus {};
    if (::lstat(encodedSocketName.constData(), &boundStatus) != 0) {
        error = failedCall("lstat(bound runtime-agent socket)", errno);
        (void)::close(listener);
        return false;
    }
    if (!S_ISSOCK(boundStatus.st_mode)) {
        error = QStringLiteral("the bound runtime-agent path is not a Unix socket");
        (void)::close(listener);
        return false;
    }
    const BoundSocketIdentity identity{
        m_socketName,
        static_cast<std::uint64_t>(boundStatus.st_dev),
        static_cast<std::uint64_t>(boundStatus.st_ino),
    };

    const auto removeBoundSocket = [&] {
        struct stat current {};
        if (::lstat(encodedSocketName.constData(), &current) == 0
            && S_ISSOCK(current.st_mode)
            && static_cast<std::uint64_t>(current.st_dev) == identity.device
            && static_cast<std::uint64_t>(current.st_ino) == identity.inode) {
            (void)::unlink(encodedSocketName.constData());
        }
    };

    // The node exists before listen, so setting 0600 here admits no connection
    // under broader umask-derived permissions.
    if (::chmod(encodedSocketName.constData(), S_IRUSR | S_IWUSR) != 0) {
        error = failedCall("chmod(runtime-agent socket)", errno);
        (void)::close(listener);
        removeBoundSocket();
        return false;
    }
    constexpr int listenBacklog = 50;
    if (::listen(listener, listenBacklog) != 0) {
        error = failedCall("listen(runtime-agent socket)", errno);
        (void)::close(listener);
        removeBoundSocket();
        return false;
    }

    auto notifier = std::make_unique<QSocketNotifier>(listener, QSocketNotifier::Read);
    connect(notifier.get(), &QSocketNotifier::activated,
            this, [this] { acceptConnections(); });

    m_listenSocket = listener;
    m_listenNotifier = std::move(notifier);
    m_boundSocket = identity;
    return true;
}

QObject* RuntimeAgent::findObject(const QString& objectName) const
{
    if (QObject* object = m_registry.byObjectName(objectName); object != nullptr) {
        return object;
    }
    QObject* application = QCoreApplication::instance();
    return application != nullptr && application->objectName() == objectName
        ? application : nullptr;
}

void RuntimeAgent::publishEvent(const QString& name, const QJsonObject& data)
{
    CallbackLease lease(m_callbackLifetime);
    if (!lease || lease.get() != this) {
        return;
    }
    if (QThread::currentThread() != thread()) {
        QMetaObject::invokeMethod(
            this,
            [this, name, data] { publishEvent(name, data); },
            Qt::QueuedConnection);
        return;
    }

    QJsonObject message{
        {QStringLiteral("event"), name},
        {QStringLiteral("sequence"), QString::number(++m_eventSequence)},
        {QStringLiteral("monotonicNs"), QString::number(m_monotonicClock.nsecsElapsed())},
        {QStringLiteral("data"), data},
    };

    // Every event is kept for the life of the process, so event.history can
    // answer what happened since any sequence number. Its line is written once,
    // counted for hello's eventHistory, and sent as it is to each subscriber.
    QByteArray line = QJsonDocument(message).toJson(QJsonDocument::Compact);
    line.append('\n');
    m_eventHistoryBytes += line.size();
    m_eventHistory.enqueue(message);

    for (auto iterator = m_clients.begin(); iterator != m_clients.end(); ++iterator) {
        if (clientWantsEvent(iterator.value(), name)
            && iterator.key()->state() != QLocalSocket::UnconnectedState) {
            iterator.key()->write(line);
        }
    }
}

void RuntimeAgent::acceptConnections()
{
    while (m_listenSocket >= 0) {
        const int accepted = ::accept4(
            m_listenSocket, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (accepted < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                qWarning().noquote()
                    << "runtime-agent:" << failedCall("accept4", errno);
            }
            return;
        }

        auto* socket = new QLocalSocket(this);
        if (!socket->setSocketDescriptor(
                accepted, QLocalSocket::ConnectedState, QIODevice::ReadWrite)) {
            qWarning().noquote()
                << "runtime-agent: could not adopt an accepted local socket:"
                << socket->errorString();
            (void)::close(accepted);
            delete socket;
            continue;
        }

        m_clients.insert(socket, ClientState{});
        connect(socket, &QLocalSocket::readyRead, this, [this, socket] {
            readClient(socket);
        });
        connect(socket, &QLocalSocket::disconnected, this, [this, socket] {
            removeClient(socket);
        });
        sendObject(socket, QJsonObject{
            {QStringLiteral("event"), QStringLiteral("agent.connected")},
            {QStringLiteral("sequence"), QString::number(++m_eventSequence)},
            {QStringLiteral("monotonicNs"), QString::number(m_monotonicClock.nsecsElapsed())},
            {QStringLiteral("data"), hello()},
        });
    }
}

void RuntimeAgent::readClient(QLocalSocket* socket)
{
    {
        auto iterator = m_clients.find(socket);
        if (iterator == m_clients.end()) {
            return;
        }
        iterator->input += socket->readAll();
        if (iterator->input.size() > maximumRequestBytes) {
            sendError(socket, QJsonValue(), QStringLiteral("request_too_large"),
                      QStringLiteral("request buffer exceeded 1 MiB"));
            socket->disconnectFromServer();
            return;
        }
    }

    // A handler can run a nested event loop, and anything can happen inside it:
    // this client can disconnect, others can connect, and this one can send
    // more lines, which reach this function again. So the client is looked up
    // afresh for every line, never through an iterator held across a handler,
    // which an insert into m_clients would invalidate; and removeClient leaves
    // the socket itself alive until the outermost handler has returned.
    ++m_dispatchDepth;
    while (true) {
        auto iterator = m_clients.find(socket);
        if (iterator == m_clients.end()) {
            break;
        }
        const qsizetype newline = iterator->input.indexOf('\n');
        if (newline < 0) {
            break;
        }
        const QByteArray line = iterator->input.left(newline).trimmed();
        iterator->input.remove(0, newline + 1);
        if (!line.isEmpty()) {
            handleLine(socket, line);
        }
    }
    if (--m_dispatchDepth == 0) {
        const QList<QPointer<QLocalSocket>> closed = std::exchange(m_closedWhileDispatching, {});
        for (const QPointer<QLocalSocket>& gone : closed) {
            if (gone != nullptr) {
                gone->deleteLater();
            }
        }
    }
}

void RuntimeAgent::removeClient(QLocalSocket* socket)
{
    m_clients.remove(socket);
    // A handler further up the stack may still hold this socket, waiting in a
    // nested event loop to send its reply. deleteLater() does not protect it:
    // Qt runs a deferred delete in the event loop that asked for it, and a
    // modal dialog's loop is one. Deleting it then is what crashed the
    // application when the About box was opened over the socket, its client
    // gave up waiting, and the dialog was closed. It is no longer a client, so
    // a reply sent to it is dropped; it is deleted once the handlers are done.
    if (m_dispatchDepth > 0) {
        m_closedWhileDispatching.append(socket);
        return;
    }
    socket->deleteLater();
}

void RuntimeAgent::handleLine(QLocalSocket* socket, const QByteArray& line)
{
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(line, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        sendError(socket, QJsonValue(), QStringLiteral("invalid_json"),
                  parseError.errorString());
        return;
    }

    const QJsonObject request = document.object();
    const QJsonValue requestId = request.value(QStringLiteral("id"));
    const QString command = request.value(QStringLiteral("command")).toString();
    const QJsonObject parameters = request.value(QStringLiteral("params")).toObject();
    if (command.isEmpty()) {
        sendError(socket, requestId, QStringLiteral("missing_command"),
                  QStringLiteral("request.command must be a non-empty string"));
        return;
    }
    dispatchRequest(socket, requestId, command, parameters);
}

// One entry per command the core answers itself, and the only place that set is
// written down. help enumerates the table instead of restating it, so a command
// cannot be reachable but undiscoverable, or listed with no handler behind it.
//
// An application's commands land in the same table through registerCommand, so
// they answer to the same dispatch and the same two refusals, and help lists
// them beside these.
void RuntimeAgent::registerCoreCommands()
{
    const auto add = [this](const char* name,
                            QStringList parameters,
                            void (RuntimeAgent::*handler)(QLocalSocket*,
                                                          const QJsonValue&,
                                                          const QJsonObject&)) {
        const bool added = registerCommand(
            QString::fromLatin1(name), std::move(parameters),
            [this, handler](Client client,
                            const QJsonValue& requestId,
                            const QJsonObject& parameters) {
                auto* socket = qobject_cast<QLocalSocket*>(client.m_socket.data());
                if (socket != nullptr) {
                    (this->*handler)(socket, requestId, parameters);
                }
            });
        Q_ASSERT_X(added, "registerCoreCommands", name);
        Q_UNUSED(added);
    };

    add("hello", {}, &RuntimeAgent::handleHello);
    add("help", {"detail"}, &RuntimeAgent::handleHelp);
    add("object.tree", {"objectName", "id", "maxDepth"}, &RuntimeAgent::handleObjectTree);
    add("object.list", {}, &RuntimeAgent::handleObjectList);
    add("object.describe", {"objectName", "id", "includeValues"}, &RuntimeAgent::handleObjectDescribe);
    add("object.get", {"objectName", "id", "property"}, &RuntimeAgent::handleObjectGet);
    add("object.set", {"objectName", "id", "property", "value"}, &RuntimeAgent::handleObjectSet);
    add("object.invoke", {"objectName", "id", "method"}, &RuntimeAgent::handleObjectInvoke);
    add("action.trigger", {"objectName", "id"}, &RuntimeAgent::handleActionTrigger);
    add("widget.click", {"objectName", "id"}, &RuntimeAgent::handleWidgetClick);
    add("event.subscribe", {"all", "prefixes"}, &RuntimeAgent::handleEventSubscribe);
    add("event.history", {"afterSequence", "limit", "prefixes"}, &RuntimeAgent::handleEventHistory);
    add("module.list", {}, &RuntimeAgent::handleModuleList);
    add("patch.entries", {}, &RuntimeAgent::handlePatchEntries);
    add("patch.release", {"bindingIds", "entry", "object", "offset", "removeGateways"},
        &RuntimeAgent::handlePatchRelease);
    add("patch.check", {"symbols"}, &RuntimeAgent::handlePatchCheck);
    add("snippet.load", {"path", "acceptUnchecked", "acceptHeaders"}, &RuntimeAgent::handleSnippetLoad);
    add("snippet.run", {"moduleId", "executor", "target", "request"}, &RuntimeAgent::handleSnippetRun);
    add("snippet.release", {"moduleId", "executor", "target", "request"}, &RuntimeAgent::handleSnippetRelease);
    add("stash.list", {}, &RuntimeAgent::handleStashList);
    add("stash.get", {"key"}, &RuntimeAgent::handleStashGet);
    add("stash.drop", {"key"}, &RuntimeAgent::handleStashDrop);
    add("stash.persist", {"path", "restore"}, &RuntimeAgent::handleStashPersist);
    add("symbol.resolve", {"name", "object", "offset"}, &RuntimeAgent::handleSymbolResolve);
    add("unsafe.status", {}, &RuntimeAgent::handleUnsafeStatus);
    add("unsafe.memory.read", {"address", "size"}, &RuntimeAgent::handleUnsafeMemoryRead);
    add("unsafe.memory.write", {"address", "base64"}, &RuntimeAgent::handleUnsafeMemoryWrite);
    add("unsafe.crash", {}, &RuntimeAgent::handleUnsafeCrash);
    add("process.quit", {}, &RuntimeAgent::handleProcessQuit);
}

bool RuntimeAgent::registerCommand(QString name,
                                   QStringList parameters,
                                   CommandHandler handler)
{
    if (name.isEmpty() || !handler) {
        return false;
    }
    const bool taken = std::any_of(m_commands.begin(), m_commands.end(),
                                   [&name](const CommandEntry& entry) {
                                       return entry.name == name;
                                   });
    if (taken) {
        return false;
    }
    m_commands.push_back(
        CommandEntry{std::move(name), std::move(parameters), std::move(handler)});
    return true;
}

bool RuntimeAgent::registerExecutor(QString name, SnippetExecutor executor)
{
    // "gui" and "object" are the core's own, and the empty name is what a
    // request that says nothing falls back to, so none is an application's to
    // take.
    if (name.isEmpty() || !executor || name == QStringLiteral("gui")
        || name == QStringLiteral("object") || m_executors.contains(name)) {
        return false;
    }
    m_executors.insert(std::move(name), std::move(executor));
    return true;
}

bool RuntimeAgent::registerHelloField(QString name, std::function<QJsonValue()> value)
{
    if (name.isEmpty() || !value || m_helloFields.contains(name)
        || coreHello().contains(name)) {
        return false;
    }
    m_helloFields.insert(std::move(name), std::move(value));
    return true;
}

bool RuntimeAgent::parseUnsignedInteger(const QJsonValue& value, quint64& result)
{
    if (value.isString()) {
        const QString text = value.toString().trimmed();
        if (text.isEmpty()) {
            return false;
        }
        bool ok = false;
        const quint64 parsed = text.toULongLong(&ok, 10);
        if (ok) {
            result = parsed;
        }
        return ok;
    }
    if (value.isDouble()) {
        const double number = value.toDouble();
        if (std::isfinite(number) && number >= 0.0
            && number <= maximumExactJsonInteger && std::floor(number) == number) {
            result = static_cast<quint64>(number);
            return true;
        }
    }
    return false;
}

void RuntimeAgent::dispatchRequest(QLocalSocket* socket,
                                   const QJsonValue& requestId,
                                   const QString& command,
                                   const QJsonObject& parameters)
{
    // A delivery can add this operation to a host whose command table already
    // exists and whose candidates were loaded earlier. Install its handler
    // before either discovery or invocation, without loading a module again.
    const auto replace = QStringLiteral("snippet.replace");
    if (command == replace || command == QStringLiteral("help")) {
        (void)registerCommand(replace, {QStringLiteral("pairs"), QStringLiteral("apply")},
            [this](Client client, const QJsonValue& id, const QJsonObject& args) { replaceSnippets(client, id, args); });
    }
    // Modules' layers on this command (command_install), asked before the
    // host's own handler. What a command reads is its host entry's list, or,
    // for a command a module added, the list of the layer that added it.
    std::vector<CommandLayer> layers;
    const CommandLayer* adding = nullptr;
    for (const CommandLayer& layer : m_commandLayers) {
        if (layer.name == command) {
            layers.push_back(layer);
            if (layer.adds && adding == nullptr) {
                adding = &layer;
            }
        }
    }
    if (!layers.empty()) {
        const auto entry = std::find_if(m_commands.begin(), m_commands.end(),
                                        [&command](const CommandEntry& each) {
                                            return each.name == command;
                                        });
        if (entry == m_commands.end() && adding == nullptr) {
            sendError(socket, requestId, QStringLiteral("unknown_command"), command);
            return;
        }
        const QStringList reads = entry != m_commands.end() ? entry->parameters : adding->parameters;
        for (auto it = parameters.begin(); it != parameters.end(); ++it) {
            if (!reads.contains(it.key())) {
                sendError(socket, requestId, QStringLiteral("unknown_parameter"),
                          QStringLiteral("%1 does not read %2; it reads %3")
                              .arg(command, it.key(),
                                   reads.isEmpty() ? QStringLiteral("nothing")
                                                   : reads.join(QStringLiteral(", "))));
                return;
            }
        }
        LayeredRequest request;
        request.agent = this;
        request.client = Client(this, socket);
        request.requestId = requestId;
        request.name = command;
        request.parameters = parameters;
        request.layers = std::move(layers);
        request.next = request.layers.size();
        dispatchToLayers(request, parameters);
        if (!request.answered) {
            sendError(request.client, requestId, QStringLiteral("command_unanswered"),
                      QStringLiteral("a module's handler on %1 returned without answering or "
                                     "handing the request on")
                          .arg(command));
        }
        return;
    }
    for (const CommandEntry& entry : m_commands) {
        if (command != entry.name) {
            continue;
        }
        // A parameter nobody reads makes a request that succeeds and does
        // nothing, and the caller cannot tell the difference from one that
        // worked. Refusing turns that into a failure the first time it is
        // sent.
        for (auto it = parameters.begin(); it != parameters.end(); ++it) {
            if (!entry.parameters.contains(it.key())) {
                sendError(socket, requestId, QStringLiteral("unknown_parameter"),
                          QStringLiteral("%1 does not read %2; it reads %3")
                              .arg(command, it.key(),
                                   entry.parameters.isEmpty()
                                       ? QStringLiteral("nothing")
                                       : entry.parameters.join(QStringLiteral(", "))));
                return;
            }
        }
        entry.handler(Client(this, socket), requestId, parameters);
        return;
    }
    sendError(socket, requestId, QStringLiteral("unknown_command"), command);
}

void RuntimeAgent::dispatchToLayers(LayeredRequest& request, const QJsonObject& parameters)
{
    if (request.next == 0) {
        // Below every layer: the host's own handler, which answers itself,
        // now or later, or nothing when a module added the command.
        request.answered = true;
        for (const CommandEntry& entry : m_commands) {
            if (entry.name == request.name) {
                entry.handler(request.client, request.requestId, parameters);
                return;
            }
        }
        sendError(request.client, request.requestId, QStringLiteral("command_unanswered"),
                  QStringLiteral("%1 has no handler below the layer that handed it on")
                      .arg(request.name));
        return;
    }
    const CommandLayer layer = request.layers[--request.next];
    const QByteArray json = QJsonDocument(parameters).toJson(QJsonDocument::Compact);
    layer.handler(layer.user, &request, json.constData());
}

void RuntimeAgent::handleHello(QLocalSocket* socket,
                                 const QJsonValue& requestId,
                                 const QJsonObject&)
{
    sendSuccess(socket, requestId, hello());
    return;
}

void RuntimeAgent::handleHelp(QLocalSocket* socket,
                                 const QJsonValue& requestId,
                                 const QJsonObject& parameters)
{
    // The names, or with detail each command with what it reads, whether the
    // host handles it, and every module's layer on it with its owner.
    sendSuccess(socket, requestId,
                parameters.value(QStringLiteral("detail")).toBool() ? commandDetail()
                                                                    : commandList());
    return;
}

void RuntimeAgent::handleObjectTree(QLocalSocket* socket,
                                 const QJsonValue& requestId,
                                 const QJsonObject& parameters)
{
    QString error;
    const bool hasSelector = parameters.contains(QStringLiteral("objectName"))
        || parameters.contains(QStringLiteral("id"));
    QObject* root = hasSelector ? resolveObject(parameters, error) : m_registry.root();
    if (root == nullptr) {
        sendError(socket, requestId, QStringLiteral("object_not_found"), error);
        return;
    }
    sendSuccess(socket, requestId,
                m_registry.tree(root, parameters.value(QStringLiteral("maxDepth")).toInt(8)));
    return;
}

void RuntimeAgent::handleObjectList(QLocalSocket* socket,
                                 const QJsonValue& requestId,
                                 const QJsonObject&)
{
    sendSuccess(socket, requestId, m_registry.flatList());
    return;
}

void RuntimeAgent::handleObjectDescribe(QLocalSocket* socket,
                                 const QJsonValue& requestId,
                                 const QJsonObject& parameters)
{
    QString error;
    QObject* object = resolveObject(parameters, error);
    if (object == nullptr) {
        sendError(socket, requestId, QStringLiteral("object_not_found"), error);
        return;
    }
    sendSuccess(socket, requestId, m_registry.describe(
        object, parameters.value(QStringLiteral("includeValues")).toBool(true)));
    return;
}

void RuntimeAgent::handleObjectGet(QLocalSocket* socket,
                                 const QJsonValue& requestId,
                                 const QJsonObject& parameters)
{
    QString error;
    QObject* object = resolveObject(parameters, error);
    if (object == nullptr) {
        sendError(socket, requestId, QStringLiteral("object_not_found"), error);
        return;
    }
    const QString propertyName = parameters.value(QStringLiteral("property")).toString();
    if (propertyName.isEmpty()) {
        sendError(socket, requestId, QStringLiteral("missing_parameter"),
                  QStringLiteral("property is required"));
        return;
    }
    const QVariant value = object->property(propertyName.toUtf8().constData());
    if (!value.isValid()) {
        sendError(socket, requestId, QStringLiteral("property_not_found"), propertyName);
        return;
    }
    sendSuccess(socket, requestId, ObjectRegistry::variantToJson(value));
    return;
}

void RuntimeAgent::handleObjectSet(QLocalSocket* socket,
                                 const QJsonValue& requestId,
                                 const QJsonObject& parameters)
{
    QString error;
    QObject* object = resolveObject(parameters, error);
    if (object == nullptr) {
        sendError(socket, requestId, QStringLiteral("object_not_found"), error);
        return;
    }
    const QString propertyName = parameters.value(QStringLiteral("property")).toString();
    if (propertyName.isEmpty()) {
        sendError(socket, requestId, QStringLiteral("missing_parameter"),
                  QStringLiteral("property is required"));
        return;
    }
    const QByteArray propertyUtf8 = propertyName.toUtf8();
    const int propertyIndex = object->metaObject()->indexOfProperty(propertyUtf8.constData());
    bool written = false;
    if (propertyIndex >= 0) {
        const QMetaProperty property = object->metaObject()->property(propertyIndex);
        QVariant value;
        if (!ObjectRegistry::jsonToPropertyValue(
                parameters.value(QStringLiteral("value")), property, value, error)) {
            sendError(socket, requestId, QStringLiteral("conversion_failed"), error);
            return;
        }
        written = property.write(object, value);
    } else {
        // A JSON null clears a dynamic property: QObject removes one that is
        // set to an invalid QVariant, while QJsonValue::toVariant() of a null
        // gives a valid variant holding nullptr, which would keep it.
        const QJsonValue requested = parameters.value(QStringLiteral("value"));
        const bool clearing = requested.isNull();
        (void)object->setProperty(propertyUtf8.constData(),
                                  clearing ? QVariant() : requested.toVariant());
        // QObject::setProperty() returns false both when it creates a
        // dynamic property and when it removes one, so the outcome is read
        // from the object's list of dynamic properties instead.
        written = object->dynamicPropertyNames().contains(propertyUtf8) != clearing;
    }
    if (!written) {
        sendError(socket, requestId, QStringLiteral("property_write_failed"), propertyName);
        return;
    }
    sendSuccess(socket, requestId, m_registry.describe(object));
    return;
}

void RuntimeAgent::handleObjectInvoke(QLocalSocket* socket,
                                 const QJsonValue& requestId,
                                 const QJsonObject& parameters)
{
    QString error;
    QObject* object = resolveObject(parameters, error);
    if (object == nullptr) {
        sendError(socket, requestId, QStringLiteral("object_not_found"), error);
        return;
    }
    const QByteArray methodName = parameters.value(QStringLiteral("method")).toString().toUtf8();
    bool invoked = false;
    QString matchedSignature;
    const QMetaObject* metaObject = object->metaObject();
    for (int index = 0; index < metaObject->methodCount(); ++index) {
        const QMetaMethod method = metaObject->method(index);
        if (method.name() == methodName && method.parameterCount() == 0) {
            invoked = method.invoke(object, Qt::DirectConnection);
            matchedSignature = QString::fromLatin1(method.methodSignature());
            break;
        }
    }
    if (!invoked) {
        sendError(socket, requestId, QStringLiteral("invoke_failed"),
                  QStringLiteral("no invokable zero-argument method named %1")
                      .arg(QString::fromUtf8(methodName)));
        return;
    }
    sendSuccess(socket, requestId, QJsonObject{
        {QStringLiteral("invoked"), true},
        {QStringLiteral("signature"), matchedSignature},
    });
    return;
}

void RuntimeAgent::handleActionTrigger(QLocalSocket* socket,
                                 const QJsonValue& requestId,
                                 const QJsonObject& parameters)
{
    QString error;
    QObject* object = resolveObject(parameters, error);
    QAction* action = qobject_cast<QAction*>(object);
    if (action == nullptr) {
        sendError(socket, requestId, QStringLiteral("not_an_action"), error.isEmpty()
            ? QStringLiteral("selected object is not a QAction") : error);
        return;
    }
    action->trigger();
    sendSuccess(socket, requestId, QJsonObject{
        {QStringLiteral("objectName"), action->objectName()},
        {QStringLiteral("checked"), action->isChecked()},
    });
    return;
}

void RuntimeAgent::handleWidgetClick(QLocalSocket* socket,
                                 const QJsonValue& requestId,
                                 const QJsonObject& parameters)
{
    QString error;
    QObject* object = resolveObject(parameters, error);
    QAbstractButton* button = qobject_cast<QAbstractButton*>(object);
    if (button == nullptr) {
        sendError(socket, requestId, QStringLiteral("not_a_button"), error.isEmpty()
            ? QStringLiteral("selected object is not a QAbstractButton") : error);
        return;
    }
    button->click();
    sendSuccess(socket, requestId, true);
    return;
}

void RuntimeAgent::handleEventSubscribe(QLocalSocket* socket,
                                 const QJsonValue& requestId,
                                 const QJsonObject& parameters)
{
    auto iterator = m_clients.find(socket);
    if (iterator == m_clients.end()) {
        sendError(socket, requestId, QStringLiteral("client_gone"), QStringLiteral("client not found"));
        return;
    }
    QStringList prefixes;
    QString error;
    if (!parseEventPrefixes(parameters.value(QStringLiteral("prefixes")), prefixes, error)) {
        sendError(socket, requestId, QStringLiteral("invalid_prefixes"), error);
        return;
    }
    iterator->allEvents = parameters.value(QStringLiteral("all")).toBool(false);
    iterator->eventPrefixes = std::move(prefixes);
    sendSuccess(socket, requestId, QJsonObject{
        {QStringLiteral("all"), iterator->allEvents},
        {QStringLiteral("prefixes"), QJsonArray::fromStringList(iterator->eventPrefixes)},
    });
    return;
}

void RuntimeAgent::handleEventHistory(QLocalSocket* socket,
                                 const QJsonValue& requestId,
                                 const QJsonObject& parameters)
{
    quint64 afterSequence = 0;
    const QJsonValue afterValue = parameters.value(QStringLiteral("afterSequence"));
    const bool sequenceOk = afterValue.isUndefined()
        || parseUnsignedInteger(afterValue, afterSequence);
    if (!sequenceOk) {
        sendError(socket, requestId, QStringLiteral("invalid_sequence"),
                  QStringLiteral("afterSequence must be an unsigned integer"));
        return;
    }

    const int limit = std::max(1, parameters.value(QStringLiteral("limit")).toInt(defaultHistoryPage));
    QStringList prefixes;
    QString prefixError;
    if (!parseEventPrefixes(
            parameters.value(QStringLiteral("prefixes")), prefixes, prefixError)) {
        sendError(socket, requestId, QStringLiteral("invalid_prefixes"), prefixError);
        return;
    }

    // Sequence numbers rise through the history, with gaps where a number went
    // to an event that is not kept (agent.connected, sent only to the client
    // that connected), so the first event after afterSequence is found by
    // bisection.
    QJsonArray events;
    const auto first = std::partition_point(
        m_eventHistory.cbegin(), m_eventHistory.cend(), [afterSequence](const QJsonObject& event) {
            return event.value(QStringLiteral("sequence")).toString().toULongLong() <= afterSequence;
        });
    for (auto at = first; at != m_eventHistory.cend(); ++at) {
        const QJsonObject& event = *at;
        const QString eventName = event.value(QStringLiteral("event")).toString();
        bool matches = prefixes.isEmpty();
        for (const QString& prefix : prefixes) {
            if (eventName.startsWith(prefix)) {
                matches = true;
                break;
            }
        }
        if (matches) {
            events.append(event);
            if (events.size() >= limit) {
                break;
            }
        }
    }
    sendSuccess(socket, requestId, events);
    return;
}

void RuntimeAgent::handlePatchEntries(QLocalSocket* socket,
                                      const QJsonValue& requestId,
                                      const QJsonObject&)
{
    sendSuccess(socket, requestId, runtime_agent::PatchService::instance().entries());
}

// An operator releasing bindings without their modules' help: by id, or every
// binding on one entry, named by its dynamic symbol or its address.
void RuntimeAgent::handlePatchRelease(QLocalSocket* socket,
                                      const QJsonValue& requestId,
                                      const QJsonObject& parameters)
{
    runtime_agent::PatchService& service = runtime_agent::PatchService::instance();
    const bool removeGateways = parameters.value(QStringLiteral("removeGateways")).toBool(false);
    std::vector<std::uint64_t> released;
    QString error;
    std::int32_t code = RUNTIME_AGENT_PATCH_UNBIND_REFUSED;
    if (parameters.contains(QStringLiteral("entry"))) {
        const QString name = parameters.value(QStringLiteral("entry")).toString();
        QString unknown;
        void* entry = runtime_agent::PatchService::targetFrom(
            parameters.value(QStringLiteral("entry")), parameters.value(QStringLiteral("object")),
            parameters.value(QStringLiteral("offset")), unknown);
        if (entry == nullptr) {
            sendError(socket, requestId, QStringLiteral("unknown_entry"),
                      QStringLiteral("%1: %2").arg(name, unknown));
            return;
        }
        code = service.releaseEntry(entry, removeGateways, released, error);
    } else {
        std::vector<std::uint64_t> ids;
        for (const QJsonValue& value : parameters.value(QStringLiteral("bindingIds")).toArray()) {
            quint64 id = 0;
            if (!parseUnsignedInteger(value, id)) {
                sendError(socket, requestId, QStringLiteral("invalid_binding_id"),
                          QStringLiteral("binding ids are unsigned integers"));
                return;
            }
            ids.push_back(id);
        }
        if (ids.empty()) {
            sendError(socket, requestId, QStringLiteral("missing_parameter"),
                      QStringLiteral("name bindingIds or an entry"));
            return;
        }
        code = service.release(ids, removeGateways, released, error);
    }
    if (code != RUNTIME_AGENT_PATCH_OK) {
        sendError(socket, requestId, QStringLiteral("release_refused"), error);
        return;
    }
    QJsonArray ids;
    for (const std::uint64_t id : released) {
        ids.append(QString::number(id));
    }
    QJsonObject result{{QStringLiteral("released"), ids},
                       {QStringLiteral("entries"), service.entries()}};
    if (!error.isEmpty()) {
        result.insert(QStringLiteral("note"), error);
    }
    publishEvent(QStringLiteral("patch.released"), result);
    sendSuccess(socket, requestId, result);
}

void RuntimeAgent::handlePatchCheck(QLocalSocket* socket,
                                    const QJsonValue& requestId,
                                    const QJsonObject& parameters)
{
    const QJsonValue symbols = parameters.value(QStringLiteral("symbols"));
    if (!symbols.isArray()) {
        sendError(socket, requestId, QStringLiteral("invalid_params"),
                  QStringLiteral("symbols must be an array of symbol names, \"0x\" addresses, or "
                                 "{symbol, object, offset} objects"));
        return;
    }
    QJsonArray result;
    for (const QJsonValue& value : symbols.toArray()) {
        // A name, an address, or a name in one object, picked by offset among
        // several local functions of that name.
        result.append(runtime_agent::PatchService::instance().checkNamed(value));
    }
    sendSuccess(socket, requestId, result);
}

RuntimeAgent::ModuleRegistry::Borrow RuntimeAgent::borrowRecords(QLocalSocket* socket,
                                                                 const QJsonValue& requestId)
{
    auto borrow = ModuleRegistry::selected(m_modules).borrow();
    if (!borrow) {
        sendError(socket, requestId, QStringLiteral("registry_draining"),
                  QStringLiteral("the module registry is waiting to migrate its records"));
    }
    return borrow;
}

void RuntimeAgent::handleModuleList(QLocalSocket* socket,
                                 const QJsonValue& requestId,
                                 const QJsonObject&)
{
    auto borrow = borrowRecords(socket, requestId);
    if (!borrow) {
        return;
    }
    sendSuccess(socket, requestId, withShares(ModuleRegistry::selected(m_modules).list()));
    return;
}

QJsonArray RuntimeAgent::withShares(const QJsonArray& modules) const
{
    // The shared objects each module joins, from the core's index of joins
    // (include/agent/shared_object.h), so the cost is the number of joins.
    // The rule is equality of one identity per object name: a name joined at
    // two identities is split. A join whose identity was never written is
    // reported as a module built without the record step, and a join held by
    // a generation that another generation of its name has replaced as the
    // installed one (its "<name>/installed" mark, include/agent/module_handover.h)
    // is a fault of that module, whose keeper outlived its release; neither
    // counts towards a split.
    const QList<qtra::Join> joins = qtra::joins();
    if (joins.isEmpty()) return modules;
    QMutexLocker lock(&m_stashMutex);
    const auto superseded = [this](const QJsonObject& module) {
        const QByteArray name = module.value(QStringLiteral("name")).toString().toUtf8();
        const auto mark = m_stash.constFind(QString::fromUtf8(module_handover::key(name.constData(), "installed")));
        return mark != m_stash.constEnd()
            && QString::number(mark->moduleId) != module.value(QStringLiteral("id")).toString();
    };
    const auto unrecorded = [](const qtra::Join& join) {
        return join.identity.startsWith(QLatin1String(qtra::unrecordedPrefix));
    };
    QHash<QString, QJsonObject> byPath;
    for (const QJsonValue& value : modules) {
        const QJsonObject module = value.toObject();
        byPath.insert(module.value(QStringLiteral("path")).toString(), module);
    }
    // A successor still calls the resident implementation for unchanged state.
    // Its joins have the resident file's path. Attribute them to the installed
    // owner, while keeping the physical file visible as runtimePath.
    for (const QJsonValue& value : modules) {
        const auto module = value.toObject();
        const auto runtime = module.value(QStringLiteral("runtimePath")).toString();
        if (!runtime.isEmpty() && !superseded(module)) byPath.insert(runtime, module);
    }
    QHash<QString, QSet<QString>> identities;
    for (const qtra::Join& join : joins) {
        const auto module = byPath.constFind(join.path);
        if (!unrecorded(join) && module != byPath.constEnd() && !superseded(*module))
            identities[join.object].insert(join.identity);
    }
    QJsonArray result;
    for (const QJsonValue& value : modules) {
        QJsonObject module = value.toObject();
        const bool replaced = superseded(module);
        QJsonArray shares;
        for (const qtra::Join& join : joins) {
            if (byPath.value(join.path).value(QStringLiteral("id")) != module.value(QStringLiteral("id"))) continue;
            QJsonObject share{{QStringLiteral("object"), join.object}, {QStringLiteral("identity"), join.identity},
                              {QStringLiteral("split"), !unrecorded(join) && !replaced
                                                            && identities.value(join.object).size() > 1}};
            if (unrecorded(join))
                share.insert(QStringLiteral("problem"),
                             QStringLiteral("built without the step that writes the interface record, so it "
                                            "shares the object with no other module"));
            else if (replaced)
                share.insert(QStringLiteral("problem"),
                             QStringLiteral("another generation of this module is installed, and this one still "
                                            "holds its join: its keeper outlived its release"));
            shares.append(share);
        }
        if (!shares.isEmpty()) module.insert(QStringLiteral("shares"), shares);
        result.append(module);
    }
    return result;
}

void RuntimeAgent::handleSnippetLoad(QLocalSocket* socket,
                                 const QJsonValue& requestId,
                                 const QJsonObject& parameters)
{
    auto borrow = borrowRecords(socket, requestId);
    if (!borrow) {
        return;
    }
    QString error;
    runtime_agent::ModuleRegistry::Acceptance accept;
    accept.unchecked = parameters.value(QStringLiteral("acceptUnchecked")).toBool(false);
    for (const QJsonValue& header : parameters.value(QStringLiteral("acceptHeaders")).toArray()) {
        accept.headers.append(header.toString());
    }
    RuntimeAgent::LoadedModule* module = ModuleRegistry::selected(m_modules).loadSnippet(
        parameters.value(QStringLiteral("path")).toString(), error, accept);
    if (module == nullptr) {
        sendError(socket, requestId, QStringLiteral("load_failed"), error);
        return;
    }
    QJsonObject result{
        {QStringLiteral("moduleId"), QString::number(module->id)},
        {QStringLiteral("name"), module->name},
        {QStringLiteral("path"), module->path},
    };
    runtime_agent::module_admission::insert(
        result, runtime_agent::ModuleAdmission{module->admittedBy, module->interfaceCompared,
                                               module->acceptedHeaders});
    const auto* replacement = module->replacement();
    result.insert(QStringLiteral("retainedRuntime"), replacement ? QJsonValue(QString::fromLatin1(replacement->runtime_identity))
                                                               : QJsonValue(QJsonValue::Null));
    publishEvent(QStringLiteral("snippet.loaded"), result);
    sendSuccess(socket, requestId, result);
    return;
}

void RuntimeAgent::replaceSnippets(Client client, const QJsonValue& requestId, const QJsonObject& parameters)
{
    const bool apply = parameters.value(QStringLiteral("apply")).toBool();
    const auto pairs = parameters.value(QStringLiteral("pairs")).toArray();
    auto refuse = [&](const QString& reason) {
        sendSuccess(client, requestId, QJsonObject{{QStringLiteral("ready"), false}, {QStringLiteral("reason"), reason}});
    };
    if (pairs.isEmpty() || (parameters.contains(QStringLiteral("apply")) && !parameters.value(QStringLiteral("apply")).isBool())) {
        refuse(QStringLiteral("supply nonempty outgoing/incoming ID pairs and a boolean apply"));
        return;
    }
    if (QThread::currentThread() != QCoreApplication::instance()->thread() || !m_operationsInProgress.empty()) {
        refuse(QStringLiteral("publication needs the GUI thread between module operations"));
        return;
    }
    const auto borrow = ModuleRegistry::selected(m_modules).borrow();
    if (!borrow) {
        refuse(QStringLiteral("the module registry is waiting to migrate its records"));
        return;
    }
    const auto installedWriter = [this](const LoadedModule* module) {
        const auto key = module_handover::key(module->name.toUtf8().constData(), "installed");
        QMutexLocker lock(&m_stashMutex);
        const auto mark = m_stash.constFind(QString::fromUtf8(key));
        return mark == m_stash.constEnd() ? quint64(0) : mark->moduleId;
    };
    struct Selection { LoadedModule* incoming; void* runtime; RuntimeAgentHost host; };
    std::vector<Selection> selections;
    QSet<QString> names;
    for (const auto& value : pairs) {
        const auto pair = value.toObject();
        quint64 oldId, newId;
        if (!parseUnsignedInteger(pair.value(QStringLiteral("outgoing")), oldId) ||
            !parseUnsignedInteger(pair.value(QStringLiteral("incoming")), newId) || oldId == newId) {
            refuse(QStringLiteral("each pair needs two distinct module IDs"));
            return;
        }
        auto* old = ModuleRegistry::selected(m_modules).module(oldId);
        auto* next = ModuleRegistry::selected(m_modules).module(newId);
        if (!old || !next || old->name != next->name || names.contains(old->name)) {
            refuse(QStringLiteral("each pair must identify one distinct installed module and its successor"));
            return;
        }
        if (old->admittedBy != QStringLiteral("interface") || next->admittedBy != QStringLiteral("interface")) {
            refuse(QStringLiteral("%1: coordinated replacement requires interface admission of both modules").arg(old->name));
            return;
        }
        if (old->declaredExecutor.isEmpty() || old->declaredExecutor == QStringLiteral("object") ||
            old->declaredExecutor != next->declaredExecutor) {
            refuse(QStringLiteral("%1: both drawing modules must declare the same non-object executor").arg(old->name));
            return;
        }
        names.insert(old->name);
        const auto* a = old->replacement();
        const auto* b = next->replacement();
        if (!a || !b || !a->runtime_identity || !b->runtime_identity || !*a->runtime_identity ||
            std::strcmp(a->runtime_identity, b->runtime_identity) || !a->active_runtime || !b->select) {
            refuse(QStringLiteral("%1: the modules do not retain the same compiled runtime").arg(old->name));
            return;
        }
        if (installedWriter(old) != oldId) {
            refuse(QStringLiteral("%1: outgoing ID is no longer installed").arg(old->name));
            return;
        }
        void* runtime = a->active_runtime();
        if (!runtime || !a->between_frames || !a->between_frames()) {
            refuse(QStringLiteral("%1: outgoing runtime is not ready for transfer").arg(old->name));
            return;
        }
        if (void* other = b->active_runtime ? b->active_runtime() : nullptr; other && other != runtime) {
            refuse(QStringLiteral("%1: incoming generation already has a different runtime").arg(next->name));
            return;
        }
        selections.push_back({next, runtime, hostFor(next, nullptr)});
    }
    if (apply) {
        // No event processing between validation and the last selection.
        for (auto& selection : selections) {
            auto* module = selection.incoming;
            const ModuleRegistry::Borrow::NativeCall native(borrow, ModuleRegistry::selected(m_modules).slot(module->id));
            module->replacement()->select(selection.runtime, &selection.host);
        }
    }
    QJsonArray unconfirmed;
    if (apply) {
        for (const auto& selection : selections) {
            const auto* module = selection.incoming;
            if (installedWriter(module) != module->id) unconfirmed.append(QString::number(module->id));
        }
    }
    sendSuccess(client, requestId, QJsonObject{{QStringLiteral("ready"), true}, {QStringLiteral("applied"), apply},
                                              {QStringLiteral("unconfirmed"), unconfirmed}, {QStringLiteral("pairs"), pairs}});
}

void RuntimeAgent::handleSnippetRun(QLocalSocket* socket,
                                 const QJsonValue& requestId,
                                 const QJsonObject& parameters)
{
    auto borrow = borrowRecords(socket, requestId);
    if (!borrow) {
        return;
    }
    quint64 moduleId = 0;
    const bool ok = parseUnsignedInteger(
        parameters.value(QStringLiteral("moduleId")), moduleId);
    RuntimeAgent::LoadedModule* module = ModuleRegistry::selected(m_modules).module(ok ? moduleId : 0);
    if (module == nullptr || module->kind != QLatin1String("snippet")) {
        sendError(socket, requestId, QStringLiteral("module_not_found"),
                  QStringLiteral("snippet module was not found"));
        return;
    }

    // A module that declares its executor in its descriptor runs there: a
    // request that names none gets it, and one that names another is refused,
    // since running a widget-building module under render corrupts the heap.
    namespace declared = runtime_agent::declared_executor;
    QString executor = parameters.value(QStringLiteral("executor")).toString();
    if (!module->declaredExecutor.isEmpty()) {
        if (declared::namesAnother(parameters, module->declaredExecutor, declared::Verb::Run)) {
            sendError(socket, requestId, QString::fromLatin1(declared::refusalCode),
                      declared::refusal(module->declaredExecutor, declared::Verb::Run));
            return;
        }
        executor = module->declaredExecutor;
    }
    if (executor.isEmpty()) {
        executor = QStringLiteral("gui");
    }
    if (!executorExists(executor)) {
        sendError(socket, requestId, QStringLiteral("invalid_executor"),
                  QStringLiteral("executor must be one of: %1").arg(executorChoices()));
        return;
    }
    QObject* target = nullptr;
    if (executor == QStringLiteral("object")) {
        QString error;
        target = resolveObject(parameters.value(QStringLiteral("target")).toObject(), error);
        if (target == nullptr) {
            sendError(socket, requestId, QStringLiteral("object_not_found"), error);
            return;
        }
    }

    const quint64 operationId = m_nextOperationId++;
    sendSuccess(socket, requestId, QJsonObject{
        {QStringLiteral("operationId"), QString::number(operationId)},
        {QStringLiteral("moduleId"), QString::number(module->id)},
        {QStringLiteral("executor"), executor},
    });

    runSnippet(std::move(borrow), module, operationId, executor, target,
               parameters.value(QStringLiteral("request")));
    return;
}

void RuntimeAgent::handleSnippetRelease(QLocalSocket* socket,
                                 const QJsonValue& requestId,
                                 const QJsonObject& parameters)
{
    auto borrow = borrowRecords(socket, requestId);
    if (!borrow) {
        return;
    }
    quint64 moduleId = 0;
    const bool ok = parseUnsignedInteger(
        parameters.value(QStringLiteral("moduleId")), moduleId);
    RuntimeAgent::LoadedModule* module = ModuleRegistry::selected(m_modules).module(ok ? moduleId : 0);
    if (module == nullptr || module->kind != QLatin1String("snippet")) {
        sendError(socket, requestId, QStringLiteral("module_not_found"),
                  QStringLiteral("snippet module was not found"));
        return;
    }
    // A module that declares no release is answering, not failing. The
    // caller needs to tell that apart from a release that ran and broke,
    // which is the whole reason this is a declaration and not a convention.
    if (!module->declaresRelease()) {
        sendError(socket, requestId, QStringLiteral("no_release_declared"),
                  QStringLiteral("this module declares no release entry point"));
        return;
    }

    // Release has to run where install ran: an event filter on a
    // worker-thread object comes off under that object's thread, and GL
    // teardown needs the context current.
    // Preference order: what the caller said, then where the module last
    // ran successfully, then where it last ran at all. The third exists
    // because a run that installs and then fails records no success while
    // leaving state behind, and its attempt is the only place that state
    // can safely be torn down from. Reported so a caller can tell which
    // was used without having to assume.
    // A declared executor comes before everything else, and a request naming
    // another is refused, as for snippet.run.
    const bool executorGiven = parameters.contains(QStringLiteral("executor"));
    QString executor;
    QString executorSource;
    namespace declared = runtime_agent::declared_executor;
    if (!module->declaredExecutor.isEmpty()) {
        if (declared::namesAnother(parameters, module->declaredExecutor, declared::Verb::Release)) {
            sendError(socket, requestId, QString::fromLatin1(declared::refusalCode),
                      declared::refusal(module->declaredExecutor, declared::Verb::Release));
            return;
        }
        executor = module->declaredExecutor;
        executorSource = QStringLiteral("declared");
    } else if (executorGiven) {
        executor = parameters.value(QStringLiteral("executor")).toString();
        executorSource = QStringLiteral("request");
    } else if (module->hadSuccessfulRun) {
        executor = module->lastExecutor;
        executorSource = QStringLiteral("recorded");
    } else if (module->hadAttemptedRun) {
        executor = module->lastAttemptedExecutor;
        executorSource = QStringLiteral("attempted");
    } else {
        sendError(socket, requestId, QStringLiteral("no_recorded_executor"),
                  QStringLiteral("this module has never been run, so it cannot have "
                                 "installed anything and there is no executor to "
                                 "release under; pass one explicitly to try anyway"));
        return;
    }
    if (!executorExists(executor)) {
        sendError(socket, requestId, QStringLiteral("invalid_executor"),
                  QStringLiteral("executor must be one of: %1").arg(executorChoices()));
        return;
    }

    QObject* target = nullptr;
    if (executor == QStringLiteral("object")) {
        if (parameters.contains(QStringLiteral("target"))) {
            QString error;
            target = resolveObject(parameters.value(QStringLiteral("target")).toObject(),
                                   error);
            if (target == nullptr) {
                sendError(socket, requestId, QStringLiteral("object_not_found"), error);
                return;
            }
        } else {
            // Follows whichever record supplied the executor, so an
            // attempted release carries the target that attempt used. A
            // recorded target can be gone by now: say so instead of quietly
            // running the release somewhere else, because where it
            // runs is the caller's decision to make.
            target = executorSource == QStringLiteral("attempted")
                ? module->lastAttemptedTarget.data()
                : module->lastTarget.data();
            if (target == nullptr) {
                sendError(socket, requestId, QStringLiteral("recorded_target_gone"),
                          QStringLiteral("the object this module last %1 on no longer "
                                         "exists; pass a target explicitly")
                              .arg(executorSource == QStringLiteral("attempted")
                                       ? QStringLiteral("attempted to run")
                                       : QStringLiteral("ran")));
                return;
            }
        }
    }

    const quint64 operationId = m_nextOperationId++;
    sendSuccess(socket, requestId, QJsonObject{
        {QStringLiteral("operationId"), QString::number(operationId)},
        {QStringLiteral("moduleId"), QString::number(module->id)},
        {QStringLiteral("executor"), executor},
        {QStringLiteral("executorSource"), executorSource},
    });

    runSnippet(std::move(borrow), module, operationId, executor, target,
               parameters.value(QStringLiteral("request")), SnippetEntry::Release);
    return;
}

void RuntimeAgent::handleStashList(QLocalSocket* socket,
                                 const QJsonValue& requestId,
                                 const QJsonObject&)
{
    sendSuccess(socket, requestId, QJsonObject{
        {QStringLiteral("entries"), stashEntries()},
        {QStringLiteral("file"), m_stashFile},
        {QStringLiteral("unreadable"), QJsonArray::fromStringList(m_stashUnreadable)},
    });
    return;
}

void RuntimeAgent::handleStashGet(QLocalSocket* socket,
                                 const QJsonValue& requestId,
                                 const QJsonObject& parameters)
{
    const QString key = parameters.value(QStringLiteral("key")).toString();
    QMutexLocker lock(&m_stashMutex);
    const auto found = m_stash.constFind(key);
    if (found == m_stash.constEnd()) {
        lock.unlock();
        sendError(socket, requestId, QStringLiteral("stash_key_not_found"),
                  QStringLiteral("no stash entry under that key"));
        return;
    }
    const QJsonObject result{
        {QStringLiteral("key"), key},
        {QStringLiteral("size"), static_cast<qint64>(found->bytes.size())},
        {QStringLiteral("monotonicNs"), QString::number(found->monotonicNs)},
        {QStringLiteral("moduleId"), QString::number(found->moduleId)},
        {QStringLiteral("moduleName"), found->moduleName},
        {QStringLiteral("persisted"), found->persisted},
        {QStringLiteral("restored"), found->restored},
        {QStringLiteral("base64"), QString::fromLatin1(found->bytes.toBase64())},
    };
    lock.unlock();
    sendSuccess(socket, requestId, result);
    return;
}

void RuntimeAgent::handleStashDrop(QLocalSocket* socket,
                                 const QJsonValue& requestId,
                                 const QJsonObject& parameters)
{
    const QString key = parameters.value(QStringLiteral("key")).toString();
    sendSuccess(socket, requestId, QJsonObject{
        {QStringLiteral("key"), key},
        {QStringLiteral("dropped"), stashDrop(key)},
    });
    return;
}

void RuntimeAgent::handleStashPersist(QLocalSocket* socket,
                                      const QJsonValue& requestId,
                                      const QJsonObject& parameters)
{
    // The application names the file. A host its launcher has just started,
    // after a crash, takes the entries back first (restore true); a host that
    // was already running keeps its own and writes them there.
    const QString path = parameters.value(QStringLiteral("path")).toString();
    if (path.isEmpty() || !QFileInfo(path).isAbsolute()) {
        sendError(socket, requestId, QStringLiteral("invalid_parameter"),
                  QStringLiteral("path must be an absolute file path"));
        return;
    }
    QJsonObject result{{QStringLiteral("path"), path}};
    if (parameters.value(QStringLiteral("restore")).toBool()) {
        const QJsonObject restored = restoreStashFile(path);
        for (auto it = restored.begin(); it != restored.end(); ++it) result.insert(it.key(), it.value());
    }
    m_stashFile = path;
    m_stashDirty = true;
    writeStashFile();
    m_stashDirty = false;
    m_stashWrite.start();
    result.insert(QStringLiteral("unreadable"), QJsonArray::fromStringList(m_stashUnreadable));
    result.insert(QStringLiteral("writeIntervalMs"), RUNTIME_AGENT_STASH_WRITE_INTERVAL_MS);
    sendSuccess(socket, requestId, result);
}

QJsonObject RuntimeAgent::restoreStashFile(const QString& path)
{
    QJsonArray restored;
    QStringList unreadable;
    QFile file(path);
    if (file.exists()) {
        QJsonParseError error{};
        const QJsonDocument document = file.open(QIODevice::ReadOnly)
            ? QJsonDocument::fromJson(file.readAll(), &error) : QJsonDocument();
        file.close();
        const QJsonValue entries = document.object().value(QStringLiteral("entries"));
        if (!entries.isArray()) {
            // Kept beside the new file, which the next write would otherwise
            // put in its place.
            unreadable.append(path);
            QFile::remove(path + QStringLiteral(".unreadable"));
            QFile::rename(path, path + QStringLiteral(".unreadable"));
        } else {
            QMutexLocker lock(&m_stashMutex);
            int index = 0;
            for (const QJsonValue& value : entries.toArray()) {
                const QJsonObject item = value.toObject();
                const QString key = item.value(QStringLiteral("key")).toString();
                const QString owner = item.value(QStringLiteral("moduleName")).toString();
                const QByteArray encoded = item.value(QStringLiteral("base64")).toString().toLatin1();
                auto decoded = QByteArray::fromBase64Encoding(encoded, QByteArray::AbortOnBase64DecodingErrors);
                if (key.isEmpty() || owner.isEmpty() || !item.value(QStringLiteral("base64")).isString() || !decoded) {
                    unreadable.append(key.isEmpty() ? QStringLiteral("#%1").arg(index) : key);
                } else if (!m_stash.contains(key)) {
                    StashEntry entry;
                    entry.bytes = *decoded;
                    entry.monotonicNs = static_cast<quint64>(m_monotonicClock.nsecsElapsed());
                    entry.moduleName = owner;
                    entry.persisted = true;
                    entry.restored = true;
                    m_stash.insert(key, entry);
                    restored.append(key);
                }
                ++index;
            }
        }
    }
    for (const QString& name : unreadable) {
        qWarning("runtime agent: stash file %s: entry %s is unreadable and was not restored",
                 qPrintable(path), qPrintable(name));
    }
    m_stashUnreadable = unreadable;
    return {{QStringLiteral("restored"), restored}};
}

void RuntimeAgent::writeStashFile()
{
    if (m_stashFile.isEmpty()) return;
    QJsonArray entries;
    {
        QMutexLocker lock(&m_stashMutex);
        for (auto it = m_stash.constBegin(); it != m_stash.constEnd(); ++it) {
            if (!it->persisted) continue;
            entries.append(QJsonObject{
                {QStringLiteral("key"), it.key()},
                {QStringLiteral("moduleName"), it->moduleName},
                {QStringLiteral("base64"), QString::fromLatin1(it->bytes.toBase64())},
            });
        }
    }
    // QSaveFile writes a temporary file beside the target and renames it over
    // the target on commit, so a crash leaves the previous file or the new one.
    QSaveFile file(m_stashFile);
    if (!file.open(QIODevice::WriteOnly)
        || file.write(QJsonDocument(QJsonObject{{QStringLiteral("entries"), entries}}).toJson(QJsonDocument::Compact)) < 0
        || !file.commit()) {
        qWarning("runtime agent: could not write the stash file %s: %s", qPrintable(m_stashFile),
                 qPrintable(file.errorString()));
        m_stashDirty = true;
    }
}

void RuntimeAgent::handleSymbolResolve(QLocalSocket* socket,
                                 const QJsonValue& requestId,
                                 const QJsonObject& parameters)
{
    const QByteArray name = parameters.value(QStringLiteral("name")).toString().toUtf8();
    const QString object = parameters.value(QStringLiteral("object")).toString();
    void* address = nullptr;
    if (object.isEmpty() && !parameters.contains(QStringLiteral("offset"))) {
        // Any dynamic symbol, data as well as functions.
        ::dlerror();
        address = ::dlsym(RTLD_DEFAULT, name.constData());
    }
    if (address == nullptr) {
        // A function by the one rule patch targets are named by, which also
        // reads the .symtab.
        QString unknown;
        address = runtime_agent::PatchService::targetFrom(
            parameters.value(QStringLiteral("name")), parameters.value(QStringLiteral("object")),
            parameters.value(QStringLiteral("offset")), unknown);
        if (address == nullptr) {
            sendError(socket, requestId, QStringLiteral("symbol_not_found"), unknown);
            return;
        }
    }
    sendSuccess(socket, requestId, QJsonObject{
        {QStringLiteral("name"), QString::fromUtf8(name)},
        {QStringLiteral("address"), runtime_agent::addressText(address)},
    });
    return;
}

void RuntimeAgent::handleUnsafeStatus(QLocalSocket* socket,
                                 const QJsonValue& requestId,
                                 const QJsonObject&)
{
    sendSuccess(socket, requestId, QJsonObject{
        {QStringLiteral("enabled"), m_unsafeEnabled},
        {QStringLiteral("environment"), QStringLiteral("QT_RUNTIME_AGENT_UNSAFE=1")},
    });
    return;
}

void RuntimeAgent::handleUnsafeMemoryRead(QLocalSocket* socket,
                                 const QJsonValue& requestId,
                                 const QJsonObject& parameters)
{
    if (!m_unsafeEnabled) {
        sendError(socket, requestId, QStringLiteral("unsafe_disabled"),
                  QStringLiteral("start with QT_RUNTIME_AGENT_UNSAFE=1"));
        return;
    }
    quintptr address = 0;
    const qsizetype size = parameters.value(QStringLiteral("size")).toInt();
    if (!parseAddress(parameters.value(QStringLiteral("address")), address)
        || size <= 0 || size > maximumUnsafeTransferBytes) {
        sendError(socket, requestId, QStringLiteral("invalid_range"),
                  QStringLiteral("use a hex address string and size in 1..65536"));
        return;
    }
    QByteArray data(size, Qt::Uninitialized);
    iovec local{data.data(), static_cast<std::size_t>(size)};
    iovec remote{reinterpret_cast<void*>(address), static_cast<std::size_t>(size)};
    const ssize_t transferred = ::process_vm_readv(
        ::getpid(), &local, 1, &remote, 1, 0);
    if (transferred < 0) {
        const int errorNumber = errno;
        sendError(socket, requestId, QStringLiteral("memory_read_failed"),
                  failedCall("process_vm_readv", errorNumber));
        return;
    }
    data.truncate(static_cast<qsizetype>(transferred));
    sendSuccess(socket, requestId, QJsonObject{
        {QStringLiteral("address"), runtime_agent::addressText(reinterpret_cast<void*>(address))},
        {QStringLiteral("bytesRead"), static_cast<qint64>(transferred)},
        {QStringLiteral("base64"), QString::fromLatin1(data.toBase64())},
    });
    return;
}

void RuntimeAgent::handleUnsafeMemoryWrite(QLocalSocket* socket,
                                 const QJsonValue& requestId,
                                 const QJsonObject& parameters)
{
    if (!m_unsafeEnabled) {
        sendError(socket, requestId, QStringLiteral("unsafe_disabled"),
                  QStringLiteral("start with QT_RUNTIME_AGENT_UNSAFE=1"));
        return;
    }
    quintptr address = 0;
    const QByteArray data = QByteArray::fromBase64(
        parameters.value(QStringLiteral("base64")).toString().toLatin1());
    if (!parseAddress(parameters.value(QStringLiteral("address")), address)
        || data.isEmpty() || data.size() > maximumUnsafeTransferBytes) {
        sendError(socket, requestId, QStringLiteral("invalid_range"),
                  QStringLiteral("use a hex address string and 1..65536 base64 bytes"));
        return;
    }
    iovec local{const_cast<char*>(data.constData()), static_cast<std::size_t>(data.size())};
    iovec remote{reinterpret_cast<void*>(address), static_cast<std::size_t>(data.size())};
    const ssize_t transferred = ::process_vm_writev(
        ::getpid(), &local, 1, &remote, 1, 0);
    if (transferred < 0) {
        const int errorNumber = errno;
        sendError(socket, requestId, QStringLiteral("memory_write_failed"),
                  failedCall("process_vm_writev", errorNumber));
        return;
    }
    sendSuccess(socket, requestId, QJsonObject{
        {QStringLiteral("address"), runtime_agent::addressText(reinterpret_cast<void*>(address))},
        {QStringLiteral("bytesWritten"), static_cast<qint64>(transferred)},
    });
    return;
}

void RuntimeAgent::handleUnsafeCrash(QLocalSocket* socket,
                                 const QJsonValue& requestId,
                                 const QJsonObject&)
{
    if (!m_unsafeEnabled) {
        sendError(socket, requestId, QStringLiteral("unsafe_disabled"),
                  QStringLiteral("start with QT_RUNTIME_AGENT_UNSAFE=1"));
        return;
    }
    sendSuccess(socket, requestId, QStringLiteral("crashing now"));
    socket->flush();
    volatile int* pointer = nullptr;
    *pointer = 1;
    return;
}

void RuntimeAgent::handleProcessQuit(QLocalSocket* socket,
                                 const QJsonValue& requestId,
                                 const QJsonObject&)
{
    sendSuccess(socket, requestId, true);
    socket->flush();
    QTimer::singleShot(0, QCoreApplication::instance(), &QCoreApplication::quit);
    return;
}


void RuntimeAgent::sendSuccess(Client client,
                               const QJsonValue& requestId,
                               const QJsonValue& result)
{
    sendObject(std::move(client), QJsonObject{
        {QStringLiteral("id"), requestId},
        {QStringLiteral("ok"), true},
        {QStringLiteral("result"), result},
    });
}

void RuntimeAgent::sendError(Client client,
                             const QJsonValue& requestId,
                             const QString& code,
                             const QString& message)
{
    sendObject(std::move(client), QJsonObject{
        {QStringLiteral("id"), requestId},
        {QStringLiteral("ok"), false},
        {QStringLiteral("error"), QJsonObject{
            {QStringLiteral("code"), code},
            {QStringLiteral("message"), message},
        }},
    });
}

void RuntimeAgent::sendSuccess(QLocalSocket* socket,
                               const QJsonValue& requestId,
                               const QJsonValue& result)
{
    sendSuccess(Client(this, socket), requestId, result);
}

void RuntimeAgent::sendError(QLocalSocket* socket,
                             const QJsonValue& requestId,
                             const QString& code,
                             const QString& message)
{
    sendError(Client(this, socket), requestId, code, message);
}

void RuntimeAgent::sendObject(Client client, QJsonObject object)
{
    CallbackLease lease(client.m_lifetime);
    if (!lease || lease.get() != this || client.m_owner != this) {
        return;
    }
    if (QThread::currentThread() != thread()) {
        QMetaObject::invokeMethod(
            this,
            [this, client = std::move(client), object = std::move(object)]() mutable {
                sendObject(std::move(client), std::move(object));
            },
            Qt::QueuedConnection);
        return;
    }
    auto* socket = qobject_cast<QLocalSocket*>(client.m_socket.data());
    if (socket == nullptr || !m_clients.contains(socket)
        || socket->state() == QLocalSocket::UnconnectedState) {
        return;
    }
    socket->write(QJsonDocument(object).toJson(QJsonDocument::Compact));
    socket->write("\n");
}

void RuntimeAgent::sendObject(QLocalSocket* socket, const QJsonObject& object)
{
    sendObject(Client(this, socket), object);
}

QObject* RuntimeAgent::resolveObject(const QJsonObject& parameters, QString& error) const
{
    if (parameters.contains(QStringLiteral("objectName"))) {
        const QString name = parameters.value(QStringLiteral("objectName")).toString();
        if (QObject* object = m_registry.byObjectName(name); object != nullptr) {
            return object;
        }
        error = QStringLiteral("no QObject named %1").arg(name);
        return nullptr;
    }
    if (parameters.contains(QStringLiteral("id"))) {
        quint64 id = 0;
        const bool ok = parseUnsignedInteger(parameters.value(QStringLiteral("id")), id);
        if (ok) {
            if (QObject* object = m_registry.byId(id); object != nullptr) {
                return object;
            }
        }
        error = QStringLiteral("no live QObject with id %1").arg(id);
        return nullptr;
    }
    error = QStringLiteral("objectName or id is required");
    return nullptr;
}

QJsonObject RuntimeAgent::coreHello()
{
#ifdef NDEBUG
    constexpr bool optimizedBuild = true;
#else
    constexpr bool optimizedBuild = false;
#endif
    return QJsonObject{
        {QStringLiteral("name"), QCoreApplication::applicationName()},
        {QStringLiteral("protocolVersion"), 1},
        {QStringLiteral("agentAbi"), QStringLiteral("0x%1").arg(RUNTIME_AGENT_ABI, 8, 16, QLatin1Char('0'))},
        {QStringLiteral("pid"), QCoreApplication::applicationPid()},
        {QStringLiteral("uid"), static_cast<int>(::getuid())},
        {QStringLiteral("socket"), m_socketName},
        {QStringLiteral("qtVersion"), QString::fromLatin1(qVersion())},
        {QStringLiteral("compiler"), QString::fromLatin1(__VERSION__)},
        {QStringLiteral("optimizedBuild"), optimizedBuild},
        {QStringLiteral("unsafeEnabled"), m_unsafeEnabled},
        // The build a module has to have been compiled against for the loader
        // to accept it, readable without loading anything.
        {QStringLiteral("buildId"), runtime_agent::hostBuildId()},
        // The commit the binary was built from, and the files it compiled that
        // were not that commit's, from its own interface record
        // (tools/module_interface.py, "revision"); null for a binary recorded
        // outside a git checkout.
        {QStringLiteral("builtFrom"), runtime_agent::hostBuiltFrom().isEmpty()
             ? QJsonValue() : QJsonValue(runtime_agent::hostBuiltFrom())},
        // Where this process reads what its build decided about replacing each
        // function, and beside it the build's inline graph: the one place
        // tools learn it from.
        {QStringLiteral("coverageManifest"),
         runtime_agent::coverageManifestPath(runtime_agent::hostBuildId())},
        // The stash file stash.persist named, and the entries it held that
        // could not be read back.
        {QStringLiteral("stash"), QJsonObject{
            {QStringLiteral("file"), m_stashFile},
            {QStringLiteral("unreadable"), QJsonArray::fromStringList(m_stashUnreadable)},
        }},
        // The history event.history answers from, which keeps every event: how
        // many, the first and last sequence number, and the bytes of their
        // lines as published.
        // Every snippet operation started and not finished.
        {QStringLiteral("operationsInProgress"), operationsInProgress()},
        {QStringLiteral("eventHistory"), QJsonObject{
            {QStringLiteral("events"), static_cast<qint64>(m_eventHistory.size())},
            {QStringLiteral("firstSequence"), m_eventHistory.isEmpty()
                 ? QJsonValue() : m_eventHistory.first().value(QStringLiteral("sequence"))},
            {QStringLiteral("lastSequence"), m_eventHistory.isEmpty()
                 ? QJsonValue() : m_eventHistory.last().value(QStringLiteral("sequence"))},
            {QStringLiteral("bytes"), m_eventHistoryBytes},
        }},
        // The trap gateways as a whole (trap_gateway.h): the sites the handler
        // knows, the traps taken at all of them, and whether SIGTRAP still
        // reaches the gateways' handler, read now.
        {QStringLiteral("trapGateways"), [] {
             const runtime_agent::TrapGatewayTotals totals = runtime_agent::trapGatewayTotals();
             return QJsonObject{
                 {QStringLiteral("sites"), static_cast<qint64>(totals.sites)},
                 {QStringLiteral("trapsTaken"), static_cast<qint64>(totals.trapsTaken)},
                 {QStringLiteral("handlerInstalled"), totals.handlerInstalled},
                 {QStringLiteral("sigtrapAction"), QString::fromStdString(totals.sigtrapAction)},
             };
         }()},
    };
}

QJsonArray RuntimeAgent::operationsInProgress() const
{
    QJsonArray operations;
    const qint64 now = m_monotonicClock.nsecsElapsed();
    for (const auto& [operationId, operation] : m_operationsInProgress) {
        operations.append(QJsonObject{
            {QStringLiteral("operationId"), QString::number(operationId)},
            {QStringLiteral("moduleId"), QString::number(operation.moduleId)},
            {QStringLiteral("name"), operation.moduleName},
            {QStringLiteral("entry"), operation.entry == SnippetEntry::Release ? QStringLiteral("release")
                                                                              : QStringLiteral("run")},
            {QStringLiteral("executor"), operation.executor},
            {QStringLiteral("target"), operation.target != nullptr
                 ? QJsonValue(operation.target->objectName()) : QJsonValue()},
            {QStringLiteral("startedNs"), QString::number(operation.startedNs)},
            {QStringLiteral("runningMs"), (now - operation.startedNs) / 1000000},
        });
    }
    return operations;
}

QJsonObject RuntimeAgent::hello()
{
    QJsonObject result = coreHello();
    for (auto it = m_helloFields.cbegin(); it != m_helloFields.cend(); ++it) {
        result.insert(it.key(), it.value()());
    }
    return result;
}

QJsonArray RuntimeAgent::commandList() const
{
    QJsonArray result;
    for (const CommandEntry& entry : m_commands) {
        result.append(entry.name);
    }
    for (const CommandLayer& layer : m_commandLayers) {
        if (layer.adds && !result.contains(layer.name)) {
            result.append(layer.name);
        }
    }
    return result;
}

QJsonArray RuntimeAgent::commandDetail() const
{
    QJsonArray result;
    for (const QJsonValue& name : commandList()) {
        const QString command = name.toString();
        QStringList reads;
        bool host = false;
        for (const CommandEntry& entry : m_commands) {
            if (entry.name == command) {
                reads = entry.parameters;
                host = true;
            }
        }
        QJsonArray layers;
        for (auto it = m_commandLayers.rbegin(); it != m_commandLayers.rend(); ++it) {
            if (it->name != command) {
                continue;
            }
            if (!host && it->adds) {
                reads = it->parameters;
            }
            layers.append(QJsonObject{{QStringLiteral("id"), QString::number(it->id)},
                                      {QStringLiteral("moduleId"), QString::number(it->moduleId)},
                                      {QStringLiteral("module"), it->moduleName},
                                      {QStringLiteral("adds"), it->adds}});
        }
        result.append(QJsonObject{{QStringLiteral("name"), command},
                                  {QStringLiteral("parameters"), QJsonArray::fromStringList(reads)},
                                  {QStringLiteral("host"), host},
                                  {QStringLiteral("layers"), layers}});
    }
    return result;
}

RuntimeAgent::ModuleContext* RuntimeAgent::contextForModule(const LoadedModule* module)
{
    if (module == nullptr) {
        return nullptr;
    }
    auto& registry = ModuleRegistry::selected(m_modules);
    // A legacy agent can still have entries in its context cache. Find the
    // allocation in this code's owner before reading the current context type.
    // A module may still call through the old context after its cache entry
    // changes, so keep that allocation with its original owner.
    static auto* const ownedContexts = new std::unordered_map<ModuleContext*, std::unique_ptr<ModuleContext>>();
    static auto* const ownedContextsMutex = new std::mutex();
    std::lock_guard lock(*ownedContextsMutex);
    if (const auto found = m_moduleContexts.find(module->id); found != m_moduleContexts.end()) {
        const auto owned = ownedContexts->find(found->second);
        if (owned != ownedContexts->end() && owned->second->registry == &registry) return owned->first;
    }

    auto context = std::make_unique<ModuleContext>();
    context->lifetime = m_callbackLifetime;
    context->slot = registry.slot(module->id);
    context->registry = &registry;
    Q_ASSERT(context->slot && context->slot->get() == module);
    ModuleContext* const result = context.get();
    ownedContexts->emplace(result, std::move(context));
    m_moduleContexts.insert_or_assign(module->id, result);
    return result;
}

RuntimeAgent::CallbackLease RuntimeAgent::agentOf(void* agentContext)
{
    auto* context = static_cast<ModuleContext*>(agentContext);
    return context != nullptr ? CallbackLease(context->lifetime) : CallbackLease();
}

std::pair<RuntimeAgent::ModuleRegistry::Borrow, const RuntimeAgent::LoadedModule*>
RuntimeAgent::recordOf(void* agentContext)
{
    const auto* context = static_cast<const ModuleContext*>(agentContext);
    const auto* slot = context != nullptr ? context->slot : nullptr;
    auto borrow = slot != nullptr ? context->registry->borrowForCallback(slot)
                                  : ModuleRegistry::Borrow{};
    const auto* record = borrow ? slot->get() : nullptr;
    return {std::move(borrow), record};
}

RuntimeAgentHost RuntimeAgent::hostFor(LoadedModule* module, SnippetInvocation* invocation)
{
    return RuntimeAgentHost{
        RUNTIME_AGENT_ABI,
        sizeof(RuntimeAgentHost),
        // Not the agent itself: the module's own context, so that a callback
        // made later from a draw hook or a menu handler still identifies the
        // module it came from.
        contextForModule(module),
        invocation,
        &RuntimeAgent::hostLog,
        &RuntimeAgent::hostEmitEvent,
        &RuntimeAgent::hostFindQObject,
        &RuntimeAgent::hostFindSymbol,
        &RuntimeAgent::hostRequestJson,
        &RuntimeAgent::hostCompleteJson,
        &RuntimeAgent::hostFail,
        &RuntimeAgent::hostMonotonicTimeNs,
        &RuntimeAgent::hostStashPut,
        &RuntimeAgent::hostStashGet,
        &RuntimeAgent::hostStashDrop,
        &RuntimeAgent::hostStashList,
        &RuntimeAgent::hostPatchBind,
        &RuntimeAgent::hostPatchUnbind,
        &RuntimeAgent::hostStashPersist,
        &RuntimeAgent::hostPatchBindSet,
        &RuntimeAgent::hostPatchUnbindSet,
        &RuntimeAgent::hostInvocationExecutor,
        &RuntimeAgent::hostCommandInstall,
        &RuntimeAgent::hostCommandRemove,
        &RuntimeAgent::hostCommandAnswer,
        &RuntimeAgent::hostCommandContinue,
        &RuntimeAgent::hostPatchBindSlot,
        &RuntimeAgent::hostPatchBindTrap,
        &RuntimeAgent::hostPatchUnbindSetReport,
    };
}

void RuntimeAgent::runSnippet(ModuleRegistry::Borrow borrow, LoadedModule* module,
                              const quint64 operationId,
                              const QString& executor,
                              QObject* target,
                              const QJsonValue& request,
                              const SnippetEntry entry)
{
    auto invocation = std::make_shared<SnippetInvocation>(std::move(borrow));
    invocation->operationId = operationId;
    invocation->entry = entry;
    invocation->executor = executor;
    invocation->executorUtf8 = executor.toUtf8();
    invocation->target = target;
    invocation->requestJson = compactJsonValue(request);

    invocation->host = hostFor(module, invocation.get());

    m_operationsInProgress[operationId] = OperationInProgress{
        module->id, module->name, entry, executor, target, m_monotonicClock.nsecsElapsed()};
    publishEvent(QStringLiteral("operation.started"), QJsonObject{
        {QStringLiteral("operationId"), QString::number(invocation->operationId)},
        {QStringLiteral("kind"), entry == SnippetEntry::Release
            ? QStringLiteral("snippetRelease") : QStringLiteral("snippet")},
        {QStringLiteral("moduleId"), QString::number(module->id)},
        {QStringLiteral("name"), module->name},
        {QStringLiteral("executor"), executor},
    });

    auto callback = [lifetime = m_callbackLifetime, module, invocation] {
        CallbackLease lease(lifetime);
        if (lease) {
            lease->executeSnippet(module, invocation);
        } else {
            // The executor may retain the callable after canceling its run.
            const auto borrow = std::move(invocation->recordBorrow);
        }
    };

    bool scheduled = true;
    if (const auto registered = m_executors.constFind(executor);
        registered != m_executors.cend()) {
        scheduled = (*registered)(std::move(callback));
    } else if (executor == QStringLiteral("object") && target != nullptr) {
        scheduled = QMetaObject::invokeMethod(target, std::move(callback), Qt::QueuedConnection);
    } else if (QObject* root = m_registry.root(); root != nullptr) {
        scheduled = QMetaObject::invokeMethod(root, std::move(callback), Qt::QueuedConnection);
    } else {
        scheduled = false;
    }

    if (!scheduled) {
        invocation->error = QStringLiteral("Qt rejected the queued snippet invocation");
        invocation->completed = true;
        finishSnippet(module, invocation);
    }
}

void RuntimeAgent::executeSnippet(RuntimeAgent::LoadedModule* module,
                                  const std::shared_ptr<SnippetInvocation>& invocation)
{
    invocation->enteredModule = true;
    try {
        const auto* context = static_cast<const ModuleContext*>(invocation->host.agent_context);
        const ModuleRegistry::Borrow::NativeCall native(invocation->recordBorrow, context->slot);
        if (invocation->entry == SnippetEntry::Release) {
            module->snippet->release(&invocation->host);
        } else {
            module->snippet->run(&invocation->host);
        }
    } catch (const std::exception& exception) {
        invocation->error = QString::fromUtf8(exception.what());
    } catch (...) {
        invocation->error = QStringLiteral("snippet threw a non-standard C++ exception");
    }

    if (!invocation->completed && invocation->error.isEmpty()) {
        invocation->error = QStringLiteral(
            "snippet returned without calling complete_json() or fail()");
    }

    if (QThread::currentThread() == thread()) {
        finishSnippet(module, invocation);
        return;
    }
    QMetaObject::invokeMethod(
        this,
        [lifetime = m_callbackLifetime, module, invocation] {
            CallbackLease lease(lifetime);
            if (lease) {
                lease->finishSnippet(module, invocation);
            }
        },
        Qt::QueuedConnection);
}

void RuntimeAgent::finishSnippet(
    RuntimeAgent::LoadedModule* module,
    const std::shared_ptr<SnippetInvocation>& invocation)
{
    Q_ASSERT(QThread::currentThread() == thread());
    const auto borrow = std::move(invocation->recordBorrow);
    m_operationsInProgress.erase(invocation->operationId);

    // All process-lifetime module bookkeeping belongs to the agent thread. The
    // native entry may have run elsewhere, but its observed result arrives here.
    if (invocation->enteredModule && invocation->entry == SnippetEntry::Run) {
        module->lastAttemptedExecutor = invocation->executor;
        module->lastAttemptedTarget = invocation->target;
        module->hadAttemptedRun = true;
    }

    QJsonObject event{
        {QStringLiteral("operationId"), QString::number(invocation->operationId)},
        {QStringLiteral("kind"), invocation->entry == SnippetEntry::Release
            ? QStringLiteral("snippetRelease") : QStringLiteral("snippet")},
        {QStringLiteral("moduleId"), QString::number(module->id)},
        {QStringLiteral("name"), module->name},
    };
    if (invocation->error.isEmpty()) {
        // Only a run that got this far is worth remembering as the way to reach
        // this module. Recording a failed attempt would send its release to the
        // executor that already turned it away.
        if (invocation->entry == SnippetEntry::Run) {
            module->lastExecutor = invocation->executor;
            module->lastTarget = invocation->target;
            module->hadSuccessfulRun = true;
        }
        event.insert(QStringLiteral("outcome"), QStringLiteral("completed"));
        event.insert(QStringLiteral("result"), parseSnippetResult(invocation->resultJson));
    } else {
        event.insert(QStringLiteral("outcome"), QStringLiteral("failed"));
        event.insert(QStringLiteral("error"), invocation->error);
    }
    publishEvent(QStringLiteral("operation.finished"), event);
    // A completed release has just written its handover: the file gets it at
    // once rather than at the next interval.
    if (invocation->entry == SnippetEntry::Release && m_stashDirty.exchange(false)) writeStashFile();
}

QJsonValue RuntimeAgent::parseSnippetResult(const QByteArray& json) const
{
    if (json.isEmpty()) {
        return QJsonObject{};
    }
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(json, &error);
    if (error.error != QJsonParseError::NoError) {
        return QJsonObject{
            {QStringLiteral("invalidJson"), QString::fromUtf8(json)},
            {QStringLiteral("parseError"), error.errorString()},
        };
    }
    return document.isArray() ? QJsonValue(document.array()) : QJsonValue(document.object());
}

bool RuntimeAgent::executorExists(const QString& name) const
{
    return name == QStringLiteral("gui") || name == QStringLiteral("object")
        || m_executors.contains(name);
}

QString RuntimeAgent::executorChoices() const
{
    QStringList choices{QStringLiteral("gui"), QStringLiteral("object")};
    choices.append(m_executors.keys());
    return choices.join(QStringLiteral(", "));
}

bool RuntimeAgent::parseEventPrefixes(const QJsonValue& value,
                                      QStringList& prefixes,
                                      QString& error)
{
    prefixes.clear();
    if (value.isUndefined()) {
        return true;
    }
    if (!value.isArray()) {
        error = QStringLiteral("prefixes must be an array of non-empty strings");
        return false;
    }
    for (const QJsonValue& item : value.toArray()) {
        if (!item.isString() || item.toString().isEmpty()) {
            error = QStringLiteral("every event prefix must be a non-empty string");
            return false;
        }
        prefixes.append(item.toString());
    }
    return true;
}

bool RuntimeAgent::clientWantsEvent(const ClientState& state, const QString& eventName) const
{
    if (state.allEvents) {
        return true;
    }
    for (const QString& prefix : state.eventPrefixes) {
        if (eventName.startsWith(prefix)) {
            return true;
        }
    }
    return false;
}

void RuntimeAgent::hostLog(void* agentContext,
                           const std::int32_t level,
                           const char* message)
{
    const auto [borrow, module] = recordOf(agentContext);
    const QString moduleName = module != nullptr
        ? module->name : QStringLiteral("unknown");
    const QString prefix = QStringLiteral("[snippet:%1]").arg(moduleName);
    const QString text = QString::fromUtf8(message != nullptr ? message : "");
    switch (level) {
    case RUNTIME_AGENT_LOG_ERROR: qCritical().noquote() << prefix << text; break;
    case RUNTIME_AGENT_LOG_WARNING: qWarning().noquote() << prefix << text; break;
    case RUNTIME_AGENT_LOG_DEBUG: qDebug().noquote() << prefix << text; break;
    default: qInfo().noquote() << prefix << text; break;
    }

    CallbackLease lease = agentOf(agentContext);
    if (!lease) {
        return;
    }
    QJsonObject event{
        {QStringLiteral("level"), level},
        {QStringLiteral("message"), text},
        {QStringLiteral("moduleName"), moduleName},
    };
    if (module != nullptr) {
        event.insert(QStringLiteral("moduleId"), QString::number(module->id));
    }
    lease->publishEvent(QStringLiteral("snippet.log"), event);
}

void RuntimeAgent::hostEmitEvent(void* agentContext,
                                 const char* name,
                                 const char* objectJson)
{
    CallbackLease lease = agentOf(agentContext);
    if (!lease) {
        return;
    }
    const QString eventName = QString::fromUtf8(name != nullptr ? name : "snippet.event");
    lease->publishEvent(
        eventName,
        parseObjectOrRaw(QByteArray(objectJson != nullptr ? objectJson : "{}")));
}

void* RuntimeAgent::hostFindQObject(void* agentContext, const char* objectName)
{
    CallbackLease lease = agentOf(agentContext);
    return lease
        ? lease->findObject(QString::fromUtf8(objectName != nullptr ? objectName : ""))
        : nullptr;
}

void* RuntimeAgent::hostFindSymbol(void*, const char* symbolName)
{
    ::dlerror();
    if (void* found = ::dlsym(RTLD_DEFAULT, symbolName != nullptr ? symbolName : "")) {
        return found;
    }
    // A function of the main program known only to its .symtab, when the name
    // is that of exactly one.
    QString ignored;
    return symbolName != nullptr && symbolName[0] != '\0'
        ? runtime_agent::PatchService::targetFrom(QJsonValue(QString::fromUtf8(symbolName)), ignored)
        : nullptr;
}

const char* RuntimeAgent::hostRequestJson(void* invocationContext)
{
    // A module that kept a by-value copy of the host for a callback outliving
    // its invocation has invocation_context cleared, as the ABI tells it to.
    // Calling this from there is a mistake, but it is a mistake that would
    // otherwise dereference null inside the host, so it is reported instead.
    if (invocationContext == nullptr) {
        qWarning("runtime-agent: %s called outside an invocation; "
                 "invocation_context is null", __func__);
        return "{}";
    }
    auto* invocation = static_cast<SnippetInvocation*>(invocationContext);
    return invocation->requestJson.constData();
}

std::int32_t RuntimeAgent::hostCommandInstall(void* agentContext,
                                              const char* name,
                                              const char* parametersJson,
                                              void (*handler)(void*, void*, const char*),
                                              void* user,
                                              std::uint64_t* layerId)
{
    const auto [borrow, module] = recordOf(agentContext);
    CallbackLease lease = agentOf(agentContext);
    if (!lease || module == nullptr) {
        return -2;
    }
    RuntimeAgent* const agent = lease.get();
    // Layers are read by dispatch on the agent's thread, so they change there.
    if (QThread::currentThread() != agent->thread()) {
        return -2;
    }
    if (name == nullptr || *name == '\0' || handler == nullptr || layerId == nullptr) {
        return -1;
    }
    const QString command = QString::fromUtf8(name);
    const bool exists =
        std::any_of(agent->m_commands.begin(), agent->m_commands.end(),
                    [&command](const CommandEntry& entry) { return entry.name == command; })
        || std::any_of(agent->m_commandLayers.begin(), agent->m_commandLayers.end(),
                       [&command](const CommandLayer& layer) {
                           return layer.name == command && layer.adds;
                       });
    CommandLayer layer;
    if (!exists) {
        if (parametersJson == nullptr) {
            return -4;
        }
        const QJsonDocument document = QJsonDocument::fromJson(QByteArray(parametersJson));
        if (!document.isArray()) {
            return -3;
        }
        for (const QJsonValue& each : document.array()) {
            if (!each.isString() || each.toString().isEmpty()) {
                return -3;
            }
            layer.parameters.append(each.toString());
        }
        layer.adds = true;
    }
    layer.id = agent->m_nextCommandLayer++;
    layer.name = command;
    layer.moduleId = module->id;
    layer.moduleName = module->name;
    layer.handler = handler;
    layer.user = user;
    agent->m_commandLayers.push_back(std::move(layer));
    *layerId = agent->m_commandLayers.back().id;
    return 0;
}

std::int32_t RuntimeAgent::hostCommandRemove(void* agentContext, const std::uint64_t layerId)
{
    const auto [borrow, module] = recordOf(agentContext);
    CallbackLease lease = agentOf(agentContext);
    if (!lease || module == nullptr) {
        return -1;
    }
    RuntimeAgent* const agent = lease.get();
    if (QThread::currentThread() != agent->thread()) {
        return -1;
    }
    // A request on its way down holds its own copy of the layers, so taking
    // one away here does not change a request already dispatched.
    const auto found = std::find_if(agent->m_commandLayers.begin(), agent->m_commandLayers.end(),
                                    [&](const CommandLayer& layer) {
                                        return layer.id == layerId
                                            && layer.moduleId == module->id;
                                    });
    if (found == agent->m_commandLayers.end()) {
        return -1;
    }
    agent->m_commandLayers.erase(found);
    return 0;
}

void RuntimeAgent::hostCommandAnswer(void* requestContext,
                                     const char* resultJson,
                                     const char* errorCode,
                                     const char* errorMessage)
{
    auto* request = static_cast<LayeredRequest*>(requestContext);
    if (request == nullptr || request->answered) {
        return;
    }
    request->answered = true;
    if (errorCode != nullptr) {
        request->agent->sendError(request->client, request->requestId,
                                  QString::fromUtf8(errorCode),
                                  errorMessage != nullptr ? QString::fromUtf8(errorMessage)
                                                          : QString());
        return;
    }
    const QJsonDocument document = resultJson != nullptr
        ? QJsonDocument::fromJson(QByteArray(resultJson))
        : QJsonDocument();
    request->agent->sendSuccess(request->client, request->requestId,
                                document.isObject() ? QJsonValue(document.object())
                                : document.isArray() ? QJsonValue(document.array())
                                                     : QJsonValue());
}

void RuntimeAgent::hostCommandContinue(void* requestContext, const char* parametersJson)
{
    auto* request = static_cast<LayeredRequest*>(requestContext);
    if (request == nullptr || request->answered) {
        return;
    }
    QJsonObject parameters = request->parameters;
    if (parametersJson != nullptr) {
        const QJsonDocument document = QJsonDocument::fromJson(QByteArray(parametersJson));
        if (!document.isObject()) {
            request->answered = true;
            request->agent->sendError(request->client, request->requestId,
                                      QStringLiteral("bad_parameters"),
                                      QStringLiteral("a module's handler on %1 handed it on with "
                                                     "parameters that are not an object")
                                          .arg(request->name));
            return;
        }
        parameters = document.object();
    }
    request->agent->dispatchToLayers(*request, parameters);
}

const char* RuntimeAgent::hostInvocationExecutor(void* invocationContext)
{
    // Outside an invocation there is no executor to name, and a module that
    // asks there gets null, as the ABI says, not a guess.
    if (invocationContext == nullptr) {
        return nullptr;
    }
    return static_cast<SnippetInvocation*>(invocationContext)->executorUtf8.constData();
}

void RuntimeAgent::hostCompleteJson(void* invocationContext, const char* resultJson)
{
    // A module that kept a by-value copy of the host for a callback outliving
    // its invocation has invocation_context cleared, as the ABI tells it to.
    // Calling this from there is a mistake, but it is a mistake that would
    // otherwise dereference null inside the host, so it is reported instead.
    if (invocationContext == nullptr) {
        qWarning("runtime-agent: %s called outside an invocation; "
                 "invocation_context is null", __func__);
        return;
    }
    auto* invocation = static_cast<SnippetInvocation*>(invocationContext);
    if (invocation->completed) {
        invocation->error = QStringLiteral("snippet completed more than once");
        return;
    }
    invocation->resultJson = QByteArray(resultJson != nullptr ? resultJson : "{}");
    invocation->completed = true;
}

void RuntimeAgent::hostFail(void* invocationContext, const char* error)
{
    // A module that kept a by-value copy of the host for a callback outliving
    // its invocation has invocation_context cleared, as the ABI tells it to.
    // Calling this from there is a mistake, but it is a mistake that would
    // otherwise dereference null inside the host, so it is reported instead.
    if (invocationContext == nullptr) {
        qWarning("runtime-agent: %s called outside an invocation; "
                 "invocation_context is null", __func__);
        return;
    }
    auto* invocation = static_cast<SnippetInvocation*>(invocationContext);
    if (invocation->completed) {
        invocation->error = QStringLiteral("snippet completed more than once");
        return;
    }
    invocation->error = QString::fromUtf8(error != nullptr ? error : "snippet failed");
    invocation->completed = true;
}

std::uint64_t RuntimeAgent::hostMonotonicTimeNs(void* agentContext)
{
    CallbackLease lease = agentOf(agentContext);
    return lease
        ? static_cast<std::uint64_t>(lease->m_monotonicClock.nsecsElapsed())
        : 0;
}

std::int32_t RuntimeAgent::hostPatchBind(void* agentContext,
                                         void* target,
                                         void* replacement,
                                         const std::uint32_t flags,
                                         RuntimeAgentPatchBinding* out)
{
    const RuntimeAgentPatchRequest request{target, replacement};
    std::uint32_t failedIndex = 0;
    return hostPatchBindSet(agentContext, &request, 1, flags, out, &failedIndex);
}

std::int32_t RuntimeAgent::hostPatchBindTrap(void* agentContext,
                                             void* target,
                                             void* replacement,
                                             const std::uint32_t flags,
                                             RuntimeAgentPatchBinding* out)
{
    const auto [borrow, module] = recordOf(agentContext);
    CallbackLease lease = agentOf(agentContext);
    if (!lease || module == nullptr || out == nullptr) {
        return RUNTIME_AGENT_PATCH_BIND_REFUSED;
    }
    runtime_agent::PatchBinding binding;
    QString error;
    const std::int32_t result = runtime_agent::PatchService::instance().bindTrap(
        target, replacement, module->id, flags, binding, error,
        [out](const runtime_agent::PatchBinding& prepared) {
            *out = RuntimeAgentPatchBinding{prepared.id, prepared.original, prepared.previous};
        });
    if (result != RUNTIME_AGENT_PATCH_OK) {
        lease->publishEvent(QStringLiteral("patch.bindRefused"),
                            QJsonObject{{QStringLiteral("moduleId"), QString::number(module->id)},
                                        {QStringLiteral("target"), runtime_agent::addressText(target)},
                                        {QStringLiteral("gateway"), QStringLiteral("trap")},
                                        {QStringLiteral("reason"), error}});
    }
    return result;
}

std::int32_t RuntimeAgent::hostPatchBindSlot(void* agentContext,
                                             const char* caller,
                                             const char* symbol,
                                             void* replacement,
                                             RuntimeAgentPatchBinding* out)
{
    const auto [borrow, module] = recordOf(agentContext);
    CallbackLease lease = agentOf(agentContext);
    if (!lease || module == nullptr || out == nullptr
        || caller == nullptr || symbol == nullptr || replacement == nullptr) {
        return RUNTIME_AGENT_PATCH_BIND_REFUSED;
    }
    runtime_agent::PatchBinding binding;
    QString error;
    const std::int32_t result = runtime_agent::PatchService::instance().bindSlot(
        QString::fromUtf8(caller), QString::fromUtf8(symbol), replacement, module->id,
        binding, error, [out](const runtime_agent::PatchBinding& prepared) {
            *out = RuntimeAgentPatchBinding{prepared.id, prepared.original, prepared.previous};
        });
    if (result != RUNTIME_AGENT_PATCH_OK) {
        lease->publishEvent(QStringLiteral("patch.bindRefused"),
                            QJsonObject{{QStringLiteral("moduleId"), QString::number(module->id)},
                                        {QStringLiteral("slot"), QStringLiteral("%1 in %2").arg(
                                             QString::fromUtf8(symbol), QString::fromUtf8(caller))},
                                        {QStringLiteral("reason"), error}});
    }
    return result;
}

std::int32_t RuntimeAgent::hostPatchBindSet(void* agentContext,
                                            const RuntimeAgentPatchRequest* requests,
                                            const std::uint32_t count,
                                            const std::uint32_t flags,
                                            RuntimeAgentPatchBinding* out,
                                            std::uint32_t* failedIndex)
{
    const auto [borrow, module] = recordOf(agentContext);
    CallbackLease lease = agentOf(agentContext);
    if (!lease || module == nullptr || out == nullptr
        || requests == nullptr || count == 0) {
        return RUNTIME_AGENT_PATCH_BIND_REFUSED;
    }

    std::vector<runtime_agent::PatchRequest> set;
    set.reserve(count);
    for (std::uint32_t index = 0; index < count; ++index) {
        set.push_back(runtime_agent::PatchRequest{requests[index].target,
                                                  requests[index].replacement});
    }
    // Handed to the module before anything is selected, so a replacement can
    // read its original from out on its first call.
    std::vector<runtime_agent::PatchBinding> bindings;
    std::size_t failed = 0;
    QString error;
    const std::int32_t result = runtime_agent::PatchService::instance().bind(
        set, module->id, (flags & RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE) != 0,
        bindings, failed, error,
        [out, count](const std::vector<runtime_agent::PatchBinding>& prepared) {
            for (std::uint32_t index = 0; index < count; ++index) {
                out[index] = RuntimeAgentPatchBinding{prepared[index].id,
                                                      prepared[index].original,
                                                      prepared[index].previous};
            }
        });
    if (failedIndex != nullptr) {
        *failedIndex = static_cast<std::uint32_t>(failed);
    }
    if (result != RUNTIME_AGENT_PATCH_OK) {
        lease->publishEvent(QStringLiteral("patch.bindRefused"), QJsonObject{
            {QStringLiteral("moduleId"), QString::number(module->id)},
            {QStringLiteral("code"), result},
            {QStringLiteral("failedIndex"), static_cast<qint64>(failed)},
            {QStringLiteral("error"), error},
        });
    }
    return result;
}

std::int32_t RuntimeAgent::hostPatchUnbind(void* agentContext, const std::uint64_t bindingId)
{
    return hostPatchUnbindSet(agentContext, &bindingId, 1);
}

std::int32_t RuntimeAgent::hostPatchUnbindSet(void* agentContext,
                                              const std::uint64_t* bindingIds,
                                              const std::uint32_t count)
{
    return hostPatchUnbindSetReport(agentContext, bindingIds, count, nullptr, nullptr);
}

std::int32_t RuntimeAgent::hostPatchUnbindSetReport(void* agentContext,
                                                  const std::uint64_t* bindingIds,
                                                  const std::uint32_t count,
                                                  RuntimeAgentPatchReleaseReport report,
                                                  void* reportContext)
{
    const auto [borrow, module] = recordOf(agentContext);
    CallbackLease lease = agentOf(agentContext);
    if (!lease || module == nullptr || bindingIds == nullptr
        || count == 0) {
        if (report != nullptr) {
            report(reportContext, "invalid release request or module context", nullptr, 0);
        }
        return RUNTIME_AGENT_PATCH_UNBIND_REFUSED;
    }
    QString error;
    std::vector<std::uint64_t> released;
    const std::int32_t result = runtime_agent::PatchService::instance().unbind(
        std::vector<std::uint64_t>(bindingIds, bindingIds + count), module->id, released, error);
    if (result != RUNTIME_AGENT_PATCH_OK) {
        lease->publishEvent(QStringLiteral("patch.unbindRefused"), QJsonObject{
            {QStringLiteral("moduleId"), QString::number(module->id)},
            {QStringLiteral("code"), result},
            {QStringLiteral("error"), error},
        });
    }
    if (report != nullptr) {
        report(reportContext, error.toUtf8().constData(), released.data(),
               static_cast<std::uint32_t>(released.size()));
    }
    return result;
}

std::int32_t RuntimeAgent::hostStashPut(void* agentContext,
                                        const char* key,
                                        const void* bytes,
                                        const std::int64_t size,
                                        const std::int32_t overwrite)
{
    const auto [borrow, module] = recordOf(agentContext);
    CallbackLease lease = agentOf(agentContext);
    if (!lease || module == nullptr
        || key == nullptr || *key == '\0' || size < 0
        || (bytes == nullptr && size > 0)) {
        return -2;
    }
    RuntimeAgent* const agent = lease.get();
    const QString name = QString::fromUtf8(key);

    QMutexLocker lock(&agent->m_stashMutex);
    const bool existed = agent->m_stash.contains(name);
    if (existed && overwrite == 0) {
        return -1;
    }
    // Overwrite rights are the one thing identity decides. A record belongs to
    // a snippet, not to one loaded generation of it, so a distinct successor may
    // replace its predecessor's entry while an unrelated module may not. Reads
    // stay open on purpose: a repair module written after the fact has a
    // different name by construction, and shutting it out would remove the
    // reason the namespace is flat.
    if (existed) {
        const QString owner = agent->m_stash.value(name).moduleName;
        if (!owner.isEmpty() && owner != module->name) {
            return -2;
        }
    }

    StashEntry entry;
    entry.bytes = QByteArray(static_cast<const char*>(bytes), static_cast<qsizetype>(size));
    entry.monotonicNs = static_cast<quint64>(agent->m_monotonicClock.nsecsElapsed());
    entry.moduleId = module->id;
    entry.moduleName = module->name;
    // A persisted entry stays persisted when its owner writes it again.
    entry.persisted = existed && agent->m_stash.value(name).persisted;
    agent->m_stash.insert(name, entry);
    if (entry.persisted) agent->m_stashDirty = true;
    return existed ? 1 : 0;
}

std::int64_t RuntimeAgent::hostStashGet(void* agentContext,
                                        const char* key,
                                        void* buffer,
                                        const std::int64_t capacity)
{
    if (key == nullptr || capacity < 0 || (buffer == nullptr && capacity > 0)) {
        return -1;
    }
    CallbackLease lease = agentOf(agentContext);
    if (!lease) {
        return -1;
    }
    RuntimeAgent* const agent = lease.get();

    QMutexLocker lock(&agent->m_stashMutex);
    const auto found = agent->m_stash.constFind(QString::fromUtf8(key));
    if (found == agent->m_stash.constEnd()) {
        return -1;
    }
    const QByteArray& bytes = found->bytes;
    const std::int64_t total = bytes.size();
    if (capacity > 0) {
        std::memcpy(buffer, bytes.constData(), static_cast<std::size_t>(std::min(total, capacity)));
    }
    return total;
}

std::int32_t RuntimeAgent::hostStashDrop(void* agentContext, const char* key)
{
    const auto [borrow, module] = recordOf(agentContext);
    CallbackLease lease = agentOf(agentContext);
    if (!lease || module == nullptr) {
        return -2;
    }
    if (key == nullptr) {
        return 0;
    }
    RuntimeAgent* const agent = lease.get();
    const QString name = QString::fromUtf8(key);

    // The same rule the overwrite check applies, for the same reason. Without
    // it the rule is trivially avoidable: drop the entry, then put it back as
    // a new one under your own name. It would also let any module drop another
    // one's only good copy, or its claim, which is what protects a region from
    // being taken while it is still displaced.
    //
    // The protocol-level stash.drop stays unrestricted. Deciding that a
    // restore worked, or that a dead module's claim should be released, is the
    // driver's judgement, and it is not a module.
    QMutexLocker lock(&agent->m_stashMutex);
    const auto found = agent->m_stash.find(name);
    if (found == agent->m_stash.end()) {
        return 0;
    }
    if (!found->moduleName.isEmpty() && found->moduleName != module->name) {
        return -2;
    }
    if (found->persisted) agent->m_stashDirty = true;
    agent->m_stash.erase(found);
    return 1;
}

std::int32_t RuntimeAgent::hostStashPersist(void* agentContext, const char* key, const std::int32_t persist)
{
    const auto [borrow, module] = recordOf(agentContext);
    CallbackLease lease = agentOf(agentContext);
    if (!lease || module == nullptr || key == nullptr) {
        return -2;
    }
    RuntimeAgent* const agent = lease.get();
    QMutexLocker lock(&agent->m_stashMutex);
    const auto found = agent->m_stash.find(QString::fromUtf8(key));
    if (found == agent->m_stash.end()) {
        return -1;
    }
    if (!found->moduleName.isEmpty() && found->moduleName != module->name) {
        return -2;
    }
    if (found->persisted != (persist != 0)) {
        found->persisted = persist != 0;
        agent->m_stashDirty = true;
    }
    return 0;
}

std::int64_t RuntimeAgent::hostStashList(void* agentContext,
                                         char* buffer,
                                         const std::int64_t capacity)
{
    if (capacity < 0 || (buffer == nullptr && capacity > 0)) {
        return -1;
    }
    CallbackLease lease = agentOf(agentContext);
    if (!lease) {
        return -1;
    }
    const QByteArray json =
        QJsonDocument(lease->stashEntries()).toJson(QJsonDocument::Compact);
    const std::int64_t total = json.size();
    if (capacity > 0) {
        std::memcpy(buffer, json.constData(), static_cast<std::size_t>(std::min(total, capacity)));
    }
    return total;
}

QJsonArray RuntimeAgent::stashEntries() const
{
    QMutexLocker lock(&m_stashMutex);
    QJsonArray entries;
    for (auto it = m_stash.constBegin(); it != m_stash.constEnd(); ++it) {
        entries.append(QJsonObject{
            {QStringLiteral("key"), it.key()},
            {QStringLiteral("size"), static_cast<qint64>(it->bytes.size())},
            {QStringLiteral("monotonicNs"), QString::number(it->monotonicNs)},
            {QStringLiteral("moduleId"), QString::number(it->moduleId)},
            {QStringLiteral("moduleName"), it->moduleName},
            {QStringLiteral("persisted"), it->persisted},
            {QStringLiteral("restored"), it->restored},
        });
    }
    return entries;
}

bool RuntimeAgent::stashDrop(const QString& key)
{
    QMutexLocker lock(&m_stashMutex);
    const auto found = m_stash.find(key);
    if (found == m_stash.end()) return false;
    if (found->persisted) m_stashDirty = true;
    m_stash.erase(found);
    return true;
}
