// Puts the host's own handlers back into named entries of its command table,
// when it is loaded, with no run.
//
// A module can wrap a core command's handler in the host's command table
// (RuntimeAgent::m_commands), as the declared-executor check
// (executor_check.cpp) wraps snippet.run and snippet.release. From then on
// every request of that command passes through the wrapper, the requests that
// would run or release the wrapping module included. This module is the way
// back that does not go through a wrapper: snippet.load is a different
// command, and a module's static initialisers run inside it, on the agent's
// thread. Loading this module restores the host's own handler of every
// command named in restoredCommands.
//
// How. The host's own handlers come from the host's own code: the module moves
// the command table aside (one vector swap, which keeps the table's elements
// where they are in memory), lets RuntimeAgent::registerCoreCommands build the
// core commands into an empty table, and swaps the tables back. For each named
// command it then exchanges the fresh handler into the entry (std::swap of the
// two std::function objects) and keeps the handler that comes out in a static
// of its own. The rest of the fresh table, never called, is destroyed. The
// list can name any core command; the handler that goes back is the one
// registerCoreCommands gives it, so this module states no handler of its own.
//
// Why the exchange is safe at that moment:
//   - It runs on the agent's thread, inside the handler of snippet.load, which
//     is the only handler on the stack unless a nested event loop (a modal
//     dialog) holds another. dispatchRequest holds a reference to the
//     snippet.load entry while its handler runs; swapping the vector moves its
//     buffer to the other vector object and back, without moving the
//     elements, so that reference stays valid throughout.
//   - The entries it replaces belong to other commands. What they held is a
//     plain function pointer (a wrapper) or a closure; it is moved out and
//     kept, never destroyed, so a call of it that is on the stack (in a nested
//     event loop) keeps running on a live object. libstdc++'s invoker reads
//     nothing of the std::function once the call into its target has begun
//     (executor_check.cpp says where).
//   - The handlers it puts in are the host's own kind: the closures
//     registerCoreCommands builds with `this` and the member function.
//
// The state it leaves a wrapping module in. The declared-executor check still
// counts itself installed. Its status then reports the entries as holding the
// host's own handler, and its release sees that, puts nothing back, and marks
// itself released; the operator runs that release afterwards. A wrapping
// module that does not know this kind of entry would refuse its release,
// seeing another handler there, and stays loaded and unused, as every adopted
// module stays.
//
// Requests: any run answers what the load did: for each named command,
// whether the entry held the host's own kind of handler before, or the reason
// nothing was restored. It changes nothing.
//
// What it depends on in the host, from src/agent/runtime_agent.h:
// RuntimeAgent (a QObject child of the application object, found with
// qobject_cast), its members m_commands and registerCoreCommands, and
// RuntimeAgent::CommandEntry (name, handler). It reads their layout, so it is
// built against the host's interface (agentctl compile ... --host <pid>).

#include "agent/agent_abi.h"
#include "agent/module_handover.h"
#include "agent/runtime_agent.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonObject>
#include <QString>

#include <utility>
#include <vector>

namespace {

constexpr const char* descriptorName = "host command restore";
// Defined below; run answers describe from it.
extern const RuntimeAgentSnippet descriptor;
constexpr const char* restoredCommands[] = {"snippet.run", "snippet.release"};

// The handlers taken out of the table, kept for the life of the process.
std::vector<RuntimeAgent::CommandHandler> kept;
QJsonArray restored;
QString notRestored;

RuntimeAgent::CommandEntry* entryIn(std::vector<RuntimeAgent::CommandEntry>& table, const char* name)
{
    for (RuntimeAgent::CommandEntry& entry : table) {
        if (entry.name == QLatin1String(name)) {
            return &entry;
        }
    }
    return nullptr;
}

void restore()
{
    QCoreApplication* application = QCoreApplication::instance();
    const QList<RuntimeAgent*> agents = application != nullptr
        ? application->findChildren<RuntimeAgent*>(Qt::FindDirectChildrenOnly)
        : QList<RuntimeAgent*>{};
    if (agents.size() != 1) {
        notRestored = QStringLiteral("the application object has %1 RuntimeAgent children, and this module "
                                     "restores the command table of exactly one")
                          .arg(agents.size());
        return;
    }
    RuntimeAgent* agent = agents.front();
    std::vector<RuntimeAgent::CommandEntry> fresh;
    std::swap(agent->m_commands, fresh);
    agent->registerCoreCommands();
    std::swap(agent->m_commands, fresh);
    kept.reserve(std::size(restoredCommands));
    for (const char* name : restoredCommands) {
        RuntimeAgent::CommandEntry* entry = entryIn(agent->m_commands, name);
        RuntimeAgent::CommandEntry* own = entryIn(fresh, name);
        if (entry == nullptr || own == nullptr || !own->handler) {
            restored.append(QJsonObject{{QStringLiteral("command"), QString::fromLatin1(name)},
                                        {QStringLiteral("restored"), false},
                                        {QStringLiteral("reason"), QStringLiteral("not a core command of this host")}});
            continue;
        }
        const bool wasHostsOwn = entry->handler && entry->handler.target_type() == own->handler.target_type();
        std::swap(entry->handler, own->handler);
        kept.push_back(std::move(own->handler));
        restored.append(QJsonObject{{QStringLiteral("command"), QString::fromLatin1(name)},
                                    {QStringLiteral("restored"), true},
                                    {QStringLiteral("heldTheHostsOwn"), wasHostsOwn}});
    }
}

// Runs when the host loads this module, inside snippet.load.
const bool restoredAtLoad = (restore(), true);

void run(const RuntimeAgentHost* host)
{
    const QJsonObject request = module_handover::request(host);
    if (module_handover::answerDescribe(host, request, descriptor, restoredAtLoad && notRestored.isEmpty())) {
        return;
    }
    QJsonObject result{{QStringLiteral("commands"), restored}};
    if (!notRestored.isEmpty()) {
        result.insert(QStringLiteral("notRestored"), notRestored);
    }
    module_handover::complete(host, result);
}

const RuntimeAgentSnippet descriptor{RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), descriptorName,
                                     &run, nullptr, "gui"};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init()
{
    return &descriptor;
}
