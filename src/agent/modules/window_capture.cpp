// Captures a top-level window of the agent's application, either to an image
// file at a path given by the caller or as PNG bytes in the reply. It works
// with any Qt application and does not refer to a particular one.
//
// A request selects the window by its object name, {"window": "<name>"},
// first among the top-level widgets and then among the top-level windows.
// Without a name, the module takes the active window, or else the largest
// visible top-level window. {"path": "<file>"} writes the image to that file,
// in the format given by the file's suffix; {"bytes": true} returns it as
// base64 PNG under "png". Either way, the reply contains the window's object
// name, its size in logical pixels, the image's size in device pixels and the
// device pixel ratio.
//
// A widget window is captured by painting it into a pixmap (QWidget::grab),
// and the pixmap includes the output of the window's OpenGL widgets. A window
// without a widget is captured from the screen (QScreen::grabWindow). Both
// ways draw the window, so a capture runs on the GUI thread (the module
// declares the gui executor in its descriptor), and it is refused, with the
// reason, while a widget is drawing (qtra::drawingWidget, painting.h).
//
// QWidget::grab() draws each OpenGL widget in the window through the widget's
// grabFramebuffer(): in Qt 6.12.1, QWidgetPrivate::drawWidget asks a widget
// that renders to a texture for its framebuffer's image and paints that image.
// grabFramebuffer() runs the widget's paintGL() outside any paint event (a
// widget used as a scroll area's viewport gets a paint event instead) and
// returns with the widget's context current. The capture puts back the
// context that was current before (qtra::CurrentContextScope,
// current_context.h).
//
// The module follows the agent's module conventions (module_handover.h): it
// records its installed generation in the host's stash, and drops that record
// on release. That record and the `installed` flag are its only state.
#include "agent/agent_abi.h"
#include "agent/current_context.h"
#include "agent/module_handover.h"
#include "agent/painting.h"

#include <QApplication>
#include <QBuffer>
#include <QFileInfo>
#include <QGuiApplication>
#include <QImage>
#include <QJsonArray>
#include <QJsonObject>
#include <QPixmap>
#include <QScreen>
#include <QThread>
#include <QWidget>
#include <QWindow>

namespace {

constexpr const char* name = "window capture";
bool installed = false;

// Returns the reason why a capture must not run now, or an empty string. The
// host runs the module on the GUI thread, from the event loop. A widget is
// drawing at that point only when a paint runs an event loop of its own, and a
// capture would then draw that widget again inside its paint.
QByteArray refusal()
{
    if (QWidget* drawing = qtra::drawingWidget())
        return QByteArray("\"") + drawing->objectName().toUtf8() + "\" is drawing, and a capture would draw it again";
    return {};
}

struct Target { QWidget* widget = nullptr; QWindow* window = nullptr; QString name; };

// The object names of the visible top-level widgets and windows, for the error
// that lists them when the requested window is not found.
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
        const QByteArray which = wanted.isEmpty() ? QByteArray("there is no visible top-level window") : "there is no top-level window named \"" + wanted.toUtf8() + '"';
        host->fail(host->invocation_context, (which + "; windows: " + names().join(QStringLiteral(", ")).toUtf8()).constData());
        return;
    }
    QImage image;
    QSize size;
    if (target.widget) {
        {
            const qtra::CurrentContextScope keepCurrent;
            image = target.widget->grab().toImage();
        }
        size = target.widget->size();
    } else {
        QScreen* screen = target.window->screen();
        if (!screen) { host->fail(host->invocation_context, "the window is not on a screen"); return; }
        image = screen->grabWindow(target.window->winId()).toImage();
        size = target.window->size();
    }
    if (image.isNull()) { host->fail(host->invocation_context, "the captured image of the window is empty"); return; }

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

const RuntimeAgentSnippet descriptor{RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), name, &run, &release,
                                     "gui"};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init() { return &descriptor; }
