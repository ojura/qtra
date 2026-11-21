#pragma once

// The live board of a discrete-event controller (agent/discrete_events.h), drawn from the
// controller's model alone. It knows the matrix model and nothing about the
// application that declared the model: where it puts an element follows from
// the element's kind, group, label and attributes ("tint" and "mark"), from
// the rules that read and mark it, from their families and bindings, and from
// the order in which the model lists them.
//
// What it draws. A circle is a job, a diamond a resource, a ring an input, a
// chevron an output and a bar a rule; a dot inside a place is its token. The
// elements fall into flows: an input, the rules that read it, the jobs they
// start, the rules that end those jobs and the outputs they produce, joined
// by the resources the rules share. An input that a rule feeds starts a part
// of its own, so it does not join the rule's flow; the arc between two flows
// shows where it leaves and where it arrives, and a firing draws it whole. A
// flow runs from left to right. A family of rules ("carry.{R}") lays its flow
// out as parallel tracks, one per value of its set. A column of a track whose
// labels share words is headed once by the words they share; the words that
// differ are the track's name, which its start says. Rules of one track that
// share a layer are alternatives and stand side by side across the track. An
// input that several tracks read stands above them and reaches them by a bus;
// an output that several lanes produce collects them. A resource that rules
// of several lanes share stands in a lane of its own, with one rail to the
// rules that take it and one from the rules that release it. A resource that
// belongs to one track starts the track, and its token returns to it under
// the track. A condition is a lamp at each rule that reads it, and the
// condition itself stands on the top line beside the controller's step
// counter. Every label goes where it covers neither a place, an arc nor
// another label; where none is free, the flow widens there. The flows are
// packed into the board at the largest size at which they all fit, the flow
// with marked resources larger and first.
//
// The top line reads the rule that fired last as its row of F and its column
// of S in words, in the order the rule was written, and the rule base while
// nothing fires. The column on the right holds the matrices, one column per
// rule: F_v, F_r, F_u and F_D above the row of x, S_v, S_r, S_u and S_y below
// it, with the vectors beside them. All text is fitted by the shared rule for
// text boxes (party_text.h).
//
// How it moves. When a rule fires, dots run from the places it read into its
// bar, the bar flashes, and dots run on to what it starts, releases, feeds and
// produces, lighting the arcs they ran along; its column lights in the
// matrices and the top line writes the rule out. The flow of the rule in
// focus is shown enlarged (the lens). There the board holds still on the rule
// before its dots run, a little over a second after the lens has risen and
// about half a second when it is up already, while a soft glow breathes along
// the rule's arcs, round its bar and round each place it is going to mark; the
// glow fades as the dots arrive, and the places and the column light when the
// dots get there. The flows where nothing fired
// step back under a veil for a moment. A part that waits shows what it waits
// for: the rule that would take it is outlined, a dashed line runs along the
// rail to each resource it lacks, and a lamp it lacks blinks red. An event the
// controller refuses flashes red at its input. A held resource takes its
// holder's colour round its edge, and the holder wears a small diamond of the
// resource's colour. While nothing has happened for a while, the board goes
// through the terms of the rule base one at a time: the term, its block of the
// matrices and the places its rows stand for light together.
//
// What it costs. The board is painted into two images, one with every element
// unlit and one with every element lit, when the model's structure, the
// board's area or its words change. A frame draws the unlit image, copies
// patches of the lit one over the elements lit now, and adds a few dozen small
// shapes. Text that changes comes from the board's own cached images, so the
// board does not add entries to the scene's shared text cache.
//
// The application gives the board its area, its actor's name and depth, and
// the few words the board writes besides the model's labels. Where the
// resources with a "mark" attribute stand is reported back (marked(),
// markedSpan()), so the application can stand its performers below them, and
// so are who holds a resource and who waits for it, for what the application
// draws beside the board.
#include "agent/discrete_events.h"
#include "demo/party_scene.h"
#include "demo/party_text.h"

#include <QElapsedTimer>
#include <QFontMetricsF>
#include <QHash>
#include <QImage>
#include <QJsonArray>
#include <QJsonObject>
#include <QLineF>
#include <QPainter>
#include <QPainterPath>
#include <QPolygonF>
#include <QSet>

#include <algorithm>
#include <array>
#include <chrono>
#include <climits>
#include <cmath>
#include <atomic>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <map>
#include <numeric>
#include <tuple>
#include <utility>
#include <vector>

namespace party_scene {

class DesBoard {
public:
    // The controller's types, as the board reads them.
    using DesMirror = qtra::DesMirror;
    using DesEvent = qtra::DesEvent;
    using DesMatrix = qtra::DesMatrix;
    enum Kind : quint8 { JobNode, ResourceNode, InputNode, OutputNode, RuleNode };
    // The words the board writes besides the model's labels, in the
    // application's language.
    struct Words {
        QString step = QStringLiteral("step"), refused = QStringLiteral("is refused"), lacks = QStringLiteral("lacks"),
                frees = QStringLiteral("frees");
        bool operator==(const Words&) const = default;
    };
    // Where the board goes, in window pixels: its rectangle, how far down the
    // flow with marked elements may reach (performers stand below it), the
    // window pixels per unit of the board's measures, and the actor's depth.
    struct Area {
        QRectF board;
        double dockedBottom = 0, unit = 1;
        float depth = 10;
        bool operator==(const Area&) const = default;
    };
    // What a layout is for: the model's structure, the area, the attributes
    // it draws and the words.
    struct Wanted {
        quint64 structure = 0;
        Area area;
        QSize pixels;
        QString drawn;
        Words words;
        bool operator==(const Wanted&) const = default;
    };
    // A resource with a "mark" attribute: where its track runs on the board,
    // in window pixels, its colour, and its "footprint" attribute, the
    // fraction of the window's width its performer takes (0 while its owner
    // has not said).
    struct Marked { int resource = -1; QString key, mark; QColor colour; QPointF at; double footprint = 0; };

    void setName(const QString& name) { name_ = name; }
    void setWords(const Words& words)
    {
        if (words == words_) return;
        words_ = words; built_ = false;
    }

    // Lays the board out again when the model's structure, the area, the
    // words or an attribute the layout draws (drawnAttrs) changed. The layout
    // and both images are made on a worker thread, from a copy of the mirror
    // taken here; until the worker is done the board keeps drawing the layout
    // it has. A change that arrives while a layout is under way replaces it:
    // the newest is laid out at once, the replaced one stops at its next step
    // and is dropped, and a finished layout is taken only when it is for the
    // model and the area of the moment.
    //
    // A change of attributes alone lays nothing out: the board copies the new
    // attributes into the layout on show, and what reads them (marked(), the
    // application's docks) follows from there.
    void prepare(const DesMirror& des, const Area& area, double ratio)
    {
        QElapsedTimer clock; clock.start();
        const QSize pixels(std::max(1, qRound(area.board.width() * ratio)), std::max(1, qRound(area.board.height() * ratio)));
        if (des.structure() != mirrorStructure_ || des.attrsRevision() != mirrorAttrs_) {
            mirrorStructure_ = des.structure(); mirrorAttrs_ = des.attrsRevision(); mirrorDrawn_ = drawnAttrs(des);
        }
        const Wanted wanted{des.structure(), area, pixels, mirrorDrawn_, words_};
        sweep();
        bool worked = collect(wanted);
        const bool current = built_ && laidOut_ == wanted;
        if (current && attrsRevision_ != des.attrsRevision()) applyAttrs(des);
        if (!current && !(work_->layout.valid() && work_->wanted == wanted)) {
            if (work_->layout.valid()) work_->superseded.push_back(std::move(work_->layout));
            const quint64 serial = ++*work_->latest;
            auto next = std::make_shared<DesBoard>();
            next->name_ = name_; next->words_ = words_; next->groupColours_ = groupColours_;
            next->area_ = area; next->structure_ = des.structure(); next->laidOut_ = wanted; next->attrsRevision_ = des.attrsRevision();
            next->work_.reset();
            work_->wanted = wanted;
            work_->layout = std::async(std::launch::async, [next, snapshot = des, pixels, ratio, latest = work_->latest, serial]() {
                next->rebuild(snapshot, pixels, ratio, [&latest, serial] { return latest->load() != serial; });
                return next;
            });
            worked = true;
        }
        if (worked) structureMs_ = std::max(structureMs_, clock.nsecsElapsed() / 1e6);
    }
    // Whether the layout on show is the mirror's: while a new one is made,
    // the elements of the mirror and of the layout differ.
    bool fresh(const DesMirror& des) const { return built_ && structure_ == des.structure(); }

    void submit(Frame& frame, const DesMirror& des, double t, double pulse, double ratio)
    {
        QElapsedTimer clock; clock.start();
        if (!built_) return;
        collectLenses();
        const QPointF origin = area_.board.topLeft();
        if (!fresh(des)) {
            // The layout lags the mirror while the worker lays the new model
            // out: the old layout shows as it stands, without the marking,
            // whose elements are the new model's.
            frame.add(name_, area_.depth, [&](QPainter& p) {
                p.setRenderHint(QPainter::SmoothPixmapTransform);
                p.translate(origin);
                p.drawImage(QRectF(QPointF(), area_.board.size()), dim_);
                patch(p, equation_, 1, ratio);
            });
            frameMax_ = std::max(frameMax_, clock.nsecsElapsed() / 1e6);
            return;
        }
        const qint64 now = des.now();
        const double beat = std::clamp(pulse, 0.0, 1.0);
        readState(des, now, t, beat);
        read(des, now);
        lastFiredAge_ = double(now - des.lastFiredAt()) / 1000.0;
        schedule(des, now);
        flying_ = 0;
        frame.add(name_, area_.depth, [&](QPainter& p) {
            p.setRenderHint(QPainter::SmoothPixmapTransform);
            p.translate(origin);
            drawMap(p, des, now, t, beat, ratio);
            if (focus_.lens > .01 && focus_.flow >= 0) drawLens(p, des, now, t, ratio);
            drawTopLine(p, des, now, ratio);
        });
        frameMax_ = std::max(frameMax_, clock.nsecsElapsed() / 1e6);
    }
    // A patch of the lit image over the same place of the unlit one.
    void patch(QPainter& p, const QRectF& local, double opacity, double ratio) const
    {
        if (opacity <= .02 || local.width() <= 0 || local.height() <= 0) return;
        p.setOpacity(std::min(1.0, opacity));
        p.drawImage(local, lit_, QRectF(local.topLeft() * ratio, local.size() * ratio));
        p.setOpacity(1);
    }
    // The flow in the lens, in window pixels, while it shows; empty otherwise.
    QRectF focusBox() const
    {
        if (focus_.lens <= .05 || focus_.flow < 0 || std::size_t(focus_.flow) >= lenses_.size()) return {};
        return lensRect().translated(area_.board.topLeft());
    }

