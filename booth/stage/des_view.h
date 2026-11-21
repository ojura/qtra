#pragma once

// The party's controller, drawn as a dance act: the board (des_board.h), which
// lays itself out from the model, and the floor in front of it. The board
// knows nothing of the party; this view gives it its place on the stage, its
// actor's name and the words it writes in Croatian, and stands the fleet on
// the floor below it.
//
// The board takes the pane from its top down to the docks. It covers the
// stage's own header and cards, the request card's QR code included: the act
// tells the stage so (Formation::covers), and the stage leaves those panels
// out and shows its control buttons faintly over the board until the pointer
// is on one. The board is drawn just behind the performers on the docks, so
// everything of the set is behind it and the robots and their props are in
// front. At the board's lower left, between the flow of the marked resources
// and the robots' heads, the board leaves a box for the card of the song
// playing (Area::keep); the stage shows its card there (Formation::songCard),
// and nothing keeps clear of it.
//
// The floor follows what the model's owners declared: a resource with a
// "mark" attribute is a performer that the stage stands on the act's marks
// ("flyer" or "walker", formation.h), and gets a dock below the flow its
// track runs in, in the order the model lists them, as far from its
// neighbours as their "footprint" attributes (the fraction of the pane's
// width each takes as drawn) need; the resource whose "floor" attribute is
// "centre" is the stage centre, a ring on the lane at the fraction "x" of the
// pane's width, where deliveries tell their messages. A dock whose place
// changes, because a footprint did, moves there over a moment, and its robot
// with it; the docks keep their places as fractions of the pane's width, so a
// resize moves them all at once.
#include "agent/discrete_events.h"
#include "demo/des_board.h"
#include "demo/party_scene.h"
#include "formation.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QPainter>

#include <algorithm>
#include <cmath>
#include <vector>

