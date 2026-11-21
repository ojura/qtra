// The discrete-event controller's endpoint on the agent's socket. A program
// on the socket gets every verb a module has through
// include/agent/discrete_events.h: it
// declares jobs, resources, inputs, outputs and rules, posts events, reports
// completions and reads the model, the marking and the status. A request is
//
//     {"verb": "...", "arguments": {...}, "as": "name"}
//
// and the reply is the engine's answer. "as" names the client, "agent" when it
// is missing. Several calls that belong to one moment, such as a completion
// and the event that tells how the job ended, go in one request,
//
//     {"calls": [{"verb": ..., "arguments": ..., "as": ...}, ...]}
//
// which the engine evaluates together, as one batch; the reply is
// {"answers": [...]}, one answer per call. The batch verb itself is refused:
// a batch opened by one request and closed by a later one would stay open,
// and keep every evaluation waiting, if its client went away in between.
//
// What a client registers leaves with it, on {"verb": "forget", "as": "name"}.
// Each client's registrations belong to an object under the controller's port
// named "desClient:<name>", so they stay when this module is released or
// reloaded, and the next generation of the endpoint finds them. The callbacks
// they hold are code of the generation that registered them, which stays
// loaded: the host never unloads a module.
//
// A job a client declares is carried out by the client. When the job starts,
// the endpoint emits des.start with {"as", "job", "part": {"id", "data",
// "holds"}}; when the declaration has "endsEarly": true and the job is asked to
// finish, it emits des.finish with the same fields. The client reports
// the completion with the complete verb. Each such job has a lease, "leaseMs"
// in the declaration (30000 when missing, at least 500): a started part that
// the client has not completed within it is completed by the endpoint with the
// outcome {"timedOut": true}, and des.timeout is emitted, so a client
// that has gone away does not keep the application's resources. A lease is a timer
// under the client's object, named after the job and the part. An output a
// client declares emits des.output with {"as", "output", "part"}. A
// client that listens with "events": true in the arguments hears every
// controller event as des.event, and every listener hears what a
// reading of the rule file did as des.ruleFile.
//
// The policy verb is refused. The engine calls a dispatching rule inside the
// evaluation and waits for its answer, and a client on the socket answers in a
// later invocation. A client can dispatch once the engine evaluates a
// dispatching rule given as data, such as "the candidate that needs the element
// named in the part's field X", or keeps a rule on the client's behalf that the
// client updates through events; until then it orders candidates with rule
// priorities. The retire verb is refused, since it would stop the installed
// engine without a successor. Every other verb passes through unchanged.
//
// {"install": true} installs the engine this module was compiled with, whatever
// version is installed; the installed engine hands its state and every module's
// callbacks over to it. An agent that has changed the engine's code rebuilds
// and reloads this module and sends this request.
//
// With neither a verb, calls nor install, the reply says which engine is
// installed, which clients have registered and which verbs pass.
#include "agent/agent_abi.h"
#include "agent/discrete_events.h"
#include "agent/module_handover.h"

#include <QCoreApplication>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QThread>
#include <QTimer>

#include <algorithm>

