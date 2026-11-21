// Puts back the OpenGL context that was current before the cube draws a frame
// outside its paint, in a host whose cube does not do so itself.
//
// The cube draws outside a paint in two places, both through
// QOpenGLWidget::grabFramebuffer(): the watchdog that drains queued render work
// when no paint arrives (CubeWidget::drainRenderQueueIfStalled) and the capture
// command (cube.capture, CubeWidget::captureFramebuffer). grabFramebuffer()
// returns with the cube's context current and its framebuffer bound. A cube
// built from 6a90eef on puts back the earlier context itself
// (src/cube_widget.cpp, qtra::CurrentContextScope in
// include/agent/current_context.h); a cube built before it leaves the cube's
// context current until the window is drawn again. Code on the GUI thread then
// finds a context it did not make current: the scene toggles
// (snippets/scene_toggle.h) do their GL work at once instead of queueing it,
// and a guard built before d145696 reads it as a paint in progress.
//
// This module binds a replacement of each of the two functions through
// patch_bind. The replacement calls the original inside a CurrentContextScope,
// so the context that was current before is current again afterwards (or none,
// when none was), by the rule that header states. In a cube that already does
// this the scope finds its context current and changes nothing.
//
// Both functions run on the GUI thread (the watchdog's timer, and the protocol
// handler of cube.capture on the agent's thread, which is the GUI thread), and
// this module's install runs there too, under gui. So a call never reaches a
// replacement between its selection and its original being filled in, which a
// host built before the general patch_bind does only after selecting.
//
// Requests:
//   {} installs, binding with flags 0, so the host's coverage rule decides;
//   {"acceptIncompleteCoverage": true} binds targets whose coverage the build
//   did not record, which is the operator's decision. The flag is handed over
//   to the next generation.
//   {"action": "status"} reports the bindings and, per function, the calls that
//   went through the replacement, how many of them returned with another
//   context current than before, how many the scope put back, and the last
//   call's three readings: before, after the original, after the scope (each
//   "cube", "other" or null).
// release takes the bindings out again; the gateways stay, selecting the
// originals, until the patch service's release with removeGateways puts the
// functions' own bytes back.

#include "agent/agent_abi.h"
#include "agent/current_context.h"
#include "agent/module_handover.h"

#include <QApplication>
#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QOpenGLContext>
#include <QOpenGLWidget>
#include <QString>
#include <QWidget>

#include <cstdint>

#include <dlfcn.h>

