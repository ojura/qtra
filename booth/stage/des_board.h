#pragma once

// DesBoard draws the live board of a discrete-event controller
// (agent/discrete_events.h) from the controller's model alone. Its code knows
// the matrix model and does not refer to the application that declared the
// model: the place of an element follows from the element's kind, group, label
// and attributes ("tint" and "mark"), from the rules that read and mark it,
// from those rules' families and bindings, and from the model's order of the
// elements.
//
// A circle is a job, a diamond a resource, a ring an input, a chevron an
// output and a bar a rule; a dot inside a place is its token. The elements
// fall into flows. A flow holds an input, the rules that read it, the jobs
// started by those rules, the rules that end those jobs and the outputs
// produced by them; the resources shared by its rules join these elements into
// one flow. An input fed by a rule starts a part of its own, so it does not
// join the rule's flow.
// An arc between two flows that are far apart is drawn only where it leaves
// and where it arrives, and a firing draws it whole. A flow runs from left to
// right. A family of rules ("carry.{R}") lays its flow out as parallel tracks,
// one per value of its set. When the labels in one column across a family's
// tracks share words and differ only by each track's name, the shared words
// head the column once, and each track's name is written at the track's start.
// Rules of one track that share a layer are alternatives and are placed side
// by side across the track. An input read by several tracks is placed above
// them and reaches them by a bus; an output produced by several lanes collects
// their arcs. A resource shared by rules of several lanes has a lane of its
// own, with one rail to the rules that take it and one rail from the rules
// that release it. A resource that belongs to one track starts the track, and
// its token returns to it under the track. A condition is a lamp at each rule
// that reads it, and the condition itself is shown on the top line beside the
// controller's step counter. Every label is placed where it does not cover a
// place, an arc or another label; where every candidate place covers one, the
// flow widens there. The flows are packed into the board at the largest size
// that lets them all fit, and the flow with marked resources is larger and
// comes first.
//
// The top line shows the rule that fired last, with its row of F and its
// column of S written out in words in the order of the rule's text, and it
// shows the rule base while it is not writing out a rule or a refusal. The
// column on the right holds the matrices, one column per rule: F_v, F_r, F_u
// and F_D above the row of x, and S_v, S_r, S_u and S_y below it, with the
// vectors beside them. All text is fitted by the shared rule for text boxes
// (text_fit.h).
//
// When a rule fires, dots run from the places read by the rule into its bar,
// the bar flashes, and dots run on to the elements started, released, fed and
// produced by the rule; each arc lights up as its dot runs along it. The
// rule's column lights up in the matrices, and the top line writes the rule
// out. The flow of the rule in focus is shown enlarged (the lens). In the
// lens, the board holds still on the rule before its dots run: a little over a
// second after the lens has risen, and about half a second when the lens is
// already up. Meanwhile a soft glow breathes along the rule's arcs, round its
// bar and round each place to be marked by the rule. The glow fades as the
// dots arrive, and the places and the column light up when the dots reach
// them. The flows without a firing step back under a veil for a moment. A
// waiting part shows why it waits: the rule that would take it is outlined, a
// dashed line runs along the rail to each missing resource, and each missing
// lamp blinks red. An event refused by the controller flashes red at its
// input. A held resource takes its holder's colour round its edge, and the
// holder wears a small diamond of the resource's colour. When the controller
// has been idle for a while, the board goes through the terms of the rule base
// one at a time: the term, its block of the matrices and the places
// represented by its rows light up together.
//
// The board is painted into two images, one with every element unlit and one
// with every element lit, when the model's structure, the board's area or its
// words change. A frame draws the unlit image, copies patches of the lit one
// over the currently lit elements, and adds a few dozen small shapes. Text
// that changes comes from the board's own cached images, so the board does not
// add entries to the scene's shared text cache.
//
// The application gives the board its area, its actor's name and depth, and
// the few words written by the board besides the model's labels. The board
// reports the places of the resources with a "mark" attribute (marked(),
// markedSpan()), so the application can place its performers below them. It
// also reports the holder of each resource and the rules waiting for it
// (holderOf(), waitingFor()), so the application can draw them beside the
// board.
#include "agent/discrete_events.h"
#include "demo/scene.h"
#include "demo/text_fit.h"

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

namespace party {

class DesBoard {
public:
    // The controller's types used by the board, and the kinds of the board's
    // nodes.
    using DesMirror = qtra::DesMirror;
    using DesEvent = qtra::DesEvent;
    using DesMatrix = qtra::DesMatrix;
    enum Kind : quint8 { JobNode, ResourceNode, InputNode, OutputNode, RuleNode };
    static constexpr int kindCount = int(RuleNode) + 1;
    // The words written by the board besides the model's labels, in the
    // application's language.
    struct Words {
        QString step = QStringLiteral("step"), refused = QStringLiteral("is refused"), lacks = QStringLiteral("lacks"),
                frees = QStringLiteral("frees");
        bool operator==(const Words&) const = default;
    };
    // The board's area, in window pixels: its rectangle, the lowest point that
    // the flow with marked elements may reach (dockedBottom; performers are
    // placed below it), the window pixels per unit of the board's measures
    // (unit), and the depth of the board's scene actor.
    struct Area {
        QRectF board;
        double dockedBottom = 0, unit = 1;
        float depth = 10;
        bool operator==(const Area&) const = default;
    };
    // The inputs of a layout: the model's structure, the area, the images'
    // size in pixels, the drawn attributes (drawnAttrs) and the words.
    struct Wanted {
        quint64 structure = 0;
        Area area;
        QSize pixels;
        QString drawn;
        Words words;
        bool operator==(const Wanted&) const = default;
    };
    // A resource with a "mark" attribute: its place on the board, in window
    // pixels, its colour, and its "footprint" attribute, the fraction of the
    // window's width covered by its performer (0 while the resource's owner
    // has not set it).
    struct Marked { int resource = -1; QString key, mark; QColor colour; QPointF at; double footprint = 0; };

    // The settings made by the board's owner, as distinct from the layout made
    // by the board from the model: its name in the scene, its words and
    // whether the lens enlarges. A layout made on a worker thread uses the
    // owner's settings from the layout's start, and adopt keeps the settings
    // of the moment when the layout is put on show, so a setting holds across
    // every layout and is not stored anywhere else.
    struct Settings {
        QString name = QStringLiteral("des.board");
        Words words;
        bool lensZoom = true;    // whether the lens enlarges its flow, or only steps the rest of the map back (setLensZoom)
    };
    void setName(const QString& name) { settings_.name = name; }
    void setWords(const Words& words)
    {
        if (words == settings_.words) return;
        settings_.words = words; built_ = false;
    }

    // Lays the board out again when the model's structure, the area, the words
    // or an attribute drawn by the layout (drawnAttrs) has changed. The layout
    // and both images are made on a worker thread, from a copy of the mirror
    // taken here; until the worker is done, the board keeps drawing its
    // current layout. A change that arrives while a layout is under way
    // replaces that layout: the newest one is laid out at once, the replaced
    // one stops at its next step and is dropped, and a finished layout is
    // taken only when it is for the current model and area.
    //
    // A change of attributes alone does not start a layout: the board copies
    // the new attributes into the layout on show, and their readers (marked(),
    // the application's docks) take them from there.
    void prepare(const DesMirror& des, const Area& area, double ratio)
    {
        QElapsedTimer clock; clock.start();
        const QSize pixels(std::max(1, qRound(area.board.width() * ratio)), std::max(1, qRound(area.board.height() * ratio)));
        if (des.structure() != mirrorStructure_ || des.attrsRevision() != mirrorAttrs_) {
            mirrorStructure_ = des.structure(); mirrorAttrs_ = des.attrsRevision(); mirrorDrawn_ = drawnAttrs(des);
        }
        const Wanted wanted{des.structure(), area, pixels, mirrorDrawn_, settings_.words};
        sweep();
        bool worked = collect(wanted);
        const bool current = built_ && laidOut_ == wanted;
        if (current && attrsRevision_ != des.attrsRevision()) applyAttrs(des);
        if (!current && !(work_->layout.valid() && work_->wanted == wanted)) {
            if (work_->layout.valid()) work_->superseded.push_back(std::move(work_->layout));
            const quint64 serial = ++*work_->latest;
            auto next = std::make_shared<DesBoard>();
            next->settings_ = settings_; next->groupColours_ = groupColours_;
            next->area_ = area; next->structure_ = des.structure(); next->laidOut_ = wanted; next->attrsRevision_ = des.attrsRevision();
            next->work_.reset();
            work_->wanted = wanted;
            work_->layout = std::async(std::launch::async, [next, snapshot = des, pixels, ratio, latest = work_->latest, serial]() {
                next->rebuild(snapshot, pixels, ratio, [&latest, serial] { return latest->load() != serial; });
                return next;
            });
            worked = true;
        }
        if (worked) structureMs_ = std::max(structureMs_, milliseconds(clock));
    }
    // Returns whether the layout on show is for the mirror's current
    // structure; while a new layout is made, the elements of the mirror and of
    // the layout differ.
    bool fresh(const DesMirror& des) const { return built_ && structure_ == des.structure(); }

    // Sets whether the flow in focus is shown enlarged (the lens). When this
    // is off, the flow stays at its place on the map and the rest of the map
    // steps back around it, with the same pace and the same hold before its
    // dots run.
    void setLensZoom(bool on) { settings_.lensZoom = on; }
    bool lensZoom() const { return settings_.lensZoom; }
    void submit(scene::Frame& frame, const DesMirror& des, double t, double pulse, double ratio)
    {
        QElapsedTimer clock; clock.start();
        if (!built_) return;
        collectLenses();
        const QPointF origin = area_.board.topLeft();
        if (!fresh(des)) {
            // The layout lags the mirror while the worker lays out the new
            // model. The old layout is shown unchanged and without the
            // marking, because the marking's elements belong to the new model.
            frame.add(settings_.name, area_.depth, [&](QPainter& p) {
                p.setRenderHint(QPainter::SmoothPixmapTransform);
                p.translate(origin);
                p.drawImage(QRectF(QPointF(), area_.board.size()), dim_);
                patch(p, equation_, 1, ratio);
            });
            frameMax_ = std::max(frameMax_, milliseconds(clock));
            return;
        }
        const qint64 now = des.now();
        const double beat = std::clamp(pulse, 0.0, 1.0);
        readState(des, now, t, beat);
        noteRecentReadings(des, now);
        lastFiredAge_ = seconds(now - des.lastFiredAt());
        schedule(des, now);
        flying_ = 0;
        frame.add(settings_.name, area_.depth, [&](QPainter& p) {
            p.setRenderHint(QPainter::SmoothPixmapTransform);
            p.translate(origin);
            drawMap(p, des, now, t, beat, ratio);
            if (focus_.lens > lensUp && lensFlow_ >= 0) drawLens(p, des, now, t, ratio);
            drawTopLine(p, des, now, ratio);
        });
        frameMax_ = std::max(frameMax_, milliseconds(clock));
    }
    // Draws a patch of the lit image over the same place of the unlit one.
    void patch(QPainter& p, const QRectF& local, double opacity, double ratio) const
    {
        if (opacity <= invisible || local.width() <= 0 || local.height() <= 0) return;
        p.setOpacity(std::min(1.0, opacity));
        p.drawImage(local, lit_, QRectF(local.topLeft() * ratio, local.size() * ratio));
        p.setOpacity(1);
    }
    // Returns the flow in the lens, in window pixels, while the lens is shown,
    // and an empty rectangle otherwise.
    QRectF focusBox() const
    {
        if (focus_.lens <= lensShown || lensFlow_ < 0 || std::size_t(lensFlow_) >= lenses_.size()) return {};
        return lensRect().translated(area_.board.topLeft());
    }