    // The layout and its images, on the worker thread. A layout that a newer
    // one replaced stops before its next step and stays unbuilt.
    void rebuild(const DesMirror& des, QSize pixels, double ratio, const std::function<bool()>& replaced)
    {
        QElapsedTimer clock; clock.start();
        if (replaced()) return;
        layout(des);
        layoutMs_ = clock.nsecsElapsed() / 1e6;
        if (replaced()) return;
        dim_ = QImage(pixels, QImage::Format_ARGB32_Premultiplied); lit_ = QImage(pixels, QImage::Format_ARGB32_Premultiplied);
        paint(des, dim_, false, ratio); paint(des, lit_, true, ratio);
        // The tour ends with the terms of the rule base the top line shows.
        for (int k = 0; k < int(terms_.size()); ++k) tour_.push_back({TourTerm, -1, -1, k});
        buildMs_ = clock.nsecsElapsed() / 1e6;
        built_ = true;
    }
    // Takes a finished layout when it is for the model and the area of the
    // moment; returns whether there was one.
    bool collect(const Wanted& wanted)
    {
        if (!work_->layout.valid() || work_->layout.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return false;
        const std::shared_ptr<DesBoard> next = work_->layout.get();
        if (next->built_ && next->laidOut_ == wanted) adopt(std::move(*next));
        else ++dropped_;
        return true;
    }
    // Lets go of the replaced layouts whose workers are done.
    void sweep()
    {
        auto& superseded = work_->superseded;
        for (auto it = superseded.begin(); it != superseded.end();) {
            if (it->wait_for(std::chrono::seconds(0)) != std::future_status::ready) { ++it; continue; }
            it->get(); ++dropped_;
            it = superseded.erase(it);
        }
    }
    // The attributes the layout and its images draw: an element's "tint"
    // colours it, and a resource's "mark" docks the flow it is in. A change
    // of any other attribute (a footprint, a place on the floor) lays nothing
    // out; it is copied into the layout on show (applyAttrs).
    static QString drawnAttrs(const DesMirror& des)
    {
        QString drawn;
        const auto add = [&drawn](const QJsonObject& attrs) {
            drawn += attrs.value(QStringLiteral("tint")).toString() + QLatin1Char('\x1f') + attrs.value(QStringLiteral("mark")).toString() + QLatin1Char('\x1e');
        };
        for (const auto& e : des.jobs()) add(e.attrs);
        for (const auto& e : des.resources()) add(e.attrs);
        for (const auto& e : des.inputs()) add(e.attrs);
        for (const auto& e : des.outputs()) add(e.attrs);
        return drawn;
    }
    // Copies the mirror's attributes into the layout on show, whose elements
    // are the mirror's.
    void applyAttrs(const DesMirror& des)
    {
        const auto apply = [this](Kind kind, const auto& elements) {
            const auto& indices = nodeOf_[kind];
            for (std::size_t i = 0; i < elements.size() && i < indices.size(); ++i) nodes_[std::size_t(indices[i])].attrs = elements[i].attrs;
        };
        apply(JobNode, des.jobs()); apply(ResourceNode, des.resources()); apply(InputNode, des.inputs()); apply(OutputNode, des.outputs());
        attrsRevision_ = des.attrsRevision();
        ++repositions_;
    }
    // Puts a finished layout on show. What the frames count and keep stays;
    // the old unlit image fades out over the new one, and the elements the
    // new layout has and the old one had not glow for a moment.
    void adopt(DesBoard&& next)
    {
        QSet<QString> before;
        for (const auto& node : nodes_) before.insert(QString::number(node.kind) + QLatin1Char(':') + node.key);
        const bool had = built_;
        QImage previous = dim_;
        const QRectF previousArea = area_.board;
        auto work = std::move(work_);
        auto recent = std::move(recent_);
        auto seen = std::move(conditionSeen_);
        const QString reading = lastReading_, readingKey = lastReadingKey_;
        const int builds = builds_, focusChanges = focusChanges_, lensBuilds = lensBuilds_, dropped = dropped_, repositions = repositions_;
        const quint64 mirrorStructure = mirrorStructure_, mirrorAttrs = mirrorAttrs_;
        const QString mirrorDrawn = mirrorDrawn_;
        const double lensMs = lensBuildMs_, structureMs = structureMs_, frameMax = frameMax_;
        *this = std::move(next);
        work_ = std::move(work); recent_ = std::move(recent); conditionSeen_ = std::move(seen); lastReading_ = reading; lastReadingKey_ = readingKey;
        builds_ = builds + 1; focusChanges_ = focusChanges; lensBuilds_ = lensBuilds; dropped_ = dropped; repositions_ = repositions;
        mirrorStructure_ = mirrorStructure; mirrorAttrs_ = mirrorAttrs; mirrorDrawn_ = mirrorDrawn;
        lensBuildMs_ = lensMs; structureMs_ = structureMs; frameMax_ = frameMax;
        patches_.clear(); focus_ = Focus();
        added_.clear();
        if (had) {
            for (const auto& node : nodes_)
                if (!before.contains(QString::number(node.kind) + QLatin1Char(':') + node.key)) added_.push_back(int(&node - nodes_.data()));
            fadeFrom_ = std::move(previous); fadeArea_ = previousArea;
        }
        adoptedAt_ = std::chrono::steady_clock::now();
    }
    // Takes the enlarged flows' images that are done, when they are for the
    // layout on show.
    void collectLenses()
    {
        for (auto it = work_->lenses.begin(); it != work_->lenses.end();) {
            if (it->second.wait_for(std::chrono::seconds(0)) != std::future_status::ready) { ++it; continue; }
            Lens lens = it->second.get();
            if (lens.structure == structure_ && std::size_t(it->first) < lenses_.size() && lenses_[std::size_t(it->first)].rect == lens.rect) {
                lenses_[std::size_t(it->first)] = std::move(lens);
                ++lensBuilds_; lensBuildMs_ = lenses_[std::size_t(it->first)].buildMs;
            }
            it = work_->lenses.erase(it);
        }
    }

    // The resources with a "mark" attribute, in the order the model lists
    // them, with where they stand on the board.
    std::vector<Marked> marked() const
    {
        std::vector<Marked> all;
        for (const int i : nodeOf_[ResourceNode]) {
            const Node& node = nodes_[std::size_t(i)];
            const QString mark = node.attrs.value(QStringLiteral("mark")).toString();
            if (!mark.isEmpty()) all.push_back({node.index, node.key, mark, node.colour, area_.board.topLeft() + node.at, node.attrs.value(QStringLiteral("footprint")).toDouble()});
        }
        return all;
    }
    // The span, in window x, of the flow that holds the marked resources.
    std::pair<double, double> markedSpan() const
    {
        if (docked_ < 0) return {0, 0};
        const QRectF box = flows_[std::size_t(docked_)].box.translated(area_.board.topLeft());
        return {box.left(), box.right()};
    }
    // The top line, where the board reads its rules out, in window pixels.
    QRectF readingBox() const { return QRectF(readingLeft_, 0, readingWidth_, headerHeight_); }
    // What the board's outline leaves out at its lower left, below the flow of
    // the marked resources, in window pixels; empty while no flow holds
    // marked resources. No flow and no enlarged flow reaches into it, so an
    // application can show something there.
    QRectF cutBox() const { return cut_.isEmpty() ? QRectF() : cut_.translated(area_.board.topLeft()); }
    QColor colourOf(Kind kind, int index) const
    {
        const int node = index >= 0 && std::size_t(index) < nodeOf_[kind].size() ? nodeOf_[kind][std::size_t(index)] : -1;
        return node < 0 ? QColor(QStringLiteral("#eaf6ff")) : nodes_[std::size_t(node)].colour;
    }
    // The job whose part holds a resource, as the last frame read it, or -1.
    int holderOf(int resource) const { return resource >= 0 && std::size_t(resource) < holder_.size() ? holder_[std::size_t(resource)] : -1; }
    // The colours of the rules that waited for a resource in the last frame.
    std::vector<QColor> waitingFor(int resource) const
    {
        std::vector<QColor> colours;
        const int node = resource >= 0 && std::size_t(resource) < nodeOf_[ResourceNode].size() ? nodeOf_[ResourceNode][std::size_t(resource)] : -1;
        for (const auto& wait : waits_)
            if (std::find(wait.lacks.begin(), wait.lacks.end(), node) != wait.lacks.end()) colours.push_back(nodes_[std::size_t(wait.rule)].colour);
        return colours;
    }
    // An image of `text` in `colour`, cached by the board, for the
    // application's own words beside the board.
    struct Patch { QImage image; QSizeF size; double split = 1, ascent = 0; };
    const Patch& words(const QString& text, double pixels, const QColor& colour, double ratio, bool outlined = false)
    {
        return outlined ? shadowed(text, pixels, colour, ratio) : patchOf(text, pixels, colour, ratio);
    }

    QJsonObject status() const
    {
        static const char* const kinds[] = {"job", "resource", "input", "output", "rule"};
        const auto name = [&](int i) { return QLatin1String(kinds[nodes_[std::size_t(i)].kind]) + QLatin1Char(':') + nodes_[std::size_t(i)].key; };
        QJsonArray lit, waiting, refused, flows, lacks;
        for (std::size_t i = 0; i < nodes_.size() && i < levels_.size(); ++i) if (levels_[i] > .5) lit.append(name(int(i)));
        for (const auto& wait : waits_) {
            QJsonArray what; for (const int lacked : wait.lacks) what.append(name(lacked));
            waiting.append(QJsonObject{{QStringLiteral("rule"), nodes_[std::size_t(wait.rule)].key}, {QStringLiteral("lacks"), what}});
        }
        for (const auto& entry : refused_) refused.append(nodes_[std::size_t(entry.first)].key);
        QJsonArray readings;
        for (const auto& entry : recent_) readings.append(QJsonObject{{QStringLiteral("rule"), entry.key}, {QStringLiteral("text"), entry.text}});
        static const char* const focusKinds[] = {"", "fired", "refused", "tourRule", "tourTerm", "tourMap"};
        qint64 lensBytes = 0; int lensImages = 0;
        for (const auto& lens : lenses_) if (lens.built) { lensBytes += lens.dim.sizeInBytes() + lens.lit.sizeInBytes(); ++lensImages; }
        QJsonObject focus{{QStringLiteral("kind"), QLatin1String(focusKinds[std::clamp(focus_.kind, 0, 5)])}, {QStringLiteral("rule"), focus_.key},
                          {QStringLiteral("flow"), focus_.flow}, {QStringLiteral("term"), focus_.term}, {QStringLiteral("queued"), focus_.queued},
                          {QStringLiteral("lens"), focus_.lens}, {QStringLiteral("changes"), focusChanges_},
                          {QStringLiteral("leadMs"), qint64(leadOf(focus_))}};
        if (focus_.flow >= 0 && std::size_t(focus_.flow) < lenses_.size()) {
            const QRectF box = focusBox();
            focus.insert(QStringLiteral("zoom"), lenses_[std::size_t(focus_.flow)].zoom);
            focus.insert(QStringLiteral("labelPixels"), measures(flows_[std::size_t(focus_.flow)].scale).font * lenses_[std::size_t(focus_.flow)].zoom);
            focus.insert(QStringLiteral("box"), QJsonArray{qRound(box.x()), qRound(box.y()), qRound(box.width()), qRound(box.height())});
        }
        for (const auto& flow : flows_) {
            QJsonArray tracks = QJsonArray::fromStringList(QStringList(flow.tracks.begin(), flow.tracks.end()));
            flows.append(QJsonObject{{QStringLiteral("nodes"), int(flow.nodes.size())}, {QStringLiteral("tracks"), tracks},
                                     {QStringLiteral("box"), QJsonArray{qRound(flow.box.x() + area_.board.x()), qRound(flow.box.y() + area_.board.y()),
                                                                        qRound(flow.box.width()), qRound(flow.box.height())}},
                                     {QStringLiteral("docked"), flow.docked},
                                     {QStringLiteral("lensLabelPixels"), lenses_.size() == flows_.size() ? measures(flow.scale).font * lenses_[std::size_t(&flow - flows_.data())].zoom : 0.0}});
        }
        int placed = 0;
        QJsonArray unplaced;
        for (std::size_t i = 0; i < nodes_.size(); ++i) {
            if (nodes_[i].placed) ++placed;
            else unplaced.append(name(int(i)));
        }
        QJsonArray headers;
        for (const auto& header : headers_) headers.append(header.text);
        // Where each element stands, in window pixels, by "kind:key".
        QJsonObject positions;
        for (std::size_t i = 0; i < nodes_.size(); ++i)
            if (nodes_[i].placed) positions.insert(name(int(i)), QJsonArray{qRound(nodes_[i].at.x() + area_.board.x()), qRound(nodes_[i].at.y() + area_.board.y())});
        int arcs = 0, crossing = 0;
        for (const auto& arc : arcs_) { if (arc.path.size() >= 2) ++arcs; crossing += arc.cross; }
        // The cut at the board's lower left, in window pixels, and what reaches
        // into it: a flow or an enlarged flow.
        QJsonArray cut, cutCrossed;
        if (!cut_.isEmpty()) {
            const QRectF box = cut_.translated(area_.board.topLeft());
            cut = QJsonArray{qRound(box.x()), qRound(box.y()), qRound(box.width()), qRound(box.height())};
            for (std::size_t f = 0; f < flows_.size(); ++f) {
                if (flows_[f].box.intersects(cut_)) cutCrossed.append(QStringLiteral("flow %1").arg(f));
                if (f < lenses_.size() && lenses_[f].rect.intersects(cut_)) cutCrossed.append(QStringLiteral("lens %1").arg(f));
            }
        }
        return {{QStringLiteral("placed"), placed}, {QStringLiteral("unplaced"), unplaced},
                {QStringLiteral("cut"), cut}, {QStringLiteral("cutCrossed"), cutCrossed},
                {QStringLiteral("arcs"), arcs}, {QStringLiteral("crossFlowArcs"), crossing}, {QStringLiteral("lamps"), int(lamps_.size())},
                {QStringLiteral("overlaps"), QJsonArray::fromStringList(overlaps_)},
                {QStringLiteral("flows"), flows}, {QStringLiteral("headers"), headers}, {QStringLiteral("positions"), positions},
                {QStringLiteral("layoutMs"), layoutMs_}, {QStringLiteral("buildMs"), buildMs_}, {QStringLiteral("readingFits"), readingFits_}, {QStringLiteral("equationFits"), equationFits_},
                {QStringLiteral("scale"), scale_}, {QStringLiteral("labelPixels"), labelPixels_}, {QStringLiteral("dockedLabelPixels"), dockedLabel_}, {QStringLiteral("smallestLabelPixels"), smallestLabel_},
                {QStringLiteral("builds"), builds_}, {QStringLiteral("image"), QJsonArray{dim_.width(), dim_.height()}},
                {QStringLiteral("matrix"), QJsonArray{int(grid_.columns.size()), grid_.rows}},
                {QStringLiteral("lit"), lit}, {QStringLiteral("flying"), flying_}, {QStringLiteral("waiting"), waiting},
                {QStringLiteral("refused"), refused}, {QStringLiteral("tour"), focus_.kind == TourTerm ? focus_.term : -1},
                {QStringLiteral("reading"), lastReading_}, {QStringLiteral("readingRule"), lastReadingKey_}, {QStringLiteral("readings"), readings},
                {QStringLiteral("focus"), focus}, {QStringLiteral("lensImages"), lensImages}, {QStringLiteral("lensBytes"), lensBytes},
                {QStringLiteral("layoutPending"), work_ && work_->layout.valid()}, {QStringLiteral("structure"), qint64(structure_)},
                {QStringLiteral("attrsRevision"), qint64(attrsRevision_)}, {QStringLiteral("repositions"), repositions_},
                {QStringLiteral("droppedLayouts"), dropped_}, {QStringLiteral("structureMs"), structureMs_},
                {QStringLiteral("frameMs"), std::exchange(frameMax_, 0.0)}, {QStringLiteral("added"), int(added_.size())},
                {QStringLiteral("conditionsNamed"), QJsonArray::fromStringList(conditionsNamed_)}, {QStringLiteral("conditionsFit"), conditionsFit_},
                {QStringLiteral("lensBuilds"), lensBuilds_}, {QStringLiteral("lensBuildMs"), lensBuildMs_}};
    }

private:
    enum Relation : quint8 { NeedJob, NeedResource, NeedInput, StartJob, ReleaseResource, EmitOutput, FeedInput };
    enum Side : quint8 { NoSide, LeftSide, RightSide, UpperRight, LowerRight, UpperLeft, BelowSide, AboveSide, TrackStart };
    struct Node {
        Kind kind = JobNode;
        int index = -1;
        QString key, label, group, family, binding, variables;
        QJsonObject attrs;
        QColor colour;
        int flow = -1, track = -1;
        bool condition = false, outOfForce = false;
        // The grid: a layer along the flow and a lane across it, with an
        // offset to a sub-lane where rules of one track share a layer.
        int layer = 0;
        double along = 0, lane = 0, sub = 0;
        bool grided = false, head = false, fanIn = false, start = false, headed = false, tinted = false, trackLabel = false;
        int headLayer = 0, headRank = 0, heads = 0;
        // Geometry, in board pixels.
        QPointF at;
        double size = 10;
        Side side = NoSide;
        bool labelled = false, wraps = false;   // it has a label; the label may take two lines
        QSizeF textSize;                         // the label's extent, as the shared text rule fits it
        int font = 20;
        QRectF glyph, text, words;   // text: the label with its counter; words: without
        QPointF count;
        bool counter = false, placed = false;
    };
    // An arc of the net: a place a rule reads (into it) or marks.
    struct Arc {
        int rule = -1, place = -1;
        Relation relation = NeedJob;
        bool into = true, cross = false;
        QPolygonF path;
        std::vector<double> reach;
    };
    struct Lamp { int rule = -1, condition = -1; QRectF box; };
    struct Header { QString text; int flow = -1, layer = 0; double sub = 0; QRectF box; int font = 18; };
    struct Flow {
        std::vector<int> nodes;
        std::vector<QString> tracks;     // the binding that names each track, as text
        int subs = 1;
        bool docked = false;
        int failed = 0;                  // labels that found no free place
        QStringList unlabelled;          // the elements whose labels those are
        double scale = 1;                // the flow's sizes, as a fraction of the board's unit
        QRectF box;                      // after packing, in board pixels
    };
    // Sizes at one scale of the board, in pixels.
    struct Measures {
        double u = 1, col = 64, row = 44, sub = 22, bendIn = 16, bendRes = 9, bendOut = 16, busInset = 30, busStep = 20, margin = 8;
        double job = 12, input = 8.5, resource = 12, bar = 11, barSub = 8.5, thick = 5, line = 2.5, gap = 5;
        int font = 20, trackFont = 22, headerFont = 19;
    };
    // One block of the matrices: the rows of one vector, a column per rule.
    struct Block { QString name, sub; int rows = 0; const DesMatrix* matrix = nullptr; bool transposed = false; double top = 0; Kind kind = JobNode; };
    // A block's name beside its rows, in board units: the letter's and the
    // index's sizes, and the size the tour's map step grows the name to.
    static constexpr double blockNamePixels = 16, blockSubPixels = 11, mapNamePixels = 28;
    // The fill behind everything the board draws, over the scene.
    static QColor panelFill() { return QColor(6, 11, 24, 234); }
    struct Grid {
        double left = 0, vector = 0, labels = 0, cell = 4, top = 0;
        int vc = -1, rc = -1, u = -1, ud = -1, x = -1, vs = -1, rs = -1, us = -1, y = -1;
        std::vector<QRectF> columns;
        int rows = 0;
    };
    // A term of the rule base on the top line: where it stands there, and the
    // block and the kind of place it refers to.
    struct Term { double from = 0, to = 0; int block = -1; Kind kind = JobNode; };
    struct Run { QString text; QColor colour; bool lowered = false; int term = -1; };
    struct Reading { QString key, text; std::vector<Run> runs; double age = 1e9; bool fired = false; QColor colour; };
    struct Wait { int rule = -1; std::vector<int> lacks; };
    struct Recent { quint64 sequence = 0; qint64 at = 0; QString key, text; };

    // Seconds after a rule fires at which its dots reach the bar and then the
    // places it marks; how long its arcs, its column and its sentence stay;
    // how long a refused event flashes; how long the tour stays on a term.
    static constexpr double gathers = .42, arrives = 1.0, glows = 2.2, columnSeconds = 2.8, readingSeconds = 6.5,
                            refusedSeconds = 1.8, termSeconds = 4.5, focusSeconds = 3.5, lensLabel = 32, fadeSeconds = .5, addedSeconds = 2.5, conditionSeconds = 4;

    static double smooth(double x) { x = std::clamp(x, 0.0, 1.0); return x * x * (3 - 2 * x); }
    static double flash(double since) { return std::clamp(since < gathers ? since / gathers * .5 : 1 - (since - gathers) / 1.4, 0.0, 1.0); }
    static QFont font(double pixels, bool bold = true)
    {
        QFont result(QStringLiteral("DejaVu Sans"));
        result.setPixelSize(std::max(6, qRound(pixels))); result.setWeight(bold ? QFont::DemiBold : QFont::Normal);
        return result;
    }
    static QColor paper() { return QColor(8, 14, 28); }
    static QColor palette(int slot)
    {
        static const char* const colours[] = {"#63efff", "#ff6bc9", "#ffd166", "#9d94ff", "#5fe08a", "#ff8a42", "#6aa8ff", "#ff7a8a", "#b4f06a", "#c792ff"};
        return QColor(QLatin1String(colours[slot % 10]));
    }
    static constexpr int paletteSize = 10;
    static quint32 hashOf(const QString& text)
    {
        quint32 hash = 2166136261u;
        for (const QChar c : text) { hash ^= c.unicode(); hash *= 16777619u; }
        return hash;
    }

    // ------------------------------------------------------------------
    // What the board shows large: the rules that fired, one at a time, and
    // while nothing happens, a tour of the flows.

    // An entry of the queue: a rule that fired, an event that was refused, or
    // a step of the tour that reads a rule or a term of the rule base.
    enum FocusKind : int { NoFocus = 0, FiredFocus = 1, RefusedFocus = 2, TourRule = 3, TourTerm = 4, TourMap = 5 };
    struct Focus {
        int kind = NoFocus, rule = -1, input = -1, flow = -1, term = -1, queued = 0;
        qint64 start = 0, end = 0, lensFrom = 0, lensTo = 0;   // the engine's clock, in ms
        QString key, label, detail;
        double lens = 0;   // how far the flow has lifted out of the map, 0 to 1
    };
    // A flow's images for the lens, where it shows them (rect) and at what
    // zoom; a window shows part of the flow, around the rule in focus.
    struct Lens { QImage dim, lit; QRectF rect; double zoom = 1; bool built = false, window = false; quint64 structure = 0; double buildMs = 0; };
    // The layouts and the enlarged flows' images under way on worker threads.
    // A future of std::async waits for its task when it is destroyed, so a
    // board that goes away waits for its workers; the workers own copies of
    // what they read and hold no pointer into the board.
    struct Work {
        std::future<std::shared_ptr<DesBoard>> layout;
        Wanted wanted;                                                      // what the layout in progress is for
        std::vector<std::future<std::shared_ptr<DesBoard>>> superseded;    // replaced layouts, until their workers stop
        std::shared_ptr<std::atomic<quint64>> latest = std::make_shared<std::atomic<quint64>>(0);   // the newest layout asked for
        std::map<int, std::future<Lens>> lenses;   // by flow
        // A board that goes away stops its layouts at their next step; the
        // futures then wait for the workers.
        ~Work() { ++*latest; }
    };
    struct TourStep { int kind = TourRule, rule = -1, flow = -1, term = -1; };
    // How long the lens takes to rise and to sink; how long the lens holds
    // still on a rule before its dots run, after rising (braceMs) or with the
    // lens already up (hintMs), while a soft glow shows where the change is
    // going to happen; how long an entry stays at least, how far the queue
    // may fall behind a firing, how long the lens stays up for one entry, how
    // long each step of the tour lasts.
    static constexpr qint64 lensRiseMs = 350, lensSinkMs = 400, braceMs = 1100, hintMs = 600;
    // The glow of a rule in focus starts this long before its dots run.
    static constexpr double braceSeconds = double(braceMs) / 1000.0;
    static constexpr qint64 showMs = 2300 + lensRiseMs + braceMs, lagMs = 7000, lensMs = 3200 + lensRiseMs + braceMs, historyMs = 30000,
                            tourRuleMs = 2600, tourTermMs = 3200, tourMapMs = 3200, tourAfterMs = 1200;
    // How long the rule in focus waits, from its entry's start, before its
    // dots run: the lens's rise when this entry raised it, then the brace.
    qint64 leadOf(const Focus& focus) const
    {
        if (focus.kind != FiredFocus) return 0;
        return focus.lensFrom == focus.start ? lensRiseMs + braceMs : hintMs;
    }
    // Seconds since rule r's firing as the board shows it: for the rule in
    // focus, from its entry's start less its lead, so it is negative while
    // the lens holds still on it; for every other rule, since it fired.
    double shownSince(const DesMirror& des, std::size_t r, qint64 now) const
    {
        if (focus_.kind == FiredFocus && int(r) == focus_.rule) return double(now - focus_.start - leadOf(focus_)) / 1000.0;
        return double(now - des.rules()[r].lastFired) / 1000.0;
    }

    // The queue: every rule that fired and every event that was refused, in
    // the order the controller logged them, each shown for at least showMs.
    // An entry that would start more than lagMs after its event is shown on
    // the map only. The lens follows the current entry's flow and stays up
    // while consecutive entries share it.
    void schedule(const DesMirror& des, qint64 now)
    {
        struct Entry { int kind, rule, input, flow; qint64 at, start, end; QString key, label, detail; };
        std::vector<Entry> kept;
        qint64 cursor = std::numeric_limits<qint64>::min();
        for (const auto& event : des.events()) {
            if (now - event.at > historyMs) continue;
            Entry entry{NoFocus, -1, -1, -1, event.at, 0, 0, event.key, event.label, event.detail};
            if (event.kind == DesEvent::Fired) {
                entry.rule = ruleIndex_.value(event.key, -1);
                if (entry.rule < 0) continue;
                entry.kind = FiredFocus; entry.flow = nodes_[std::size_t(nodeOf_[RuleNode][std::size_t(entry.rule)])].flow;
            } else if (event.kind == DesEvent::Refused) {
                const int node = nodeOfKey_.value(event.key, -1);
                entry.kind = RefusedFocus; entry.flow = node < 0 ? -1 : nodes_[std::size_t(node)].flow;
                entry.input = node < 0 ? -1 : nodes_[std::size_t(node)].index;
            } else continue;
            entry.start = std::max(entry.at, cursor);
            if (entry.start - entry.at > lagMs) continue;
            cursor = entry.start + showMs;
            kept.push_back(entry);
        }
        for (std::size_t k = 0; k < kept.size(); ++k) kept[k].end = k + 1 < kept.size() ? kept[k + 1].start : kept[k].start + qint64(readingSeconds * 1000);
        const Focus before = focus_;
        focus_ = Focus();
        int current = -1;
        for (int k = 0; k < int(kept.size()); ++k) if (kept[std::size_t(k)].start <= now && now < kept[std::size_t(k)].end) current = k;
        if (current >= 0) {
            const Entry& entry = kept[std::size_t(current)];
            focus_.kind = entry.kind; focus_.rule = entry.rule; focus_.input = entry.input; focus_.flow = entry.flow;
            focus_.start = entry.start; focus_.end = entry.end; focus_.key = entry.key; focus_.label = entry.label; focus_.detail = entry.detail;
            for (const auto& other : kept) focus_.queued += other.start > now;
            // The lens rises with the first of the entries that share its
            // flow and sinks lensMs after the last of them started.
            int first = current, last = current;
            while (first > 0 && kept[std::size_t(first - 1)].flow == entry.flow && kept[std::size_t(first - 1)].end >= kept[std::size_t(first)].start
                   && kept[std::size_t(first)].start - kept[std::size_t(first - 1)].start < lensMs) --first;
            while (last + 1 < int(kept.size()) && kept[std::size_t(last + 1)].flow == entry.flow && kept[std::size_t(last + 1)].start <= kept[std::size_t(last)].start + lensMs) ++last;
            focus_.lensFrom = kept[std::size_t(first)].start;
            focus_.lensTo = std::min(kept[std::size_t(last)].end, kept[std::size_t(last)].start + lensMs);
            if (focus_.kind == FiredFocus || focus_.kind == RefusedFocus) {
                const Reading reading = readingOf(des, focus_);
                lastReading_ = reading.text; lastReadingKey_ = reading.key;
            }
        } else if (!tour_.empty()) {
            // The tour starts a moment after the last entry has gone.
            const qint64 lastEnd = kept.empty() ? std::numeric_limits<qint64>::min() / 2 : kept.back().end;
            const qint64 quiet = now - std::max(lastEnd, quietFrom(des));
            if (quiet > tourAfterMs) {
                const auto length = [](const TourStep& step) { return step.kind == TourTerm ? tourTermMs : step.kind == TourMap ? tourMapMs : tourRuleMs; };
                qint64 cycle = 0;
                for (const auto& step : tour_) cycle += length(step);
                const qint64 into = (quiet - tourAfterMs) % std::max<qint64>(1, cycle);
                qint64 at = 0;
                std::size_t k = 0;
                while (k + 1 < tour_.size() && at + length(tour_[k]) <= into) at += length(tour_[k++]);
                const TourStep& step = tour_[k];
                focus_.kind = step.kind; focus_.rule = step.rule; focus_.flow = step.kind == TourRule ? step.flow : -1; focus_.term = step.term;
                focus_.start = now - (into - at); focus_.end = focus_.start + length(step);
                if (step.rule >= 0) focus_.key = des.rules()[std::size_t(step.rule)].key;
                // The lens stays up over the steps of one flow.
                std::size_t first = k, last = k;
                qint64 from = at, to = at + length(step);
                while (first > 0 && tour_[first - 1].flow == step.flow && tour_[first - 1].kind == TourRule) { --first; from -= length(tour_[first]); }
                while (last + 1 < tour_.size() && tour_[last + 1].flow == step.flow && tour_[last + 1].kind == TourRule) { ++last; to += length(tour_[last]); }
                focus_.lensFrom = now - (into - from); focus_.lensTo = now + (to - into);
            }
        }
        if (focus_.flow >= 0 && focus_.kind != TourTerm && focus_.kind != TourMap)
            focus_.lens = smooth(double(now - focus_.lensFrom) / double(lensRiseMs)) * smooth(double(focus_.lensTo - now) / double(lensSinkMs));
        // A window moves to the rule in focus: at once when the lens rises,
        // in a short glide when the focus moves within the flow.
        if (focus_.flow >= 0 && std::size_t(focus_.flow) < lenses_.size() && lenses_[std::size_t(focus_.flow)].window) {
            const double target = focus_.rule >= 0 ? nodes_[std::size_t(nodeOf_[RuleNode][std::size_t(focus_.rule)])].at.y() : flows_[std::size_t(focus_.flow)].box.center().y();
            const auto moment = std::chrono::steady_clock::now();
            const double dt = std::chrono::duration<double>(moment - windowMoved_).count();
            windowCentre_ = focus_.flow != windowFlow_ || focus_.lens < .05 ? target : windowCentre_ + (target - windowCentre_) * std::min(1.0, dt * 5);
            windowFlow_ = focus_.flow; windowMoved_ = moment;
        }
        if (focus_.kind != before.kind || focus_.start != before.start) ++focusChanges_;
    }
    // When the controller last did anything: its newest logged event.
    static qint64 quietFrom(const DesMirror& des) { return des.events().empty() ? std::numeric_limits<qint64>::min() / 2 : des.events().back().at; }
    // The sentence for an entry.
    Reading readingOf(const DesMirror& des, const Focus& focus) const
    {
        if (focus.kind == FiredFocus || focus.kind == TourRule) return sentenceOf(des, focus.rule);
        Reading reading;
        if (focus.kind != RefusedFocus) return reading;
        const QColor ink(QStringLiteral("#eaf6ff")), warm(QStringLiteral("#ff9275"));
        const QStringList lacking = focus.detail.split(QStringLiteral(", "), Qt::SkipEmptyParts);
        reading.runs = {{focus.label, ink}, {QLatin1Char(' ') + words_.refused, warm}};
        if (!lacking.isEmpty()) reading.runs.push_back({QStringLiteral(", ") + words_.lacks + QStringLiteral(": ") + lacking.join(QStringLiteral(", ")), warm});
        reading.key = QStringLiteral("refused:") + focus.key + QLatin1Char(':') + lacking.join(QLatin1Char(','));
        reading.colour = warm;
        for (const auto& run : reading.runs) reading.text += run.text;
        return reading;
    }
    // The steps of the tour: the whole map, then a flow, one rule of each
    // family of it (in the order of its layers, at most seven), the whole map
    // again before the next flow, and at the end each term of the rule base.
    void planTour(const DesMirror& des)
    {
        tour_.clear();
        for (std::size_t f = 0; f < flows_.size(); ++f) {
            std::vector<int> rules;
            for (const int i : flows_[f].nodes) if (nodes_[std::size_t(i)].kind == RuleNode && !nodes_[std::size_t(i)].outOfForce) rules.push_back(i);
            std::stable_sort(rules.begin(), rules.end(), [&](int a, int b) { return nodes_[std::size_t(a)].along < nodes_[std::size_t(b)].along; });
            QStringList families;
            int count = 0;
            if (!rules.empty()) tour_.push_back({TourMap, -1, -1, -1});
            for (const int i : rules) {
                const Node& node = nodes_[std::size_t(i)];
                if (!node.family.isEmpty()) { if (families.contains(node.family)) continue; families << node.family; }
                if (++count > 7) break;
                tour_.push_back({TourRule, node.index, int(f), -1});
            }
        }
        (void)des;
    }
    // Where the current flow stands in the lens, in board pixels, as far as
    // it has lifted out of the map.
    QRectF lensRect() const { return lensView().first; }
    // Where a block's small name stands beside its rows: its baseline's left
    // end, in the board's own coordinates.
    QPointF blockNameAt(const Block& block) const
    {
        return QPointF(grid_.vector - grid_.labels + 2 * area_.unit, block.top + block.rows * grid_.cell / 2 + 6 * area_.unit);
    }
    // Where the lens stands, and the part of the flow it shows, both in
    // board pixels. A window shows what lies around the rule in focus, as far
    // across the flow as it reaches; the whole flow otherwise.
    std::pair<QRectF, QRectF> lensView() const
    {
        if (focus_.flow < 0 || std::size_t(focus_.flow) >= lenses_.size()) return {};
        const QRectF box = flows_[std::size_t(focus_.flow)].box;
        const Lens& lens = lenses_[std::size_t(focus_.flow)];
        QRectF source = box;
        if (lens.window) {
            source = QRectF(QPointF(), lens.rect.size() / lens.zoom);
            source.moveCenter(QPointF(box.center().x(), windowCentre_));
            source.moveLeft(std::clamp(source.left(), box.left(), std::max(box.left(), box.right() - source.width())));
            source.moveTop(std::clamp(source.top(), box.top(), std::max(box.top(), box.bottom() - source.height())));
        }
        const double e = focus_.lens;
        const QRectF to = lens.rect;
        return {QRectF(source.topLeft() * (1 - e) + to.topLeft() * e, source.size() * (1 - e) + to.size() * e), source};
    }

    // The map: the unlit net, the lit places, the motion of the marking and
    // the matrices, in board pixels.
    void drawMap(QPainter& p, const DesMirror& des, qint64 now, double t, double beat, double ratio)
    {
        const auto age = [now](qint64 stamp) { return double(now - stamp) / 1000.0; };
        const auto& rules = des.rules();
        const QColor white(QStringLiteral("#f2f8ff"));
        const auto at = [](QPointF local) { return local; };
        const auto patch = [&](const QRectF& local, double opacity) {
            if (opacity <= .02 || local.width() <= 0 || local.height() <= 0) return;
            p.setOpacity(std::min(1.0, opacity));
            p.drawImage(local, lit_, QRectF(local.topLeft() * ratio, local.size() * ratio));
        };
        const auto pen = [&](QColor colour, double alpha, double width) {
            colour.setAlphaF(std::clamp(alpha, 0.0, 1.0));
            return QPen(colour, width, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
        };
        const double u = unit_;
        p.drawImage(QRectF(QPointF(), area_.board.size()), dim_);
        // A new layout fades in over the one before it.
        const double adopted = std::chrono::duration<double>(std::chrono::steady_clock::now() - adoptedAt_).count();
        if (!fadeFrom_.isNull() && adopted < fadeSeconds) {
            p.setOpacity(1 - smooth(adopted / fadeSeconds));
            p.drawImage(QRectF(fadeArea_.topLeft() - area_.board.topLeft(), fadeArea_.size()), fadeFrom_);
            p.setOpacity(1);
        } else if (!fadeFrom_.isNull()) fadeFrom_ = QImage();
        // The board's edge keeps the music's beat.
        p.setPen(pen(QColor(99, 239, 255), .14 + .30 * beat, (1.2 + 1.6 * beat) * area_.unit)); p.setBrush(Qt::NoBrush);
        p.drawPath(panel_);
        // The flows where nothing fired a moment ago step back under a veil.
        {
            std::vector<double> active(flows_.size(), 0);
            for (std::size_t r = 0; r < rules.size(); ++r) {
                const double since = age(rules[r].lastFired);
                const int flow = nodes_[std::size_t(nodeOf_[RuleNode][r])].flow;
                if (since < 0 || since > focusSeconds || flow < 0) continue;
                active[std::size_t(flow)] = std::max(active[std::size_t(flow)], smooth(since / .25) * smooth((focusSeconds - since) / .9));
            }
            const double strongest = active.empty() ? 0 : *std::max_element(active.begin(), active.end());
            p.setPen(Qt::NoPen);
            for (std::size_t f = 0; f < flows_.size() && strongest > .02; ++f) {
                const double veil = .42 * (strongest - active[f]);
                if (veil <= .02) continue;
                QColor shade = paper(); shade.setAlphaF(veil); p.setBrush(shade);
                p.drawRoundedRect(flows_[f].box, 9 * area_.unit, 9 * area_.unit);
            }
        }
        for (std::size_t i = 0; i < nodes_.size(); ++i) {
            if (levels_[i] <= .02) continue;
            patch(nodes_[i].glyph, levels_[i]);
            patch(nodes_[i].text, levels_[i]);
        }
        for (const auto& lamp : lamps_) patch(lamp.box, levels_[std::size_t(lamp.condition)]);
        p.setOpacity(1);
        // What the new layout added glows for a moment.
        if (adopted < addedSeconds) {
            const double glow = 1 - smooth(adopted / addedSeconds);
            for (const int i : added_) {
                const Node& node = nodes_[std::size_t(i)];
                p.setPen(pen(node.colour.lighter(140), .9 * glow * (.6 + .4 * std::sin(t * 6)), 2.6 * u)); p.setBrush(Qt::NoBrush);
                if (node.kind == RuleNode) p.drawRoundedRect(node.glyph.adjusted(-4 * u, -4 * u, 4 * u, 4 * u), 3 * u, 3 * u);
                else p.drawEllipse(node.at, node.size + 7 * u, node.size + 7 * u);
            }
        }
        // A term of the rule base on the tour: its block of the matrices and
        // the places its rows stand for.
        if (focus_.kind == TourTerm && focus_.term >= 0 && std::size_t(focus_.term) < terms_.size()) {
            const Term& term = terms_[std::size_t(focus_.term)];
            const double local = double(now - focus_.start) / 1000.0, length = double(focus_.end - focus_.start) / 1000.0;
            const double strength = smooth(local / .6) * smooth((length - local) / .6);
            const QColor cyan(QStringLiteral("#63efff"));
            if (term.block >= 0) {
                const Block& block = blocks_[std::size_t(term.block)];
                const QRectF rows(grid_.left, block.top, grid_.cell * double(rules.size()), std::max(1, block.rows) * grid_.cell);
                patch(rows, .7 * strength);
                p.setOpacity(1);
                p.setPen(pen(cyan, .9 * strength, 1.6 * area_.unit)); p.setBrush(Qt::NoBrush);
                p.drawRoundedRect(QRectF(rows.topLeft() - QPointF(grid_.labels + 3, 2), rows.size() + QSizeF(grid_.labels + 6, 4)), 3, 3);
            }
            for (std::size_t i = 0; i < nodes_.size(); ++i) {
                const Node& node = nodes_[i];
                if (node.condition || node.kind != term.kind) continue;
                if (term.kind == RuleNode && rules[std::size_t(node.index)].dispatch < 0) continue;
                const double light = strength * smooth((local - .3 - node.at.x() / std::max(1.0, area_.board.width()) * 1.4) / .4);
                if (light <= .02) continue;
                p.setPen(pen(cyan, .85 * light, 1.6 * u)); p.setBrush(Qt::NoBrush);
                if (node.kind == RuleNode) p.drawRoundedRect(node.glyph.adjusted(-2 * u, -2 * u, 2 * u, 2 * u), 3 * u, 3 * u);
                else p.drawEllipse(node.at, node.size + 5 * u, node.size + 5 * u);
            }
        }
        effects(p, des, t, -1, [&](std::size_t r) { return shownSince(des, r, now); });
        // The matrices. A fired rule's column lights from the top down:
        // its conditions while its dots gather, the row of x when it fires,
        // its consequences while the dots move on.
        for (std::size_t r = 0; r < rules.size() && r < grid_.columns.size(); ++r) {
            const double since = shownSince(des, r, now);
            if (since < 0 || since > columnSeconds) continue;
            const QRectF column = grid_.columns[r];
            const double fade = since < 1.8 ? 1.0 : 1 - (since - 1.8) / (columnSeconds - 1.8);
            const double upper = smooth(since / gathers), lower = smooth((since - gathers) / (arrives - gathers));
            const double xTop = blocks_[std::size_t(grid_.x)].top, xBottom = xTop + grid_.cell;
            patch(QRectF(column.left(), column.top(), column.width(), (xTop - column.top()) * upper), fade);
            if (since >= gathers * .9) patch(QRectF(column.left(), xTop - .5, column.width(), grid_.cell + 1), fade);
            if (lower > 0) patch(QRectF(column.left(), xBottom, column.width(), (column.bottom() - xBottom) * lower), fade);
            if (focus_.kind == 1 && int(r) == focus_.rule) {
                p.setOpacity(fade);
                const Node& bar = nodes_[std::size_t(nodeOf_[RuleNode][r])];
                number(p, at(QPointF(column.center().x(), column.top() - 16 * area_.unit)), qint64(r + 1), 26 * area_.unit, ratio, true, bar.colour.lighter(130));
            }
        }
        p.setOpacity(1); p.setPen(Qt::NoPen);
        const auto cell = [&](int block, std::size_t row, double opacity) {
            if (block < 0 || opacity <= .03) return;
            QColor ink = white; ink.setAlphaF(std::min(1.0, opacity)); p.setBrush(ink);
            p.drawRect(QRectF(at(QPointF(grid_.vector, blocks_[std::size_t(block)].top + double(row) * grid_.cell + grid_.cell * .12)),
                              QSizeF(grid_.cell * .8, grid_.cell * .76)));
        };
        const double step = flash(lastFiredAge_);
        const auto lit = [&](int block, const std::vector<quint8>& bits, double opacity) { for (std::size_t j = 0; j < bits.size(); ++j) if (bits[j]) cell(block, j, opacity); };
        lit(grid_.vc, des.vc(), .95); lit(grid_.rc, des.rc(), .95); lit(grid_.u, des.u(), .95); lit(grid_.ud, des.lastUd(), step);
        lit(grid_.vs, des.lastVs(), step); lit(grid_.rs, des.lastRs(), step); lit(grid_.us, des.lastFed(), step); lit(grid_.y, des.lastY(), step);
        if (grid_.x >= 0) {
            const auto& x = des.lastX();
            for (std::size_t r = 0; r < x.size() && r < grid_.columns.size(); ++r) {
                if (!x[r]) continue;
                QColor ink = white; ink.setAlphaF(step); p.setBrush(ink);
                p.drawRect(QRectF(at(QPointF(grid_.columns[r].left() + grid_.cell * .1, blocks_[std::size_t(grid_.x)].top + grid_.cell * .1)), QSizeF(grid_.cell * .8, grid_.cell * .8)));
            }
        }

        // While the tour rests on the map, each block's name grows to a size
        // read from across a room: the small name beside the rows steps back
        // under it while it moves from there to its large place, so the name
        // is shown once. The number of the rule that fired last stands above
        // its column.
        if (focus_.kind == TourMap) {
            const double local = double(now - focus_.start) / 1000.0, length = double(focus_.end - focus_.start) / 1000.0;
            const double strength = smooth(local / .5) * smooth((length - local) / .5);
            const double U = area_.unit, big = mapNamePixels * U, shrunk = blockNamePixels / mapNamePixels;
            const double grown = shrunk + (1 - shrunk) * strength;
            const QColor ink(QStringLiteral("#eaf6ff"));
            p.setOpacity(strength);
            for (const auto& block : blocks_) {
                if (block.rows <= 0) continue;
                const QPointF small = blockNameAt(block);
                p.setPen(Qt::NoPen); p.setBrush(panelFill());
                p.drawRect(QRectF(small.x() - U, small.y() - blockNamePixels * U, grid_.labels - 2 * U, (blockNamePixels + blockSubPixels * .7) * U));
                const Patch& name = shadowed(block.name, big, ink, ratio);
                const Patch& sub = shadowed(block.sub, big * .62, ink, ratio);
                const double width = name.size.width() + (block.sub.isEmpty() ? 0 : sub.size.width());
                // From the small name's place, its top at the letter's
                // ascent above the baseline, to the large place.
                const QPointF from(small.x(), small.y() - name.size.height() * shrunk * .78);
                const QPointF to(grid_.vector - 8 * U - width, block.top + block.rows * grid_.cell / 2 - name.size.height() / 2);
                const QPointF topLeft = from + (to - from) * strength;
                p.drawImage(QRectF(topLeft, name.size * grown), name.image);
                if (!block.sub.isEmpty())
                    p.drawImage(QRectF(topLeft + QPointF(name.size.width(), name.size.height() * .45) * grown, sub.size * grown), sub.image);
            }
            for (std::size_t r = 0; r < rules.size() && r < grid_.columns.size(); ++r) {
                if (rules[r].lastFired != des.lastFiredAt() || des.lastFiredAt() == DesMirror::never) continue;
                const QRectF column = grid_.columns[r];
                number(p, at(QPointF(column.center().x(), column.top() - 16 * area_.unit)), qint64(r + 1), 26 * area_.unit, ratio, true,
                       nodes_[std::size_t(nodeOf_[RuleNode][r])].colour.lighter(130));
            }
            p.setOpacity(1);
        }
        // Counters of the parts that left, and of the controller's steps.
        for (const auto& node : nodes_)
            if (node.kind == OutputNode && node.counter)
                number(p, at(node.count), qint64(des.outputs()[std::size_t(node.index)].count), node.font * 1.0, ratio, false, white);
        number(p, at(stepAt_), qint64(des.steps()), headerFont_ * 1.0, ratio, false, white);
        p.setOpacity(1);
    }

    // The lens: the current flow lifts out of the map, drawn from its own
    // images at its zoom, with the motion of its marking drawn large and the
    // entry's rule firing again from the moment its entry began.
    void drawLens(QPainter& p, const DesMirror& des, qint64 now, double t, double ratio)
    {
        const Lens* ready = lensOf(des, focus_.flow, ratio);
        if (!ready) return;
        const Lens& lens = *ready;
        const Flow& flow = flows_[std::size_t(focus_.flow)];
        const double e = focus_.lens, U = area_.unit;
        const auto [rect, shown] = lensView();
        const double s = rect.width() / std::max(1.0, shown.width());
        const QColor colour = focus_.rule >= 0 ? nodes_[std::size_t(nodeOf_[RuleNode][std::size_t(focus_.rule)])].colour : QColor(QStringLiteral("#63efff"));
        // The map steps back around the card.
        p.setOpacity(1); p.setPen(Qt::NoPen);
        QColor shade = paper(); shade.setAlphaF(.66 * e); p.setBrush(shade);
        const QRectF map(0, headerHeight_, area_.board.width(), area_.board.height() - headerHeight_);
        p.drawRect(QRectF(map.left(), map.top(), map.width(), std::max(0.0, rect.top() - map.top())));
        p.drawRect(QRectF(map.left(), rect.bottom(), map.width(), std::max(0.0, map.bottom() - rect.bottom())));
        p.drawRect(QRectF(map.left(), rect.top(), std::max(0.0, rect.left() - map.left()), rect.height()));
        p.drawRect(QRectF(rect.right(), rect.top(), std::max(0.0, map.right() - rect.right()), rect.height()));
        // The flow's card: its ground is in the unlit image.
        const double fade = std::min(1.0, e * 1.3);
        p.setOpacity(fade);
        p.drawImage(rect, lens.dim, QRectF((shown.topLeft() - flow.box.topLeft()) * lens.zoom * ratio, shown.size() * lens.zoom * ratio));
        QColor edge = colour; edge.setAlphaF(.75 * e);
        p.setOpacity(1); p.setPen(QPen(edge, 2.6 * U)); p.setBrush(Qt::NoBrush);
        p.drawRoundedRect(rect, 8 * U * s, 8 * U * s);
        const auto toLens = [&](const QRectF& local) { return QRectF(rect.topLeft() + (local.topLeft() - shown.topLeft()) * s, local.size() * s); };
        const auto patch = [&](const QRectF& wanted, double opacity) {
            const QRectF local = wanted.intersected(shown);
            if (opacity <= .02 || local.width() <= 0 || local.height() <= 0) return;
            p.setOpacity(std::min(1.0, opacity) * fade);
            const QRectF source((local.topLeft() - flow.box.topLeft()) * lens.zoom * ratio, local.size() * lens.zoom * ratio);
            p.drawImage(toLens(local), lens.lit, source);
        };
        for (const int i : flow.nodes) {
            if (levels_[std::size_t(i)] <= .02) continue;
            patch(nodes_[std::size_t(i)].glyph, levels_[std::size_t(i)]);
            patch(nodes_[std::size_t(i)].text, levels_[std::size_t(i)]);
        }
        for (const auto& lamp : lamps_) if (nodes_[std::size_t(lamp.rule)].flow == focus_.flow) patch(lamp.box, levels_[std::size_t(lamp.condition)]);
        p.setOpacity(fade);
        for (const int i : flow.nodes) {
            const Node& node = nodes_[std::size_t(i)];
            if (node.kind == OutputNode && node.counter && shown.contains(node.count))
                number(p, toLens(QRectF(node.count, QSizeF())).topLeft(), qint64(des.outputs()[std::size_t(node.index)].count), node.font * s, ratio, false, QColor(QStringLiteral("#f2f8ff")));
        }
        p.save();
        p.setClipRect(rect);
        p.translate(rect.topLeft()); p.scale(s, s); p.translate(-shown.topLeft());
        // The tour reads a rule: its bar and arcs light softly, without dots.
        if (focus_.kind == TourRule && focus_.rule >= 0) {
            const int bar = nodeOf_[RuleNode][std::size_t(focus_.rule)];
            const double local = double(now - focus_.start) / 1000.0, length = double(focus_.end - focus_.start) / 1000.0;
            const double strength = fade * smooth(local / .5) * smooth((length - local) / .5);
            QColor ink = nodes_[std::size_t(bar)].colour.lighter(125); ink.setAlphaF(.8 * strength);
            p.setPen(QPen(ink, 3 * unit_, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin)); p.setBrush(Qt::NoBrush);
            for (const int index : arcsOf_[std::size_t(bar)]) if (arcs_[std::size_t(index)].path.size() >= 2) p.drawPolyline(arcs_[std::size_t(index)].path);
            p.setPen(Qt::NoPen); QColor core(248, 253, 255); core.setAlphaF(.9 * strength); p.setBrush(core);
            p.drawRoundedRect(nodes_[std::size_t(bar)].glyph, 2 * unit_, 2 * unit_);
        }
        p.setOpacity(fade);
        effects(p, des, t, focus_.flow, [&](std::size_t r) { return shownSince(des, r, now); });
        p.restore();
        p.setOpacity(1);
    }
    // The flow's images for the lens, or null while a worker paints them: the
    // first focus on a flow starts it, on a copy of the board.
    const Lens* lensOf(const DesMirror& des, int f, double ratio)
    {
        const Lens& lens = lenses_[std::size_t(f)];
        if (lens.built) return &lens;
        if (!work_->lenses.count(f)) {
            QElapsedTimer clock; clock.start();
            auto copy = std::make_shared<DesBoard>(*this);
            copy->work_.reset(); copy->patches_.clear();
            work_->lenses[f] = std::async(std::launch::async, [copy, f, ratio, structure = structure_]() {
                Lens lens = copy->lenses_[std::size_t(f)];
                copy->paintLens(DesMirror(), lens, f, ratio);
                lens.structure = structure;
                return lens;
            });
            structureMs_ = std::max(structureMs_, clock.nsecsElapsed() / 1e6);
        }
        return nullptr;
    }

    // The motion of the marking, in board pixels, for every flow or one:
    // who holds what, jobs in progress, what waiting parts lack, the rules
    // that fired a moment ago and refused events. sinceFired(r) says how long
    // ago rule r fired, as the drawing should show it.
    template <typename Since>
    void effects(QPainter& p, const DesMirror& des, double t, int only, Since&& sinceFired)
    {
        const auto& jobs = des.jobs();
        const auto& rules = des.rules();
        const QColor warm(QStringLiteral("#ffad5c")), red(QStringLiteral("#ff5f56"));
        const auto in = [&](int node) { return only < 0 || nodes_[std::size_t(node)].flow == only; };
        const auto at = [](QPointF local) { return local; };
        const auto onBoard = [](const QPolygonF& path) { return path; };
        const auto pen = [&](QColor colour, double alpha, double width) {
            colour.setAlphaF(std::clamp(alpha, 0.0, 1.0));
            return QPen(colour, width, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
        };
        const double u = unit_, base = p.opacity();
        (void)base;
        // Who holds each resource: its edge takes the holder's colour, and
        // the holder wears a small diamond of the resource's colour.
        for (std::size_t r = 0; r < holder_.size(); ++r) {
            const int job = holder_[r], held = nodeOf_[ResourceNode][r];
            if (job < 0 || held < 0 || !in(held)) continue;
            const Node& resource = nodes_[std::size_t(held)];
            const Node& holder = nodes_[std::size_t(nodeOf_[JobNode][std::size_t(job)])];
            const double reach = resource.size + 4.5 * u;
            const QPointF c = at(resource.at);
            p.setPen(pen(holder.colour, .9, 2.2 * u)); p.setBrush(Qt::NoBrush);
            p.drawPolygon(QPolygonF{c + QPointF(0, -reach), c + QPointF(reach, 0), c + QPointF(0, reach), c + QPointF(-reach, 0)});
        }
        for (const auto& [job, badges] : badges_) {
            if (!in(job)) continue;
            const Node& holder = nodes_[std::size_t(job)];
            for (std::size_t k = 0; k < badges.size(); ++k) {
                const Node& resource = nodes_[std::size_t(badges[k])];
                const QPointF c = at(holder.at + QPointF((holder.size + 3 * u) * .74 + double(k) * 9 * u, -(holder.size + 3 * u) * .74));
                const double s = 4.2 * u;
                p.setPen(pen(QColor(8, 14, 28), 1, 1.4 * u)); p.setBrush(resource.colour.lighter(115));
                p.drawPolygon(QPolygonF{c + QPointF(0, -s), c + QPointF(s, 0), c + QPointF(0, s), c + QPointF(-s, 0)});
            }
        }
        // A job in progress turns two arcs round its circle; a resource
        // out of service is struck through.
        for (std::size_t i = 0; i < nodes_.size(); ++i) {
            const Node& node = nodes_[i];
            if (!in(int(i))) continue;
            if (node.kind == JobNode && !jobs[std::size_t(node.index)].active.empty() && levels_[i] > .3) {
                const double radius = node.size + 4.2 * u;
                const QPointF c = at(node.at);
                p.setPen(pen(node.colour.lighter(120), .95, 2.4 * u)); p.setBrush(Qt::NoBrush);
                const int start = int(-t * 160 * 16 + double(i) * 700) % (360 * 16);
                const QRectF ring(c.x() - radius, c.y() - radius, 2 * radius, 2 * radius);
                p.drawArc(ring, start, 95 * 16); p.drawArc(ring, start + 180 * 16, 95 * 16);
            } else if (node.kind == ResourceNode && !des.resources()[std::size_t(node.index)].up) {
                const QPointF c = at(node.at); const double reach = node.size + 2.5 * u;
                p.setPen(pen(QColor(255, 122, 107), .9, 2.6 * u));
                p.drawLine(c + QPointF(-reach, reach), c + QPointF(reach, -reach));
            } else if (node.kind == InputNode && !node.condition) {
                // One more dot round the ring for each further waiting event.
                const int waiting = int(des.inputs()[std::size_t(node.index)].waiting.size());
                p.setPen(Qt::NoPen); p.setBrush(QColor(248, 253, 255, 235));
                for (int extra = 1; extra < std::min(waiting, 7); ++extra) {
                    const double angle = -1.2 + extra * .9;
                    p.drawEllipse(at(node.at + QPointF(std::cos(angle), std::sin(angle)) * (node.size + 4.5 * u)), 2.4 * u, 2.4 * u);
                }
            }
        }

        // What a waiting part still lacks.
        const double blink = .5 + .5 * std::sin(t * 5.2);
        for (const auto& wait : waits_) {
            if (!in(wait.rule)) continue;
            const Node& bar = nodes_[std::size_t(wait.rule)];
            p.setPen(pen(warm, .55 + .4 * blink, 2.2 * u)); p.setBrush(Qt::NoBrush);
            p.drawRoundedRect(QRectF(at(bar.glyph.topLeft()), bar.glyph.size()).adjusted(-3 * u, -3 * u, 3 * u, 3 * u), 3 * u, 3 * u);
            for (const int lacked : wait.lacks) {
                const Node& place = nodes_[std::size_t(lacked)];
                if (place.kind == ResourceNode) {
                    for (const int index : arcsOf_[std::size_t(wait.rule)]) {
                        const Arc& arc = arcs_[std::size_t(index)];
                        if (arc.place != lacked || !arc.into) continue;
                        QPen dashes = pen(warm, .9, 2.4 * u);
                        dashes.setCapStyle(Qt::FlatCap); dashes.setDashPattern({2.4, 2.0}); dashes.setDashOffset(-std::fmod(t * 6, 4.4));
                        p.setPen(dashes); p.setBrush(Qt::NoBrush); p.drawPolyline(onBoard(arc.path));
                    }
                    p.setPen(pen(warm, .35 + .45 * blink, 2 * u)); p.setBrush(Qt::NoBrush);
                    p.drawEllipse(at(place.at), place.size + (6 + 2 * blink) * u, place.size + (6 + 2 * blink) * u);
                } else if (place.condition) {
                    for (const auto& lamp : lamps_) {
                        if (lamp.rule != wait.rule || lamp.condition != lacked) continue;
                        p.setPen(pen(red, .5 + .5 * blink, 2.2 * u)); p.setBrush(Qt::NoBrush);
                        p.drawEllipse(at(lamp.box.center()), lamp.box.width() / 2 + 2.5 * u, lamp.box.height() / 2 + 2.5 * u);
                    }
                }
            }
        }

        // The rules that fired a moment ago: the arcs their dots ran
        // along, the dots, the bar's flash and a ripple where a dot lands.
        for (std::size_t r = 0; r < rules.size(); ++r) {
            const double since = sinceFired(r);
            const int ruleNode = nodeOf_[RuleNode][r];
            if (since < -braceSeconds - .5 || since > glows || ruleNode < 0 || !in(ruleNode)) continue;
            const Node& rule = nodes_[std::size_t(ruleNode)];
            const double fade = since < arrives + .5 ? 1.0 : 1 - (since - arrives - .5) / (glows - arrives - .5);
            const QColor bright = rule.colour.lighter(125);
            // Before the dots run (since < 0, while the lens holds still on
            // the rule) and while they run, a soft glow breathes where the
            // change is going to happen: along the rule's arcs, round its bar
            // and round each place it is going to mark. It fades as the dots
            // arrive.
            const double hint = since < 0 ? smooth((since + braceSeconds) / .45) * (.78 + .22 * std::sin(t * 4.5))
                                          : 1 - smooth((since - gathers) / (arrives + .6 - gathers));
            if (hint > .02) {
                p.setOpacity(1); p.setBrush(Qt::NoBrush);
                for (const int index : arcsOf_[std::size_t(ruleNode)]) {
                    const Arc& arc = arcs_[std::size_t(index)];
                    if (arc.path.size() < 2) continue;
                    p.setPen(pen(rule.colour, .20 * hint, 7 * u)); p.drawPolyline(onBoard(arc.path));
                    if (arc.into) continue;
                    const Node& target = nodes_[std::size_t(arc.place)];
                    p.setPen(pen(bright, .55 * hint, 2.2 * u));
                    p.drawEllipse(at(target.at), target.size + 6 * u, target.size + 6 * u);
                }
                p.setPen(pen(bright, .6 * hint, 2 * u));
                p.drawRoundedRect(QRectF(at(rule.glyph.topLeft()), rule.glyph.size()).adjusted(-3 * u, -3 * u, 3 * u, 3 * u), 3 * u, 3 * u);
            }
            if (since < 0) continue;
            for (const int index : arcsOf_[std::size_t(ruleNode)]) {
                const Arc& arc = arcs_[std::size_t(index)];
                if (arc.path.size() < 2) continue;
                const double along = arc.into ? since / gathers : (since - gathers) / (arrives - gathers);
                if (along <= 0) continue;
                const QPolygonF lit = onBoard(partial(arc, 0, smooth(along)));
                p.setOpacity(1); p.setBrush(Qt::NoBrush);
                p.setPen(pen(rule.colour, .24 * fade, 8 * u)); p.drawPolyline(lit);
                p.setPen(pen(bright, .95 * fade, 3 * u)); p.drawPolyline(lit);
                if (along < 1) {
                    if (only < 0) ++flying_;
                    const double head = smooth(along);
                    p.setPen(pen(QColor(248, 253, 255), .8, 3.4 * u)); p.drawPolyline(onBoard(partial(arc, std::max(0.0, head - .12), head)));
                    const QPointF dot = at(pointAt(arc, head));
                    p.setPen(Qt::NoPen);
                    QColor glow = rule.colour; glow.setAlphaF(.4); p.setBrush(glow); p.drawEllipse(dot, 8.5 * u, 8.5 * u);
                    p.setBrush(QColor(248, 253, 255)); p.drawEllipse(dot, 4.2 * u, 4.2 * u);
                } else if (!arc.into && since - arrives < .6) {
                    const double q = (since - arrives) / .6;
                    const Node& target = nodes_[std::size_t(arc.place)];
                    p.setPen(pen(bright, .9 * (1 - q), 2.2 * u)); p.setBrush(Qt::NoBrush);
                    const double radius = target.size + (3 + 15 * smooth(q)) * u;
                    p.drawEllipse(at(target.at), radius, radius);
                }
            }
            const double burst = (since - gathers) / .8;
            if (burst >= 0 && burst < 1) {
                p.setOpacity(1); p.setPen(Qt::NoPen);
                QColor core(248, 253, 255); core.setAlphaF(1 - burst); p.setBrush(core);
                p.drawRoundedRect(QRectF(at(rule.glyph.topLeft()), rule.glyph.size()).adjusted(-u, -u, u, u), 2 * u, 2 * u);
                p.setBrush(Qt::NoBrush);
                p.setPen(pen(bright, .85 * (1 - burst), 2.4 * u));
                const double outer = (8 + 34 * smooth(burst)) * u;
                p.drawEllipse(at(rule.at), outer, outer);
                if (burst > .16) {
                    p.setPen(pen(QColor(248, 253, 255), .6 * (1 - burst), 1.5 * u));
                    const double inner = (6 + 22 * smooth((burst - .16) / .84)) * u;
                    p.drawEllipse(at(rule.at), inner, inner);
                }
            }
        }

        // Events refused a moment ago.
        for (const auto& [node, since] : refused_) {
            if (!in(node)) continue;
            const double q = since / refusedSeconds;
            const Node& input = nodes_[std::size_t(node)];
            p.setPen(pen(red, .95 * (1 - q), 2.6 * u)); p.setBrush(Qt::NoBrush);
            const double radius = input.size + (3 + 20 * smooth(std::min(1.0, q * 1.6))) * u;
            p.drawEllipse(at(input.at), radius, radius);
            const QPointF c = at(input.at); const double reach = input.size + 3 * u;
            p.setPen(pen(red, 1 - q, 3 * u));
            p.drawLine(c + QPointF(-reach, -reach), c + QPointF(reach, reach)); p.drawLine(c + QPointF(-reach, reach), c + QPointF(reach, -reach));
        }

    }

    // The conditions named on the top line: each that is off, in a warm
    // colour, and each that changed in the last seconds, in its lamp's
    // colour; the rest show as lamps only. The names are drawn once into an
    // image for each set of names, fitted into their box in up to two lines.
    void drawConditions(QPainter& p, const DesMirror& des, double ratio)
    {
        conditionsNamed_.clear();
        if (conditionNames_.isEmpty()) return;
        const auto moment = std::chrono::steady_clock::now();
        // The latest change comes first, so that names cut off at the end of
        // the box are the ones that have been off longest.
        std::vector<std::pair<std::chrono::steady_clock::time_point, const DesMirror::Input*>> named;
        for (const auto& input : des.inputs()) {
            if (!input.condition()) continue;
            // A condition first seen counts as unchanged.
            auto seen = conditionSeen_.find(input.key);
            if (seen == conditionSeen_.end()) seen = conditionSeen_.insert(input.key, {input.on, std::chrono::steady_clock::time_point()});
            else if (seen->first != input.on) *seen = {input.on, moment};
            const bool recent = std::chrono::duration<double>(moment - seen->second).count() < conditionSeconds;
            if (!input.on || recent) named.emplace_back(seen->second, &input);
        }
        std::stable_sort(named.begin(), named.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        std::vector<Run> runs;
        QString id = QString::number(ratio) + QLatin1Char('x') + QString::number(conditionNames_.width());
        for (const auto& [since, input] : named) {
            const QColor colour = input->on ? QColor(QStringLiteral("#ffe27a")) : QColor(QStringLiteral("#ff9a8a"));
            if (!runs.empty()) runs.push_back({QStringLiteral("   "), colour});
            runs.push_back({input->label, colour});
            conditionsNamed_ << input->key;
            id += QLatin1Char('\x1f') + input->label + QLatin1Char('|') + colour.name();
        }
        if (runs.empty()) return;
        if (id != conditionsId_) {
            conditionsId_ = id;
            const QRectF device(0, 0, conditionNames_.width() * ratio, conditionNames_.height() * ratio);
            const Formatted line = formatted(runs);
            const party_text::Fit fit = party_text::fit(line.text, font(headerFont_ * .8 * ratio), device, Qt::AlignRight | Qt::AlignVCenter, 2,
                                                        12 * area_.unit * ratio, 0, line.formats);
            conditionsFit_ = fit.fits && !fit.shortened;
            QImage image(QSize(std::max(1, int(std::ceil(device.width()))), std::max(1, int(std::ceil(device.height())))), QImage::Format_ARGB32_Premultiplied);
            image.fill(Qt::transparent);
            { QPainter q(&image); q.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing); party_text::draw(q, fit); }
            conditionsImage_ = {image, QSizeF(image.width() / ratio, image.height() / ratio), 1, 0};
        }
        p.setOpacity(1);
        p.drawImage(QRectF(conditionNames_.topLeft(), conditionsImage_.size), conditionsImage_.image);
    }

    // The top line: the entry's sentence, written out as its dots move, or
    // the rule base when nothing is shown.
    void drawTopLine(QPainter& p, const DesMirror& des, qint64 now, double ratio)
    {
        drawConditions(p, des, ratio);
        const auto patch = [&](const QRectF& local, double opacity) {
            if (opacity <= .02 || local.width() <= 0 || local.height() <= 0) return;
            p.setOpacity(std::min(1.0, opacity));
            p.drawImage(local, lit_, QRectF(local.topLeft() * ratio, local.size() * ratio));
        };
        const bool reads = focus_.kind == FiredFocus || focus_.kind == RefusedFocus || focus_.kind == TourRule;
        const double age = double(now - focus_.start) / 1000.0;
        const double shown = !reads ? 0 : smooth(age / .2) * smooth(double(focus_.end - now) / 800.0);
        patch(equation_, 1 - shown);
        if (focus_.kind == TourTerm && focus_.term >= 0 && std::size_t(focus_.term) < terms_.size()) {
            const Term& term = terms_[std::size_t(focus_.term)];
            const double strength = smooth(age / .6) * smooth(double(focus_.end - now) / 600.0);
            QColor bar(QStringLiteral("#63efff")); bar.setAlphaF(.95 * strength);
            p.setOpacity(1); p.setPen(Qt::NoPen); p.setBrush(bar);
            p.drawRoundedRect(QRectF(QPointF(term.from, equationUnder_ + 2 * area_.unit), QSizeF(term.to - term.from, 3 * area_.unit)), 1.5, 1.5);
        }
        if (shown > .02) {
            const Reading reading = readingOf(des, focus_);
            const Patch& line = sentence(reading, ratio);
            double reveal = 1;
            if (focus_.kind == FiredFocus) reveal = age < gathers ? line.split * smooth(age / gathers)
                                                                  : line.split + (1 - line.split) * smooth((age - gathers) / (arrives - gathers));
            reveal = std::clamp(reveal, 0.0, 1.0);
            const QPointF corner = readingBox().topLeft();
            p.setOpacity(shown * (focus_.kind == TourRule ? .82 : 1.0));
            if (reveal > 0)
                p.drawImage(QRectF(corner, QSizeF(line.size.width() * reveal, line.size.height())), line.image,
                            QRectF(0, 0, line.image.width() * reveal, line.image.height()));
            if (reveal > .01 && reveal < 1) {
                p.setPen(Qt::NoPen); p.setBrush(reading.colour);
                p.drawRect(QRectF(corner + QPointF(line.size.width() * reveal, line.size.height() * .14), QSizeF(2.4 * area_.unit, line.size.height() * .72)));
            }
        }
        p.setOpacity(1);
    }

    // ------------------------------------------------------------------
    // The model as a graph: nodes, arcs, lamps, flows, tracks and colours.

    void build(const DesMirror& des)
    {
        nodes_.clear(); arcs_.clear(); lamps_.clear(); flows_.clear(); headers_.clear(); overlaps_.clear();
        for (auto& list : nodeOf_) list.clear();
        const auto add = [&](Kind kind, int index, const QString& key, const QString& label, const QString& group, const QJsonObject& attrs) {
            Node node; node.kind = kind; node.index = index; node.key = key; node.label = label.isEmpty() ? key : label;
            node.group = group; node.attrs = attrs;
            nodeOf_[kind].push_back(int(nodes_.size()));
            nodes_.push_back(std::move(node));
        };
        for (std::size_t i = 0; i < des.jobs().size(); ++i) { const auto& e = des.jobs()[i]; add(JobNode, int(i), e.key, e.label, e.group, e.attrs); }
        for (std::size_t i = 0; i < des.resources().size(); ++i) { const auto& e = des.resources()[i]; add(ResourceNode, int(i), e.key, e.label, e.group, e.attrs); }
        for (std::size_t i = 0; i < des.inputs().size(); ++i) {
            const auto& e = des.inputs()[i]; add(InputNode, int(i), e.key, e.label, e.group, e.attrs);
            nodes_.back().condition = e.condition();
        }
        for (std::size_t i = 0; i < des.outputs().size(); ++i) { const auto& e = des.outputs()[i]; add(OutputNode, int(i), e.key, e.label, e.group, e.attrs); }
        for (std::size_t i = 0; i < des.rules().size(); ++i) {
            const auto& rule = des.rules()[i];
            add(RuleNode, int(i), rule.key, rule.label, rule.group, {});
            Node& node = nodes_.back();
            node.outOfForce = rule.refused || !rule.resolved; node.family = rule.family;
            const QStringList variables = rule.binding.keys();
            QStringList parts, values;
            for (const auto& variable : variables) {
                parts << variable + QLatin1Char('=') + rule.binding.value(variable).toString();
                values << rule.binding.value(variable).toString();
            }
            node.variables = variables.join(QLatin1Char(','));
            node.binding = values.join(QLatin1Char(' '));
        }
        nodeOfKey_.clear(); ruleIndex_.clear();
        for (std::size_t i = 0; i < nodes_.size(); ++i) {
            if (nodes_[i].kind != RuleNode) nodeOfKey_.insert(nodes_[i].key, int(i));
            else ruleIndex_.insert(nodes_[i].key, nodes_[i].index);
        }
        arcsOf_.assign(nodes_.size(), {});
        for (std::size_t r = 0; r < des.rules().size(); ++r) {
            const auto& rule = des.rules()[r];
            const int bar = nodeOf_[RuleNode][r];
            eachPlace(rule, [&](Kind kind, int j, Relation relation, bool into) {
                if (j < 0 || std::size_t(j) >= nodeOf_[kind].size()) return;
                const int place = nodeOf_[kind][std::size_t(j)];
                if (nodes_[std::size_t(place)].condition) { lamps_.push_back({bar, place, {}}); return; }
                Arc arc; arc.rule = bar; arc.place = place; arc.relation = relation; arc.into = into;
                arcsOf_[std::size_t(bar)].push_back(int(arcs_.size())); arcsOf_[std::size_t(place)].push_back(int(arcs_.size()));
                arcs_.push_back(std::move(arc));
            });
        }

        // Flows: what the arcs join, except a fed input, which starts a part
        // of its own. A condition belongs to none; an element no rule touches
        // joins the others of its group.
        std::vector<int> parent(nodes_.size());
        std::iota(parent.begin(), parent.end(), 0);
        const auto find = [&](int x) { while (parent[std::size_t(x)] != x) x = parent[std::size_t(x)] = parent[std::size_t(parent[std::size_t(x)])]; return x; };
        for (const auto& arc : arcs_) if (arc.relation != FeedInput) parent[std::size_t(find(arc.rule))] = find(arc.place);
        QHash<int, int> flowOfRoot;
        QHash<QString, int> looseOfGroup;
        for (int i = 0; i < int(nodes_.size()); ++i) {
            Node& node = nodes_[std::size_t(i)];
            if (node.condition) continue;
            int flow = -1;
            bool joined = false;
            for (const int index : arcsOf_[std::size_t(i)]) joined = joined || arcs_[std::size_t(index)].relation != FeedInput;
            if (!joined) {
                flow = looseOfGroup.value(node.group, -1);
                if (flow < 0) { flow = int(flows_.size()); flows_.push_back({}); looseOfGroup.insert(node.group, flow); }
            } else {
                const int root = find(i);
                flow = flowOfRoot.value(root, -1);
                if (flow < 0) { flow = int(flows_.size()); flows_.push_back({}); flowOfRoot.insert(root, flow); }
            }
            node.flow = flow;
            flows_[std::size_t(flow)].nodes.push_back(i);
        }
        links_.clear();
        for (auto& arc : arcs_) {
            arc.cross = nodes_[std::size_t(arc.rule)].flow != nodes_[std::size_t(arc.place)].flow;
            if (arc.cross) links_.push_back({nodes_[std::size_t(arc.rule)].flow, nodes_[std::size_t(arc.place)].flow});
        }
        for (std::size_t f = 0; f < flows_.size(); ++f) findTracks(int(f));
        colour(des);
    }

    // Every place a rule reads or marks, by kind. The arcs, the sentence on
    // the top line and the matrices' column all list a rule's places through
    // this one function.
    template <typename Visit>
    static void eachPlace(const DesMirror::Rule& rule, Visit&& visit)
    {
        for (const int j : rule.needInputs) visit(InputNode, j, NeedInput, true);
        for (const int j : rule.needJobs) visit(JobNode, j, NeedJob, true);
        for (const int j : rule.needResources) visit(ResourceNode, j, NeedResource, true);
        for (const int j : rule.startJobs) visit(JobNode, j, StartJob, false);
        for (const int j : rule.releaseResources) visit(ResourceNode, j, ReleaseResource, false);
        for (const int j : rule.feedInputs) visit(InputNode, j, FeedInput, false);
        for (const int j : rule.emitOutputs) visit(OutputNode, j, EmitOutput, false);
    }

    // A family of rules bound over one set lays its flow out as tracks, one
    // per value. An element whose every rule is bound to the same value
    // belongs to that track.
    void findTracks(int f)
    {
        Flow& flow = flows_[std::size_t(f)];
        QHash<QString, QStringList> values;    // variables → their values, in the order of the rules
        for (const int i : flow.nodes) {
            const Node& node = nodes_[std::size_t(i)];
            if (node.kind != RuleNode || node.variables.isEmpty()) continue;
            QStringList& list = values[node.variables];
            if (!list.contains(node.binding)) list << node.binding;
        }
        QString chosen;
        for (auto it = values.constBegin(); it != values.constEnd(); ++it)
            if (it.value().size() >= 2 && (chosen.isEmpty() || it.value().size() > values.value(chosen).size()
                                           || (it.value().size() == values.value(chosen).size() && it.key() < chosen)))
                chosen = it.key();
        if (chosen.isEmpty()) return;
        const QStringList tracks = values.value(chosen);
        flow.tracks.assign(tracks.begin(), tracks.end());
        for (const int i : flow.nodes) {
            Node& node = nodes_[std::size_t(i)];
            if (node.kind == RuleNode && node.variables == chosen) node.track = int(tracks.indexOf(node.binding));
        }
        for (const int i : flow.nodes) {
            Node& node = nodes_[std::size_t(i)];
            if (node.kind == RuleNode) continue;
            int track = -2;
            for (const int index : arcsOf_[std::size_t(i)]) {
                const Arc& arc = arcs_[std::size_t(index)];
                if (arc.cross) continue;
                const int other = nodes_[std::size_t(arc.rule)].track;
                if (track == -2) track = other;
                else if (track != other) track = -1;
            }
            node.track = track < 0 ? -1 : track;
        }
    }

    // Colours: an owner's "tint", or the colour of the element's group. A
    // track takes the tint of an element in it; a rule outside a tinted track
    // takes the colour of what it starts, ends, produces or reads.
    void colour(const DesMirror& des)
    {
        QStringList groups;
        for (const auto& node : nodes_) if (node.kind != RuleNode && !groups.contains(node.group)) groups << node.group;
        for (const auto& node : nodes_) if (node.kind == RuleNode && !groups.contains(node.group)) groups << node.group;
        groups.sort();
        for (const auto& group : std::as_const(groups)) {
            if (groupColours_.contains(group)) continue;
            QList<int> used = groupColours_.values();
            const int preferred = int(hashOf(group) % paletteSize);
            int slot = preferred;
            for (int k = 0; k < paletteSize; ++k) if (!used.contains((preferred + k) % paletteSize)) { slot = (preferred + k) % paletteSize; break; }
            groupColours_.insert(group, slot);
        }
        for (auto& node : nodes_) {
            const QColor tint(node.attrs.value(QStringLiteral("tint")).toString());
            node.tinted = tint.isValid();
            node.colour = tint.isValid() ? tint : palette(groupColours_.value(node.group));
        }
        for (const auto& flow : flows_) {
            for (int t = 0; t < int(flow.tracks.size()); ++t) {
                QColor tint;
                for (const int i : flow.nodes) if (nodes_[std::size_t(i)].track == t && nodes_[std::size_t(i)].tinted) { tint = nodes_[std::size_t(i)].colour; break; }
                if (!tint.isValid()) continue;
                for (const int i : flow.nodes) if (nodes_[std::size_t(i)].track == t) nodes_[std::size_t(i)].colour = tint;
            }
        }
        for (std::size_t r = 0; r < des.rules().size(); ++r) {
            Node& node = nodes_[std::size_t(nodeOf_[RuleNode][r])];
            const Flow* flow = node.flow >= 0 ? &flows_[std::size_t(node.flow)] : nullptr;
            bool tintedTrack = false;
            if (flow && node.track >= 0)
                for (const int i : flow->nodes) tintedTrack = tintedTrack || (nodes_[std::size_t(i)].track == node.track && nodes_[std::size_t(i)].tinted);
            if (tintedTrack) continue;
            const auto& rule = des.rules()[r];
            const auto first = [&](Kind kind, const std::vector<int>& list) -> const Node* {
                for (const int j : list) {
                    const Node& other = nodes_[std::size_t(nodeOf_[kind][std::size_t(j)])];
                    if (!other.condition) return &other;
                }
                return nullptr;
            };
            const Node* from = first(JobNode, rule.startJobs);
            if (!from) from = first(JobNode, rule.needJobs);
            if (!from) from = first(OutputNode, rule.emitOutputs);
            if (!from) from = first(InputNode, rule.needInputs);
            if (!from) from = first(InputNode, rule.feedInputs);
            if (!from) from = first(ResourceNode, rule.releaseResources);
            if (!from) from = first(ResourceNode, rule.needResources);
            node.colour = from ? from->colour : palette(groupColours_.value(node.group));
        }
    }

    // ------------------------------------------------------------------
    // The grid of a flow: layers along it and lanes across it.

    void grid(int f)
    {
        Flow& flow = flows_[std::size_t(f)];
        const int n = int(flow.nodes.size());
        QHash<int, int> local;
        for (int k = 0; k < n; ++k) local.insert(flow.nodes[std::size_t(k)], k);
        const auto nodeAt = [&](int k) -> Node& { return nodes_[std::size_t(flow.nodes[std::size_t(k)])]; };
        // The arcs parts move along set the layers; resources stand beside them.
        const std::size_t count = std::size_t(n);
        std::vector<std::vector<int>> next(count), prev(count);
        for (const auto& arc : arcs_) {
            if (arc.cross || !local.contains(arc.rule) || arc.relation == NeedResource || arc.relation == ReleaseResource) continue;
            const int a = local.value(arc.into ? arc.place : arc.rule), b = local.value(arc.into ? arc.rule : arc.place);
            next[std::size_t(a)].push_back(b); prev[std::size_t(b)].push_back(a);
        }
        // Depth first from the sources; an arc back into the path is left out.
        std::vector<int> state(count, 0), post;
        std::vector<std::vector<int>> fnext(count), fprev(count);
        const auto visit = [&](int root) {
            std::vector<std::pair<int, std::size_t>> stack{{root, 0}};
            state[std::size_t(root)] = 1;
            while (!stack.empty()) {
                const int v = stack.back().first;
                const std::size_t i = stack.back().second;
                if (i < next[std::size_t(v)].size()) {
                    ++stack.back().second;
                    const int w = next[std::size_t(v)][i];
                    if (state[std::size_t(w)] == 1) continue;
                    fnext[std::size_t(v)].push_back(w); fprev[std::size_t(w)].push_back(v);
                    if (state[std::size_t(w)] == 0) { state[std::size_t(w)] = 1; stack.push_back({w, 0}); }
                } else {
                    state[std::size_t(v)] = 2; post.push_back(v); stack.pop_back();
                }
            }
        };
        for (int k = 0; k < n; ++k) if (prev[std::size_t(k)].empty() && !state[std::size_t(k)]) visit(k);
        for (int k = 0; k < n; ++k) if (!state[std::size_t(k)]) visit(k);
        const std::vector<int> topo(post.rbegin(), post.rend());
        std::vector<int> layer(count, 0), lower(count, 0);
        const auto longest = [&] {
            for (const int v : topo) {
                int l = lower[std::size_t(v)];
                for (const int w : fprev[std::size_t(v)]) l = std::max(l, layer[std::size_t(w)] + 1);
                layer[std::size_t(v)] = l;
            }
            // A source stands in the layer before its first successor.
            for (const int v : post) {
                if (!fprev[std::size_t(v)].empty() || fnext[std::size_t(v)].empty()) continue;
                int l = INT_MAX;
                for (const int w : fnext[std::size_t(v)]) l = std::min(l, layer[std::size_t(w)] - 1);
                layer[std::size_t(v)] = std::max(layer[std::size_t(v)], l);
            }
        };
        // A family's rules share a layer, and so do the rules that take one
        // resource, so that they reach it by one rail.
        for (int round = 0; round < 4; ++round) {
            longest();
            bool changed = false;
            const auto raise = [&](const std::vector<int>& members) {
                if (members.size() < 2) return;
                int top = 0;
                for (const int v : members) top = std::max(top, layer[std::size_t(v)]);
                for (const int v : members) if (layer[std::size_t(v)] < top) { lower[std::size_t(v)] = top; changed = true; }
            };
            QHash<QString, std::vector<int>> families;
            for (int k = 0; k < n; ++k) if (nodeAt(k).kind == RuleNode && !nodeAt(k).family.isEmpty()) families[nodeAt(k).family].push_back(k);
            for (const auto& members : std::as_const(families)) raise(members);
            for (int k = 0; k < n; ++k) {
                if (nodeAt(k).kind != ResourceNode) continue;
                std::vector<int> takers;
                for (const int index : arcsOf_[std::size_t(flow.nodes[std::size_t(k)])]) {
                    const Arc& arc = arcs_[std::size_t(index)];
                    if (arc.relation == NeedResource && local.contains(arc.rule)) takers.push_back(local.value(arc.rule));
                }
                raise(takers);
            }
            if (!changed) break;
        }
        longest();
        int least = INT_MAX;
        for (int k = 0; k < n; ++k) if (nodeAt(k).kind != ResourceNode) least = std::min(least, layer[std::size_t(k)]);
        if (least == INT_MAX) least = 0;
        for (int k = 0; k < n; ++k) {
            Node& node = nodeAt(k);
            node.layer = layer[std::size_t(k)] - least; node.along = node.layer; node.lane = 0; node.sub = 0;
            node.grided = false; node.head = node.fanIn = node.start = node.headed = node.trackLabel = false;
        }
        const int tracks = int(flow.tracks.size());
        const auto users = [&](int k, Relation relation) {
            std::vector<int> all;
            for (const int index : arcsOf_[std::size_t(flow.nodes[std::size_t(k)])]) {
                const Arc& arc = arcs_[std::size_t(index)];
                if (arc.relation == relation && !arc.cross && local.contains(arc.rule)) all.push_back(local.value(arc.rule));
            }
            return all;
        };

        // Occupied stretches of each lane, in layers.
        std::map<int, std::vector<std::pair<double, double>>> taken;
        const auto isFree = [&](int lane, double a0, double a1) {
            const auto found = taken.find(lane);
            if (found == taken.end()) return true;
            for (const auto& [b0, b1] : found->second) if (a0 < b1 && b0 < a1) return false;
            return true;
        };
        const auto occupy = [&](int lane, double a0, double a1) { taken[lane].push_back({std::min(a0, a1), std::max(a0, a1)}); };
        const auto settle = [&](int k, double lane) {
            Node& node = nodeAt(k);
            node.lane = lane; node.grided = true;
            occupy(int(std::lround(lane)), node.along - .42, node.along + .42);
        };

        // Tracks: their members, sub-lanes for rules of one track that share
        // a layer, and the track's own resource at its start.
        if (tracks > 0) {
            std::map<std::pair<int, int>, std::vector<int>> cells;
            for (int k = 0; k < n; ++k) {
                const Node& node = nodeAt(k);
                if (node.track >= 0 && node.kind != ResourceNode) cells[{node.track, node.layer}].push_back(k);
            }
            // A family keeps one sub-lane in every track of a layer, so its
            // rules stand in one column; a track without a rule of that family
            // leaves its sub-lane empty. A member that is not of a family of
            // the layer takes a sub-lane of its own after the families.
            std::map<int, QStringList> columnsOf;   // layer → the sub-lanes' families, in the model's order
            for (const auto& [cell, members] : cells) if (members.size() >= 2) columnsOf[cell.second];
            for (const auto& [cell, members] : cells) {
                if (!columnsOf.count(cell.second)) continue;
                QStringList& names = columnsOf[cell.second];
                for (const int k : members) {
                    const Node& node = nodeAt(k);
                    const QString slot = node.kind == RuleNode && !node.family.isEmpty() ? node.family : QStringLiteral("\x1f") + node.key;
                    if (!names.contains(slot)) names << slot;
                }
            }
            for (auto& [cell, members] : cells) {
                std::sort(members.begin(), members.end());
                if (!columnsOf.count(cell.second)) continue;
                QStringList names = columnsOf[cell.second];
                // The families come first, in the order the model lists them;
                // a member of no family keeps its place after them.
                std::stable_partition(names.begin(), names.end(), [](const QString& name) { return !name.startsWith(QLatin1Char('\x1f')); });
                flow.subs = std::max(flow.subs, int(names.size()));
                for (const int k : members) {
                    const Node& node = nodeAt(k);
                    const QString slot = node.kind == RuleNode && !node.family.isEmpty() ? node.family : QStringLiteral("\x1f") + node.key;
                    nodeAt(k).sub = double(names.indexOf(slot)) - double(names.size() - 1) / 2;
                }
            }
            // A lone member whose only neighbour stands on a sub-lane keeps to it.
            for (const auto& [cell, members] : cells) {
                if (members.size() != 1 || columnsOf.count(cell.second)) continue;
                const int v = members.front();
                std::vector<int> around = next[std::size_t(v)];
                around.insert(around.end(), prev[std::size_t(v)].begin(), prev[std::size_t(v)].end());
                if (around.size() == 1 && nodeAt(around.front()).track == nodeAt(v).track && nodeAt(around.front()).sub != 0)
                    nodeAt(v).sub = nodeAt(around.front()).sub;
            }
            for (int k = 0; k < n; ++k) {
                Node& node = nodeAt(k);
                if (node.track < 0) continue;
                if (node.kind == ResourceNode) {
                    int first = INT_MAX;
                    for (int m = 0; m < n; ++m) if (nodeAt(m).track == node.track && nodeAt(m).kind != ResourceNode) first = std::min(first, nodeAt(m).layer);
                    node.start = true; node.layer = (first == INT_MAX ? 0 : first) - 1; node.along = node.layer;
                }
                node.lane = node.track; node.grided = true;
            }
            for (int t = 0; t < tracks; ++t) occupy(t, -1e9, 1e9);
            // Inputs that several tracks read in one layer stand above them.
            std::map<int, std::vector<int>> heads;
            for (int k = 0; k < n; ++k) {
                Node& node = nodeAt(k);
                if (node.kind != InputNode || node.track >= 0) continue;
                const std::vector<int> readers = users(k, NeedInput);
                if (readers.size() < 2 || readers.size() != arcsOf_[std::size_t(flow.nodes[std::size_t(k)])].size()) continue;
                std::vector<int> lanes;
                bool one = true;
                for (const int r : readers) {
                    one = one && nodeAt(r).track >= 0 && nodeAt(r).layer == nodeAt(readers.front()).layer;
                    if (std::find(lanes.begin(), lanes.end(), nodeAt(r).track) == lanes.end()) lanes.push_back(nodeAt(r).track);
                }
                if (!one || lanes.size() < 2) continue;
                node.head = true; node.headLayer = nodeAt(readers.front()).layer; node.grided = true;
                heads[node.headLayer].push_back(k);
            }
            for (auto& [readerLayer, list] : heads) {
                // The input whose bars stand lowest gets the bus furthest left
                // and the lowest place above the tracks, so buses cross the
                // fewest lines.
                const auto lowness = [&](int k) {
                    double sum = 0; int count = 0;
                    for (const int r : users(k, NeedInput)) { sum += nodeAt(r).sub; ++count; }
                    return count ? sum / count : 0.0;
                };
                std::sort(list.begin(), list.end(), [&](int a, int b) { return lowness(a) != lowness(b) ? lowness(a) > lowness(b) : a < b; });
                for (std::size_t i = 0; i < list.size(); ++i) {
                    Node& node = nodeAt(list[i]);
                    node.headRank = int(i); node.heads = int(list.size());
                    node.along = readerLayer - .5; node.lane = -1;
                }
            }
            // Outputs that several tracks produce in one layer collect them.
            for (int k = 0; k < n; ++k) {
                Node& node = nodeAt(k);
                if (node.kind != OutputNode || node.track >= 0) continue;
                const std::vector<int> producers = users(k, EmitOutput);
                if (producers.size() < 2) continue;
                bool one = true; double sum = 0; std::vector<int> lanes;
                for (const int r : producers) {
                    one = one && nodeAt(r).track >= 0 && nodeAt(r).layer == nodeAt(producers.front()).layer;
                    sum += nodeAt(r).track;
                    if (std::find(lanes.begin(), lanes.end(), nodeAt(r).track) == lanes.end()) lanes.push_back(nodeAt(r).track);
                }
                if (!one || lanes.size() < 2) continue;
                node.fanIn = true; node.layer = nodeAt(producers.front()).layer + 1; node.along = node.layer;
                node.lane = sum / double(producers.size()); node.grided = true;
            }
        }

        // A resource stands between the layer of the rules that take it and
        // that of the rules that release it, in the first lane that is free
        // along the stretch its rails run.
        const auto placeResource = [&](int k, double from) {
            Node& node = nodeAt(k);
            const std::vector<int> takers = users(k, NeedResource), releasers = users(k, ReleaseResource);
            int take = INT_MIN, release = INT_MAX, lo = INT_MAX, hi = INT_MIN;
            for (const int r : takers) { take = std::max(take, nodeAt(r).layer); lo = std::min(lo, nodeAt(r).layer); hi = std::max(hi, nodeAt(r).layer); }
            for (const int r : releasers) { release = std::min(release, nodeAt(r).layer); lo = std::min(lo, nodeAt(r).layer); hi = std::max(hi, nodeAt(r).layer); }
            if (lo == INT_MAX) { lo = hi = 0; }
            double along = take != INT_MIN && release != INT_MAX && release > take ? (take + release) / 2.0
                         : take != INT_MIN ? take + .5 : release != INT_MAX ? release - .5 : 0;
            node.along = along; node.layer = int(std::floor(along));
            const double a0 = std::min<double>(lo, along) - .3, a1 = std::max<double>(hi, along) + .3;
            int lane = int(std::ceil(from));
            while (!isFree(lane, a0, a1)) ++lane;
            node.lane = lane; node.grided = true;
            occupy(lane, a0, a1);
        };
        double below = tracks;
        if (tracks > 0) {
            for (int k = 0; k < n; ++k) {
                Node& node = nodeAt(k);
                if (node.kind != ResourceNode || node.grided) continue;
                bool shared = false;
                for (const int r : users(k, NeedResource)) shared = shared || nodeAt(r).track >= 0;
                for (const int r : users(k, ReleaseResource)) shared = shared || nodeAt(r).track >= 0;
                if (shared) placeResource(k, below);
            }
        }

        // Everything else, in the order of the layers: each part goes to the
        // free lane nearest its placed neighbours, a chain keeps to its lane,
        // and a part with no placed neighbour starts a new lane.
        std::vector<int> pending, collecting;
        for (int k = 0; k < n; ++k) {
            if (nodeAt(k).grided || nodeAt(k).kind == ResourceNode) continue;
            // An output that several rules produce collects them once they stand.
            if (nodeAt(k).kind == OutputNode && users(k, EmitOutput).size() >= 2) collecting.push_back(k);
            else pending.push_back(k);
        }
        std::stable_sort(pending.begin(), pending.end(), [&](int a, int b) { return nodeAt(a).layer < nodeAt(b).layer; });
        const int lowest = tracks > 0 ? tracks : INT_MIN / 4;
        const auto nearest = [&](double desired, double along, bool upward) {
            int best = 0; double bestCost = 1e18;
            const int from = std::max(lowest, int(std::floor(desired)) - 12), to = int(std::ceil(desired)) + 12 + int(pending.size());
            for (int lane = from; lane <= to; ++lane) {
                if (!isFree(lane, along - .42, along + .42)) continue;
                const double cost = std::abs(lane - desired) + ((lane < desired) == upward ? 0 : .01);
                if (cost < bestCost) { bestCost = cost; best = lane; }
            }
            return best;
        };
        while (!pending.empty()) {
            bool progress = false;
            for (std::size_t i = 0; i < pending.size();) {
                const int v = pending[i];
                // A part follows what comes before it; a part with nothing
                // before it, what comes after it.
                double sum = 0; int count = 0;
                for (const int w : prev[std::size_t(v)]) if (nodeAt(w).grided && !nodeAt(w).head) { sum += nodeAt(w).lane; ++count; }
                if (!count && !prev[std::size_t(v)].empty()) { ++i; continue; }
                for (const int w : next[std::size_t(v)]) if (!count && nodeAt(w).grided && !nodeAt(w).head) { sum += nodeAt(w).lane; ++count; }
                std::vector<int> around = next[std::size_t(v)];
                around.insert(around.end(), prev[std::size_t(v)].begin(), prev[std::size_t(v)].end());
                if (!count) { ++i; continue; }
                const Node& node = nodeAt(v);
                const int lane = nearest(sum / count, node.along, node.kind == InputNode);
                settle(v, lane);
                // The line to a neighbour in the same lane is taken too.
                for (const int w : around)
                    if (nodeAt(w).grided && !nodeAt(w).head && std::lround(nodeAt(w).lane) == lane) occupy(lane, nodeAt(w).along, node.along);
                pending.erase(pending.begin() + std::ptrdiff_t(i));
                progress = true;
            }
            if (progress || pending.empty()) continue;
            // A new chain takes the first lane that is free along the whole
            // stretch of the parts still waiting that it joins.
            const int v = pending.front();
            std::vector<int> chain{v};
            for (std::size_t c = 0; c < chain.size(); ++c) {
                std::vector<int> around = next[std::size_t(chain[c])];
                around.insert(around.end(), prev[std::size_t(chain[c])].begin(), prev[std::size_t(chain[c])].end());
                for (const int w : around)
                    if (!nodeAt(w).grided && std::find(chain.begin(), chain.end(), w) == chain.end()) chain.push_back(w);
            }
            double a0 = 1e9, a1 = -1e9;
            for (const int w : chain) { a0 = std::min(a0, nodeAt(w).along); a1 = std::max(a1, nodeAt(w).along); }
            int lane = tracks > 0 ? tracks : 0;
            if (tracks == 0) {
                int top = INT_MIN;
                for (const auto& [l, spans] : taken) if (!spans.empty()) top = std::max(top, l);
                lane = top == INT_MIN ? 0 : top + 1;
            }
            while (!isFree(lane, a0 - .42, a1 + .42)) ++lane;
            settle(v, lane);
            pending.erase(pending.begin());
        }
        for (const int k : collecting) {
            Node& node = nodeAt(k);
            double sum = 0; int layer = 0;
            const std::vector<int> producers = users(k, EmitOutput);
            for (const int r : producers) { sum += nodeAt(r).lane; layer = std::max(layer, nodeAt(r).layer); }
            node.layer = layer + 1; node.along = node.layer; node.lane = sum / double(producers.size()); node.fanIn = true; node.grided = true;
            occupy(int(std::lround(node.lane)), node.along - .42, node.along + .42);
        }
        // The remaining resources stand below the rules that use them.
        for (int k = 0; k < n; ++k) {
            if (nodeAt(k).grided) continue;
            double deepest = tracks > 0 ? tracks - 1 : -1;
            for (const int r : users(k, NeedResource)) deepest = std::max(deepest, nodeAt(r).lane);
            for (const int r : users(k, ReleaseResource)) deepest = std::max(deepest, nodeAt(r).lane);
            placeResource(k, deepest + 1);
        }

        // One label per column of a track where the labels share words: the
        // words they share head the column, and what differs is the track's
        // name, which the track's start already says.
        if (tracks > 0) {
            std::map<std::tuple<int, int, double>, std::vector<int>> columns;
            for (int k = 0; k < n; ++k) {
                const Node& node = nodeAt(k);
                if (node.track < 0 || node.kind == RuleNode || node.start) continue;
                columns[{int(node.kind), node.layer, node.sub}].push_back(k);
            }
            for (const auto& [column, members] : columns) {
                if (members.size() < 2) continue;
                std::vector<QStringList> words;
                for (const int k : members) words.push_back(nodeAt(k).label.split(QLatin1Char(' '), Qt::SkipEmptyParts));
                qsizetype prefix = 0, suffix = 0;
                const auto shortest = std::min_element(words.begin(), words.end(), [](const auto& a, const auto& b) { return a.size() < b.size(); })->size();
                while (prefix < shortest && std::all_of(words.begin(), words.end(), [&](const QStringList& w) { return w[prefix] == words.front()[prefix]; })) ++prefix;
                while (suffix < shortest - prefix && std::all_of(words.begin(), words.end(), [&](const QStringList& w) {
                           return w[w.size() - 1 - suffix] == words.front()[words.front().size() - 1 - suffix]; })) ++suffix;
                if (prefix + suffix == 0) continue;
                bool named = true;
                for (std::size_t m = 0; m < members.size(); ++m) {
                    const QStringList& w = words[m];
                    named = named && w.mid(prefix, w.size() - prefix - suffix).join(QLatin1Char(' ')) == flow.tracks[std::size_t(nodeAt(members[m]).track)];
                }
                if (!named) continue;
                const QStringList& w = words.front();
                QStringList shared = w.mid(0, prefix);
                shared += w.mid(w.size() - suffix);
                headers_.push_back({shared.join(QLatin1Char(' ')), f, std::get<1>(column), std::get<2>(column), {}});
                for (const int k : members) nodeAt(k).headed = true;
            }
            // Without a resource of its own at its start, a track is named
            // by the first column whose labels differ in every track: those
            // labels stand at the tracks' start.
            bool started = false;
            for (int k = 0; k < n; ++k) started = started || nodeAt(k).start;
            if (!started) {
                for (const auto& [column, members] : columns) {
                    if (int(members.size()) != tracks) continue;
                    bool distinct = true;
                    for (std::size_t a = 0; a < members.size() && distinct; ++a)
                        for (std::size_t b = a + 1; b < members.size() && distinct; ++b) {
                            const QStringList wa = nodeAt(members[a]).label.split(QLatin1Char(' ')), wb = nodeAt(members[b]).label.split(QLatin1Char(' '));
                            for (const auto& word : wa) if (wb.contains(word)) distinct = false;
                        }
                    if (!distinct) continue;
                    for (const int k : members) nodeAt(k).trackLabel = true;
                    break;
                }
            }
        }
    }

    // ------------------------------------------------------------------
    // Geometry of one flow at one scale, in the flow's own pixels.

    Measures measures(double scale) const
    {
        Measures m;
        const double u = unit_ * scale;
        m.u = u; m.col = 54 * u; m.row = 44 * u; m.sub = 20 * u; m.bendIn = 16 * u; m.bendRes = 8 * u; m.bendOut = 16 * u;
        m.busInset = 22 * u; m.busStep = 20 * u; m.margin = 10 * u;
        m.job = 12.5 * u; m.input = 9 * u; m.resource = 12.5 * u; m.bar = 12 * u; m.barSub = 7.5 * u; m.thick = 5.4 * u; m.line = 2.6 * u; m.gap = 6 * u;
        // Labels shrink more slowly than the net when the board is full.
        const double text = unit_ * std::sqrt(scale);
        m.font = std::max(9, qRound(20 * text)); m.trackFont = std::max(10, qRound(23 * text)); m.headerFont = std::max(9, qRound(19 * text));
        return m;
    }
    // Text is fitted by the shared rule for text boxes (party_text::fit). A
    // label keeps its size and takes one line, or two where it may wrap.
    static party_text::Fit fitted(const QString& text, int pixels, const QRectF& box, int alignment, int lines)
    {
        return party_text::fit(text, font(pixels), box, alignment, lines, pixels);
    }
    static QSizeF measured(const QString& text, int pixels, double widest = 1e5, int lines = 1)
    {
        const QFontMetricsF metrics(font(pixels));
        // A line is never narrower than the label's longest word.
        for (const auto& word : text.split(QLatin1Char(' '), Qt::SkipEmptyParts)) widest = std::max(widest, metrics.horizontalAdvance(word) + 1);
        return fitted(text, pixels, QRectF(0, 0, widest, metrics.lineSpacing() * lines + 1), Qt::AlignLeft | Qt::AlignTop, lines).bounds.size();
    }
    static double lineHeight(int pixels) { return QFontMetricsF(font(pixels)).lineSpacing(); }
    // Runs of text as one text with a format for each run.
    struct Formatted { QString text; QList<QTextLayout::FormatRange> formats; };
    static Formatted formatted(const std::vector<Run>& runs)
    {
        Formatted out;
        for (const auto& run : runs) {
            QTextLayout::FormatRange range;
            range.start = int(out.text.size()); range.length = int(run.text.size());
            range.format.setForeground(run.colour);
            if (run.lowered) range.format.setVerticalAlignment(QTextCharFormat::AlignSubScript);
            out.formats << range; out.text += run.text;
        }
        return out;
    }
    // A line of runs fitted into a box, one line high.
    static party_text::Fit fittedLine(const std::vector<Run>& runs, double pixels, const QRectF& box, double minimum)
    {
        const Formatted line = formatted(runs);
        return party_text::fit(line.text, font(pixels), box, Qt::AlignLeft | Qt::AlignVCenter, 1, minimum, 0, line.formats);
    }

    // Places one flow's nodes, routes its arcs and finds a free place for each
    // label. A label that finds none widens the flow where it stands, between
    // two layers or two lanes, and the flow is laid out again. Returns the
    // flow's bounding box.
    QRectF geometry(int f, const Measures& m)
    {
        Flow& flow = flows_[std::size_t(f)];
        const int tracks = int(flow.tracks.size());
        bool returns = false;
        for (const int i : flow.nodes) {
            Node& node = nodes_[std::size_t(i)];
            node.font = m.font; node.side = NoSide; node.labelled = false; node.wraps = false; node.counter = false;
            returns = returns || node.start;
            switch (node.kind) {
            case JobNode: node.size = m.job; break;
            case ResourceNode: node.size = m.resource; break;
            case InputNode: node.size = m.input; break;
            case OutputNode: node.size = m.input; break;
            case RuleNode: node.size = flow.subs > 1 && node.track >= 0 ? m.barSub : m.bar; break;
            }
            if (node.kind == RuleNode || node.headed) continue;
            node.labelled = true;
            node.wraps = node.kind == JobNode || (node.kind == ResourceNode && !node.start);
            if (node.start || node.trackLabel) { node.font = m.trackFont; node.wraps = false; }
            node.textSize = measured(node.label, node.font, node.wraps ? 2.6 * m.col : 1e5, node.wraps ? 2 : 1);
            node.counter = node.kind == OutputNode;
        }

        // Layers and lanes, and the room each needs before labels.
        int minLayer = INT_MAX, maxLayer = INT_MIN, minLane = INT_MAX, maxLane = INT_MIN;
        for (const int i : flow.nodes) {
            const Node& node = nodes_[std::size_t(i)];
            const int l = node.head ? node.headLayer : int(std::floor(node.along));
            minLayer = std::min(minLayer, l); maxLayer = std::max(maxLayer, node.head ? l : int(std::ceil(node.along)));
            if (node.head) continue;
            minLane = std::min(minLane, int(std::floor(node.lane))); maxLane = std::max(maxLane, int(std::ceil(node.lane)));
        }
        if (minLane == INT_MAX) minLane = maxLane = 0;
        const int layers = maxLayer - minLayer + 1;
        const std::size_t columns = std::size_t(layers);
        std::vector<double> right(columns, 0), left(columns, 0), bus(columns, 0), headerHalf(columns, 0), extraX(columns, 0);
        std::map<int, double> extraY;
        for (const int i : flow.nodes) {
            const Node& node = nodes_[std::size_t(i)];
            if (node.head) {
                const std::size_t l = std::size_t(node.headLayer - minLayer);
                bus[l] = std::max(bus[l], m.busInset + m.busStep * (node.heads - 1) + m.input + m.gap);
                continue;
            }
            if (node.along != std::floor(node.along)) continue;
            const std::size_t l = std::size_t(node.layer - minLayer);
            double r = node.size, lt = node.size;
            if (node.kind == RuleNode) { lt = std::max(lt, m.bendIn + m.gap); r = std::max(r, m.bendOut + m.gap); }
            right[l] = std::max(right[l], r); left[l] = std::max(left[l], lt);
        }
        for (const auto& header : headers_) {
            if (header.flow != f) continue;
            const std::size_t l = std::size_t(header.layer - minLayer);
            headerHalf[l] = std::max(headerHalf[l], measured(header.text, m.headerFont).width() / 2);
        }
        // A track is as tall as its sub-lanes, and leaves room between tracks
        // for the line on which a track's own resource gets its token back.
        const double extent = flow.subs > 1 ? (flow.subs - 1) * m.sub / 2 + m.barSub : std::max(m.job, m.bar);
        const double trackPitch = std::max(m.row, 2 * extent + (returns ? 20 : 10) * m.u);
        double headerSpace = 0;
        for (const auto& header : headers_) if (header.flow == f) headerSpace = std::max(headerSpace, lineHeight(m.headerFont) + m.gap);
        const double headStep = std::max(m.row * .8, lineHeight(m.font) + 2 * m.gap);

        std::vector<double> xs(columns, 0);
        std::map<int, double> ys;
        double bandTop = 0;
        const auto xAt = [&](double along) {
            const double l = std::clamp(along - minLayer, 0.0, double(layers - 1));
            const int a = int(std::floor(l)), b = std::min(layers - 1, a + 1);
            return xs[std::size_t(a)] + (xs[std::size_t(b)] - xs[std::size_t(a)]) * (l - a);
        };
        const auto yAt = [&](double lane) {
            const double l = std::clamp(lane, double(minLane), double(maxLane));
            const int a = int(std::floor(l)), b = std::min(maxLane, a + 1);
            return ys[a] + (ys[b] - ys[a]) * (l - a);
        };
        // Where a track starts: left of its first place and of the buses
        // that come down into it.
        const auto trackStart = [&](int track) {
            double x = 1e18;
            for (const int i : flow.nodes) {
                const Node& node = nodes_[std::size_t(i)];
                if (node.head) x = std::min(x, node.at.x() - m.input);
                else if (node.track == track && !node.trackLabel) x = std::min(x, node.at.x() - node.size - (node.kind == RuleNode ? m.bendIn : 0));
            }
            return x - m.gap;
        };

        std::vector<QRectF> obstacles, labels;
        std::vector<int> failed;
        std::map<int, int> widened;   // per node: 1 widened across the layers, 2 across the lanes
        QRectF box;
        for (int pass = 0; pass < 8; ++pass) {
            // Columns and lanes.
            for (int l = 1; l < layers; ++l) {
                const std::size_t a = std::size_t(l - 1), b = std::size_t(l);
                const double gap = std::max({m.col, right[a] + left[b] + m.margin, headerHalf[a] + bus[b] + m.margin, headerHalf[a] + headerHalf[b] + m.margin});
                xs[b] = xs[a] + gap + extraX[a];
            }
            ys.clear(); ys[minLane] = 0;
            for (int lane = minLane; lane < maxLane; ++lane) {
                double gap = m.row;
                if (tracks > 0 && lane >= 0 && lane + 1 < tracks) gap = trackPitch;
                else if (tracks > 0 && lane == tracks - 1) gap = trackPitch / 2 + m.row * .55;
                ys[lane + 1] = ys[lane] + gap + extraY[lane];
            }
            bandTop = tracks > 0 ? yAt(0) - extent : yAt(minLane);
            for (const int i : flow.nodes) {
                Node& node = nodes_[std::size_t(i)];
                if (node.head) {
                    const double bars = xAt(node.headLayer);
                    node.at = QPointF(bars - m.busInset - m.busStep * (node.heads - 1 - node.headRank), bandTop - headerSpace - m.gap - headStep * .5);
                } else node.at = QPointF(xAt(node.along), yAt(node.lane) + node.sub * m.sub);
                node.placed = true;
                const double margin = 3 * m.u;
                node.glyph = node.kind == RuleNode ? QRectF(node.at.x() - m.thick / 2 - margin, node.at.y() - node.size - margin, m.thick + 2 * margin, 2 * node.size + 2 * margin)
                                                   : QRectF(node.at - QPointF(node.size + margin, node.size + margin), QSizeF(2 * (node.size + margin), 2 * (node.size + margin)));
            }
            route(f, m, trackPitch, extent);
            for (auto& header : headers_) {
                if (header.flow != f) continue;
                header.font = m.headerFont;
                const QSizeF size = measured(header.text, m.headerFont);
                const double w = size.width(), h = size.height();
                header.box = QRectF(xAt(header.layer) - w / 2, bandTop - m.gap * .6 - h, w, h);
            }
            // Lamps beside the rules that read a condition.
            for (std::size_t k = 0; k < lamps_.size(); ++k) {
                Lamp& lamp = lamps_[k];
                const Node& rule = nodes_[std::size_t(lamp.rule)];
                if (rule.flow != f) continue;
                int before = 0;
                for (std::size_t o = 0; o < k; ++o) before += lamps_[o].rule == lamp.rule;
                const double r = 7 * m.u;
                const QPointF c(rule.at.x() + m.thick / 2 + r + 2.5 * m.u + before * (2 * r + 2 * m.u), rule.at.y() + rule.size - r * .6);
                lamp.box = QRectF(c - QPointF(r + 2 * m.u, r + 2 * m.u), QSizeF(2 * r + 4 * m.u, 2 * r + 4 * m.u));
            }

            // What a label may not cover.
            obstacles.clear(); labels.clear(); failed.clear();
            for (const int i : flow.nodes) obstacles.push_back(nodes_[std::size_t(i)].glyph);
            for (const auto& lamp : lamps_) if (nodes_[std::size_t(lamp.rule)].flow == f) obstacles.push_back(lamp.box);
            for (const auto& header : headers_) if (header.flow == f) obstacles.push_back(header.box);
            std::vector<std::pair<QRectF, int>> lines;   // arc pieces, by the place they lead to
            for (const auto& arc : arcs_) {
                if (arc.cross || nodes_[std::size_t(arc.rule)].flow != f) continue;
                for (qsizetype k = 1; k < arc.path.size(); ++k) {
                    const QPointF a = arc.path[k - 1], b = arc.path[k];
                    const double pad = m.line;
                    if (std::abs(a.x() - b.x()) < .5 || std::abs(a.y() - b.y()) < .5) lines.push_back({QRectF(a, b).normalized().adjusted(-pad, -pad, pad, pad), arc.place});
                    else for (double s = 0; s <= 1.0001; s += 1.0 / std::max(1.0, QLineF(a, b).length() / (4 * m.u)))
                        lines.push_back({QRectF(a + (b - a) * s - QPointF(pad, pad), QSizeF(2 * pad, 2 * pad)), arc.place});
                }
            }
            // What a candidate box covers; empty when it is free.
            const auto blocking = [&](const QRectF& candidate, int self) {
                const QRectF inner = candidate.adjusted(m.u, m.u, -m.u, -m.u), wide = inner.adjusted(-m.gap * .5, -m.gap * .3, m.gap * .5, m.gap * .3);
                QRectF hit;
                for (const int i : flow.nodes) if (i != self && nodes_[std::size_t(i)].glyph.intersects(inner)) hit = hit.united(nodes_[std::size_t(i)].glyph);
                for (std::size_t k = flow.nodes.size(); k < obstacles.size(); ++k) if (obstacles[k].intersects(inner)) hit = hit.united(obstacles[k]);
                for (const auto& [piece, place] : lines) if (piece.intersects(inner)) hit = hit.united(piece);
                for (const auto& other : labels) if (other.intersects(wide)) hit = hit.united(other);
                return hit;
            };
            const auto clear = [&](const QRectF& candidate, int self) { return blocking(candidate, self).isNull(); };
            // Labels, the long ones and those with few choices first.
            std::vector<int> order;
            for (const int i : flow.nodes) if (nodes_[std::size_t(i)].labelled) order.push_back(i);
            // Labels with few places to go first; a job's label, which can go
            // to any corner of its circle, last.
            const auto rank = [&](int i) { const Node& node = nodes_[std::size_t(i)]; return int(candidates(node).size()) + (node.kind == JobNode ? 10 : 0); };
            std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return rank(a) < rank(b); });
            for (const int i : order) {
                Node& node = nodes_[std::size_t(i)];
                const std::vector<Side> sides = candidates(node);
                node.side = NoSide;
                for (const Side side : sides) {
                    node.side = side;
                    const QRectF candidate = labelBox(node, m, true, side == TrackStart ? trackStart(node.track) : 0);
                    if (clear(candidate, i)) break;
                    node.side = NoSide;
                }
                if (node.side == NoSide) { node.side = sides.front(); failed.push_back(i); }
                node.text = labelBox(node, m, true, node.side == TrackStart ? trackStart(node.track) : 0);
                node.words = labelBox(node, m, false, node.side == TrackStart ? trackStart(node.track) : 0);
                labels.push_back(node.text);
            }
            if (failed.empty()) break;
            // Make room where a label found none, in the direction of what
            // covers its first choice: between its layer and the next or the
            // one before, or between its lane and the one above or below.
            // Each label widens each way once; a label that still finds no
            // place is reported.
            bool grew = false;
            for (const int i : failed) {
                Node& node = nodes_[std::size_t(i)];
                if (node.head) continue;
                const QRectF wanted = node.text, hit = blocking(wanted, i);
                const int layer = std::clamp(int(std::floor(node.along)) - minLayer, 0, layers - 1);
                const int lane = int(std::floor(node.lane));
                const QPointF away = hit.center() - node.at;
                // Lines that run past the label up and down are moved apart;
                // what lies across its whole width is moved away above or
                // below; otherwise the label moves away from what it meets.
                const bool sideways = hit.height() >= wanted.height() * .9 ? true
                                    : hit.width() >= wanted.width() * .9 ? false : std::abs(away.x()) > std::abs(away.y()) * .8;
                const bool centred = node.side == AboveSide || node.side == BelowSide;
                int& done = widened[i];
                if (sideways && !(done & 1)) {
                    done |= 1; grew = true;
                    if (centred) {
                        // Room on both sides of a label centred on its place.
                        const double amount = std::min(wanted.width(), std::max(m.gap, wanted.width() - (hit.right() - hit.left()) + 2 * m.gap)) / 2 + m.gap;
                        const double over = std::max(std::max(0.0, hit.right() - wanted.left()), std::max(0.0, wanted.right() - hit.left()));
                        const double each = std::min(wanted.width() * .6, std::max(amount, over / 2)) + m.gap;
                        const int before = std::clamp(int(std::floor(node.along - 1e-6)) - minLayer, 0, layers - 2);
                        const int after = std::clamp(int(std::ceil(node.along + 1e-6)) - minLayer - 1, 0, layers - 2);
                        if (layers > 1) { extraX[std::size_t(before)] += each; if (after != before) extraX[std::size_t(after)] += each; }
                    } else {
                        const double amount = std::min(wanted.width(), std::max(m.gap, away.x() > 0 ? wanted.right() - hit.left() : hit.right() - wanted.left())) + m.gap;
                        if (away.x() < 0 && layer > 0) extraX[std::size_t(layer - 1)] += amount;
                        else if (layer < layers - 1) extraX[std::size_t(layer)] += amount;
                    }
                } else if (!(done & 2)) {
                    done |= 2; grew = true;
                    const double amount = std::min(wanted.height() * 1.2, std::max(m.gap, away.y() < 0 ? hit.bottom() - wanted.top() : wanted.bottom() - hit.top())) + m.gap;
                    extraY[away.y() < 0 ? lane - 1 : lane] += amount;
                } else if (!(done & 1)) {
                    done |= 1; grew = true;
                    if (layer < layers - 1) extraX[std::size_t(layer)] += std::min(wanted.width(), m.col) + m.gap;
                }
            }
            if (!grew) break;
        }
        flow.failed = int(failed.size());
        flow.unlabelled.clear();
        for (const int i : failed) flow.unlabelled << nodes_[std::size_t(i)].key;
        for (const int i : flow.nodes) {
            const Node& node = nodes_[std::size_t(i)];
            box = box.united(node.glyph);
            if (!node.text.isEmpty()) box = box.united(node.text);
        }
        for (auto& node : nodes_) if (node.flow == f && node.counter) node.count = QPointF(node.words.right() + m.gap, node.words.center().y());
        for (const auto& header : headers_) if (header.flow == f) box = box.united(header.box);
        for (const auto& lamp : lamps_) if (nodes_[std::size_t(lamp.rule)].flow == f) box = box.united(lamp.box);
        for (const auto& arc : arcs_) if (!arc.cross && nodes_[std::size_t(arc.rule)].flow == f && arc.path.size() >= 2) box = box.united(arc.path.boundingRect());
        return box.adjusted(-m.margin, -m.margin, m.margin, m.margin);
    }
    // Where a label may go, in the order it is tried.
    static std::vector<Side> candidates(const Node& node)
    {
        if (node.start) return {LeftSide};
        if (node.trackLabel) return {TrackStart, UpperRight, LowerRight};
        if (node.head) return node.headRank == 0 ? std::vector<Side>{LeftSide, AboveSide, RightSide} : std::vector<Side>{RightSide, AboveSide, LeftSide};
        switch (node.kind) {
        case InputNode: return {LeftSide, AboveSide, BelowSide, UpperRight, LowerRight};
        case JobNode: return {UpperRight, LowerRight, AboveSide, BelowSide, UpperLeft};
        case OutputNode: return {RightSide, BelowSide, AboveSide};
        case ResourceNode: return {BelowSide, AboveSide, RightSide, LeftSide, LowerRight, UpperRight};
        case RuleNode: break;
        }
        return {RightSide};
    }
    // The arcs of one flow, in the flow's own pixels.
    void route(int f, const Measures& m, double trackPitch, double extent)
    {
        const Flow& flow = flows_[std::size_t(f)];
        const auto blocked = [&](QPointF a, QPointF b, int skipA, int skipB) {
            const QRectF segment = QRectF(a, b).normalized().adjusted(-1, -1, 1, 1);
            for (const int i : flow.nodes) {
                if (i == skipA || i == skipB) continue;
                const Node& node = nodes_[std::size_t(i)];
                if (QRectF(node.at - QPointF(node.size, node.size), QSizeF(2 * node.size, 2 * node.size)).intersects(segment)) return true;
            }
            return false;
        };
        for (auto& arc : arcs_) {
            const Node& rule = nodes_[std::size_t(arc.rule)];
            if (rule.flow != f || arc.cross) continue;
            const Node& place = nodes_[std::size_t(arc.place)];
            const QPointF r = rule.at, q = place.at;
            QPolygonF path;
            const bool level = std::abs(r.y() - q.y()) < .5;
            if (place.kind == ResourceNode && place.start) {
                // A track's own resource: its token leaves along the track
                // and comes back on the line below it.
                if (arc.into) path = level ? QPolygonF{q, r} : QPolygonF{q, QPointF(r.x() - m.bendRes, q.y()), QPointF(r.x() - m.bendRes, r.y()), r};
                else {
                    const double under = q.y() + (extent + trackPitch / 2) / 2 + m.u;
                    path = {r, QPointF(r.x() + m.bendRes, r.y()), QPointF(r.x() + m.bendRes, under), QPointF(q.x(), under), q};
                }
            } else if (place.kind == ResourceNode) {
                if (level) path = arc.into ? QPolygonF{q, r} : QPolygonF{r, q};
                else path = arc.into ? QPolygonF{q, QPointF(r.x() - m.bendRes, q.y()), QPointF(r.x() - m.bendRes, r.y()), r}
                                     : QPolygonF{r, QPointF(r.x() + m.bendRes, r.y()), QPointF(r.x() + m.bendRes, q.y()), q};
            } else if (arc.into) {
                if (place.head) path = {q, QPointF(q.x(), r.y()), r};
                else if (q.x() > r.x() - m.bendIn) {
                    // A place after the rule that reads it: round below both.
                    const double under = std::max(q.y(), r.y()) + m.row / 2;
                    path = {q, QPointF(q.x() + m.bendOut, q.y()), QPointF(q.x() + m.bendOut, under), QPointF(r.x() - m.bendIn, under), QPointF(r.x() - m.bendIn, r.y()), r};
                } else if (level) path = blocked(q, r, arc.place, arc.rule) ? detour(q, r, m, trackPitch) : QPolygonF{q, r};
                else {
                    const double bend = r.x() - m.bendIn, dy = std::abs(r.y() - q.y());
                    path = bend - dy >= q.x() + place.size ? QPolygonF{q, QPointF(bend - dy, q.y()), QPointF(bend, r.y()), r}
                                                           : QPolygonF{q, QPointF(bend, q.y()), QPointF(bend, r.y()), r};
                }
            } else {
                if (place.fanIn) path = {r, QPointF(r.x() + m.bendOut, r.y()), QPointF(r.x() + m.bendOut, q.y()), q};
                else if (q.x() < r.x() + m.bendOut) {
                    const double under = std::max(q.y(), r.y()) + m.row / 2;
                    path = {r, QPointF(r.x() + m.bendOut, r.y()), QPointF(r.x() + m.bendOut, under), QPointF(q.x() - m.bendIn, under), QPointF(q.x() - m.bendIn, q.y()), q};
                } else if (level) path = blocked(r, q, arc.place, arc.rule) ? detour(r, q, m, trackPitch) : QPolygonF{r, q};
                else {
                    const double bend = r.x() + m.bendOut, dy = std::abs(r.y() - q.y());
                    path = bend + dy <= q.x() - place.size ? QPolygonF{r, QPointF(bend, r.y()), QPointF(bend + dy, q.y()), q}
                                                           : QPolygonF{r, QPointF(bend, r.y()), QPointF(bend, q.y()), q};
                }
            }
            arc.path = path;
        }
    }
    // A straight arc that would cross other places goes round below them.
    static QPolygonF detour(QPointF a, QPointF b, const Measures& m, double pitch)
    {
        const double under = a.y() + std::max(m.row, pitch) / 2;
        return {a, QPointF(a.x() + m.bendOut, a.y()), QPointF(a.x() + m.bendOut, under), QPointF(b.x() - m.bendIn, under), QPointF(b.x() - m.bendIn, b.y()), b};
    }
    // A label's box on one side of its place; a track's label ends at `start`.
    QRectF labelBox(const Node& node, const Measures& m, bool withCounter = true, double start = 0) const
    {
        if (node.side == NoSide || !node.labelled) return {};
        const double w = node.textSize.width() + (node.counter && withCounter ? QFontMetricsF(font(node.font)).horizontalAdvance(QStringLiteral("000")) + m.gap : 0);
        const double h = node.textSize.height();
        const QPointF c = node.at;
        const double reach = node.size + m.gap, corner = node.size * .6 + m.gap * .5;
        switch (node.side) {
        case LeftSide: return QRectF(c.x() - reach - w, c.y() - h / 2, w, h);
        case RightSide: return QRectF(c.x() + reach, c.y() - h / 2, w, h);
        case UpperRight: return QRectF(c.x() + corner, c.y() - corner - h, w, h);
        case LowerRight: return QRectF(c.x() + corner, c.y() + corner, w, h);
        case UpperLeft: return QRectF(c.x() - corner - w, c.y() - corner - h, w, h);
        case BelowSide: return QRectF(c.x() - w / 2, c.y() + reach, w, h);
        case AboveSide: return QRectF(c.x() - w / 2, c.y() - reach - h, w, h);
        case TrackStart: return QRectF(start - w, c.y() - node.sub * m.sub - h / 2, w, h);
        case NoSide: break;
        }
        return {};
    }

    // ------------------------------------------------------------------
    // The whole board: the top line, the flows packed into the space left
    // of the matrices, and the matrices.

    void layout(const DesMirror& des)
    {
        unit_ = area_.unit;
        build(des);
        for (std::size_t f = 0; f < flows_.size(); ++f) grid(int(f));
        const double W = area_.board.width(), H = area_.board.height(), U = area_.unit;
        headerHeight_ = 84 * U;
        readingFont_ = 44 * U; headerFont_ = 26 * U;
        const double pad = 16 * U;

        // The matrices: a column per rule, square cells as tall as the
        // content lets them be.
        blocks_.clear();
        grid_ = Grid();
        const auto block = [&](const char* name, const char* sub, int rows, const DesMatrix* matrix, bool transposed, Kind kind) {
            blocks_.push_back({QLatin1String(name), QLatin1String(sub), rows, matrix, transposed, 0, kind});
            return int(blocks_.size()) - 1;
        };
        grid_.vc = block("F", "v", int(des.jobs().size()), &des.fv(), true, JobNode);
        grid_.rc = block("F", "r", int(des.resources().size()), &des.fr(), true, ResourceNode);
        grid_.u = block("F", "u", int(des.inputs().size()), &des.fu(), true, InputNode);
        grid_.ud = block("F", "D", des.fd().columns, &des.fd(), true, RuleNode);
        grid_.x = block("x", "", 1, nullptr, false, RuleNode);
        grid_.vs = block("S", "v", int(des.jobs().size()), &des.sv(), false, JobNode);
        grid_.rs = block("S", "r", int(des.resources().size()), &des.sr(), false, ResourceNode);
        grid_.us = block("S", "u", int(des.inputs().size()), &des.su(), false, InputNode);
        grid_.y = block("S", "y", int(des.outputs().size()), &des.sy(), false, OutputNode);
        grid_.rows = 0;
        for (const auto& b : blocks_) grid_.rows += b.rows;
        const int nRules = int(des.rules().size());
        const double contentTop = headerHeight_ + 6 * U, contentBottom = H - pad;
        const double between = 2.2;
        grid_.cell = std::clamp((contentBottom - contentTop - 14 * U) / (grid_.rows + between * double(blocks_.size() - 1)), 2.0, 9.0 * U);
        grid_.cell = std::min(grid_.cell, std::max(2.0, 180 * U / std::max(1, nRules)));
        grid_.labels = 30 * U;
        const double matrixWidth = grid_.labels + grid_.cell * 1.6 + grid_.cell * nRules;
        grid_.left = W - pad - grid_.cell * nRules;
        grid_.vector = grid_.left - grid_.cell * 1.4;
        double y = contentTop + 10 * U;
        grid_.top = y;
        for (auto& b : blocks_) { b.top = y; y += (b.rows + between) * grid_.cell; }
        const double matrixBottom = y - between * grid_.cell;
        grid_.columns.clear();
        for (int r = 0; r < nRules; ++r) grid_.columns.push_back(QRectF(grid_.left + r * grid_.cell, grid_.top - .5, grid_.cell, matrixBottom - grid_.top + 1));

        // The flows, at the largest scale at which they all fit: the flow of
        // the marked resources first, at the top left and above the
        // performers' docks, the others where the skyline is lowest.
        const QRectF region(pad, contentTop, W - 2 * pad - matrixWidth - 20 * U, contentBottom - contentTop);
        const double dockedBottom = std::min(region.bottom(), area_.dockedBottom - area_.board.top());
        docked_ = -1;
        for (std::size_t f = 0; f < flows_.size(); ++f) {
            flows_[f].docked = false;
            for (const int i : flows_[f].nodes)
                if (nodes_[std::size_t(i)].kind == ResourceNode && !nodes_[std::size_t(i)].attrs.value(QStringLiteral("mark")).toString().isEmpty()) flows_[f].docked = true;
            if (flows_[f].docked && docked_ < 0) docked_ = int(f);
        }
        std::vector<QRectF> local(flows_.size());
        std::vector<QPointF> placed(flows_.size());
        // The flow whose performers stand below it is drawn larger than the
        // rest, as large as its space lets it be, up to `emphasis` times.
        const double emphasis = 1.3, gap = 14 * U;
        double dockedMost = 1.6;
        if (docked_ >= 0) {
            double lo = .3, hi = 1.6;
            for (int k = 0; k < 9; ++k) {
                const double mid = (lo + hi) / 2;
                const QRectF box = geometry(docked_, measures(mid));
                if (box.height() <= dockedBottom - region.top() && box.width() <= region.width() * .6) lo = mid; else hi = mid;
            }
            dockedMost = lo;
        }
        const auto scaleOf = [&](int f, double scale) { return f == docked_ ? std::min(scale * emphasis, dockedMost) : scale; };
        // Orders to pack in: largest first by area, by height and by width,
        // then fixed shuffles of the same; the first order that fits wins.
        std::vector<std::vector<int>> orders;
        {
            std::vector<int> base(flows_.size());
            std::iota(base.begin(), base.end(), 0);
            quint32 seed = 0x9e3779b9u;
            for (int k = 0; k < 160; ++k) {
                std::vector<int> order = base;
                if (k >= 3) for (std::size_t i = order.size(); i > 1; --i) { seed = seed * 1664525u + 1013904223u; std::swap(order[i - 1], order[seed % i]); }
                else std::stable_sort(order.begin(), order.end(), [&, k](int a, int b) {
                    const QRectF& p = local[std::size_t(a)];
                    const QRectF& q = local[std::size_t(b)];
                    return k == 1 ? p.height() > q.height() : k == 2 ? p.width() > q.width() : p.height() * p.width() > q.height() * q.width();
                });
                orders.push_back(order);
            }
        }
        const auto attempt = [&](double scale) {
            for (std::size_t f = 0; f < flows_.size(); ++f) {
                flows_[f].scale = scaleOf(int(f), scale);
                local[f] = geometry(int(f), measures(flows_[f].scale));
            }
            for (int k = 0; k < int(orders.size()); ++k) {
                if (k < 3) {
                    // The first three orders follow the boxes at this scale.
                    std::stable_sort(orders[std::size_t(k)].begin(), orders[std::size_t(k)].end(), [&, k](int a, int b) {
                        const QRectF& p = local[std::size_t(a)];
                        const QRectF& q = local[std::size_t(b)];
                        return k == 1 ? p.height() > q.height() : k == 2 ? p.width() > q.width() : p.height() * p.width() > q.height() * q.width();
                    });
                }
                if (pack(local, placed, region, dockedBottom, gap, orders[std::size_t(k)])) return true;
            }
            return false;
        };
        double lo = .3, hi = 1.6;
        if (!attempt(lo)) hi = lo;
        else for (int k = 0; k < 9; ++k) { const double mid = (lo + hi) / 2; if (attempt(mid)) lo = mid; else hi = mid; }
        scale_ = lo;
        attempt(scale_);
        // Of the orders that fit, the one that leaves the large flows highest
        // and the arrangement most compact.
        {
            double best = 1e300; int chosen = -1;
            std::vector<QPointF> trial;
            for (int k = 0; k < int(orders.size()); ++k) {
                if (!pack(local, trial, region, dockedBottom, gap, orders[std::size_t(k)])) continue;
                double cost = 0, bottom = 0;
                for (std::size_t f = 0; f < flows_.size(); ++f) {
                    cost += local[f].width() * local[f].height() * (trial[f].y() + local[f].height() / 2);
                    bottom = std::max(bottom, trial[f].y() + local[f].height());
                }
                cost += bottom * region.width() * region.height() * .1;
                if (cost < best) { best = cost; chosen = k; placed = trial; }
            }
            (void)chosen;
        }
        const Measures m = measures(scale_);
        labelPixels_ = m.font; smallestLabel_ = std::min(m.font, m.headerFont);
        dockedLabel_ = docked_ >= 0 ? measures(flows_[std::size_t(docked_)].scale).font : m.font;
        // Centre the arrangement in the space it was packed into.
        double used = 0;
        for (std::size_t f = 0; f < flows_.size(); ++f) used = std::max(used, placed[f].x() + local[f].width() - region.left());
        const double spare = std::max(0.0, (region.width() - used) / 2);
        for (std::size_t f = 0; f < flows_.size(); ++f) {
            const QPointF shift = placed[f] + QPointF(spare, 0) - local[f].topLeft();
            flows_[f].box = local[f].translated(shift);
            for (const int i : flows_[f].nodes) {
                Node& node = nodes_[std::size_t(i)];
                node.at += shift; node.glyph.translate(shift);
                if (!node.text.isEmpty()) { node.text.translate(shift); node.words.translate(shift); }
                node.count += shift;
            }
            for (auto& header : headers_) if (header.flow == int(f)) header.box.translate(shift);
            for (auto& lamp : lamps_) if (nodes_[std::size_t(lamp.rule)].flow == int(f)) lamp.box.translate(shift);
            for (auto& arc : arcs_) if (!arc.cross && nodes_[std::size_t(arc.rule)].flow == int(f)) arc.path.translate(shift);
        }
        // An input that a rule of another flow feeds: the arc arches over.
        for (auto& arc : arcs_) {
            if (!arc.cross) continue;
            const Node& rule = nodes_[std::size_t(arc.rule)];
            const Node& place = nodes_[std::size_t(arc.place)];
            const QPointF a = rule.at + QPointF(m.bendOut, 0), b = place.at;
            const double lift = std::max(40 * U, QLineF(a, b).length() * .28);
            const QPointF c((a.x() + b.x()) / 2, std::min(a.y(), b.y()) - lift);
            QPolygonF path{rule.at};
            for (int k = 0; k <= 28; ++k) {
                const double s = k / 28.0;
                path << a * (1 - s) * (1 - s) + c * 2 * s * (1 - s) + b * s * s;
            }
            arc.path = path;
        }
        for (auto& arc : arcs_) {
            arc.reach.assign(1, 0);
            for (qsizetype i = 1; i < arc.path.size(); ++i) arc.reach.push_back(arc.reach.back() + QLineF(arc.path[i - 1], arc.path[i]).length());
        }

        // The top line: the reading on the left, the conditions and the step
        // counter on the right.
        equationBaseline_ = headerHeight_ * .62;
        readingLeft_ = pad + 6 * U;
        double right = W - pad;
        const QFontMetricsF counter(font(headerFont_));
        stepAt_ = QPointF(right - counter.horizontalAdvance(QStringLiteral("00000")), equationBaseline_ - counter.ascent() * .38);
        right = stepAt_.x() - 10 * U;
        const QString step = words_.step;
        const double stepWidth = QFontMetricsF(font(headerFont_ * .8, false)).horizontalAdvance(step) + 2;
        stepWordBox_ = QRectF(right - stepWidth, 0, stepWidth, headerHeight_);
        right = stepWordBox_.left() - 30 * U;
        // Every condition is a lamp in a row; the conditions that are off or
        // changed a moment ago are named beside the row, in a box of their
        // own (drawTopLine), so that many conditions do not crowd the
        // reading out.
        int conditions = 0;
        for (int k = int(nodeOf_[InputNode].size()) - 1; k >= 0; --k) {
            Node& node = nodes_[std::size_t(nodeOf_[InputNode][std::size_t(k)])];
            if (!node.condition) continue;
            node.font = qRound(headerFont_ * .85); node.size = 9 * U; node.side = NoSide; node.labelled = false; node.wraps = false;
            node.at = QPointF(right - node.size, equationBaseline_ - counter.ascent() * .38);
            node.glyph = QRectF(node.at - QPointF(node.size + 3 * U, node.size + 3 * U), QSizeF(2 * node.size + 6 * U, 2 * node.size + 6 * U));
            node.text = node.words = QRectF();
            node.placed = true;
            right = node.at.x() - node.size - 10 * U;
            ++conditions;
        }
        conditionNames_ = QRectF();
        if (conditions > 0) {
            conditionNames_ = QRectF(right - W * .24, 0, W * .24, headerHeight_);
            right = conditionNames_.left() - 16 * U;
        }
        readingWidth_ = right - readingLeft_ - 10 * U;
        equation_ = QRectF(readingLeft_ - 4 * U, 4 * U, readingWidth_ + 8 * U, headerHeight_ - 8 * U);

        // The board's outline: the top line, and the flows' space down to the
        // docks where the performers stand, or to the bottom elsewhere. What
        // the outline leaves out at the lower left, below the docked flow, is
        // the cut (cutBox()).
        panel_ = QPainterPath();
        panel_.setFillRule(Qt::WindingFill);
        cut_ = QRectF();
        const double radius = 12 * U;
        if (docked_ >= 0) {
            const QRectF docked = flows_[std::size_t(docked_)].box;
            const double split = std::clamp(docked.right() + 7 * U, pad * 2, W - pad * 2);
            const double upperBottom = dockedBottom + pad * .6;
            QPainterPath upper, rest;
            upper.addRoundedRect(QRectF(.75, .75, split - .75, upperBottom), radius, radius);
            rest.addRoundedRect(QRectF(split - radius * 2, .75, W - split + radius * 2 - 1.5, H - 1.5), radius, radius);
            panel_ = upper.united(rest);
            if (upperBottom < H) cut_ = QRectF(0, upperBottom, split - radius * 2, H - upperBottom);
        } else panel_.addRoundedRect(QRectF(.75, .75, W - 1.5, H - 1.5), radius, radius);
        panel_ = panel_.simplified();

        // The lens: each flow lifted out of the map so that its labels reach
        // lensLabel pixels, as far as the space left of the matrices allows,
        // centred where the flow stands and kept inside that space.
        {
            const QRectF space(pad, headerHeight_ + 6 * U, grid_.vector - grid_.labels - 14 * U - pad, H - pad - headerHeight_ - 6 * U);
            lenses_.assign(flows_.size(), Lens());
            for (std::size_t f = 0; f < flows_.size(); ++f) {
                const QRectF box = flows_[f].box;
                const double label = measures(flows_[f].scale).font;
                // The lens may reach over the docks; the performers there
                // are drawn in front of the board.
                const auto fit = [&](const QRectF& room, double& zoom) {
                    zoom = std::clamp(std::min({lensLabel * U / std::max(1.0, label), room.width() / std::max(1.0, box.width()),
                                                room.height() / std::max(1.0, box.height()), 3.0}), 1.0, 3.0);
                    QRectF rect(QPointF(), box.size() * zoom);
                    rect.moveCenter(box.center());
                    rect.moveLeft(std::clamp(rect.left(), room.left(), std::max(room.left(), room.right() - rect.width())));
                    rect.moveTop(std::clamp(rect.top(), room.top(), std::max(room.top(), room.bottom() - rect.height())));
                    return rect;
                };
                double zoom = 1;
                QRectF rect = fit(space, zoom);
                // A flow that would not reach lensLabel as a whole is shown
                // through a window at that size, which follows the rule.
                const double wanted = std::min(3.0, lensLabel * U / std::max(1.0, label));
                if (zoom < wanted * .97) {
                    zoom = wanted;
                    rect = QRectF(QPointF(), QSizeF(std::min(space.width(), box.width() * zoom), std::min(space.height(), box.height() * zoom)));
                    rect.moveCenter(box.center());
                    rect.moveLeft(std::clamp(rect.left(), space.left(), std::max(space.left(), space.right() - rect.width())));
                    rect.moveTop(std::clamp(rect.top(), space.top(), std::max(space.top(), space.bottom() - rect.height())));
                    lenses_[f].window = true;
                }
                // An enlarged flow stays inside the board's outline, out of
                // the cut: it rises above the cut as far as the space lets
                // it, then moves right of it, and when neither clears it, it
                // is drawn smaller above it.
                if (!cut_.isEmpty() && rect.intersects(cut_)) {
                    const double above = cut_.top() - 4 * U;
                    rect.moveBottom(std::max(space.top() + rect.height(), above));
                    if (rect.intersects(cut_)) {
                        QRectF beside = rect;
                        beside.moveLeft(std::max(rect.left(), cut_.right() + 4 * U));
                        if (beside.right() <= space.right() + .5) rect = beside;
                    }
                    if (rect.intersects(cut_) && above > space.top() + 1) {
                        const double scale = std::min(1.0, (above - space.top()) / std::max(1.0, rect.height()));
                        zoom *= scale;
                        const QPointF centre = rect.center();
                        rect = QRectF(QPointF(), rect.size() * scale);
                        rect.moveCenter(centre);
                        rect.moveBottom(above);
                        rect.moveLeft(std::clamp(rect.left(), space.left(), std::max(space.left(), space.right() - rect.width())));
                    }
                }
                lenses_[f].rect = rect; lenses_[f].zoom = zoom;
            }
            planTour(des);
        }
        // Where label boxes cover each other or a place.
        overlaps_.clear();
        std::vector<std::pair<QString, QRectF>> boxes;
        for (const auto& node : nodes_) {
            if (!node.text.isEmpty()) boxes.push_back({node.key + QStringLiteral(" label"), node.text});
            if (node.placed) boxes.push_back({node.key, node.glyph.adjusted(2 * m.u, 2 * m.u, -2 * m.u, -2 * m.u)});
        }
        const auto own = [](const QString& a, const QString& b) { return a + QStringLiteral(" label") == b || b + QStringLiteral(" label") == a; };
        for (const auto& header : headers_) boxes.push_back({header.text + QStringLiteral(" header"), header.box});
        for (std::size_t a = 0; a < boxes.size(); ++a)
            for (std::size_t b = a + 1; b < boxes.size(); ++b) {
                const bool labelA = boxes[a].first.endsWith(QStringLiteral(" label")) || boxes[a].first.endsWith(QStringLiteral(" header"));
                const bool labelB = boxes[b].first.endsWith(QStringLiteral(" label")) || boxes[b].first.endsWith(QStringLiteral(" header"));
                if ((!labelA && !labelB) || own(boxes[a].first, boxes[b].first)) continue;
                if (boxes[a].second.intersects(boxes[b].second)) overlaps_ << boxes[a].first + QStringLiteral(" / ") + boxes[b].first;
            }
        for (std::size_t f = 0; f < flows_.size(); ++f)
            for (std::size_t g = f + 1; g < flows_.size(); ++g)
                if (flows_[f].box.adjusted(m.margin, m.margin, -m.margin, -m.margin).intersects(flows_[g].box.adjusted(m.margin, m.margin, -m.margin, -m.margin)))
                    overlaps_ << QStringLiteral("flow %1 / flow %2").arg(f).arg(g);
        for (std::size_t f = 0; f < flows_.size(); ++f)
            if (flows_[f].box.right() > grid_.left - grid_.labels - grid_.cell * 1.6) overlaps_ << QStringLiteral("flow %1 / matrices").arg(f);
        for (const auto& node : nodes_) if (!node.placed) overlaps_ << node.key + QStringLiteral(" unplaced");
        for (const auto& flow : flows_) for (const auto& key : flow.unlabelled) overlaps_ << key + QStringLiteral(" label without a free place");
    }

    // Packs the flows' boxes into the region: the docked flow at the top
    // left, the rest largest first, each where it comes to lie highest. The
    // docked flow's columns end at dockedBottom; elsewhere the region's
    // bottom holds.
    bool pack(const std::vector<QRectF>& boxes, std::vector<QPointF>& at, const QRectF& region, double dockedBottom, double gap, std::vector<int> order) const
    {
        struct Segment { double x0, x1, y; };
        std::vector<Segment> skyline{{region.left(), region.right(), region.top()}};
        double dockedRight = region.left();
        const auto heightOver = [&](double x0, double x1) {
            double y = region.top();
            for (const auto& s : skyline) if (s.x0 < x1 - .01 && x0 < s.x1 - .01) y = std::max(y, s.y);
            return y;
        };
        // Under the docked flow the performers stand, so a box that reaches
        // into its span ends where the docked flow has to end.
        const auto bottomOver = [&](double x0, double) { return x0 < dockedRight + gap ? std::min(dockedBottom, region.bottom()) : region.bottom(); };
        const auto raise = [&](double x0, double x1, double y) {
            std::vector<Segment> next;
            for (const auto& s : skyline) {
                if (s.x1 <= x0 || s.x0 >= x1) { next.push_back(s); continue; }
                if (s.x0 < x0) next.push_back({s.x0, x0, s.y});
                if (s.x1 > x1) next.push_back({x1, s.x1, s.y});
            }
            next.push_back({x0, x1, y});
            std::sort(next.begin(), next.end(), [](const Segment& a, const Segment& b) { return a.x0 < b.x0; });
            skyline = next;
        };
        std::stable_partition(order.begin(), order.end(), [&](int f) { return f == docked_; });
        // A flow that feeds another's input goes right before it, so the arc
        // between them stays short.
        std::vector<int> linked;
        for (const int f : order) {
            if (std::find(linked.begin(), linked.end(), f) != linked.end()) continue;
            linked.push_back(f);
            for (const auto& [a, b] : links_) {
                const int other = a == f ? b : b == f ? a : -1;
                if (other >= 0 && other != docked_ && std::find(linked.begin(), linked.end(), other) == linked.end()) linked.push_back(other);
            }
        }
        order = linked;
        at.assign(boxes.size(), QPointF());
        for (const int f : order) {
            const double w = boxes[std::size_t(f)].width(), h = boxes[std::size_t(f)].height();
            if (f == docked_) {
                if (w > region.width() || region.top() + h > dockedBottom) return false;
                at[std::size_t(f)] = region.topLeft();
                raise(region.left(), region.left() + w + gap, region.top() + h + gap);
                dockedRight = region.left() + w;
                continue;
            }
            double bestY = 1e18, bestX = 0;
            std::vector<double> starts;
            for (const auto& s : skyline) { starts.push_back(s.x0); starts.push_back(s.x1 - w); }
            for (const double x : starts) {
                if (x < region.left() - .01 || x + w > region.right() + .01) continue;
                const double y = heightOver(x, x + w);
                if (y + h > bottomOver(x, x + w) + .01) continue;
                if (y < bestY - .01 || (std::abs(y - bestY) < .01 && x < bestX)) { bestY = y; bestX = x; }
            }
            if (bestY > 1e17) return false;
            at[std::size_t(f)] = QPointF(bestX, bestY);
            raise(bestX, bestX + w + gap, bestY + h + gap);
        }
        return true;
    }

    // ------------------------------------------------------------------
    // Painting the two images.

    void paint(const DesMirror& des, QImage& image, bool lit, double ratio)
    {
        image.fill(Qt::transparent);
        QPainter p(&image);
        p.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing);
        p.scale(ratio, ratio);
        const Measures m = measures(scale_);
        // Each flow is drawn at its own scale.
        const auto measuresOf = [&](int flow) { return measures(flow >= 0 ? flows_[std::size_t(flow)].scale : scale_); };
        const double U = area_.unit;
        const QColor quiet(150, 172, 200, 225), white(QStringLiteral("#f2f8ff"));
        if (!lit) {
            p.setPen(Qt::NoPen); p.setBrush(panelFill());
            p.drawPath(panel_);
            // Each flow on a faintly lighter ground.
            for (const auto& flow : flows_) {
                p.setBrush(QColor(120, 170, 230, 10));
                p.drawRoundedRect(flow.box.adjusted(m.margin * .3, m.margin * .3, -m.margin * .3, -m.margin * .3), 9 * U, 9 * U);
            }
            p.setPen(QPen(QColor(125, 228, 237, 40), 1)); p.drawLine(QPointF(14 * U, headerHeight_), QPointF(area_.board.width() - 14 * U, headerHeight_));
        }
        paintNet(p, des, lit, -1);

        // The matrices. Unlit, every 1 is a dim cell in its rule's colour and
        // every 0 a faint dot; lit, the 1s glow.
        p.setPen(Qt::NoPen);
        for (std::size_t b = 0; b < blocks_.size(); ++b) {
            const Block& block = blocks_[b];
            for (int r = 0; r < int(grid_.columns.size()); ++r) {
                const QColor colour = nodes_[std::size_t(nodeOf_[RuleNode][std::size_t(r)])].colour;
                for (int j = 0; j < block.rows; ++j) {
                    const bool one = !block.matrix || (block.transposed ? block.matrix->at(r, j) : block.matrix->at(j, r));
                    if (lit && !one) continue;
                    QColor ink = one ? colour : QColor(120, 150, 185, 34);
                    if (one) ink.setAlphaF(lit ? 1.0 : block.matrix ? .5 : .16);
                    if (!block.matrix) ink = lit ? white : QColor(160, 190, 222, 60);
                    p.setBrush(ink);
                    const double inset = one ? .08 : .3;
                    p.drawRect(QRectF(grid_.left + (r + inset) * grid_.cell, block.top + (j + inset) * grid_.cell, grid_.cell * (1 - 2 * inset), grid_.cell * (1 - 2 * inset)));
                }
            }
        }
        if (!lit) {
            // Each block's name, and the frame of the vector column beside it.
            const QFont big = font(blockNamePixels * U, false), small = font(blockSubPixels * U, false);
            for (const auto& block : blocks_) {
                if (block.rows <= 0) continue;
                const QPointF at = blockNameAt(block);
                p.setPen(quiet);
                p.setFont(big); p.drawText(at, block.name);
                if (!block.sub.isEmpty()) { p.setFont(small); p.drawText(at + QPointF(QFontMetricsF(big).horizontalAdvance(block.name) + U, 4 * U), block.sub); }
                p.setPen(QPen(QColor(160, 190, 222, 70), 1)); p.setBrush(Qt::NoBrush);
                p.drawRect(QRectF(grid_.vector - .5, block.top - .5, grid_.cell * .8 + 1, block.rows * grid_.cell + 1));
                p.setPen(Qt::NoPen);
            }
            // The top line's fixed word beside the step counter.
            p.setPen(quiet);
            party_text::draw(p, party_text::fit(words_.step, font(headerFont_ * .8, false), stepWordBox_, Qt::AlignRight | Qt::AlignVCenter, 1, headerFont_ * .8));
        } else {
            // The rule base, on the top line while no rule has fired.
            terms_.clear();
            const std::vector<Run> runs = equation(des);
            const party_text::Fit line = fittedLine(runs, readingFont_, readingBox(), 12 * U);
            const auto laid = party_text::layout(line);
            const QTextLine first = laid->lineAt(0);
            int start = 0;
            for (const auto& run : runs) {
                const int end = start + int(run.text.size());
                if (run.term >= 0 && first.isValid() && end <= line.text.size()) {
                    if (std::size_t(run.term) >= terms_.size()) terms_.resize(std::size_t(run.term) + 1);
                    Term& term = terms_[std::size_t(run.term)];
                    if (term.to <= 0) term.from = first.cursorToX(start);
                    term.to = first.cursorToX(end);
                }
                start = end;
            }
            const std::array<std::pair<int, Kind>, 8> refers{{{grid_.vc, JobNode}, {grid_.rc, ResourceNode}, {grid_.u, InputNode}, {grid_.ud, RuleNode},
                                                               {grid_.vs, JobNode}, {grid_.rs, ResourceNode}, {grid_.us, InputNode}, {grid_.y, OutputNode}}};
            for (std::size_t k = 0; k < terms_.size() && k < refers.size(); ++k) { terms_[k].block = refers[k].first; terms_[k].kind = refers[k].second; }
            // A term the equation leaves out (no dispatched place, no fed input) has no place on the line.
            terms_.erase(std::remove_if(terms_.begin(), terms_.end(), [](const Term& term) { return term.to <= 0; }), terms_.end());
            laid->draw(&p, QPointF());
            equationFits_ = line.fits && !line.shortened;
            equationUnder_ = line.bounds.bottom();
        }
    }
    // The net: its arcs, places, rules, lamps and column headers, of every
    // flow or of one (`only`), unlit or lit, in board pixels.
    void paintNet(QPainter& p, const DesMirror& des, bool lit, int only) const
    {
        (void)des;
        // In the lens the unlit net is brighter: it is what the crowd is shown.
        const double unlit = only >= 0 ? .82 : .62;
        const auto measuresOf = [&](int flow) { return measures(flow >= 0 ? flows_[std::size_t(flow)].scale : scale_); };
        const double U = area_.unit;
        const QColor quiet = only >= 0 ? QColor(196, 212, 232) : QColor(150, 172, 200, 225), white(QStringLiteral("#f2f8ff"));
        // Arcs.
        p.setBrush(Qt::NoBrush);
        for (const auto& arc : arcs_) {
            if (arc.path.size() < 2) continue;
            const int from = nodes_[std::size_t(arc.rule)].flow, to = nodes_[std::size_t(arc.place)].flow;
            if (only >= 0 && from != only && to != only) continue;
            const Measures m = measuresOf(nodes_[std::size_t(arc.rule)].flow);
            QColor ink = nodes_[std::size_t(arc.rule)].colour;
            ink.setAlphaF(lit ? .85 : arc.cross ? .30 : unlit * .68);
            QPen line(ink, (lit ? 1.25 : 1.0) * m.line, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
            if (arc.cross || nodes_[std::size_t(arc.rule)].outOfForce) { line.setStyle(Qt::DashLine); line.setDashPattern({3, 2.5}); }
            p.setPen(line);
            // An arc between flows far apart shows only where it leaves and
            // where it arrives; a firing draws it whole.
            const double length = arc.reach.empty() ? 0 : arc.reach.back(), stub = 46 * area_.unit;
            if (arc.cross && (length > 4 * stub || only >= 0)) {
                p.drawPolyline(partial(arc, 0, stub / length)); p.drawPolyline(partial(arc, 1 - stub / length, 1));
                for (const double at : {stub / length, 1 - stub / length}) {
                    p.setPen(Qt::NoPen); p.setBrush(ink); p.drawEllipse(pointAt(arc, at), 3 * m.u, 3 * m.u); p.setBrush(Qt::NoBrush);
                }
            } else p.drawPolyline(arc.path);
            // Arrowheads where an arc reaches a place it marks.
            if (!arc.into) {
                const Node& target = nodes_[std::size_t(arc.place)];
                const QPointF tip = arc.path.last(), before = arc.path[arc.path.size() - 2];
                const QLineF back(tip, before);
                if (back.length() < 1) continue;
                const QPointF dir = (before - tip) / back.length();
                const QPointF end = tip + dir * (target.size + 2.5 * m.u);
                const QPointF side(-dir.y(), dir.x());
                const double s = 5 * m.u;
                p.setPen(Qt::NoPen); p.setBrush(ink);
                p.drawPolygon(QPolygonF{end, end + dir * s * 1.5 + side * s * .8, end + dir * s * 1.5 - side * s * .8});
                p.setBrush(Qt::NoBrush);
            }
        }
        // Places and rules.
        for (const auto& node : nodes_) {
            if (!node.placed || (only >= 0 && node.flow != only)) continue;
            const Measures m = measuresOf(node.flow);
            QColor ink = node.colour; ink.setAlphaF(lit ? 1.0 : unlit);
            const QPointF c = node.at;
            const double s = node.size;
            const auto outlined = [&](const auto& shape) {
                p.setBrush(Qt::NoBrush);
                if (lit) for (const double w : {7.0, 4.2}) {
                    QColor halo = node.colour; halo.setAlphaF(w > 5 ? .16 : .32);
                    p.setPen(QPen(halo, w * m.u, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin)); shape();
                }
                p.setPen(QPen(ink, (lit ? 2.6 : 2.1) * m.u, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin)); p.setBrush(paper()); shape();
            };
            const auto token = [&](double radius) {
                if (!lit) return;
                p.setPen(Qt::NoPen); p.setBrush(QColor(248, 253, 255)); p.drawEllipse(c, radius, radius);
            };
            switch (node.kind) {
            case JobNode: outlined([&] { p.drawEllipse(c, s, s); }); token(s * .44); break;
            case ResourceNode:
                outlined([&] { p.drawPolygon(QPolygonF{QPointF(c.x(), c.y() - s), QPointF(c.x() + s, c.y()), QPointF(c.x(), c.y() + s), QPointF(c.x() - s, c.y())}); });
                token(s * .36); break;
            case InputNode:
                if (node.condition) {
                    // A condition is a lamp.
                    p.setPen(QPen(lit ? QColor(QStringLiteral("#fff3c4")) : QColor(234, 246, 255, 130), 2 * U)); p.setBrush(lit ? QColor(QStringLiteral("#ffe27a")) : paper());
                    p.drawEllipse(c, s, s);
                    if (lit) { QColor halo(255, 226, 122, 70); p.setPen(QPen(halo, 6 * U)); p.setBrush(Qt::NoBrush); p.drawEllipse(c, s + 2 * U, s + 2 * U); }
                } else { outlined([&] { p.drawEllipse(c, s, s); }); token(s * .5); }
                break;
            case OutputNode:
                outlined([&] { p.drawPolyline(QPolygonF{QPointF(c.x() - s * .6, c.y() - s), QPointF(c.x() + s * .6, c.y()), QPointF(c.x() - s * .6, c.y() + s)}); });
                break;
            case RuleNode: {
                const QRectF bar(c.x() - m.thick / 2, c.y() - s, m.thick, 2 * s);
                if (lit) { QColor halo = node.colour; halo.setAlphaF(.34); p.setPen(Qt::NoPen); p.setBrush(halo); p.drawRoundedRect(bar.adjusted(-2 * m.u, -2 * m.u, 2 * m.u, 2 * m.u), 2.4 * m.u, 2.4 * m.u); }
                if (node.outOfForce && !lit) { p.setPen(QPen(ink, 1.4 * m.u, Qt::DashLine)); p.setBrush(Qt::NoBrush); }
                else { p.setPen(Qt::NoPen); p.setBrush(lit ? QColor(248, 253, 255) : ink); }
                p.drawRoundedRect(bar, 1.4 * m.u, 1.4 * m.u);
                break;
            }
            }
            if (node.text.isEmpty()) continue;
            p.setPen(lit ? node.colour.lighter(135) : node.start || node.trackLabel || node.condition ? ink : quiet);
            const bool toRight = node.side == LeftSide || node.side == TrackStart || node.side == UpperLeft;
            const int alignment = (toRight ? Qt::AlignRight : node.side == AboveSide || node.side == BelowSide ? Qt::AlignHCenter : Qt::AlignLeft) | Qt::AlignTop;
            party_text::draw(p, fitted(node.label, node.font, node.words.adjusted(-1, 0, 1, 1), alignment, node.wraps ? 2 : 1));
        }
        // Lamps at the rules that read a condition.
        for (const auto& lamp : lamps_) {
            if (only >= 0 && nodes_[std::size_t(lamp.rule)].flow != only) continue;
            const Measures m = measuresOf(nodes_[std::size_t(lamp.rule)].flow);
            const QPointF c = lamp.box.center();
            const double r = lamp.box.width() / 2 - 2 * m.u;
            p.setPen(QPen(lit ? QColor(QStringLiteral("#fff3c4")) : QColor(234, 246, 255, 120), 1.6 * m.u)); p.setBrush(lit ? QColor(QStringLiteral("#ffe27a")) : paper());
            p.drawEllipse(c, r, r);
            // In an enlarged flow, a rule's lamps are followed by the names of
            // the conditions they read, in the order of the lamps.
            if (only < 0) continue;
            const bool last = std::none_of(&lamp + 1, lamps_.data() + lamps_.size(), [&](const Lamp& other) { return other.rule == lamp.rule; });
            if (!last) continue;
            QStringList names;
            for (const auto& other : lamps_) if (other.rule == lamp.rule) names << nodes_[std::size_t(other.condition)].label;
            const QString text = names.join(QStringLiteral(", "));
            const int pixels = std::max(8, qRound(m.font * .62));
            p.setPen(lit ? QColor(QStringLiteral("#fff3c4")) : QColor(220, 228, 240, 200));
            party_text::draw(p, fitted(text, pixels, QRectF(lamp.box.right() + m.u, c.y() - lineHeight(pixels) / 2, measured(text, pixels).width() + 2, lineHeight(pixels) + 1),
                                       Qt::AlignLeft | Qt::AlignTop, 1));
        }
        // Column headers.
        for (const auto& header : headers_) {
            if (only >= 0 && header.flow != only) continue;
            p.setPen(lit ? white : quiet);
            party_text::draw(p, fitted(header.text, header.font, header.box.adjusted(-1, 0, 1, 1), Qt::AlignHCenter | Qt::AlignTop, 1));
        }

    }
    // One flow's images for the lens, at its zoom, on a worker thread.
    void paintLens(const DesMirror& des, Lens& lens, int f, double ratio) const
    {
        QElapsedTimer clock; clock.start();
        const QRectF box = flows_[std::size_t(f)].box;
        const QSize pixels(std::max(1, int(std::ceil(box.width() * lens.zoom * ratio))), std::max(1, int(std::ceil(box.height() * lens.zoom * ratio))));
        for (const bool lit : {false, true}) {
            QImage& image = lit ? lens.lit : lens.dim;
            image = QImage(pixels, QImage::Format_ARGB32_Premultiplied);
            image.fill(Qt::transparent);
            QPainter p(&image);
            p.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing);
            p.scale(ratio * lens.zoom, ratio * lens.zoom);
            p.translate(-box.topLeft());
            if (!lit) {
                // The card's ground is part of the unlit image, so a frame
                // draws it with the image.
                p.setPen(Qt::NoPen); p.setBrush(QColor(6, 11, 24, 248));
                p.drawRoundedRect(box, 8 * area_.unit / lens.zoom * 2, 8 * area_.unit / lens.zoom * 2);
            }
            paintNet(p, des, lit, f);
        }
        lens.built = true;
        lens.buildMs = clock.nsecsElapsed() / 1e6;
    }
    // The rule base as runs of text; each term knows its number for the tour.
    std::vector<Run> equation(const DesMirror& des) const
    {
        const QColor ink(QStringLiteral("#eaf6ff")), sign(QStringLiteral("#7de4ed"));
        const QString bar = QString(QChar(0x0304));
        std::vector<Run> runs{{QStringLiteral("x") + bar + QStringLiteral(" = "), ink}};
        const auto term = [&](const QString& matrix, const QString& sub, const QString& vector, const QString& vectorSub, int number) {
            runs.push_back({matrix, ink, false, number}); runs.push_back({sub, ink, true, number});
            runs.push_back({QStringLiteral(" ⊗ "), sign, false, number});
            runs.push_back({vector, ink, false, number}); if (!vectorSub.isEmpty()) runs.push_back({vectorSub, ink, true, number});
        };
        term(QStringLiteral("F"), QStringLiteral("v"), QStringLiteral("v") + bar, QStringLiteral("c"), 0);
        runs.push_back({QStringLiteral(" ⊕ "), sign});
        term(QStringLiteral("F"), QStringLiteral("r"), QStringLiteral("r") + bar, QStringLiteral("c"), 1);
        runs.push_back({QStringLiteral(" ⊕ "), sign});
        term(QStringLiteral("F"), QStringLiteral("u"), QStringLiteral("u") + bar, QString(), 2);
        if (des.fd().columns > 0) { runs.push_back({QStringLiteral(" ⊕ "), sign}); term(QStringLiteral("F"), QStringLiteral("D"), QStringLiteral("u") + bar, QStringLiteral("D"), 3); }
        const auto output = [&](const QString& name, const QString& sub, const QString& matrixSub, int number) {
            runs.push_back({QStringLiteral("    ") + name, ink, false, number}); if (!sub.isEmpty()) runs.push_back({sub, ink, true, number});
            runs.push_back({QStringLiteral(" = S"), ink, false, number}); runs.push_back({matrixSub, ink, true, number});
            runs.push_back({QStringLiteral(" ⊗ "), sign, false, number}); runs.push_back({QStringLiteral("x"), ink, false, number});
        };
        output(QStringLiteral("v"), QStringLiteral("s"), QStringLiteral("v"), 4);
        output(QStringLiteral("r"), QStringLiteral("s"), QStringLiteral("r"), 5);
        bool feeds = false;
        for (const auto& rule : des.rules()) feeds = feeds || !rule.feedInputs.empty();
        if (feeds) output(QStringLiteral("u"), QStringLiteral("s"), QStringLiteral("u"), 6);
        output(QStringLiteral("y"), QString(), QStringLiteral("y"), 7);
        return runs;
    }
    // ------------------------------------------------------------------
    // The marking, read every frame.

