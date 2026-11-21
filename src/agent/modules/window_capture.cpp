// Captures a top-level window of the application the agent runs in, to an
// image file the caller names or as PNG bytes in the reply. It works on any
// Qt application and names none.
//
// A request picks the window by its object name, {"window": "<name>"}, among
// the top-level widgets and then the top-level windows; without a name it
// takes the active window, or else the largest visible top-level one.
// {"path": "<file>"} writes the image there, in the format the file's suffix
// names; {"bytes": true} answers it as base64 PNG under "png". Either way the
// reply names the window and gives its size in logical pixels, the image's
// size in device pixels and the device pixel ratio.
//
// A widget window is captured by painting it into a pixmap (QWidget::grab),
// which includes what OpenGL widgets render; a window with no widget is
// captured from the screen (QScreen::grabWindow). Both draw the window, so a
// capture runs on the GUI thread, and not while a widget is drawing: neither
// while a widget is in its paint event nor while an OpenGL widget's context
// is current with the widget's framebuffer bound, which is the state its own
// drawing and a call run inside it leave. Run it under the executor that runs
// on the GUI thread, executor=gui. Anything else is refused, with the reason.
//
// The module follows the agent's module conventions (module_handover.h): it
// answers {"describe": true} with its name, executor and whether it is
// installed, records its installed generation in the host's stash, and drops
// that record on release. It keeps no other state.
#include "agent/agent_abi.h"
#include "agent/module_handover.h"

#include <QApplication>
#include <QBuffer>
#include <QFileInfo>
#include <QGuiApplication>
#include <QImage>
#include <QJsonArray>
#include <QJsonObject>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QOpenGLWidget>
#include <QPixmap>
#include <QScreen>
#include <QThread>
#include <QWidget>
#include <QWindow>

