#pragma once

// Puts back the OpenGL context that was current on the calling thread, on the
// surface it was current on, when the scope ends. Make one around code that
// draws an OpenGL widget outside its paint: QOpenGLWidget::grabFramebuffer(),
// or QWidget::grab() of a window that contains an OpenGL widget, which draws
// that widget through its grabFramebuffer(). grabFramebuffer() makes the
// widget's context current and returns with it current and the widget's
// framebuffer bound, whatever was current before; code that runs later on the
// thread then finds a context it did not make current.
//
// When the scope ends:
//  - if the context that was current is current again on the same surface, it
//    does nothing. A scope made inside paintGL() therefore leaves the widget's
//    context current for the rest of paintGL();
//  - otherwise, if a context was current, it makes that context current on that
//    surface again;
//  - otherwise it releases the context that is current then.
// It does not simply release the context afterwards: a forced draw can run in
// a nested event loop that a callback runs inside paintGL() (a dialog's, say).
// grabFramebuffer() then skips the render because a paint is in progress, and
// releasing the context would take it away from the paint that is still
// running.
//
// When the earlier context, or the surface it was current on, has been
// destroyed while the scope lasted, there is nothing to put back, and it
// releases the context that is current then. A surface that is not a QObject
// (neither a QWindow nor a QOffscreenSurface) cannot be watched this way and is
// taken to still exist.
//
// Qt Gui only, so the host, a module or a test includes it alike. Use it on the
// thread whose current context it records.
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