    void readState(const DesMirror& des, qint64 now, double t, double beat)
    {
        const auto age = [now](qint64 stamp) { return double(now - stamp) / 1000.0; };
        // The places the rule in focus marks light when its dots arrive
        // there, which the lens holds back by the rule's lead (shownSince).
        std::vector<char> held(nodes_.size(), 0);
        double lead = 0;
        if (focus_.kind == FiredFocus && focus_.rule >= 0 && std::size_t(focus_.rule) < nodeOf_[RuleNode].size()) {
            lead = double(leadOf(focus_)) / 1000.0;
            for (const int index : arcsOf_[std::size_t(nodeOf_[RuleNode][std::size_t(focus_.rule)])])
                if (!arcs_[std::size_t(index)].into) held[std::size_t(arcs_[std::size_t(index)].place)] = 1;
        }
        const auto shown = [&](std::size_t i, qint64 stamp) { return age(stamp) - (held[i] ? lead : 0); };
        levels_.assign(nodes_.size(), 0);
        for (std::size_t i = 0; i < nodes_.size(); ++i) {
            const Node& node = nodes_[i];
            double level = 0;
            switch (node.kind) {
            case JobNode: {
                const auto& job = des.jobs()[std::size_t(node.index)];
                // A job in progress glows once its dot has arrived; a finished
                // job whose next rule has not taken it blinks.
                if (!job.active.empty()) level = smooth((shown(i, job.lastStarted) - arrives) / .25) * (.86 + .14 * std::sin(t * 3.1 + double(i)));
                else if (!job.done.empty()) level = .5 + .4 * (.5 + .5 * std::sin(t * 6));
                break;
            }
            case ResourceNode: {
                const auto& resource = des.resources()[std::size_t(node.index)];
                if (resource.up && resource.idle > 0) level = .95 * smooth((shown(i, resource.lastReleased) - arrives) / .25);
                break;
            }
            case InputNode: {
                const auto& input = des.inputs()[std::size_t(node.index)];
                if (input.condition()) level = input.on ? .95 : 0;
                else if (!input.waiting.empty()) level = .6 + .4 * (.5 + .5 * std::sin(t * 6));
                else level = 1 - age(input.lastPosted) / .5;
                break;
            }
            case OutputNode: {
                const double since = shown(i, des.outputs()[std::size_t(node.index)].lastEmitted) - arrives;
                level = since < 0 ? 0 : 1 - since / 1.8;
                break;
            }
            case RuleNode: level = flash(age(des.rules()[std::size_t(node.index)].lastFired)); break;
            }
            levels_[i] = std::clamp(level, 0.0, 1.0) * (.9 + .1 * beat);
        }
        // Which job's part holds each resource.
        holder_.assign(des.resources().size(), -1);
        badges_.clear();
        QHash<QString, int> resourceIndex;
        for (std::size_t r = 0; r < des.resources().size(); ++r) resourceIndex.insert(des.resources()[r].key, int(r));
        for (std::size_t j = 0; j < des.jobs().size(); ++j) {
            const auto& job = des.jobs()[j];
            std::vector<int> held;
            for (const auto* parts : {&job.active, &job.done}) for (const auto& part : *parts) for (const auto& key : part.holds) {
                const int resource = resourceIndex.value(key, -1);
                if (resource < 0) continue;
                holder_[std::size_t(resource)] = int(j);
                const int node = nodeOf_[ResourceNode][std::size_t(resource)];
                if (std::find(held.begin(), held.end(), node) == held.end()) held.push_back(node);
            }
            if (!held.empty()) badges_.push_back({nodeOf_[JobNode][j], held});
        }
        // A rule waits when one of its events is there and something else it
        // needs is not.
        waits_.clear();
        for (std::size_t r = 0; r < des.rules().size(); ++r) {
            const auto& rule = des.rules()[r];
            if (!rule.resolved || rule.refused) continue;
            bool event = false;
            Wait wait; wait.rule = nodeOf_[RuleNode][r];
            eachPlace(rule, [&](Kind kind, int j, Relation, bool into) {
                if (!into || j < 0) return;
                const int node = nodeOf_[kind][std::size_t(j)];
                if (kind == JobNode) { if (des.jobs()[std::size_t(j)].done.empty()) wait.lacks.push_back(node); else event = true; }
                else if (kind == ResourceNode) { const auto& e = des.resources()[std::size_t(j)]; if (!(e.up && e.idle > 0)) wait.lacks.push_back(node); }
                else if (kind == InputNode) {
                    const auto& e = des.inputs()[std::size_t(j)];
                    if (e.condition()) { if (!e.on) wait.lacks.push_back(node); }
                    else if (e.waiting.empty()) wait.lacks.push_back(node);
                    else event = true;
                }
            });
            if (event && !wait.lacks.empty()) waits_.push_back(std::move(wait));
        }
        refused_.clear();
        for (auto event = des.events().rbegin(); event != des.events().rend(); ++event) {
            const double since = age(event->at);
            if (since > refusedSeconds) break;
            if (event->kind != DesEvent::Refused) continue;
            for (std::size_t j = 0; j < des.inputs().size(); ++j)
                if (des.inputs()[j].key == event->key) refused_.push_back({nodeOf_[InputNode][j], since});
        }
    }
    // Seconds since the newest event the controller logged.
    static double quietSince(const DesMirror& des, qint64 now)
    {
        return des.events().empty() ? 1e9 : double(now - des.events().back().at) / 1000.0;
    }