namespace {

constexpr const char* descriptorName = "cube forced frame context";
// Defined below; run answers describe from it.
extern const RuntimeAgentSnippet descriptor;

// The cube's object name, which status uses to tell its context from others.
constexpr const char* cubeName = "cubeView";

// void CubeWidget::drainRenderQueueIfStalled()
constexpr const char* drainSymbol = "_ZN10CubeWidget25drainRenderQueueIfStalledEv";
// bool CubeWidget::captureFramebuffer(const QString& path, QString* error)
constexpr const char* captureSymbol = "_ZN10CubeWidget18captureFramebufferERK7QStringPS0_";

using Drain = void (*)(void* cube);
using Capture = bool (*)(void* cube, const QString* path, QString* error);

// What one function's replacement saw. All of it is read and written on the
// GUI thread.
struct Seen {
    const char* name;
    RuntimeAgentPatchBinding binding{};
    long long calls = 0;
    long long leftAnother = 0;
    long long putBack = 0;
    QOpenGLContext* before = nullptr;
    QOpenGLContext* afterOriginal = nullptr;
    QOpenGLContext* afterScope = nullptr;
};

Seen drain{"drainRenderQueueIfStalled"};
Seen capture{"captureFramebuffer"};
bool installed = false;
bool acceptIncomplete = false;

// Runs call, the original, inside a scope, and records what was current.
template <typename Call>
auto throughScope(Seen& seen, Call call)
{
    ++seen.calls;
    seen.before = QOpenGLContext::currentContext();
    struct Record {
        Seen& seen;
        ~Record()
        {
            seen.afterScope = QOpenGLContext::currentContext();
            if (seen.afterOriginal != seen.before) {
                ++seen.leftAnother;
                if (seen.afterScope == seen.before) {
                    ++seen.putBack;
                }
            }
        }
    } record{seen};
    qtra::CurrentContextScope scope;
    struct After {
        Seen& seen;
        ~After() { seen.afterOriginal = QOpenGLContext::currentContext(); }
    } after{seen};
    return call();
}

void drainReplacement(void* cube)
{
    throughScope(drain, [cube] { reinterpret_cast<Drain>(drain.binding.original)(cube); });
}

bool captureReplacement(void* cube, const QString* path, QString* error)
{
    return throughScope(capture,
                        [=] { return reinterpret_cast<Capture>(capture.binding.original)(cube, path, error); });
}

QOpenGLContext* cubeContext()
{
    for (QWidget* widget : QApplication::allWidgets()) {
        if (widget->objectName() == QLatin1String(cubeName)) {
            if (auto* gl = qobject_cast<QOpenGLWidget*>(widget)) {
                return gl->context();
            }
        }
    }
    return nullptr;
}

QJsonValue named(QOpenGLContext* context, QOpenGLContext* cube)
{
    if (context == nullptr) {
        return QJsonValue::Null;
    }
    return context == cube ? QStringLiteral("cube") : QStringLiteral("other");
}

QJsonObject seenJson(const Seen& seen, QOpenGLContext* cube)
{
    return {{QStringLiteral("bindingId"), QString::number(seen.binding.id)},
            {QStringLiteral("calls"), seen.calls},
            {QStringLiteral("leftAnotherContext"), seen.leftAnother},
            {QStringLiteral("putBack"), seen.putBack},
            {QStringLiteral("last"),
             seen.calls == 0 ? QJsonValue(QJsonValue::Null)
                             : QJsonValue(QJsonObject{{QStringLiteral("before"), named(seen.before, cube)},
                                                      {QStringLiteral("afterOriginal"), named(seen.afterOriginal, cube)},
                                                      {QStringLiteral("afterScope"), named(seen.afterScope, cube)}})}};
}

QJsonObject status()
{
    QOpenGLContext* cube = cubeContext();
    return {{QStringLiteral("installed"), installed},
            {QStringLiteral("acceptIncompleteCoverage"), acceptIncomplete},
            {QStringLiteral("cubeContextCurrent"), cube != nullptr && QOpenGLContext::currentContext() == cube},
            {QStringLiteral("drain"), seenJson(drain, cube)},
            {QStringLiteral("capture"), seenJson(capture, cube)}};
}

void handOver(const RuntimeAgentHost* host)
{
    const QByteArray bytes = QJsonDocument(QJsonObject{{QStringLiteral("acceptIncompleteCoverage"),
                                                        acceptIncomplete}})
                                 .toJson(QJsonDocument::Compact);
    host->stash_put(host->agent_context, module_handover::key(descriptorName, "handover").constData(),
                    bytes.constData(), bytes.size(), 1);
}

// Binds one replacement; on a refusal it fails the invocation with the reason
// and returns false.
bool bind(const RuntimeAgentHost* host, const char* symbol, void* replacement, Seen& seen)
{
    void* target = ::dlsym(RTLD_DEFAULT, symbol);
    if (target == nullptr) {
        host->fail(host->invocation_context,
                   QStringLiteral("this host has no CubeWidget::%1 with the parameters this module was written for")
                       .arg(QLatin1String(seen.name))
                       .toUtf8()
                       .constData());
        return false;
    }
    const std::int32_t code = host->patch_bind(host->agent_context, target, replacement,
                                               acceptIncomplete ? RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE : 0U,
                                               &seen.binding);
    if (code != RUNTIME_AGENT_PATCH_OK) {
        host->fail(host->invocation_context,
                   QStringLiteral("patch_bind refused CubeWidget::%1 with code %2; the host's patch.bindRefused "
                                  "event says why. When the build recorded no coverage for it, run this module "
                                  "with {\"acceptIncompleteCoverage\": true} once you have checked that every "
                                  "call reaches its entry")
                       .arg(QLatin1String(seen.name))
                       .arg(code)
                       .toUtf8()
                       .constData());
        return false;
    }
    return true;
}

bool unbind(const RuntimeAgentHost* host, Seen& seen)
{
    if (seen.binding.id == 0) {
        return true;
    }
    const std::int32_t code = host->patch_unbind(host->agent_context, seen.binding.id);
    if (code != RUNTIME_AGENT_PATCH_OK) {
        host->fail(host->invocation_context,
                   QStringLiteral("patch_unbind refused binding %1 (CubeWidget::%2) with code %3")
                       .arg(seen.binding.id)
                       .arg(QLatin1String(seen.name))
                       .arg(code)
                       .toUtf8()
                       .constData());
        return false;
    }
    seen.binding = RuntimeAgentPatchBinding{};
    return true;
}

void run(const RuntimeAgentHost* host)
{
    QJsonObject request = module_handover::request(host);
    if (module_handover::answerDescribe(host, request, descriptor, installed)) {
        return;
    }
    if (request.value(QStringLiteral("action")).toString() == QStringLiteral("status") || installed) {
        module_handover::complete(host, status());
        return;
    }
    request = module_handover::withHandover(module_handover::handed(host, descriptorName), request);
    acceptIncomplete = request.value(QStringLiteral("acceptIncompleteCoverage")).toBool(false);
    if (!bind(host, drainSymbol, reinterpret_cast<void*>(&drainReplacement), drain)) {
        return;
    }
    if (!bind(host, captureSymbol, reinterpret_cast<void*>(&captureReplacement), capture)) {
        unbind(host, drain);
        return;
    }
    installed = true;
    handOver(host);
    module_handover::markInstalled(host, descriptorName);
    module_handover::complete(host, status());
}

void release(const RuntimeAgentHost* host)
{
    if (installed) {
        if (!unbind(host, capture) || !unbind(host, drain)) {
            return;
        }
        installed = false;
        handOver(host);
        module_handover::markReleased(host, descriptorName);
    }
    module_handover::complete(host, status());
}

const RuntimeAgentSnippet descriptor{RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), descriptorName,
                                     &run, &release, "gui"};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init()
{
    return &descriptor;
}