namespace {

using qtra::Des;
using qtra::DesHooks;
using qtra::DesMachine;

// The host's callbacks, for the events emitted after the invocation that
// registered them has returned. Its invocation_context is cleared.
RuntimeAgentHost eventHost{};
bool eventHostSet = false;

void emitEvent(const char* name, const QJsonObject& data)
{
    if (eventHostSet) eventHost.emit_event_json(eventHost.agent_context, name, QJsonDocument(data).toJson(QJsonDocument::Compact).constData());
}
// A part as a client sees it.
QJsonObject partOf(const QJsonObject& part)
{
    return {{QStringLiteral("id"), part.value(QStringLiteral("id"))}, {QStringLiteral("data"), part.value(QStringLiteral("data"))},
            {QStringLiteral("holds"), part.value(QStringLiteral("holds"))}};
}

// The object a client's registrations belong to, under the port.
QString clientName(const QString& as) { return QStringLiteral("desClient:") + as; }
QString leaseName(const QString& job, quint64 token) { return QStringLiteral("desLease:") + job + QLatin1Char('\x1f') + QString::number(token); }

// A client's job started: the client hears it, and the part's lease runs. The
// lease is a timer under the client's object; it completes the part through
// the port when the client has not.
void startLease(const QPointer<Des>& port, const QString& as, const QString& job, const QJsonObject& part, int leaseMs)
{
    const QJsonObject shown = partOf(part);
    emitEvent("des.start", {{QStringLiteral("as"), as}, {QStringLiteral("job"), job}, {QStringLiteral("part"), shown}});
    QObject* client = port ? port->findChild<QObject*>(clientName(as), Qt::FindDirectChildrenOnly) : nullptr;
    if (!client) return;
    const quint64 token = quint64(part.value(QStringLiteral("id")).toDouble());
    delete client->findChild<QTimer*>(leaseName(job, token), Qt::FindDirectChildrenOnly);
    auto* timer = new QTimer(client);
    timer->setObjectName(leaseName(job, token));
    timer->setSingleShot(true);
    QObject::connect(timer, &QTimer::timeout, timer, [timer, port, as, job, token, shown] {
        timer->deleteLater();
        if (!port || !port->complete(job, token, {{QStringLiteral("timedOut"), true}})) return;
        emitEvent("des.timeout", {{QStringLiteral("as"), as}, {QStringLiteral("job"), job}, {QStringLiteral("part"), shown}});
    });
    timer->start(leaseMs);
}

class Endpoint final : public QObject {
public:
    // It lives under the controller's port, which lives under the application object.
    Endpoint() : des_(Des::acquire()) { setParent(des_); setObjectName(QStringLiteral("qtraDesEndpoint")); }