    // The newest rule that fired or event that was refused within the last
    // seconds, as a sentence: the rule's row of F, an arrow, its column of S.
    Reading read(const DesMirror& des, qint64 now)
    {
        Reading reading;
        const auto& events = des.events();
        for (auto event = events.rbegin(); event != events.rend(); ++event) {
            const double since = double(now - event->at) / 1000.0;
            if (since > readingSeconds) break;
            if (event->kind != DesEvent::Fired && event->kind != DesEvent::Refused) continue;
            reading.age = since; reading.key = event->key;
            const QColor ink(QStringLiteral("#eaf6ff"));
            if (event->kind == DesEvent::Refused) {
                const QColor warm(QStringLiteral("#ff9275"));
                const QStringList lacking = event->detail.split(QStringLiteral(", "), Qt::SkipEmptyParts);
                reading.runs = {{event->label, ink}, {QLatin1Char(' ') + words_.refused, warm}};
                if (!lacking.isEmpty()) reading.runs.push_back({QStringLiteral(", ") + words_.lacks + QStringLiteral(": ") + lacking.join(QStringLiteral(", ")), warm});
                reading.key = QStringLiteral("refused:") + event->key + QLatin1Char(':') + lacking.join(QLatin1Char(','));
                reading.colour = warm;
                break;
            }
            int index = -1;
            for (std::size_t r = 0; r < des.rules().size(); ++r) if (des.rules()[r].key == event->key) { index = int(r); break; }
            if (index < 0) { reading = Reading(); continue; }
            const double age = reading.age;
            reading = sentenceOf(des, index);
            reading.age = age;
            break;
        }
        reading.text.clear();
        for (const auto& run : reading.runs) reading.text += run.text;
        if (!reading.text.isEmpty()) { lastReading_ = reading.text; lastReadingKey_ = reading.key; }
        // Rules that fire in one step are read out one at a time on the top
        // line; status lists the sentence of each rule that fired lately.
        recent_.erase(std::remove_if(recent_.begin(), recent_.end(), [&](const Recent& entry) { return double(now - entry.at) / 1000.0 > readingSeconds; }), recent_.end());
        for (auto event = events.rbegin(); event != events.rend(); ++event) {
            if (double(now - event->at) / 1000.0 > readingSeconds) break;
            if (event->kind != DesEvent::Fired) continue;
            if (std::any_of(recent_.begin(), recent_.end(), [&](const Recent& entry) { return entry.sequence == event->sequence; })) continue;
            for (std::size_t r = 0; r < des.rules().size(); ++r)
                if (des.rules()[r].key == event->key) { recent_.push_back({event->sequence, event->at, event->key, sentenceOf(des, int(r)).text}); break; }
        }
        return reading;
    }

