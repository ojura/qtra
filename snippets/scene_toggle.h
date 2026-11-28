#pragma once

// Adds a checkable entry to the running application's Cube menu, so a scene
// snippet can be switched on and off from the GUI as well as through the
// agent's socket.
//
// The application does not know about these snippets, and it must not depend
// on them: they are separate shared objects, and a run of the application may
// not load them at all. The snippet therefore creates the entry itself once it
// is in the process. The host does not unload a loaded snippet, because the
// entry's handler is code inside the snippet's module.
//
// The action becomes an ordinary member of the application's object tree, so
// object.tree lists it and action.trigger triggers it like any other action.

#include <QAction>
#include <QKeySequence>
#include <QMainWindow>
#include <QMenu>
#include <QMenuBar>
#include <QOpenGLContext>
#include <QOpenGLWidget>
#include <QString>
#include <QWidget>

#include <functional>
#include <utility>

namespace scene_toggle {

// Returns whether GL work for the widget can be done here and now, that is,
// whether the widget's own context is current on this thread. The context is
// current inside the widget's paintGL(), and also after code outside a paint
// has made it current and left it so. grabFramebuffer() does that unless the
// caller makes the earlier context current again (qtra::CurrentContextScope,
// include/agent/current_context.h). The function does not tell whether a
// paint is in progress; qtra::drawingWidget() (include/agent/painting.h)
// reports that.
//
// Checking only that some context is current is not enough to act on:
// opening a menu can leave an unrelated context current on the GUI thread,
// and objects created there do not exist in the context that draws. The
// result is an empty scene and, once per frame, a GL_INVALID_OPERATION from
// glBindVertexArray for a vertex array name not generated in the drawing
// context.
inline bool ownContextIsCurrent(const QOpenGLWidget* widget)
{
    QOpenGLContext* current = QOpenGLContext::currentContext();
    return current != nullptr && current == widget->context();
}

inline QMenu* findMenu(QMainWindow* window, const QString& title)
{
    for (QAction* entry : window->menuBar()->actions()) {
        if (entry->menu() != nullptr && entry->menu()->title() == title) {
            return entry->menu();
        }
    }
    return nullptr;
}

// Returns nullptr when there is no main window, when there is no Cube menu to
// add to, and when an entry of this name exists and is checked (see below).
//
// When an entry of this name already exists, a previous generation of the
// same snippet created it. Reloading a snippet needs a new file path, so the
// new code arrives as a separate module with its own static state, and the old
// module stays loaded. Connecting the existing entry to the new handler hands
// the entry over, so the menu switches the generation that is actually
// installed. An entry left connected to the old module would show that
// module's empty state in its checkbox, and clicking it would not change
// anything on the screen.
//
// This assumes that the previous generation was released before the new one
// runs, as `agentctl.py reload` does. Loading a second copy over a live one is
// a different case, and the snippets that overwrite the widget's vertices
// refuse it.
inline QAction* install(QWidget* widget,
                        const QString& objectName,
                        const QString& text,
                        const QString& shortcut,
                        std::function<void(bool)> onToggled)
{
    auto* window = qobject_cast<QMainWindow*>(widget->window());
    if (window == nullptr) {
        return nullptr;
    }
    if (QAction* existing = window->findChild<QAction*>(objectName)) {
        // A checked entry belongs to a generation that has its scene
        // installed. Handing the entry to a caller that has not installed
        // anything yet would take it from that generation for good: the
        // caller may then refuse to install, as a vertex replacement does when
        // its region of the vertex buffer is already claimed, and its sync
        // would leave the entry unchecked and connected to a module without an
        // installed scene. The installed generation could then not be reached
        // from the menu.
        //
        // The entry is therefore handed over only while it is unchecked. A
        // caller that gets nullptr here reports menuToggle false and is
        // controlled through the socket. Once the previous generation releases
        // its scene and unchecks the entry, the next call takes the entry
        // over.
        if (existing->isChecked()) {
            return nullptr;
        }
        QObject::disconnect(existing, &QAction::toggled, nullptr, nullptr);
        QObject::connect(existing, &QAction::toggled, window, std::move(onToggled));
        return existing;
    }
    QMenu* menu = findMenu(window, QStringLiteral("&Cube"));
    if (menu == nullptr) {
        return nullptr;
    }

    // Everything added at run time goes below one separator, so the menu
    // separates the application's own entries from those added by snippets.
    const QString separatorName = QStringLiteral("actionSceneSeparator");
    if (window->findChild<QAction*>(separatorName) == nullptr) {
        menu->addSeparator()->setObjectName(separatorName);
    }

    auto* action = new QAction(text, window);
    action->setObjectName(objectName);
    action->setCheckable(true);
    if (!shortcut.isEmpty()) {
        action->setShortcut(QKeySequence(shortcut));
    }
    QObject::connect(action, &QAction::toggled, window, std::move(onToggled));
    menu->addAction(action);
    return action;
}

} // namespace scene_toggle
