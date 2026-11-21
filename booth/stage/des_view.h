#pragma once

// The party's discrete-event controller, drawn as an act. The board is the
// controller's own net: a circle is a job, a diamond a resource, a small ring an
// input, a chevron an output and a bar a rule. A dot inside a circle, diamond or
// ring is that place's token, so the board always shows the marking the rule
// base reads. When a rule fires, dots run from the places it read into its bar
// and on to the jobs it starts, the resources it releases and the outputs it
// produces. The line at the top reads the fired rule's row of F and column of S
// in words, and the column on the right holds the matrices themselves, with
// one column per rule.
//
// The fleet's robots are resources of the model, so the act's marks stand each
// of them on its own dock below the board. A robot that the controller sends on
// a delivery leaves its dock, and the stage centre it tells its message at is
// the ring on the floor.
//
// Nothing here changes the controller: every frame reads its elements, their
// time stamps and its event log.
//
// The board is drawn once into two images, one with every element unlit and
// one with every element lit, and again only when the model's structure or the
// window's size changes. A frame draws the unlit image, copies the lit image's
// patch over each element that is lit now, and adds the moving dots.
#include "agent/discrete_events.h"
#include "formation.h"
#include "demo/party_scene.h"

#include <QFontMetricsF>
#include <QHash>
#include <QImage>
#include <QJsonArray>
#include <QJsonObject>
#include <QPainter>
#include <QPolygonF>

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

