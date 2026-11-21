#pragma once

// Whether the calling code runs inside a widget's drawing, for code that must
// not draw a window again from there: capturing it, or building and deleting
// widgets. It needs Qt Widgets and Qt OpenGL Widgets, so a module that uses it
// links both.
//
// A widget is drawing while it is in its paint event, and an OpenGL widget
// also while its own context is current with its own framebuffer bound: the
// state its paintGL() runs in, and the state a call that an application runs
// inside that drawing finds. A current context alone does not tell, since an
// application leaves some context current between paints; the framebuffer
// binding does. On one host this held for every call run inside the drawing
// and for none run outside it; how often it holds across an application's
// executors, timers and queued calls has not been measured yet.
#include <QApplication>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QOpenGLWidget>
#include <QWidget>

namespace qtra {

// The widget that is drawing while this runs, or null when none is. Call it
// on the GUI thread.
inline QWidget* drawingWidget()
{
    if (!qobject_cast<QApplication*>(QCoreApplication::instance())) return nullptr;
    QOpenGLContext* current = QOpenGLContext::currentContext();
    for (QWidget* widget : QApplication::allWidgets()) {
        if (widget->testAttribute(Qt::WA_WState_InPaintEvent)) return widget;
        auto* gl = qobject_cast<QOpenGLWidget*>(widget);
        if (!gl || !current || current != gl->context()) continue;
        GLint bound = 0;
        current->functions()->glGetIntegerv(GL_FRAMEBUFFER_BINDING, &bound);
        if (GLuint(bound) == gl->defaultFramebufferObject()) return widget;
    }
    return nullptr;
}

} // namespace qtra
