#pragma once

#include "agent/agent_abi.h"
#include "agent/module_registry.h"
#include "agent/object_registry.h"

#include <QElapsedTimer>
#include <QHash>
#include <QSet>
#include <QJsonObject>
#include <QMap>
#include <QMutex>
#include <QObject>
#include <QPointer>
#include <QQueue>
#include <QStringList>
#include <QTimer>

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

class QLocalSocket;
class QSocketNotifier;

class RuntimeAgent final : public QObject {
    Q_OBJECT

    struct CallbackLifetime;
    class CallbackLease;

    struct BoundSocketIdentity {
        QString path;
        std::uint64_t device = 0;
        std::uint64_t inode = 0;
    };

public:
    // A guarded reference to a client, for command handlers. It may be copied
    // into a delayed callback: a reply checks both the guarded socket and the
    // agent's current table of clients, and does not dereference a retained
    // raw pointer.
    class Client final {
    public:
        Client() = default;

    private:
        friend class RuntimeAgent;
        Client(RuntimeAgent* owner, QLocalSocket* socket);

        RuntimeAgent* m_owner = nullptr;
        std::shared_ptr<CallbackLifetime> m_lifetime;
        QPointer<QObject> m_socket;
    };

    explicit RuntimeAgent(QObject* root,
                          QString socketName,
                          QObject* parent = nullptr);
    ~RuntimeAgent() override;

    [[nodiscard]] bool start(QString& error);
    [[nodiscard]] QString socketName() const { return m_socketName; }

    // The socket that a host listens on when its application does not specify
    // one: QT_RUNTIME_AGENT_SOCKET when it is set, and otherwise
    // qtra-agent-<uid>.sock in the temporary folder (QDir::tempPath, and
    // QDir::tempPath reads TMPDIR). tools/agentctl.py connects there by
    // default, and tests/test_default_socket.py checks that the two agree.
    [[nodiscard]] static QString defaultSocketName();
    [[nodiscard]] bool unsafeEnabled() const noexcept { return m_unsafeEnabled; }

    [[nodiscard]] QObject* findObject(const QString& objectName) const;
    void publishEvent(const QString& name, const QJsonObject& data = {});

    // Additions of an application to the protocol.
    //
    // The core provides the command table, the dispatch, the two refusals
    // (unknown_command and unknown_parameter), event sequence numbers, the
    // event history and subscriptions. The objects that the application
    // controls are not known to the core, so the application writes the
    // commands that reach them and connects its own signals to publishEvent.

    using CommandHandler = std::function<void(Client client,
                                              const QJsonValue& requestId,
                                              const QJsonObject& parameters)>;

    // Adds one command. parameters lists every key that the handler reads. A
    // request with any other key is refused before the handler runs, and the
    // refusal quotes the list back. The handler answers once, with sendSuccess
    // or sendError, and may answer after it returns. A copied Client stays safe
    // to use after its client disconnects: the reply is then dropped.
    //
    // Returns false without registering the command if the name is taken,
    // because dispatch would not reach a second entry with the same name, and
    // help would list the name twice.
    [[nodiscard]] bool registerCommand(QString name,
                                       QStringList parameters,
                                       CommandHandler handler);

    // A place where a snippet can run. It returns false when it could not
    // schedule the call, and the run is then reported as failed.
    using SnippetExecutor = std::function<bool(std::function<void()> call)>;

    // Adds an executor under a name, and a request asks for the executor by
    // that name. The core has two executors already: the thread that owns the
    // object given in the request, and the root object's thread. An
    // application adds any other place where it can run a snippet, such as the
    // thread that holds its render context.
    //
    // Returns false without registering the executor if the name is taken.
    [[nodiscard]] bool registerExecutor(QString name, SnippetExecutor executor);

    // Adds a field of this application to hello. The value is read on every
    // hello, so it reports the state at that moment. Returns false if the core
    // or another registration already writes that field.
    [[nodiscard]] bool registerHelloField(QString name, std::function<QJsonValue()> value);

    // A protocol integer may be given as an exact JSON number or as its
    // decimal string. Application handlers use the same parser as the core.
    [[nodiscard]] static bool parseUnsignedInteger(const QJsonValue& value,
                                                   quint64& result);

    void sendSuccess(Client client,
                     const QJsonValue& requestId,
                     const QJsonValue& result = {});
    void sendError(Client client,
                   const QJsonValue& requestId,
                   const QString& code,
                   const QString& message);

private:
    struct ClientState {
        QByteArray input;
        bool allEvents = true;
        QStringList eventPrefixes;
    };