namespace party_scene {

class DesView {
public:
    // The board is laid out in its own units, 1000 wide and 331 high.
    static constexpr double boardWidth = 1000, boardHeight = 331;
    struct Geometry { QRectF board; double k = 1, dockY = 0, laneY = 0; };   // k: window pixels per board unit
    static Geometry geometry(double w, double h)
    {
        Geometry g;
        g.k = std::max(.05, std::min(w * .96 / boardWidth, h * .390 / boardHeight));
        // The board ends above the docks, wherever its width lets it begin.
        g.board = QRectF((w - boardWidth * g.k) / 2, h * .664 - boardHeight * g.k, boardWidth * g.k, boardHeight * g.k);
        g.dockY = h * .775; g.laneY = h * .83;
        return g;
    }
    struct Robot { const char* name; const char* colour; double dock; bool stands; };   // stands: the stage puts it on its mark
    static const std::array<Robot, 4>& robots()
    {
        static const std::array<Robot, 4> all{{{"EagleRed", "#d9534f", .12, true}, {"VIV", "#f17c75", .70, true},
                                               {"Navines", "#729bef", .82, true}, {"MORUS", "#ffbd70", .93, false}}};
        return all;
    }
    // The fleet stands on its docks, and deliveries cross below them.
    Formation formation(double w, double h, double t) const
    {
        const Geometry g = geometry(w, h);
        Formation marks;
        marks.walkers = {{QPointF(w * robots()[1].dock, g.dockY), 0, -1, false}, {QPointF(w * robots()[2].dock, g.dockY), 0, -1, false}};
        marks.flyers = {{QPointF(w * robots()[0].dock, g.dockY), h * (.060 + .005 * std::sin(t * 1.3)), 1, false}};
        marks.laneY = g.laneY; marks.laneAltitude = h * .045;
        return marks;
    }
    // Builds the layout and both images when the model or the size changed.
    void prepare(const qtra::DesMirror& des, double w, double h, double ratio)
    {
        const Geometry g = geometry(w, h);
        const QSize pixels(std::max(1, qRound(g.board.width() * ratio)), std::max(1, qRound(g.board.height() * ratio)));
        if (des.structure() == structure_ && pixels == dim_.size() && built_) return;
        structure_ = des.structure(); built_ = true;
        layout(des);
        scale_ = pixels.width() / boardWidth;
        dim_ = QImage(pixels, QImage::Format_ARGB32_Premultiplied); lit_ = QImage(pixels, QImage::Format_ARGB32_Premultiplied);
        paint(des, dim_, false); paint(des, lit_, true);
        patches_.clear(); ++builds_;
    }
    void submit(Frame& frame, const qtra::DesMirror& des, double w, double h, double t, double pulse, double ratio)
    {
        prepare(des, w, h, ratio);
        const Geometry g = geometry(w, h);
        const double k = g.k;
        const qint64 now = des.now();
        const auto age = [now](qint64 stamp) { return double(now - stamp) / 1000.0; };
        const auto place = [&](QPointF board) { return g.board.topLeft() + board * k; };

        // How lit each element is now.
        levels_.assign(nodes_.size(), 0);
        for (std::size_t i = 0; i < nodes_.size(); ++i) {
            const Node& node = nodes_[i];
            double level = 0;
            switch (node.kind) {
            case JobNode: {
                const auto& job = des.jobs()[std::size_t(node.index)];
                // A job in progress glows once its dot has arrived; a finished
                // job whose next rule still waits blinks.
                if (!job.active.empty()) level = smooth((age(job.lastStarted) - arrives) / .25) * (.84 + .16 * std::sin(t * 3.1 + double(i)));
                else if (!job.done.empty()) level = .45 + .35 * (.5 + .5 * std::sin(t * 7));
                break;
            }
            case ResourceNode: {
                const auto& resource = des.resources()[std::size_t(node.index)];
                if (resource.up && resource.idle > 0) level = .94 * smooth((age(resource.lastReleased) - arrives) / .25);
                break;
            }
            case InputNode: {
                const auto& input = des.inputs()[std::size_t(node.index)];
                if (input.condition()) level = input.on ? .95 : 0;
                else if (!input.waiting.empty()) level = .6 + .4 * (.5 + .5 * std::sin(t * 6));
                else level = 1 - age(input.lastPosted) / .45;
                break;
            }
            case OutputNode: {
                const double since = age(des.outputs()[std::size_t(node.index)].lastEmitted) - arrives;
                level = since < 0 ? 0 : 1 - since / 1.6;
                break;
            }
            case RuleNode: level = flash(age(des.rules()[std::size_t(node.index)].lastFired)); break;
            }
            levels_[i] = std::clamp(level, 0.0, 1.0) * (.9 + .1 * std::clamp(pulse, 0.0, 1.0));
        }
        // Which job's part holds each resource.
        holder_.assign(des.resources().size(), -1);
        for (std::size_t j = 0; j < des.jobs().size(); ++j) {
            const auto& job = des.jobs()[j];
            for (const auto* tokens : {&job.active, &job.done}) for (const auto& token : *tokens) for (const auto& key : token.holds) {
                const int resource = indexOf(des.resources(), key);
                if (resource >= 0) holder_[std::size_t(resource)] = int(j);
            }
        }
        const Reading reading = read(des, now);
        flying_ = 0;

        frame.add(QStringLiteral("dance.matrix.board"), groundDepth(g.board.bottom() / h), [&](QPainter& p) {
            p.setRenderHint(QPainter::SmoothPixmapTransform);
            const auto patch = [&](const QRectF& board, double opacity) {
                if (opacity <= .02 || board.isEmpty()) return;
                p.setOpacity(std::min(1.0, opacity));
                p.drawImage(QRectF(place(board.topLeft()), board.size() * k), lit_, QRectF(board.topLeft() * scale_, board.size() * scale_));
            };
            p.drawImage(g.board, dim_);
            for (std::size_t i = 0; i < nodes_.size(); ++i) { patch(nodes_[i].glyph, levels_[i]); patch(nodes_[i].text, levels_[i]); }
            // The scene's condition has a lamp beside each rule that reads it.
            if (awake_ >= 0) for (const auto& lamp : lamps_) patch(lamp, levels_[std::size_t(awake_)]);

            // The matrices: a fired rule's column, and the vectors beside the blocks.
            for (std::size_t i = 0; i < des.rules().size() && i < grid_.columns.size(); ++i)
                patch(grid_.columns[i], flash(age(des.rules()[i].lastFired)));
            p.setOpacity(1); p.setPen(Qt::NoPen);
            const auto mark = [&](int block, std::size_t row, double opacity, const QColor& colour) {
                if (opacity <= .03) return;
                QColor ink = colour; ink.setAlphaF(std::min(1.0, opacity)); p.setBrush(ink);
                p.drawRect(QRectF(place(QPointF(grid_.left - 3.6, grid_.top[std::size_t(block)] + (double(row) + .14) * grid_.pitchY)),
                                  QSizeF(2.4 * k, grid_.pitchY * .72 * k)));
            };
            const QColor white(QStringLiteral("#eaf6ff"));
            const auto vc = des.vc(), rc = des.rc(), u = des.u();
            for (std::size_t j = 0; j < vc.size(); ++j) mark(0, j, vc[j] ? .9 : 0, white);
            for (std::size_t j = 0; j < rc.size(); ++j) mark(1, j, rc[j] ? .9 : 0, white);
            for (std::size_t j = 0; j < u.size(); ++j) mark(2, j, u[j] ? .9 : 0, white);
            const double step = flash(age(des.lastFiredAt()));
            for (std::size_t j = 0; j < des.lastVs().size(); ++j) mark(4, j, des.lastVs()[j] ? step : 0, white);
            for (std::size_t j = 0; j < des.lastRs().size(); ++j) mark(5, j, des.lastRs()[j] ? step : 0, white);
            for (std::size_t j = 0; j < des.lastY().size(); ++j) mark(6, j, des.lastY()[j] ? step : 0, white);

            // A dotted line ties a held resource to the job that holds it, and
            // a job in progress turns an arc around its circle.
            for (std::size_t r = 0; r < holder_.size(); ++r) {
                const int job = holder_[r] < 0 ? -1 : jobNode_[std::size_t(holder_[r])], resource = resourceNode_[r];
                if (job < 0 || resource < 0) continue;
                QColor ink = nodes_[std::size_t(resource)].colour; ink.setAlphaF(.55);
                p.setPen(QPen(ink, 1.1 * k, Qt::DotLine, Qt::RoundCap)); p.setBrush(Qt::NoBrush);
                p.drawLine(place(nodes_[std::size_t(resource)].at), place(nodes_[std::size_t(job)].at));
            }
            for (std::size_t i = 0; i < nodes_.size(); ++i) {
                const Node& node = nodes_[i];
                if (node.kind == JobNode && !des.jobs()[std::size_t(node.index)].active.empty() && levels_[i] > .3) {
                    const double radius = (node.size + 2.4) * k;
                    QColor ink = node.colour; ink.setAlphaF(.9);
                    p.setPen(QPen(ink, 1.3 * k, Qt::SolidLine, Qt::RoundCap)); p.setBrush(Qt::NoBrush);
                    const QPointF centre = place(node.at);
                    p.drawArc(QRectF(centre.x() - radius, centre.y() - radius, 2 * radius, 2 * radius), int(-t * 140 * 16 + double(i) * 700) % (360 * 16), 100 * 16);
                } else if (node.kind == ResourceNode && !des.resources()[std::size_t(node.index)].up) {
                    // Out of service: struck through.
                    p.setPen(QPen(QColor(255, 122, 107, 210), 1.5 * k, Qt::SolidLine, Qt::RoundCap));
                    const QPointF centre = place(node.at); const double reach = (node.size + 1.5) * k;
                    p.drawLine(centre + QPointF(-reach, reach), centre + QPointF(reach, -reach));
                }
            }

            // The dots of the rules that fired a moment ago: into the bar, then
            // out of it.
            p.setPen(Qt::NoPen);
            for (const auto& arc : arcs_) {
                const Node& rule = nodes_[std::size_t(arc.rule)];
                const double since = age(des.rules()[std::size_t(rule.index)].lastFired);
                const double along = arc.into ? since / gathers : (since - gathers) / (arrives - gathers);
                if (along < 0 || along >= 1) continue;
                ++flying_;
                for (int tail = 3; tail >= 0; --tail) {
                    const QPointF at = place(pointAlong(arc, smooth(std::max(0.0, along - tail * .055))));
                    QColor ink = tail ? rule.colour : QColor(QStringLiteral("#f8fdff"));
                    ink.setAlphaF(tail ? .34 - tail * .08 : 1.0); p.setBrush(ink);
                    const double radius = (tail ? 4.2 - tail * .6 : 2.7) * k;
                    p.drawEllipse(at, radius, radius);
                }
            }
            for (std::size_t i = 0; i < nodes_.size(); ++i) {
                if (nodes_[i].kind != RuleNode) continue;
                const double since = age(des.rules()[std::size_t(nodes_[i].index)].lastFired) - gathers;
                if (since < 0 || since > .6) continue;
                QColor ink = nodes_[i].colour; ink.setAlphaF(.7 * (1 - since / .6));
                p.setPen(QPen(ink, 1.2 * k)); p.setBrush(Qt::NoBrush);
                const double radius = (5 + 22 * smooth(since / .6)) * k;
                p.drawEllipse(place(nodes_[i].at), radius, radius);
            }

            // Counters of the parts that left, and of the controller's steps.
            p.setOpacity(1);
            for (const auto& node : nodes_)
                if (node.kind == OutputNode) number(p, place(node.count), qint64(des.outputs()[std::size_t(node.index)].count), 8.5 * k, ratio, node.centred);
            number(p, place(QPointF(grid_.left + 35, 23)), qint64(des.steps()), 11 * k, ratio, false);

            // The reading line: the rule that fired, or the rule base itself.
            const double shown = reading.text.isEmpty() ? 0 : smooth(reading.age / .2) * smooth((readingSeconds - reading.age) / .8);
            patch(equation_, 1 - shown);
            if (shown > .02) {
                const Patch& line = sentence(reading, 17 * k, 792 * k, ratio);
                p.setOpacity(shown);
                p.drawImage(QRectF(place(QPointF(18, 9)), line.size), line.image);
            }
            p.setOpacity(1);
        });

        // The floor: the lane the deliveries cross, the stage centre they share
        // with the photographs, the places where they wait for it, and the docks.
        frame.ground(QStringLiteral("dance.matrix.floor"), [&](QPainter& p) {
            p.setRenderHint(QPainter::SmoothPixmapTransform);
            const QColor white(QStringLiteral("#eaf6ff")), orange(QStringLiteral("#ff8a42"));
            const auto ring = [&](QPointF centre, double rx, double ry, const QColor& colour, double strength, bool token) {
                QColor edge = colour; edge.setAlphaF(.30 + .60 * strength);
                QColor fill = colour; fill.setAlphaF(.05 + .13 * strength);
                p.setPen(QPen(edge, (1.3 + strength) * k)); p.setBrush(fill); p.drawEllipse(centre, rx, ry);
                if (token) { p.setPen(Qt::NoPen); p.setBrush(QColor(248, 253, 255, int(235 * strength))); p.drawEllipse(centre, rx * .16, ry * .32); }
            };
            const auto words = [&](const QString& text, QPointF centre, const QColor& colour) {
                const Patch& label = patchOf(text, 9.5 * k, colour, ratio);
                p.drawImage(QRectF(centre - QPointF(label.size.width() / 2, label.size.height() / 2), label.size), label.image);
            };
            p.setPen(QPen(QColor(125, 228, 237, 56), 1.3 * k)); p.drawLine(QPointF(0, g.laneY), QPointF(w, g.laneY));
            const int centre = indexOf(des.resources(), QStringLiteral("centre"));
            if (centre >= 0) {
                const auto& resource = des.resources()[std::size_t(centre)];
                const bool idle = resource.up && resource.idle > 0;
                QColor colour = white;
                if (!idle && holder_[std::size_t(centre)] >= 0) {
                    const int node = jobNode_[std::size_t(holder_[std::size_t(centre)])];
                    if (node >= 0) colour = nodes_[std::size_t(node)].colour;
                }
                ring(QPointF(w / 2, g.laneY), 58 * k, 11 * k, colour, idle ? .75 : .55 + .35 * std::sin(t * 4), idle);
                words(resource.label, QPointF(w / 2 + 58 * k + 8 * k, g.laneY + 13 * k) + QPointF(patchOf(resource.label, 9.5 * k, white, ratio).size.width() / 2, 0), white);
                // Robots that have arrived and wait for the centre.
                int waiting = 0;
                for (const auto& robot : robots()) {
                    const int job = indexOf(des.jobs(), QStringLiteral("arrive.") + QLatin1String(robot.name));
                    if (job >= 0) waiting += int(des.jobs()[std::size_t(job)].done.size());
                }
                for (int slot = 0; slot < 3; ++slot) {
                    const double x = w * .5 * (1.0 - .30 * (slot + 1));
                    QColor ink = orange; ink.setAlphaF(slot < waiting ? .55 + .35 * std::sin(t * 5 + slot) : .22);
                    p.setPen(QPen(ink, 1.6 * k, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin)); p.setBrush(Qt::NoBrush);
                    p.drawPolyline(QPolygonF{QPointF(x - 5 * k, g.laneY - 6 * k), QPointF(x + 4 * k, g.laneY), QPointF(x - 5 * k, g.laneY + 6 * k)});
                }
            }
            for (const auto& robot : robots()) {
                const QString name = QLatin1String(robot.name);
                const int resource = indexOf(des.resources(), QStringLiteral("robot.") + name);
                if (resource < 0) continue;
                const auto& dock = des.resources()[std::size_t(resource)];
                const bool home = dock.up && dock.idle > 0;
                const QColor colour(QLatin1String(robot.colour));
                const QPointF centre(w * robot.dock, g.dockY);
                ring(centre, 44 * k, 9 * k, colour, home ? .8 : .12, false);
                // While the robot is away, the job it is in. The stage names a
                // robot that stands on its dock; MORUS has no figure there.
                if (holder_[std::size_t(resource)] >= 0) words(des.jobs()[std::size_t(holder_[std::size_t(resource)])].label, centre - QPointF(0, 21 * k), white);
                else if (!robot.stands) words(name, centre - QPointF(0, 21 * k), colour);
            }
        });
    }
    QJsonObject status() const
    {
        QJsonArray lit, unplaced = QJsonArray::fromStringList(unplaced_);
        static const char* const kinds[] = {"job", "resource", "input", "output", "rule"};
        for (std::size_t i = 0; i < nodes_.size() && i < levels_.size(); ++i)
            if (levels_[i] > .5) lit.append(QLatin1String(kinds[nodes_[i].kind]) + QLatin1Char(':') + nodes_[i].key);
        return {{QStringLiteral("placed"), int(nodes_.size())}, {QStringLiteral("arcs"), int(arcs_.size())},
                {QStringLiteral("unplaced"), unplaced}, {QStringLiteral("builds"), builds_},
                {QStringLiteral("image"), QJsonArray{dim_.width(), dim_.height()}},
                {QStringLiteral("matrix"), QJsonArray{int(grid_.columns.size()), grid_.rows}},
                {QStringLiteral("lit"), lit}, {QStringLiteral("flying"), flying_},
                {QStringLiteral("reading"), lastReading_}, {QStringLiteral("readingRule"), lastReadingKey_}};
    }

private:
    enum Kind : quint8 { JobNode, ResourceNode, InputNode, OutputNode, RuleNode };
    enum Side : quint8 { NoLabel, Above, Below, Left, Right, AboveLine };
    struct Node {
        Kind kind = JobNode;
        int index = -1;            // in the controller's vector of its kind
        QString key, label;
        QPointF at;                // board units
        double size = 5.5;         // radius, half diagonal, or a bar's height
        QColor colour;
        Side side = NoLabel;
        double gap = 0;            // extra distance between the glyph and its label
        QRectF glyph, text;        // the lit image's patches for this element
        QPointF count;             // where an output's counter stands
        bool centred = false;      // the counter is centred on that point
    };
    // An arc of the net: a place a rule reads (into) or one it marks.
    struct Arc { int rule = -1, place = -1; bool into = true; QPolygonF path; std::vector<double> reach; };
    struct Head { QString text; QPointF at; };
    struct Grid {
        double left = 846, width = 144, pitchX = 2.5, pitchY = 2;
        std::array<double, 7> top{};        // v_c, r_c, u, x, v_s, r_s, y
        std::vector<QRectF> columns;        // one per rule, over every block
        int rows = 0;
    };
    struct Patch { QImage image; QSizeF size; };
    struct Run { QString text; QColor colour; bool lowered = false; };
    struct Reading { QString key, text; std::vector<Run> runs; double age = 1e9; };