    QJsonObject handle(const QJsonObject& request)
    {
        if (!des_) return {{QStringLiteral("error"), QStringLiteral("The controller's port is gone.")}};
        const QString verb = request.value(QStringLiteral("verb")).toString();
        if (request.value(QStringLiteral("install")).toBool()) {
            QJsonObject reply = install();
            QJsonObject rest = request; rest.remove(QStringLiteral("install"));
            if (!verb.isEmpty() || rest.contains(QStringLiteral("calls"))) reply.insert(QStringLiteral("answer"), handle(rest));
            return reply;
        }
        if (request.contains(QStringLiteral("calls"))) {
            // The calls run inside one batch, which closes before the reply.
            QJsonArray answers;
            {
                Des::Together together(des_);
                for (const auto& each : request.value(QStringLiteral("calls")).toArray()) {
                    const QJsonObject call = each.toObject();
                    answers.append(call.contains(QStringLiteral("calls")) || call.value(QStringLiteral("install")).toBool()
                        ? QJsonObject{{QStringLiteral("error"), QStringLiteral("A call in a list is one verb.")}} : handle(call));
                }
            }
            return {{QStringLiteral("answers"), answers}};
        }
        if (verb.isEmpty())
            return {{QStringLiteral("engine"), des_->engineVersion()}, {QStringLiteral("engineDigest"), des_->engineDigest()},
                    {QStringLiteral("engineMismatches"), QJsonArray::fromStringList(des_->engineMismatches())},
                    {QStringLiteral("clients"), QJsonArray::fromStringList(clients())},
                    {QStringLiteral("verbs"), QJsonArray::fromStringList(verbs())}};
        const QJsonObject arguments = request.value(QStringLiteral("arguments")).toObject();
        QString as = request.value(QStringLiteral("as")).toString();
        if (as.isEmpty()) as = QStringLiteral("agent");
        const auto fail = [](const QString& message) { return QJsonObject{{QStringLiteral("error"), message}}; };

        if (verb == QLatin1String("policy"))
            return fail(QStringLiteral("The engine calls a dispatching rule inside the evaluation and waits for its answer, while a client on the "
                                       "agent socket answers in a later request. Order the candidates with rule priorities for now; a client can "
                                       "dispatch once the engine evaluates a dispatching rule given as data (for example: the candidate that needs "
                                       "the element named in the part's field X) or keeps a rule for the client that the client updates through events."));
        if (verb == QLatin1String("retire")) return fail(QStringLiteral("Retiring the engine would leave the controller without one; send install instead."));
        if (verb == QLatin1String("batch"))
            return fail(QStringLiteral("A batch kept open between requests would hold back every evaluation if its client went away; "
                                       "send the calls together as {\"calls\": [...]}."));
        if (verb == QLatin1String("forget")) { forget(as); return {}; }
        if (verb == QLatin1String("declare")) return declare(as, arguments);
        if (verb == QLatin1String("rule") || verb == QLatin1String("rules")) {
            DesHooks hooks; hooks.owner = owner(as);
            return des_->call(verb, arguments, &hooks);
        }
        if (verb == QLatin1String("listen")) {
            DesHooks hooks; hooks.owner = owner(as);
            hooks.notify = [](const QJsonObject& notice) {
                const QString what = notice.value(QStringLiteral("notice")).toString();
                if (what == QLatin1String("event")) emitEvent("des.event", notice);
                else if (what == QLatin1String("ruleFile")) emitEvent("des.ruleFile", notice);
            };
            return des_->call(verb, arguments, &hooks);
        }
        const QJsonObject answer = des_->call(verb, arguments, nullptr);
        // A completion the client reported ends the part's lease.
        if (verb == QLatin1String("complete") && answer.value(QStringLiteral("done")).toBool())
            qDeleteAll(des_->findChildren<QTimer*>(leaseName(arguments.value(QStringLiteral("key")).toString(),
                                                             quint64(arguments.value(QStringLiteral("token")).toDouble()))));
        return answer;
    }

private:
    QStringList verbs()
    {
        QStringList all = qtra::desStrings(des_->call(QStringLiteral("version")).value(QStringLiteral("verbs")));
        for (const char* refused : {"policy", "retire", "batch"}) all.removeAll(QLatin1String(refused));
        return all;
    }
    QStringList clients() const
    {
        QStringList names;
        for (QObject* child : des_->children())
            if (child->objectName().startsWith(clientName({}))) names << child->objectName().mid(clientName({}).size());
        return names;
    }
    // The object a client's registrations leave with.
    QObject* owner(const QString& as)
    {
        if (QObject* existing = des_->findChild<QObject*>(clientName(as), Qt::FindDirectChildrenOnly)) return existing;
        auto* created = new QObject(des_);
        created->setObjectName(clientName(as));
        return created;
    }
    // Takes a client's registrations out of the engine. Its leases are the
    // owner's children and end with it.
    void forget(const QString& as)
    {
        QObject* gone = des_->findChild<QObject*>(clientName(as), Qt::FindDirectChildrenOnly);
        if (!gone) return;
        des_->removeOwner(gone);
        delete gone;
    }