    using ModuleRegistry = runtime_agent::ModuleRegistry;
    using LoadedModule = ModuleRegistry::LoadedModule;

    // Selects which of a module's two entry points an invocation calls. Both
    // entry points take the same host and report the same way, so they share
    // all the code below; only the function pointer called and the kind of
    // event differ.
    enum class SnippetEntry { Run, Release };

    struct SnippetInvocation {
        explicit SnippetInvocation(ModuleRegistry::Borrow borrow) : recordBorrow(std::move(borrow)) {}
        quint64 operationId = 0;
        QByteArray requestJson;
        QByteArray resultJson;
        QString error;
        bool completed = false;
        bool enteredModule = false;
        SnippetEntry entry = SnippetEntry::Run;
        QString executor;
        // The executor's name, as returned to the module by
        // invocation_executor.
        QByteArray executorUtf8;
        QPointer<QObject> target;
        RuntimeAgentHost host{};
        ModuleRegistry::Borrow recordBorrow;
    };

    // A snippet operation that has started and not finished. runSnippet
    // schedules it, and it stays here while it runs or waits for its executor,
    // until the completion that runSnippet posts to the agent's thread removes
    // it and publishes operation.finished.
    struct OperationInProgress {
        quint64 moduleId = 0;
        QString moduleName;
        SnippetEntry entry = SnippetEntry::Run;
        QString executor;
        QPointer<QObject> target;
        qint64 startedNs = 0;
    };

    // A module can retain agent_context for the life of the process. The slot
    // stays in the registry when its record changes. Callbacks borrow before
    // reading the record, even when the agent itself has already stopped.
    struct ModuleContext {
        std::shared_ptr<CallbackLifetime> lifetime;
        const ModuleRegistry::Slot* slot = nullptr;
        ModuleRegistry* registry = nullptr;
    };

    struct StashEntry {
        QByteArray bytes;
        quint64 monotonicNs = 0;

        // The host records both fields itself, and the module that writes the
        // entry does not supply them, so a check can rely on them. The id
        // identifies the exact load that wrote the entry. The name stays the
        // same across generations of the same source, and those generations
        // have different loader instances and ids. A rule based on the id
        // would refuse a successor access to its predecessor's entry, and the
        // stash exists for that handover.
        quint64 moduleId = 0;
        QString moduleName;

        // Kept in the stash file as well (stash_persist). An entry read back
        // from the file by a host started after a crash was not written by a
        // module of this process, so its moduleId is 0 and `restored` is set.
        bool persisted = false;
        bool restored = false;
    };

    void acceptConnections();
    void readClient(QLocalSocket* socket);
    void removeClient(QLocalSocket* socket);
    void handleLine(QLocalSocket* socket, const QByteArray& line);
    void dispatchRequest(QLocalSocket* socket,
                         const QJsonValue& requestId,
                         const QString& command,
                         const QJsonObject& parameters);

    void sendSuccess(QLocalSocket* socket,
                     const QJsonValue& requestId,
                     const QJsonValue& result = {});
    void sendError(QLocalSocket* socket,
                   const QJsonValue& requestId,
                   const QString& code,
                   const QString& message);
    void sendObject(Client client, QJsonObject object);
    void sendObject(QLocalSocket* socket, const QJsonObject& object);

    // One entry per command. dispatchRequest looks the name up in m_commands
    // and calls the handler, and dispatch does not select by command name
    // anywhere else.
    struct CommandEntry {
        QString name;

        // Every parameter that this command reads. A request with any other
        // parameter is refused: if the host ignored the parameter, the request
        // would succeed without doing the work requested by the caller, and the
        // reply would not tell the caller. An empty list means that the command reads
        // no parameters, so a request that passes an object selector or any
        // other parameter to such a command is refused.
        QStringList parameters;

        CommandHandler handler;
    };

    // Registers every command that the core answers itself, except
    // snippet.replace: dispatchRequest registers that command when a request
    // first asks for it or for help, so that a delivery can add it to a host
    // whose command table already exists. Called from the constructor, before
    // any request can be dispatched.
    void registerCoreCommands();

