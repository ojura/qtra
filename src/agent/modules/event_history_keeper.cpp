// Every event a host publishes, for a host built before it kept them itself.
//
// A host built before 3f973a0 trims its event history to the last 1024 events
// (RuntimeAgent::m_eventHistory, a QQueue of the events as published), so
// event.history cannot reach further back than that. A host built since keeps
// every event, and on one this module installs nothing.
//
// What it does in an older host:
//   - It copies each event the host publishes into a store of its own, by
//     sequence number, from the host's own history: when it is installed (the
//     1024 the host still holds), every 200 ms on the agent's thread, and at
//     every event.history request. The host keeps 1024, so an event can only
//     be lost if more than 1024 arrive between two copies; status counts each
//     copy that found the host's oldest event newer than the last one kept
//     while the host's history was full (possibleLoss).
//   - It answers event.history from the store, as a host built since 3f973a0
//     does: afterSequence, prefixes, and limit, 256 by default and bounded by
//     nothing but the history. Sequence numbers rise, so the start is found by
//     bisection.
//   - The store outlives a generation: a QObject named qtraEventHistoryStore,
//     a child of the application object, whose property "events" holds the
//     address of a std::vector<QJsonObject> made once and never freed, and
//     "keptThrough" the last sequence number kept. A later generation finds
//     it and goes on.
//
// The handler of the event.history entry of RuntimeAgent::m_commands is
// replaced the way the declared-executor check replaces snippet.run's
// (src/agent/modules/executor_check.cpp says why that is safe): on the agent's
// thread, only when no handler is on the stack (m_dispatchDepth 0), the host's
// handler moved into this module and kept, and moved back at release. The
// host's private types are read with access control off.

#include "agent/agent_abi.h"
#include "agent/module_handover.h"
#include "agent/runtime_agent.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonObject>
#include <QPointer>
#include <QTimer>
#include <QVariant>

#include <algorithm>
#include <cstddef>
#include <vector>

