#pragma once

// DesView draws the party's controller as a dance act: the board (des_board.h)
// and the floor in front of it. The board lays itself out from the model, and
// its code does not refer to the party; this view gives the board its place on
// the stage, the name of its scene actor and its words in Croatian, and places
// the fleet on the floor below it.
//
// The board is placed at the top of the pane. Its size and its arrangement are
// those of a board whose top is a quarter of the pane lower (boardTopBefore),
// and it covers the stage's own header and cards, including the request
// card's QR code. The act reports this to the stage
// (Formation::covers), and the stage then leaves those panels out and shows
// its control buttons faintly over the board until the pointer is on one of
// them. The board is drawn just behind the performers on the docks, so the
// whole set is behind it and the robots and their props are in front of it.
// The board's outline leaves out a cut at its lower left, below the flow of
// the marked resources (DesBoard::cutBox), and the stage shows the card of the
// playing song in that cut (Formation::songCard). Performers cross the board
// freely; it does not push them aside.
//
// The floor is laid out from the attributes declared by the model's owners. A
// resource with a "mark" attribute is a performer, and the stage places it on
// the act's marks ("flyer" or "walker", formation.h). Each such resource gets
// a dock below the flow that contains its track, in the model's order of
// resources, and as far from its neighbours as their "footprint" attributes
// require (the fraction of the pane's width covered by each drawn performer).
// The resource whose "floor" attribute is "centre" is the stage centre: a ring
// on the lane at the fraction "x" of the pane's width, where the deliveries
// present their messages. When a footprint changes and a dock's place changes
// with it, the dock moves to its new place over a moment, and its robot moves
// with it. The docks keep their places as fractions of the pane's width, so a
// resize moves all of them at once.
#include "agent/discrete_events.h"
#include "des_board.h"
#include "demo/scene.h"
#include "formation.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QPainter>

#include <algorithm>
#include <cmath>
#include <vector>

