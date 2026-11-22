// Reads what qtra::drawingWidget() (include/agent/painting.h) answers at the
// moment of a call, together with the state it could be confused by: which
// OpenGL context is current, which framebuffers are bound, and Qt's marks of a
// paint in progress for every OpenGL widget in the application. It also puts
// right a context that code has left current on the GUI thread outside any
// drawing, and, for tests on private hosts, makes the cases the function has
// to tell apart. It names no application: it finds OpenGL widgets among
// QApplication::allWidgets() and the controller by the core's port.
//
// Requests:
//
//   {} or {"action": "status"}   reads only. The answer is one reading:
//     "guiThread", "drawingWidget" (the widget's object name, or its class when
//     it has none, or null), "current" (null when no context is current on the
//     calling thread, else the context and its surface as addresses, the
//     surface's class, the context's defaultFramebufferObject() and the bound
//     draw and read framebuffers), "openglWidgets" (for each OpenGL widget: its
//     name and class, whether it is visible, its context as an address and
//     whether that is the current one, its own framebuffers for the left and
//     right buffer, its context's defaultFramebufferObject(), whether Qt marks
//     its painting active (qtra::openGLPaintingActive) and whether it is in its
//     paint event) and "controller" (null without one, else the engine's
//     version and its answer to "ask refusal"). The controller is found with
//     Des::find(), which installs no engine. Widgets and the controller are read
//     only on the GUI thread.
//
//   {"action": "releaseCurrentContext"}   changes the GUI thread's current
//     context, and nothing else. When drawingWidget() names a widget it refuses
//     and changes nothing, saying which widget is drawing: a context current
//     there belongs to that drawing. Otherwise, when a context is current, it
//     releases it (doneCurrent()). It answers "released" and the "current"
//     reading before and after. It puts right a host whose code left a widget's
//     context current outside a paint (a forced frame through
//     grabFramebuffer()) while modules that still read the GL state to decide
//     whether a paint is in progress are loaded. Run it under gui.
//
//   For tests on private hosts only; a procedure on an application's host
//   sends none of these:
//   {"action": "window", "shown": bool}   shows or hides the top-level window
//     of every OpenGL widget of the application, so a test can stop its paints.
//   {"action": "forceFrame"}   draws an OpenGL widget of this module's own,
//     made hidden on first use, through grabFramebuffer() outside any paint, as
//     an application's forced frame does. Its paintGL() takes a reading, and
//     the answer is the readings "before", "inside" and "after". With
//     "keepContext": true the draw runs inside a qtra::CurrentContextScope
//     (include/agent/current_context.h). With "nested": true its paintGL() also
//     draws the widget again through grabFramebuffer() inside such a scope, as
//     a forced frame in a nested event loop inside a paint does, and takes the
//     reading "insideAfterNested" after the scope has ended. With "widget":
//     <name> it draws the application's OpenGL widget of that name instead,
//     which runs that widget's own paintGL(), and answers "before" and "after".
//   {"action": "painter"}   opens a QPainter on that widget outside paintGL()
//     and answers the readings "open" and "ended".
//   The release deletes that widget.
//   {"action": "controller", "verb": ..., "arguments": {...}}   sends one call
//     to the controller's port (qtra::Des::find()) and answers its reply under
//     "answer". Run under render, the call arrives inside the cube's paint, as
//     a render module's call to the controller does; the application modules
//     and the controller's endpoint declare gui, so the host refuses them that
//     executor.
//
// It declares no executor in its descriptor, so the host runs it under
// whichever one a request names: it has to
// be run under gui and under render to read the state in both, and it builds no
// widget for the requests above that an application's host is sent, and reads
// only, apart from releaseCurrentContext.

#include "agent/address_text.h"
#include "agent/agent_abi.h"
#include "agent/current_context.h"
#include "agent/discrete_events.h"
#include "agent/module_handover.h"
#include "agent/painting.h"

#include <QApplication>
#include <QImage>
#include <QJsonArray>
#include <QJsonObject>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QOpenGLWidget>
#include <QPainter>
#include <QPointer>
#include <QSurface>
#include <QThread>

#include <functional>