    // Seconds after a rule fires at which its dots reach the bar and then the
    // places it marks, and for how long its sentence stays.
    static constexpr double gathers = .30, arrives = .78, readingSeconds = 6.0;
    static double smooth(double x) { x = std::clamp(x, 0.0, 1.0); return x * x * (3 - 2 * x); }
    static double flash(double since) { return std::clamp(since < gathers ? since / gathers * .5 : 1 - (since - gathers) / 1.1, 0.0, 1.0); }
    template <typename Elements>
    static int indexOf(const Elements& elements, const QString& key)
    {
        for (std::size_t i = 0; i < elements.size(); ++i) if (elements[i].key == key) return int(i);
        return -1;
    }
    static QFont font(int pixels, bool bold = true)
    {
        QFont result(QStringLiteral("DejaVu Sans"));
        result.setPixelSize(pixels); result.setWeight(bold ? QFont::DemiBold : QFont::Normal);
        return result;
    }
    static QColor paper() { return QColor(8, 14, 28); }

    // Where each element of the stage's and the dance's model stands. An
    // element this table does not name still has its rows and columns in the
    // matrices and its sentence in the reading line; status lists it.
    void layout(const qtra::DesMirror& des)
    {
        nodes_.clear(); arcs_.clear(); lamps_.clear(); heads_.clear(); unplaced_.clear(); awake_ = -1;
        const QColor cyan(QStringLiteral("#63efff")), pink(QStringLiteral("#ff6bc9")), yellow(QStringLiteral("#ffd166")),
            purple(QStringLiteral("#9d94ff")), orange(QStringLiteral("#ff8a42")), green(QStringLiteral("#5fe08a")), white(QStringLiteral("#eaf6ff"));
        const auto add = [&](Kind kind, const QString& key, double x, double y, const QColor& colour, Side side = NoLabel,
                             double size = 5.5, double gap = 0, const QString& label = QString()) {
            int index = -1; QString name;
            switch (kind) {
            case JobNode: index = indexOf(des.jobs(), key); if (index >= 0) name = des.jobs()[std::size_t(index)].label; break;
            case ResourceNode: index = indexOf(des.resources(), key); if (index >= 0) name = des.resources()[std::size_t(index)].label; break;
            case InputNode: index = indexOf(des.inputs(), key); if (index >= 0) name = des.inputs()[std::size_t(index)].label; break;
            case OutputNode: index = indexOf(des.outputs(), key); if (index >= 0) name = des.outputs()[std::size_t(index)].label; break;
            case RuleNode: index = indexOf(des.rules(), key); break;
            }
            if (index < 0) return;
            Node node; node.kind = kind; node.index = index; node.key = key; node.at = QPointF(x, y); node.colour = colour;
            node.side = side; node.size = size; node.gap = gap; node.label = label.isNull() ? name : label;
            nodes_.push_back(std::move(node));
        };
        const auto job = [&](const QString& key, double x, double y, const QColor& c, Side side = Above, double size = 5.5, double gap = 0) { add(JobNode, key, x, y, c, side, size, gap); };
        const auto resource = [&](const QString& key, double x, double y, const QColor& c, Side side = Below, double gap = 0) { add(ResourceNode, key, x, y, c, side, 6, gap); };
        const auto input = [&](const QString& key, double x, double y, const QColor& c, Side side = AboveLine, double size = 3.2, const QString& label = QString()) { add(InputNode, key, x, y, c, side, size, 0, label); };
        const auto output = [&](const QString& key, double x, double y, const QColor& c, Side side = Above) { add(OutputNode, key, x, y, c, side, 4.2); };
        const auto rule = [&](const QString& key, double x, double y, const QColor& c, double height = 13) { add(RuleNode, key, x, y, c, NoLabel, height); };
        const auto lamp = [&](double x, double y) { lamps_.push_back(QRectF(x - 4.4, y - 4.4, 8.8, 8.8)); };

        // The fleet: one track per robot, from its dock around through the
        // three jobs of a delivery and back. /dostava and the playlist's news
        // run down across the tracks; the stage centre stands under them, with
        // one rail to the rules that take it and one from those that release it.
        input(QStringLiteral("delivery"), 190, 64, orange, Above);
        input(QStringLiteral("news"), 244, 64, orange, Above, 3.2, QStringLiteral("nova pjesma\nili želja"));
        if (indexOf(des.inputs(), QStringLiteral("news")) >= 0) lamp(257, 64);
        if (indexOf(des.rules(), QStringLiteral("called.VIV")) >= 0) {
            heads_.push_back({QStringLiteral("/robot"), QPointF(145, 66)});
            heads_.push_back({QStringLiteral("dolazi"), QPointF(292, 66)});
            heads_.push_back({QStringLiteral("javlja"), QPointF(404, 66)});
            heads_.push_back({QStringLiteral("odlazi"), QPointF(524, 66)});
        }
        for (int k = 0; k < 4; ++k) {
            const QString name = QLatin1String(robots()[std::size_t(k)].name);
            const QColor colour(QLatin1String(robots()[std::size_t(k)].colour));
            const double y = 78 + 16 * k;
            resource(QStringLiteral("robot.") + name, 106, y, colour, Left);
            input(QStringLiteral("call.") + name, 138, y, colour, NoLabel, 2.6);
            rule(QStringLiteral("called.") + name, 150, y, colour, 11);
            rule(QStringLiteral("carry.") + name, 190, y, colour, 11);
            rule(QStringLiteral("brings.") + name, 244, y, colour, 11);
            job(QStringLiteral("arrive.") + name, 292, y, colour, NoLabel);
            rule(QStringLiteral("tells.") + name, 344, y, colour, 11);
            job(QStringLiteral("tell.") + name, 404, y, colour, NoLabel);
            rule(QStringLiteral("leaves.") + name, 464, y, colour, 11);
            job(QStringLiteral("leave.") + name, 524, y, colour, NoLabel);
            rule(QStringLiteral("home.") + name, 580, y, colour, 11);
        }
        output(QStringLiteral("deliveries"), 636, 102, orange, Right);
        resource(QStringLiteral("centre"), 404, 145, white, Below);
        input(QStringLiteral("photo"), 212, 178, yellow);
        rule(QStringLiteral("photo.begin"), 344, 178, yellow);
        job(QStringLiteral("showing"), 404, 178, yellow, Below);
        rule(QStringLiteral("photo.end"), 464, 178, yellow);
        output(QStringLiteral("photos"), 524, 178, yellow, Right);
        if (indexOf(des.rules(), QStringLiteral("photo.begin")) >= 0) lamp(332, 187);
        input(QStringLiteral("awake"), 752, 102, white, Below, 4.2);

        // Captions and speech.
        input(QStringLiteral("cue"), 26, 210, cyan);
        input(QStringLiteral("aside"), 26, 226, cyan);
        rule(QStringLiteral("caption.cue"), 84, 210, cyan, 11);
        rule(QStringLiteral("caption.aside"), 84, 226, cyan, 11);
        if (indexOf(des.rules(), QStringLiteral("caption.aside")) >= 0) lamp(72, 234);
        job(QStringLiteral("caption"), 138, 218, cyan);
        rule(QStringLiteral("caption.end"), 188, 218, cyan);
        output(QStringLiteral("captions"), 222, 218, cyan);
        resource(QStringLiteral("band"), 138, 239, cyan);
        input(QStringLiteral("say"), 26, 282, purple);
        rule(QStringLiteral("say.begin"), 84, 282, purple);
        job(QStringLiteral("speaking"), 138, 282, purple);
        rule(QStringLiteral("say.end"), 188, 282, purple);
        output(QStringLiteral("speeches"), 222, 282, purple);
        resource(QStringLiteral("voice"), 138, 303, purple);

        // The countdown, which ends at zero or is cut short, and the confetti.
        input(QStringLiteral("countdown"), 262, 218, pink);
        rule(QStringLiteral("count.begin"), 342, 218, pink);
        job(QStringLiteral("counting"), 386, 218, pink);
        resource(QStringLiteral("dial"), 386, 239, pink);
        input(QStringLiteral("zero"), 436, 195, pink, Right, 2.6);
        rule(QStringLiteral("count.zero"), 436, 210, pink, 11);
        rule(QStringLiteral("count.cut"), 436, 226, pink, 11);
        input(QStringLiteral("cut"), 458, 226, pink, Right, 2.6);
        job(QStringLiteral("finale"), 486, 210, pink);
        rule(QStringLiteral("count.end"), 526, 210, pink);
        output(QStringLiteral("countdowns"), 548, 210, pink);
        input(QStringLiteral("confetti"), 262, 282, yellow);
        rule(QStringLiteral("fire"), 342, 282, yellow);
        job(QStringLiteral("volley"), 386, 282, yellow);
        rule(QStringLiteral("reload"), 436, 282, yellow);
        output(QStringLiteral("volleys"), 470, 282, yellow);
        resource(QStringLiteral("cannons"), 386, 303, yellow);

        // The acts share the floor: one row each between the floor's two rails.
        static const QStringList acts{QStringLiteral("disco"), QStringLiteral("streamers"), QStringLiteral("conga"),
            QStringLiteral("stadium"), QStringLiteral("kolo"), QStringLiteral("tram"), QStringLiteral("matrix")};
        input(QStringLiteral("dance"), 626, 202, purple, Left);
        output(QStringLiteral("acts"), 666, 202, purple, Right);
        for (int k = 0; k < acts.size(); ++k) {
            const double y = 215 + 11.5 * k;
            rule(acts[k] + QStringLiteral(".on"), 626, y, purple, 8);
            job(QStringLiteral("act.") + acts[k], 646, y, purple, Left, 3.8, 23);
            rule(acts[k] + QStringLiteral(".off"), 666, y, purple, 8);
        }
        resource(QStringLiteral("floor"), 646, 302, purple, Right, 18);

        // Spotify takes one transport command at a time.
        static const std::array<std::array<QString, 2>, 3> transport{{{QStringLiteral("pause"), QStringLiteral("pausing")},
            {QStringLiteral("next"), QStringLiteral("skipping")}, {QStringLiteral("previous"), QStringLiteral("returning")}}};
        for (std::size_t k = 0; k < transport.size(); ++k) {
            const double y = 222 + 20 * double(k);
            input(transport[k][0], 732, y, green);
            rule(transport[k][0] + QStringLiteral(".begin"), 776, y, green, 11);
            job(transport[k][1], 794, y, green, NoLabel, 4.5);
            rule(transport[k][0] + QStringLiteral(".end"), 812, y, green, 11);
        }
        resource(QStringLiteral("spotify"), 794, 288, green);
        output(QStringLiteral("transport"), 812, 201, green, Left);

        // Patches, counters and the index from the model to its nodes.
        const QFont labels = font(9);
        const QFontMetricsF metrics(labels);
        jobNode_.assign(des.jobs().size(), -1); resourceNode_.assign(des.resources().size(), -1);
        inputNode_.assign(des.inputs().size(), -1); outputNode_.assign(des.outputs().size(), -1); ruleNode_.assign(des.rules().size(), -1);
        for (std::size_t i = 0; i < nodes_.size(); ++i) {
            Node& node = nodes_[i];
            const double margin = node.size < 5 ? 1.6 : 2.4;
            node.glyph = node.kind == RuleNode ? QRectF(node.at.x() - 1.4 - margin, node.at.y() - node.size / 2 - margin, 2.8 + 2 * margin, node.size + 2 * margin)
                : QRectF(node.at.x() - node.size - margin, node.at.y() - node.size - margin, 2 * (node.size + margin), 2 * (node.size + margin));
            const QRectF box = labelBox(node, metrics);
            node.text = box.isEmpty() ? QRectF() : box.adjusted(-1, -1, 1, 1);
            if (node.kind == OutputNode) {
                // After a label beside the chevron; otherwise under the chevron.
                node.centred = node.side != Right;
                node.count = node.side == Right ? QPointF(box.right() + 5, node.at.y()) : QPointF(node.at.x() + (node.side == Left ? 10 : 0), node.at.y() + (node.side == Left ? 0 : 12));
                if (node.side == Left) node.centred = false;
            }
            (node.kind == JobNode ? jobNode_ : node.kind == ResourceNode ? resourceNode_ : node.kind == InputNode ? inputNode_
                : node.kind == OutputNode ? outputNode_ : ruleNode_)[std::size_t(node.index)] = int(i);
            if (node.kind == InputNode && node.key == QStringLiteral("awake")) awake_ = int(i);
        }
        const auto missing = [&](const auto& elements, const std::vector<int>& placed, const char* kind) {
            for (std::size_t i = 0; i < elements.size(); ++i)
                if (placed[i] < 0) unplaced_ << QLatin1String(kind) + QLatin1Char(':') + elements[i].key;
        };
        missing(des.jobs(), jobNode_, "job"); missing(des.resources(), resourceNode_, "resource"); missing(des.inputs(), inputNode_, "input");
        missing(des.outputs(), outputNode_, "output"); missing(des.rules(), ruleNode_, "rule");

        // The arcs, from each rule's row of F and column of S.
        for (std::size_t r = 0; r < des.rules().size(); ++r) {
            const int bar = ruleNode_[r];
            if (bar < 0) continue;
            const auto& row = des.rules()[r];
            const auto arc = [&](int node, bool into) {
                if (node < 0) return;
                Arc line; line.rule = bar; line.place = node; line.into = into;
                line.path = route(nodes_[std::size_t(bar)], nodes_[std::size_t(node)], into);
                double total = 0; line.reach.push_back(0);
                for (qsizetype i = 1; i < line.path.size(); ++i) {
                    total += std::hypot(line.path[i].x() - line.path[i - 1].x(), line.path[i].y() - line.path[i - 1].y());
                    line.reach.push_back(total);
                }
                arcs_.push_back(std::move(line));
            };
            for (int j : row.needJobs) arc(jobNode_[std::size_t(j)], true);
            for (int j : row.needResources) arc(resourceNode_[std::size_t(j)], true);
            // A condition is read at its lamp, not through an arc.
            for (int j : row.needInputs) if (!des.inputs()[std::size_t(j)].condition()) arc(inputNode_[std::size_t(j)], true);
            for (int j : row.startJobs) arc(jobNode_[std::size_t(j)], false);
            for (int j : row.releaseResources) arc(resourceNode_[std::size_t(j)], false);
            for (int j : row.emitOutputs) arc(outputNode_[std::size_t(j)], false);
        }

        // The matrices, one column per rule: the places a rule reads above the
        // row of x, and what it starts, releases and produces below it.
        const int nRules = int(des.rules().size());
        const std::array<int, 7> sizes{int(des.jobs().size()), int(des.resources().size()), int(des.inputs().size()), 1,
                                       int(des.jobs().size()), int(des.resources().size()), int(des.outputs().size())};
        grid_ = Grid();
        grid_.rows = 0; for (int size : sizes) grid_.rows += size;
        const double between = 2.2, upper = 48, lower = 325;
        grid_.pitchY = std::min(5.0, (lower - upper) / (grid_.rows + 6 * between));
        grid_.pitchX = std::min(6.0, grid_.width / std::max(1, nRules));
        double y = upper;
        for (std::size_t block = 0; block < sizes.size(); ++block) { grid_.top[block] = y; y += (sizes[block] + between) * grid_.pitchY; }
        const double height = y - between * grid_.pitchY - upper;
        for (int r = 0; r < nRules; ++r) grid_.columns.push_back(QRectF(grid_.left + r * grid_.pitchX, upper - .5, grid_.pitchX, height + 1));
        equation_ = QRectF(14, 6, 800, 29);
    }
    static QRectF labelBox(const Node& node, const QFontMetricsF& metrics)
    {
        if (node.side == NoLabel || node.label.isEmpty()) return {};
        const QStringList lines = node.label.split(QLatin1Char('\n'));
        double width = 0;
        for (const auto& line : lines) width = std::max(width, metrics.horizontalAdvance(line));
        const double total = (metrics.ascent() + metrics.descent()) * lines.size(), reach = node.size + 3 + node.gap;
        const double x = node.at.x(), y = node.at.y();
        switch (node.side) {
        case Above: return QRectF(x - width / 2, y - reach - total, width, total);
        case Below: return QRectF(x - width / 2, y + reach, width, total);
        case Left: return QRectF(x - reach - width, y - total / 2, width, total);
        case Right: return QRectF(x + reach, y - total / 2, width, total);
        case AboveLine: return QRectF(x + node.size + 2.5, y - 2 - total, width, total);
        case NoLabel: break;
        }
        return {};
    }
    // A resource's arcs leave and reach it level, and turn at the rule's
    // column, so the rules that take it share one rail and those that release
    // it another. A robot's way home runs back under its track.
    static QPolygonF route(const Node& rule, const Node& place, bool into)
    {
        const QPointF a = place.at, b = rule.at;
        if (place.kind == ResourceNode && !into && rule.key.startsWith(QStringLiteral("home.")))
            return QPolygonF{b, QPointF(b.x() + 14, b.y()), QPointF(b.x() + 14, b.y() + 6.5), QPointF(a.x(), a.y() + 6.5), a};
        if (place.kind == ResourceNode && std::abs(a.y() - b.y()) > .5 && std::abs(a.x() - b.x()) > .5)
            return into ? QPolygonF{a, QPointF(b.x(), a.y()), b} : QPolygonF{b, QPointF(b.x(), a.y()), a};
        return into ? QPolygonF{a, b} : QPolygonF{b, a};
    }
    static QPointF pointAlong(const Arc& arc, double fraction)
    {
        if (arc.path.size() < 2) return arc.path.isEmpty() ? QPointF() : arc.path.first();
        const double target = std::clamp(fraction, 0.0, 1.0) * arc.reach.back();
        for (std::size_t i = 1; i < arc.reach.size(); ++i) {
            if (target > arc.reach[i] && i + 1 < arc.reach.size()) continue;
            const double span = arc.reach[i] - arc.reach[i - 1], part = span > 0 ? (target - arc.reach[i - 1]) / span : 0;
            return arc.path[qsizetype(i - 1)] + (arc.path[qsizetype(i)] - arc.path[qsizetype(i - 1)]) * std::clamp(part, 0.0, 1.0);
        }
        return arc.path.last();
    }