    // A rule as a sentence, in the order it was written: its row of F joined
    // by ⊗, with the dispatcher's grant where it competes with another rule,
    // an arrow, and its column of S: the jobs it starts, the inputs it feeds
    // and the outputs it produces, then the resources it frees. Every name on
    // either side of the rule is read out, whatever kind of place it is.
    Reading sentenceOf(const DesMirror& des, int index) const
    {
        Reading reading;
        const QColor ink(QStringLiteral("#eaf6ff")), faint(QStringLiteral("#9fb6d1"));
        const auto& rule = des.rules()[std::size_t(index)];
        const QColor colour = nodes_[std::size_t(nodeOf_[RuleNode][std::size_t(index)])].colour;
        reading.fired = true; reading.key = rule.key; reading.colour = colour;
        QString number;
        for (const QChar digit : QString::number(index + 1)) number += QChar(0x2080 + digit.digitValue());
        reading.runs = {{QStringLiteral("x") + number, colour}, {QStringLiteral(" = "), faint}};
        bool first = true;
        QStringList follows, freed;
        for (const auto& key : rule.needs) {
            const int node = nodeOfKey_.value(key, -1);
            if (!first) reading.runs.push_back({QStringLiteral(" ⊗ "), colour});
            reading.runs.push_back({node < 0 ? key : nodes_[std::size_t(node)].label, ink}); first = false;
        }
        for (const auto& key : rule.marks) {
            const int node = nodeOfKey_.value(key, -1);
            if (node >= 0 && nodes_[std::size_t(node)].kind == ResourceNode) freed << nodes_[std::size_t(node)].label;
            else follows << (node < 0 ? key : nodes_[std::size_t(node)].label);
        }
        if (rule.dispatch >= 0) {
            reading.runs.push_back({QStringLiteral(" ⊗ "), colour}); reading.runs.push_back({QStringLiteral("u"), ink});
            reading.runs.push_back({QStringLiteral("D"), ink, true});
        }
        if (!freed.isEmpty()) follows << words_.frees + QStringLiteral(": ") + freed.join(QStringLiteral(", "));
        reading.runs.push_back({QStringLiteral("   →   "), colour});
        reading.runs.push_back({follows.join(QStringLiteral(", ")), colour.lighter(125)});
        for (const auto& run : reading.runs) reading.text += run.text;
        return reading;
    }

