#include "agent/agent_abi.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStringList>

#include <cstddef>
#include <cstdint>
#include <vector>

namespace {
// The host calls these handlers on the agent's thread, through its command
// layers (command_install). A forwarded request that starts work on an
// executor posts its completion later, and the host tracks that work in its
// own operationsInProgress, not here. Closing these layers stops new requests,
// but does not show that the work already started has drained.
struct Ingress {
    decltype(RuntimeAgentHost::command_answer) answer = nullptr;
    decltype(RuntimeAgentHost::command_continue) forward = nullptr;
    std::vector<std::uint64_t> layers;
    QJsonArray writers;
    quint64 epoch = 0;
    bool closed = false;
    int forwarding = 0;

    void status(void* request) const
    {
        const QByteArray report = QJsonDocument(QJsonObject{
            {QStringLiteral("closed"), closed},
            {QStringLiteral("epoch"), QString::number(epoch)},
            {QStringLiteral("forwarding"), forwarding},
            {QStringLiteral("writers"), writers},
        }).toJson(QJsonDocument::Compact);
        answer(request, report.constData(), nullptr, nullptr);
    }
};

Ingress& ingress()
{
    static Ingress state;
    return state;
}

void writer(void* opaque, void* request, const char*)
{
    auto& self = *static_cast<Ingress*>(opaque);
    if (self.closed) {
        self.answer(request, nullptr, "registry_ingress_closed", "registry writes are paused for publication");
        return;
    }
    struct Forwarding {
        int& count;
        explicit Forwarding(int& value) : count(value) { ++count; }
        ~Forwarding() { --count; }
    } forwarding(self.forwarding);
    self.forward(request, nullptr);
}

void control(void* opaque, void* request, const char* json)
{
    auto& self = *static_cast<Ingress*>(opaque);
    const auto params = QJsonDocument::fromJson(json).object();
    const auto action = params.value(QStringLiteral("action")).toString();
    if (action == QLatin1String("close")) {
        if (!self.closed) {
            ++self.epoch;
            self.closed = true;
        }
    } else if (action == QLatin1String("open")) {
        if (!self.closed || params.value(QStringLiteral("epoch")).toString() != QString::number(self.epoch)) {
            self.answer(request, nullptr, "registry_epoch_changed", "the supplied closure epoch is not active");
            return;
        }
        self.closed = false;
    } else if (action != QLatin1String("status")) {
        self.answer(request, nullptr, "unknown_action", "use close, open or status");
        return;
    }
    self.status(request);
}

void removeLayers(const RuntimeAgentHost* host, Ingress& self)
{
    while (!self.layers.empty()) {
        (void)host->command_remove(host->agent_context, self.layers.back());
        self.layers.pop_back();
    }
    self.writers = {};
}

void install(const RuntimeAgentHost* host)
{
    if (host->struct_size < offsetof(RuntimeAgentHost, command_continue) + sizeof(host->command_continue)
        || !host->command_install || !host->command_remove || !host->command_answer || !host->command_continue) {
        host->fail(host->invocation_context, "the host does not provide command layers");
        return;
    }
    auto& self = ingress();
    if (!self.layers.empty()) {
        host->fail(host->invocation_context, "the registry ingress layers are already installed");
        return;
    }
    const auto params = QJsonDocument::fromJson(host->request_json(host->invocation_context)).object();
    const auto supplied = params.value(QStringLiteral("applicationWriters"));
    if (!supplied.isArray()) {
        host->fail(host->invocation_context, "supply the application's registry writer commands as applicationWriters");
        return;
    }
    QStringList commands{QStringLiteral("snippet.load"), QStringLiteral("snippet.run"), QStringLiteral("snippet.release")};
    for (const auto& item : supplied.toArray()) {
        const QString name = item.toString();
        if (name.isEmpty() || name == QLatin1String("registry.ingress") || commands.contains(name)) {
            host->fail(host->invocation_context, "application writer names must be distinct existing commands");
            return;
        }
        commands.append(name);
    }
    self.layers.reserve(static_cast<std::size_t>(commands.size()) + 1);
    self.answer = host->command_answer;
    self.forward = host->command_continue;
    for (const auto& name : commands) {
        std::uint64_t layer = 0;
        if (host->command_install(host->agent_context, name.toUtf8().constData(), nullptr, writer, &self, &layer)) {
            removeLayers(host, self);
            const auto error = QStringLiteral("could not wrap existing writer %1").arg(name).toUtf8();
            host->fail(host->invocation_context, error.constData());
            return;
        }
        self.layers.push_back(layer);
        self.writers.append(QJsonObject{{QStringLiteral("command"), name},
                                        {QStringLiteral("layer"), QString::number(layer)}});
    }
    std::uint64_t layer = 0;
    if (host->command_install(host->agent_context, "registry.ingress", "[\"action\",\"epoch\"]", control, &self, &layer)) {
        removeLayers(host, self);
        host->fail(host->invocation_context, "could not register registry.ingress");
        return;
    }
    self.layers.push_back(layer);
    host->complete_json(host->invocation_context, "{}");
}

void release(const RuntimeAgentHost* host)
{
    auto& self = ingress();
    if (self.closed || self.forwarding != 0) {
        host->fail(host->invocation_context, "reopen and drain the registry ingress before removing its layers");
        return;
    }
    removeLayers(host, self);
    host->complete_json(host->invocation_context, "{}");
}

const RuntimeAgentSnippet descriptor{
    RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), "registry ingress", install, release, "gui", nullptr,
};
} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init()
{
    return &descriptor;
}