    void handleHello(QLocalSocket* socket,
                    const QJsonValue& requestId,
                    const QJsonObject& parameters);
    void handleHelp(QLocalSocket* socket,
                   const QJsonValue& requestId,
                   const QJsonObject& parameters);
    void handleObjectTree(QLocalSocket* socket,
                         const QJsonValue& requestId,
                         const QJsonObject& parameters);
    void handleObjectList(QLocalSocket* socket,
                         const QJsonValue& requestId,
                         const QJsonObject& parameters);
    void handleObjectDescribe(QLocalSocket* socket,
                             const QJsonValue& requestId,
                             const QJsonObject& parameters);
    void handleObjectGet(QLocalSocket* socket,
                        const QJsonValue& requestId,
                        const QJsonObject& parameters);
    void handleObjectSet(QLocalSocket* socket,
                        const QJsonValue& requestId,
                        const QJsonObject& parameters);
    void handleObjectInvoke(QLocalSocket* socket,
                           const QJsonValue& requestId,
                           const QJsonObject& parameters);
    void handleActionTrigger(QLocalSocket* socket,
                            const QJsonValue& requestId,
                            const QJsonObject& parameters);
    void handleWidgetClick(QLocalSocket* socket,
                          const QJsonValue& requestId,
                          const QJsonObject& parameters);
    void handleEventSubscribe(QLocalSocket* socket,
                             const QJsonValue& requestId,
                             const QJsonObject& parameters);
    void handleEventHistory(QLocalSocket* socket,
                           const QJsonValue& requestId,
                           const QJsonObject& parameters);
    void handlePatchCheck(QLocalSocket* socket,
                          const QJsonValue& requestId,
                          const QJsonObject& parameters);
    void handlePatchEntries(QLocalSocket* socket,
                            const QJsonValue& requestId,
                            const QJsonObject& parameters);
    void handlePatchRelease(QLocalSocket* socket,
                            const QJsonValue& requestId,
                            const QJsonObject& parameters);
    QJsonArray withShares(const QJsonArray& modules) const;
    void handleModuleList(QLocalSocket* socket,
                         const QJsonValue& requestId,
                         const QJsonObject& parameters);
    void handleSnippetLoad(QLocalSocket* socket,
                          const QJsonValue& requestId,
                          const QJsonObject& parameters);
    void handleSnippetRun(QLocalSocket* socket,
                         const QJsonValue& requestId,
                         const QJsonObject& parameters);
    void handleSnippetRelease(QLocalSocket* socket,
                             const QJsonValue& requestId,
                             const QJsonObject& parameters);
    void handleStashList(QLocalSocket* socket,
                        const QJsonValue& requestId,
                        const QJsonObject& parameters);
    void handleStashGet(QLocalSocket* socket,
                       const QJsonValue& requestId,
                       const QJsonObject& parameters);
    void handleStashPersist(QLocalSocket* socket,
                            const QJsonValue& requestId,
                            const QJsonObject& parameters);
    void handleStashDrop(QLocalSocket* socket,
                        const QJsonValue& requestId,
                        const QJsonObject& parameters);
    void handleSymbolResolve(QLocalSocket* socket,
                            const QJsonValue& requestId,
                            const QJsonObject& parameters);
    void handleUnsafeStatus(QLocalSocket* socket,
                           const QJsonValue& requestId,
                           const QJsonObject& parameters);
    void handleUnsafeMemoryRead(QLocalSocket* socket,
                               const QJsonValue& requestId,
                               const QJsonObject& parameters);
    void handleUnsafeMemoryWrite(QLocalSocket* socket,
                                const QJsonValue& requestId,
                                const QJsonObject& parameters);
    void handleUnsafeCrash(QLocalSocket* socket,
                          const QJsonValue& requestId,
                          const QJsonObject& parameters);
    void handleProcessQuit(QLocalSocket* socket,
                          const QJsonValue& requestId,
                          const QJsonObject& parameters);

    [[nodiscard]] QObject* resolveObject(const QJsonObject& parameters,
                                         QString& error) const;
    // The core's own hello fields, without the fields registered by
    // applications. It is a separate function so that registerHelloField can
    // refuse a field that the core already writes; otherwise the core's value
    // would replace the application's without an error.
    [[nodiscard]] QJsonObject coreHello();
    [[nodiscard]] QJsonArray operationsInProgress() const;
    [[nodiscard]] QJsonObject hello();
    [[nodiscard]] QJsonArray commandList() const;

