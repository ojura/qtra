#pragma once

#ifdef QTRA_WAYLAND_PRESENTATION
#include <QGuiApplication>
#include <QJsonObject>
#include <QWindow>
#include <QtGui/qguiapplication_platform.h>
#include <qpa/qplatformwindow_p.h>

#include <wayland-client.h>
#include "presentation-time-client.h"

#include <cstdint>
#include <ctime>
#include <functional>
#include <memory>
#include <unordered_map>

namespace qtra {

// Produces presentation receipts for one Qt window. It uses Qt's Wayland
// display connection and dispatches the callbacks of its feedback objects on
// a separate event queue.
class WaylandPresentation final {
public:
    using Receipt = std::function<void(std::uint64_t, bool)>;
    WaylandPresentation() = default;
    WaylandPresentation(const WaylandPresentation&) = delete;
    WaylandPresentation& operator=(const WaylandPresentation&) = delete;
    ~WaylandPresentation()
    {
        for (const auto& [feedback, tag] : pending_) wp_presentation_feedback_destroy(feedback);
        if (protocol_) wp_presentation_destroy(protocol_);
        if (queue_) wl_event_queue_destroy(queue_);
    }

    static std::uint64_t nowMs()
    {
        timespec t{};
        if (::clock_gettime(CLOCK_MONOTONIC, &t) != 0) return 0;
        return std::uint64_t(t.tv_sec) * 1000 + std::uint64_t(t.tv_nsec) / 1000000;
    }

    bool submit(QWindow* window, Receipt receipt)
    {
        if (!window) { lastFailure_ = "window-unavailable"; return false; }
        if (!initialize()) { lastFailure_ = "presentation-unavailable"; return false; }
        const auto* native = window->nativeInterface<QNativeInterface::Private::QWaylandWindow>();
        if (!native || !native->surface()) { lastFailure_ = "surface-unavailable"; return false; }
        if (pending_.size() >= 128) { lastFailure_ = "too-many-outstanding-requests"; return false; }
        auto* feedback = wp_presentation_feedback(protocol_, native->surface());
        if (!feedback) { lastFailure_ = "feedback-allocation-failed"; return false; }
        lastFailure_ = nullptr;
        auto tag = std::make_unique<Tag>(Tag{this, std::move(receipt)});
        wp_presentation_feedback_add_listener(feedback, &feedbackListener_, tag.get());
        pending_.emplace(feedback, std::move(tag));
        return true;
    }

    void dispatch()
    {
        if (queue_ && wl_display_dispatch_queue_pending(display_, queue_) < 0)
            lastFailure_ = "feedback-dispatch-failed";
    }

    QJsonObject status() const
    {
        return {{QStringLiteral("initialized"), initialized_}, {QStringLiteral("protocol"), protocol_ != nullptr},
                {QStringLiteral("monotonicClock"), clock_ == CLOCK_MONOTONIC},
                {QStringLiteral("pending"), qint64(pending_.size())},
                {QStringLiteral("lastFailure"), lastFailure_ ? QString::fromLatin1(lastFailure_) : QString()}};
    }

private:
    struct Tag { WaylandPresentation* owner; Receipt receipt; };
    bool initialize()
    {
        if (initialized_) return protocol_ && clock_ == CLOCK_MONOTONIC;
        initialized_ = true;
        auto* wayland = qGuiApp->nativeInterface<QNativeInterface::QWaylandApplication>();
        if (!wayland || !(display_ = wayland->display())) return false;
        queue_ = wl_display_create_queue(display_);
        if (!queue_) return false;
        auto* wrapper = static_cast<wl_display*>(wl_proxy_create_wrapper(display_));
        if (!wrapper) return false;
        wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(wrapper), queue_);
        auto* registry = wl_display_get_registry(wrapper);
        wl_proxy_wrapper_destroy(wrapper);
        if (!registry) return false;
        wl_registry_add_listener(registry, &registryListener_, this);
        const bool ready = wl_display_roundtrip_queue(display_, queue_) >= 0
            && wl_display_roundtrip_queue(display_, queue_) >= 0;
        wl_registry_destroy(registry);
        return ready && protocol_ && clock_ == CLOCK_MONOTONIC;
    }

    void finish(struct wp_presentation_feedback* feedback, std::uint64_t at, bool shown)
    {
        auto handle = pending_.extract(feedback);
        wp_presentation_feedback_destroy(feedback);
        if (!handle.empty()) handle.mapped()->receipt(at, shown);
    }
    static void clockId(void* opaque, wp_presentation*, std::uint32_t clock)
    { static_cast<WaylandPresentation*>(opaque)->clock_ = clock; }
    static void global(void* opaque, wl_registry* registry, std::uint32_t name, const char* interface, std::uint32_t version)
    {
        auto& self = *static_cast<WaylandPresentation*>(opaque);
        if (self.protocol_ || version < 1 || QString::fromLatin1(interface) != QLatin1String("wp_presentation")) return;
        self.protocol_ = static_cast<wp_presentation*>(wl_registry_bind(registry, name, &wp_presentation_interface, 1));
        if (self.protocol_) wp_presentation_add_listener(self.protocol_, &presentationListener_, &self);
    }
    static void removed(void*, wl_registry*, std::uint32_t) {}
    static void output(void*, struct wp_presentation_feedback*, wl_output*) {}
    static void presented(void* opaque, struct wp_presentation_feedback* feedback, std::uint32_t high, std::uint32_t low,
                          std::uint32_t ns, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t)
    {
        const auto seconds = (std::uint64_t(high) << 32) | low;
        static_cast<Tag*>(opaque)->owner->finish(feedback, seconds * 1000 + ns / 1000000, true);
    }
    static void discarded(void* opaque, struct wp_presentation_feedback* feedback)
    { static_cast<Tag*>(opaque)->owner->finish(feedback, 0, false); }
    static inline const wl_registry_listener registryListener_{global, removed};
    static inline const wp_presentation_listener presentationListener_{clockId};
    static inline const wp_presentation_feedback_listener feedbackListener_{output, presented, discarded};
    wl_display* display_ = nullptr;
    wl_event_queue* queue_ = nullptr;
    wp_presentation* protocol_ = nullptr;
    std::uint32_t clock_ = ~0U;
    bool initialized_ = false;
    const char* lastFailure_ = nullptr;
    std::unordered_map<struct wp_presentation_feedback*, std::unique_ptr<Tag>> pending_;
};

} // namespace qtra
#endif
