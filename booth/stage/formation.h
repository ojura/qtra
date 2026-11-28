#pragma once

// Acts publish marks: places on their set where visiting performers walk or
// fly. A visiting cast, such as the stage's robot fleet, reads the marks for
// the current frame and draws its performers itself. The act does not know
// which performers visit, and the cast does not know which act is playing.
//
// Acts also publish the regions of their set to be kept clear by performers:
// the act's own text, such as the tram's destination sign or the stadium's
// card. The cast knows the drawn size of its performers, so the cast moves
// each performer out of those regions: the regions repel the performer through
// a potential field (party::clearPush), and text that is already shown moves
// it off at once (party::clearOffset).
//
// Coordinates are in the host cube's logical pixels, and every full-size layer
// above the cube uses the same pixels. Like the scene compositor, the registry
// is a child of the cube with an object name, so separately loaded modules
// with the same identity of this registry's code find the same object
// (registries.h). A cast reads only the marks published in the object of its
// own identity.
//
// The registry has two kinds of owner: the act that provides the marks
// (setProvider), and the stage that publishes its panels (setPanels). The
// stage is also the cast that reads the marks. Like the scene and the command
// registry, this registry deletes itself when its last owner has left. While
// the stage exists, it owns the registry through its panels, so the pointer
// acquired by the stage at its construction stays valid, and the next act with
// the same identity publishes into the same object. Once the stage and the act
// have both left, the object is deleted, so an object of an older identity
// does not remain under the cube.
#include "demo/registries.h"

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

namespace party {

struct Mark {
    QPointF ground;          // where a walker touches the floor, or the floor point below a flyer
    double altitude = 0;     // screen pixels between that floor point and a flyer's body
    double facing = 0;       // -1 looks left, 1 looks right
    bool carrying = false;   // the performer shows its prop at this mark
};

// A region of the set to be kept clear, by kind:
// - "text": the act's text. Visiting performers keep their bodies, props and
//   speech bubbles off it. An act publishes the region shortly before the
//   text appears, with `shown` false until then, so performers move away in
//   time.
// - "performer": one of the act's own performers, its head and body.
// - "scenery": a piece of the set, such as the disco ball.
// - "prop": a prop carried by one of the act's performers, at the place where
//   the act's last frame drew it.
// - "panel": one of the stage's own panels or controls over the set: each
//   card drawn there by the stage (the playing song, the request card and its
//   QR code, the karaoke card, the caption, a bubble, the book, the queue
//   preview), and each widget shown there by the stage, such as its playback
//   button. The stage publishes these regions (Formations::setPanels).
// The act's props keep clear of every kind. Visiting performers keep clear of
// text, and they pass in front of or behind the other kinds by depth. An act's
// controls keep clear of panels (placeControl).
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
    std::vector<KeepClear> keepClear;    // the regions to be kept clear by performers and props
    // The regions where the act's drawing covers the stage's own panels. The
    // stage leaves out every panel that meets one of these regions (its
    // header, the card of the playing song, the request card and its QR code),
    // and shows its control buttons faintly there until the pointer is over
    // one of them. The act's set covers the panels, and its performers and
    // props are drawn in front of the set by depth.
    std::vector<QRectF> covers;
    // The place where the stage shows the card of the playing song while the
    // act covers the card's usual place. The stage fits the card into this
    // box, and does not publish the card there as a region to be kept clear.
    // When the box is empty, the card stays in its usual place.
    QRectF songCard;
};

// Returns the shortest move, as an offset, that takes `box` at least `gap`
// pixels clear of every region. Moves are vertical, so a walker walks forward
// or back and a flyer climbs or sinks; a move with a sideways part is used
// only when every vertical move leaves `limit`. Among moves of nearly equal
// length, the move along `prefer` wins, so a performer stays on its chosen
// side. Returns a zero offset when the box is already clear, and, when every
// move leaves `limit`, the shortest of those moves, vertical ones first.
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
    // A move's cost is its length in pixels plus these penalties: a sideways
    // move ranks after every vertical one, a move that leaves `limit` ranks
    // after every move that stays inside, and a move against `prefer` costs a
    // quarter of its length more, at least 24 pixels.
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