    // Makes the layout and its images on the worker thread. A layout replaced
    // by a newer one stops before its next step and stays unbuilt.
    void rebuild(const DesMirror& des, QSize pixels, double ratio, const std::function<bool()>& replaced)
    {
        QElapsedTimer clock; clock.start();
        if (replaced()) return;
        layout(des);
        layoutMs_ = milliseconds(clock);
        if (replaced()) return;
        dim_ = QImage(pixels, QImage::Format_ARGB32_Premultiplied); lit_ = QImage(pixels, QImage::Format_ARGB32_Premultiplied);
        paint(des, dim_, false, ratio); paint(des, lit_, true, ratio);
        // The tour ends with the terms of the rule base shown on the top line.
        for (int k = 0; k < int(terms_.size()); ++k) tour_.push_back({TourTerm, -1, -1, k});
        buildMs_ = milliseconds(clock);
        built_ = true;
    }
    // Takes a finished layout when it is for the current model and area.
    // Returns true when a layout had finished, whether it was taken or
    // dropped.
    bool collect(const Wanted& wanted)
    {
        if (!work_->layout.valid() || work_->layout.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return false;
        const std::shared_ptr<DesBoard> next = work_->layout.get();
        if (next->built_ && next->laidOut_ == wanted) adopt(std::move(*next));
        else ++dropped_;
        return true;
    }
    // Drops the replaced layouts whose workers are done.
    void sweep()
    {
        auto& superseded = work_->superseded;
        for (auto it = superseded.begin(); it != superseded.end();) {
            if (it->wait_for(std::chrono::seconds(0)) != std::future_status::ready) { ++it; continue; }
            it->get(); ++dropped_;
            it = superseded.erase(it);
        }
    }
    // Returns the attributes drawn by the layout and its images: an element's
    // "tint" colours it, and a resource's "mark" docks the flow that contains
    // it. A change of any other attribute (a footprint, a place on the floor)
    // does not start a layout; it is copied into the layout on show
    // (applyAttrs).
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
    // Copies the mirror's attributes into the layout on show. prepare calls it
    // only while the layout is for the mirror's structure, so the elements
    // correspond.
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
    // Puts a finished layout on show. The owner's settings (Settings), the
    // counters and the state kept across frames stay; the old unlit image
    // fades out over the new one, and the elements added by the new layout
    // glow for a moment.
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
        // The owner's current settings are kept, not the settings from the
        // layout's start.
        Settings settings = std::move(settings_);
        *this = std::move(next);
        settings_ = std::move(settings);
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
    // Takes the finished images of enlarged flows when they are for the layout
    // on show.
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

    // Returns the resources with a "mark" attribute, in the model's order,
    // with their places on the board.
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
    // Returns the span, in window x, of the flow that contains the marked
    // resources.
    std::pair<double, double> markedSpan() const
    {
        if (docked_ < 0) return {0, 0};
        const QRectF box = flows_[std::size_t(docked_)].box.translated(area_.board.topLeft());
        return {box.left(), box.right()};
    }
    // Returns the top line, where the board writes its rules out, in window
    // pixels.
    QRectF readingBox() const { return QRectF(readingLeft_, 0, readingWidth_, headerHeight_); }
    // Returns the cut in the board's outline at its lower left, below the flow
    // of the marked resources, in window pixels, and an empty rectangle unless
    // a flow contains marked resources. Flows and enlarged flows stay out of
    // the cut, so an application can show something there.
    QRectF cutBox() const { return cut_.isEmpty() ? QRectF() : cut_.translated(area_.board.topLeft()); }
    QColor colourOf(Kind kind, int index) const
    {
        const int node = index >= 0 && std::size_t(index) < nodeOf_[kind].size() ? nodeOf_[kind][std::size_t(index)] : -1;
        return node < 0 ? Ink::words() : nodes_[std::size_t(node)].colour;
    }
    // Returns the job whose part holds a resource, as read in the last frame,
    // or -1.
    int holderOf(int resource) const { return resource >= 0 && std::size_t(resource) < holder_.size() ? holder_[std::size_t(resource)] : -1; }
    // Returns the colours of the rules that waited for a resource in the last
    // frame.
    std::vector<QColor> waitingFor(int resource) const
    {
        std::vector<QColor> colours;
        const int node = resource >= 0 && std::size_t(resource) < nodeOf_[ResourceNode].size() ? nodeOf_[ResourceNode][std::size_t(resource)] : -1;
        for (const auto& wait : waits_)
            if (std::find(wait.lacks.begin(), wait.lacks.end(), node) != wait.lacks.end()) colours.push_back(nodes_[std::size_t(wait.rule)].colour);
        return colours;
    }
    // words() returns an image of `text` in `colour`, cached by the board, for
    // the application's own words beside the board. The cache returns copies:
    // a copy shares the QImage's data and stays valid when a full cache is
    // emptied, while a reference into the cache would dangle after the next
    // text's image.
    struct Patch { QImage image; QSizeF size; double split = 1, ascent = 0; };
    Patch words(const QString& text, double pixels, const QColor& colour, double ratio, bool outlined = false)
    {
        return outlined ? shadowed(text, pixels, colour, ratio) : patchOf(text, pixels, colour, ratio);
    }

    QJsonObject status() const
    {
        static const char* const kinds[] = {"job", "resource", "input", "output", "rule"};
        const auto name = [&](int i) { return QLatin1String(kinds[nodes_[std::size_t(i)].kind]) + QLatin1Char(':') + nodes_[std::size_t(i)].key; };
        QJsonArray lit, waiting, refused, flows, lacks;
        for (std::size_t i = 0; i < nodes_.size() && i < levels_.size(); ++i) if (levels_[i] > Look::Level::statusLit) lit.append(name(int(i)));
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
        QJsonObject focus{{QStringLiteral("kind"), QLatin1String(focusKinds[std::clamp(focus_.kind, int(NoFocus), int(TourMap))])}, {QStringLiteral("rule"), focus_.key},
                          {QStringLiteral("flow"), focus_.flow}, {QStringLiteral("term"), focus_.term}, {QStringLiteral("queued"), focus_.queued},
                          {QStringLiteral("lens"), focus_.lens}, {QStringLiteral("changes"), focusChanges_},
                          {QStringLiteral("leadMs"), leadMs_}, {QStringLiteral("openedMs"), leadMs_ < 0 ? qint64(-1) : lensOpenedAt_ - focus_.start},
                          {QStringLiteral("lensFlow"), lensFlow_}, {QStringLiteral("lensZoom"), settings_.lensZoom}};
        if (focus_.flow >= 0 && std::size_t(focus_.flow) < lenses_.size()) {
            const QRectF box = focusBox();
            focus.insert(QStringLiteral("zoom"), lenses_[std::size_t(focus_.flow)].zoom);
            focus.insert(QStringLiteral("labelPixels"), measures(flows_[std::size_t(focus_.flow)].scale).font * lenses_[std::size_t(focus_.flow)].zoom);
            focus.insert(QStringLiteral("box"), QJsonArray{qRound(box.x()), qRound(box.y()), qRound(box.width()), qRound(box.height())});
        }
        for (const auto& flow : flows_) {
            const auto f = std::size_t(&flow - flows_.data());
            QJsonArray tracks = QJsonArray::fromStringList(QStringList(flow.tracks.begin(), flow.tracks.end()));
            const auto rectJson = [](const QRectF& box) { return QJsonArray{box.x(), box.y(), box.width(), box.height()}; };
            QJsonObject framing;
            if (f < lenses_.size()) {
                const Lens& lens = lenses_[f];
                QRectF labels;
                for (const int i : flow.nodes) labels = labels.united(nodes_[std::size_t(i)].text);
                for (const auto& header : headers_) if (header.flow == int(f)) labels = labels.united(header.box);
                for (const auto& lamp : lamps_) if (nodes_[std::size_t(lamp.rule)].flow == int(f)) labels = labels.united(lamp.namesBox);
                const QRectF projected(lens.rect.topLeft() + (labels.topLeft() - flow.box.topLeft()) * lens.zoom, labels.size() * lens.zoom);
                framing = {{QStringLiteral("frame"), rectJson(lens.rect)}, {QStringLiteral("labels"), rectJson(projected)}};
            }
            flows.append(QJsonObject{{QStringLiteral("nodes"), int(flow.nodes.size())}, {QStringLiteral("tracks"), tracks},
                                     {QStringLiteral("box"), QJsonArray{qRound(flow.box.x() + area_.board.x()), qRound(flow.box.y() + area_.board.y()),
                                                                        qRound(flow.box.width()), qRound(flow.box.height())}},
                                     {QStringLiteral("docked"), flow.docked}, {QStringLiteral("lensFraming"), framing},
                                     {QStringLiteral("lensLabelPixels"), f < lenses_.size() ? measures(flow.scale).font * lenses_[f].zoom : 0.0}});
        }
        int placed = 0;
        QJsonArray unplaced;
        for (std::size_t i = 0; i < nodes_.size(); ++i) {
            if (nodes_[i].placed) ++placed;
            else unplaced.append(name(int(i)));
        }
        QJsonArray headers;
        for (const auto& header : headers_) headers.append(header.text);
        // The place of each element, in window pixels, by "kind:key".
        QJsonObject positions;
        for (std::size_t i = 0; i < nodes_.size(); ++i)
            if (nodes_[i].placed) positions.insert(name(int(i)), QJsonArray{qRound(nodes_[i].at.x() + area_.board.x()), qRound(nodes_[i].at.y() + area_.board.y())});
        int arcs = 0, crossing = 0;
        for (const auto& arc : arcs_) { if (arc.path.size() >= 2) ++arcs; crossing += arc.cross; }
        // The cut at the board's lower left, in window pixels, and the flows
        // or enlarged flows that reach into it.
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
        QSizeF textSize;                         // the label's extent, as fitted by the shared text rule
        int font = 20;
        QRectF glyph, text, words;   // text: the label with its counter; words: the label without it
        QPointF count;
        bool counter = false, placed = false;
    };
    // An arc of the net joins a rule to a place: a place read by the rule
    // (into) or a place marked by it.
    struct Arc {
        int rule = -1, place = -1;
        Relation relation = NeedJob;
        bool into = true, cross = false;
        QPolygonF path;
        std::vector<double> reach;
    };
    // A lamp beside a rule that reads a condition. A rule's last lamp also
    // holds the names of the conditions read by the rule's lamps, in their
    // order, and the box for those names in the enlarged flow, after that
    // lamp; the layout leaves room for that box.
    struct Lamp { int rule = -1, condition = -1; QRectF box; QString names; QRectF namesBox; };
    struct Header { QString text; int flow = -1, layer = 0; double sub = 0; QRectF box; int font = 18; };
    struct Flow {
        std::vector<int> nodes;
        std::vector<QString> tracks;     // each track's binding value as text; the board writes it as the track's name
        int subs = 1;
        bool docked = false;
        int failed = 0;                  // the number of labels that did not find a free place
        QStringList unlabelled;          // the elements with those labels
        QStringList unnamed;             // the rules whose conditions' names did not find a free place
        double scale = 1;                // the flow's sizes, as a fraction of the board's unit
        QRectF box;                      // after packing, in board pixels
    };
    // Sizes at one scale of the board, in pixels.
    struct Measures {
        // The values at a board unit of 1; measures() scales them.
        double u = 1, col = 54, row = 44, sub = 20, bendIn = 16, bendRes = 8, bendOut = 16, busInset = 22, busStep = 20, margin = 10;
        double job = 12.5, input = 9, resource = 12.5, bar = 12, barSub = 7.5, thick = 5.4, line = 2.6, gap = 6;
        int font = 20, trackFont = 23, headerFont = 19;
    };
    // One block of the matrices: the rows of one vector, a column per rule.
    struct Block { QString name, sub; int rows = 0; const DesMatrix* matrix = nullptr; bool transposed = false; double top = 0; Kind kind = JobNode; };
    // The matrices' grid: the left edge of the rules' columns, the x of the
    // vector column, the width of the row labels, the cell size and the top;
    // the index in blocks_ of each block (vc, rc, u, ud, x, vs, rs, us, y);
    // each rule's column; and the number of rows.
    struct Grid {
        double left = 0, vector = 0, labels = 0, cell = 4, top = 0;
        int vc = -1, rc = -1, u = -1, ud = -1, x = -1, vs = -1, rs = -1, us = -1, y = -1;
        std::vector<QRectF> columns;
        int rows = 0;
    };
    // A term of the rule base on the top line: its span on the line (from,
    // to), the block of the matrices for the term, and the kind of place in
    // the term.
    struct Term { double from = 0, to = 0; int block = -1; Kind kind = JobNode; };
    struct Run { QString text; QColor colour; bool lowered = false; int term = -1; };
    struct Reading { QString key, text; std::vector<Run> runs; double age = std::numeric_limits<double>::infinity(); bool fired = false; QColor colour; };
    struct Wait { int rule = -1; std::vector<int> lacks; };
    struct Recent { quint64 sequence = 0; qint64 at = 0; QString key, text; };

public:
    // ------------------------------------------------------------------
    // The board's look and pace. Every value that sets the board's look or
    // motion is defined here, once, as a named constant. Sizes and pen widths
    // are in board units (Area::unit, scaled with the flow where a flow is
    // drawn), opacities run from 0 to 1, times are in seconds unless the name
    // ends in Ms, and pulse speeds are in radians per second of the scene
    // clock.

    // When a rule fires, its dots reach its bar after `gathers` seconds and
    // then the places marked by the rule after `arrives`, and its arcs fade
    // out by `glows`. The other times give how long each sign stays.
    static constexpr double gathers = .42, arrives = 1.0, glows = 2.2;
    static constexpr double columnSeconds = 2.8, columnHoldSeconds = 1.8;    // the rule's column in the matrices: in all, and at full strength
    static constexpr double readingSeconds = 6.5;                            // a sentence stays on the top line
    static constexpr double refusedSeconds = 1.8;                            // a refused event's red rings
    static constexpr double focusSeconds = 3.5, veilRise = .25, veilFall = .9; // the flows without a firing step back under a veil
    static constexpr double fadeSeconds = .5;                                // a new layout crossfades over the old one
    static constexpr double addedSeconds = 2.5;                              // the elements added by a new layout glow
    static constexpr double conditionSeconds = 4;                            // a changed condition's name stays on the top line
    static constexpr double flashDecaySeconds = 1.4;                         // the matrices' last step fades after the bar fires
    static constexpr double trailHoldSeconds = .5;                           // a fired rule's arcs stay at full strength after the dots arrive
    static constexpr double landingSeconds = .6;                             // the ripple where a dot lands
    static constexpr double burstSeconds = .8;                               // the bar's flash and rings when the rule fires
    static constexpr double hintRise = .45, hintFall = .6;                  // the glow before the dots: rising, and fading after they arrive
    static constexpr double hintSkip = .5;                                   // a rule further than this before its glow is not drawn
    static constexpr double lightRise = .25;                                 // a place lights once its dot has arrived
    static constexpr double postedSeconds = .5, emittedSeconds = 1.8;        // an input's and an output's flash
    static constexpr double readingRise = .2, readingFallMs = 800;          // the top line's sentence appears and goes
    static constexpr double tourTermEase = .6, tourMapEase = .5, tourRuleEase = .5;   // a tour step rises and falls
    static constexpr double sweepDelay = .3, sweepAcross = 1.4, sweepRise = .4;     // a tour term's light sweeps the board left to right

    // Places and sizes on the board, in board units unless a constant's name
    // gives another unit, and the parameters of the search that packs the
    // flows.
    struct Layout {
        static constexpr double headerHeight = 84, readingFont = 44, headerFont = 26, pad = 16;
        static constexpr double contentGap = 6;               // between the top line and the flows and matrices
        // The matrices.
        static constexpr double blockGap = 2.2;               // cells between two blocks
        static constexpr double cellRoom = 14, cellLargest = 9, rulesWidth = 180, labels = 30, matrixTop = 10;
        static constexpr double cellSmallestPixels = 2;
        static constexpr double vectorGap = 1.6, vectorOffset = 1.4;   // in cells: the vector's column left of the matrices
        static constexpr double flowsToMatrices = 20, lensToMatrices = 14;
        // Packing the flows.
        static constexpr double emphasis = 1.3;               // the docked flow is drawn up to this much larger
        static constexpr double dockedWidthShare = .6;        // and takes at most this share of the region's width
        static constexpr double packGap = 14;
        static constexpr double smallestScale = .3, largestScale = 1.6;
        static constexpr int scaleSteps = 9;                  // halvings of the scale search
        static constexpr int packOrders = 160, sortedOrders = 3;
        static constexpr quint32 shuffleSeed = 0x9e3779b9u, shuffleMultiplier = 1664525u, shuffleIncrement = 1013904223u;   // a linear congruential generator
        static constexpr double compactness = .1;             // how much the arrangement's height weighs against keeping large flows high
        // An arc between flows arches over.
        static constexpr double archLeast = 40, archShare = .28;
        static constexpr int archPoints = 28;
        // The top line.
        static constexpr double baseline = .62, readingInset = 6, stepGap = 10, stepWordSlackPixels = 2, wordGap = 30;
        static constexpr double lampFontShare = .85, lamp = 9, lampPad = 3, lampGap = 10, lampLift = .38;   // lampLift: share of the counter's ascent
        static constexpr double conditionNamesShare = .24, conditionNamesGap = 16, readingGap = 10, equationPad = 4;
        static constexpr const char* counterDigits = "00000";
        // The outline.
        static constexpr double outlineRadius = 12, outlineSplitGap = 7, outlineInset = .75, dockedPadShare = .6;
        // The lens.
        static constexpr double lensLabel = 32;               // the size in pixels reached by an enlarged flow's labels
        static constexpr double lensZoomLargest = 3, lensKeepGap = 4;
    };

    // Laying out one flow's net: layers along the flow, lanes across it.
    // Stretches along a lane are in layers; sizes are in the flow's measures
    // (Measures) or as shares of them.
    struct Net {
        static constexpr int layerRounds = 4;          // passes that put a family's rules, and the rules that take one resource, in one layer
        static constexpr double nodeReach = .42;       // how far along its lane a place or bar occupies, each way
        static constexpr double between = .5;          // a place between two layers is half a layer from each
        static constexpr double railSlack = .3;        // a resource's rails reserve this much more of its lane at each end
        static constexpr int laneSearch = 12;          // the number of lanes on either side of the wanted one tried for a part
        static constexpr double wrongSide = .01;       // a lane on the side away from the flow's direction costs this much more
        static constexpr double wrapColumns = 2.6;     // a label that may wrap takes at most this many columns
        static constexpr double returnRoom = 20, trackRoom = 10;   // room between tracks, with and without a returning token's line
        static constexpr double headStepShare = .8, lastLaneShare = .55, headerGapShare = .6;
        static constexpr int widenPasses = 8;          // passes that widen layers and lanes where labels meet
        static constexpr double labelMargin = 3;
        static constexpr double lamp = 7, lampGap = 2.5, lampStep = 2, lampDrop = .6, lampPad = 2;   // a rule's lamps: radius, gaps and how far below the bar's middle
        static constexpr double nameSlack = 2;         // the extra width in pixels of the box for the names after a rule's lamps, beyond their text
        static constexpr int namesWidenings = 4;       // how often a rule's layer widens for the names after its lamps
        static constexpr double axisTolerance = .5;    // a segment within half a pixel of an axis is straight
        static constexpr double sampleStep = 4;        // an oblique segment is sampled every 4 units
        static constexpr double wideAlong = .5, wideAcross = .3;   // a label's free place is checked this share of a gap wider
        static constexpr int jobRank = 10;             // jobs choose their label's place after the others
        static constexpr double coversWhole = .9, sidewaysBias = .8;   // an obstacle that covers this share of a label's height or width counts as running past it
        static constexpr double widenShare = .6, liftShare = 1.2;
        static constexpr double cornerShare = .6, cornerGapShare = .5;   // a label at a place's corner
    };

    // How each sign is drawn, in board units, with its opacities.
    struct Look {
        struct Edge { static constexpr double pen = 1.2, penBeat = 1.6, alpha = .14, alphaBeat = .30; };   // the board's edge, with the beat
        struct Veil { static constexpr double strength = .42; };
        struct Added { static constexpr double alpha = .9, low = .6, pen = 2.6, barPad = 4, barCorner = 3, ringPad = 7; };
        struct TourTerm { static constexpr double rowsAlpha = .7, frameAlpha = .9, framePen = 1.6, frameCorner = 3, frameLeft = 3, frameTop = 2,
                                                   placeAlpha = .85, placePen = 1.6, barPad = 2, barCorner = 3, ringPad = 5; };
        struct Column { static constexpr double xRowAt = .9, numberAbove = 16, numberPixels = 26; };   // xRowAt: the row of x lights once this share of the gathering has passed
        struct Cell { static constexpr double top = .12, width = .8, height = .76, xInset = .1, xSize = .8, stateAlpha = .95; };
        // A block's name drawn large while the tour rests on the map: grown from its small place (BlockLabel), it covers the small name
        // and coverSub of its subscript, starts at ascentShare of its height above the baseline, and draws its subscript subLower down.
        struct BlockName { static constexpr double pixels = 28, subShare = .62, right = 8, coverSub = .7, ascentShare = .78, subLower = .45; };
        struct Lens { static constexpr double mapShade = .66, fadeRate = 1.3, edgeAlpha = .75, edgePen = 2.6, corner = 8; };
        struct TourRule { static constexpr double arcAlpha = .8, arcPen = 3, barAlpha = .9, barCorner = 2; };
        struct Holding { static constexpr double reach = 4.5, alpha = .9, pen = 2.2; };   // a held resource's diamond edge
        struct Badge { static constexpr double rise = 3, diagonal = .74, step = 9, half = 4.2, pen = 1.4; };   // the diamond worn by a holder
        struct JobRing { static constexpr double gap = 4.2, alpha = .95, pen = 2.4, lit = .3, phase = 700, sweep = 95; };   // the arcs round a job in progress
        struct Strike { static constexpr double reach = 2.5, alpha = .9, pen = 2.6; };
        struct WaitingDots { static constexpr double start = -1.2, step = .9, ringGap = 4.5, radius = 2.4; static constexpr int most = 7; static constexpr int alpha = 235; };
        struct Lacks { static constexpr double barAlpha = .55, barBlink = .4, barPen = 2.2, barPad = 3, barCorner = 3,
                                               dashAlpha = .9, dashPen = 2.4, dash = 2.4, dashGap = 2.0,
                                               ringAlpha = .35, ringBlink = .45, ringPen = 2, ringGap = 6, ringBlinkGap = 2,
                                               lampAlpha = .5, lampBlink = .5, lampPen = 2.2, lampGap = 2.5; };
        struct Hint { static constexpr double low = .78, arcAlpha = .20, arcPen = 7, ringAlpha = .55, ringPen = 2.2, ringGap = 6,
                                              barAlpha = .6, barPen = 2, barPad = 3, barCorner = 3; };
        struct Trail { static constexpr double glowAlpha = .24, glowPen = 8, coreAlpha = .95, corePen = 3, headAlpha = .8, headPen = 3.4, headLength = .12,
                                               dotGlowAlpha = .4, dotGlow = 8.5, dot = 4.2; };
        struct Landing { static constexpr double alpha = .9, pen = 2.2, from = 3, grow = 15; };
        struct Burst { static constexpr double corner = 2, ringAlpha = .85, ringPen = 2.4, ringFrom = 8, ringGrow = 34,
                                               innerAfter = .16, innerAlpha = .6, innerPen = 1.5, innerFrom = 6, innerGrow = 22; };
        struct Refused { static constexpr double alpha = .95, pen = 2.6, from = 3, grow = 20, growRate = 1.6, crossReach = 3, crossPen = 3; };
        // The places' brightness in the marking (Level), and the measures used
        // to paint the two images of the board (Ground to Net).
        struct Level { static constexpr double jobLow = .86, doneLow = .5, doneSwing = .4, lit = .95, waitingLow = .6, waitingSwing = .4, beatLow = .9,
                                               statusLit = .5; };   // places' brightness; statusLit: above this a place counts as lit in status
        struct Ground { static constexpr double flowInset = .3, headerRuleInset = 14, lensCornerScale = 2; };   // flowInset: share of the flow margin
        struct Matrix { static constexpr double oneInset = .08, zeroInset = .3, unlitOne = .5, unlitVector = .16; };   // insets in cells
        // A block's small name beside its rows: the letter's and the index's
        // sizes in pixels, the drop of the letter's baseline below the block's
        // middle, the inset from the row labels' left edge, and the index's
        // drop below the letter.
        struct BlockLabel { static constexpr double pixels = 16, subPixels = 11, drop = 6, inset = 2, subDrop = 4; };
        struct Net { static constexpr double unlit = .62, unlitInLens = .82;   // an unlit place's opacity; in the lens the net is brighter
                     static constexpr double arcLit = .85, arcCross = .30, arcUnlitShare = .68, arcLitWidth = 1.25, dash = 3, dashGap = 2.5;
                     static constexpr double stub = 46, stubsFrom = 4, stubDot = 3;   // an arc between flows far apart: its two ends, from 4 stubs' length
                     static constexpr double arrowGap = 2.5, arrow = 5, arrowLength = 1.5, arrowWidth = .8;
                     static constexpr double haloWide = 7, haloNarrow = 4.2, haloWideAlpha = .16, haloNarrowAlpha = .32, edgeLit = 2.6, edgeUnlit = 2.1;
                     static constexpr double jobToken = .44, resourceToken = .36, inputToken = .5, outputReach = .6;
                     static constexpr double lampPen = 2, lampHalo = 6, lampHaloGap = 2; static constexpr int lampHaloAlpha = 70;
                     static constexpr double barHaloAlpha = .34, barHaloPad = 2, barHaloCorner = 2.4, barCorner = 1.4, barDashPen = 1.4;
                     static constexpr double ruleLampPen = 1.6, ruleLampInset = 2, lampNameShare = .62; static constexpr int lampNameSmallest = 8; };
        // Text drawn into the board's own images: a margin of device pixels
        // round the words, the outline's offset (outlineShare of the size, at
        // least outlineLeast pixels) and the number of offset copies that make
        // up the outline.
        struct Text { static constexpr int margin = 2, outlineCopies = 8; static constexpr double outlineLeast = 2, outlineShare = .08, sentenceSlack = 4; };
        struct Header { static constexpr double smallShare = .8, smallestText = 12; static constexpr int conditionLines = 2; };   // the condition names and the step word on the top line
        struct Reading { static constexpr double cursorFrom = .01, tourAlpha = .82, cursorTop = .14, cursorHeight = .72, cursorWidth = 2.4, termBarAlpha = .95, termBarDrop = 2, termBarHeight = 3, termBarCorner = 1.5; };
    };

    // Pulse speeds.
    struct Pulse {
        static constexpr double added = 6, hint = 4.5, waiting = 5.2, dashes = 6, jobLit = 3.1, done = 6, inputWaiting = 6;
        static constexpr double ringDegreesPerSecond = 160;   // the arcs that turn round a job in progress
    };

    // A sign is not drawn below these opacities (invisible, cellInvisible),
    // and the lens must have risen lensUp to be drawn and lensShown to count
    // as shown.
    static constexpr double invisible = .02, cellInvisible = .03, lensUp = .01, lensShown = .05;
    // A flow's corner radius, in board units, and half a device-independent
    // pixel, the offset of the matrices' grid lines and cells.
    static constexpr double flowCorner = 9, halfPixel = .5;

    // Colours: the palette gives each group of the model its colour, and the
    // other colours are the board's own inks.
    struct Ink {
        static QColor paper() { return QColor(8, 14, 28); }                          // the ground under places and lamps
        static QColor board() { return QColor(99, 239, 255); }                       // the board's own colour: its edge, the tour, a lens without a rule
        static QColor words() { return QColor(QStringLiteral("#eaf6ff")); }          // labels, sentences, block names
        static QColor digits() { return QColor(QStringLiteral("#f2f8ff")); }         // counters and lit matrix cells
        static QColor light() { return QColor(248, 253, 255); }                      // dots, flashes, tokens and lit bars
        static QColor waiting() { return QColor(QStringLiteral("#ffad5c")); }        // the elements missing for a waiting part
        static QColor refused() { return QColor(QStringLiteral("#ff5f56")); }        // a refused event, a condition missing for a part
        static QColor refusedWords() { return QColor(QStringLiteral("#ff9275")); }   // a refusal on the top line
        static QColor outOfService() { return QColor(255, 122, 107); }               // the stroke through a resource out of service
        static QColor conditionOn() { return QColor(QStringLiteral("#ffe27a")); }    // a lamp that is on, the name of a condition that is on
        static QColor conditionOff() { return QColor(QStringLiteral("#ff9a8a")); }   // the name of a condition that is off
        static QColor lampEdge() { return QColor(QStringLiteral("#fff3c4")); }       // a lit lamp's edge, a lit counter
        static QColor sign() { return QColor(QStringLiteral("#7de4ed")); }           // the operators of the rule base
        static QColor faint() { return QColor(QStringLiteral("#9fb6d1")); }          // the quiet part of a sentence
        static QColor outline() { return QColor(4, 8, 18, 235); }                    // the dark rim of outlined words
        static QColor mapGround() { return QColor(6, 11, 24, 234); }                 // the fill behind everything the board draws, over the scene
        static QColor lensGround() { return QColor(6, 11, 24, 248); }
        static QColor flowTint() { return QColor(120, 170, 230, 10); }
        static QColor headerRule() { return QColor(125, 228, 237, 40); }
        static QColor quiet() { return QColor(150, 172, 200, 225); }                 // an unlit place's edge on the map
        static QColor quietInLens() { return QColor(196, 212, 232); }                // the same in the lens
        static QColor zeroCell() { return QColor(120, 150, 185, 34); }               // a 0 of the matrices
        static QColor vectorCell() { return QColor(160, 190, 222, 60); }             // an unlit cell of a vector
        static QColor vectorFrame() { return QColor(160, 190, 222, 70); }
        static QColor lampEdgeUnlit() { return QColor(234, 246, 255, 130); }
        static QColor conditionEdgeUnlit() { return QColor(234, 246, 255, 120); }
        static QColor counterUnlit() { return QColor(220, 228, 240, 200); }
        static constexpr int lighterArc = 125, lighterBadge = 115, lighterRing = 120, lighterAdded = 140, lighterNumber = 130, lighterLabel = 135;
    };
    static constexpr const char* paletteColours[] = {"#63efff", "#ff6bc9", "#ffd166", "#9d94ff", "#5fe08a", "#ff8a42", "#6aa8ff", "#ff7a8a", "#b4f06a", "#c792ff"};
    static constexpr int paletteSize = int(std::size(paletteColours));
    static QColor palette(int slot) { return QColor(QLatin1String(paletteColours[slot % paletteSize])); }
    static QColor withAlpha(QColor colour, double alpha) { colour.setAlphaF(std::clamp(alpha, 0.0, 1.0)); return colour; }
    // Returns a rectangle grown by `pad` on every side.
    static QRectF padded(const QRectF& rect, double pad) { return rect.adjusted(-pad, -pad, pad, pad); }
    // Returns a round-capped pen of a colour at an opacity.
    static QPen stroke(const QColor& colour, double alpha, double width)
    {
        return QPen(withAlpha(colour, alpha), width, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
    }

    // A sine wave between 0 and 1.
    static double wave(double phase) { return .5 + .5 * std::sin(phase); }
    static double seconds(qint64 ms) { return double(ms) / scene::msPerSecond; }
    static double milliseconds(const QElapsedTimer& clock) { return double(clock.nsecsElapsed()) / scene::nsPerMs; }
    // The brightness of the matrices' last step since the rule fired: it rises
    // to half while the rule's dots gather, is full when the rule fires, then
    // fades.
    static constexpr double flashGathering = .5;
    static double flash(double since)
    {
        return since < gathers ? scene::Ease::steady(since / gathers) * flashGathering : 1 - scene::Ease::steady((since - gathers) / flashDecaySeconds);
    }
    static constexpr int smallestFont = 6;
    static QFont font(double pixels, bool bold = true)
    {
        QFont result(QStringLiteral("DejaVu Sans"));
        result.setPixelSize(std::max(smallestFont, qRound(pixels))); result.setWeight(bold ? QFont::DemiBold : QFont::Normal);
        return result;
    }
    // FNV-1a hash of a group's name; it picks the group's palette slot.
    static quint32 hashOf(const QString& text)
    {
        constexpr quint32 offsetBasis = 2166136261u, prime = 16777619u;
        quint32 hash = offsetBasis;
        for (const QChar c : text) { hash ^= c.unicode(); hash *= prime; }
        return hash;
    }

private:

    // ------------------------------------------------------------------
    // The entries shown large by the board: the rules that fired, one at a
    // time, and a tour of the flows while the controller is idle.

    // An entry of the queue: a rule that fired, an event that was refused, or
    // a step of the tour (the map, a rule or a term of the rule base).
    enum FocusKind : int { NoFocus = 0, FiredFocus = 1, RefusedFocus = 2, TourRule = 3, TourTerm = 4, TourMap = 5 };
    struct Focus {
        int kind = NoFocus, rule = -1, input = -1, flow = -1, term = -1, queued = 0;
        qint64 start = 0, end = 0, lensFrom = 0, lensTo = 0;   // the engine's clock, in ms
        QString key, label, detail;
        double lens = 0;   // how far the flow has lifted out of the map, 0 to 1
    };
    // A flow's images for the lens, their place in the lens (rect) and their
    // zoom; a window shows part of the flow, around the rule in focus.
    struct Lens { QImage dim, lit; QRectF rect; double zoom = 1; bool built = false; quint64 structure = 0; double buildMs = 0; };
    // The layouts and the enlarged flows' images under way on worker threads.
    // A future from std::async waits for its task when it is destroyed, so a
    // board that is destroyed waits for its workers. The workers own copies of
    // their input data and do not hold a pointer into the board.
    struct Work {
        std::future<std::shared_ptr<DesBoard>> layout;
        Wanted wanted;                                                      // the inputs of the layout in progress
        std::vector<std::future<std::shared_ptr<DesBoard>>> superseded;    // replaced layouts, until their workers stop
        std::shared_ptr<std::atomic<quint64>> latest = std::make_shared<std::atomic<quint64>>(0);   // the serial number of the newest layout requested
        std::map<int, std::future<Lens>> lenses;   // by flow
        // A board that is destroyed stops its layouts at their next step, and
        // the futures then wait for the workers.
        ~Work() { ++*latest; }
    };
    struct TourStep { int kind = TourRule, rule = -1, flow = -1, term = -1; };
    // These constants give the opening and closing times of the lens; the time
    // for the lens to hold still on a rule before its dots run, after opening
    // (braceMs) or when the lens is already open (hintMs), while a soft glow
    // shows where the change will happen; the shortest time an entry stays;
    // how far the queue may fall behind a firing; how long the lens stays up
    // for one entry; and how long each step of the tour lasts.
    static constexpr qint64 lensRiseMs = 900, lensSinkMs = 900, braceMs = 1100, hintMs = 600;
    // The glow of a rule in focus starts this long before its dots run.
    static constexpr double braceSeconds = double(braceMs) / scene::msPerSecond;
    // An entry needs entryMs once its dots run, and the lens stays up
    // lensHoldMs after that. Both times start only after the lens has closed
    // on another flow, opened on this one and held still for the brace; showMs
    // adds these times up.
    static constexpr qint64 entryMs = 2300, lensHoldMs = 3200;
    // An entry may wait behind two others (lagMs), so that rules that fire in
    // one step after another firing, such as a countdown's end and the volley
    // fed by it, are each shown in turn.
    static constexpr qint64 showMs = entryMs + lensSinkMs + lensRiseMs + braceMs, lagMs = 2 * showMs,
                            lensMs = lensHoldMs + lensRiseMs + braceMs + lensSinkMs, historyMs = 30000,
                            tourRuleMs = 2600, tourTermMs = 3200, tourMapMs = 3200, tourAfterMs = 1200;
    // The tour shows at most this many rules of one flow.
    static constexpr int tourRulesPerFlow = 7;
    // Seconds into the current focus entry, and its length.
    double focusLocal(qint64 now) const { return seconds(now - focus_.start); }
    double focusLength() const { return seconds(focus_.end - focus_.start); }
    // Returns the moment when the board shows the rule in focus firing, on the
    // engine's clock: braceMs after the lens has opened on the rule's flow, or
    // hintMs after the entry's start when the lens was already open on that
    // flow. While the lens has not opened on the flow yet, the returned moment
    // lies further ahead than the hint's lead (now + braceMs + notYetMs), so
    // neither the hint nor the dots have begun.
    qint64 shownStart(const Focus& focus, qint64 now) const
    {
        if (focus.kind != FiredFocus) return focus.start;
        if (lensFlow_ != focus.flow || lensLevel_ < 1) return now + braceMs + notYetMs;
        return lensOpenedAt_ <= focus.start ? focus.start + hintMs : lensOpenedAt_ + braceMs;
    }
    // Returns the seconds since rule r's firing as shown by the board: for the
    // rule in focus, since shownStart, so the value is negative while the lens
    // opens and holds still on the rule; for every other rule, since the rule
    // fired.
    double shownSince(const DesMirror& des, std::size_t r, qint64 now) const
    {
        if (focus_.kind == FiredFocus && int(r) == focus_.rule) return seconds(now - shownStart(focus_, now));
        return seconds(now - des.rules()[r].lastFired);
    }
    // A rule in focus whose lens has not opened stays this far ahead of its
    // hint, so that neither the hint nor the dots begin.
    static constexpr qint64 notYetMs = 1000;

    // The queue: every rule that fired and every event that was refused, in
    // the controller's log order, each shown for at least showMs. An entry
    // that would start more than lagMs after its event is shown on the map
    // only. The lens follows the current entry's flow and stays up while
    // consecutive entries share that flow.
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
        for (std::size_t k = 0; k < kept.size(); ++k) kept[k].end = k + 1 < kept.size() ? kept[k + 1].start : kept[k].start + qint64(readingSeconds * scene::msPerSecond);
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
        easeLens(now);
        leadMs_ = focus_.kind == FiredFocus && lensFlow_ == focus_.flow && lensLevel_ >= 1 ? shownStart(focus_, now) - focus_.start : -1;
        if (focus_.kind != before.kind || focus_.start != before.start) ++focusChanges_;
    }
    // The lens opens and closes at its own pace (lensRiseMs, lensSinkMs), from
    // its current level: a focus that comes back to the shown flow while the
    // lens closes opens it again from there, and a focus on another flow waits
    // until the lens has closed on the shown one. So the lens moves at that
    // pace and shows one flow at a time.
    void easeLens(qint64 now)
    {
        const bool wanted = focus_.flow >= 0 && focus_.kind != TourTerm && focus_.kind != TourMap && now < focus_.lensTo - lensSinkMs;
        const auto moment = std::chrono::steady_clock::now();
        const double dt = lensMoved_ == std::chrono::steady_clock::time_point() ? 0 : std::chrono::duration<double>(moment - lensMoved_).count();
        lensMoved_ = moment;
        if (lensLevel_ <= 0) lensFlow_ = wanted ? focus_.flow : -1;
        const double target = wanted && focus_.flow == lensFlow_ ? 1 : 0;
        const double before = lensLevel_;
        if (target > lensLevel_) lensLevel_ = std::min(target, lensLevel_ + dt * scene::msPerSecond / double(lensRiseMs));
        else lensLevel_ = std::max(target, lensLevel_ - dt * scene::msPerSecond / double(lensSinkMs));
        if (lensLevel_ >= 1 && before < 1) lensOpenedAt_ = now;
        if (lensLevel_ <= 0) lensFlow_ = -1;
        focus_.lens = scene::Ease::inOut(lensLevel_);
    }
    // Returns the time of the controller's newest logged event.
    static qint64 quietFrom(const DesMirror& des) { return des.events().empty() ? std::numeric_limits<qint64>::min() / 2 : des.events().back().at; }
    // Returns the sentence for an entry.
    Reading readingOf(const DesMirror& des, const Focus& focus) const
    {
        if (focus.kind == FiredFocus || focus.kind == TourRule) return sentenceOf(des, focus.rule);
        if (focus.kind != RefusedFocus) return Reading();
        Reading reading = refusal(focus.label, focus.detail, focus.key);
        for (const auto& run : reading.runs) reading.text += run.text;
        return reading;
    }
    // Returns a refused event as a sentence: its input, the word for refused,
    // and the missing elements; `detail` lists them, separated by ", ".
    Reading refusal(const QString& label, const QString& detail, const QString& key) const
    {
        Reading reading;
        const QStringList lacking = detail.split(QStringLiteral(", "), Qt::SkipEmptyParts);
        reading.runs = {{label, Ink::words()}, {QLatin1Char(' ') + settings_.words.refused, Ink::refusedWords()}};
        if (!lacking.isEmpty())
            reading.runs.push_back({QStringLiteral(", ") + settings_.words.lacks + QStringLiteral(": ") + lacking.join(QStringLiteral(", ")), Ink::refusedWords()});
        reading.key = QStringLiteral("refused:") + key + QLatin1Char(':') + lacking.join(QLatin1Char(','));
        reading.colour = Ink::refusedWords();
        return reading;
    }
    // The steps of the tour: the whole map, then a flow with one rule of each
    // of its families and each rule outside a family (in the order of its
    // layers, at most seven), the whole map again before the next flow, and at
    // the end each term of the rule base.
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
                if (++count > tourRulesPerFlow) break;
                tour_.push_back({TourRule, node.index, int(f), -1});
            }
        }
        (void)des;
    }
    // Returns the current flow's rectangle in the lens, in board pixels, at
    // the lens's current rise.
    QRectF lensRect() const { return lensView().first; }
    // Returns the place of a block's small name beside its rows: the left end
    // of its baseline, in the board's own coordinates.
    QPointF blockNameAt(const Block& block) const
    {
        using K = Look::BlockLabel;
        return QPointF(grid_.vector - grid_.labels + K::inset * area_.unit, block.top + block.rows * grid_.cell / 2 + K::drop * area_.unit);
    }
    // Returns the lens's current rectangle and the flow's box on the map. The
    // rectangle moves from the box to the lens's place as the lens rises, so
    // the whole flow stays visible.
    std::pair<QRectF, QRectF> lensView() const
    {
        if (lensFlow_ < 0 || std::size_t(lensFlow_) >= lenses_.size()) return {};
        const QRectF source = flows_[std::size_t(lensFlow_)].box;
        const QRectF to = lenses_[std::size_t(lensFlow_)].rect;
        const double e = focus_.lens;
        return {QRectF(source.topLeft() * (1 - e) + to.topLeft() * e, source.size() * (1 - e) + to.size() * e), source};
    }

    // Draws the map: the unlit net, the lit places, the motion of the marking
    // and the matrices, in board pixels.
    void drawMap(QPainter& p, const DesMirror& des, qint64 now, double t, double beat, double ratio)
    {
        const auto& rules = des.rules();
        const auto patch = [&](const QRectF& local, double opacity) { this->patch(p, local, opacity, ratio); };
        const double u = unit_;
        p.drawImage(QRectF(QPointF(), area_.board.size()), dim_);
        // A new layout fades in over the one before it.
        const double adopted = std::chrono::duration<double>(std::chrono::steady_clock::now() - adoptedAt_).count();
        if (!fadeFrom_.isNull() && adopted < fadeSeconds) {
            p.setOpacity(1 - scene::Ease::inOut(adopted / fadeSeconds));
            p.drawImage(QRectF(fadeArea_.topLeft() - area_.board.topLeft(), fadeArea_.size()), fadeFrom_);
            p.setOpacity(1);
        } else if (!fadeFrom_.isNull()) fadeFrom_ = QImage();
        // The board's edge pulses with the music's beat.
        p.setPen(stroke(Ink::board(), Look::Edge::alpha + Look::Edge::alphaBeat * beat, (Look::Edge::pen + Look::Edge::penBeat * beat) * u)); p.setBrush(Qt::NoBrush);
        p.drawPath(outline_);
        // While a rule has fired a moment ago, the other flows step back under
        // a veil.
        {
            std::vector<double> active(flows_.size(), 0);
            for (std::size_t r = 0; r < rules.size(); ++r) {
                const double since = seconds(now - rules[r].lastFired);
                const int flow = nodes_[std::size_t(nodeOf_[RuleNode][r])].flow;
                if (since < 0 || since > focusSeconds || flow < 0) continue;
                active[std::size_t(flow)] = std::max(active[std::size_t(flow)], scene::Ease::inOut(since / veilRise) * scene::Ease::inOut((focusSeconds - since) / veilFall));
            }
            const double strongest = active.empty() ? 0 : *std::max_element(active.begin(), active.end());
            p.setPen(Qt::NoPen);
            for (std::size_t f = 0; f < flows_.size() && strongest > invisible; ++f) {
                const double veil = Look::Veil::strength * (strongest - active[f]);
                if (veil <= invisible) continue;
                p.setBrush(withAlpha(Ink::paper(), veil));
                p.drawRoundedRect(flows_[f].box, flowCorner * u, flowCorner * u);
            }
        }
        for (std::size_t i = 0; i < nodes_.size(); ++i) {
            if (levels_[i] <= invisible) continue;
            patch(nodes_[i].glyph, levels_[i]);
            patch(nodes_[i].text, levels_[i]);
        }
        for (const auto& lamp : lamps_) patch(lamp.box, levels_[std::size_t(lamp.condition)]);
        p.setOpacity(1);
        // The elements added by the new layout glow for a moment.
        if (adopted < addedSeconds) {
            const double glow = 1 - scene::Ease::inOut(adopted / addedSeconds);
            for (const int i : added_) {
                const Node& node = nodes_[std::size_t(i)];
                using A = Look::Added;
                const double pulse = A::low + (1 - A::low) * std::sin(t * Pulse::added);
                p.setPen(stroke(node.colour.lighter(Ink::lighterAdded), A::alpha * glow * pulse, A::pen * u)); p.setBrush(Qt::NoBrush);
                if (node.kind == RuleNode) p.drawRoundedRect(padded(node.glyph, A::barPad * u), A::barCorner * u, A::barCorner * u);
                else p.drawEllipse(node.at, node.size + A::ringPad * u, node.size + A::ringPad * u);
            }
        }
        // A term of the rule base on the tour lights up with its block of the
        // matrices and the places represented by the block's rows.
        if (focus_.kind == TourTerm && focus_.term >= 0 && std::size_t(focus_.term) < terms_.size()) {
            using L = Look::TourTerm;
            const Term& term = terms_[std::size_t(focus_.term)];
            const double local = focusLocal(now), length = focusLength();
            const double strength = scene::Ease::inOut(local / tourTermEase) * scene::Ease::inOut((length - local) / tourTermEase);
            if (term.block >= 0) {
                const Block& block = blocks_[std::size_t(term.block)];
                const QRectF rows(grid_.left, block.top, grid_.cell * double(rules.size()), std::max(1, block.rows) * grid_.cell);
                patch(rows, L::rowsAlpha * strength);
                p.setOpacity(1);
                p.setPen(stroke(Ink::board(), L::frameAlpha * strength, L::framePen * u)); p.setBrush(Qt::NoBrush);
                p.drawRoundedRect(QRectF(rows.topLeft() - QPointF(grid_.labels + L::frameLeft, L::frameTop),
                                         rows.size() + QSizeF(grid_.labels + 2 * L::frameLeft, 2 * L::frameTop)), L::frameCorner, L::frameCorner);
            }
            for (std::size_t i = 0; i < nodes_.size(); ++i) {
                const Node& node = nodes_[i];
                if (node.condition || node.kind != term.kind) continue;
                if (term.kind == RuleNode && rules[std::size_t(node.index)].dispatch < 0) continue;
                const double across = node.at.x() / std::max(1.0, area_.board.width()) * sweepAcross;
                const double light = strength * scene::Ease::inOut((local - sweepDelay - across) / sweepRise);
                if (light <= invisible) continue;
                p.setPen(stroke(Ink::board(), L::placeAlpha * light, L::placePen * u)); p.setBrush(Qt::NoBrush);
                if (node.kind == RuleNode) p.drawRoundedRect(padded(node.glyph, L::barPad * u), L::barCorner * u, L::barCorner * u);
                else p.drawEllipse(node.at, node.size + L::ringPad * u, node.size + L::ringPad * u);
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
            const double fade = since < columnHoldSeconds ? 1.0 : 1 - (since - columnHoldSeconds) / (columnSeconds - columnHoldSeconds);
            const double upper = scene::Ease::inOut(since / gathers), lower = scene::Ease::inOut((since - gathers) / (arrives - gathers));
            const double xTop = blocks_[std::size_t(grid_.x)].top, xBottom = xTop + grid_.cell;
            patch(QRectF(column.left(), column.top(), column.width(), (xTop - column.top()) * upper), fade);
            if (since >= gathers * Look::Column::xRowAt) patch(QRectF(column.left(), xTop - halfPixel, column.width(), grid_.cell + 2 * halfPixel), fade);
            if (lower > 0) patch(QRectF(column.left(), xBottom, column.width(), (column.bottom() - xBottom) * lower), fade);
            if (focus_.kind == FiredFocus && int(r) == focus_.rule) {
                p.setOpacity(fade);
                ruleNumber(p, r, ratio);
            }
        }
        p.setOpacity(1); p.setPen(Qt::NoPen);
        using C = Look::Cell;
        const auto cell = [&](int block, std::size_t row, double opacity) {
            if (block < 0 || opacity <= cellInvisible) return;
            p.setBrush(withAlpha(Ink::digits(), std::min(1.0, opacity)));
            p.drawRect(QRectF(QPointF(grid_.vector, blocks_[std::size_t(block)].top + double(row) * grid_.cell + grid_.cell * C::top),
                              QSizeF(grid_.cell * C::width, grid_.cell * C::height)));
        };
        const double step = flash(lastFiredAge_);
        const auto lit = [&](int block, const std::vector<quint8>& bits, double opacity) { for (std::size_t j = 0; j < bits.size(); ++j) if (bits[j]) cell(block, j, opacity); };
        lit(grid_.vc, des.vc(), C::stateAlpha); lit(grid_.rc, des.rc(), C::stateAlpha); lit(grid_.u, des.u(), C::stateAlpha); lit(grid_.ud, des.lastUd(), step);
        lit(grid_.vs, des.lastVs(), step); lit(grid_.rs, des.lastRs(), step); lit(grid_.us, des.lastFed(), step); lit(grid_.y, des.lastY(), step);
        if (grid_.x >= 0) {
            const auto& x = des.lastX();
            for (std::size_t r = 0; r < x.size() && r < grid_.columns.size(); ++r) {
                if (!x[r]) continue;
                p.setBrush(withAlpha(Ink::digits(), step));
                p.drawRect(QRectF(QPointF(grid_.columns[r].left() + grid_.cell * C::xInset, blocks_[std::size_t(grid_.x)].top + grid_.cell * C::xInset),
                                  QSizeF(grid_.cell * C::xSize, grid_.cell * C::xSize)));
            }
        }

        // While the tour rests on the map, each block's name grows to a size
        // legible from across a room. The small name beside the rows is
        // covered while the large name moves from there to its large place, so
        // the name is shown once. The number of the rule that fired last is
        // drawn above its column.
        if (focus_.kind == TourMap) {
            using B = Look::BlockName;
            using K = Look::BlockLabel;
            const double local = focusLocal(now), length = focusLength();
            const double strength = scene::Ease::inOut(local / tourMapEase) * scene::Ease::inOut((length - local) / tourMapEase);
            const double big = B::pixels * u, shrunk = K::pixels / B::pixels;
            const double grown = shrunk + (1 - shrunk) * strength;
            p.setOpacity(strength);
            for (const auto& block : blocks_) {
                if (block.rows <= 0) continue;
                const QPointF small = blockNameAt(block);
                p.setPen(Qt::NoPen); p.setBrush(Ink::mapGround());
                p.drawRect(QRectF(small.x() - u, small.y() - K::pixels * u, grid_.labels - 2 * u, (K::pixels + K::subPixels * B::coverSub) * u));
                const Patch name = shadowed(block.name, big, Ink::words(), ratio);
                const Patch sub = shadowed(block.sub, big * B::subShare, Ink::words(), ratio);
                const double width = name.size.width() + (block.sub.isEmpty() ? 0 : sub.size.width());
                // The name moves from the small name's place, with its top at
                // the letter's ascent above the baseline, to the large place.
                const QPointF from(small.x(), small.y() - name.size.height() * shrunk * B::ascentShare);
                const QPointF to(grid_.vector - B::right * u - width, block.top + block.rows * grid_.cell / 2 - name.size.height() / 2);
                const QPointF topLeft = from + (to - from) * strength;
                p.drawImage(QRectF(topLeft, name.size * grown), name.image);
                if (!block.sub.isEmpty())
                    p.drawImage(QRectF(topLeft + QPointF(name.size.width(), name.size.height() * B::subLower) * grown, sub.size * grown), sub.image);
            }
            for (std::size_t r = 0; r < rules.size() && r < grid_.columns.size(); ++r)
                if (rules[r].lastFired == des.lastFiredAt() && des.lastFiredAt() != DesMirror::never) ruleNumber(p, r, ratio);
            p.setOpacity(1);
        }
        // The counters of the parts that left the net through each output, and
        // the counter of the controller's steps.
        for (const auto& node : nodes_)
            if (node.kind == OutputNode && node.counter)
                number(p, node.count, qint64(des.outputs()[std::size_t(node.index)].count), node.font, ratio, false, Ink::digits());
        number(p, stepAt_, qint64(des.steps()), headerFont_, ratio, false, Ink::digits());
        p.setOpacity(1);
    }
    // Draws a rule's number above its column of the matrices.
    void ruleNumber(QPainter& p, std::size_t r, double ratio)
    {
        const QRectF column = grid_.columns[r];
        number(p, QPointF(column.center().x(), column.top() - Look::Column::numberAbove * unit_), qint64(r + 1), Look::Column::numberPixels * unit_, ratio, true,
               nodes_[std::size_t(nodeOf_[RuleNode][r])].colour.lighter(Ink::lighterNumber));
    }
    // Returns `rect` moved by the least amount that puts it inside `room`;
    // when it is larger than `room`, its top left is kept inside.
    static QRectF keptInside(QRectF rect, const QRectF& room)
    {
        rect.moveLeft(std::clamp(rect.left(), room.left(), std::max(room.left(), room.right() - rect.width())));
        rect.moveTop(std::clamp(rect.top(), room.top(), std::max(room.top(), room.bottom() - rect.height())));
        return rect;
    }
    // Returns the left edge of the matrices, including their row labels and
    // the vectors' column.
    double matricesLeft() const { return grid_.left - grid_.labels - grid_.cell * Layout::vectorGap; }
    // Returns whether a node is a resource with a "mark" attribute: a
    // performer placed on the act's marks. The board docks the flow of such a
    // resource above the marks.
    static bool marked(const Node& node) { return node.kind == ResourceNode && !node.attrs.value(QStringLiteral("mark")).toString().isEmpty(); }

    // Draws the lens: the current flow lifts out of the map, drawn from its
    // own images at its zoom, with the motion of its marking drawn large and
    // the entry's rule firing again from the moment its entry began.
    void drawLens(QPainter& p, const DesMirror& des, qint64 now, double t, double ratio)
    {
        if (!settings_.lensZoom) { shadeAround(p, flows_[std::size_t(lensFlow_)].box, focus_.lens); return; }
        const Lens* ready = lensOf(des, lensFlow_, ratio);
        if (!ready) return;
        const Lens& lens = *ready;
        const Flow& flow = flows_[std::size_t(lensFlow_)];
        const double e = focus_.lens, U = area_.unit;
        const auto [rect, shown] = lensView();
        const double s = rect.width() / std::max(1.0, shown.width());
        using L = Look::Lens;
        const QColor colour = focus_.rule >= 0 ? nodes_[std::size_t(nodeOf_[RuleNode][std::size_t(focus_.rule)])].colour : Ink::board();
        // The map steps back around the card.
        shadeAround(p, rect, e);
        // The flow's card: its ground is in the unlit image.
        const double fade = std::min(1.0, e * L::fadeRate);
        p.setOpacity(fade);
        p.drawImage(rect, lens.dim, QRectF((shown.topLeft() - flow.box.topLeft()) * lens.zoom * ratio, shown.size() * lens.zoom * ratio));
        p.setOpacity(1); p.setPen(QPen(withAlpha(colour, L::edgeAlpha * e), L::edgePen * U)); p.setBrush(Qt::NoBrush);
        p.drawRoundedRect(rect, L::corner * U * s, L::corner * U * s);
        const auto toLens = [&](const QRectF& local) { return QRectF(rect.topLeft() + (local.topLeft() - shown.topLeft()) * s, local.size() * s); };
        const auto patch = [&](const QRectF& wanted, double opacity) {
            const QRectF local = wanted.intersected(shown);
            if (opacity <= invisible || local.width() <= 0 || local.height() <= 0) return;
            p.setOpacity(std::min(1.0, opacity) * fade);
            const QRectF source((local.topLeft() - flow.box.topLeft()) * lens.zoom * ratio, local.size() * lens.zoom * ratio);
            p.drawImage(toLens(local), lens.lit, source);
        };
        for (const int i : flow.nodes) {
            if (levels_[std::size_t(i)] <= invisible) continue;
            patch(nodes_[std::size_t(i)].glyph, levels_[std::size_t(i)]);
            patch(nodes_[std::size_t(i)].text, levels_[std::size_t(i)]);
        }
        for (const auto& lamp : lamps_) if (nodes_[std::size_t(lamp.rule)].flow == lensFlow_) patch(lamp.box, levels_[std::size_t(lamp.condition)]);
        p.setOpacity(fade);
        for (const int i : flow.nodes) {
            const Node& node = nodes_[std::size_t(i)];
            if (node.kind == OutputNode && node.counter && shown.contains(node.count))
                number(p, toLens(QRectF(node.count, QSizeF())).topLeft(), qint64(des.outputs()[std::size_t(node.index)].count), node.font * s, ratio, false, Ink::digits());
        }
        p.save();
        p.setClipRect(rect);
        p.translate(rect.topLeft()); p.scale(s, s); p.translate(-shown.topLeft());
        // When the tour shows a rule, its bar and arcs light softly, without
        // dots.
        if (focus_.kind == TourRule && focus_.rule >= 0) {
            using R = Look::TourRule;
            const int bar = nodeOf_[RuleNode][std::size_t(focus_.rule)];
            const double local = focusLocal(now), length = focusLength();
            const double strength = fade * scene::Ease::inOut(local / tourRuleEase) * scene::Ease::inOut((length - local) / tourRuleEase);
            p.setPen(stroke(nodes_[std::size_t(bar)].colour.lighter(Ink::lighterArc), R::arcAlpha * strength, R::arcPen * unit_)); p.setBrush(Qt::NoBrush);
            for (const int index : arcsOf_[std::size_t(bar)]) if (arcs_[std::size_t(index)].path.size() >= 2) p.drawPolyline(arcs_[std::size_t(index)].path);
            p.setPen(Qt::NoPen); p.setBrush(withAlpha(Ink::light(), R::barAlpha * strength));
            p.drawRoundedRect(nodes_[std::size_t(bar)].glyph, R::barCorner * unit_, R::barCorner * unit_);
        }
        p.setOpacity(fade);
        effects(p, des, t, lensFlow_, [&](std::size_t r) { return shownSince(des, r, now); });
        p.restore();
        p.setOpacity(1);
    }
    // Shades the map below the top line around `rect`, by `e`.
    void shadeAround(QPainter& p, const QRectF& rect, double e) const
    {
        p.setOpacity(1); p.setPen(Qt::NoPen);
        p.setBrush(withAlpha(Ink::paper(), Look::Lens::mapShade * e));
        const QRectF map(0, headerHeight_, area_.board.width(), area_.board.height() - headerHeight_);
        p.drawRect(QRectF(map.left(), map.top(), map.width(), std::max(0.0, rect.top() - map.top())));
        p.drawRect(QRectF(map.left(), rect.bottom(), map.width(), std::max(0.0, map.bottom() - rect.bottom())));
        p.drawRect(QRectF(map.left(), rect.top(), std::max(0.0, rect.left() - map.left()), rect.height()));
        p.drawRect(QRectF(rect.right(), rect.top(), std::max(0.0, map.right() - rect.right()), rect.height()));
    }
    // Returns the flow's images for the lens, or null while a worker paints
    // them; the first focus on a flow starts the worker, on a copy of the
    // board.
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
            structureMs_ = std::max(structureMs_, milliseconds(clock));
        }
        return nullptr;
    }

    // Draws the motion of the marking, in board pixels, for every flow or for
    // one: the holders of resources, the jobs in progress, the elements
    // missing for waiting parts, the rules that fired a moment ago and the
    // refused events. sinceFired(r) returns the time since rule r fired, as
    // the drawing should show it.
    template <typename Since>
    void effects(QPainter& p, const DesMirror& des, double t, int only, Since&& sinceFired)
    {
        const auto& jobs = des.jobs();
        const auto& rules = des.rules();
        const auto in = [&](int node) { return only < 0 || nodes_[std::size_t(node)].flow == only; };
        const auto diamond = [](QPointF c, double reach) {
            return QPolygonF{c + QPointF(0, -reach), c + QPointF(reach, 0), c + QPointF(0, reach), c + QPointF(-reach, 0)};
        };
        const auto ring = [&](QPointF c, double radius) { p.drawEllipse(c, radius, radius); };
        const double u = unit_;
        // The holder of each resource: the resource's edge takes the holder's
        // colour, and the holder wears a small diamond of the resource's
        // colour.
        for (std::size_t r = 0; r < holder_.size(); ++r) {
            const int job = holder_[r], held = nodeOf_[ResourceNode][r];
            if (job < 0 || held < 0 || !in(held)) continue;
            using H = Look::Holding;
            const Node& resource = nodes_[std::size_t(held)];
            const Node& holder = nodes_[std::size_t(nodeOf_[JobNode][std::size_t(job)])];
            p.setPen(stroke(holder.colour, H::alpha, H::pen * u)); p.setBrush(Qt::NoBrush);
            p.drawPolygon(diamond(resource.at, resource.size + H::reach * u));
        }
        for (const auto& [job, badges] : badges_) {
            if (!in(job)) continue;
            using B = Look::Badge;
            const Node& holder = nodes_[std::size_t(job)];
            const double corner = (holder.size + B::rise * u) * B::diagonal;
            for (std::size_t k = 0; k < badges.size(); ++k) {
                const Node& resource = nodes_[std::size_t(badges[k])];
                p.setPen(stroke(Ink::paper(), 1, B::pen * u)); p.setBrush(resource.colour.lighter(Ink::lighterBadge));
                p.drawPolygon(diamond(holder.at + QPointF(corner + double(k) * B::step * u, -corner), B::half * u));
            }
        }
        // A job in progress turns two arcs round its circle; a resource
        // out of service is struck through.
        for (std::size_t i = 0; i < nodes_.size(); ++i) {
            const Node& node = nodes_[i];
            if (!in(int(i))) continue;
            if (node.kind == JobNode && !jobs[std::size_t(node.index)].active.empty() && levels_[i] > Look::JobRing::lit) {
                using J = Look::JobRing;
                const double radius = node.size + J::gap * u;
                p.setPen(stroke(node.colour.lighter(Ink::lighterRing), J::alpha, J::pen * u)); p.setBrush(Qt::NoBrush);
                const int start = int(-t * Pulse::ringDegreesPerSecond * scene::arcUnits + double(i) * J::phase) % (360 * scene::arcUnits);
                const QRectF box(node.at.x() - radius, node.at.y() - radius, 2 * radius, 2 * radius);
                p.drawArc(box, start, int(J::sweep * scene::arcUnits)); p.drawArc(box, start + 180 * scene::arcUnits, int(J::sweep * scene::arcUnits));
            } else if (node.kind == ResourceNode && !des.resources()[std::size_t(node.index)].up) {
                using S = Look::Strike;
                const double reach = node.size + S::reach * u;
                p.setPen(stroke(Ink::outOfService(), S::alpha, S::pen * u));
                p.drawLine(node.at + QPointF(-reach, reach), node.at + QPointF(reach, -reach));
            } else if (node.kind == InputNode && !node.condition) {
                // One more dot round the ring for each further waiting event.
                using W = Look::WaitingDots;
                const int waiting = int(des.inputs()[std::size_t(node.index)].waiting.size());
                QColor dot = Ink::light(); dot.setAlpha(W::alpha);
                p.setPen(Qt::NoPen); p.setBrush(dot);
                for (int extra = 1; extra < std::min(waiting, W::most); ++extra) {
                    const double angle = W::start + extra * W::step;
                    ring(node.at + QPointF(std::cos(angle), std::sin(angle)) * (node.size + W::ringGap * u), W::radius * u);
                }
            }
        }

        // The elements still missing for a waiting part.
        using K = Look::Lacks;
        const double blink = wave(t * Pulse::waiting);
        for (const auto& wait : waits_) {
            if (!in(wait.rule)) continue;
            const Node& bar = nodes_[std::size_t(wait.rule)];
            p.setPen(stroke(Ink::waiting(), K::barAlpha + K::barBlink * blink, K::barPen * u)); p.setBrush(Qt::NoBrush);
            p.drawRoundedRect(padded(bar.glyph, K::barPad * u), K::barCorner * u, K::barCorner * u);
            for (const int lacked : wait.lacks) {
                const Node& place = nodes_[std::size_t(lacked)];
                if (place.kind == ResourceNode) {
                    for (const int index : arcsOf_[std::size_t(wait.rule)]) {
                        const Arc& arc = arcs_[std::size_t(index)];
                        if (arc.place != lacked || !arc.into) continue;
                        QPen dashes = stroke(Ink::waiting(), K::dashAlpha, K::dashPen * u);
                        dashes.setCapStyle(Qt::FlatCap); dashes.setDashPattern({K::dash, K::dashGap});
                        dashes.setDashOffset(-std::fmod(t * Pulse::dashes, K::dash + K::dashGap));
                        p.setPen(dashes); p.setBrush(Qt::NoBrush); p.drawPolyline(arc.path);
                    }
                    p.setPen(stroke(Ink::waiting(), K::ringAlpha + K::ringBlink * blink, K::ringPen * u)); p.setBrush(Qt::NoBrush);
                    ring(place.at, place.size + (K::ringGap + K::ringBlinkGap * blink) * u);
                } else if (place.condition) {
                    for (const auto& lamp : lamps_) {
                        if (lamp.rule != wait.rule || lamp.condition != lacked) continue;
                        p.setPen(stroke(Ink::refused(), K::lampAlpha + K::lampBlink * blink, K::lampPen * u)); p.setBrush(Qt::NoBrush);
                        p.drawEllipse(lamp.box.center(), lamp.box.width() / 2 + K::lampGap * u, lamp.box.height() / 2 + K::lampGap * u);
                    }
                }
            }
        }

        // The rules that fired a moment ago: the arcs travelled by their dots,
        // the dots, the bar's flash and a ripple where a dot lands.
        for (std::size_t r = 0; r < rules.size(); ++r) {
            const double since = sinceFired(r);
            const int ruleNode = nodeOf_[RuleNode][r];
            if (since < -braceSeconds - hintSkip || since > glows || ruleNode < 0 || !in(ruleNode)) continue;
            const Node& rule = nodes_[std::size_t(ruleNode)];
            const double held = arrives + trailHoldSeconds;
            const double fade = since < held ? 1.0 : 1 - (since - held) / (glows - held);
            const QColor bright = rule.colour.lighter(Ink::lighterArc);
            // Before the dots run (since < 0, while the lens holds still on
            // the rule) and while they run, a soft glow breathes where the
            // change is going to happen: along the rule's arcs, round its bar
            // and round each place to be marked by the rule. The glow fades as
            // the dots arrive.
            using N = Look::Hint;
            const double hint = since < 0 ? scene::Ease::inOut((since + braceSeconds) / hintRise) * (N::low + (1 - N::low) * std::sin(t * Pulse::hint))
                                          : 1 - scene::Ease::inOut((since - gathers) / (arrives + hintFall - gathers));
            if (hint > invisible) {
                p.setOpacity(1); p.setBrush(Qt::NoBrush);
                for (const int index : arcsOf_[std::size_t(ruleNode)]) {
                    const Arc& arc = arcs_[std::size_t(index)];
                    if (arc.path.size() < 2) continue;
                    p.setPen(stroke(rule.colour, N::arcAlpha * hint, N::arcPen * u)); p.drawPolyline(arc.path);
                    if (arc.into) continue;
                    const Node& target = nodes_[std::size_t(arc.place)];
                    p.setPen(stroke(bright, N::ringAlpha * hint, N::ringPen * u));
                    ring(target.at, target.size + N::ringGap * u);
                }
                p.setPen(stroke(bright, N::barAlpha * hint, N::barPen * u));
                p.drawRoundedRect(padded(rule.glyph, N::barPad * u), N::barCorner * u, N::barCorner * u);
            }
            if (since < 0) continue;
            for (const int index : arcsOf_[std::size_t(ruleNode)]) {
                const Arc& arc = arcs_[std::size_t(index)];
                if (arc.path.size() < 2) continue;
                const double along = arc.into ? since / gathers : (since - gathers) / (arrives - gathers);
                if (along <= 0) continue;
                using T = Look::Trail;
                const QPolygonF lit = partial(arc, 0, scene::Ease::inOut(along));
                p.setOpacity(1); p.setBrush(Qt::NoBrush);
                p.setPen(stroke(rule.colour, T::glowAlpha * fade, T::glowPen * u)); p.drawPolyline(lit);
                p.setPen(stroke(bright, T::coreAlpha * fade, T::corePen * u)); p.drawPolyline(lit);
                if (along < 1) {
                    if (only < 0) ++flying_;
                    const double head = scene::Ease::inOut(along);
                    p.setPen(stroke(Ink::light(), T::headAlpha, T::headPen * u)); p.drawPolyline(partial(arc, std::max(0.0, head - T::headLength), head));
                    const QPointF dot = pointAt(arc, head);
                    p.setPen(Qt::NoPen);
                    p.setBrush(withAlpha(rule.colour, T::dotGlowAlpha)); ring(dot, T::dotGlow * u);
                    p.setBrush(Ink::light()); ring(dot, T::dot * u);
                } else if (!arc.into && since - arrives < landingSeconds) {
                    using D = Look::Landing;
                    const double q = (since - arrives) / landingSeconds;
                    const Node& target = nodes_[std::size_t(arc.place)];
                    p.setPen(stroke(bright, D::alpha * (1 - scene::Ease::steady(q)), D::pen * u)); p.setBrush(Qt::NoBrush);
                    ring(target.at, target.size + (D::from + D::grow * scene::Ease::inOut(q)) * u);
                }
            }
            const double burst = (since - gathers) / burstSeconds;
            if (burst >= 0 && burst < 1) {
                using B = Look::Burst;
                p.setOpacity(1); p.setPen(Qt::NoPen);
                p.setBrush(withAlpha(Ink::light(), 1 - scene::Ease::steady(burst)));
                p.drawRoundedRect(padded(rule.glyph, u), B::corner * u, B::corner * u);
                p.setBrush(Qt::NoBrush);
                p.setPen(stroke(bright, B::ringAlpha * (1 - scene::Ease::steady(burst)), B::ringPen * u));
                ring(rule.at, (B::ringFrom + B::ringGrow * scene::Ease::inOut(burst)) * u);
                if (burst > B::innerAfter) {
                    p.setPen(stroke(Ink::light(), B::innerAlpha * (1 - scene::Ease::steady(burst)), B::innerPen * u));
                    ring(rule.at, (B::innerFrom + B::innerGrow * scene::Ease::inOut((burst - B::innerAfter) / (1 - B::innerAfter))) * u);
                }
            }
        }

        // Events refused a moment ago.
        for (const auto& [node, since] : refused_) {
            if (!in(node)) continue;
            using F = Look::Refused;
            const double q = since / refusedSeconds;
            const Node& input = nodes_[std::size_t(node)];
            p.setPen(stroke(Ink::refused(), F::alpha * (1 - scene::Ease::steady(q)), F::pen * u)); p.setBrush(Qt::NoBrush);
            ring(input.at, input.size + (F::from + F::grow * scene::Ease::inOut(std::min(1.0, q * F::growRate))) * u);
            const QPointF c = input.at; const double reach = input.size + F::crossReach * u;
            p.setPen(stroke(Ink::refused(), 1 - scene::Ease::steady(q), F::crossPen * u));
            p.drawLine(c + QPointF(-reach, -reach), c + QPointF(reach, reach)); p.drawLine(c + QPointF(-reach, reach), c + QPointF(reach, -reach));
        }

    }

    // Draws the names of conditions on the top line: each condition that is
    // off, in a warm colour, and each condition that changed in the last
    // seconds, in its lamp's colour; the other conditions are shown as lamps
    // only. The names are drawn once into an image for each set of names,
    // fitted into their box in up to two lines.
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
            const QColor colour = input->on ? Ink::conditionOn() : Ink::conditionOff();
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
            const text_fit::Fit fit = text_fit::fit(line.text, font(headerFont_ * Look::Header::smallShare * ratio), device, Qt::AlignRight | Qt::AlignVCenter,
                                                        Look::Header::conditionLines, Look::Header::smallestText * area_.unit * ratio, 0, line.formats);
            conditionsFit_ = fit.fits && !fit.shortened;
            QImage image(QSize(std::max(1, int(std::ceil(device.width()))), std::max(1, int(std::ceil(device.height())))), QImage::Format_ARGB32_Premultiplied);
            image.fill(Qt::transparent);
            { QPainter q(&image); q.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing); text_fit::draw(q, fit); }
            conditionsImage_ = {image, QSizeF(image.width() / ratio, image.height() / ratio), 1, 0};
        }
        p.setOpacity(1);
        p.drawImage(QRectF(conditionNames_.topLeft(), conditionsImage_.size), conditionsImage_.image);
    }

    // Draws the top line: the entry's sentence, written out as its dots move,
    // or the rule base while the top line is not writing out a rule or a
    // refusal.
    void drawTopLine(QPainter& p, const DesMirror& des, qint64 now, double ratio)
    {
        drawConditions(p, des, ratio);
        using R = Look::Reading;
        const bool reads = focus_.kind == FiredFocus || focus_.kind == RefusedFocus || focus_.kind == TourRule;
        const double age = focusLocal(now);
        const double shown = !reads ? 0 : scene::Ease::inOut(age / readingRise) * scene::Ease::inOut(double(focus_.end - now) / readingFallMs);
        patch(p, equation_, 1 - shown, ratio);
        if (focus_.kind == TourTerm && focus_.term >= 0 && std::size_t(focus_.term) < terms_.size()) {
            const Term& term = terms_[std::size_t(focus_.term)];
            const double strength = scene::Ease::inOut(age / tourTermEase) * scene::Ease::inOut(seconds(focus_.end - now) / tourTermEase);
            p.setOpacity(1); p.setPen(Qt::NoPen); p.setBrush(withAlpha(Ink::board(), R::termBarAlpha * strength));
            p.drawRoundedRect(QRectF(QPointF(term.from, equationUnder_ + R::termBarDrop * area_.unit), QSizeF(term.to - term.from, R::termBarHeight * area_.unit)),
                              R::termBarCorner, R::termBarCorner);
        }
        if (shown > invisible) {
            const Reading reading = readingOf(des, focus_);
            const Patch line = sentence(reading, ratio);
            double reveal = 1;
            if (focus_.kind == FiredFocus) reveal = age < gathers ? line.split * scene::Ease::inOut(age / gathers)
                                                                  : line.split + (1 - line.split) * scene::Ease::inOut((age - gathers) / (arrives - gathers));
            reveal = std::clamp(reveal, 0.0, 1.0);
            const QPointF corner = readingBox().topLeft();
            p.setOpacity(shown * (focus_.kind == TourRule ? R::tourAlpha : 1.0));
            if (reveal > 0)
                p.drawImage(QRectF(corner, QSizeF(line.size.width() * reveal, line.size.height())), line.image,
                            QRectF(0, 0, line.image.width() * reveal, line.image.height()));
            if (reveal > R::cursorFrom && reveal < 1) {
                p.setPen(Qt::NoPen); p.setBrush(reading.colour);
                p.drawRect(QRectF(corner + QPointF(line.size.width() * reveal, line.size.height() * R::cursorTop),
                                  QSizeF(R::cursorWidth * area_.unit, line.size.height() * R::cursorHeight)));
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
                if (nodes_[std::size_t(place)].condition) { lamps_.push_back({bar, place, {}, {}, {}}); return; }
                Arc arc; arc.rule = bar; arc.place = place; arc.relation = relation; arc.into = into;
                arcsOf_[std::size_t(bar)].push_back(int(arcs_.size())); arcsOf_[std::size_t(place)].push_back(int(arcs_.size()));
                arcs_.push_back(std::move(arc));
            });
        }

        // Flows are the sets of elements joined by arcs. A feeding arc does
        // not join, so a fed input starts a part of its own. A condition does
        // not belong to a flow, and an element without arcs other than feeding
        // arcs joins one flow with the other such elements of its group.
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
        for (std::size_t k = 0; k < lamps_.size(); ++k) {
            if (k + 1 < lamps_.size() && lamps_[k + 1].rule == lamps_[k].rule) continue;
            QStringList names;
            for (const auto& lamp : lamps_) if (lamp.rule == lamps_[k].rule) names << nodes_[std::size_t(lamp.condition)].label;
            lamps_[k].names = names.join(QStringLiteral(", "));
        }
        for (auto& arc : arcs_) {
            arc.cross = nodes_[std::size_t(arc.rule)].flow != nodes_[std::size_t(arc.place)].flow;
            if (arc.cross) links_.push_back({nodes_[std::size_t(arc.rule)].flow, nodes_[std::size_t(arc.place)].flow});
        }
        for (std::size_t f = 0; f < flows_.size(); ++f) findTracks(int(f));
        colour(des);
    }

    // Visits every place read or marked by a rule, by kind. The arcs, the
    // sentence on the top line and the matrices' column all list a rule's
    // places through this function.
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

    // Lays a flow out as tracks when a family of its rules is bound over one
    // set: one track per value, for the variables with the most values. An
    // element whose arcs within the flow all lead to rules of one track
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
    // track takes the tint of an element in it. A rule outside a tinted track
    // takes the colour of the first element among its started jobs, ended
    // jobs, produced outputs, read inputs, fed inputs, released resources and
    // taken resources, in that order, leaving out conditions.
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
        // Parts move along the arcs between inputs, rules, jobs and outputs,
        // and these arcs set the layers; the resources' arcs do not, and
        // resources are placed beside the layers.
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
            // A source is placed in the layer just before its earliest
            // successor.
            for (const int v : post) {
                if (!fprev[std::size_t(v)].empty() || fnext[std::size_t(v)].empty()) continue;
                int l = INT_MAX;
                for (const int w : fnext[std::size_t(v)]) l = std::min(l, layer[std::size_t(w)] - 1);
                layer[std::size_t(v)] = std::max(layer[std::size_t(v)], l);
            }
        };
        // A family's rules share a layer, and so do the rules that take one
        // resource, so that they reach it by one rail.
        for (int round = 0; round < Net::layerRounds; ++round) {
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
            occupy(int(std::lround(lane)), node.along - Net::nodeReach, node.along + Net::nodeReach);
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
            // rules line up in one column; a track without a rule of that
            // family leaves its sub-lane empty. A member that does not belong
            // to a family of the layer takes a sub-lane of its own after the
            // families.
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
                // The families come first, in the model's order; a member
                // outside a family keeps its place after them.
                std::stable_partition(names.begin(), names.end(), [](const QString& name) { return !name.startsWith(QLatin1Char('\x1f')); });
                flow.subs = std::max(flow.subs, int(names.size()));
                for (const int k : members) {
                    const Node& node = nodeAt(k);
                    const QString slot = node.kind == RuleNode && !node.family.isEmpty() ? node.family : QStringLiteral("\x1f") + node.key;
                    nodeAt(k).sub = double(names.indexOf(slot)) - double(names.size() - 1) / 2;
                }
            }
            // A lone member whose only neighbour is on a sub-lane takes the
            // same sub-lane.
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
            for (int t = 0; t < tracks; ++t) occupy(t, -std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity());
            // Inputs read by several tracks in one layer are placed above
            // those tracks.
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
                // The input whose bars are lowest gets the bus furthest left
                // and the lowest place above the tracks, so the buses cross
                // the fewest lines.
                const auto lowness = [&](int k) {
                    double sum = 0; int count = 0;
                    for (const int r : users(k, NeedInput)) { sum += nodeAt(r).sub; ++count; }
                    return count ? sum / count : 0.0;
                };
                std::sort(list.begin(), list.end(), [&](int a, int b) { return lowness(a) != lowness(b) ? lowness(a) > lowness(b) : a < b; });
                for (std::size_t i = 0; i < list.size(); ++i) {
                    Node& node = nodeAt(list[i]);
                    node.headRank = int(i); node.heads = int(list.size());
                    node.along = readerLayer - Net::between; node.lane = -1;
                }
            }
            // An output produced by rules of several tracks in one layer is
            // placed after them, at the mean of their lanes, and collects
            // their arcs.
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

        // A resource is placed between the layer of the rules that take it and
        // the layer of the rules that release it, in the first lane that is
        // free along the whole stretch of its rails.
        const auto placeResource = [&](int k, double from) {
            Node& node = nodeAt(k);
            const std::vector<int> takers = users(k, NeedResource), releasers = users(k, ReleaseResource);
            int take = INT_MIN, release = INT_MAX, lo = INT_MAX, hi = INT_MIN;
            for (const int r : takers) { take = std::max(take, nodeAt(r).layer); lo = std::min(lo, nodeAt(r).layer); hi = std::max(hi, nodeAt(r).layer); }
            for (const int r : releasers) { release = std::min(release, nodeAt(r).layer); lo = std::min(lo, nodeAt(r).layer); hi = std::max(hi, nodeAt(r).layer); }
            if (lo == INT_MAX) { lo = hi = 0; }
            double along = take != INT_MIN && release != INT_MAX && release > take ? (take + release) / 2.0
                         : take != INT_MIN ? take + Net::between : release != INT_MAX ? release - Net::between : 0;
            node.along = along; node.layer = int(std::floor(along));
            const double a0 = std::min<double>(lo, along) - Net::railSlack, a1 = std::max<double>(hi, along) + Net::railSlack;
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
        // and a part without a placed neighbour starts a new lane.
        std::vector<int> pending, collecting;
        for (int k = 0; k < n; ++k) {
            if (nodeAt(k).grided || nodeAt(k).kind == ResourceNode) continue;
            // An output produced by several rules is placed after those rules
            // have their places, and it collects their arcs.
            if (nodeAt(k).kind == OutputNode && users(k, EmitOutput).size() >= 2) collecting.push_back(k);
            else pending.push_back(k);
        }
        std::stable_sort(pending.begin(), pending.end(), [&](int a, int b) { return nodeAt(a).layer < nodeAt(b).layer; });
        const int lowest = tracks > 0 ? tracks : INT_MIN / 4;
        const auto nearest = [&](double desired, double along, bool upward) {
            int best = 0; double bestCost = std::numeric_limits<double>::infinity();
            const int from = std::max(lowest, int(std::floor(desired)) - Net::laneSearch), to = int(std::ceil(desired)) + Net::laneSearch + int(pending.size());
            for (int lane = from; lane <= to; ++lane) {
                if (!isFree(lane, along - Net::nodeReach, along + Net::nodeReach)) continue;
                const double cost = std::abs(lane - desired) + ((lane < desired) == upward ? 0 : Net::wrongSide);
                if (cost < bestCost) { bestCost = cost; best = lane; }
            }
            return best;
        };
        while (!pending.empty()) {
            bool progress = false;
            for (std::size_t i = 0; i < pending.size();) {
                const int v = pending[i];
                // A part takes the mean lane of the placed parts before it; a
                // part without parts before it takes the mean lane of the
                // placed parts after it.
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
                // The line to a neighbour in the same lane is marked as taken
                // too.
                for (const int w : around)
                    if (nodeAt(w).grided && !nodeAt(w).head && std::lround(nodeAt(w).lane) == lane) occupy(lane, nodeAt(w).along, node.along);
                pending.erase(pending.begin() + std::ptrdiff_t(i));
                progress = true;
            }
            if (progress || pending.empty()) continue;
            // A new chain takes the first lane that is free along the whole
            // stretch of the waiting parts connected to it.
            const int v = pending.front();
            std::vector<int> chain{v};
            for (std::size_t c = 0; c < chain.size(); ++c) {
                std::vector<int> around = next[std::size_t(chain[c])];
                around.insert(around.end(), prev[std::size_t(chain[c])].begin(), prev[std::size_t(chain[c])].end());
                for (const int w : around)
                    if (!nodeAt(w).grided && std::find(chain.begin(), chain.end(), w) == chain.end()) chain.push_back(w);
            }
            double a0 = std::numeric_limits<double>::infinity(), a1 = -std::numeric_limits<double>::infinity();
            for (const int w : chain) { a0 = std::min(a0, nodeAt(w).along); a1 = std::max(a1, nodeAt(w).along); }
            int lane = tracks > 0 ? tracks : 0;
            if (tracks == 0) {
                int top = INT_MIN;
                for (const auto& [l, spans] : taken) if (!spans.empty()) top = std::max(top, l);
                lane = top == INT_MIN ? 0 : top + 1;
            }
            while (!isFree(lane, a0 - Net::nodeReach, a1 + Net::nodeReach)) ++lane;
            settle(v, lane);
            pending.erase(pending.begin());
        }
        for (const int k : collecting) {
            Node& node = nodeAt(k);
            double sum = 0; int layer = 0;
            const std::vector<int> producers = users(k, EmitOutput);
            for (const int r : producers) { sum += nodeAt(r).lane; layer = std::max(layer, nodeAt(r).layer); }
            node.layer = layer + 1; node.along = node.layer; node.lane = sum / double(producers.size()); node.fanIn = true; node.grided = true;
            occupy(int(std::lround(node.lane)), node.along - Net::nodeReach, node.along + Net::nodeReach);
        }
        // The remaining resources are placed below the rules that use them.
        for (int k = 0; k < n; ++k) {
            if (nodeAt(k).grided) continue;
            double deepest = tracks > 0 ? tracks - 1 : -1;
            for (const int r : users(k, NeedResource)) deepest = std::max(deepest, nodeAt(r).lane);
            for (const int r : users(k, ReleaseResource)) deepest = std::max(deepest, nodeAt(r).lane);
            placeResource(k, deepest + 1);
        }

        // When the labels in a column across the tracks share words and differ
        // only by each track's name, the shared words head the column; each
        // track's name is already written at the track's start.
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
            // When the tracks do not start with resources of their own, the
            // labels of the first column whose labels have no word in common
            // across the tracks are placed at the tracks' start and serve as
            // the tracks' names.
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

    // Each flow is drawn at its own scale, and a node outside every flow at
    // the board's scale.
    Measures measuresOf(int flow) const { return measures(flow >= 0 ? flows_[std::size_t(flow)].scale : scale_); }
    Measures measures(double scale) const
    {
        const Measures base;
        Measures m;
        const double u = unit_ * scale;
        m.u = u;
        for (double Measures::* size : {&Measures::col, &Measures::row, &Measures::sub, &Measures::bendIn, &Measures::bendRes, &Measures::bendOut,
                                        &Measures::busInset, &Measures::busStep, &Measures::margin, &Measures::job, &Measures::input, &Measures::resource,
                                        &Measures::bar, &Measures::barSub, &Measures::thick, &Measures::line, &Measures::gap})
            m.*size = base.*size * u;
        // Labels shrink more slowly than the net when the board is full, and
        // not below these sizes in pixels.
        constexpr int smallestLabel = 9, smallestTrackLabel = 10;
        const double text = unit_ * std::sqrt(scale);
        m.font = std::max(smallestLabel, qRound(base.font * text)); m.trackFont = std::max(smallestTrackLabel, qRound(base.trackFont * text));
        m.headerFont = std::max(smallestLabel, qRound(base.headerFont * text));
        return m;
    }
    // Text is fitted by the shared rule for text boxes (text_fit::fit). A
    // label keeps its size and takes one line, or two where it may wrap.
    static text_fit::Fit fitted(const QString& text, int pixels, const QRectF& box, int alignment, int lines)
    {
        return text_fit::fit(text, font(pixels), box, alignment, lines, pixels);
    }
    static constexpr double unbounded = text_fit::unbounded;   // a width larger than any label
    static QSizeF measured(const QString& text, int pixels, double widest = unbounded, int lines = 1)
    {
        const QFontMetricsF metrics(font(pixels));
        // A line is at least as wide as the label's longest word.
        for (const auto& word : text.split(QLatin1Char(' '), Qt::SkipEmptyParts)) widest = std::max(widest, metrics.horizontalAdvance(word) + 1);
        return fitted(text, pixels, QRectF(0, 0, widest, metrics.lineSpacing() * lines + 1), Qt::AlignLeft | Qt::AlignTop, lines).bounds.size();
    }
    static double lineHeight(int pixels) { return QFontMetricsF(font(pixels)).lineSpacing(); }
    // Returns the pixel size of the names after a rule's lamps.
    static int lampNamePixels(const Measures& m) { return std::max(Look::Net::lampNameSmallest, qRound(m.font * Look::Net::lampNameShare)); }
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
    // Returns a line of runs fitted into a box, one line high.
    static text_fit::Fit fittedLine(const std::vector<Run>& runs, double pixels, const QRectF& box, double minimum)
    {
        const Formatted line = formatted(runs);
        return text_fit::fit(line.text, font(pixels), box, Qt::AlignLeft | Qt::AlignVCenter, 1, minimum, 0, line.formats);
    }

    // Places one flow's nodes, routes its arcs and finds a free place for each
    // label. A label without a free place widens the flow at its place,
    // between two layers or two lanes, and the flow is laid out again. Returns
    // the flow's bounding box.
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
            node.textSize = measured(node.label, node.font, node.wraps ? Net::wrapColumns * m.col : unbounded, node.wraps ? 2 : 1);
            node.counter = node.kind == OutputNode;
        }

        // A rule's lamps are in a row to the right of its bar, below its
        // middle. After the last lamp come the names of the conditions read by
        // the lamps, shown in the enlarged flow: below the arc that leaves the
        // rule, as near the lamps' middle as that arc allows, or else above
        // it.
        const double lampRadius = Net::lamp * m.u;
        const int namePixels = lampNamePixels(m);
        const auto lampBox = [&](const Node& rule, int before) {
            const QPointF c(rule.at.x() + m.thick / 2 + lampRadius + Net::lampGap * m.u + before * (2 * lampRadius + Net::lampStep * m.u),
                            rule.at.y() + rule.size - lampRadius * Net::lampDrop);
            return padded(QRectF(c, QSizeF()), lampRadius + Net::lampPad * m.u);
        };
        const auto namesPlaces = [&](const Lamp& last) {
            const Node& rule = nodes_[std::size_t(last.rule)];
            const double w = measured(last.names, namePixels).width() + Net::nameSlack, h = lineHeight(namePixels) + 1, left = last.box.right() + m.u;
            return std::array<QRectF, 2>{QRectF(left, std::max(last.box.center().y() - h / 2, rule.at.y() + m.line), w, h),
                                         QRectF(left, rule.at.y() - m.line - h, w, h)};
        };
        std::map<int, int> namesWidened;   // per lamp holding names: how often its rule's layer widened for them
        std::map<int, int> lampsSpread;    // per rule: how often its lamps spread its track's sub-lanes

        // Layers and lanes, and the room needed by each before labels.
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
            // A rule's row of lamps belongs to the rule, as its bar does.
            if (node.kind == RuleNode)
                if (const auto lampsOf = std::count_if(lamps_.begin(), lamps_.end(), [&](const Lamp& lamp) { return lamp.rule == i; }); lampsOf > 0) {
                    Node probe = node;
                    probe.at = QPointF();
                    r = std::max(r, lampBox(probe, int(lampsOf) - 1).right() + m.gap);
                }
            right[l] = std::max(right[l], r); left[l] = std::max(left[l], lt);
        }
        for (const auto& header : headers_) {
            if (header.flow != f) continue;
            const std::size_t l = std::size_t(header.layer - minLayer);
            headerHalf[l] = std::max(headerHalf[l], measured(header.text, m.headerFont).width() / 2);
        }
        // A track is as tall as its sub-lanes and leaves room between tracks
        // for the line that brings the token of the track's own resource back.
        // Where the names after a rule's lamps need room above the elements
        // below them in the track, the track's sub-lanes are subRoom further
        // apart, and the track's returning line runs returnDrop lower,
        // together with the tracks below it.
        double subRoom = 0, returnDrop = 0, sub = m.sub, extent = 0, basePitch = 0, trackPitch = 0;
        double headerSpace = 0;
        for (const auto& header : headers_) if (header.flow == f) headerSpace = std::max(headerSpace, lineHeight(m.headerFont) + m.gap);
        const double headStep = std::max(m.row * Net::headStepShare, lineHeight(m.font) + 2 * m.gap);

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
        // A track's start: left of its first place and of the buses that come
        // down into it.
        const auto trackStart = [&](int track) {
            double x = std::numeric_limits<double>::infinity();
            for (const int i : flow.nodes) {
                const Node& node = nodes_[std::size_t(i)];
                if (node.head) x = std::min(x, node.at.x() - m.input);
                else if (node.track == track && !node.trackLabel) x = std::min(x, node.at.x() - node.size - (node.kind == RuleNode ? m.bendIn : 0));
            }
            return x - m.gap;
        };

        std::vector<QRectF> obstacles;
        std::vector<const QRectF*> labels;
        std::vector<int> failed, namesFailed;   // nodes whose labels, and lamps whose names, did not find a free place
        std::map<int, std::array<int, 2>> widened;   // per node: passes that widened across layers and lanes
        QRectF box;
        for (int pass = 0; pass < Net::widenPasses; ++pass) {
            sub = m.sub + subRoom;
            extent = flow.subs > 1 ? (flow.subs - 1) * sub / 2 + m.barSub : std::max(m.job, m.bar);
            basePitch = std::max(m.row, 2 * extent + (returns ? Net::returnRoom : Net::trackRoom) * m.u);
            trackPitch = basePitch + returnDrop;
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
                else if (tracks > 0 && lane == tracks - 1) gap = trackPitch / 2 + m.row * Net::lastLaneShare;
                ys[lane + 1] = ys[lane] + gap + extraY[lane];
            }
            bandTop = tracks > 0 ? yAt(0) - extent : yAt(minLane);
            for (const int i : flow.nodes) {
                Node& node = nodes_[std::size_t(i)];
                if (node.head) {
                    const double bars = xAt(node.headLayer);
                    node.at = QPointF(bars - m.busInset - m.busStep * (node.heads - 1 - node.headRank), bandTop - headerSpace - m.gap - headStep / 2);
                } else node.at = QPointF(xAt(node.along), yAt(node.lane) + node.sub * sub);
                node.placed = true;
                const double margin = Net::labelMargin * m.u;
                node.glyph = node.kind == RuleNode ? QRectF(node.at.x() - m.thick / 2 - margin, node.at.y() - node.size - margin, m.thick + 2 * margin, 2 * node.size + 2 * margin)
                                                   : QRectF(node.at - QPointF(node.size + margin, node.size + margin), QSizeF(2 * (node.size + margin), 2 * (node.size + margin)));
            }
            // Lamps beside the rules that read a condition.
            {
                std::map<int, int> before;   // per rule, its lamps placed so far
                for (auto& lamp : lamps_) if (nodes_[std::size_t(lamp.rule)].flow == f) lamp.box = lampBox(nodes_[std::size_t(lamp.rule)], before[lamp.rule]++);
            }
            // An arc that leaves a rule up or down past the names after the
            // lamps of another rule of its track and layer bends after them.
            std::map<int, std::vector<QRectF>> namesBeside;   // per rule, the names of the other rules of its track and layer
            for (const auto& lamp : lamps_) {
                if (lamp.names.isEmpty() || nodes_[std::size_t(lamp.rule)].flow != f) continue;
                const Node& owner = nodes_[std::size_t(lamp.rule)];
                if (owner.track < 0) continue;
                for (const int i : flow.nodes) {
                    const Node& node = nodes_[std::size_t(i)];
                    if (i != lamp.rule && node.kind == RuleNode && node.track == owner.track && node.layer == owner.layer) namesBeside[i].push_back(namesPlaces(lamp).front());
                }
            }
            route(f, m, trackPitch, extent, returnDrop, namesBeside);
            for (auto& header : headers_) {
                if (header.flow != f) continue;
                header.font = m.headerFont;
                const QSizeF size = measured(header.text, m.headerFont);
                const double w = size.width(), h = size.height();
                header.box = QRectF(xAt(header.layer) - w / 2, bandTop - m.gap * Net::headerGapShare - h, w, h);
            }

            // The obstacles to be kept clear by labels.
            obstacles.clear(); labels.clear(); failed.clear(); namesFailed.clear();
            for (const int i : flow.nodes) obstacles.push_back(nodes_[std::size_t(i)].glyph);
            for (const auto& lamp : lamps_) if (nodes_[std::size_t(lamp.rule)].flow == f) obstacles.push_back(lamp.box);
            for (const auto& header : headers_) if (header.flow == f) obstacles.push_back(header.box);
            std::vector<std::pair<QRectF, int>> lines;   // arc pieces, by their arc
            for (std::size_t index = 0; index < arcs_.size(); ++index) {
                const Arc& arc = arcs_[index];
                if (arc.cross || nodes_[std::size_t(arc.rule)].flow != f) continue;
                for (qsizetype k = 1; k < arc.path.size(); ++k) {
                    const QPointF a = arc.path[k - 1], b = arc.path[k];
                    const double pad = m.line;
                    if (std::abs(a.x() - b.x()) < Net::axisTolerance || std::abs(a.y() - b.y()) < Net::axisTolerance) lines.push_back({padded(QRectF(a, b).normalized(), pad), int(index)});
                    else for (double s = 0; s <= 1 + 1e-4; s += 1.0 / std::max(1.0, QLineF(a, b).length() / (Net::sampleStep * m.u)))
                        lines.push_back({QRectF(a + (b - a) * s - QPointF(pad, pad), QSizeF(2 * pad, 2 * pad)), int(index)});
                }
            }
            // An arc that brings a track's own resource back, on the line
            // below the track.
            const auto returning = [&](int arc) { const Node& node = nodes_[std::size_t(arcs_[std::size_t(arc)].place)]; return node.kind == ResourceNode && node.start; };
            // Returns the union of the obstacles covered by a candidate box,
            // or an empty rectangle when the box is free. With `own`, the
            // label already placed there does not count; without `returns`, a
            // track's returning line running across the box does not count
            // either.
            const auto blocking = [&](const QRectF& candidate, int self, const QRectF* own = nullptr, bool returns = true) {
                const QRectF inner = padded(candidate, -m.u), wide = inner.adjusted(-m.gap * Net::wideAlong, -m.gap * Net::wideAcross, m.gap * Net::wideAlong, m.gap * Net::wideAcross);
                QRectF hit;
                for (const int i : flow.nodes) if (i != self && nodes_[std::size_t(i)].glyph.intersects(inner)) hit = hit.united(nodes_[std::size_t(i)].glyph);
                for (std::size_t k = flow.nodes.size(); k < obstacles.size(); ++k) if (obstacles[k].intersects(inner)) hit = hit.united(obstacles[k]);
                for (const auto& [piece, arc] : lines)
                    if (piece.intersects(inner) && (returns || !returning(arc) || piece.width() <= piece.height())) hit = hit.united(piece);
                for (const auto* other : labels) if (other != own && other->intersects(wide)) hit = hit.united(*other);
                return hit;
            };
            const auto clear = [&](const QRectF& candidate, int self) { return blocking(candidate, self).isNull(); };
            // The names after each rule's lamps are placed first, because they
            // have the fewest places to go.
            for (std::size_t k = 0; k < lamps_.size(); ++k) {
                Lamp& lamp = lamps_[k];
                if (lamp.names.isEmpty() || nodes_[std::size_t(lamp.rule)].flow != f) continue;
                const auto places = namesPlaces(lamp);
                lamp.namesBox = QRectF();
                for (const QRectF& place : places) if (clear(place, lamp.rule)) { lamp.namesBox = place; break; }
                if (lamp.namesBox.isNull()) { lamp.namesBox = places.front(); namesFailed.push_back(int(k)); }
                labels.push_back(&lamp.namesBox);
            }
            // Then the labels, in the order set by rank.
            std::vector<int> order;
            for (const int i : flow.nodes) if (nodes_[std::size_t(i)].labelled) order.push_back(i);
            // Labels with few places to go come first, and a job's label comes
            // last, because it can go to any corner of its circle.
            const auto rank = [&](int i) { const Node& node = nodes_[std::size_t(i)]; return int(candidates(node).size()) + (node.kind == JobNode ? Net::jobRank : 0); };
            std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return rank(a) < rank(b); });
            for (const int i : order) {
                Node& node = nodes_[std::size_t(i)];
                const std::vector<Side> sides = candidates(node);
                node.side = NoSide;
                for (const Side side : sides) {
                    node.side = side;
                    const QRectF candidate = labelBox(node, m, true, side == TrackStart ? trackStart(node.track) : 0, sub);
                    if (clear(candidate, i)) break;
                    node.side = NoSide;
                }
                if (node.side == NoSide) { node.side = sides.front(); failed.push_back(i); }
                node.text = labelBox(node, m, true, node.side == TrackStart ? trackStart(node.track) : 0, sub);
                node.words = labelBox(node, m, false, node.side == TrackStart ? trackStart(node.track) : 0, sub);
                labels.push_back(&node.text);
            }
            // Names that did not find a free place below or above their rule's
            // arc make room there. Below the names in their track, the track's
            // returning line runs lower, and a rule of a lower sub-lane moves
            // down with its arcs and lamps as the sub-lanes move further
            // apart, each by as much as the names reach into it. An obstacle
            // met by the names to the right of their start moves right: the
            // gap after the rule's layer widens by as much as the names reach
            // into the obstacle, once for all the rules of that layer. A place
            // between two layers moves by only its share of the widening, so
            // the widening is divided by that share. An obstacle across the
            // names' start does not move this way, and those names are
            // reported.
            bool grew = false;
            std::map<int, double> namesWiden;   // per layer
            double drop = 0, spread = 0;
            for (const int k : namesFailed) {
                const Lamp& lamp = lamps_[std::size_t(k)];
                const Node& rule = nodes_[std::size_t(lamp.rule)];
                if (namesWidened[k] >= Net::namesWidenings) continue;
                const QRectF wanted = lamp.namesBox, inner = padded(wanted, -m.u);
                bool widened = false;
                // The distance in sub-lanes from this rule down to another
                // rule's sub-lane in the same track, or 0.
                const auto lower = [&](int other) {
                    const Node& node = nodes_[std::size_t(other)];
                    return rule.track >= 0 && node.track == rule.track && node.sub > rule.sub ? node.sub - rule.sub : 0.0;
                };
                const auto spreadFor = [&](const QRectF& met, double lanes) { spread = std::max(spread, (inner.bottom() - met.top() + m.u) / lanes); widened = true; };
                for (const auto& [piece, arc] : lines) {
                    if (!piece.intersects(inner) || piece.width() <= piece.height() || piece.top() <= wanted.top()) continue;
                    if (returning(arc)) { drop = std::max(drop, inner.bottom() - piece.top() + m.u); widened = true; }
                    else if (const double lanes = lower(arcs_[std::size_t(arc)].rule); lanes > 0) spreadFor(piece, lanes);
                }
                for (const int i : flow.nodes)
                    if (const double lanes = lower(i); lanes > 0 && nodes_[std::size_t(i)].glyph.intersects(inner)) spreadFor(nodes_[std::size_t(i)].glyph, lanes);
                for (const auto& other : lamps_)
                    if (const double lanes = lower(other.rule); lanes > 0 && other.box.intersects(inner)) spreadFor(other.box, lanes);
                const QRectF hit = blocking(wanted, lamp.rule, &lamp.namesBox, false);
                const int layer = std::clamp(rule.layer - minLayer, 0, layers - 1);
                if (!hit.isNull() && hit.left() > wanted.left() + m.u && layer < layers - 1) {
                    double share = 1;
                    for (const int i : flow.nodes) {
                        const Node& node = nodes_[std::size_t(i)];
                        if (!node.head && node.glyph.intersects(wanted) && node.along > rule.along && node.along < rule.along + 1) share = std::min(share, node.along - rule.along);
                    }
                    namesWiden[layer] = std::max(namesWiden[layer], (wanted.right() - hit.left() + m.gap) / share);
                    widened = true;
                }
                namesWidened[k] += widened;
            }
            // A rule's lamps that reach a rule of a lower sub-lane of their
            // track spread the sub-lanes too.
            for (const auto& lamp : lamps_) {
                const Node& rule = nodes_[std::size_t(lamp.rule)];
                if (rule.flow != f || rule.track < 0 || lampsSpread[lamp.rule] >= Net::namesWidenings) continue;
                double reach = 0;
                for (const int i : flow.nodes) {
                    const Node& node = nodes_[std::size_t(i)];
                    if (node.kind != RuleNode || node.track != rule.track || node.sub <= rule.sub || !node.glyph.intersects(lamp.box)) continue;
                    reach = std::max(reach, (lamp.box.bottom() - node.glyph.top() + m.u) / (node.sub - rule.sub));
                }
                if (reach > 0) { spread = std::max(spread, reach); ++lampsSpread[lamp.rule]; }
            }
            for (const auto& [layer, amount] : namesWiden) { extraX[std::size_t(layer)] += amount; grew = true; }
            if (drop > 0) { returnDrop += drop; grew = true; }
            if (spread > 0) { subRoom += spread; grew = true; }
            if (failed.empty() && !grew) break;
            // Make room where a label did not find a free place, in the
            // direction of the obstacle that covers its first choice: between
            // its layer and the next or the one before, or between its lane
            // and the one above or below. Recheck after a widening, because an
            // arc can take a different path when its endpoints move. Allow a
            // second widening for a small obstruction that remains after the
            // first changes.
            for (const int i : failed) {
                Node& node = nodes_[std::size_t(i)];
                if (node.head) continue;
                const QRectF wanted = node.text, hit = blocking(wanted, i, &node.text);
                if (hit.isNull()) continue;
                const int layer = std::clamp(int(std::floor(node.along)) - minLayer, 0, layers - 1);
                const int lane = int(std::floor(node.lane));
                const QPointF away = hit.center() - node.at;
                // Lines that run past the label up and down are moved apart,
                // an obstacle that lies across the label's whole width is
                // moved away above or below, and otherwise the label moves
                // away from the obstacle.
                const bool sideways = hit.height() >= wanted.height() * Net::coversWhole ? true
                                    : hit.width() >= wanted.width() * Net::coversWhole ? false : std::abs(away.x()) > std::abs(away.y()) * Net::sidewaysBias;
                const bool centred = node.side == AboveSide || node.side == BelowSide;
                auto& [acrossLayers, acrossLanes] = widened[i];
                const bool smallObstruction = hit.width() < wanted.width() / 4;
                const bool canWiden = acrossLayers == 0 || (acrossLayers == 1 && acrossLanes > 0 && smallObstruction);
                const int aboveOrBelow = away.y() < 0 ? lane - 1 : lane;
                const bool canLift = acrossLanes == 0 && aboveOrBelow >= minLane && aboveOrBelow < maxLane;
                if ((sideways || !canLift) && canWiden && layers > 1) {
                    ++acrossLayers; grew = true;
                    if (centred) {
                        // Room on both sides of a label centred on its place.
                        const double amount = std::min(wanted.width(), std::max(m.gap, wanted.width() - (hit.right() - hit.left()) + 2 * m.gap)) / 2 + m.gap;
                        const double over = std::max(std::max(0.0, hit.right() - wanted.left()), std::max(0.0, wanted.right() - hit.left()));
                        const double each = std::min(wanted.width() * Net::widenShare, std::max(amount, over / 2)) + m.gap;
                        constexpr double onLayer = 1e-6;   // a label on a layer widens the gaps on both sides of it
                        const int before = std::clamp(int(std::floor(node.along - onLayer)) - minLayer, 0, layers - 2);
                        const int after = std::clamp(int(std::ceil(node.along + onLayer)) - minLayer - 1, 0, layers - 2);
                        if (layers > 1) { extraX[std::size_t(before)] += each; if (after != before) extraX[std::size_t(after)] += each; }
                    } else {
                        const double amount = std::min(wanted.width(), std::max(m.gap, away.x() > 0 ? wanted.right() - hit.left() : hit.right() - wanted.left())) + m.gap;
                        if (away.x() < 0 && layer > 0) extraX[std::size_t(layer - 1)] += amount;
                        else if (layer < layers - 1) extraX[std::size_t(layer)] += amount;
                    }
                } else if (canLift) {
                    ++acrossLanes; grew = true;
                    const double amount = std::min(wanted.height() * Net::liftShare, std::max(m.gap, away.y() < 0 ? hit.bottom() - wanted.top() : wanted.bottom() - hit.top())) + m.gap;
                    extraY[aboveOrBelow] += amount;
                }
            }
            if (!grew) break;
        }
        flow.failed = int(failed.size());
        flow.unlabelled.clear();
        for (const int i : failed) flow.unlabelled << nodes_[std::size_t(i)].key;
        flow.unnamed.clear();
        for (const int k : namesFailed) flow.unnamed << nodes_[std::size_t(lamps_[std::size_t(k)].rule)].key;
        for (const int i : flow.nodes) {
            const Node& node = nodes_[std::size_t(i)];
            box = box.united(node.glyph);
            if (!node.text.isEmpty()) box = box.united(node.text);
        }
        for (auto& node : nodes_) if (node.flow == f && node.counter) node.count = QPointF(node.words.right() + m.gap, node.words.center().y());
        for (const auto& header : headers_) if (header.flow == f) box = box.united(header.box);
        for (const auto& lamp : lamps_) if (nodes_[std::size_t(lamp.rule)].flow == f) box = box.united(lamp.box).united(lamp.namesBox);
        for (const auto& arc : arcs_) if (!arc.cross && nodes_[std::size_t(arc.rule)].flow == f && arc.path.size() >= 2) box = box.united(arc.path.boundingRect());
        return box.adjusted(-m.margin, -m.margin, m.margin, m.margin);
    }
    // Returns the sides where a label may go, in the order they are tried.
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
    // Routes the arcs of one flow, in the flow's own pixels. namesBeside
    // holds, per rule, the names of the other rules of its track and layer; an
    // arc that leaves the rule up or down bends after them.
    void route(int f, const Measures& m, double trackPitch, double extent, double returnDrop, const std::map<int, std::vector<QRectF>>& namesBeside)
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
            const bool level = std::abs(r.y() - q.y()) < Net::axisTolerance;
            if (place.kind == ResourceNode && place.start) {
                // A track's own resource: its token leaves along the track
                // and comes back on the line below it.
                if (arc.into) path = level ? QPolygonF{q, r} : QPolygonF{q, QPointF(r.x() - m.bendRes, q.y()), QPointF(r.x() - m.bendRes, r.y()), r};
                else {
                    const double under = q.y() + (extent + (trackPitch - returnDrop) / 2) / 2 + m.u + returnDrop;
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
                    double bend = r.x() + m.bendOut;
                    if (const auto beside = namesBeside.find(arc.rule); beside != namesBeside.end())
                        for (const QRectF& names : beside->second)
                            if (names.bottom() > std::min(r.y(), q.y()) && names.top() < std::max(r.y(), q.y())) bend = std::max(bend, names.right() + m.gap);
                    const double dy = std::abs(r.y() - q.y());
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
    // Returns a label's box on one side of its place; a track's label ends at
    // `start`. `sub` is the flow's distance between sub-lanes, when it differs
    // from m.sub.
    QRectF labelBox(const Node& node, const Measures& m, bool withCounter = true, double start = 0, double sub = -1) const
    {
        if (node.side == NoSide || !node.labelled) return {};
        const double w = node.textSize.width() + (node.counter && withCounter ? QFontMetricsF(font(node.font)).horizontalAdvance(QStringLiteral("000")) + m.gap : 0);
        const double h = node.textSize.height();
        const QPointF c = node.at;
        const double reach = node.size + m.gap, corner = node.size * Net::cornerShare + m.gap * Net::cornerGapShare;
        switch (node.side) {
        case LeftSide: return QRectF(c.x() - reach - w, c.y() - h / 2, w, h);
        case RightSide: return QRectF(c.x() + reach, c.y() - h / 2, w, h);
        case UpperRight: return QRectF(c.x() + corner, c.y() - corner - h, w, h);
        case LowerRight: return QRectF(c.x() + corner, c.y() + corner, w, h);
        case UpperLeft: return QRectF(c.x() - corner - w, c.y() - corner - h, w, h);
        case BelowSide: return QRectF(c.x() - w / 2, c.y() + reach, w, h);
        case AboveSide: return QRectF(c.x() - w / 2, c.y() - reach - h, w, h);
        case TrackStart: return QRectF(start - w, c.y() - node.sub * (sub >= 0 ? sub : m.sub) - h / 2, w, h);
        case NoSide: break;
        }
        return {};
    }

    // ------------------------------------------------------------------
    // Lays out the whole board: the top line, the flows packed into the space
    // left of the matrices, and the matrices.

    void layout(const DesMirror& des)
    {
        unit_ = area_.unit;
        build(des);
        for (std::size_t f = 0; f < flows_.size(); ++f) grid(int(f));
        const double W = area_.board.width(), H = area_.board.height(), U = area_.unit;
        using L = Layout;
        headerHeight_ = L::headerHeight * U;
        readingFont_ = L::readingFont * U; headerFont_ = L::headerFont * U;
        const double pad = L::pad * U;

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
        const double contentTop = headerHeight_ + L::contentGap * U, contentBottom = H - pad;
        grid_.cell = std::clamp((contentBottom - contentTop - L::cellRoom * U) / (grid_.rows + L::blockGap * double(blocks_.size() - 1)),
                                L::cellSmallestPixels, L::cellLargest * U);
        grid_.cell = std::min(grid_.cell, std::max(L::cellSmallestPixels, L::rulesWidth * U / std::max(1, nRules)));
        grid_.labels = L::labels * U;
        grid_.left = W - pad - grid_.cell * nRules;
        grid_.vector = grid_.left - grid_.cell * L::vectorOffset;
        double y = contentTop + L::matrixTop * U;
        grid_.top = y;
        for (auto& b : blocks_) { b.top = y; y += (b.rows + L::blockGap) * grid_.cell; }
        const double matrixBottom = y - L::blockGap * grid_.cell;
        grid_.columns.clear();
        for (int r = 0; r < nRules; ++r)
            grid_.columns.push_back(QRectF(grid_.left + r * grid_.cell, grid_.top - halfPixel, grid_.cell, matrixBottom - grid_.top + 2 * halfPixel));

        // The flows, at the largest scale that lets them all fit: the flow of
        // the marked resources first, at the top left and above the
        // performers' docks, and the others where the skyline is lowest.
        const QRectF region(pad, contentTop, matricesLeft() - pad - L::flowsToMatrices * U, contentBottom - contentTop);
        const double dockedBottom = std::min(region.bottom(), area_.dockedBottom - area_.board.top());
        docked_ = -1;
        for (std::size_t f = 0; f < flows_.size(); ++f) {
            flows_[f].docked = std::any_of(flows_[f].nodes.begin(), flows_[f].nodes.end(), [&](int i) { return marked(nodes_[std::size_t(i)]); });
            if (flows_[f].docked && docked_ < 0) docked_ = int(f);
        }
        std::vector<QRectF> local(flows_.size());
        std::vector<QPointF> placed(flows_.size());
        // The flow with performers below it is drawn larger than the rest, as
        // large as its space allows, up to `emphasis` times.
        const double gap = L::packGap * U;
        // Finds by halving the largest scale in smallestScale..largestScale
        // that satisfies `fits`, and returns smallestScale when every scale
        // tried fails.
        const auto largest = [](const auto& fits) {
            double lo = L::smallestScale, hi = L::largestScale;
            if (!fits(lo)) return lo;
            for (int k = 0; k < L::scaleSteps; ++k) { const double mid = (lo + hi) / 2; if (fits(mid)) lo = mid; else hi = mid; }
            return lo;
        };
        double dockedMost = L::largestScale;
        if (docked_ >= 0)
            dockedMost = largest([&](double scale) {
                const QRectF box = geometry(docked_, measures(scale));
                return box.height() <= dockedBottom - region.top() && box.width() <= region.width() * L::dockedWidthShare;
            });
        const auto scaleOf = [&](int f, double scale) { return f == docked_ ? std::min(scale * L::emphasis, dockedMost) : scale; };
        // The first sortedOrders orders sort the boxes largest first: by
        // area, by height, by width.
        const auto sortBySize = [&](std::vector<int>& order, int k) {
            std::stable_sort(order.begin(), order.end(), [&, k](int a, int b) {
                const QRectF& p = local[std::size_t(a)];
                const QRectF& q = local[std::size_t(b)];
                return k == 1 ? p.height() > q.height() : k == 2 ? p.width() > q.width() : p.height() * p.width() > q.height() * q.width();
            });
        };
        // Orders to pack in: largest first by area, by height and by width,
        // then fixed shuffles of the same; the first order that fits wins.
        std::vector<std::vector<int>> orders;
        {
            std::vector<int> base(flows_.size());
            std::iota(base.begin(), base.end(), 0);
            quint32 seed = L::shuffleSeed;
            for (int k = 0; k < L::packOrders; ++k) {
                std::vector<int> order = base;
                if (k >= L::sortedOrders)
                    for (std::size_t i = order.size(); i > 1; --i) { seed = seed * L::shuffleMultiplier + L::shuffleIncrement; std::swap(order[i - 1], order[seed % i]); }
                else sortBySize(order, k);
                orders.push_back(order);
            }
        }
        const auto attempt = [&](double scale) {
            for (std::size_t f = 0; f < flows_.size(); ++f) {
                flows_[f].scale = scaleOf(int(f), scale);
                local[f] = geometry(int(f), measures(flows_[f].scale));
            }
            for (int k = 0; k < int(orders.size()); ++k) {
                // The sorted orders follow the boxes at this scale.
                if (k < L::sortedOrders) sortBySize(orders[std::size_t(k)], k);
                if (pack(local, placed, region, dockedBottom, gap, orders[std::size_t(k)])) return true;
            }
            return false;
        };
        scale_ = largest(attempt);
        attempt(scale_);
        // Of the orders that fit, the one that leaves the large flows highest
        // and the arrangement most compact wins.
        {
            double best = std::numeric_limits<double>::infinity();
            std::vector<QPointF> trial;
            for (int k = 0; k < int(orders.size()); ++k) {
                if (!pack(local, trial, region, dockedBottom, gap, orders[std::size_t(k)])) continue;
                double cost = 0, bottom = 0;
                for (std::size_t f = 0; f < flows_.size(); ++f) {
                    cost += local[f].width() * local[f].height() * (trial[f].y() + local[f].height() / 2);
                    bottom = std::max(bottom, trial[f].y() + local[f].height());
                }
                cost += bottom * region.width() * region.height() * L::compactness;
                if (cost < best) { best = cost; placed = trial; }
            }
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
            for (auto& lamp : lamps_) if (nodes_[std::size_t(lamp.rule)].flow == int(f)) { lamp.box.translate(shift); lamp.namesBox.translate(shift); }
            for (auto& arc : arcs_) if (!arc.cross && nodes_[std::size_t(arc.rule)].flow == int(f)) arc.path.translate(shift);
        }
        // An arc to an input fed by a rule of another flow arches over.
        for (auto& arc : arcs_) {
            if (!arc.cross) continue;
            const Node& rule = nodes_[std::size_t(arc.rule)];
            const Node& place = nodes_[std::size_t(arc.place)];
            const QPointF a = rule.at + QPointF(m.bendOut, 0), b = place.at;
            const double lift = std::max(L::archLeast * U, QLineF(a, b).length() * L::archShare);
            const QPointF c((a.x() + b.x()) / 2, std::min(a.y(), b.y()) - lift);
            QPolygonF path{rule.at};
            for (int k = 0; k <= L::archPoints; ++k) {
                const double s = double(k) / L::archPoints;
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
        equationBaseline_ = headerHeight_ * L::baseline;
        readingLeft_ = pad + L::readingInset * U;
        double right = W - pad;
        const QFontMetricsF counter(font(headerFont_));
        const double lampY = equationBaseline_ - counter.ascent() * L::lampLift;
        stepAt_ = QPointF(right - counter.horizontalAdvance(QLatin1String(L::counterDigits)), lampY);
        right = stepAt_.x() - L::stepGap * U;
        const QString step = settings_.words.step;
        const double stepWidth = QFontMetricsF(font(headerFont_ * Look::Header::smallShare, false)).horizontalAdvance(step) + L::stepWordSlackPixels;
        stepWordBox_ = QRectF(right - stepWidth, 0, stepWidth, headerHeight_);
        right = stepWordBox_.left() - L::wordGap * U;
        // Every condition is a lamp in a row; the conditions that are off or
        // changed a moment ago have their names written beside the row, in a
        // box of their own (drawTopLine), so that many conditions do not crowd
        // the reading out.
        int conditions = 0;
        for (int k = int(nodeOf_[InputNode].size()) - 1; k >= 0; --k) {
            Node& node = nodes_[std::size_t(nodeOf_[InputNode][std::size_t(k)])];
            if (!node.condition) continue;
            node.font = qRound(headerFont_ * L::lampFontShare); node.size = L::lamp * U; node.side = NoSide; node.labelled = false; node.wraps = false;
            node.at = QPointF(right - node.size, lampY);
            node.glyph = padded(QRectF(node.at, QSizeF()), node.size + L::lampPad * U);
            node.text = node.words = QRectF();
            node.placed = true;
            right = node.at.x() - node.size - L::lampGap * U;
            ++conditions;
        }
        conditionNames_ = QRectF();
        if (conditions > 0) {
            conditionNames_ = QRectF(right - W * L::conditionNamesShare, 0, W * L::conditionNamesShare, headerHeight_);
            right = conditionNames_.left() - L::conditionNamesGap * U;
        }
        readingWidth_ = right - readingLeft_ - L::readingGap * U;
        const double e = L::equationPad * U;   // the equation reaches this far left and right of the reading, and stays this far inside the top line
        equation_ = QRectF(readingLeft_ - e, e, readingWidth_ + 2 * e, headerHeight_ - 2 * e);

        // The board's outline: the top line, and the flows' space down to the
        // performers' docks, or to the bottom elsewhere. The cut (cutBox()) is
        // the part left out of the outline at the lower left, below the docked
        // flow.
        outline_ = QPainterPath();
        outline_.setFillRule(Qt::WindingFill);
        cut_ = QRectF();
        const double radius = L::outlineRadius * U, inset = L::outlineInset;
        if (docked_ >= 0) {
            const QRectF docked = flows_[std::size_t(docked_)].box;
            const double split = std::clamp(docked.right() + L::outlineSplitGap * U, pad * 2, W - pad * 2);
            const double upperBottom = dockedBottom + pad * L::dockedPadShare;
            QPainterPath upper, rest;
            upper.addRoundedRect(QRectF(inset, inset, split - inset, upperBottom), radius, radius);
            rest.addRoundedRect(QRectF(split - radius * 2, inset, W - split + radius * 2 - 2 * inset, H - 2 * inset), radius, radius);
            outline_ = upper.united(rest);
            if (upperBottom < H) cut_ = QRectF(0, upperBottom, split - radius * 2, H - upperBottom);
        } else outline_.addRoundedRect(QRectF(inset, inset, W - 2 * inset, H - 2 * inset), radius, radius);
        outline_ = outline_.simplified();

        // The lens: each flow lifted out of the map so that its labels reach
        // lensLabel pixels, as far as the space left of the matrices allows,
        // centred on the flow's place on the map and kept inside that space.
        {
            const QRectF space(pad, contentTop, grid_.vector - grid_.labels - L::lensToMatrices * U - pad, contentBottom - contentTop);
            lenses_.assign(flows_.size(), Lens());
            for (std::size_t f = 0; f < flows_.size(); ++f) {
                const QRectF box = flows_[f].box;
                const double label = measures(flows_[f].scale).font;
                // The lens may reach over the docks; the performers there
                // are drawn in front of the board.
                // Fit the whole flow, including its label margins. A larger
                // zoom would crop labels at the edges of the lens.
                double zoom = std::min({L::lensLabel * U / std::max(1.0, label), space.width() / std::max(1.0, box.width()),
                                        space.height() / std::max(1.0, box.height()), L::lensZoomLargest});
                QRectF rect(QPointF(), box.size() * zoom);
                rect.moveCenter(box.center());
                rect = keptInside(rect, space);
                // An enlarged flow stays inside the board's outline and out of
                // the cut: it rises above the cut as far as the space allows,
                // then moves right of it, and when neither clears it, it is
                // drawn smaller above it.
                if (!cut_.isEmpty() && rect.intersects(cut_)) {
                    const double above = cut_.top() - L::lensKeepGap * U;
                    rect.moveBottom(std::max(space.top() + rect.height(), above));
                    if (rect.intersects(cut_)) {
                        QRectF beside = rect;
                        beside.moveLeft(std::max(rect.left(), cut_.right() + L::lensKeepGap * U));
                        if (beside.right() <= space.right() + halfPixel) rect = beside;
                    }
                    if (rect.intersects(cut_) && above > space.top() + 1) {
                        const double scale = std::min(1.0, (above - space.top()) / std::max(1.0, rect.height()));
                        zoom *= scale;
                        const QPointF centre = rect.center();
                        rect = QRectF(QPointF(), rect.size() * scale);
                        rect.moveCenter(centre);
                        rect.moveBottom(above);
                        rect.moveLeft(keptInside(rect, space).left());
                    }
                }
                lenses_[f].rect = rect; lenses_[f].zoom = zoom;
            }
            planTour(des);
        }
        // Records where label boxes cover each other or a place; a rule's
        // lamps and the names after them count as its labels ("conditions").
        overlaps_.clear();
        struct Box { QString name; int owner; QRectF box; bool label; };   // owner: the node, or -1
        std::vector<Box> boxes;
        for (std::size_t i = 0; i < nodes_.size(); ++i) {
            const Node& node = nodes_[i];
            if (!node.text.isEmpty()) boxes.push_back({node.key + QStringLiteral(" label"), int(i), node.text, true});
            if (node.placed) boxes.push_back({node.key, int(i), node.glyph.adjusted(2 * m.u, 2 * m.u, -2 * m.u, -2 * m.u), false});
        }
        for (const auto& lamp : lamps_) {
            const QString name = nodes_[std::size_t(lamp.rule)].key + QStringLiteral(" conditions");
            boxes.push_back({name, lamp.rule, lamp.box, true});
            if (!lamp.names.isEmpty()) boxes.push_back({name, lamp.rule, lamp.namesBox, true});
        }
        for (const auto& header : headers_) boxes.push_back({header.text + QStringLiteral(" header"), -1, header.box, true});
        for (std::size_t a = 0; a < boxes.size(); ++a)
            for (std::size_t b = a + 1; b < boxes.size(); ++b) {
                if ((!boxes[a].label && !boxes[b].label) || (boxes[a].owner >= 0 && boxes[a].owner == boxes[b].owner)) continue;
                if (boxes[a].box.intersects(boxes[b].box)) overlaps_ << boxes[a].name + QStringLiteral(" / ") + boxes[b].name;
            }
        for (std::size_t f = 0; f < flows_.size(); ++f)
            for (std::size_t g = f + 1; g < flows_.size(); ++g)
                if (flows_[f].box.adjusted(m.margin, m.margin, -m.margin, -m.margin).intersects(flows_[g].box.adjusted(m.margin, m.margin, -m.margin, -m.margin)))
                    overlaps_ << QStringLiteral("flow %1 / flow %2").arg(f).arg(g);
        for (std::size_t f = 0; f < flows_.size(); ++f)
            if (flows_[f].box.right() > matricesLeft()) overlaps_ << QStringLiteral("flow %1 / matrices").arg(f);
        for (const auto& node : nodes_) if (!node.placed) overlaps_ << node.key + QStringLiteral(" unplaced");
        for (const auto& flow : flows_) for (const auto& key : flow.unlabelled) overlaps_ << key + QStringLiteral(" label without a free place");
        for (const auto& flow : flows_) for (const auto& key : flow.unnamed) overlaps_ << key + QStringLiteral(" conditions without a free place");
    }

    // Packs the flows' boxes into the region: the docked flow at the top left,
    // and the rest largest first, each where it comes to lie highest. The
    // docked flow's columns end at dockedBottom; elsewhere the boxes end at
    // the region's bottom.
    static constexpr double packTolerance = .01;   // two edges closer than this many pixels count as equal when packing
    bool pack(const std::vector<QRectF>& boxes, std::vector<QPointF>& at, const QRectF& region, double dockedBottom, double gap, std::vector<int> order) const
    {
        struct Segment { double x0, x1, y; };
        std::vector<Segment> skyline{{region.left(), region.right(), region.top()}};
        double dockedRight = region.left();
        const auto heightOver = [&](double x0, double x1) {
            double y = region.top();
            for (const auto& s : skyline) if (s.x0 < x1 - packTolerance && x0 < s.x1 - packTolerance) y = std::max(y, s.y);
            return y;
        };
        // The performers are below the docked flow, so a box that reaches into
        // the docked flow's span ends where the docked flow has to end.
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
            double bestY = std::numeric_limits<double>::infinity(), bestX = 0;
            std::vector<double> starts;
            for (const auto& s : skyline) { starts.push_back(s.x0); starts.push_back(s.x1 - w); }
            for (const double x : starts) {
                if (x < region.left() - packTolerance || x + w > region.right() + packTolerance) continue;
                const double y = heightOver(x, x + w);
                if (y + h > bottomOver(x, x + w) + packTolerance) continue;
                if (y < bestY - packTolerance || (std::abs(y - bestY) < packTolerance && x < bestX)) { bestY = y; bestX = x; }
            }
            if (!std::isfinite(bestY)) return false;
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
        const double U = area_.unit;
        if (!lit) {
            using G = Look::Ground;
            p.setPen(Qt::NoPen); p.setBrush(Ink::mapGround());
            p.drawPath(outline_);
            // Each flow on a faintly lighter ground.
            for (const auto& flow : flows_) {
                p.setBrush(Ink::flowTint());
                p.drawRoundedRect(padded(flow.box, -m.margin * G::flowInset), flowCorner * U, flowCorner * U);
            }
            p.setPen(QPen(Ink::headerRule(), 1));
            p.drawLine(QPointF(G::headerRuleInset * U, headerHeight_), QPointF(area_.board.width() - G::headerRuleInset * U, headerHeight_));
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
                    using X = Look::Matrix;
                    QColor ink = one ? colour : Ink::zeroCell();
                    if (one) ink.setAlphaF(lit ? 1.0 : block.matrix ? X::unlitOne : X::unlitVector);
                    if (!block.matrix) ink = lit ? Ink::digits() : Ink::vectorCell();
                    p.setBrush(ink);
                    const double inset = one ? X::oneInset : X::zeroInset;
                    p.drawRect(QRectF(grid_.left + (r + inset) * grid_.cell, block.top + (j + inset) * grid_.cell, grid_.cell * (1 - 2 * inset), grid_.cell * (1 - 2 * inset)));
                }
            }
        }
        if (!lit) {
            // Each block's name, and the frame of the vector column beside it.
            using K = Look::BlockLabel;
            const QFont big = font(K::pixels * U, false), small = font(K::subPixels * U, false);
            for (const auto& block : blocks_) {
                if (block.rows <= 0) continue;
                const QPointF at = blockNameAt(block);
                p.setPen(Ink::quiet());
                p.setFont(big); p.drawText(at, block.name);
                if (!block.sub.isEmpty()) { p.setFont(small); p.drawText(at + QPointF(QFontMetricsF(big).horizontalAdvance(block.name) + U, K::subDrop * U), block.sub); }
                p.setPen(QPen(Ink::vectorFrame(), 1)); p.setBrush(Qt::NoBrush);
                p.drawRect(QRectF(grid_.vector - halfPixel, block.top - halfPixel, grid_.cell * Look::Cell::width + 2 * halfPixel, block.rows * grid_.cell + 2 * halfPixel));
                p.setPen(Qt::NoPen);
            }
            // The top line's fixed word beside the step counter.
            p.setPen(Ink::quiet());
            const double stepPixels = headerFont_ * Look::Header::smallShare;
            text_fit::draw(p, text_fit::fit(settings_.words.step, font(stepPixels, false), stepWordBox_, Qt::AlignRight | Qt::AlignVCenter, 1, stepPixels));
        } else {
            // The rule base, shown on the top line while it is not writing out
            // a rule or a refusal.
            terms_.clear();
            const std::vector<Run> runs = equation(des);
            const text_fit::Fit line = fittedLine(runs, readingFont_, readingBox(), Look::Header::smallestText * U);
            const auto laid = text_fit::layout(line);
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
            const auto refers = termBlocks();
            for (std::size_t k = 0; k < terms_.size() && k < refers.size(); ++k) { terms_[k].block = refers[k].first; terms_[k].kind = refers[k].second; }
            // A term left out of the equation, because the model lacks
            // dispatched places or fed inputs, gets a span of 0 and is removed
            // from the line.
            terms_.erase(std::remove_if(terms_.begin(), terms_.end(), [](const Term& term) { return term.to <= 0; }), terms_.end());
            laid->draw(&p, QPointF());
            equationFits_ = line.fits && !line.shortened;
            equationUnder_ = line.bounds.bottom();
        }
    }
    // Paints the net: its arcs, places, rules, lamps and column headers, of
    // every flow or of one (`only`), unlit or lit, in board pixels.
    void paintNet(QPainter& p, const DesMirror& des, bool lit, int only) const
    {
        (void)des;
        using N = Look::Net;
        // In the lens the unlit net is brighter, because the lens is what the
        // crowd watches.
        const double unlit = only >= 0 ? N::unlitInLens : N::unlit;
        const double U = area_.unit;
        const QColor quiet = only >= 0 ? Ink::quietInLens() : Ink::quiet();
        // Arcs.
        p.setBrush(Qt::NoBrush);
        for (const auto& arc : arcs_) {
            if (arc.path.size() < 2) continue;
            const int from = nodes_[std::size_t(arc.rule)].flow, to = nodes_[std::size_t(arc.place)].flow;
            if (only >= 0 && from != only && to != only) continue;
            const Measures m = measuresOf(nodes_[std::size_t(arc.rule)].flow);
            QColor ink = nodes_[std::size_t(arc.rule)].colour;
            ink.setAlphaF(lit ? N::arcLit : arc.cross ? N::arcCross : unlit * N::arcUnlitShare);
            QPen line(ink, (lit ? N::arcLitWidth : 1.0) * m.line, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
            if (arc.cross || nodes_[std::size_t(arc.rule)].outOfForce) { line.setStyle(Qt::DashLine); line.setDashPattern({N::dash, N::dashGap}); }
            p.setPen(line);
            // An arc between flows that are far apart, and every arc between
            // flows in the lens, is drawn only where it leaves and where it
            // arrives; a firing draws it whole.
            const double length = arc.reach.empty() ? 0 : arc.reach.back(), stub = N::stub * U;
            if (arc.cross && (length > N::stubsFrom * stub || only >= 0)) {
                p.drawPolyline(partial(arc, 0, stub / length)); p.drawPolyline(partial(arc, 1 - stub / length, 1));
                for (const double at : {stub / length, 1 - stub / length}) {
                    p.setPen(Qt::NoPen); p.setBrush(ink); p.drawEllipse(pointAt(arc, at), N::stubDot * m.u, N::stubDot * m.u); p.setBrush(Qt::NoBrush);
                }
            } else p.drawPolyline(arc.path);
            // Arrowheads where an arc reaches a place marked by its rule.
            if (!arc.into) {
                const Node& target = nodes_[std::size_t(arc.place)];
                const QPointF tip = arc.path.last(), before = arc.path[arc.path.size() - 2];
                const QLineF back(tip, before);
                if (back.length() < 1) continue;
                const QPointF dir = (before - tip) / back.length();
                const QPointF end = tip + dir * (target.size + N::arrowGap * m.u);
                const QPointF side(-dir.y(), dir.x());
                const double s = N::arrow * m.u;
                p.setPen(Qt::NoPen); p.setBrush(ink);
                p.drawPolygon(QPolygonF{end, end + dir * s * N::arrowLength + side * s * N::arrowWidth, end + dir * s * N::arrowLength - side * s * N::arrowWidth});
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
                if (lit) for (const auto& [width, alpha] : {std::pair{N::haloWide, N::haloWideAlpha}, std::pair{N::haloNarrow, N::haloNarrowAlpha}}) {
                    p.setPen(stroke(node.colour, alpha, width * m.u)); shape();
                }
                p.setPen(QPen(ink, (lit ? N::edgeLit : N::edgeUnlit) * m.u, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin)); p.setBrush(Ink::paper()); shape();
            };
            const auto token = [&](double radius) {
                if (!lit) return;
                p.setPen(Qt::NoPen); p.setBrush(Ink::light()); p.drawEllipse(c, radius, radius);
            };
            switch (node.kind) {
            case JobNode: outlined([&] { p.drawEllipse(c, s, s); }); token(s * N::jobToken); break;
            case ResourceNode:
                outlined([&] { p.drawPolygon(QPolygonF{QPointF(c.x(), c.y() - s), QPointF(c.x() + s, c.y()), QPointF(c.x(), c.y() + s), QPointF(c.x() - s, c.y())}); });
                token(s * N::resourceToken); break;
            case InputNode:
                if (node.condition) {
                    // A condition is a lamp.
                    p.setPen(QPen(lit ? Ink::lampEdge() : Ink::lampEdgeUnlit(), N::lampPen * U)); p.setBrush(lit ? Ink::conditionOn() : Ink::paper());
                    p.drawEllipse(c, s, s);
                    if (lit) {
                        QColor halo = Ink::conditionOn(); halo.setAlpha(N::lampHaloAlpha);
                        p.setPen(QPen(halo, N::lampHalo * U)); p.setBrush(Qt::NoBrush); p.drawEllipse(c, s + N::lampHaloGap * U, s + N::lampHaloGap * U);
                    }
                } else { outlined([&] { p.drawEllipse(c, s, s); }); token(s * N::inputToken); }
                break;
            case OutputNode: {
                const double back = s * N::outputReach;
                outlined([&] { p.drawPolyline(QPolygonF{QPointF(c.x() - back, c.y() - s), QPointF(c.x() + back, c.y()), QPointF(c.x() - back, c.y() + s)}); });
                break;
            }
            case RuleNode: {
                const QRectF bar(c.x() - m.thick / 2, c.y() - s, m.thick, 2 * s);
                if (lit) {
                    p.setPen(Qt::NoPen); p.setBrush(withAlpha(node.colour, N::barHaloAlpha));
                    p.drawRoundedRect(padded(bar, N::barHaloPad * m.u), N::barHaloCorner * m.u, N::barHaloCorner * m.u);
                }
                if (node.outOfForce && !lit) { p.setPen(QPen(ink, N::barDashPen * m.u, Qt::DashLine)); p.setBrush(Qt::NoBrush); }
                else { p.setPen(Qt::NoPen); p.setBrush(lit ? Ink::light() : ink); }
                p.drawRoundedRect(bar, N::barCorner * m.u, N::barCorner * m.u);
                break;
            }
            }
            if (node.text.isEmpty()) continue;
            p.setPen(lit ? node.colour.lighter(Ink::lighterLabel) : node.start || node.trackLabel || node.condition ? ink : quiet);
            const bool toRight = node.side == LeftSide || node.side == TrackStart || node.side == UpperLeft;
            const int alignment = (toRight ? Qt::AlignRight : node.side == AboveSide || node.side == BelowSide ? Qt::AlignHCenter : Qt::AlignLeft) | Qt::AlignTop;
            text_fit::draw(p, fitted(node.label, node.font, node.words.adjusted(-1, 0, 1, 1), alignment, node.wraps ? 2 : 1));
        }
        // Lamps at the rules that read a condition.
        for (const auto& lamp : lamps_) {
            if (only >= 0 && nodes_[std::size_t(lamp.rule)].flow != only) continue;
            const Measures m = measuresOf(nodes_[std::size_t(lamp.rule)].flow);
            const QPointF c = lamp.box.center();
            const double r = lamp.box.width() / 2 - N::ruleLampInset * m.u;
            p.setPen(QPen(lit ? Ink::lampEdge() : Ink::conditionEdgeUnlit(), N::ruleLampPen * m.u)); p.setBrush(lit ? Ink::conditionOn() : Ink::paper());
            p.drawEllipse(c, r, r);
            // In an enlarged flow, a rule's lamps are followed by the names of
            // the conditions read by the lamps, in the order of the lamps, in
            // the box reserved for them by the layout.
            if (only < 0 || lamp.names.isEmpty()) continue;
            p.setPen(lit ? Ink::lampEdge() : Ink::counterUnlit());
            text_fit::draw(p, fitted(lamp.names, lampNamePixels(m), lamp.namesBox, Qt::AlignLeft | Qt::AlignTop, 1));
        }
        // Column headers.
        for (const auto& header : headers_) {
            if (only >= 0 && header.flow != only) continue;
            p.setPen(lit ? Ink::digits() : quiet);
            text_fit::draw(p, fitted(header.text, header.font, header.box.adjusted(-1, 0, 1, 1), Qt::AlignHCenter | Qt::AlignTop, 1));
        }

    }
    // Paints one flow's images for the lens, at its zoom, on a worker thread.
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
                const double corner = Look::Lens::corner * area_.unit / lens.zoom * Look::Ground::lensCornerScale;
                p.setPen(Qt::NoPen); p.setBrush(Ink::lensGround());
                p.drawRoundedRect(box, corner, corner);
            }
            paintNet(p, des, lit, f);
        }
        lens.built = true;
        lens.buildMs = milliseconds(clock);
    }
    // The terms of the rule base, in the order of the top line; the tour
    // lights each term up with its block of the matrices (termBlocks).
    enum EquationTerm : int { TermFv, TermFr, TermFu, TermFd, TermSv, TermSr, TermSu, TermSy, TermCount };
    std::array<std::pair<int, Kind>, TermCount> termBlocks() const
    {
        return {{{grid_.vc, JobNode}, {grid_.rc, ResourceNode}, {grid_.u, InputNode}, {grid_.ud, RuleNode},
                 {grid_.vs, JobNode}, {grid_.rs, ResourceNode}, {grid_.us, InputNode}, {grid_.y, OutputNode}}};
    }
    // Returns the rule base as runs of text; each run of a term holds the
    // term's number for the tour.
    std::vector<Run> equation(const DesMirror& des) const
    {
        const QColor ink = Ink::words(), sign = Ink::sign();
        const QString bar = QString(QChar(0x0304));
        std::vector<Run> runs{{QStringLiteral("x") + bar + QStringLiteral(" = "), ink}};
        const auto term = [&](const QString& matrix, const QString& sub, const QString& vector, const QString& vectorSub, int number) {
            runs.push_back({matrix, ink, false, number}); runs.push_back({sub, ink, true, number});
            runs.push_back({QStringLiteral(" ⊗ "), sign, false, number});
            runs.push_back({vector, ink, false, number}); if (!vectorSub.isEmpty()) runs.push_back({vectorSub, ink, true, number});
        };
        term(QStringLiteral("F"), QStringLiteral("v"), QStringLiteral("v") + bar, QStringLiteral("c"), TermFv);
        runs.push_back({QStringLiteral(" ⊕ "), sign});
        term(QStringLiteral("F"), QStringLiteral("r"), QStringLiteral("r") + bar, QStringLiteral("c"), TermFr);
        runs.push_back({QStringLiteral(" ⊕ "), sign});
        term(QStringLiteral("F"), QStringLiteral("u"), QStringLiteral("u") + bar, QString(), TermFu);
        if (des.fd().columns > 0) { runs.push_back({QStringLiteral(" ⊕ "), sign}); term(QStringLiteral("F"), QStringLiteral("D"), QStringLiteral("u") + bar, QStringLiteral("D"), TermFd); }
        const auto output = [&](const QString& name, const QString& sub, const QString& matrixSub, int number) {
            runs.push_back({QStringLiteral("    ") + name, ink, false, number}); if (!sub.isEmpty()) runs.push_back({sub, ink, true, number});
            runs.push_back({QStringLiteral(" = S"), ink, false, number}); runs.push_back({matrixSub, ink, true, number});
            runs.push_back({QStringLiteral(" ⊗ "), sign, false, number}); runs.push_back({QStringLiteral("x"), ink, false, number});
        };
        output(QStringLiteral("v"), QStringLiteral("s"), QStringLiteral("v"), TermSv);
        output(QStringLiteral("r"), QStringLiteral("s"), QStringLiteral("r"), TermSr);
        bool feeds = false;
        for (const auto& rule : des.rules()) feeds = feeds || !rule.feedInputs.empty();
        if (feeds) output(QStringLiteral("u"), QStringLiteral("s"), QStringLiteral("u"), TermSu);
        output(QStringLiteral("y"), QString(), QStringLiteral("y"), TermSy);
        return runs;
    }
    // ------------------------------------------------------------------
    // The marking, read every frame.

    void readState(const DesMirror& des, qint64 now, double t, double beat)
    {
        using V = Look::Level;
        const auto age = [now](qint64 stamp) { return seconds(now - stamp); };
        // The places marked by the rule in focus light up when its dots arrive
        // there, and the lens delays that arrival by the rule's lead
        // (shownSince).
        std::vector<char> held(nodes_.size(), 0);
        double lead = 0;
        if (focus_.kind == FiredFocus && focus_.rule >= 0 && std::size_t(focus_.rule) < nodeOf_[RuleNode].size()) {
            lead = seconds(shownStart(focus_, now) - focus_.start);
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
                // A job in progress glows once its dot has arrived, and a
                // finished job not yet taken by its next rule blinks. When a
                // job started by the rule in focus ended before the board
                // shows its dot arriving, the job glows from that arrival for
                // as long as it ran.
                const double glow = V::jobLow + (1 - V::jobLow) * std::sin(t * Pulse::jobLit + double(i));
                const double since = shown(i, job.lastStarted) - arrives;
                if (!job.active.empty()) level = scene::Ease::inOut(since / lightRise) * glow;
                else if (held[i] && job.lastStarted != DesMirror::never && job.lastCompleted >= job.lastStarted
                         && since >= 0 && since < seconds(job.lastCompleted - job.lastStarted))
                    level = scene::Ease::inOut(since / lightRise) * glow;
                else if (!job.done.empty()) level = V::doneLow + V::doneSwing * wave(t * Pulse::done);
                break;
            }
            case ResourceNode: {
                const auto& resource = des.resources()[std::size_t(node.index)];
                if (resource.up && resource.idle > 0) level = V::lit * scene::Ease::inOut((shown(i, resource.lastReleased) - arrives) / lightRise);
                break;
            }
            case InputNode: {
                const auto& input = des.inputs()[std::size_t(node.index)];
                if (input.condition()) level = input.on ? V::lit : 0;
                else if (!input.waiting.empty()) level = V::waitingLow + V::waitingSwing * wave(t * Pulse::inputWaiting);
                else level = 1 - scene::Ease::steady(seconds(now - input.lastPosted) / postedSeconds);
                break;
            }
            case OutputNode: {
                const double since = shown(i, des.outputs()[std::size_t(node.index)].lastEmitted) - arrives;
                level = since < 0 ? 0 : 1 - scene::Ease::steady(since / emittedSeconds);
                break;
            }
            case RuleNode: level = flash(age(des.rules()[std::size_t(node.index)].lastFired)); break;
            }
                levels_[i] = std::clamp(level, 0.0, 1.0) * (V::beatLow + (1 - V::beatLow) * beat);
        }
        // The job whose part holds each resource.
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
        // A rule waits when one of its events is present and another element
        // needed by the rule is missing.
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
    // Returns the seconds since the controller's newest logged event.
    static double quietSince(const DesMirror& des, qint64 now)
    {
        return des.events().empty() ? std::numeric_limits<double>::infinity() : seconds(now - des.events().back().at);
    }

    // Rules that fire in one step are read out one at a time on the top line
    // (schedule); status lists the sentence of each rule that fired within
    // readingSeconds.
    void noteRecentReadings(const DesMirror& des, qint64 now)
    {
        const auto& events = des.events();
        recent_.erase(std::remove_if(recent_.begin(), recent_.end(), [&](const Recent& entry) { return seconds(now - entry.at) > readingSeconds; }), recent_.end());
        for (auto event = events.rbegin(); event != events.rend(); ++event) {
            if (seconds(now - event->at) > readingSeconds) break;
            if (event->kind != DesEvent::Fired) continue;
            if (std::any_of(recent_.begin(), recent_.end(), [&](const Recent& entry) { return entry.sequence == event->sequence; })) continue;
            if (const int r = ruleIndex_.value(event->key, -1); r >= 0) recent_.push_back({event->sequence, event->at, event->key, sentenceOf(des, r).text});
        }
    }

    // Returns a rule as a sentence, in the order of the rule's text: its row
    // of F joined by ⊗, with the dispatcher's grant where the rule competes
    // with another, an arrow, and its column of S: the started jobs, the fed
    // inputs and the produced outputs, then the freed resources. Every name on
    // either side of the rule is written out, whatever kind of place it is.
    Reading sentenceOf(const DesMirror& des, int index) const
    {
        Reading reading;
        const QColor ink = Ink::words(), faint = Ink::faint();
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
        if (!freed.isEmpty()) follows << settings_.words.frees + QStringLiteral(": ") + freed.join(QStringLiteral(", "));
        reading.runs.push_back({QStringLiteral("   →   "), colour});
        reading.runs.push_back({follows.join(QStringLiteral(", ")), colour.lighter(Ink::lighterArc)});
        for (const auto& run : reading.runs) reading.text += run.text;
        return reading;
    }

    // ------------------------------------------------------------------
    // Text from the board's own images, at whole device pixels.

    // The reading's sentence as an image of the top line's box, fitted by the
    // shared text rule at device pixels; split is the place of its arrow, as a
    // fraction of the image's width.
    Patch sentence(const Reading& reading, double ratio)
    {
        const QString id = QStringLiteral("s\x1f") + reading.key + QLatin1Char('\x1f') + reading.text + QLatin1Char('\x1f') + QString::number(ratio);
        if (const Patch* found = cachedPatch(id)) return *found;
        const QRectF box = readingBox();
        const QRectF device(0, 0, box.width() * ratio, box.height() * ratio);
        const text_fit::Fit line = fittedLine(reading.runs, readingFont_ * ratio, device, Look::Header::smallestText * area_.unit * ratio);
        const auto laid = text_fit::layout(line);
        const double right = std::min(device.width(), line.bounds.right() + Look::Text::sentenceSlack);
        QImage image(QSize(std::max(1, int(std::ceil(right))), std::max(1, int(std::ceil(device.height())))), QImage::Format_ARGB32_Premultiplied);
        image.fill(Qt::transparent);
        { QPainter p(&image); p.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing); laid->draw(&p, QPointF()); }
        double split = 1;
        const qsizetype arrow = line.text.indexOf(QChar(0x2192));
        if (arrow > 0 && laid->lineAt(0).isValid()) split = std::clamp(laid->lineAt(0).cursorToX(int(arrow)) / std::max(1.0, right), 0.0, 1.0);
        readingFits_ = line.fits && !line.shortened;
        return patches_.insert(id, Patch{image, QSizeF(image.width() / ratio, image.height() / ratio), split, 0}).value();
    }
    // The board keeps at most this many images of text; a full cache is
    // emptied and fills again.
    static constexpr int patchCacheSize = 96;
    const Patch* cachedPatch(const QString& id)
    {
        if (const auto found = patches_.constFind(id); found != patches_.constEnd()) return &found.value();
        if (patches_.size() >= patchCacheSize) patches_.clear();
        return nullptr;
    }
    static QString patchId(const QString& kind, const QString& text, const QColor& colour, int size)
    {
        return kind + QLatin1Char('\x1f') + text + QLatin1Char('\x1f') + QString::number(colour.rgba(), 16) + QLatin1Char('\x1f') + QString::number(size);
    }
    Patch patchOf(const QString& text, double pixels, const QColor& colour, double ratio)
    {
        using X = Look::Text;
        const int size = std::max(smallestFont, qRound(pixels * ratio));
        const QString id = patchId(QStringLiteral("t"), text, colour, size);
        if (const Patch* found = cachedPatch(id)) return *found;
        const QFontMetricsF metrics(font(size));
        const text_fit::Fit line = fitted(text, size, QRectF(X::margin, X::margin, metrics.horizontalAdvance(text) + X::margin, metrics.lineSpacing() + 1),
                                            Qt::AlignLeft | Qt::AlignTop, 1);
        QImage image(QSize(int(std::ceil(line.bounds.right())) + X::margin, int(std::ceil(line.bounds.bottom())) + X::margin), QImage::Format_ARGB32_Premultiplied);
        image.fill(Qt::transparent);
        { QPainter p(&image); p.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing); p.setPen(colour); text_fit::draw(p, line); }
        return patches_.insert(id, {image, QSizeF(image.width() / ratio, image.height() / ratio), 1, (X::margin + metrics.ascent()) / ratio}).value();
    }
    // Returns an image of text that is legible over any background: the text
    // is drawn in a dark colour at eight offsets around its place, then in its
    // colour on top.
    Patch shadowed(const QString& text, double pixels, const QColor& colour, double ratio)
    {
        using X = Look::Text;
        const int size = std::max(smallestFont, qRound(pixels * ratio));
        const QString id = patchId(QStringLiteral("o"), text, colour, size);
        if (const Patch* found = cachedPatch(id)) return *found;
        const QFontMetricsF metrics(font(size));
        const double pad = std::max(X::outlineLeast, size * X::outlineShare);
        const text_fit::Fit line = fitted(text, size, QRectF(pad + 1, pad + 1, metrics.horizontalAdvance(text) + X::margin, metrics.lineSpacing() + 1),
                                            Qt::AlignLeft | Qt::AlignTop, 1);
        QImage image(QSize(int(std::ceil(line.bounds.right() + pad)) + X::margin, int(std::ceil(line.bounds.bottom() + pad)) + X::margin), QImage::Format_ARGB32_Premultiplied);
        image.fill(Qt::transparent);
        {
            QPainter p(&image);
            p.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing);
            p.setPen(Ink::outline());
            for (int k = 0; k < X::outlineCopies; ++k) {
                const double angle = k * 2 * std::numbers::pi / X::outlineCopies;
                p.save(); p.translate(std::cos(angle) * pad, std::sin(angle) * pad); text_fit::draw(p, line); p.restore();
            }
            p.setPen(colour);
            text_fit::draw(p, line);
        }
        return patches_.insert(id, {image, QSizeF(image.width() / ratio, image.height() / ratio), 1, (pad + 1 + metrics.ascent()) / ratio}).value();
    }
    // Draws a counter from one image per digit, because its value changes all
    // evening.
    void number(QPainter& p, QPointF at, qint64 value, double pixels, double ratio, bool centred, const QColor& ink)
    {
        const QString digits = QString::number(std::max<qint64>(0, value));
        double total = 0;
        // A digit's image has Text::margin device pixels on each side, and
        // neighbouring digits overlap by those margins.
        const double overlap = 2 * Look::Text::margin / ratio;
        for (const QChar digit : digits) total += patchOf(QString(digit), pixels, ink, ratio).size.width() - overlap;
        double x = centred ? at.x() - total / 2 : at.x();
        for (const QChar digit : digits) {
            const Patch glyph = patchOf(QString(digit), pixels, ink, ratio);
            p.drawImage(QRectF(QPointF(x - Look::Text::margin / ratio, at.y() - glyph.size.height() / 2), glyph.size), glyph.image);
            x += glyph.size.width() - overlap;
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

    Settings settings_;
    Area area_;
    std::vector<Node> nodes_;
    std::array<std::vector<int>, kindCount> nodeOf_;
    QHash<QString, int> nodeOfKey_;   // an element's node by its key
    QHash<QString, int> ruleIndex_;   // a rule's index in the model by its key
    Focus focus_;
    std::vector<Lens> lenses_;        // one per flow, painted when the flow first gets the focus
    std::vector<TourStep> tour_;
    double lensBuildMs_ = 0;
    int lensBuilds_ = 0, focusChanges_ = 0;
    std::shared_ptr<Work> work_ = std::make_shared<Work>();
    int lensFlow_ = -1;                // the flow shown in the lens; the lens may still be closing on it after the focus moved on
    double lensLevel_ = 0;             // how far the lens is open, 0 to 1, before easing (easeLens)
    qint64 lensOpenedAt_ = 0;          // when the lens last finished opening, on the engine's clock
    std::chrono::steady_clock::time_point lensMoved_;
    qint64 leadMs_ = -1;               // how long after its entry's start the rule in focus fires as shown, or -1
    QRectF conditionNames_;            // the box on the top line for the names of conditions that are off or changed
    QHash<QString, std::pair<bool, std::chrono::steady_clock::time_point>> conditionSeen_;   // by condition: on, and since when
    QStringList conditionsNamed_;
    QString conditionsId_;             // the names and colours drawn in conditionsImage_
    Patch conditionsImage_;
    bool conditionsFit_ = true;
    int dropped_ = 0;                  // layouts overtaken by a newer change
    double structureMs_ = 0;           // the longest the GUI thread spent on one structure change
    mutable double frameMax_ = 0;      // the longest frame since status was last read
    std::vector<int> added_;           // nodes added by the layout on show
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
    QPainterPath outline_;            // the board's outline: the top line and the flows' space, less the cut
    QRectF cut_;                       // the cut left out of the outline at the lower left, in the board's own coordinates
    QRectF equation_;
    QPointF stepAt_;
    QRectF stepWordBox_;
    QImage dim_, lit_;
    QHash<QString, Patch> patches_;
    QString lastReading_, lastReadingKey_;   // the sentence last read out on the top line, and its rule or input; schedule() writes them
    std::vector<Recent> recent_;
    quint64 structure_ = 0;
    Wanted laidOut_;                   // the inputs of the layout on show
    quint64 attrsRevision_ = 0;        // the revision of the mirror's attributes in the layout on show
    int repositions_ = 0;              // attribute changes taken without a layout
    quint64 mirrorStructure_ = ~quint64(0), mirrorAttrs_ = ~quint64(0);   // the mirror's structure and attribute revisions when mirrorDrawn_ was read
    QString mirrorDrawn_;              // drawnAttrs() of the mirror
    // Until the first layout, the top line's measures at a board unit of 1.
    double unit_ = 1, scale_ = 1, headerHeight_ = Layout::headerHeight, readingFont_ = Layout::readingFont, headerFont_ = Layout::headerFont,
           readingWidth_ = 0, readingLeft_ = Layout::pad + Layout::readingInset, equationBaseline_ = Layout::headerHeight * Layout::baseline,
           equationUnder_ = Layout::headerHeight;
    double lastFiredAge_ = std::numeric_limits<double>::infinity(), layoutMs_ = 0, buildMs_ = 0;
    int docked_ = -1, builds_ = 0, flying_ = 0, labelPixels_ = 0, smallestLabel_ = 0, dockedLabel_ = 0;
    bool built_ = false, equationFits_ = true, readingFits_ = true;
};

} // namespace party
