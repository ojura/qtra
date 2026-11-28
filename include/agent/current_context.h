#pragma once

// Puts back the OpenGL context that was current on the calling thread, on the
// surface it was current on, when the scope ends. Create one around code that
// draws an OpenGL widget outside its paint, such as
// QOpenGLWidget::grabFramebuffer(), or QWidget::grab() of a window that
// contains an OpenGL widget (grab() draws that widget through its
// grabFramebuffer()). grabFramebuffer() makes the widget's context current and
// returns with it current and the widget's framebuffer bound, whatever was
// current before, so code that runs later on the thread finds a context that
// it did not make current.
//
// When the scope ends:
//  - if the context that was current is current again on the same surface,
//    the scope leaves it current. A scope made inside paintGL() therefore
//    leaves the widget's context current for the rest of paintGL();
//  - otherwise, if a context was current, the scope makes that context current
//    on that surface again;
//  - otherwise it releases the context that is current at that time.
// Releasing the context at the end of every scope would be wrong: a forced
// draw can run in a nested event loop, such as a dialog's, that a callback
// starts inside paintGL(). grabFramebuffer() then skips the render because a
// paint is in progress, and releasing the context would take it away from the
// paint that is still running.
//
// When the earlier context, or the surface it was current on, was destroyed
// while the scope lasted, the scope releases the context that is current at
// its end. The scope watches the surface through a QPointer<QObject>. A
// QWindow or a QOffscreenSurface is a QObject and is watched; any other
// surface is not watched and is assumed to still exist.
//
// The header depends only on Qt Gui, so the host, a module and a test can all
// include it. Create and destroy a scope on the same thread: it records and
// restores that thread's current context.
#include <QObject>
#include <QOpenGLContext>
#include <QPointer>
#include <QSurface>

namespace qtra {

class CurrentContextScope {
public:
    CurrentContextScope()
        : context_(QOpenGLContext::currentContext()), surface_(context_ ? context_->surface() : nullptr),
          surfaceObject_(surface_ ? dynamic_cast<QObject*>(surface_) : nullptr), surfaceWatched_(surfaceObject_ != nullptr)
    {
    }
    ~CurrentContextScope() { restore(); }
    CurrentContextScope(const CurrentContextScope&) = delete;
    CurrentContextScope& operator=(const CurrentContextScope&) = delete;

private:
    void restore()
    {
        QOpenGLContext* now = QOpenGLContext::currentContext();
        const bool earlier = context_ && surface_ && (!surfaceWatched_ || surfaceObject_);
        if (earlier && now == context_.data() && now->surface() == surface_) return;
        if (earlier) {
            context_->makeCurrent(surface_);
            return;
        }
        if (now) now->doneCurrent();
    }

    QPointer<QOpenGLContext> context_;
    QSurface* surface_;
    QPointer<QObject> surfaceObject_;
    bool surfaceWatched_;
};

} // namespace qtra