// Returns the push that moves `box` out of every region by a potential field,
// as an offset: the distance the box still has to go along the field to be
// clear. Each region is grown by `gap`, and by `approach` more pixels on each
// side, and repels the box along the gradient of a smooth distance between the
// two rectangles: the 8-norm of their centre offset divided by their summed
// half sizes. That distance is below 1 where the rectangles overlap and
// reaches `clearAt` just outside. The push therefore turns and shrinks
// continuously as the box or the region moves, so a performer drifts around a
// moving region; the shortest move (clearOffset) can jump from one way out to
// another. The sideways part of the push is scaled by `sideways`, so a walker
// mostly walks forward or back and a flyer mostly climbs or sinks. `side` is
// used only when the box is exactly at a region's centre, where the field has
// no direction: the box then moves down when side.y() is positive, and up
// otherwise.
inline constexpr double clearPushSideways = .4;   // the default scale of the push's sideways part
inline QPointF clearPush(const QRectF& box, const std::vector<QRectF>& regions, double gap, double approach,
                         QPointF side = {}, double sideways = clearPushSideways)
{
    constexpr double p = 8, clearAt = 1.1;   // 2^(1/8) < 1.1, so at clearAt the rectangles are apart even at their corners
    constexpr double atCentre = 1e-9;        // this close to a region's centre, the gradient has no direction and `side` decides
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
        QPointF gradient;   // the gradient of r, per pixel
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

// Returns whether `box` stays at least `gap` pixels away from every region.
inline bool keepsClear(const QRectF& box, const std::vector<QRectF>& regions, double gap = 0)
{
    return std::none_of(regions.begin(), regions.end(), [&](const QRectF& r) {
        return !r.isEmpty() && r.adjusted(-gap, -gap, gap, gap).intersects(box);
    });
}

// The place of an act's control over its own set, such as the matrix act's
// lens button: `wanted`, or the shortest move inside `limit` (preferring up)
// out of every panel shown by the stage (Formations::panels), so an act's
// control does not cover any of the stage's panels or controls. `covered` is
// the name of the first shown panel that comes within `gap` of `wanted`. When
// the move does not find a place inside `limit` that keeps clear of every
// panel, `box` is empty, and the control stays hidden while that panel is
// shown.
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
    // The party's modules share one object of the marks registry
    // (include/agent/shared_object.h).
    QTRA_SHARED_OBJECT("partyFormations");
public:
    using Provider = std::function<Formation()>;
    // Returns the host's registry built from this module's code, and creates
    // the registry when the host does not have one. `keeper` is the joining
    // module's object that lives as long as the module's join (qtra::join).
    static Formations* acquire(QObject* host, QObject* keeper)
    {
        return qtra::join<Formations>(host, keeper, [host](const QList<QObject*>&) { return new Formations(host); });
    }
    // One act provides marks at a time; a newer provider replaces the older one.
    void setProvider(QObject* owner, Provider provider)
    {
        disconnect(destroyed_);
        owner_ = owner; provider_ = std::move(provider);
        destroyed_ = connect(owner, &QObject::destroyed, this, [this, owner] { clear(owner); });
    }
    // Removes `owner`'s marks unless a newer provider has replaced it. The
    // registry stays while the stage's panels are published, so the next
    // provider finds it. The provider's QPointer is already null while the
    // provider emits destroyed(), so a null provider is cleared as well.
    void clear(QObject* owner)
    {
        if (owner_ && owner_ != owner) return;
        disconnect(destroyed_); owner_.clear(); provider_ = {};
        deleteIfUnowned();
    }
    Formation current() const { return owner_ && provider_ ? provider_() : Formation{}; }
    bool active() const { return owner_ && provider_; }
    // In the other direction, the stage publishes the boxes of its own panels
    // over the set, and the act's props keep clear of them. One stage
    // publishes at a time, and its panels are removed when the stage is
    // destroyed.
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
        deleteIfUnowned();
    }
    std::vector<KeepClear> panels() const { return panelOwner_ && panels_ ? panels_() : std::vector<KeepClear>{}; }
private:
    explicit Formations(QObject* host) : QObject(host) {}
    // Like the scene and the command registry, this registry deletes itself
    // once both its provider and its panel owner have been cleared. Only
    // clear() and clearPanels() delete it, so a newly created registry stays
    // until its first owner leaves.
    void deleteIfUnowned()
    {
        if (owner_ || panelOwner_) return;
        delete this;
    }
    QPointer<QObject> owner_;
    Provider provider_;
    QMetaObject::Connection destroyed_;
    QPointer<QObject> panelOwner_;
    PanelProvider panels_;
    QMetaObject::Connection panelsDestroyed_;
};

} // namespace party