namespace party_scene {

class DesView {
public:
    using DesMirror = qtra::DesMirror;
    DesView()
    {
        board_.setName(QStringLiteral("dance.matrix.board"));
        board_.setWords({QStringLiteral("korak"), QStringLiteral("ne prolazi"), QStringLiteral("nedostaje"), QStringLiteral("slobodno")});
    }
    // Where the act puts the board, the song card, the docks and the lane.
    // The stage's queue starts at .93 of the height, below the lane.
    struct Geometry { DesBoard::Area area; QRectF song; double dockY = 0, laneY = 0; };
    static Geometry geometry(double w, double h)
    {
        Geometry g;
        g.area.board = QRectF(w * .012, h * .012, w * .976, h * .738);
        g.area.unit = std::max(.3, std::min(h / 1600.0, w / 1960.0));
        const double u = g.area.unit;
        g.dockY = h * .775; g.laneY = h * .83;
        // The fleet's robots stand on docks below their flow, their heads up
        // to about .655 of the height. Above their heads the song card, and
        // above the card the flow ends. The card's box starts where the
        // board's flows start (16 units in).
        const double cardBottom = h * .645, cardHeight = h * .085;
        g.song = QRectF(g.area.board.left() + 16 * u, cardBottom - cardHeight, w * .34, cardHeight);
        g.area.keep = g.song;
        g.area.dockedBottom = g.song.top() - 14 * u;
        // Just behind the performers on the docks: the set is behind the
        // board, and the robots and their props in front of it.
        g.area.depth = groundDepth((g.dockY - h * .01) / h);
        return g;
    }
    void prepare(const DesMirror& des, double w, double h, double ratio)
    {
        height_ = h;
        board_.prepare(des, geometry(w, h).area, ratio);
        placeDocks(w);
        centreX_ = -1;
        for (const auto& resource : des.resources())
            if (resource.attrs.value(QStringLiteral("floor")).toString() == QStringLiteral("centre"))
                centreX_ = resource.attrs.value(QStringLiteral("x")).toDouble(-1);
    }
    // The fleet stands on its docks, and deliveries cross below them.
    Formation formation(double w, double h, double t) const
    {
        const Geometry g = geometry(w, h);
        Formation marks;
        for (const auto& dock : docks_) {
            const double x = dock.at * w;
            const double facing = x < w * (centreX_ < 0 ? .5 : centreX_) ? 1 : -1;   // towards the stage centre
            if (dock.mark == QStringLiteral("flyer")) marks.flyers.push_back({QPointF(x, g.dockY), h * (.060 + .005 * std::sin(t * 1.3)), facing, false});
            else if (dock.mark == QStringLiteral("walker")) marks.walkers.push_back({QPointF(x, g.dockY), 0, facing, false});
        }
        marks.laneY = g.laneY; marks.laneAltitude = h * .045;
        // Performers keep clear of the top line and of the flow the board
        // shows large; the rest of the board is theirs to cross.
        keepClear(marks, QStringLiteral("dance.matrix.reading"), board_.readingArea());
        if (const QRectF focus = board_.focusBox(); !focus.isEmpty()) keepClear(marks, QStringLiteral("dance.matrix.focus"), focus);
        // The board covers the stage's panels, and the song card goes into
        // the box the board keeps for it.
        cover(marks, g.area.board, g.song);
        return marks;
    }
    void submit(Frame& frame, const DesMirror& des, double w, double h, double t, double pulse, double ratio)
    {
        prepare(des, w, h, ratio);
        ease(t);
        board_.submit(frame, des, t, pulse, ratio);
        const Geometry g = geometry(w, h);
        const double k = g.area.unit;
        const qint64 now = des.now();
        const auto age = [now](qint64 stamp) { return double(now - stamp) / 1000.0; };
        int centre = -1;
        for (std::size_t r = 0; r < des.resources().size(); ++r)
            if (des.resources()[r].attrs.value(QStringLiteral("floor")).toString() == QStringLiteral("centre")) { centre = int(r); break; }
        centre_ = centre;
        // While the board lays a new model out, its own records of who holds
        // and who waits are for the old one; the floor then shows only the
        // mirror's own state, and finds each dock's resource by its key.
        const bool fresh = board_.fresh(des);
        const auto resourceOf = [&](const QString& key) {
            for (std::size_t r = 0; r < des.resources().size(); ++r) if (des.resources()[r].key == key) return int(r);
            return -1;
        };

        // The floor: the lane the deliveries cross, the stage centre they
        // share with the photographs, and the docks.
        frame.ground(QStringLiteral("dance.matrix.floor"), [&](QPainter& p) {
            p.setRenderHint(QPainter::SmoothPixmapTransform);
            const QColor white(QStringLiteral("#eaf6ff"));
            const auto ellipse = [&](QPointF c, double rx, double ry, QColor colour, double edge, double fill, double width, bool dashed = false) {
                QColor stroke = colour; stroke.setAlphaF(std::clamp(edge, 0.0, 1.0));
                QColor inside = colour; inside.setAlphaF(std::clamp(fill, 0.0, 1.0));
                QPen line(stroke, width * k); if (dashed) { line.setStyle(Qt::DashLine); line.setDashPattern({3, 2.4}); }
                p.setPen(line); p.setBrush(inside); p.drawEllipse(c, rx, ry);
            };
            // Text on the floor has a dark outline, so it reads over the
            // floor and the robots without a box behind it.
            const auto words = [&](const QString& text, QPointF centreAt, const QColor& colour, double size) {
                const auto& label = board_.words(text, size * k, colour, ratio, true);
                p.drawImage(QRectF(centreAt - QPointF(label.size.width() / 2, label.size.height() / 2), label.size), label.image);
            };
            // A ring ripples when the controller takes its token and again
            // when the token comes back.
            const auto ripples = [&](QPointF c, double rx, double ry, QColor colour, const DesMirror::Resource& resource) {
                for (const double since : {age(resource.lastTaken), age(resource.lastReleased) - 1.0}) {
                    if (since < 0 || since > .8) continue;
                    const double q = since / .8, grow = 1 + .5 * (q * q * (3 - 2 * q));
                    ellipse(c, rx * grow, ry * grow, colour, .95 * (1 - q), 0, 2.6);
                }
            };
            bool out = false;
            for (const auto& dock : docks_) if (const int r = resourceOf(dock.key); r >= 0) out = out || des.resources()[std::size_t(r)].idle <= 0;
            const double lane = out ? 1.0 : .55;
            p.setPen(Qt::NoPen); p.setBrush(QColor(99, 239, 255, int(14 * lane)));
            p.drawRect(QRectF(0, g.laneY - 11 * k, w, 22 * k));
            p.setPen(QPen(QColor(125, 228, 237, int(64 * lane)), 1.3 * k));
            p.drawLine(QPointF(0, g.laneY - 11 * k), QPointF(w, g.laneY - 11 * k)); p.drawLine(QPointF(0, g.laneY + 11 * k), QPointF(w, g.laneY + 11 * k));
            if (centre >= 0 && centreX_ >= 0) {
                const double cx = w * centreX_;
                const auto& resource = des.resources()[std::size_t(centre)];
                const bool idle = resource.up && resource.idle > 0;
                const int holder = fresh ? board_.holderOf(centre) : -1;
                const QColor colour = !idle && holder >= 0 ? board_.colourOf(DesBoard::JobNode, holder) : white;
                const QPointF middle(cx, g.laneY);
                const double swing = .5 + .5 * std::sin(t * 4);
                ellipse(middle, 78 * k, 14 * k, colour, idle ? .85 : .6 + .35 * swing, idle ? .10 : .16 + .08 * swing, idle ? 2.0 : 2.8);
                ellipse(middle, 62 * k, 11 * k, colour, idle ? .30 : .45, 0, 1.2);
                if (idle) { p.setPen(Qt::NoPen); p.setBrush(QColor(248, 253, 255, 235)); p.drawEllipse(middle, 12 * k, 4 * k); }
                else {
                    QColor arc = colour; arc.setAlphaF(.95);
                    p.setPen(QPen(arc, 3 * k, Qt::SolidLine, Qt::RoundCap)); p.setBrush(Qt::NoBrush);
                    p.drawArc(QRectF(middle - QPointF(78 * k, 14 * k), QSizeF(156 * k, 28 * k)), int(-t * 120 * 16) % (360 * 16), 70 * 16);
                }
                ripples(middle, 78 * k, 14 * k, colour, resource);
                const auto& name = board_.words(resource.label, 28 * k, white, ratio, true);
                p.drawImage(QRectF(QPointF(cx + 86 * k, g.laneY + 6 * k), name.size), name.image);
                // The parts that wait for the centre, in their own colours.
                const std::vector<QColor> waiting = fresh ? board_.waitingFor(centre) : std::vector<QColor>();
                for (std::size_t i = 0; i < waiting.size(); ++i) {
                    QColor dot = waiting[i]; dot.setAlphaF(.65 + .3 * std::sin(t * 5 + double(i)));
                    p.setPen(Qt::NoPen); p.setBrush(dot);
                    p.drawEllipse(QPointF(cx - (96 + 22 * double(i)) * k, g.laneY), 7 * k, 7 * k);
                }
            }
            for (const auto& dock : docks_) {
                const int index = resourceOf(dock.key);
                if (index < 0) continue;
                const auto& resource = des.resources()[std::size_t(index)];
                const bool home = resource.up && resource.idle > 0;
                const QPointF c(dock.at * w, g.dockY);
                ellipse(c, 50 * k, 10 * k, dock.colour, home ? .85 : .40, home ? .14 : .03, home ? 2.0 : 1.5, !home);
                ripples(c, 50 * k, 10 * k, dock.colour, resource);
                if (home) { p.setPen(Qt::NoPen); p.setBrush(QColor(248, 253, 255, 220)); p.drawEllipse(c, 8 * k, 2.6 * k); }
                // While its robot is away, the job it is in.
                const int holder = fresh ? board_.holderOf(index) : -1;
                if (holder >= 0) words(des.jobs()[std::size_t(holder)].label, c - QPointF(0, 34 * k), dock.colour, 28);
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
        result.insert(QStringLiteral("songCard"), bounds(g.song));
        result.insert(QStringLiteral("depth"), double(g.area.depth));
        return result;
    }

private:
    // Asks the performers to keep clear of the board's top line, on a stage
    // whose Formation lists such regions.
    template <typename Marks>
    static void keepClear(Marks& marks, const QString& name, const QRectF& box)
    {
        if constexpr (requires { marks.keepClear; }) marks.keepClear.push_back({name, box, true});
    }
    // Tells the stage that the board covers its panels and where its song
    // card goes, on a stage whose Formation says so.
    template <typename Marks>
    static void cover(Marks& marks, const QRectF& board, const QRectF& song)
    {
        if constexpr (requires { marks.covers; marks.songCard; }) { marks.covers.push_back(board); marks.songCard = song; }
    }
    // Where a dock stands (at) and where it goes (target), as fractions of
    // the pane's width.
    struct Dock { int resource = -1; QString key, mark; QColor colour; double at = 0, target = 0; };
    static constexpr double dockSeconds = .35;   // how long a dock takes to cover most of a move
    // The docks spread evenly under the flow of the marked resources, and
    // two neighbours stand at least half of each one's footprint apart, with a
    // gap; a row wider than the flow is centred on it and kept on the pane. A
    // dock that stood before keeps standing where it was until ease() moves it.
    void placeDocks(double w)
    {
        width_ = w;
        std::vector<Dock> before = std::move(docks_);
        docks_.clear();
        const auto marked = board_.marked();
        if (marked.empty()) return;
        const auto [x0, x1] = board_.markedSpan();
        const std::size_t n = marked.size();
        const double even = (x1 - x0) / double(n), gap = w * .02;
        std::vector<double> xs(n, 0);
        for (std::size_t i = 1; i < n; ++i)
            xs[i] = xs[i - 1] + std::max(even, w * (marked[i - 1].footprint + marked[i].footprint) / 2 + gap);
        const double first = w * marked.front().footprint / 2, last = w * marked.back().footprint / 2;
        double start = (x0 + x1) / 2 - xs.back() / 2;
        start = std::min(start, w - last - w * .01 - xs.back());
        start = std::max(start, first + w * .01);
        for (std::size_t i = 0; i < n; ++i) {
            const double target = (start + xs[i]) / w;
            const auto old = std::find_if(before.begin(), before.end(), [&](const Dock& dock) { return dock.key == marked[i].key; });
            docks_.push_back({marked[i].resource, marked[i].key, marked[i].mark, marked[i].colour, old != before.end() ? old->at : target, target});
        }
    }
    // Moves each dock towards its place, the same share of the way in the
    // same time whatever the frame rate.
    void ease(double t)
    {
        const double step = lastEase_ < 0 || t < lastEase_ ? 1e9 : t - lastEase_;
        lastEase_ = t;
        const double share = 1 - std::exp(-step / dockSeconds);
        for (auto& dock : docks_) dock.at += (dock.target - dock.at) * share;
    }

    DesBoard board_;
    std::vector<Dock> docks_;
    double centreX_ = -1;   // the stage centre's "x", or -1 while its owner has not said
    double width_ = 1, height_ = 1, lastEase_ = -1;
    int centre_ = -1;
};

} // namespace party_scene
