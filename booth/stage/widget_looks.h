#pragma once

// How the stage, its desk and the dance change what a widget shows besides
// what it paints, and how they stack their widgets. Each change is made only
// when it changes something: a widget that Qt restyles, refills or restacks
// repaints, and a repaint made outside the scene's frame step makes the
// window composite apart from the cube's frames
// (sceneDepth.window.offFrame names the events before such a pass).
// booth/tests/test_widget_looks.py checks that the modules write these
// nowhere else.

#include <QHash>
#include <QList>
#include <QObject>
#include <QString>
#include <QVariant>
#include <QWidget>

#include <optional>

namespace booth {

// A widget's (or an action's) style sheet, text, plain text, HTML and
// tooltip. showLook writes each one given, and only when it differs from what
// the widget holds; a field the type does not have, such as a dock's text, is
// not written. It returns whether it wrote any. Qt's setStyleSheet restyles a
// widget on every call, an equal sheet included: the widget repaints and the
// layout it is in runs again, and in a later turn of the event loop so does
// the main window's, which repaints the main window's own area. setPlainText
// and setHtml replace the whole document and lay it out again. toHtml()
// returns Qt's own rendering of a document, not the HTML it was given, so
// showLook keeps the HTML it last wrote to a widget beside it, in the
// widget's lookHtmlProperty, and compares with that; a widget written so is
// emptied through showLook too ({.html = QString()}), which keeps the two
// in step.
inline constexpr const char* lookHtmlProperty = "boothLookHtml";
struct Look { std::optional<QString> sheet, text, plainText, html, tip; };

template <class Shown>
bool showLook(const Shown& shown, const Look& look)
{
    if (!shown) return false;
    bool wrote = false;
    if constexpr (requires { shown->styleSheet() != QString(); shown->setStyleSheet(QString()); })
        if (look.sheet && shown->styleSheet() != *look.sheet) { shown->setStyleSheet(*look.sheet); wrote = true; }
    if constexpr (requires { shown->text() != QString(); shown->setText(QString()); })
        if (look.text && shown->text() != *look.text) { shown->setText(*look.text); wrote = true; }
    if constexpr (requires { shown->toPlainText() != QString(); shown->setPlainText(QString()); })
        if (look.plainText && shown->toPlainText() != *look.plainText) { shown->setPlainText(*look.plainText); wrote = true; }
    if constexpr (requires { shown->setHtml(QString()); })
        if (look.html && shown->property(lookHtmlProperty).toString() != *look.html) {
            shown->setHtml(*look.html); shown->setProperty(lookHtmlProperty, *look.html); wrote = true;
        }
    if (look.tip && shown->toolTip() != *look.tip) { shown->setToolTip(*look.tip); wrote = true; }
    return wrote;
}

// Puts widgets on top of their parent's other widgets, the last given
// topmost, and changes nothing when they already stand so. QWidget::raise
// moves a widget whenever any child of its parent, a timer or a layout
// included, comes after it, and a raise that moves a widget repaints its
// region and what lies under it; raising a row of controls one by one moves
// every one of them each time. A null entry, and a widget without a parent
// widget, is skipped: a window is raised by the window system.
inline void raiseInOrder(const QList<QWidget*>& widgets)
{
    QHash<QWidget*, QList<QWidget*>> wanted;   // per parent, bottom to top
    for (auto* widget : widgets) if (widget && widget->parentWidget()) wanted[widget->parentWidget()].append(widget);
    const auto standing = [](QWidget* parent, const QList<QWidget*>& order) {
        QList<QWidget*> stack;   // the parent's own widgets, bottom to top
        for (auto* child : parent->children())
            if (child->isWidgetType() && !static_cast<QWidget*>(child)->isWindow()) stack.append(static_cast<QWidget*>(child));
        return stack.size() >= order.size() && stack.mid(stack.size() - order.size()) == order;
    };
    for (auto i = wanted.cbegin(); i != wanted.cend(); ++i) {
        if (standing(i.key(), i.value())) continue;
        for (auto* widget : i.value()) widget->raise();
    }
}

} // namespace booth