    QJsonObject declare(const QString& as, const QJsonObject& arguments)
    {
        const QString kind = arguments.value(QStringLiteral("kind")).toString(), key = arguments.value(QStringLiteral("key")).toString();
        DesHooks hooks; hooks.owner = owner(as);
        const QPointer<Des> port = des_;
        if (kind == QLatin1String("job")) {
            const int leaseMs = std::max(500, arguments.value(QStringLiteral("leaseMs")).toInt(30000));
            hooks.start = [port, as, key, leaseMs](const QJsonObject& part) { startLease(port, as, key, part, leaseMs); };
            if (arguments.value(QStringLiteral("endsEarly")).toBool())
                hooks.finish = [as, key](const QJsonObject& part) {
                    emitEvent("des.finish", {{QStringLiteral("as"), as}, {QStringLiteral("job"), key}, {QStringLiteral("part"), partOf(part)}});
                };
        } else if (kind == QLatin1String("output")) {
            hooks.produce = [as, key](const QJsonObject& part) {
                emitEvent("des.output", {{QStringLiteral("as"), as}, {QStringLiteral("output"), key}, {QStringLiteral("part"), partOf(part)}});
            };
        }
        return des_->call(QStringLiteral("declare"), arguments, &hooks);
    }
    // Puts this module's engine on the port. The engine that was there hands
    // over the marking, the rule base, the overlays and every module's
    // callbacks, this endpoint's clients included.
    QJsonObject install()
    {
        const int replaced = des_->engineVersion();
        DesMachine::install(des_);
        const QJsonObject model = des_->call(QStringLiteral("model"));
        QJsonObject counts;
        for (const char* kind : {"jobs", "resources", "inputs", "outputs", "rules"})
            counts.insert(QLatin1String(kind), int(model.value(QLatin1String(kind)).toArray().size()));
        counts.insert(QStringLiteral("problems"), model.value(QStringLiteral("problems")));
        return {{QStringLiteral("installed"), DesMachine::version}, {QStringLiteral("replaced"), replaced}, {QStringLiteral("status"), counts}};
    }

    QPointer<Des> des_;
};

QPointer<Endpoint> endpoint;

// Why this request must not run, or empty. The controller runs on the GUI
// thread. A request under any executor of that thread is served: while a
// module's guard says nothing may be evaluated, for example inside the
// application's paint, the engine records the request and evaluates it from
// the event loop afterwards, and no module's callback runs inside the paint.
QByteArray refusal(const char* what)
{
    if (!QCoreApplication::instance() || QThread::currentThread() != QCoreApplication::instance()->thread())
        return QByteArray("Use an executor of the GUI thread to ") + what + ": the controller runs on the GUI thread";
    return {};
}
constexpr const char* descriptorName = "discrete-event controller endpoint";
// Defined below; run answers describe from it.
extern const RuntimeAgentSnippet descriptor;
// The endpoint hands nothing over through the stash: its clients'
// registrations belong to objects under the controller's port and stay there
// through a reload, and the next generation finds them (see clientName). It
// follows the module conventions (include/agent/module_handover.h): describe,
// the installed mark, and an empty handover entry kept by the keeper.
module_handover::Keeper keeper;
void release(const RuntimeAgentHost* host)
{
    if (!host || host->abi_version != RUNTIME_AGENT_ABI) return;
    if (const QByteArray reason = refusal("release the controller's endpoint"); !reason.isEmpty()) {
        host->fail(host->invocation_context, reason.constData()); return;
    }
    if (!endpoint) { host->complete_json(host->invocation_context, "{\"removed\":false}"); return; }
    keeper.writeLast({});
    delete endpoint.data();
    module_handover::markReleased(host, descriptorName);
    host->complete_json(host->invocation_context, "{\"removed\":true}");
}
void run(const RuntimeAgentHost* host)
{
    if (!host || host->abi_version != RUNTIME_AGENT_ABI) return;
    const QJsonObject request = module_handover::request(host);
    if (module_handover::answerDescribe(host, request, descriptor, !endpoint.isNull())) return;
    if (const QByteArray reason = refusal("run the controller's endpoint"); !reason.isEmpty()) {
        host->fail(host->invocation_context, reason.constData()); return;
    }
    if (request.value(QStringLiteral("handover")).toBool()) { module_handover::complete(host, {}); return; }
    keeper.attach(host, descriptorName);
    eventHost = *host; eventHost.invocation_context = nullptr; eventHostSet = true;
    if (!endpoint) endpoint = new Endpoint();
    const QJsonObject reply = endpoint->handle(request);
    module_handover::markInstalled(host, descriptorName);
    keeper.write({});
    module_handover::complete(host, reply);
}
const RuntimeAgentSnippet descriptor{RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), descriptorName, &run, &release,
                                     "gui"};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init() { return &descriptor; }