namespace {

constexpr const char* name = "drawing state probe";

QJsonValue widgetName(const QWidget* widget)
{
    if (!widget) return QJsonValue();
    return widget->objectName().isEmpty() ? QString::fromLatin1(widget->metaObject()->className()) : widget->objectName();
}

QJsonValue address(const void* pointer)
{
    return pointer ? QJsonValue(runtime_agent::addressText(pointer)) : QJsonValue();
}

bool onGuiThread()
{
    auto* app = QCoreApplication::instance();
    return app && QThread::currentThread() == app->thread();
}

// The context current on the calling thread, or null.
QJsonValue currentReading()
{
    QOpenGLContext* current = QOpenGLContext::currentContext();
    if (!current) return QJsonValue();
    QSurface* surface = current->surface();
    GLint draw = -1, read = -1;
    current->functions()->glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
    current->functions()->glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
    return QJsonObject{{QStringLiteral("context"), address(current)},
                       {QStringLiteral("surface"), address(surface)},
                       {QStringLiteral("surfaceClass"), !surface ? QJsonValue()
                                                        : surface->surfaceClass() == QSurface::Window ? QJsonValue(QStringLiteral("window"))
                                                                                                       : QJsonValue(QStringLiteral("offscreen"))},
                       {QStringLiteral("defaultFramebuffer"), qint64(current->defaultFramebufferObject())},
                       {QStringLiteral("drawFramebuffer"), draw},
                       {QStringLiteral("readFramebuffer"), read}};
}

QJsonObject widgetReading(const QOpenGLWidget* widget)
{
    const QOpenGLContext* context = widget->context();
    return {{QStringLiteral("name"), widgetName(widget)},
            {QStringLiteral("class"), QString::fromLatin1(widget->metaObject()->className())},
            {QStringLiteral("visible"), widget->isVisible()},
            {QStringLiteral("context"), address(context)},
            {QStringLiteral("contextCurrent"), context && QOpenGLContext::currentContext() == context},
            {QStringLiteral("framebuffer"), qint64(widget->defaultFramebufferObject(QOpenGLWidget::LeftBuffer))},
            {QStringLiteral("rightFramebuffer"), qint64(widget->defaultFramebufferObject(QOpenGLWidget::RightBuffer))},
            {QStringLiteral("contextDefaultFramebuffer"), context ? QJsonValue(qint64(context->defaultFramebufferObject())) : QJsonValue()},
            {QStringLiteral("paintingActive"), qtra::openGLPaintingActive(widget)},
            {QStringLiteral("inPaintEvent"), widget->testAttribute(Qt::WA_WState_InPaintEvent)}};
}

QJsonObject reading()
{
    const bool gui = onGuiThread();
    QJsonObject answer{{QStringLiteral("guiThread"), gui}, {QStringLiteral("current"), currentReading()}};
    if (!gui || !qobject_cast<QApplication*>(QCoreApplication::instance())) return answer;
    answer.insert(QStringLiteral("drawingWidget"), widgetName(qtra::drawingWidget()));
    QJsonArray widgets;
    for (QWidget* widget : QApplication::allWidgets())
        if (auto* gl = qobject_cast<QOpenGLWidget*>(widget)) widgets.append(widgetReading(gl));
    answer.insert(QStringLiteral("openglWidgets"), widgets);
    if (qtra::Des* port = qtra::Des::find()) {
        const QJsonObject asked = port->call(QStringLiteral("ask"), {{QStringLiteral("what"), QStringLiteral("refusal")}});
        answer.insert(QStringLiteral("controller"), QJsonObject{{QStringLiteral("engineVersion"), port->engineVersion()},
                                                                {QStringLiteral("refusal"), asked.value(QStringLiteral("value"))}});
    } else {
        answer.insert(QStringLiteral("controller"), QJsonValue());
    }
    return answer;
}

// The OpenGL widget the test requests draw: hidden, never shown, so only this
// module draws it, and its paintGL() runs what the request put in `inside`.
class ProbeWidget final : public QOpenGLWidget {
public:
    ProbeWidget() { setObjectName(QStringLiteral("drawingProbeWidget")); resize(16, 16); }
    std::function<void()> inside;

protected:
    void paintGL() override
    {
        QOpenGLContext::currentContext()->functions()->glClear(GL_COLOR_BUFFER_BIT);
        if (inside) inside();
    }
};
QPointer<ProbeWidget> probeWidget;

ProbeWidget* ownWidget()
{
    if (!probeWidget) probeWidget = new ProbeWidget;
    return probeWidget.data();
}

// Why a request that changes widgets or the current context must not run now,
// or an empty string.
QByteArray refusal(const char* what)
{
    if (!onGuiThread()) return QByteArray(what) + " runs on the GUI thread; run it under gui";
    if (!qobject_cast<QApplication*>(QCoreApplication::instance())) return QByteArray(what) + " needs a widget application";
    if (const QWidget* drawing = qtra::drawingWidget())
        return QByteArray(what) + " is refused inside a drawing: \"" + widgetName(drawing).toString().toUtf8()
             + "\" is drawing, and nothing was changed";
    return {};
}

QJsonObject releaseCurrentContext()
{
    const QJsonValue before = currentReading();
    QOpenGLContext* current = QOpenGLContext::currentContext();
    if (current) current->doneCurrent();
    return {{QStringLiteral("released"), current != nullptr}, {QStringLiteral("before"), before},
            {QStringLiteral("after"), currentReading()}};
}

QJsonObject showWindows(bool shown)
{
    QJsonArray windows;
    for (QWidget* widget : QApplication::allWidgets()) {
        auto* gl = qobject_cast<QOpenGLWidget*>(widget);
        if (!gl || gl == probeWidget.data()) continue;
        QWidget* window = gl->window();
        if (windows.contains(widgetName(window))) continue;
        window->setVisible(shown);
        windows.append(widgetName(window));
    }
    return {{QStringLiteral("windows"), windows}, {QStringLiteral("shown"), shown}};
}

QOpenGLWidget* applicationWidget(const QString& wanted)
{
    for (QWidget* widget : QApplication::allWidgets()) {
        auto* gl = qobject_cast<QOpenGLWidget*>(widget);
        if (gl && gl != probeWidget.data() && widgetName(gl).toString() == wanted) return gl;
    }
    return nullptr;
}

QJsonObject forceFrame(const QJsonObject& request, QByteArray& error)
{
    const QString wanted = request.value(QStringLiteral("widget")).toString();
    QOpenGLWidget* target = wanted.isEmpty() ? ownWidget() : applicationWidget(wanted);
    if (!target) { error = "no OpenGL widget named \"" + wanted.toUtf8() + '"'; return {}; }
    const bool keep = request.value(QStringLiteral("keepContext")).toBool();
    QJsonObject answer{{QStringLiteral("before"), reading()}};
    if (target == probeWidget.data()) {
        const bool nested = request.value(QStringLiteral("nested")).toBool();
        probeWidget->inside = [&answer, nested] {
            answer.insert(QStringLiteral("inside"), reading());
            if (!nested) return;
            {
                const qtra::CurrentContextScope keepCurrent;
                (void)probeWidget->grabFramebuffer();
            }
            answer.insert(QStringLiteral("insideAfterNested"), reading());
        };
    }
    QImage image;
    if (keep) {
        const qtra::CurrentContextScope keepCurrent;
        image = target->grabFramebuffer();
    } else {
        image = target->grabFramebuffer();
    }
    if (probeWidget) probeWidget->inside = nullptr;
    answer.insert(QStringLiteral("after"), reading());
    answer.insert(QStringLiteral("drawn"), !image.isNull());
    return answer;
}

QJsonObject painter()
{
    ProbeWidget* widget = ownWidget();
    // A painter draws into the widget's framebuffer, which its first frame makes.
    if (!widget->context()) (void)widget->grabFramebuffer();
    QJsonObject answer;
    {
        QPainter painter(widget);
        painter.fillRect(widget->rect(), Qt::black);
        answer.insert(QStringLiteral("open"), reading());
    }
    answer.insert(QStringLiteral("ended"), reading());
    return answer;
}

void run(const RuntimeAgentHost* host)
{
    if (!host || host->abi_version != RUNTIME_AGENT_ABI) return;
    const QJsonObject request = module_handover::request(host);
    const QString action = request.value(QStringLiteral("action")).toString(QStringLiteral("status"));
    if (action == QStringLiteral("status")) {
        // The reading, with the executor the host says this invocation runs
        // under (invocation_executor).
        QJsonObject answer = reading();
        const char* executor = module_handover::invocationExecutor(host);
        answer.insert(QStringLiteral("invocationExecutor"),
                      executor != nullptr ? QJsonValue(QString::fromUtf8(executor)) : QJsonValue());
        module_handover::complete(host, answer);
        return;
    }

    const QByteArray why = refusal(action.toUtf8().constData());
    if (action == QStringLiteral("releaseCurrentContext")) {
        if (!why.isEmpty()) { host->fail(host->invocation_context, why.constData()); return; }
        module_handover::complete(host, releaseCurrentContext());
        return;
    }
    if (action == QStringLiteral("controller")) {
        qtra::Des* port = qtra::Des::find();
        if (!port) { host->fail(host->invocation_context, "the application has no controller port"); return; }
        const QJsonObject answer = port->call(request.value(QStringLiteral("verb")).toString(),
                                              request.value(QStringLiteral("arguments")).toObject());
        module_handover::complete(host, QJsonObject{{QStringLiteral("answer"), answer}});
        return;
    }
    if (action == QStringLiteral("window") || action == QStringLiteral("forceFrame") || action == QStringLiteral("painter")) {
        if (!why.isEmpty()) { host->fail(host->invocation_context, why.constData()); return; }
        QByteArray error;
        const QJsonObject answer = action == QStringLiteral("window") ? showWindows(request.value(QStringLiteral("shown")).toBool(true))
                                 : action == QStringLiteral("forceFrame")  ? forceFrame(request, error)
                                                                          : painter();
        if (!error.isEmpty()) { host->fail(host->invocation_context, error.constData()); return; }
        module_handover::complete(host, answer);
        return;
    }
    host->fail(host->invocation_context,
               ("unknown action \"" + action.toUtf8()
                + "\"; actions: status, releaseCurrentContext, and for tests on private hosts window, forceFrame, painter, controller").constData());
}

void release(const RuntimeAgentHost* host)
{
    if (!host || host->abi_version != RUNTIME_AGENT_ABI) return;
    if (probeWidget) {
        if (const QByteArray why = refusal("deleting the probe's own widget"); !why.isEmpty()) {
            host->fail(host->invocation_context, why.constData()); return;
        }
        delete probeWidget.data();
    }
    host->complete_json(host->invocation_context, "{\"released\":true}");
}

const RuntimeAgentSnippet descriptor{
    RUNTIME_AGENT_ABI,
    sizeof(RuntimeAgentSnippet),
    name,
    &run,
    &release,
    nullptr,
};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init()
{
    return &descriptor;
}