    // Paints the whole board in board units, unlit or lit.
    void paint(const qtra::DesMirror& des, QImage& image, bool lit) const
    {
        image.fill(Qt::transparent);
        QPainter p(&image);
        p.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing);
        p.scale(scale_, scale_);
        const QColor quiet(142, 166, 194, 215);
        if (!lit) {
            p.setPen(QPen(QColor(125, 228, 237, 60), 1.2)); p.setBrush(QColor(6, 11, 24, 236));
            p.drawRoundedRect(QRectF(.6, .6, boardWidth - 1.2, boardHeight - 1.2), 11, 11);
            p.setBrush(Qt::NoBrush);
            for (const auto& arc : arcs_) {
                QColor ink = nodes_[std::size_t(arc.rule)].colour; ink.setAlphaF(.36);
                p.setPen(QPen(ink, 1.25, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin)); p.drawPolyline(arc.path);
            }
            p.setFont(font(8, false)); p.setPen(quiet);
            for (const auto& head : heads_) {
                const double width = QFontMetricsF(p.font()).horizontalAdvance(head.text);
                p.drawText(QPointF(head.at.x() - width / 2, head.at.y()), head.text);
            }
            p.setFont(font(10, false)); p.drawText(QPointF(grid_.left, 27), QStringLiteral("korak"));
        }
        const QFont labels = font(9);
        const QFontMetricsF metrics(labels);
        for (const auto& node : nodes_) {
            QColor ink = node.colour; ink.setAlphaF(lit ? 1.0 : .52);
            const QPointF c = node.at;
            const double s = node.size;
            // A lit glyph has a soft edge in its colour around the sharp one.
            const auto outlined = [&](const auto& shape) {
                p.setBrush(Qt::NoBrush);
                if (lit) for (double width : {4.4, 2.8}) { QColor halo = node.colour; halo.setAlphaF(width > 4 ? .16 : .30); p.setPen(QPen(halo, width, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin)); shape(); }
                p.setPen(QPen(ink, lit ? 1.55 : 1.25, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin)); p.setBrush(paper()); shape();
            };
            const auto token = [&](double radius) {
                if (!lit) return;
                p.setPen(Qt::NoPen); p.setBrush(QColor(QStringLiteral("#f8fdff"))); p.drawEllipse(c, radius, radius);
            };
            switch (node.kind) {
            case JobNode: outlined([&] { p.drawEllipse(c, s, s); }); token(s * .42); break;
            case ResourceNode:
                outlined([&] { p.drawPolygon(QPolygonF{QPointF(c.x(), c.y() - s), QPointF(c.x() + s, c.y()), QPointF(c.x(), c.y() + s), QPointF(c.x() - s, c.y())}); });
                token(s * .36); break;
            case InputNode: outlined([&] { p.drawEllipse(c, s, s); }); token(s * .5); break;
            case OutputNode:
                outlined([&] { p.drawPolyline(QPolygonF{QPointF(c.x() - s * .7, c.y() - s), QPointF(c.x() + s * .7, c.y()), QPointF(c.x() - s * .7, c.y() + s)}); });
                break;
            case RuleNode: {
                const QRectF bar(c.x() - 1.4, c.y() - s / 2, 2.8, s);
                if (lit) { QColor halo = node.colour; halo.setAlphaF(.32); p.setPen(Qt::NoPen); p.setBrush(halo); p.drawRoundedRect(bar.adjusted(-1.3, -1.3, 1.3, 1.3), 1.6, 1.6); }
                p.setPen(Qt::NoPen); p.setBrush(lit ? QColor(QStringLiteral("#f8fdff")) : ink); p.drawRoundedRect(bar, .9, .9);
                break;
            }
            }
            const QRectF box = labelBox(node, metrics);
            if (box.isEmpty()) continue;
            p.setFont(labels);
            // A fleet track's label keeps its robot's colour.
            p.setPen(lit ? node.colour.lighter(128) : node.key.startsWith(QStringLiteral("robot.")) ? ink : quiet);
            const QStringList lines = node.label.split(QLatin1Char('\n'));
            for (qsizetype i = 0; i < lines.size(); ++i) {
                const double width = metrics.horizontalAdvance(lines[i]);
                const double x = node.side == Left ? box.right() - width : node.side == Above || node.side == Below ? box.center().x() - width / 2 : box.left();
                p.drawText(QPointF(x, box.top() + metrics.ascent() + double(i) * (metrics.ascent() + metrics.descent())), lines[i]);
            }
        }
        for (const auto& lamp : lamps_) {
            const QPointF c = lamp.center();
            p.setPen(QPen(lit ? QColor(QStringLiteral("#fff3c4")) : QColor(234, 246, 255, 120), 1.1)); p.setBrush(paper()); p.drawEllipse(c, 2.6, 2.6);
            if (lit) { p.setPen(Qt::NoPen); p.setBrush(QColor(QStringLiteral("#fff3c4"))); p.drawEllipse(c, 1.3, 1.3); }
        }

