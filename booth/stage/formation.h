#pragma once

// Acts publish marks: places on their set where visiting performers walk or
// fly. A visiting cast, such as the stage's robot fleet, reads the marks for the
// current frame and keeps its own drawing. The act does not know which
// performers visit, and the cast does not know which act is playing.
//
// Acts also publish the parts of their set that performers keep clear of: the
// act's own text, such as the tram's destination sign or the stadium's card.
// The cast knows how large its performers are drawn, so it moves each one out
// of those regions: they repel it through a potential field
// (party_scene::clearPush), and text that is shown already moves it off at
// once (party_scene::clearOffset).
//
// Coordinates are the host cube's logical pixels, shared by every full-size
// layer above it. Like the scene compositor, the registry is a named child of
// the cube, so separately loaded modules of one registry layout find the same
// object (party_registry.h). A cast reads only the marks published in the
// object of its own layout.
//
// The registry stays when its provider leaves, and the next act of its layout
// publishes into the same object. A cast reads the marks through the pointer it
// acquired once; the stage acquires it when it is built. An empty registry of
// an older layout therefore stays under the cube after the last module of that
// layout has left. Deleting it when its provider leaves needs every reader to
// acquire again when its pointer is null; the takeover of an older layout, in
// which the marks get an engine that is never deleted, would remove it too.
#include "demo/party_registry.h"

#include <QObject>
#include <QPointF>
#include <QPointer>
#include <QRectF>
#include <QString>
#include <QVariant>

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <vector>

