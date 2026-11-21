// How each module was let in, in module.list, for a host whose module record
// does not hold it.
//
// A host built before the module check writes a module's module.list entry in
// ModuleRegistry::describe without admittedBy, interfaceHeadersCompared and
// acceptedHeaders. The check the patch-service module installs there
// (patch_bind_bridge.cpp) writes each module's verdict into the host's stash
// (src/agent/module_admission.h). This module binds a replacement of describe
// through patch_bind: it calls the original and adds the three fields from the
// stash entry for the entry's handle. It reads nothing of the host's module
// record, only the JSON the original returns; an entry without a handle,
// without a stash entry, or whose stash entry was decided for another file
// than the entry's path (module_admission.h, notFor) is returned as the host
// wrote it. Where the host's own entries already report admission, it installs
// nothing.
//
// describe is called on the agent's thread (module.list, the patch status),
// where this module's install runs too, so a call never reaches the
// replacement between the replacement being selected and its original being
// filled in, which a host built before the general patch_bind does only after
// selecting.
//
// Requests:
//   {} installs, binding with flags 0, so the host's coverage rule decides;
//   {"acceptIncompleteCoverage": true} binds a target whose coverage the build
//   did not record, which is the operator's decision. The flag is handed over
//   to the next generation.
//   {"action": "status"} reports, with withoutVerdict: every loaded module that
//   module.list lists without the fields, by id, handle and path, with the
//   reason (no entry, an entry that holds no verdict, one written without a
//   path, one decided for another file, or the report not installed) and the
//   entry's writer when another module than the check wrote it, and with
//   verdictsWrittenByAnother: the modules whose fields come from an entry
//   another module wrote (id, handle, path, writerId, writerName), read at the
//   request from describe's output and the stash. The counts of entries
//   answered with and without a verdict leave out the entries status reads
//   itself.
// release takes the binding out again; the gateway at describe stays, selecting
// the original, until the patch service's release with removeGateways puts the
// function's own bytes back.

#include "agent/agent_abi.h"
#include "agent/host_symbols.h"
#include "agent/module_admission.h"
#include "agent/module_handover.h"

#include <QByteArray>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include <dlfcn.h>