        // The matrices. Unlit, every cell is a faint dot and every 1 a
        // brighter one; lit, a column's 1s take the rule's colour.
        const std::array<const qtra::DesMatrix*, 7> blocks{&des.fv(), &des.fr(), &des.fu(), nullptr, &des.sv(), &des.sr(), &des.sy()};
        const QSizeF cell(grid_.pitchX * .72, grid_.pitchY * .72);
        p.setPen(Qt::NoPen);
        for (std::size_t block = 0; block < blocks.size(); ++block) {
            const qtra::DesMatrix* matrix = blocks[block];
            const bool transposed = block < 3;                 // F has a row per rule, S a column per rule
            const int rows = !matrix ? 1 : transposed ? matrix->columns : matrix->rows;
            for (int r = 0; r < int(grid_.columns.size()); ++r) {
                QColor colour(QStringLiteral("#eaf6ff"));
                if (r < int(ruleNode_.size()) && ruleNode_[std::size_t(r)] >= 0) colour = nodes_[std::size_t(ruleNode_[std::size_t(r)])].colour;
                for (int j = 0; j < rows; ++j) {
                    const bool one = !matrix || (transposed ? matrix->at(r, j) : matrix->at(j, r));
                    if (lit && !one) continue;
                    p.setBrush(lit ? (matrix ? colour : QColor(QStringLiteral("#f8fdff"))) : one ? QColor(160, 190, 222, matrix ? 215 : 130) : QColor(120, 150, 185, 30));
                    p.drawRect(QRectF(QPointF(grid_.left + (r + .14) * grid_.pitchX, grid_.top[block] + (j + .14) * grid_.pitchY), cell));
                }
            }
        }
        if (!lit) {
            // The vector each block's rows belong to.
            static const std::array<std::array<const char*, 2>, 7> names{{{"v", "c"}, {"r", "c"}, {"u", ""}, {"x", ""}, {"v", "s"}, {"r", "s"}, {"y", ""}}};
            const std::array<int, 7> sizes{des.fv().columns, des.fr().columns, des.fu().columns, 1, des.sv().rows, des.sr().rows, des.sy().rows};
            for (std::size_t block = 0; block < names.size(); ++block) {
                const double middle = grid_.top[block] + sizes[block] * grid_.pitchY / 2 + 2.6;
                p.setPen(quiet); p.setFont(font(8, false)); p.drawText(QPointF(grid_.left - 14, middle), QLatin1String(names[block][0]));
                p.setFont(font(6, false)); p.drawText(QPointF(grid_.left - 9.2, middle + 2), QLatin1String(names[block][1]));
            }
        } else {
            // The rule base, shown on the reading line while no rule has fired.
            const QColor ink(QStringLiteral("#eaf6ff")), sign(QStringLiteral("#7de4ed"));
            const QString bar = QString(QChar(0x0304));
            std::vector<Run> runs{{QStringLiteral("x") + bar + QStringLiteral(" = F"), ink}, {QStringLiteral("v"), ink, true},
                {QStringLiteral(" ⊗ "), sign}, {QStringLiteral("v") + bar, ink}, {QStringLiteral("c"), ink, true},
                {QStringLiteral(" ⊕ "), sign}, {QStringLiteral("F"), ink}, {QStringLiteral("r"), ink, true}, {QStringLiteral(" ⊗ "), sign},
                {QStringLiteral("r") + bar, ink}, {QStringLiteral("c"), ink, true},
                {QStringLiteral(" ⊕ "), sign}, {QStringLiteral("F"), ink}, {QStringLiteral("u"), ink, true}, {QStringLiteral(" ⊗ "), sign}, {QStringLiteral("u") + bar, ink},
                {QStringLiteral(" ⊕ "), sign}, {QStringLiteral("F"), ink}, {QStringLiteral("D"), ink, true}, {QStringLiteral(" ⊗ "), sign},
                {QStringLiteral("u") + bar, ink}, {QStringLiteral("D"), ink, true},
                {QStringLiteral("      v"), ink}, {QStringLiteral("s"), ink, true}, {QStringLiteral(" = S"), ink}, {QStringLiteral("v"), ink, true}, {QStringLiteral(" ⊗ "), sign}, {QStringLiteral("x"), ink},
                {QStringLiteral("      r"), ink}, {QStringLiteral("s"), ink, true}, {QStringLiteral(" = S"), ink}, {QStringLiteral("r"), ink, true}, {QStringLiteral(" ⊗ "), sign}, {QStringLiteral("x"), ink}};
            write(p, runs, QPointF(18, 27), 17);
        }
    }
    // Writes runs of text on one baseline; a lowered run is a subscript.
    static double write(QPainter& p, const std::vector<Run>& runs, QPointF baseline, int pixels)
    {
        double x = baseline.x();
        for (const auto& run : runs) {
            const QFont face = font(run.lowered ? std::max(6, pixels * 2 / 3) : pixels);
            p.setFont(face); p.setPen(run.colour);
            p.drawText(QPointF(x, baseline.y() + (run.lowered ? pixels * .22 : 0)), run.text);
            x += QFontMetricsF(face).horizontalAdvance(run.text);
        }
        return x - baseline.x();
    }

