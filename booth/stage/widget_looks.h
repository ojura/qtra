#pragma once

// How the stage, its desk and the dance change what a widget shows besides
// what it paints, how strongly they draw it, how they stack their widgets,
// and when a text field's caret blinks. Each helper skips redundant writes,
// and carets blink in their owner's frame step: a widget that Qt restyles, refills,
// restacks or blinks repaints, and a repaint made outside the scene's frame
// step makes the window composite apart from the cube's frames
// (sceneDepth.window.offFrame names the events before such a pass).
// booth/tests/test_widget_looks.py checks that the modules write these
// nowhere else, that a widget's opacity has one writer, and that every
// editable text field blinks through FrameCarets.

#include <QAbstractEventDispatcher>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEvent>
#include <QGraphicsOpacityEffect>
#include <QGuiApplication>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QStyleHints>
#include <QTimerEvent>
#include <QVariant>
#include <QVariantMap>
#include <QWidget>

#include <algorithm>
#include <chrono>
#include <optional>
#include <utility>
#include <vector>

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

// A widget's opacity is the product of its shares, each kept under the name
// of the rule that sets it: a wait whose words are coming in (presentWait),
// an act's cover over a control (the stage's applyControlCover), a panel's or
// a text's own fade. Qt draws a widget through at most one graphics effect,
// so a rule that wrote the widget's opacity effect itself would overwrite the
// other rules' shares: a wait that had come in fully switched the effect off,
// and the playback status line was drawn in full over the matrix act's board
// instead of at the cover's share. showOpacity is the one writer of that
// effect. It sets one share, keeps the shares beside the widget
// (opacitySharesProperty), and writes the effect only when the product
// changes; at a product of 1 the effect is off and Qt draws the widget
// directly. It returns the product.
inline constexpr const char* opacitySharesProperty = "boothOpacityShares";
inline double opacityShare(const QWidget* widget, const QString& share, double absent = 1)
{
    return widget ? widget->property(opacitySharesProperty).toMap().value(share, absent).toDouble() : absent;
}
inline double opacityOf(const QWidget* widget)
{
    double product = 1;
    if (widget)
        for (const auto& value : widget->property(opacitySharesProperty).toMap()) product *= value.toDouble();
    return product;
}
inline double drawnOpacity(const QWidget* widget)
{
    const auto* effect = qobject_cast<QGraphicsOpacityEffect*>(widget->graphicsEffect());
    return effect && effect->isEnabled() ? effect->opacity() : 1;
}
inline double showOpacity(QWidget* widget, const QString& share, double value)
{
    if (!widget) return 1;
    value = std::clamp(value, 0.0, 1.0);
    QVariantMap shares = widget->property(opacitySharesProperty).toMap();
    if (!shares.contains(share) || shares.value(share).toDouble() != value) {
        shares.insert(share, value);
        widget->setProperty(opacitySharesProperty, shares);
    }
    const double product = opacityOf(widget);
    auto* effect = qobject_cast<QGraphicsOpacityEffect*>(widget->graphicsEffect());
    if (product >= 1) {
        if (effect && effect->isEnabled()) effect->setEnabled(false);
        return product;
    }
    if (!effect) {
        effect = new QGraphicsOpacityEffect(widget);
        effect->setOpacity(product);
        widget->setGraphicsEffect(effect);
        return product;
    }
    if (effect->opacity() != product) effect->setOpacity(product);
    if (!effect->isEnabled()) effect->setEnabled(true);
    return product;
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

// The carets of a set of text fields blink on the scene's frame clock. Qt
// blinks a focused field's caret on a timer of the field's input control (a
// QWidgetLineControl or QWidgetTextControl, the field's child), every half of
// QStyleHints::cursorFlashTime(), and each blink repaints the caret's
// rectangle in a window pass of its own between two cube frames. A caret
// width of 0 hides the caret but repaints the same rectangle on every blink.
// FrameCarets holds each blink of a field given to add() and hands it to the
// control in its owner's frame step (step()), so Qt toggles its caret and
// repaints the caret's rectangle inside the cube's frame. Qt still decides
// how the caret looks, where it stands, when it shows steadily (while the
// guest types) and when its blink is due; only the repaint moves, to the
// frame step that follows, at most one frame later. The flash time itself
// (QStyleHints) is the whole application's, and is left alone.
//
// A blink is held only while the owner steps: when no step has come for a
// whole flash time, the control blinks on its own timer again, and status()
// counts those blinks as unheld, so a field whose owner stops stepping keeps
// a blinking caret and shows in status.
class FrameCarets final : public QObject {
public:
    explicit FrameCarets(QObject* owner) : QObject(owner) {}
    // Makes a field's caret blink on the frame clock, and returns the field.
    template <class Field>
    Field* add(Field* field)
    {
        if (!field) return field;
        for (QObject* child : field->children())
            if (child->inherits("QInputControl")) { child->installEventFilter(this); fields_.push_back({field, child}); }
        return field;
    }
    // The owner's frame step: hands each held blink to its control.
    void step()
    {
        stepped_.start();
        for (auto& field : fields_) {
            if (!field.held) continue;
            const Qt::TimerId id = *std::exchange(field.held, std::nullopt);
            if (!field.control || !isBlink(field.control, id)) continue;   // the control stopped or restarted its timer
            QTimerEvent blink(id);
            handing_ = true;
            QCoreApplication::sendEvent(field.control, &blink);
            handing_ = false;
            ++field.blinks;
        }
    }
    // Each field: its blinks handed over in a frame step, those it blinked on
    // its own timer because no step came, whether a blink waits for the next
    // step, and the field's box in its window.
    QJsonObject status() const
    {
        QJsonArray fields;
        for (const auto& field : fields_) {
            if (!field.widget) continue;
            const QRect box(field.widget->mapTo(field.widget->window(), QPoint()), field.widget->size());
            fields.append(QJsonObject{{QStringLiteral("name"), field.widget->objectName()},
                                      {QStringLiteral("control"), field.control ? QString::fromLatin1(field.control->metaObject()->className()) : QString()},
                                      {QStringLiteral("focus"), field.widget->hasFocus()}, {QStringLiteral("blinks"), qint64(field.blinks)},
                                      {QStringLiteral("unheld"), qint64(field.unheld)}, {QStringLiteral("held"), field.held.has_value()},
                                      {QStringLiteral("box"), QJsonArray{box.x(), box.y(), box.width(), box.height()}}});
        }
        return {{QStringLiteral("fields"), fields}, {QStringLiteral("stepAgeMs"), stepped_.isValid() ? stepped_.elapsed() : -1},
                {QStringLiteral("flashMs"), QGuiApplication::styleHints()->cursorFlashTime()}};
    }

protected:
    bool eventFilter(QObject* watched, QEvent* event) override
    {
        if (event->type() != QEvent::Timer || handing_) return false;
        const Qt::TimerId id = static_cast<QTimerEvent*>(event)->id();
        if (!isBlink(watched, id)) return false;
        for (auto& field : fields_) {
            if (field.control != watched) continue;
            if (!stepped_.isValid() || stepped_.elapsed() > QGuiApplication::styleHints()->cursorFlashTime()) { ++field.unheld; return false; }
            field.held = id;
            return true;
        }
        return false;
    }

private:
    // Qt runs a control's blink on a timer of half the flash time; its other
    // timers (a triple click's, a password's echo) pass untouched.
    static bool isBlink(QObject* control, Qt::TimerId id)
    {
        const int flash = QGuiApplication::styleHints()->cursorFlashTime();
        auto* dispatcher = QAbstractEventDispatcher::instance(control->thread());
        if (!dispatcher || flash < 2) return false;
        for (const auto& timer : dispatcher->timersForObject(control))
            if (timer.timerId == id) return timer.interval == std::chrono::milliseconds(flash / 2);
        return false;
    }
    struct Field { QPointer<QWidget> widget; QPointer<QObject> control; std::optional<Qt::TimerId> held; quint64 blinks = 0, unheld = 0; };
    std::vector<Field> fields_;
    QElapsedTimer stepped_;
    bool handing_ = false;
};

} // namespace booth
