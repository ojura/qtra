#pragma once

#include "agent/presented_input.h"
#include "agent/wayland_presentation.h"

#include <QEvent>
#include <QHash>
#include <QJsonObject>
#include <QKeyEvent>
#include <QMap>
#include <QMouseEvent>
#include <QPointer>
#include <QPushButton>
#include <QTimer>

#include <cstdint>
#include <functional>
#include <optional>
#include <utility>

// A PlaybackIntent is the action offered by the button's label (pause or
// resume, with the track's uid and the device). A press acts on the intent of
// the label shown at the press, even when the latest playback state differs.
// Qt still decides whether a gesture activates the button.
struct PlaybackIntent {
    bool paused;
    QString uid, device;
    bool operator==(const PlaybackIntent&) const = default;
};

class PlaybackIntentButton final : public QPushButton {
public:
    using QPushButton::QPushButton;
    void present(std::optional<PlaybackIntent> intent) { presented_ = std::move(intent); }
    const std::optional<PlaybackIntent>& intent() const { return activating_ ? pressed_ : presented_; }
    QString presentation() const
    {
#ifdef QTRA_WAYLAND_PRESENTATION
        if (tracking_) return confirmed_ ? QStringLiteral("wayland-confirmed") : QStringLiteral("wayland-pending");
#endif
        return QStringLiteral("widget");
    }
    QJsonObject presentationCounters() const
    {
#ifdef QTRA_WAYLAND_PRESENTATION
        return {{QStringLiteral("paints"), qint64(paints_)}, {QStringLiteral("compositions"), qint64(compositions_)},
                {QStringLiteral("attempts"), qint64(attempts_)}, {QStringLiteral("requests"), qint64(requests_)},
                {QStringLiteral("receipts"), qint64(receipts_)}, {QStringLiteral("discards"), qint64(discards_)}};
#else
        return {};
#endif
    }
    QString confirmedIntent() const
    {
#ifdef QTRA_WAYLAND_PRESENTATION
        if (tracking_) {
            const auto latest = history_.at(qtra::WaylandPresentation::nowMs());
            if (latest.outcome == qtra::PresentedInput::Outcome::resolved)
                if (const auto intent = intents_.value(latest.intent))
                    return intent->paused ? QStringLiteral("pause") : QStringLiteral("resume");
        }
#endif
        return {};
    }
    using Action = std::function<void(std::optional<PlaybackIntent>)>;
    void activate(Action action)
    {
#ifdef QTRA_WAYLAND_PRESENTATION
        if (tracking_ && pointerActivation_) {
            if (!pressAt_) return;
            const auto id = ++clickId_;
            clicks_.insert(id, PendingClick{pressAt_, std::move(action)});
            // A click whose press time has not resolved to a presented frame
            // after 250 ms is removed, because the label shown at the press is
            // then unknown; the click does not fall back to a toggle.
            QTimer::singleShot(250, this, [this, id] { clicks_.remove(id); });
            resolveClicks();
            return;
        }
#endif
        action(intent());
    }
#ifdef QTRA_WAYLAND_PRESENTATION
    void trackPresentation() { tracking_ = true; }
    void submitPresentation(qtra::WaylandPresentation& reporter, QWindow* window)
    {
        ++compositions_;
        if (!tracking_ || !paintedId_ || submittedId_ == paintedId_) return;
        const auto intentId = paintedId_, frameId = ++frameId_;
        const auto now = qtra::WaylandPresentation::nowMs();
        if (!now) return;
        ++attempts_;
        if (!reporter.submit(window, [self = QPointer<PlaybackIntentButton>(this), frameId, intentId](std::uint64_t at, bool shown) {
                if (!self) return;
                if (shown) { ++self->receipts_; self->history_.presented(frameId, at); self->confirmed_ = true; }
                else {
                    ++self->discards_;
                    self->history_.discarded(frameId);
                    if (self->submittedId_ == intentId) self->submittedId_ = 0;
                }
                self->resolveClicks();
            })) return;
        ++requests_;
        history_.submitted(frameId, now, intentId);
        submittedId_ = intentId;
    }
#endif
protected:
#ifdef QTRA_WAYLAND_PRESENTATION
    void paintEvent(QPaintEvent* event) override
    {
        QPushButton::paintEvent(event);
        ++paints_;
        if (tracking_ && (!paintedId_ || painted_ != presented_)) {
            painted_ = presented_;
            intents_.insert(++paintedId_, painted_);
            if (paintedId_ > 128) intents_.remove(paintedId_ - 128);
        }
    }
#endif
    void mousePressEvent(QMouseEvent* event) override
    {
        if (event->button() == Qt::LeftButton) {
            const bool inside = hitButton(event->position().toPoint());
            pressed_ = inside ? presented_ : std::nullopt;
#ifdef QTRA_WAYLAND_PRESENTATION
            // Wayland input timestamps are 32-bit milliseconds and wrap
            // around, while the presentation receipt uses the compositor's
            // monotonic clock. The press time is therefore rebuilt from the
            // event's 32-bit age, and only presses less than 10 seconds old
            // are accepted.
            const auto now = qtra::WaylandPresentation::nowMs();
            const auto age = std::uint32_t(now) - std::uint32_t(event->timestamp());
            pressAt_ = inside && now >= age && age < 10000 ? now - age : 0;
#endif
        }
        QPushButton::mousePressEvent(event);
    }
    void mouseReleaseEvent(QMouseEvent* event) override
    {
        if (event->button() != Qt::LeftButton) { QPushButton::mouseReleaseEvent(event); return; }
        activating_ = true;
#ifdef QTRA_WAYLAND_PRESENTATION
        pointerActivation_ = true;
#endif
        QPushButton::mouseReleaseEvent(event);
#ifdef QTRA_WAYLAND_PRESENTATION
        pointerActivation_ = false;
        pressAt_ = 0;
#endif
        activating_ = false;
        pressed_.reset();
    }
    void keyPressEvent(QKeyEvent* event) override
    {
        if (event->key() == Qt::Key_Space && !event->isAutoRepeat()) pressed_ = presented_;
        QPushButton::keyPressEvent(event);
    }
    void keyReleaseEvent(QKeyEvent* event) override
    {
        if (event->key() != Qt::Key_Space || event->isAutoRepeat()) { QPushButton::keyReleaseEvent(event); return; }
        activating_ = true;
        QPushButton::keyReleaseEvent(event);
        activating_ = false;
        pressed_.reset();
    }
    bool event(QEvent* event) override
    {
        if (!activating_ && (event->type() == QEvent::UngrabMouse || event->type() == QEvent::Hide
            || event->type() == QEvent::FocusOut || event->type() == QEvent::WindowDeactivate
            || (event->type() == QEvent::EnabledChange && !isEnabled()))) {
            pressed_.reset();
#ifdef QTRA_WAYLAND_PRESENTATION
            pressAt_ = 0;
#endif
        }
        return QPushButton::event(event);
    }
private:
    std::optional<PlaybackIntent> presented_, pressed_;
    bool activating_ = false;
#ifdef QTRA_WAYLAND_PRESENTATION
    struct PendingClick { quint64 press; Action action; };
    void resolveClicks()
    {
        for (const auto id : clicks_.keys()) {
            const auto at = history_.at(clicks_.value(id).press);
            if (at.outcome == qtra::PresentedInput::Outcome::pending) continue;
            auto click = clicks_.take(id);
            if (at.outcome == qtra::PresentedInput::Outcome::resolved)
                click.action(intents_.value(at.intent));
        }
    }
    qtra::PresentedInput history_;
    QHash<quint64, std::optional<PlaybackIntent>> intents_;
    QMap<quint64, PendingClick> clicks_;
    std::optional<PlaybackIntent> painted_;
    quint64 paintedId_ = 0, submittedId_ = 0, frameId_ = 0, clickId_ = 0, pressAt_ = 0;
    quint64 paints_ = 0, compositions_ = 0, attempts_ = 0, requests_ = 0, receipts_ = 0, discards_ = 0;
    bool tracking_ = false, pointerActivation_ = false, confirmed_ = false;
#endif
};