namespace party {

class DesView {
public:
    using DesMirror = qtra::DesMirror;
    DesView()
    {
        board_.setName(QStringLiteral("dance.matrix.board"));
        board_.setWords({QStringLiteral("korak"), QStringLiteral("ne prolazi"), QStringLiteral("nedostaje"), QStringLiteral("slobodno")});
    }
    // The places of the board, the docks and the lane, as fractions of the
    // pane's height; boardLeft and boardWidth are fractions of its width.
    // dockedBottomBefore is the bottom of the docked flow for a board whose
    // top is at boardTopBefore, and geometry() moves it up by the difference
    // between boardTopBefore and boardTop, so the board at boardTop keeps that
    // arrangement. The docks and the lane do not move with the board. The
    // stage's queue starts at .93 of the height, below the lane.
    static constexpr double boardLeft = .012, boardWidth = .976, boardTop = .012, boardHeight = .488, boardTopBefore = .262,
                            dockedBottomBefore = .655, dockHeight = .775, laneHeight = .83;
    // The song card's inset inside the board's cut, in board units.
    static constexpr double songInset = 8;
    // The board's unit is the pane's height divided by boardUnitHeight or its
    // width divided by boardUnitWidth, whichever is smaller, and at least
    // smallestUnit.
    static constexpr double boardUnitHeight = 1600, boardUnitWidth = 1960, smallestUnit = .3;
    static constexpr double depthAboveDocks = .01;   // the board is drawn at the depth of the ground this share of the height above the docks
    // The fleet's heights: a flyer hovers flyerAltitude of the pane's height
    // above its dock and bobs by flyerBob at flyerBobSpeed, and a delivery
    // crosses the lane laneAltitude of the height above it. centreDefault is
    // the stage centre's x while the centre resource does not give one.
    static constexpr double flyerAltitude = .060, flyerBob = .005, flyerBobSpeed = 1.3, laneAltitude = .045, centreDefault = .5;
    // The floor's sizes, in board units, and its opacities. The colours come
    // from the board (DesBoard::Ink).
    struct Floor {
        static constexpr double dash = 3, dashGap = 2.4;                       // a dock whose robot is away
        static constexpr double rippleSeconds = .8, rippleGrow = .5, rippleAlpha = .95, ripplePen = 2.6, returnDelay = 1;   // a ring ripples when its token is taken, and returnDelay seconds after the token is released
        static constexpr double laneQuiet = .55, laneHalf = 11, lanePen = 1.3; static constexpr int laneFillAlpha = 14, laneEdgeAlpha = 64;
        static constexpr double centreSwingSpeed = 4, centreRx = 78, centreRy = 14, innerRx = 62, innerRy = 11;
        static constexpr double idleEdge = .85, busyEdge = .6, busyEdgeSwing = .35, idleFill = .10, busyFill = .16, busyFillSwing = .08,
                                idlePen = 2.0, busyPen = 2.8, innerIdleEdge = .30, innerBusyEdge = .45, innerPen = 1.2;
        static constexpr double markRx = 12, markRy = 4; static constexpr int markAlpha = 235;     // the white mark on an idle centre
        static constexpr double arcAlpha = .95, arcPen = 3, arcDegreesPerSecond = 120, arcSweep = 70;   // the turning arc on a held centre
        static constexpr double nameRight = 86, nameDrop = 6, namePixels = 28;
        static constexpr double waitingAlpha = .65, waitingSwing = .3, waitingSpeed = 5, waitingFrom = 96, waitingStep = 22, waitingDot = 7;
        static constexpr double dockRx = 50, dockRy = 10, homeEdge = .85, awayEdge = .40, homeFill = .14, awayFill = .03, homePen = 2.0, awayPen = 1.5;
        static constexpr double homeMarkRx = 8, homeMarkRy = 2.6; static constexpr int homeMarkAlpha = 220;
        static constexpr double jobAbove = 34, jobPixels = 28;                 // the label of an absent robot's job, above its dock
    };
    static constexpr double dockGapShare = .02, dockEdgeShare = .01;   // between docks, and from the pane's edges, as shares of the width
    struct Geometry { DesBoard::Area area; double dockY = 0, laneY = 0; };
    static Geometry geometry(double w, double h)
    {
        Geometry g;
        g.area.board = QRectF(w * boardLeft, h * boardTop, w * boardWidth, h * boardHeight);
        g.area.unit = std::max(smallestUnit, std::min(h / boardUnitHeight, w / boardUnitWidth));
        g.dockY = h * dockHeight; g.laneY = h * laneHeight;
        // The flow of the robots' resources ends at the same distance below
        // the board's top as for a board at boardTopBefore.
        g.area.dockedBottom = h * (dockedBottomBefore - (boardTopBefore - boardTop));
        // The board's depth is just behind the performers on the docks, so the
        // set is behind the board, and the robots and their props are in front
        // of it.
        g.area.depth = scene::groundDepth((g.dockY - h * depthAboveDocks) / h);
        return g;
    }
    // Returns the song card's place inside the board's cut, or an empty
    // rectangle when the board does not have a cut.
    QRectF songCard(double u) const
    {
        const QRectF cut = board_.cutBox();
        return cut.isEmpty() ? QRectF() : DesBoard::padded(cut, -songInset * u);
    }
    // The size and the margin of the button that turns the lens's enlarging on
    // and off, a square in the board's lower right corner, in board units.
    static constexpr double lensButtonSize = 46, lensButtonMargin = 14;
    static QRectF lensButtonPlace(double w, double h)
    {
        const Geometry g = geometry(w, h);
        const double side = lensButtonSize * g.area.unit, margin = lensButtonMargin * g.area.unit;
        return QRectF(g.area.board.right() - margin - side, g.area.board.bottom() - margin - side, side, side);
    }
    // The area allowed for the button when the stage shows a panel over its
    // place (party::placeControl): inside the board, its margin from the
    // board's edges, and its margin away from the panel.
    struct ControlRoom { QRectF wanted, limit; double gap = 0; };
    static ControlRoom lensButtonRoom(double w, double h)
    {
        const Geometry g = geometry(w, h);
        const double margin = lensButtonMargin * g.area.unit;
        return {lensButtonPlace(w, h), g.area.board.adjusted(margin, margin, -margin, -margin), margin};
    }
    // Sets whether the lens enlarges its flow. The board holds this setting,
    // and the view only passes it on.
    void setLensZoom(bool on) { board_.setLensZoom(on); }
    bool lensZoom() const { return board_.lensZoom(); }
    void prepare(const DesMirror& des, double w, double h, double ratio)
    {
        height_ = h;
        board_.prepare(des, geometry(w, h).area, ratio);
        placeDocks(w);
        centre_ = centreOf(des);
        centreX_ = centre_ < 0 ? -1 : des.resources()[std::size_t(centre_)].attrs.value(QStringLiteral("x")).toDouble(-1);
    }
    // Returns the index of the resource whose "floor" attribute is "centre",
    // or -1.
    static int centreOf(const DesMirror& des)
    {
        for (std::size_t r = 0; r < des.resources().size(); ++r)
            if (des.resources()[r].attrs.value(QStringLiteral("floor")).toString() == QStringLiteral("centre")) return int(r);
        return -1;
    }
    // Returns the act's marks: each performer of the fleet on its dock, and
    // the lane below the docks where the deliveries cross.
    Formation formation(double w, double h, double t) const
    {
        const Geometry g = geometry(w, h);
        Formation marks;
        for (const auto& dock : docks_) {
            const double x = dock.at * w;
            const double facing = x < w * (centreX_ < 0 ? centreDefault : centreX_) ? 1 : -1;   // towards the stage centre
            if (dock.mark == QStringLiteral("flyer"))
                marks.flyers.push_back({QPointF(x, g.dockY), h * (flyerAltitude + flyerBob * std::sin(t * flyerBobSpeed)), facing, false});
            else if (dock.mark == QStringLiteral("walker")) marks.walkers.push_back({QPointF(x, g.dockY), 0, facing, false});
        }
        marks.laneY = g.laneY; marks.laneAltitude = h * laneAltitude;
        // The board covers the stage's panels, and the song card goes into
        // the board's cut.
        cover(marks, g.area.board, songCard(g.area.unit));
        return marks;
    }
    void submit(scene::Frame& frame, const DesMirror& des, double w, double h, double t, double pulse, double ratio)
    {
        prepare(des, w, h, ratio);
        ease(t);
        board_.submit(frame, des, t, pulse, ratio);
        const Geometry g = geometry(w, h);
        const double k = g.area.unit;
        const qint64 now = des.now();
        const auto age = [now](qint64 stamp) { return DesBoard::seconds(now - stamp); };
        const int centre = centre_;
        using F = Floor;
        using Ink = DesBoard::Ink;
        // While the board lays out a new model, its records of the holders and
        // of the waiting parts still belong to the old model. The floor then
        // shows only the mirror's own state, and finds each dock's resource by
        // its key.
        const bool fresh = board_.fresh(des);
        const auto resourceOf = [&](const QString& key) {
            for (std::size_t r = 0; r < des.resources().size(); ++r) if (des.resources()[r].key == key) return int(r);
            return -1;
        };

        // The floor: the lane crossed by the deliveries, the stage centre
        // shared by the deliveries and the photographs, and the docks.
        frame.ground(QStringLiteral("dance.matrix.floor"), [&](QPainter& p) {
            p.setRenderHint(QPainter::SmoothPixmapTransform);
            const QColor white = Ink::words();
            const auto ellipse = [&](QPointF c, double rx, double ry, QColor colour, double edge, double fill, double width, bool dashed = false) {
                QPen line(DesBoard::withAlpha(colour, edge), width * k); if (dashed) { line.setStyle(Qt::DashLine); line.setDashPattern({F::dash, F::dashGap}); }
                p.setPen(line); p.setBrush(DesBoard::withAlpha(colour, fill)); p.drawEllipse(c, rx, ry);
            };
            // Text on the floor has a dark outline, so it is legible over the
            // floor and the robots without a box behind it.
            const auto words = [&](const QString& text, QPointF centreAt, const QColor& colour, double size) {
                const auto label = board_.words(text, size * k, colour, ratio, true);
                p.drawImage(QRectF(centreAt - QPointF(label.size.width() / 2, label.size.height() / 2), label.size), label.image);
            };
            // A ring ripples when the controller takes its token, and again
            // returnDelay seconds after the token is released.
            const auto ripples = [&](QPointF c, double rx, double ry, QColor colour, const DesMirror::Resource& resource) {
                for (const double since : {age(resource.lastTaken), age(resource.lastReleased) - F::returnDelay}) {
                    if (since < 0 || since > F::rippleSeconds) continue;
                    const double q = since / F::rippleSeconds, grow = 1 + F::rippleGrow * scene::Ease::inOut(q);
                    ellipse(c, rx * grow, ry * grow, colour, F::rippleAlpha * (1 - scene::Ease::steady(q)), 0, F::ripplePen);
                }
            };
            bool out = false;
            for (const auto& dock : docks_) if (const int r = resourceOf(dock.key); r >= 0) out = out || des.resources()[std::size_t(r)].idle <= 0;
            const double lane = out ? 1.0 : F::laneQuiet;
            QColor laneFill = Ink::board(); laneFill.setAlpha(int(F::laneFillAlpha * lane));
            QColor laneEdge = Ink::headerRule(); laneEdge.setAlpha(int(F::laneEdgeAlpha * lane));
            const double top = g.laneY - F::laneHalf * k, bottom = g.laneY + F::laneHalf * k;
            p.setPen(Qt::NoPen); p.setBrush(laneFill);
            p.drawRect(QRectF(0, top, w, bottom - top));
            p.setPen(QPen(laneEdge, F::lanePen * k));
            p.drawLine(QPointF(0, top), QPointF(w, top)); p.drawLine(QPointF(0, bottom), QPointF(w, bottom));
            if (centre >= 0 && centreX_ >= 0) {
                const double cx = w * centreX_;
                const auto& resource = des.resources()[std::size_t(centre)];
                const bool idle = resource.up && resource.idle > 0;
                const int holder = fresh ? board_.holderOf(centre) : -1;
                const QColor colour = !idle && holder >= 0 ? board_.colourOf(DesBoard::JobNode, holder) : white;
                const QPointF middle(cx, g.laneY);
                const double swing = DesBoard::wave(t * F::centreSwingSpeed);
                ellipse(middle, F::centreRx * k, F::centreRy * k, colour, idle ? F::idleEdge : F::busyEdge + F::busyEdgeSwing * swing,
                        idle ? F::idleFill : F::busyFill + F::busyFillSwing * swing, idle ? F::idlePen : F::busyPen);
                ellipse(middle, F::innerRx * k, F::innerRy * k, colour, idle ? F::innerIdleEdge : F::innerBusyEdge, 0, F::innerPen);
                if (idle) {
                    QColor mark = Ink::light(); mark.setAlpha(F::markAlpha);
                    p.setPen(Qt::NoPen); p.setBrush(mark); p.drawEllipse(middle, F::markRx * k, F::markRy * k);
                } else {
                    p.setPen(DesBoard::stroke(colour, F::arcAlpha, F::arcPen * k)); p.setBrush(Qt::NoBrush);
                    p.drawArc(QRectF(middle - QPointF(F::centreRx * k, F::centreRy * k), QSizeF(2 * F::centreRx * k, 2 * F::centreRy * k)),
                              int(-t * F::arcDegreesPerSecond * scene::arcUnits) % (360 * scene::arcUnits), int(F::arcSweep * scene::arcUnits));
                }
                ripples(middle, F::centreRx * k, F::centreRy * k, colour, resource);
                const auto name = board_.words(resource.label, F::namePixels * k, white, ratio, true);
                p.drawImage(QRectF(QPointF(cx + F::nameRight * k, g.laneY + F::nameDrop * k), name.size), name.image);
                // The parts that wait for the centre, in their own colours.
                const std::vector<QColor> waiting = fresh ? board_.waitingFor(centre) : std::vector<QColor>();
                for (std::size_t i = 0; i < waiting.size(); ++i) {
                    p.setPen(Qt::NoPen); p.setBrush(DesBoard::withAlpha(waiting[i], F::waitingAlpha + F::waitingSwing * std::sin(t * F::waitingSpeed + double(i))));
                    p.drawEllipse(QPointF(cx - (F::waitingFrom + F::waitingStep * double(i)) * k, g.laneY), F::waitingDot * k, F::waitingDot * k);
                }
            }
            for (const auto& dock : docks_) {
                const int index = resourceOf(dock.key);
                if (index < 0) continue;
                const auto& resource = des.resources()[std::size_t(index)];
                const bool home = resource.up && resource.idle > 0;
                const QPointF c(dock.at * w, g.dockY);
                ellipse(c, F::dockRx * k, F::dockRy * k, dock.colour, home ? F::homeEdge : F::awayEdge, home ? F::homeFill : F::awayFill,
                        home ? F::homePen : F::awayPen, !home);
                ripples(c, F::dockRx * k, F::dockRy * k, dock.colour, resource);
                if (home) {
                    QColor mark = Ink::light(); mark.setAlpha(F::homeMarkAlpha);
                    p.setPen(Qt::NoPen); p.setBrush(mark); p.drawEllipse(c, F::homeMarkRx * k, F::homeMarkRy * k);
                }
                // While the dock's robot is away, the label of the robot's job
                // is drawn above the dock.
                const int holder = fresh ? board_.holderOf(index) : -1;
                if (holder >= 0) words(des.jobs()[std::size_t(holder)].label, c - QPointF(0, F::jobAbove * k), dock.colour, F::jobPixels);
            }
        });
    }
    QJsonObject status() const
    {
        QJsonObject result = board_.status();
        QJsonArray docks;
        for (const auto& dock : docks_)
            docks.append(QJsonObject{{QStringLiteral("key"), dock.key}, {QStringLiteral("mark"), dock.mark}, {QStringLiteral("x"), dock.at * width_},
                                     {QStringLiteral("target"), dock.target * width_}});
        result.insert(QStringLiteral("docks"), docks);
        result.insert(QStringLiteral("centre"), centre_);
        result.insert(QStringLiteral("centreX"), centreX_);
        const Geometry g = geometry(width_, height_);
        const auto bounds = [](const QRectF& r) { return QJsonArray{qRound(r.x()), qRound(r.y()), qRound(r.width()), qRound(r.height())}; };
        result.insert(QStringLiteral("area"), bounds(g.area.board));
        result.insert(QStringLiteral("songCard"), bounds(songCard(g.area.unit)));
        result.insert(QStringLiteral("depth"), double(g.area.depth));
        return result;
    }

private:
    // Adds the board to marks.covers and sets marks.songCard, when this
    // Formation has those fields; the stage reads them to leave its panels out
    // and to place the song card.
    template <typename Marks>
    static void cover(Marks& marks, const QRectF& board, const QRectF& song)
    {
        if constexpr (requires { marks.covers; marks.songCard; }) { marks.covers.push_back(board); marks.songCard = song; }
    }
    // A dock's current place (at) and its target place (target), as fractions
    // of the pane's width.
    struct Dock { int resource = -1; QString key, mark; QColor colour; double at = 0, target = 0; };
    static constexpr double dockSeconds = .35;   // how long a dock takes to cover most of a move
    // The docks are spread evenly under the flow of the marked resources, and
    // two neighbours are at least half of each one's footprint plus a gap
    // apart. The row is centred under the flow, and a row wider than the flow
    // is kept on the pane. A dock that already existed starts from its current
    // place, and ease() moves it to its new target.
    void placeDocks(double w)
    {
        width_ = w;
        std::vector<Dock> before = std::move(docks_);
        docks_.clear();
        const auto marked = board_.marked();
        if (marked.empty()) return;
        const auto [x0, x1] = board_.markedSpan();
        const std::size_t n = marked.size();
        const double even = (x1 - x0) / double(n), gap = w * dockGapShare;
        std::vector<double> xs(n, 0);
        for (std::size_t i = 1; i < n; ++i)
            xs[i] = xs[i - 1] + std::max(even, w * (marked[i - 1].footprint + marked[i].footprint) / 2 + gap);
        const double first = w * marked.front().footprint / 2, last = w * marked.back().footprint / 2;
        double start = (x0 + x1) / 2 - xs.back() / 2;
        start = std::min(start, w - last - w * dockEdgeShare - xs.back());
        start = std::max(start, first + w * dockEdgeShare);
        for (std::size_t i = 0; i < n; ++i) {
            const double target = (start + xs[i]) / w;
            const auto old = std::find_if(before.begin(), before.end(), [&](const Dock& dock) { return dock.key == marked[i].key; });
            docks_.push_back({marked[i].resource, marked[i].key, marked[i].mark, marked[i].colour, old != before.end() ? old->at : target, target});
        }
    }
    // Moves each dock towards its target by a share of the remaining way that
    // depends only on the time since the last step, so the motion is the same
    // at any frame rate (scene::Ease::approach).
    void ease(double t)
    {
        const double step = lastEase_ < 0 || t < lastEase_ ? std::numeric_limits<double>::infinity() : t - lastEase_;
        lastEase_ = t;
        const double share = scene::Ease::approach(step, dockSeconds);
        for (auto& dock : docks_) dock.at += (dock.target - dock.at) * share;
    }

    DesBoard board_;
    std::vector<Dock> docks_;
    double centreX_ = -1;   // the stage centre's "x" attribute, or -1 while there is no centre resource or it does not have an "x"
    double width_ = 1, height_ = 1, lastEase_ = -1;
    int centre_ = -1;
};

} // namespace party