    // ------------------------------------------------------------------
    // Text from the board's own images, at whole device pixels.

    // The reading's sentence as an image of the top line's box, fitted by the
    // shared text rule at device pixels; split is where its arrow stands, as
    // a fraction of the image's width.
    const Patch& sentence(const Reading& reading, double ratio)
    {
        const QString id = QStringLiteral("s\x1f") + reading.key + QLatin1Char('\x1f') + reading.text + QLatin1Char('\x1f') + QString::number(ratio);
        if (const auto found = patches_.constFind(id); found != patches_.constEnd()) return found.value();
        if (patches_.size() >= 96) patches_.clear();
        const QRectF box = readingBox();
        const QRectF device(0, 0, box.width() * ratio, box.height() * ratio);
        const party_text::Fit line = fittedLine(reading.runs, readingFont_ * ratio, device, 12 * area_.unit * ratio);
        const auto laid = party_text::layout(line);
        const double right = std::min(device.width(), line.bounds.right() + 4);
        QImage image(QSize(std::max(1, int(std::ceil(right))), std::max(1, int(std::ceil(device.height())))), QImage::Format_ARGB32_Premultiplied);
        image.fill(Qt::transparent);
        { QPainter p(&image); p.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing); laid->draw(&p, QPointF()); }
        double split = 1;
        const qsizetype arrow = line.text.indexOf(QChar(0x2192));
        if (arrow > 0 && laid->lineAt(0).isValid()) split = std::clamp(laid->lineAt(0).cursorToX(int(arrow)) / std::max(1.0, right), 0.0, 1.0);
        readingFits_ = line.fits && !line.shortened;
        return patches_.insert(id, Patch{image, QSizeF(image.width() / ratio, image.height() / ratio), split, 0}).value();
    }
    const Patch& patchOf(const QString& text, double pixels, const QColor& colour, double ratio)
    {
        const int size = std::max(6, qRound(pixels * ratio));
        const QString id = QStringLiteral("t\x1f") + text + QLatin1Char('\x1f') + QString::number(colour.rgba(), 16) + QLatin1Char('\x1f') + QString::number(size);
        if (const auto found = patches_.constFind(id); found != patches_.constEnd()) return found.value();
        if (patches_.size() >= 96) patches_.clear();
        const QFontMetricsF metrics(font(size));
        const party_text::Fit line = fitted(text, size, QRectF(2, 2, metrics.horizontalAdvance(text) + 2, metrics.lineSpacing() + 1), Qt::AlignLeft | Qt::AlignTop, 1);
        QImage image(QSize(int(std::ceil(line.bounds.right())) + 2, int(std::ceil(line.bounds.bottom())) + 2), QImage::Format_ARGB32_Premultiplied);
        image.fill(Qt::transparent);
        { QPainter p(&image); p.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing); p.setPen(colour); party_text::draw(p, line); }
        return patches_.insert(id, {image, QSizeF(image.width() / ratio, image.height() / ratio), 1, (2 + metrics.ascent()) / ratio}).value();
    }
    // Text readable over whatever lies behind it: drawn in a dark colour at
    // eight offsets around its place, then in its colour on top.
    const Patch& shadowed(const QString& text, double pixels, const QColor& colour, double ratio)
    {
        const int size = std::max(6, qRound(pixels * ratio));
        const QString id = QStringLiteral("o\x1f") + text + QLatin1Char('\x1f') + QString::number(colour.rgba(), 16) + QLatin1Char('\x1f') + QString::number(size);
        if (const auto found = patches_.constFind(id); found != patches_.constEnd()) return found.value();
        if (patches_.size() >= 96) patches_.clear();
        const QFontMetricsF metrics(font(size));
        const double pad = std::max(2.0, size * .08);
        const party_text::Fit line = fitted(text, size, QRectF(pad + 1, pad + 1, metrics.horizontalAdvance(text) + 2, metrics.lineSpacing() + 1), Qt::AlignLeft | Qt::AlignTop, 1);
        QImage image(QSize(int(std::ceil(line.bounds.right() + pad)) + 2, int(std::ceil(line.bounds.bottom() + pad)) + 2), QImage::Format_ARGB32_Premultiplied);
        image.fill(Qt::transparent);
        {
            QPainter p(&image);
            p.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing);
            p.setPen(QColor(4, 8, 18, 235));
            for (int k = 0; k < 8; ++k) {
                const double angle = k * 3.14159265358979 / 4;
                p.save(); p.translate(std::cos(angle) * pad, std::sin(angle) * pad); party_text::draw(p, line); p.restore();
            }
            p.setPen(colour);
            party_text::draw(p, line);
        }
        return patches_.insert(id, {image, QSizeF(image.width() / ratio, image.height() / ratio), 1, (pad + 1 + metrics.ascent()) / ratio}).value();
    }
    // A counter, from one image per digit: its value changes all evening.
    void number(QPainter& p, QPointF at, qint64 value, double pixels, double ratio, bool centred, const QColor& ink)
    {
        const QString digits = QString::number(std::max<qint64>(0, value));
        double total = 0;
        for (const QChar digit : digits) total += patchOf(QString(digit), pixels, ink, ratio).size.width() - 4 / ratio;
        double x = centred ? at.x() - total / 2 : at.x();
        for (const QChar digit : digits) {
            const Patch& glyph = patchOf(QString(digit), pixels, ink, ratio);
            p.drawImage(QRectF(QPointF(x - 2 / ratio, at.y() - glyph.size.height() / 2), glyph.size), glyph.image);
            x += glyph.size.width() - 4 / ratio;
        }
    }

    static QPointF pointAt(const Arc& arc, double fraction)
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
    static QPolygonF partial(const Arc& arc, double from, double to)
    {
        QPolygonF out;
        if (arc.path.size() < 2 || to <= from) return out;
        const double a = from * arc.reach.back(), b = to * arc.reach.back();
        out << pointAt(arc, from);
        for (std::size_t i = 1; i + 1 < arc.reach.size(); ++i) if (arc.reach[i] > a && arc.reach[i] < b) out << arc.path[qsizetype(i)];
        out << pointAt(arc, to);
        return out;
    }

    QString name_ = QStringLiteral("des.board");
    Words words_;
    Area area_;
    std::vector<Node> nodes_;
    std::array<std::vector<int>, 5> nodeOf_;
    QHash<QString, int> nodeOfKey_;   // an element's node by its key
    QHash<QString, int> ruleIndex_;   // a rule's index in the model by its key
    Focus focus_;
    std::vector<Lens> lenses_;        // one per flow, painted when the flow first gets the focus
    std::vector<TourStep> tour_;
    double lensBuildMs_ = 0;
    int lensBuilds_ = 0, focusChanges_ = 0;
    std::shared_ptr<Work> work_ = std::make_shared<Work>();
    double windowCentre_ = 0;          // where a lens window over a tall flow is centred, in board y
    QRectF conditionNames_;            // where the top line names conditions that are off or changed
    QHash<QString, std::pair<bool, std::chrono::steady_clock::time_point>> conditionSeen_;   // by condition: on, and since when
    QStringList conditionsNamed_;
    QString conditionsId_;             // the names and colours drawn in conditionsImage_
    Patch conditionsImage_;
    bool conditionsFit_ = true;
    int windowFlow_ = -1;
    std::chrono::steady_clock::time_point windowMoved_;
    int dropped_ = 0;                  // layouts a newer change overtook
    double structureMs_ = 0;           // the longest the GUI thread spent on one structure change
    mutable double frameMax_ = 0;      // the longest frame since status was last read
    std::vector<int> added_;           // nodes the layout on show added
    QImage fadeFrom_;                  // the unlit image of the layout before
    QRectF fadeArea_;
    std::chrono::steady_clock::time_point adoptedAt_;
    std::vector<Arc> arcs_;
    std::vector<std::vector<int>> arcsOf_;
    std::vector<Lamp> lamps_;
    std::vector<Header> headers_;
    std::vector<Flow> flows_;
    std::vector<std::pair<int, int>> links_;   // flows joined by an arc that feeds an input
    std::vector<Block> blocks_;
    Grid grid_;
    std::vector<Term> terms_;
    QHash<QString, int> groupColours_;
    std::vector<double> levels_;
    std::vector<int> holder_;
    std::vector<std::pair<int, std::vector<int>>> badges_;
    std::vector<Wait> waits_;
    std::vector<std::pair<int, double>> refused_;
    QStringList overlaps_;
    QPainterPath panel_;
    QRectF cut_;                       // what the outline leaves out at the lower left, in the board's own coordinates
    QRectF equation_;
    QPointF stepAt_;
    QRectF stepWordBox_;
    QImage dim_, lit_;
    QHash<QString, Patch> patches_;
    QString lastReading_, lastReadingKey_;
    std::vector<Recent> recent_;
    quint64 structure_ = 0;
    Wanted laidOut_;                   // what the layout on show is for
    quint64 attrsRevision_ = 0;        // the mirror's attributes revision the layout on show has
    int repositions_ = 0;              // attribute changes taken without a layout
    quint64 mirrorStructure_ = ~quint64(0), mirrorAttrs_ = ~quint64(0);   // the revisions mirrorDrawn_ was read at
    QString mirrorDrawn_;              // drawnAttrs() of the mirror
    double unit_ = 1, scale_ = 1, headerHeight_ = 70, readingFont_ = 34, headerFont_ = 24, readingWidth_ = 800, readingLeft_ = 20, equationBaseline_ = 40, equationUnder_ = 50;
    double lastFiredAge_ = 1e9, layoutMs_ = 0, buildMs_ = 0;
    int docked_ = -1, builds_ = 0, flying_ = 0, labelPixels_ = 0, smallestLabel_ = 0, dockedLabel_ = 0;
    bool built_ = false, equationFits_ = true, readingFits_ = true;
};

} // namespace party_scene