    // The newest rule that fired or event that was refused, within the last
    // few seconds, as a sentence: the rule's row of F, an arrow, and its
    // column of S.
    Reading read(const qtra::DesMirror& des, qint64 now)
    {
        Reading reading;
        const auto& events = des.events();
        for (auto event = events.rbegin(); event != events.rend(); ++event) {
            const double since = double(now - event->at) / 1000.0;
            if (since > readingSeconds) break;
            if (event->kind != qtra::DesEvent::Fired && event->kind != qtra::DesEvent::Refused) continue;
            reading.age = since; reading.key = event->key;
            const QColor ink(QStringLiteral("#eaf6ff")), faint(QStringLiteral("#9fb6d1"));
            if (event->kind == qtra::DesEvent::Refused) {
                const QColor warm(QStringLiteral("#ff9275"));
                const QStringList lacking = event->detail.split(QStringLiteral(", "), Qt::SkipEmptyParts);
                reading.runs = {{event->label, ink}, {QStringLiteral(" ne prolazi"), warm}};
                if (!lacking.isEmpty()) reading.runs.push_back({QStringLiteral(", nedostaje: ") + lacking.join(QStringLiteral(", ")), warm});
                reading.key = QStringLiteral("refused:") + event->key + QLatin1Char(':') + lacking.join(QLatin1Char(','));
                break;
            }
            const int index = indexOf(des.rules(), event->key);
            if (index < 0) { reading = Reading(); continue; }
            const auto& rule = des.rules()[std::size_t(index)];
            QColor colour(QStringLiteral("#7de4ed"));
            if (ruleNode_[std::size_t(index)] >= 0) colour = nodes_[std::size_t(ruleNode_[std::size_t(index)])].colour;
            QString number;
            for (const QChar digit : QString::number(index + 1)) number += QChar(0x2080 + digit.digitValue());
            reading.runs = {{QStringLiteral("x") + number, colour}, {QStringLiteral(" = "), faint}};
            bool first = true;
            const auto condition = [&](const QString& text, bool lowered = false) {
                if (!lowered && !first) reading.runs.push_back({QStringLiteral(" ⊗ "), colour});
                reading.runs.push_back({text, ink, lowered}); first = false;
            };
            for (int j : rule.needInputs) condition(des.inputs()[std::size_t(j)].label);
            for (int j : rule.needJobs) condition(des.jobs()[std::size_t(j)].label);
            for (int j : rule.needResources) condition(des.resources()[std::size_t(j)].label);
            // The dispatcher's grant, for a rule that competes with another.
            if (rule.dispatch >= 0) { condition(QStringLiteral("u")); condition(QStringLiteral("D"), true); }
            QStringList follows;
            for (int j : rule.startJobs) follows << des.jobs()[std::size_t(j)].label;
            QStringList freed;
            for (int j : rule.releaseResources) freed << des.resources()[std::size_t(j)].label;
            if (!freed.isEmpty()) follows << QStringLiteral("slobodno: ") + freed.join(QStringLiteral(", "));
            for (int j : rule.emitOutputs) follows << des.outputs()[std::size_t(j)].label;
            reading.runs.push_back({QStringLiteral("   →   "), colour});
            reading.runs.push_back({follows.join(QStringLiteral(", ")), colour.lighter(125)});
            break;
        }
        for (const auto& run : reading.runs) reading.text += run.text;
        if (!reading.text.isEmpty()) { lastReading_ = reading.text; lastReadingKey_ = reading.key; }
        return reading;
    }
    // Text is drawn from the view's own images, at whole device pixels of its
    // own, so the board does not take entries of the scene's shared text cache.
    const Patch& sentence(const Reading& reading, double pixels, double widest, double ratio)
    {
        const QString id = QStringLiteral("s\x1f") + reading.key + QLatin1Char('\x1f') + reading.text + QLatin1Char('\x1f') + QString::number(qRound(pixels * ratio));
        if (const auto found = patches_.constFind(id); found != patches_.constEnd()) return found.value();
        if (patches_.size() >= 96) patches_.clear();
        int size = std::max(6, qRound(pixels * ratio));
        double width = 0;
        for (;; size = std::max(6, int(size * .93))) {
            width = 0;
            for (const auto& run : reading.runs) width += QFontMetricsF(font(run.lowered ? std::max(6, size * 2 / 3) : size)).horizontalAdvance(run.text);
            if (width <= widest * ratio || size == 6) break;
        }
        const QFontMetricsF metrics(font(size));
        QImage image(QSize(int(std::ceil(width)) + 4, int(std::ceil(metrics.ascent() + metrics.descent() + size * .3)) + 4), QImage::Format_ARGB32_Premultiplied);
        image.fill(Qt::transparent);
        { QPainter p(&image); p.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing); write(p, reading.runs, QPointF(2, 2 + metrics.ascent()), size); }
        return patches_.insert(id, {image, QSizeF(image.width() / ratio, image.height() / ratio)}).value();
    }
    const Patch& patchOf(const QString& text, double pixels, const QColor& colour, double ratio)
    {
        const int size = std::max(6, qRound(pixels * ratio));
        const QString id = QStringLiteral("t\x1f") + text + QLatin1Char('\x1f') + QString::number(colour.rgba(), 16) + QLatin1Char('\x1f') + QString::number(size);
        if (const auto found = patches_.constFind(id); found != patches_.constEnd()) return found.value();
        if (patches_.size() >= 96) patches_.clear();
        const QFont face = font(size);
        const QFontMetricsF metrics(face);
        QImage image(QSize(int(std::ceil(metrics.horizontalAdvance(text))) + 4, int(std::ceil(metrics.ascent() + metrics.descent())) + 4), QImage::Format_ARGB32_Premultiplied);
        image.fill(Qt::transparent);
        { QPainter p(&image); p.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing); p.setFont(face); p.setPen(colour); p.drawText(QPointF(2, 2 + metrics.ascent()), text); }
        return patches_.insert(id, {image, QSizeF(image.width() / ratio, image.height() / ratio)}).value();
    }
    // A counter, from one image per digit: its value changes all evening.
    void number(QPainter& p, QPointF at, qint64 value, double pixels, double ratio, bool centred)
    {
        const QString digits = QString::number(std::max<qint64>(0, value));
        const QColor ink(QStringLiteral("#eaf6ff"));
        double width = 0;
        for (const QChar digit : digits) width += patchOf(QString(digit), pixels, ink, ratio).size.width() - 4 / ratio;
        double x = centred ? at.x() - width / 2 : at.x();
        for (const QChar digit : digits) {
            const Patch& glyph = patchOf(QString(digit), pixels, ink, ratio);
            p.drawImage(QRectF(QPointF(x - 2 / ratio, at.y() - glyph.size.height() / 2), glyph.size), glyph.image);
            x += glyph.size.width() - 4 / ratio;
        }
    }

    std::vector<Node> nodes_;
    std::vector<Arc> arcs_;
    std::vector<QRectF> lamps_;
    std::vector<Head> heads_;
    std::vector<int> jobNode_, resourceNode_, inputNode_, outputNode_, ruleNode_, holder_;
    std::vector<double> levels_;
    QStringList unplaced_;
    Grid grid_;
    QRectF equation_;
    QImage dim_, lit_;
    QHash<QString, Patch> patches_;
    QString lastReading_, lastReadingKey_;
    quint64 structure_ = 0;
    double scale_ = 1;
    int awake_ = -1, builds_ = 0, flying_ = 0;
    bool built_ = false;
};

} // namespace party_scene
