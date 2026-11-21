#pragma once

// The party's controller, drawn as a dance act: the board (des_board.h), which
// lays itself out from the model, and the floor in front of it. The board
// knows nothing of the party; this view gives it its place on the stage, its
// actor's name and the words it writes in Croatian, and stands the fleet on
// the floor below it.
//
// The floor follows what the model's owners declared: a resource with a
// "mark" attribute is a performer that the stage stands on the act's marks
// ("flyer" or "walker", formation.h), and gets a dock below the flow
// its track runs in, in the order the model lists them; the resource whose
// "floor" attribute is "centre" is the stage centre, a ring on the lane where
// deliveries tell their messages.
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
    // Where the act puts the board, the docks and the lane. The header and
    // the song card end at .26 of the height and the queue starts at .93.
    struct Geometry { DesBoard::Area area; double dockY = 0, laneY = 0; };
    static Geometry geometry(double w, double h)
    {
        Geometry g;
        g.area.board = QRectF(w * .012, h * .262, w * .976, h * .488);
        // The fleet's robots stand on docks below their flow, so that flow
        // ends above their heads.
        g.area.dockedBottom = h * .655;
        g.area.unit = std::max(.3, std::min(h / 1600.0, w / 1960.0));
        g.area.depth = groundDepth(g.area.board.bottom() / h);
        g.dockY = h * .775; g.laneY = h * .83;
        return g;
    }
    void prepare(const DesMirror& des, double w, double h, double ratio)
    {
        board_.prepare(des, geometry(w, h).area, ratio);
        placeDocks(w);
    }
    // The fleet stands on its docks, and deliveries cross below them.
    Formation formation(double w, double h, double t) const
    {
        const Geometry g = geometry(w, h);
        Formation marks;
        for (const auto& dock : docks_) {
            const double facing = dock.x < w / 2 ? 1 : -1;   // towards the stage centre
            if (dock.mark == QStringLiteral("flyer")) marks.flyers.push_back({QPointF(dock.x, g.dockY), h * (.060 + .005 * std::sin(t * 1.3)), facing, false});
            else if (dock.mark == QStringLiteral("walker")) marks.walkers.push_back({QPointF(dock.x, g.dockY), 0, facing, false});
        }
        marks.laneY = g.laneY; marks.laneAltitude = h * .045;
        // Performers keep clear of the top line and of the flow the board
        // shows large; the rest of the board is theirs to cross.
        keepClear(marks, QStringLiteral("dance.matrix.reading"), board_.readingArea());
        if (const QRectF focus = board_.focusBox(); !focus.isEmpty()) keepClear(marks, QStringLiteral("dance.matrix.focus"), focus);
        return marks;
    }
    void submit(Frame& frame, const DesMirror& des, double w, double h, double t, double pulse, double ratio)
    {
        prepare(des, w, h, ratio);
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
            const auto words = [&](const QString& text, QPointF centreAt, const QColor& colour, double size) {
                const auto& label = board_.words(text, size * k, colour, ratio);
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
            if (centre >= 0) {
                const auto& resource = des.resources()[std::size_t(centre)];
                const bool idle = resource.up && resource.idle > 0;
                const int holder = fresh ? board_.holderOf(centre) : -1;
                const QColor colour = !idle && holder >= 0 ? board_.colourOf(DesBoard::JobNode, holder) : white;
                const QPointF middle(w / 2, g.laneY);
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
                const auto& name = board_.words(resource.label, 19 * k, white, ratio);
                p.drawImage(QRectF(QPointF(w / 2 + 86 * k, g.laneY + 6 * k), name.size), name.image);
                // The parts that wait for the centre, in their own colours.
                const std::vector<QColor> waiting = fresh ? board_.waitingFor(centre) : std::vector<QColor>();
                for (std::size_t i = 0; i < waiting.size(); ++i) {
                    QColor dot = waiting[i]; dot.setAlphaF(.65 + .3 * std::sin(t * 5 + double(i)));
                    p.setPen(Qt::NoPen); p.setBrush(dot);
                    p.drawEllipse(QPointF(w / 2 - (96 + 22 * double(i)) * k, g.laneY), 7 * k, 7 * k);
                }
            }
            for (const auto& dock : docks_) {
                const int index = resourceOf(dock.key);
                if (index < 0) continue;
                const auto& resource = des.resources()[std::size_t(index)];
                const bool home = resource.up && resource.idle > 0;
                const QPointF c(dock.x, g.dockY);
                ellipse(c, 50 * k, 10 * k, dock.colour, home ? .85 : .40, home ? .14 : .03, home ? 2.0 : 1.5, !home);
                ripples(c, 50 * k, 10 * k, dock.colour, resource);
                if (home) { p.setPen(Qt::NoPen); p.setBrush(QColor(248, 253, 255, 220)); p.drawEllipse(c, 8 * k, 2.6 * k); }
                // While its robot is away, the job it is in.
                const int holder = fresh ? board_.holderOf(index) : -1;
                if (holder >= 0) words(des.jobs()[std::size_t(holder)].label, c - QPointF(0, 26 * k), dock.colour.lighter(130), 18);
            }
        });
    }
    QJsonObject status() const
    {
        QJsonObject result = board_.status();
        QJsonArray docks;
        for (const auto& dock : docks_)
            docks.append(QJsonObject{{QStringLiteral("key"), dock.key}, {QStringLiteral("mark"), dock.mark}, {QStringLiteral("x"), dock.x}});
        result.insert(QStringLiteral("docks"), docks);
        result.insert(QStringLiteral("centre"), centre_);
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
    struct Dock { int resource = -1; QString key, mark; QColor colour; double x = 0; };
    // The docks spread evenly under the flow of the marked resources, at
    // least a robot's width apart.
    void placeDocks(double w)
    {
        docks_.clear();
        const auto marked = board_.marked();
        if (marked.empty()) return;
        auto [x0, x1] = board_.markedSpan();
        const double n = double(marked.size()), least = w * .14;
        if ((x1 - x0) / n < least) {
            const double middle = (x0 + x1) / 2, half = least * n / 2;
            x0 = std::max(w * .02, middle - half); x1 = std::min(w * .98, x0 + 2 * half);
        }
        for (std::size_t i = 0; i < marked.size(); ++i)
            docks_.push_back({marked[i].resource, marked[i].key, marked[i].mark, marked[i].colour, x0 + (x1 - x0) * (double(i) + .5) / n});
    }

    DesBoard board_;
    std::vector<Dock> docks_;
    int centre_ = -1;
};

} // namespace party_scene