    [[nodiscard]] ModuleRegistry::Borrow borrowRecords(QLocalSocket* socket, const QJsonValue& requestId);
    void runSnippet(ModuleRegistry::Borrow borrow, LoadedModule* module,
                    quint64 operationId,
                    const QString& executor,
                    QObject* target,
                    const QJsonValue& request,
                    SnippetEntry entry = SnippetEntry::Run);
    [[nodiscard]] QJsonValue parseSnippetResult(const QByteArray& json) const;
    [[nodiscard]] bool executorExists(const QString& name) const;
    [[nodiscard]] QString executorChoices() const;
    [[nodiscard]] static bool parseEventPrefixes(const QJsonValue& value,
                                                 QStringList& prefixes,
                                                 QString& error);
    [[nodiscard]] bool clientWantsEvent(const ClientState& state,
                                        const QString& eventName) const;

    // The callbacks of the host ABI (include/agent/agent_abi.h).
    static void hostLogForSlot(void* agentContext, std::int32_t level, const char* message);
    static void hostEmitEvent(void* agentContext, const char* name, const char* objectJson);
    static void* hostFindQObject(void* agentContext, const char* objectName);
    static void* hostFindSymbol(void* agentContext, const char* symbolName);
    static const char* hostRequestJson(void* invocationContext);
    static const char* hostInvocationExecutor(void* invocationContext);
    static std::int32_t hostCommandInstallForSlot(void* agentContext,
                                           const char* name,
                                           const char* parametersJson,
                                           void (*handler)(void*, void*, const char*),
                                           void* user,
                                           std::uint64_t* layerId);
    static std::int32_t hostCommandRemoveForSlot(void* agentContext, std::uint64_t layerId);
    static void hostCommandAnswer(void* requestContext,
                                  const char* resultJson,
                                  const char* errorCode,
                                  const char* errorMessage);
    static void hostCommandContinue(void* requestContext, const char* parametersJson);
    static std::int32_t hostPatchBindTrapForSlot(void* agentContext,
                                          void* target,
                                          void* replacement,
                                          std::uint32_t flags,
                                          RuntimeAgentPatchBinding* out);
    static std::int32_t hostPatchBindSlotForSlot(void* agentContext,
                                          const char* caller,
                                          const char* symbol,
                                          void* replacement,
                                          RuntimeAgentPatchBinding* out);

    // A module's handler on a protocol command (command_install). The layers
    // are asked newest first, so each layer is asked before the layers
    // installed earlier and before the host's own handler.
    struct CommandLayer {
        quint64 id = 0;
        QString name;
        quint64 moduleId = 0;
        QString moduleName;
        void (*handler)(void*, void*, const char*) = nullptr;
        void* user = nullptr;
        // For a command added by the layer: the command's parameters.
        QStringList parameters;
        bool adds = false;
    };
    // One request on its way down a command's layers.
    struct LayeredRequest {
        RuntimeAgent* agent = nullptr;
        Client client;
        QJsonValue requestId;
        QString name;
        std::vector<CommandLayer> layers;   // bottom first, as installed
        QJsonObject parameters;             // as given in the request
        std::size_t next = 0;               // layers still to ask: [0, next)
        bool answered = false;
    };
    void dispatchToLayers(LayeredRequest& request, const QJsonObject& parameters);
    [[nodiscard]] QJsonArray commandDetail() const;
    static void hostCompleteJson(void* invocationContext, const char* resultJson);
    static void hostFail(void* invocationContext, const char* error);
    static std::uint64_t hostMonotonicTimeNs(void* agentContext);
    static std::int32_t hostStashPutForSlot(void* agentContext,
                                     const char* key,
                                     const void* bytes,
                                     std::int64_t size,
                                     std::int32_t overwrite);
    static std::int64_t hostStashGet(void* agentContext,
                                     const char* key,
                                     void* buffer,
                                     std::int64_t capacity);
    static std::int32_t hostStashDropForSlot(void* agentContext, const char* key);
    static std::int32_t hostPatchBindForSlot(void* agentContext,
                                      void* target,
                                      void* replacement,
                                      std::uint32_t flags,
                                      RuntimeAgentPatchBinding* out);
    static std::int32_t hostPatchUnbindForSlot(void* agentContext, std::uint64_t bindingId);
    static std::int32_t hostPatchBindSetForSlot(void* agentContext,
                                         const RuntimeAgentPatchRequest* requests,
                                         std::uint32_t count,
                                         std::uint32_t flags,
                                         RuntimeAgentPatchBinding* out,
                                         std::uint32_t* failedIndex);
    static std::int32_t hostPatchUnbindSetForSlot(void* agentContext,
                                           const std::uint64_t* bindingIds,
                                           std::uint32_t count);
    static std::int32_t hostPatchUnbindSetReportForSlot(void* agentContext,
                                                const std::uint64_t* bindingIds,
                                                std::uint32_t count,
                                                RuntimeAgentPatchReleaseReport report,
                                                void* reportContext);
    static std::int64_t hostStashList(void* agentContext, char* buffer, std::int64_t capacity);
    static std::int32_t hostStashPersistForSlot(void* agentContext, const char* key, std::int32_t persist);