namespace party_scene {

struct Mark {
    QPointF ground;          // where a walker touches the floor, or the floor point below a flyer
    double altitude = 0;     // screen pixels between that floor point and a flyer's body
    double facing = 0;       // -1 looks left, 1 looks right
    bool carrying = false;   // the performer shows its prop at this mark
};

// A part of the set that something must keep clear of, by kind:
// - "text": the act's text. No visiting performer, its prop or its speech
//   bubble covers it. An act publishes it from shortly before the text shows,
//   with `shown` false until then, so performers move away in time.
// - "performer": one of the act's own performers, its head and body.
// - "scenery": a piece of the set, such as the disco ball.
// - "prop": a prop the act's performers carry, where it was drawn in the
//   act's last frame.
// - "panel": one of the stage's own panels or controls over the set: every
//   card it draws there (the song playing, the request card and its QR code,
//   the karaoke card, the caption, a bubble, the book, the queue preview) and
//   every widget it shows there, such as its playback button; the stage
//   publishes these (Formations::setPanels).
// The act's props keep clear of every kind; visiting performers keep clear
// of text and props; an act's controls keep clear of panels (placeControl).
struct KeepClear {
    QString name;            // the text's or actor's name, as in the scene's reports
    QRectF box;
    bool shown = true;
    QString kind = QStringLiteral("text");
};

struct Formation {
    std::vector<Mark> walkers, flyers;   // performers take marks in order
    double laneY = -1;                   // floor line for performers crossing the set; negative keeps the cast's own path
    double laneAltitude = 0;             // height above laneY for crossing flyers
    std::vector<KeepClear> keepClear;    // what performers and props keep clear of
    // Where the act's drawing stands in front of the stage's own panels: the
    // stage leaves out every panel that meets one of these regions (its
    // header, the card of the song playing, the request card and its QR
    // code), and shows its control buttons faintly there until the pointer
    // is over one. The act's set covers the panels; its performers and props
    // stay in front of the set by depth.
    std::vector<QRectF> covers;
    // Where the stage shows the card of the song playing while the act
    // covers its usual place. The stage fits the card into this box, and
    // nothing keeps clear of it there. Empty: the card stays in its place.
    QRectF songCard;
};

// The shortest move that takes `box` at least `gap` pixels clear of every
// region, as an offset. Moves are vertical, so a walker walks forward or back
// and a flyer climbs or sinks; a horizontal move is used only when no
// vertical one stays inside `limit`. Among moves of nearly equal length the
// one along `prefer` wins, so a performer keeps the side it chose. Returns a
// zero offset when the box is already clear, and the shortest move found when
// none stays inside `limit`.
inline QPointF clearOffset(const QRectF& box, const std::vector<QRectF>& regions, double gap, const QRectF& limit,
                           QPointF prefer = {})
{
    std::vector<QRectF> grown;
    for (const auto& region : regions) if (!region.isEmpty()) grown.push_back(region.adjusted(-gap, -gap, gap, gap));
    const auto clear = [&](const QPointF& offset) {
        const QRectF moved = box.translated(offset);
        return std::none_of(grown.begin(), grown.end(), [&](const QRectF& r) { return r.intersects(moved); });
    };
    if (clear({})) return {};
    std::vector<double> dx{0}, dy{0};
    for (const auto& r : grown) {
        dx.push_back(r.left() - box.right()); dx.push_back(r.right() - box.left());
        dy.push_back(r.top() - box.bottom()); dy.push_back(r.bottom() - box.top());
    }
    // Costs in pixels of move: a sideways move ranks after every vertical one,
    // a move that leaves `limit` after every one that stays inside, and a move
    // against `prefer` costs a quarter of its length more, at least 24 pixels.
    constexpr double sidewaysCost = 1e6, outsideCost = 2e6, againstLeast = 24, againstShare = .25;
    const double preferLength = std::hypot(prefer.x(), prefer.y());
    QPointF best; double bestCost = std::numeric_limits<double>::infinity();
    for (const double x : dx) for (const double y : dy) {
        const QPointF offset(x, y);
        if (!clear(offset)) continue;
        const double length = std::hypot(x, y);
        double cost = length;
        if (x != 0) cost += sidewaysCost;
        if (!limit.contains(box.translated(offset))) cost += outsideCost;
        if (preferLength > 0 && (x * prefer.x() + y * prefer.y()) < 0) cost += std::max(againstLeast, length * againstShare);
        if (cost < bestCost) { bestCost = cost; best = offset; }
    }
    return best;
}

// The push that moves `box` out of every region by a potential field, as an
// offset: how far it still has to go along the field to be clear. Each region,
// grown by `gap` and reaching `approach` pixels further sideways, repels the box
// along the gradient of a smooth distance between the two rectangles: the
// 8-norm of their centre offset over their summed half sizes, which is below 1
// where they overlap and reaches `clearAt` just outside. The push therefore
// turns and shrinks continuously as the box or the region moves, so a
// performer drifts around a moving region instead of flipping between exits
// the way the shortest move does (clearOffset). Its sideways part counts
// `sideways` of the full push, so a walker mostly walks forward or back and a
// flyer mostly climbs or sinks. `side` decides only when the box sits exactly
// on a region's centre, where the field has no direction: it moves along
// `side`'s vertical sense, or up when that is zero.
inline constexpr double clearPushSideways = .4;   // how much of the push acts sideways, by default
inline QPointF clearPush(const QRectF& box, const std::vector<QRectF>& regions, double gap, double approach,
                         QPointF side = {}, double sideways = clearPushSideways)
{
    constexpr double p = 8, clearAt = 1.1;   // 2^(1/8) < 1.1: at clearAt the rectangles no longer touch
    constexpr double atCentre = 1e-9;        // closer than this to a region's centre, the field has no direction
    QPointF push;
    const QPointF centre = box.center();
    for (const auto& region : regions) {
        if (region.isEmpty()) continue;
        const QRectF reach = region.adjusted(-gap - approach, -gap, gap + approach, gap);
        const double ex = (box.width() + reach.width()) / 2, ey = (box.height() + reach.height()) / 2;
        if (ex <= 0 || ey <= 0) continue;
        const QPointF d = centre - reach.center();
        const double ux = d.x() / ex, uy = d.y() / ey;
        const double r = std::pow(std::pow(std::abs(ux), p) + std::pow(std::abs(uy), p), 1 / p);
        if (r >= clearAt) continue;
        QPointF gradient;   // of r, per pixel
        if (r > atCentre)
            gradient = QPointF(std::pow(std::abs(ux) / r, p - 1) * (ux < 0 ? -1 : 1) / ex,
                               std::pow(std::abs(uy) / r, p - 1) * (uy < 0 ? -1 : 1) / ey);
        else
            gradient = QPointF(0, (side.y() > 0 ? 1 : -1) / ey);
        const double length2 = gradient.x() * gradient.x() + gradient.y() * gradient.y();
        push += gradient * ((clearAt - r) / length2);
    }
    return {push.x() * sideways, push.y()};
}

// Whether `box` keeps `gap` pixels from every region.
inline bool keepsClear(const QRectF& box, const std::vector<QRectF>& regions, double gap = 0)
{
    return std::none_of(regions.begin(), regions.end(), [&](const QRectF& r) {
        return !r.isEmpty() && r.adjusted(-gap, -gap, gap, gap).intersects(box);
    });
}

// Where an act's control stands, such as the matrix act's lens button, which
// an act puts over its own set: at `wanted`, or moved the shortest way inside
// `limit` (preferring up) out of every panel the stage shows (Formations::
// panels), so an act's control never covers one of the stage's panels or
// controls. `covered` names the panel it had to keep clear of. When no place
// inside `limit` keeps clear of them all, `box` is empty and the control is
// not shown while `covered` is there.
struct ControlPlace { QRectF wanted, box; QString covered; };
inline ControlPlace placeControl(const QRectF& wanted, const std::vector<KeepClear>& panels, double gap, const QRectF& limit)
{
    std::vector<QRectF> boxes;
    QString covered;
    for (const auto& panel : panels) {
        if (!panel.shown || panel.box.isEmpty()) continue;
        boxes.push_back(panel.box);
        if (covered.isEmpty() && panel.box.adjusted(-gap, -gap, gap, gap).intersects(wanted)) covered = panel.name;
    }
    if (covered.isEmpty()) return {wanted, wanted, {}};
    const QRectF moved = wanted.translated(clearOffset(wanted, boxes, gap, limit, QPointF(0, -1)));
    if (limit.contains(moved) && keepsClear(moved, boxes, gap)) return {wanted, moved, covered};
    return {wanted, QRectF(), covered};
}

class Formations final : public QObject {
public:
    // The layout number (party_registry.h).
    // 2: Formation holds the act's keep-clear regions.
    // 3: each keep-clear region has a kind.
    // 4: the stage publishes its panels for the act's props.
    // 5: Formation holds the regions where the act covers the stage's panels,
    //    and the place for the song card.
    enum : int { abi = 5 + PARTY_REGISTRY_ABI_SHIFT };
    using Provider = std::function<Formation()>;
    // The host's registry of this module's layout, created when there is none.
    static Formations* acquire(QObject* host)
    {
        if (auto* existing = findRegistry<Formations>(host, QStringLiteral("partyFormations"), "partyFormationAbi", abi))
            return existing;
        return new Formations(host);
    }
    // One act provides marks at a time; a newer provider replaces the older one.
    void setProvider(QObject* owner, Provider provider)
    {
        disconnect(destroyed_);
        owner_ = owner; provider_ = std::move(provider);
        destroyed_ = connect(owner, &QObject::destroyed, this, [this, owner] { clear(owner); });
    }
    // Removes `owner`'s marks unless a newer provider has replaced it; the
    // registry stays for the next provider and its readers.
    // QPointer is already null while its object emits destroyed().
    void clear(QObject* owner)
    {
        if (owner_ && owner_ != owner) return;
        disconnect(destroyed_); owner_.clear(); provider_ = {};
    }
    Formation current() const { return owner_ && provider_ ? provider_() : Formation{}; }
    bool active() const { return owner_ && provider_; }
    // The other direction: the stage publishes the boxes of its own panels
    // over the set, and the act's props keep clear of them. One stage
    // publishes at a time; its panels go when it does.
    using PanelProvider = std::function<std::vector<KeepClear>()>;
    void setPanels(QObject* owner, PanelProvider provider)
    {
        disconnect(panelsDestroyed_);
        panelOwner_ = owner; panels_ = std::move(provider);
        panelsDestroyed_ = connect(owner, &QObject::destroyed, this, [this, owner] { clearPanels(owner); });
    }
    void clearPanels(QObject* owner)
    {
        if (panelOwner_ && panelOwner_ != owner) return;
        disconnect(panelsDestroyed_); panelOwner_.clear(); panels_ = {};
    }
    std::vector<KeepClear> panels() const { return panelOwner_ && panels_ ? panels_() : std::vector<KeepClear>{}; }
private:
    explicit Formations(QObject* host) : QObject(host)
    {
        setObjectName(QStringLiteral("partyFormations")); setProperty("partyFormationAbi", int(abi));
    }
    QPointer<QObject> owner_;
    Provider provider_;
    QMetaObject::Connection destroyed_;
    QPointer<QObject> panelOwner_;
    PanelProvider panels_;
    QMetaObject::Connection panelsDestroyed_;
};

} // namespace party_scene