namespace {

constexpr const char* name = "window capture";
bool installed = false;

// Why a capture must not run now, or an empty string.
QByteArray refusal()
{
    auto* app = QCoreApplication::instance();
    if (!app || QThread::currentThread() != app->thread())
        return "Use the GUI executor (executor=gui) to capture a window: windows are painted on the GUI thread";
    if (!qobject_cast<QApplication*>(app)) return {};
    QOpenGLContext* current = QOpenGLContext::currentContext();
    for (QWidget* widget : QApplication::allWidgets()) {
        bool drawing = widget->testAttribute(Qt::WA_WState_InPaintEvent);
        if (auto* gl = qobject_cast<QOpenGLWidget*>(widget); gl && current && current == gl->context()) {
            GLint bound = 0;
            current->functions()->glGetIntegerv(GL_FRAMEBUFFER_BINDING, &bound);
            drawing = drawing || GLuint(bound) == gl->defaultFramebufferObject();
        }
        if (drawing)
            return QByteArray("Use the GUI executor (executor=gui) to capture a window: \"") + widget->objectName().toUtf8()
                 + "\" is drawing, and a capture would draw it again";
    }
    return {};
}

struct Target { QWidget* widget = nullptr; QWindow* window = nullptr; QString name; };

// The windows a request can name, for the error that lists them.
QStringList names()
{
    QStringList all;
    if (qobject_cast<QApplication*>(QCoreApplication::instance()))
        for (QWidget* widget : QApplication::topLevelWidgets()) if (widget->isVisible() && !widget->objectName().isEmpty()) all << widget->objectName();
    for (QWindow* window : QGuiApplication::topLevelWindows())
        if (window->isVisible() && !window->objectName().isEmpty() && !all.contains(window->objectName())) all << window->objectName();
    return all;
}

Target find(const QString& wanted)
{
    const bool widgets = qobject_cast<QApplication*>(QCoreApplication::instance()) != nullptr;
    if (!wanted.isEmpty()) {
        if (widgets) for (QWidget* widget : QApplication::topLevelWidgets()) if (widget->objectName() == wanted) return {widget, nullptr, wanted};
        for (QWindow* window : QGuiApplication::topLevelWindows()) if (window->objectName() == wanted) return {nullptr, window, wanted};
        return {};
    }
    if (widgets) {
        if (QWidget* active = QApplication::activeWindow()) return {active, nullptr, active->objectName()};
        QWidget* largest = nullptr;
        for (QWidget* widget : QApplication::topLevelWidgets())
            if (widget->isVisible() && (!largest || widget->width() * widget->height() > largest->width() * largest->height())) largest = widget;
        if (largest) return {largest, nullptr, largest->objectName()};
    }
    QWindow* largest = nullptr;
    for (QWindow* window : QGuiApplication::topLevelWindows())
        if (window->isVisible() && (!largest || window->width() * window->height() > largest->width() * largest->height())) largest = window;
    if (largest) return {nullptr, largest, largest->objectName()};
    return {};
}

void run(const RuntimeAgentHost* host)
{
    if (!host || host->abi_version != RUNTIME_AGENT_ABI) return;
    const QJsonObject request = module_handover::request(host);
    if (module_handover::answerDescribe(host, request, name, "gui", installed)) return;
    if (const QByteArray reason = refusal(); !reason.isEmpty()) { host->fail(host->invocation_context, reason.constData()); return; }
    if (!installed) { module_handover::markInstalled(host, name); installed = true; }

    const QString path = request.value(QStringLiteral("path")).toString();
    if (path.isEmpty() && !request.value(QStringLiteral("bytes")).toBool()) {
        host->fail(host->invocation_context, "say where the image goes: \"path\" for a file, \"bytes\": true for PNG bytes in the reply");
        return;
    }
    const QString wanted = request.value(QStringLiteral("window")).toString();
    const Target target = find(wanted);
    if (!target.widget && !target.window) {
        const QByteArray which = wanted.isEmpty() ? QByteArray("no visible top-level window") : "no top-level window named \"" + wanted.toUtf8() + '"';
        host->fail(host->invocation_context, (which + "; windows: " + names().join(QStringLiteral(", ")).toUtf8()).constData());
        return;
    }
    QImage image;
    QSize size;
    if (target.widget) {
        image = target.widget->grab().toImage();
        size = target.widget->size();
    } else {
        QScreen* screen = target.window->screen();
        if (!screen) { host->fail(host->invocation_context, "the window is on no screen"); return; }
        image = screen->grabWindow(target.window->winId()).toImage();
        size = target.window->size();
    }
    if (image.isNull()) { host->fail(host->invocation_context, "the window painted nothing"); return; }

    QJsonObject reply{{QStringLiteral("window"), target.name},
                      {QStringLiteral("size"), QJsonArray{size.width(), size.height()}},
                      {QStringLiteral("pixels"), QJsonArray{image.width(), image.height()}},
                      {QStringLiteral("devicePixelRatio"), image.devicePixelRatio()}};
    if (!path.isEmpty()) {
        if (!image.save(path)) {
            host->fail(host->invocation_context, ("could not write " + path.toUtf8() + " as " + QFileInfo(path).suffix().toUtf8()).constData());
            return;
        }
        reply.insert(QStringLiteral("path"), QFileInfo(path).absoluteFilePath());
    }
    if (request.value(QStringLiteral("bytes")).toBool()) {
        QByteArray png;
        QBuffer buffer(&png);
        buffer.open(QIODevice::WriteOnly);
        image.save(&buffer, "PNG");
        reply.insert(QStringLiteral("png"), QString::fromLatin1(png.toBase64()));
    }
    module_handover::complete(host, reply);
}

void release(const RuntimeAgentHost* host)
{
    if (!host || host->abi_version != RUNTIME_AGENT_ABI) return;
    if (installed) module_handover::markReleased(host, name);
    installed = false;
    host->complete_json(host->invocation_context, "{\"removed\":true}");
}

const RuntimeAgentSnippet descriptor{RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), name, &run, &release};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init() { return &descriptor; }