namespace {

constexpr const char* descriptorName = "admission report";
// Defined below; run answers describe from it.
extern const RuntimeAgentSnippet descriptor;

constexpr const char* describeSymbol = runtime_agent::host_symbols::registryDescribe;
constexpr const char* registrySymbol = runtime_agent::host_symbols::registryInstance;
constexpr const char* listSymbol = runtime_agent::host_symbols::registryList;

// ModuleRegistry::describe(const LoadedModule&), static: the entry is returned
// through the hidden pointer, as for any function returning a QJsonObject.
using Describe = QJsonObject (*)(const void* module);
using Registry = void* (*)();
using List = QJsonArray (*)(const void* registry);

RuntimeAgentPatchBinding binding{};
bool installed = false;
bool acceptIncomplete = false;
std::atomic<long long> withVerdict{0};
std::atomic<long long> withoutVerdict{0};
// False while status reads module.list itself, so the counts are of the
// entries others asked for.
bool counting = true;
// A copy of the host struct from the install, for the stash reads the
// replacement makes outside an invocation (agent_abi.h allows that copy).
RuntimeAgentHost stashHost{};

// The verdict the stash holds for the module a module.list entry describes,
// read through host; an empty answer when it applies, otherwise why there is
// none for that module.
QString verdictFor(const RuntimeAgentHost& host, const QJsonObject& entry,
                   runtime_agent::ModuleAdmission& admission)
{
    const QString handle = entry.value(QStringLiteral("handle")).toString();
    if (handle.isEmpty()) {
        return QStringLiteral("module.list gives this module no handle, which its admission entry is keyed by");
    }
    QString decidedFor;
    using runtime_agent::module_admission::EntryRead;
    switch (runtime_agent::module_admission::readEntry(host, handle, admission, decidedFor)) {
    case EntryRead::absent:
        return QStringLiteral("the stash holds no admission entry for handle %1: no check that writes entries "
                              "decided this module's load (it was let in while none was installed, or by a "
                              "generation of the patch-service module that keeps its verdicts only in its own "
                              "status), and no later install wrote one")
            .arg(handle);
    case EntryRead::notAVerdict:
        return QStringLiteral("the admission entry for handle %1 holds no verdict this module reads").arg(handle);
    case EntryRead::read:
        break;
    }
    return runtime_agent::module_admission::notFor(handle, decidedFor,
                                                   entry.value(QStringLiteral("path")).toString());
}

QJsonObject reported(const void* module)
{
    QJsonObject entry = reinterpret_cast<Describe>(binding.original)(module);
    runtime_agent::ModuleAdmission admission;
    const bool added = !runtime_agent::module_admission::reported(entry)
        && verdictFor(stashHost, entry, admission).isEmpty();
    if (added) {
        runtime_agent::module_admission::insert(entry, admission);
    }
    if (counting) {
        (added ? withVerdict : withoutVerdict).fetch_add(1, std::memory_order_relaxed);
    }
    return entry;
}

// Whether the host's own entries report admission, from its list as the host
// writes it.
bool hostReportsItself()
{
    auto registry = reinterpret_cast<Registry>(::dlsym(RTLD_DEFAULT, registrySymbol));
    auto list = reinterpret_cast<List>(::dlsym(RTLD_DEFAULT, listSymbol));
    if (registry == nullptr || list == nullptr) {
        return false;
    }
    const QJsonArray modules = list(registry());
    return std::any_of(modules.begin(), modules.end(), [](const QJsonValue& module) {
        return runtime_agent::module_admission::reported(module.toObject());
    });
}

// What status reads of the loaded modules, now, through host, from describe's
// output and the stash, with one stash_list for the writers of every entry:
// the modules module.list lists without the fields, with the reason for each
// (withoutVerdict), and the modules whose fields come from an entry another
// module than the check wrote (verdictsWrittenByAnother): such an entry is
// for the module's own path, so describe's replacement uses it, and only the
// stash's record of its writer shows it.
QJsonObject verdictListing(const RuntimeAgentHost& host)
{
    QJsonArray without;
    QJsonArray byAnother;
    auto registry = reinterpret_cast<Registry>(::dlsym(RTLD_DEFAULT, registrySymbol));
    auto list = reinterpret_cast<List>(::dlsym(RTLD_DEFAULT, listSymbol));
    if (registry != nullptr && list != nullptr) {
        counting = false;
        const QJsonArray modules = list(registry());
        counting = true;
        const auto writers = runtime_agent::module_admission::entryWriters(host);
        const QString check = QString::fromLatin1(runtime_agent::module_admission::checkModuleName);
        for (const QJsonValue& value : modules) {
            const QJsonObject entry = value.toObject();
            const QString handle = entry.value(QStringLiteral("handle")).toString();
            const auto writer = handle.isEmpty()
                ? writers.constEnd()
                : writers.constFind(runtime_agent::module_admission::stashKey(check, handle));
            const bool anotherWrote = writer != writers.constEnd() && writer->moduleName != check;
            const QJsonObject module{{QStringLiteral("id"), entry.value(QStringLiteral("id"))},
                                     {QStringLiteral("handle"), entry.value(QStringLiteral("handle"))},
                                     {QStringLiteral("path"), entry.value(QStringLiteral("path"))}};
            if (runtime_agent::module_admission::reported(entry)) {
                if (anotherWrote) {
                    QJsonObject listed = module;
                    listed.insert(QStringLiteral("writerId"), writer->moduleId);
                    listed.insert(QStringLiteral("writerName"), writer->moduleName);
                    byAnother.append(listed);
                }
                continue;
            }
            runtime_agent::ModuleAdmission admission;
            QString reason = verdictFor(host, entry, admission);
            if (reason.isEmpty()) {
                reason = QStringLiteral("this module's admission entry applies, and the report is not installed, "
                                        "so module.list does not show it");
            }
            if (anotherWrote) {
                reason += QStringLiteral(". The entry under that handle was written by module %1 (%2), not by the "
                                         "patch-service module, so its check cannot replace it")
                              .arg(writer->moduleId, writer->moduleName);
            }
            QJsonObject listed = module;
            listed.insert(QStringLiteral("reason"), reason);
            without.append(listed);
        }
    }
    return {{QStringLiteral("withoutVerdict"), without}, {QStringLiteral("verdictsWrittenByAnother"), byAnother}};
}

QJsonObject status(const RuntimeAgentHost& host)
{
    QJsonObject result = verdictListing(host);
    result.insert(QStringLiteral("installed"), installed);
    result.insert(QStringLiteral("bindingId"), QString::number(binding.id));
    result.insert(QStringLiteral("acceptIncompleteCoverage"), acceptIncomplete);
    result.insert(QStringLiteral("entriesWithVerdict"), withVerdict.load());
    result.insert(QStringLiteral("entriesWithoutVerdict"), withoutVerdict.load());
    return result;
}

void handOver(const RuntimeAgentHost* host)
{
    const QByteArray bytes = QJsonDocument(QJsonObject{{QStringLiteral("acceptIncompleteCoverage"),
                                                        acceptIncomplete}})
                                 .toJson(QJsonDocument::Compact);
    host->stash_put(host->agent_context, module_handover::key(descriptorName, "handover").constData(),
                    bytes.constData(), bytes.size(), 1);
}

void run(const RuntimeAgentHost* host)
{
    QJsonObject request = module_handover::request(host);
    if (module_handover::answerDescribe(host, request, descriptor, installed)) {
        return;
    }
    if (request.value(QStringLiteral("action")).toString() == QStringLiteral("status")) {
        module_handover::complete(host, status(*host));
        return;
    }
    if (installed) {
        module_handover::complete(host, status(*host));
        return;
    }
    if (hostReportsItself()) {
        QJsonObject result = status(*host);
        result.insert(QStringLiteral("note"), QStringLiteral("this host reports admission in module.list "
                                                              "itself, so nothing was installed"));
        module_handover::complete(host, result);
        return;
    }
    request = module_handover::withHandover(module_handover::handed(host, descriptorName), request);
    void* target = ::dlsym(RTLD_DEFAULT, describeSymbol);
    if (target == nullptr) {
        host->fail(host->invocation_context, "this host has no ModuleRegistry::describe with the parameters "
                                             "this module was written for");
        return;
    }
    stashHost = RuntimeAgentHost{};
    std::memcpy(&stashHost, host, std::min<std::size_t>(host->struct_size, sizeof stashHost));
    stashHost.invocation_context = nullptr;
    acceptIncomplete = request.value(QStringLiteral("acceptIncompleteCoverage")).toBool(false);
    const std::int32_t code =
        host->patch_bind(host->agent_context, target, reinterpret_cast<void*>(&reported),
                         acceptIncomplete ? RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE : 0U, &binding);
    if (code != RUNTIME_AGENT_PATCH_OK) {
        host->fail(host->invocation_context,
                   QStringLiteral("patch_bind refused ModuleRegistry::describe with code %1; the host's "
                                  "patch.bindRefused event says why. When the build recorded no coverage "
                                  "for describe, run this module with {\"acceptIncompleteCoverage\": true} "
                                  "once you have checked that nothing else calls a copy of it")
                       .arg(code)
                       .toUtf8()
                       .constData());
        return;
    }
    installed = true;
    handOver(host);
    module_handover::markInstalled(host, descriptorName);
    module_handover::complete(host, status(*host));
}

void release(const RuntimeAgentHost* host)
{
    if (installed) {
        const std::int32_t code = host->patch_unbind(host->agent_context, binding.id);
        if (code != RUNTIME_AGENT_PATCH_OK) {
            host->fail(host->invocation_context,
                       QStringLiteral("patch_unbind refused binding %1 with code %2")
                           .arg(binding.id)
                           .arg(code)
                           .toUtf8()
                           .constData());
            return;
        }
        installed = false;
        handOver(host);
        module_handover::markReleased(host, descriptorName);
    }
    module_handover::complete(host, status(*host));
}

const RuntimeAgentSnippet descriptor{RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), descriptorName,
                                     &run, &release, "gui"};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init()
{
    return &descriptor;
}
