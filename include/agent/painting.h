#pragma once

// Tells whether the calling code runs inside a widget's drawing, for code that
// must not draw a window again from there: capturing a window, or building
// and deleting widgets. It needs Qt Widgets and Qt OpenGL Widgets, so a
// module that uses it links both. Call it on the GUI thread, because widgets
// draw there.
//
// It reads the marks kept by Qt itself while a widget draws, and it does not
// read GL state:
//
//  - A widget is drawing while it is in its paint event: Qt sets
//    Qt::WA_WState_InPaintEvent on it for the length of the event.
//  - An OpenGL widget (QOpenGLWidget) is also drawing while its context's
//    defaultFramebufferObject() is one of the widget's own framebuffers. Qt's
//    reference for QOpenGLContext::defaultFramebufferObject() says that widgets
//    which render through framebuffer objects, QOpenGLWidget among them,
//    override the value returned by the context while their painting is
//    active, so that code binding the "default" framebuffer binds the
//    widget's. In Qt 6.12.1, the paint event of QOpenGLWidget and its
//    grabFramebuffer() both render through one internal function. That
//    function stores the widget's framebuffer in the context just before it
//    calls paintGL(), and 0 just after paintGL() returns; a QPainter opened on
//    the widget outside paintGL() stores it until the painter ends. Outside
//    those intervals, the context returns the platform's default for its
//    surface. That default is 0 on most platforms, and it is not one of
//    the widget's own framebuffers. A stereo widget paints its right buffer
//    with that buffer's framebuffer stored, so both target buffers are
//    compared. A widget used as a scroll area's viewport is the one
//    exception in grabFramebuffer(): Qt sends it a paint event, the scroll
//    area paints it with a QPainter, and the QPainter stores the
//    framebuffer as above.
//
// The answer therefore does not depend on the driver, because it comes from
// Qt's own bookkeeping. It is true inside paintGL() whether a paint event or a
// frame forced through grabFramebuffer() called it, and it is false as soon
// as paintGL() has returned, whichever context is left current and whichever
// framebuffer is left bound. grabFramebuffer() returns with the widget's
// context current and the widget's framebuffer bound, so a rule that read the
// current context and the bound framebuffer would take every later call on
// the GUI thread for a call inside the drawing, until another context was
// made current.
//
// It does not detect these cases:
//  - Drawing with GL by other means than QOpenGLWidget. A QOpenGLWindow is
//    not a widget, so Qt::WA_WState_InPaintEvent does not apply to it, and
//    this header does not look at it. Detecting its drawing would need a mark of its painting:
//    the same comparison against QOpenGLWindow::defaultFramebufferObject(),
//    if Qt stores the window's framebuffer in the context while it paints, or
//    else a flag set by the window around its own paintGL().
//  - A callback that releases the widget's context inside paintGL()
//    (doneCurrent()). The context then returns 0 until it is current again,
//    so a call in that interval is seen as drawing only when a paint event is
//    in progress.
#include <QApplication>
#include <QOpenGLContext>
#include <QOpenGLWidget>
#include <QWidget>

namespace qtra {

// Returns whether Qt marks the OpenGL widget's painting as active, that is,
// whether its context's defaultFramebufferObject() is one of the widget's own
// framebuffers.
inline bool openGLPaintingActive(const QOpenGLWidget* widget)
{
    const QOpenGLContext* context = widget->context();
    if (!context) return false;
    const GLuint marked = context->defaultFramebufferObject();
    return marked != 0
        && (marked == widget->defaultFramebufferObject(QOpenGLWidget::LeftBuffer)
            || marked == widget->defaultFramebufferObject(QOpenGLWidget::RightBuffer));
}

// Returns the widget that is drawing while this function runs, or null when
// the call is not inside a widget's drawing. Call it on the GUI thread.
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