    RuntimeAgentHost hostFor(LoadedModule* module, SnippetInvocation* invocation);
    void replaceSnippets(Client client, const QJsonValue& requestId, const QJsonObject& parameters);
    [[nodiscard]] ModuleContext* contextForModule(const LoadedModule* module);
    [[nodiscard]] static CallbackLease agentOf(void* agentContext);
    [[nodiscard]] static std::pair<ModuleRegistry::Borrow, const LoadedModule*> recordOf(void* agentContext);
    [[nodiscard]] QJsonArray stashEntries() const;
    [[nodiscard]] bool stashDrop(const QString& key);
    // Writes the stash file (stash.persist) with the persisted entries, through
    // a temporary file and a rename. A host started after a crash reads the
    // file back.
    void writeStashFile();
    [[nodiscard]] QJsonObject restoreStashFile(const QString& path);

    // The registry of every native module; it lives as long as the process.
    // Loaders for other kinds of descriptor stay in the application and adopt
    // their records here.
    runtime_agent::ModuleRegistry& m_modules;

    // Native callbacks and executor work acquire this before they use the
    // agent's state. The agent's destruction closes it and waits for the calls
    // already inside, and work that starts later is refused in a defined way.
    std::shared_ptr<CallbackLifetime> m_callbackLifetime;

    QString m_socketName;
    int m_listenSocket = -1;
    std::unique_ptr<QSocketNotifier> m_listenNotifier;
    std::optional<BoundSocketIdentity> m_boundSocket;
    QHash<QLocalSocket*, ClientState> m_clients;
    // How many requests are being handled right now, including requests nested
    // in another request's event loop, and the sockets whose clients went away
    // in the meantime. A handler holds its client's socket through a plain
    // pointer, and a handler can run a nested event loop, as action.trigger
    // does for an action that opens a modal dialog. The socket of a client
    // that disconnects inside that loop must not be deleted until every
    // handler has returned.
    int m_dispatchDepth = 0;
    QList<QPointer<QLocalSocket>> m_closedWhileDispatching;
    std::vector<CommandEntry> m_commands;
    std::vector<CommandLayer> m_commandLayers;   // in the order installed
    quint64 m_nextCommandLayer = 1;
    QMap<QString, SnippetExecutor> m_executors;
    QMap<QString, std::function<QJsonValue()>> m_helloFields;
    ObjectRegistry m_registry;
    QElapsedTimer m_monotonicClock;
    quint64 m_eventSequence = 0;
    QQueue<QJsonObject> m_eventHistory;
    // The total size in bytes of the history's events as published, one line
    // per event.
    qint64 m_eventHistoryBytes = 0;
    // Every snippet operation that started and has not finished, by operation
    // id. It is the only record of the operations in progress: hello reports
    // it, and a module reads it here. Written only on the agent's thread.
    std::map<quint64, OperationInProgress> m_operationsInProgress;
    // Native snippet operation ids are in the upper half of the range, so
    // applications can use the lower half for their own operation events
    // without coordinating with the core.
    quint64 m_nextOperationId = (quint64{1} << 63);
    bool m_unsafeEnabled = false;

    // The contexts in this map are allocated once and kept until the process
    // ends. The map is only this agent's lookup table, and it does not own
    // them.
    std::unordered_map<quint64, ModuleContext*> m_moduleContexts;

    // Locked from any thread, because a module may use the stash from a
    // worker-thread callback as well as from the GUI thread.
    mutable QMutex m_stashMutex;
    QMap<QString, StashEntry> m_stash;

    // The application's stash file and the state for writing it. A change to
    // a persisted entry sets m_stashDirty on the thread that made the change.
    // The timer, on this agent's thread, writes the file at most once every
    // RUNTIME_AGENT_STASH_WRITE_INTERVAL_MS, and a completed release and the
    // agent's destruction write it immediately.
    QString m_stashFile;
    QStringList m_stashUnreadable;
    std::atomic_bool m_stashDirty{false};
    QTimer m_stashWrite;
};
