#pragma once

// Whether the calling code runs inside a widget's drawing, for code that must
// not draw a window again from there: capturing it, or building and deleting
// widgets. It needs Qt Widgets and Qt OpenGL Widgets, so a module that uses it
// links both. Call it on the GUI thread, where widgets draw.
//
// It reads the marks Qt itself keeps while a widget draws, and no GL state:
//
//  - A widget is drawing while it is in its paint event: Qt sets
//    Qt::WA_WState_InPaintEvent on it for the length of the event.
//  - An OpenGL widget (QOpenGLWidget) is also drawing while its context's
//    defaultFramebufferObject() is one of the widget's own framebuffers. Qt's
//    reference for QOpenGLContext::defaultFramebufferObject() says that widgets
//    which render through framebuffer objects, QOpenGLWidget among them,
//    override what the context returns while their painting is active, so that
//    code binding the "default" framebuffer binds the widget's. In Qt 6.9.3 the
//    function QOpenGLWidget renders with, which both its paint event and
//    grabFramebuffer() call, stores the widget's framebuffer there just before
//    it calls paintGL() and 0 just after paintGL() returns; a QPainter opened on
//    the widget outside paintGL() stores it until the painter ends. When no
//    widget has stored one, the context answers the platform's default for its
//    surface, which is 0 on most platforms and never one of the widget's own
//    framebuffers. A stereo widget paints its right buffer with that buffer's
//    framebuffer stored, so both target buffers are compared.
//
// So the answer holds on every driver, because it is Qt's own bookkeeping; it is
// true inside paintGL() whether a paint event or a frame forced through
// grabFramebuffer() called it; and it is false as soon as paintGL() has
// returned, whatever context is left current and whatever framebuffer is left
// bound. grabFramebuffer() returns with the widget's context current and the
// widget's framebuffer bound, so a rule that read the current context and the
// bound framebuffer took every later call on the GUI thread for a call inside
// the drawing, until something else was made current.
//
// What it does not see:
//  - Drawing with GL by other means than QOpenGLWidget. A QOpenGLWindow is not
//    a widget, has no paint-event attribute and is not looked at. Reading it
//    would take a mark of its painting: the same comparison against
//    QOpenGLWindow::defaultFramebufferObject() if Qt stores its framebuffer in
//    the context while it paints (not read here), or else a flag the window
//    sets around its own paintGL().
//  - A callback that releases the widget's context inside paintGL()
//    (doneCurrent()). The context then answers 0 until it is current again, so
//    a call in that interval is seen as drawing only when a paint event is in
//    progress.
#include <QApplication>
#include <QOpenGLContext>
#include <QOpenGLWidget>
#include <QWidget>

namespace qtra {

// Whether Qt marks the OpenGL widget's painting as active: its context's
// defaultFramebufferObject() is one of the widget's own framebuffers.
inline bool openGLPaintingActive(const QOpenGLWidget* widget)
{
    const QOpenGLContext* context = widget->context();
    if (!context) return false;
    const GLuint marked = context->defaultFramebufferObject();
    return marked != 0
        && (marked == widget->defaultFramebufferObject(QOpenGLWidget::LeftBuffer)
            || marked == widget->defaultFramebufferObject(QOpenGLWidget::RightBuffer));
}

// The widget that is drawing while this runs, or null when none is. Call it
// on the GUI thread.
inline QWidget* drawingWidget()
{
    if (!qobject_cast<QApplication*>(QCoreApplication::instance())) return nullptr;
    for (QWidget* widget : QApplication::allWidgets()) {
        if (widget->testAttribute(Qt::WA_WState_InPaintEvent)) return widget;
        auto* gl = qobject_cast<QOpenGLWidget*>(widget);
        if (gl && openGLPaintingActive(gl)) return widget;
    }
    return nullptr;
}

} // namespace qtra
