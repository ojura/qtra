// The discrete-event controller's endpoint on the agent's socket. Through it,
// a program on the socket can use the verbs available to a module through
// include/agent/discrete_events.h: it declares jobs, resources, inputs,
// outputs and rules, posts events, reports completions and reads the model,
// the marking and the status. A request has the form
//
//     {"verb": "...", "arguments": {...}, "as": "name"}
//
// and the reply is the engine's answer. "as" identifies the client, and a
// request without it comes from the client "agent". Several calls that belong
// to one moment, such as a completion and the event that tells how the job
// ended, go in one request:
//
//     {"calls": [{"verb": ..., "arguments": ..., "as": ...}, ...]}
//
// The engine evaluates such calls together, as one batch, and the reply is
// {"answers": [...]}, one answer per call. The batch verb itself is refused:
// a batch opened by one request and closed by a later one would stay open,
// and keep every evaluation waiting, if its client went away in between.
//
// {"verb": "forget", "as": "name"} removes every registration of the client.
// Each client's registrations belong to an object under the controller's port
// with the object name "desClient:<name>", so they stay when this module is
// released or reloaded, and the next generation of the endpoint finds them.
// Every call passes that object as its owner, so a verb that checks the owner
// of an element sees the client; attrs is such a verb, because only the
// element's owner may send it. The object is created by the client's first
// call of declare, rule, rules or listen, the verbs that register something.
// The other verbs, attrs among them, pass the existing object, or a null owner
// for a client without an object, so a refused call from a client that has
// registered nothing does not make it a client. The
// callbacks held by the registrations are code of the endpoint generation
// that registered them, and that code stays loaded because the host does not
// unload modules.
//
// Each job declared by a client is carried out by the client. When such a job
// starts, the endpoint emits des.start with {"as", "job", "part": {"id",
// "data", "holds"}}; when the declaration has "endsEarly": true and the job is
// asked to finish, it emits des.finish with the same fields. The client
// reports the completion with the complete verb. Each such job has a lease,
// "leaseMs" in the declaration (30000 when missing, at least 500): when a
// started part is not completed within the lease, the endpoint completes it
// with the outcome {"timedOut": true} and emits des.timeout, so a client that
// has gone away does not keep the application's resources. A lease is a timer
// under the client's object, with an object name made of the job's key and the
// part's token. When an output declared by a client is produced, the endpoint
// emits des.output with {"as", "output", "part"}. A client that listens with
// "events": true in the arguments receives every controller event as
// des.event, and every listener receives the result of each reading of the
// rule file as des.ruleFile.
//
// The policy verb is refused, because the engine calls a dispatching rule
// inside the evaluation and waits for its answer, while a client on the
// socket answers in a later invocation. Clients can dispatch once the engine
// evaluates a dispatching rule given as data, such as "the candidate that
// needs the element whose key is in the part's field X", or keeps a rule for
// the client and lets the client update it through events; until then a
// client orders candidates with rule priorities. The retire verb is refused,
// because it would stop the installed engine without a successor. Every other
// verb is passed to the engine unchanged.
//
// {"install": true} installs the engine compiled into this module, whatever
// version is installed; the installed engine hands its state and every
// module's callbacks over to it. An agent that has changed the engine's code
// rebuilds and reloads this module and sends this request.
//
// A request without a verb, calls or install gets a reply with the installed
// engine's version and digest, the recorded engine mismatches, the clients
// that have registered and the verbs that pass.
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

// A copy of the host's callbacks, used for the events emitted after the
// invocation that registered the client's callbacks has returned. The copy's
// invocation_context is cleared.
RuntimeAgentHost eventHost{};
bool eventHostSet = false;

void emitEvent(const char* name, const QJsonObject& data)
{
    if (eventHostSet) eventHost.emit_event_json(eventHost.agent_context, name, QJsonDocument(data).toJson(QJsonDocument::Compact).constData());
}
// The fields of a part that are sent to a client.
QJsonObject partOf(const QJsonObject& part)
{
    return {{QStringLiteral("id"), part.value(QStringLiteral("id"))}, {QStringLiteral("data"), part.value(QStringLiteral("data"))},
            {QStringLiteral("holds"), part.value(QStringLiteral("holds"))}};
}

// The object name of the object under the port that owns a client's
// registrations.
QString clientName(const QString& as) { return QStringLiteral("desClient:") + as; }
QString leaseName(const QString& job, quint64 token) { return QStringLiteral("desLease:") + job + QLatin1Char('\x1f') + QString::number(token); }

// Called when a client's job starts: the endpoint tells the client with
// des.start and starts the part's lease. The lease is a timer under the
// client's object; when it expires before the client has completed the part,
// it completes the part through the port.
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
    // The endpoint is a child of the controller's port, and the port is a
    // child of the application object.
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
            // The calls run inside one batch, and the batch closes before the
            // reply is built.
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
                                       "the element given in the part's field X) or keeps a rule for the client, and the client updates that rule through events."));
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
        DesHooks hooks; hooks.owner = des_->findChild<QObject*>(clientName(as), Qt::FindDirectChildrenOnly);
        const QJsonObject answer = des_->call(verb, arguments, &hooks);
        // A completion reported by the client ends the part's lease.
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
    // The object that owns a client's registrations, created when it is
    // missing.
    QObject* owner(const QString& as)
    {
        if (QObject* existing = des_->findChild<QObject*>(clientName(as), Qt::FindDirectChildrenOnly)) return existing;
        auto* created = new QObject(des_);
        created->setObjectName(clientName(as));
        return created;
    }
    // Removes a client's registrations from the engine. The client's leases
    // are children of its object and are deleted with it.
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
    // Installs this module's engine on the port. The engine that was installed
    // hands over the marking, the rule base, the overlays and every module's
    // callbacks, including those of this endpoint's clients.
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

constexpr const char* descriptorName = "discrete-event controller endpoint";
// The objects that keep their id and address through a change to the host
// (QTRA_KEEP, module_handover.h): the controller's port, the parent of the
// clients' registration objects, and the engine installed on the port. Only
// an engine takeover ({"install": true}) replaces the engine, and it is
// planned with agentctl's --expect-change object:qtraDes/qtraDesEngine.
QTRA_KEEP(R"({"objects": ["qtraDes", "qtraDes/qtraDesEngine"]})");
// The endpoint does not hand state over through the stash, because its
// clients' registrations belong to objects under the controller's port, stay
// there through a reload, and are found by the next generation (see
// clientName). It follows the module conventions
// (include/agent/module_handover.h): it writes the installed mark, and the
// keeper keeps an empty handover entry. Its descriptor declares the gui
// executor because the controller runs on the GUI thread, and the host runs
// and releases the module only there.
module_handover::Keeper keeper;
void release(const RuntimeAgentHost* host)
{
    if (!host || host->abi_version != RUNTIME_AGENT_ABI) return;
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