namespace {

constexpr const char* descriptorName = "event history keeper";
extern const RuntimeAgentSnippet descriptor;

constexpr const char* historyCommand = "event.history";
constexpr const char* storeName = "qtraEventHistoryStore";
// The host's own trim, in a host built before 3f973a0.
constexpr qsizetype hostKeeps = 1024;
constexpr int defaultPage = 256;
constexpr int collectEveryMs = 200;

using Handler = RuntimeAgent::CommandHandler;

RuntimeAgent* agent = nullptr;
Handler previousHandler;
bool installed = false;
QPointer<QTimer> poll;

QObject* store(const bool create)
{
    QCoreApplication* application = QCoreApplication::instance();
    if (application == nullptr) {
        return nullptr;
    }
    QObject* found = application->findChild<QObject*>(QString::fromLatin1(storeName),
                                                      Qt::FindDirectChildrenOnly);
    if (found == nullptr && create) {
        found = new QObject(application);
        found->setObjectName(QString::fromLatin1(storeName));
        found->setProperty("events", QVariant::fromValue<void*>(new std::vector<QJsonObject>()));
        found->setProperty("keptThrough", 0ULL);
        found->setProperty("possibleLoss", 0ULL);
    }
    return found;
}

std::vector<QJsonObject>* events(QObject* holder)
{
    return holder != nullptr ? static_cast<std::vector<QJsonObject>*>(holder->property("events").value<void*>())
                             : nullptr;
}

quint64 sequenceOf(const QJsonObject& event)
{
    return event.value(QStringLiteral("sequence")).toString().toULongLong();
}

// Copies what the host published since the last copy into the store.
void collect()
{
    QObject* holder = store(false);
    std::vector<QJsonObject>* kept = events(holder);
    if (agent == nullptr || kept == nullptr) {
        return;
    }
    quint64 through = holder->property("keptThrough").toULongLong();
    const auto& history = agent->m_eventHistory;
    if (!history.isEmpty() && through != 0 && history.size() >= hostKeeps
        && sequenceOf(history.front()) > through + 1) {
        holder->setProperty("possibleLoss", holder->property("possibleLoss").toULongLong() + 1);
    }
    for (const QJsonObject& event : history) {
        const quint64 sequence = sequenceOf(event);
        if (sequence > through) {
            kept->push_back(event);
            through = sequence;
        }
    }
    holder->setProperty("keptThrough", through);
}

void answerHistory(RuntimeAgent::Client client, const QJsonValue& requestId, const QJsonObject& parameters)
{
    collect();
    quint64 afterSequence = 0;
    const QJsonValue afterValue = parameters.value(QStringLiteral("afterSequence"));
    if (!afterValue.isUndefined() && !RuntimeAgent::parseUnsignedInteger(afterValue, afterSequence)) {
        agent->sendError(client, requestId, QStringLiteral("invalid_sequence"),
                         QStringLiteral("afterSequence must be an unsigned integer"));
        return;
    }
    const int limit = std::max(1, parameters.value(QStringLiteral("limit")).toInt(defaultPage));
    QStringList prefixes;
    QString prefixError;
    if (!RuntimeAgent::parseEventPrefixes(parameters.value(QStringLiteral("prefixes")), prefixes, prefixError)) {
        agent->sendError(client, requestId, QStringLiteral("invalid_prefixes"), prefixError);
        return;
    }
    const std::vector<QJsonObject>& kept = *events(store(false));
    auto from = std::partition_point(kept.begin(), kept.end(), [afterSequence](const QJsonObject& event) {
        return sequenceOf(event) <= afterSequence;
    });
    QJsonArray answer;
    for (; from != kept.end() && answer.size() < limit; ++from) {
        const QString name = from->value(QStringLiteral("event")).toString();
        const bool matches = prefixes.isEmpty()
            || std::any_of(prefixes.begin(), prefixes.end(),
                           [&name](const QString& prefix) { return name.startsWith(prefix); });
        if (matches) {
            answer.append(*from);
        }
    }
    agent->sendSuccess(client, requestId, answer);
}

RuntimeAgent::CommandEntry* historyEntry()
{
    for (RuntimeAgent::CommandEntry& entry : agent->m_commands) {
        if (entry.name == QLatin1String(historyCommand)) {
            return &entry;
        }
    }
    return nullptr;
}

bool holdsOurs(const Handler& handler)
{
    using Plain = void (*)(RuntimeAgent::Client, const QJsonValue&, const QJsonObject&);
    const Plain* target = handler.target<Plain>();
    return target != nullptr && *target == &answerHistory;
}

bool hostKeepsItself(const RuntimeAgentHost* host)
{
    // invocation_executor came after the host began keeping every event.
    return host->struct_size >= offsetof(RuntimeAgentHost, invocation_executor) + sizeof host->invocation_executor;
}

QJsonObject status(const RuntimeAgentHost* host)
{
    QObject* holder = store(false);
    const std::vector<QJsonObject>* kept = events(holder);
    return {{QStringLiteral("installed"), installed},
            {QStringLiteral("hostKeepsItself"), hostKeepsItself(host)},
            {QStringLiteral("events"), kept != nullptr ? static_cast<qint64>(kept->size()) : 0},
            {QStringLiteral("firstSequence"), kept != nullptr && !kept->empty()
                                                  ? QString::number(sequenceOf(kept->front())) : QString()},
            {QStringLiteral("keptThrough"), holder != nullptr ? QString::number(holder->property("keptThrough").toULongLong())
                                                              : QString()},
            {QStringLiteral("possibleLoss"), holder != nullptr
                                                 ? static_cast<qint64>(holder->property("possibleLoss").toULongLong()) : 0},
            {QStringLiteral("hostHolds"), agent != nullptr ? static_cast<qint64>(agent->m_eventHistory.size()) : 0}};
}

void fail(const RuntimeAgentHost* host, const QString& error)
{
    host->fail(host->invocation_context, error.toUtf8().constData());
}

void run(const RuntimeAgentHost* host)
{
    if (host == nullptr || host->abi_version != RUNTIME_AGENT_ABI) {
        return;
    }
    const QJsonObject request = module_handover::request(host);
    if (module_handover::answerDescribe(host, request, descriptor, installed)) {
        return;
    }
    QCoreApplication* application = QCoreApplication::instance();
    const QList<RuntimeAgent*> found = application != nullptr
        ? application->findChildren<RuntimeAgent*>(Qt::FindDirectChildrenOnly)
        : QList<RuntimeAgent*>{};
    if (found.size() != 1) {
        fail(host, QStringLiteral("the application object has %1 RuntimeAgent children").arg(found.size()));
        return;
    }
    agent = found.front();
    const QString action = request.value(QStringLiteral("action")).toString();
    if (action == QStringLiteral("status")) {
        module_handover::complete(host, status(host));
        return;
    }
    if (!action.isEmpty() && action != QStringLiteral("install")) {
        fail(host, QStringLiteral("action is install | status, or none"));
        return;
    }
    if (hostKeepsItself(host)) {
        module_handover::complete(host, status(host));
        return;
    }
    if (!installed) {
        if (agent->m_dispatchDepth != 0) {
            fail(host, QStringLiteral("a handler of another request is on the stack (dispatch depth %1); "
                                      "nothing was changed")
                           .arg(agent->m_dispatchDepth));
            return;
        }
        RuntimeAgent::CommandEntry* entry = historyEntry();
        if (entry == nullptr) {
            fail(host, QStringLiteral("the host has no event.history command"));
            return;
        }
        (void)store(true);
        collect();
        Handler ours(&answerHistory);
        previousHandler = std::move(entry->handler);
        entry->handler = std::move(ours);
        poll = new QTimer(store(false));
        QObject::connect(poll, &QTimer::timeout, poll, [] { collect(); });
        poll->start(collectEveryMs);
        installed = true;
        module_handover::markInstalled(host, descriptorName);
    }
    module_handover::complete(host, status(host));
}

void release(const RuntimeAgentHost* host)
{
    if (host == nullptr || host->abi_version != RUNTIME_AGENT_ABI) {
        return;
    }
    if (installed) {
        if (agent->m_dispatchDepth != 0) {
            fail(host, QStringLiteral("a handler of another request is on the stack (dispatch depth %1); "
                                      "nothing was changed")
                           .arg(agent->m_dispatchDepth));
            return;
        }
        RuntimeAgent::CommandEntry* entry = historyEntry();
        if (entry == nullptr || !holdsOurs(entry->handler)) {
            fail(host, QStringLiteral("event.history no longer holds this module's handler: another module "
                                      "wrapped it since, and is released first"));
            return;
        }
        // The store stays, for the next generation and for a later install.
        delete poll.data();
        entry->handler = std::move(previousHandler);
        previousHandler = Handler();
        installed = false;
        module_handover::markReleased(host, descriptorName);
    }
    module_handover::complete(host, QJsonObject{{QStringLiteral("installed"), false}});
}

const RuntimeAgentSnippet descriptor{RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), descriptorName, &run,
                                     &release, "gui"};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init()
{
    return &descriptor;
}
