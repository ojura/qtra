// This independently released party layer consumes the existing audio.beat
// stream and submits its actors to the shared scene.
#include "agent/agent_abi.h"
#include "cube_widget.h"
#include "agent/discrete_events.h"
#include "commands.h"
#include "des_commands.h"
#include "des_view.h"
#include "formation.h"
#include "motion.h"
#include "themes.h"
#include "demo/party_scene.h"
#include "agent/module_handover.h"
#include "scene_toggle.h"

#include <QApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QHash>
#include <QEvent>
#include <QFile>
#include <QFont>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QPainter>
#include <QPainterPath>
#include <QIcon>
#include <QPixmap>
#include <QPointer>
#include <QPushButton>
#include <QRegularExpression>
#include <QSignalBlocker>
#include <QStringList>
#include <QThread>
#include <QTimer>
#include <QWidget>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <vector>

namespace {
constexpr double pi = 3.14159265358979323846;
double fraction(double value) { return value - std::floor(value); }
QColor opacity(QColor color, double value) { color.setAlphaF(std::clamp(value, 0.0, 1.0)); return color; }
// The acts in the order of the rotation, each with its Croatian name. The
// rotation, the controller's jobs and rules, and the Magic box's names are all
// built from this table.
struct DanceAct { QString key, label; };
const std::vector<DanceAct>& danceActTable()
{
    static const std::vector<DanceAct> acts{{QStringLiteral("disco"), QStringLiteral("disko")}, {QStringLiteral("streamers"), QStringLiteral("trake")},
        {QStringLiteral("conga"), QStringLiteral("konga")}, {QStringLiteral("stadium"), QStringLiteral("stadion")}, {QStringLiteral("kolo"), QStringLiteral("kolo")},
        {QStringLiteral("tram"), QStringLiteral("tramvaj")}, {QStringLiteral("matrix"), QStringLiteral("matrica")}};
    return acts;
}
// The Croatian name of the act that draws the controller.
QString matrixWord()
{
    for (const auto& act : danceActTable()) if (act.key == QStringLiteral("matrix")) return act.label;
    return QStringLiteral("matrix");
}
const QStringList& danceActs()
{
    static const QStringList keys = [] {
        QStringList all;
        for (const auto& act : danceActTable()) all << act.key;
        return all;
    }();
    return keys;
}
// The song props come from booth/plugins/song-themes.json (themes.h). A held
// prop is drawn upward from a grip at its base and stands beside its
// carrier's body; a worn prop is drawn around the head its carrier drew.
bool supportedTheme(const QString& theme) { return booth::songTheme(theme) != nullptr; }
bool wornTheme(const QString& theme)
{
    const auto* found = booth::songTheme(theme);
    return found && found->worn;
}

// Set geometry shared by an act's drawing and the marks it offers visitors.
struct KoloSet { QPointF center; double rx, ry; };
struct TramSet { double rail, x, y, width, height, wire; };

class PartyDance final : public QWidget {
public:
    // `resume` is what the previous generation kept in its handover entry to
    // continue from: the act, its cycle, the form timer, the song and the theme.
    PartyDance(CubeWidget* cube, party_scene::Scene* scene, const QJsonObject& resume)
        : QWidget(cube), cube_(cube), scene_(scene)
    {
        setObjectName(QStringLiteral("partyDance")); setFocusPolicy(Qt::NoFocus);
        setAttribute(Qt::WA_TransparentForMouseEvents); setAttribute(Qt::WA_NoSystemBackground);
        setAutoFillBackground(false); setGeometry(cube->rect()); cube->installEventFilter(this);
        cycle_ = std::max(0, resume.value(QStringLiteral("cycle")).toInt()) % danceActs().size();
        const qint64 storedInterval = resume.value(QStringLiteral("formIntervalMs")).toInteger();
        if (storedInterval >= 1000 && storedInterval <= 600000) formIntervalMs_ = storedInterval;
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        formStartedAt_ = resume.value(QStringLiteral("formStartedAt")).toInteger();
        if (formStartedAt_ <= 0 || formStartedAt_ > now) formStartedAt_ = now;
        songKey_ = resume.value(QStringLiteral("songKey")).toString();
        songRevision_ = resume.value(QStringLiteral("songRevision")).toInt();
        const QString automatic = resume.value(QStringLiteral("automaticTheme")).toString();
        if (supportedTheme(automatic)) automaticTheme_ = automatic;
        theme_ = automaticTheme_;
        const QString effective = resume.value(QStringLiteral("theme")).toString();
        if (supportedTheme(effective)) {
            theme_ = effective;
            if (resume.value(QStringLiteral("themeSource")).toString() == QStringLiteral("cue")) themeSource_ = QStringLiteral("cue");
        }
        act_ = resume.value(QStringLiteral("act")).toString();
        if (act_ != QStringLiteral("auto") && !danceActs().contains(act_)) act_ = QStringLiteral("auto");
        // The matrix act's lens button. The dance's own layer lets the mouse
        // through to the cube, so the button stands on the cube, as the
        // stage's buttons do.
        lensButton_ = new QPushButton(cube);
        lensButton_->setObjectName(QStringLiteral("partyLensZoomButton"));
        lensButton_->setCheckable(true); lensButton_->setFocusPolicy(Qt::NoFocus); lensButton_->setCursor(Qt::PointingHandCursor);
        lensButton_->hide();
        connect(lensButton_, &QPushButton::toggled, this, [this](bool on) { setLensZoom(on); });
        setLensZoom(resume.value(QStringLiteral("lensZoom")).toBool(true));
        saveFormCycle();
        // The shared scene records every rendered frame; this layer needs no
        // repaint timer of its own.
        clock_.start(); frameClock_.start();
        connect(&socket_, &QLocalSocket::connected, this, [this] {
            audioError_.clear();
            socket_.write("{\"id\":1,\"command\":\"event.subscribe\",\"params\":{\"prefixes\":[\"audio.beat\"]}}\n");
        });
        connect(&socket_, &QLocalSocket::readyRead, this, [this] { readBeats(); });
        connect(&socket_, &QLocalSocket::errorOccurred, this, [this](QLocalSocket::LocalSocketError) {
            audioError_ = socket_.errorString();
        });
        poll_.setInterval(500);
        connect(&poll_, &QTimer::timeout, this, [this] {
            rotateForms(); readState(); connectAudio();
            // The controller's board is drawn ahead of its act, when the model
            // or the window changed, so the act starts without a pause.
            if (des_ && isVisible() && width() > 2 && height() > 2) { mirror_.refresh(des_); view_.prepare(mirror_, width(), height(), devicePixelRatioF()); }
        });
        scene_->addOwner(this, [this](party_scene::Frame& frame) { submit(frame); });
        formations_ = party_scene::Formations::acquire(cube);
        if (formations_) formations_->setProvider(this, [this] { return formation(); });
        commands_ = party_scene::Commands::acquire(cube);
        des_ = qtra::Des::acquire();
        connect(qApp, &QCoreApplication::aboutToQuit, this, [this] { quitting_ = true; });
        registerDes();
        registerCommands();
        // The act this module had on stage, or the first of the rotation.
        callAct(act_ == QStringLiteral("auto") ? danceActs().at(cycle_) : act_);
        poll_.start(); show(); stackBelowStage();
    }
    ~PartyDance() override
    {
        poll_.stop();
        if (des_) des_->removeOwner(this);
        // A /konfeti run whose volley still waited leaves with the cannons; its
        // console row ends here instead of running for good.
        // At host exit the console that would show the answer is going too.
        if (!quitting_)
            for (const auto& reply : std::as_const(volleyReplies_)) reply(false, QStringLiteral("Konfeti nisu ispaljeni: modul plesa je uklonjen."));
        volleyReplies_.clear();
        if (formations_) formations_->clear(this);
        if (commands_) commands_->removeOwner(this);
        if (scene_) scene_->removeOwner(this);
        delete lensButton_.data();
        if (cube_) cube_->removeEventFilter(this);
        socket_.abort();
    }

    void configure(const QJsonObject& request)
    {
        if (request.contains(QStringLiteral("stateFile"))) {
            stateFile_ = request.value(QStringLiteral("stateFile")).toString(); bytes_.clear();
        }
        if (request.contains(QStringLiteral("agentSocket"))) {
            const auto path = request.value(QStringLiteral("agentSocket")).toString();
            if (path != socketPath_) { socket_.abort(); buffer_.clear(); socketPath_ = path; }
        }
        if (request.contains(QStringLiteral("act"))) {
            act_ = request.value(QStringLiteral("act")).toString();
            if (act_ != QStringLiteral("auto")) callAct(act_);
        }
        if (request.contains(QStringLiteral("startAct"))) callAct(request.value(QStringLiteral("startAct")).toString());
        if (request.contains(QStringLiteral("formSeconds"))) formIntervalMs_ = qRound64(request.value(QStringLiteral("formSeconds")).toDouble() * 1000);
        if (request.contains(QStringLiteral("clockSeconds")))
            clockOffset_ = request.value(QStringLiteral("clockSeconds")).toDouble() - clock_.elapsed() / 1000.0;
        if (request.contains(QStringLiteral("lensZoom"))) setLensZoom(request.value(QStringLiteral("lensZoom")).toBool(true));
        if (request.contains(QStringLiteral("act")) || request.contains(QStringLiteral("startAct")) || request.contains(QStringLiteral("formSeconds"))) {
            formStartedAt_ = QDateTime::currentMSecsSinceEpoch(); saveFormCycle();
        }
        readState(); connectAudio(); stackBelowStage(); invalidateScene();
    }
    QJsonObject status() const
    {
        return {{QStringLiteral("active"), true}, {QStringLiteral("act"), currentAct()},
                {QStringLiteral("autoActs"), act_ == QStringLiteral("auto")},
                {QStringLiteral("availableActs"), QJsonArray::fromStringList(danceActs())},
                {QStringLiteral("formIntervalMs"), formIntervalMs_},
                {QStringLiteral("nextActAt"), act_ == QStringLiteral("auto") ? formStartedAt_ + formIntervalMs_ : 0},
                {QStringLiteral("formation"), currentAct() == QStringLiteral("kolo") ? QStringLiteral("closed-ring")
                    : currentAct() == QStringLiteral("tram") ? QStringLiteral("tram-passengers") : currentAct()},
                {QStringLiteral("frames"), static_cast<qint64>(frames_)},
                {QStringLiteral("beats"), static_cast<qint64>(beats_)}, {QStringLiteral("pulse"), pulse_},
                {QStringLiteral("bpm"), bpm_}, {QStringLiteral("drawMs"), drawMs_},
                {QStringLiteral("audioConnected"), socket_.state() == QLocalSocket::ConnectedState},
                {QStringLiteral("audioError"), audioError_}, {QStringLiteral("stateError"), stateError_},
                {QStringLiteral("width"), width()}, {QStringLiteral("height"), height()},
                {QStringLiteral("parentWidth"), cube_ ? cube_->width() : 0},
                {QStringLiteral("particleLimit"), 24},
                {QStringLiteral("theme"), theme_}, {QStringLiteral("songKey"), songKey_},
                {QStringLiteral("themeSource"), themeSource_}, {QStringLiteral("automaticTheme"), automaticTheme_},
                {QStringLiteral("songRevision"), songRevision_}, {QStringLiteral("bursts"), bursts_},
                {QStringLiteral("burstActive"), seconds() - burstStart_ < 4.6},
                {QStringLiteral("clockSeconds"), seconds()},
                {QStringLiteral("props"), propReport_}, {QStringLiteral("propThemes"), propThemeReport()},
                {QStringLiteral("lensZoom"), lensZoom_},
                {QStringLiteral("lensButton"), QJsonObject{
                    {QStringLiteral("visible"), lensButton_ && lensButton_->isVisible()},
                    {QStringLiteral("checked"), lensButton_ && lensButton_->isChecked()},
                    {QStringLiteral("bounds"), lensButton_ ? QJsonArray{lensButton_->x(), lensButton_->y(), lensButton_->width(), lensButton_->height()} : QJsonArray()}}},
                {QStringLiteral("keepClear"), regionReport_}, {QStringLiteral("motion"), party_motion::report(width())},
                {QStringLiteral("matrix"), view_.status()}};
    }
protected:
    bool eventFilter(QObject* object, QEvent* event) override
    {
        if (object == cube_ && event->type() == QEvent::Resize) {
            setGeometry(cube_->rect()); stackBelowStage(); invalidateScene();
        }
        return QWidget::eventFilter(object, event);
    }
    void showEvent(QShowEvent* event) override { invalidateScene(); QWidget::showEvent(event); }
    void hideEvent(QHideEvent* event) override { invalidateScene(); QWidget::hideEvent(event); }
    void paintEvent(QPaintEvent*) override {}
private:
    // One performer the act draws this frame: where it stands, at what size,
    // how far its upper body bounces, and whether it carries a prop. The
    // drawing, the regions the act publishes with its marks and the placement
    // of props all read this, so a performer is where its region says.
    struct Performer {
        QString name; QPointF at; double scale = 1, lift = 0, gait = 0, bounce = 0;
        int id = 0; bool robot = false, carries = false, toast = false; int handSide = 1;
        QRectF head, body, hat;          // in the performer's units, upper body; hat is what rises above the head
        double reach = 0, maxReach = 0;  // how far the carrying hand reaches out naturally and at most
        double handY = 0;                // the carrying hand's height beside the body
        QTransform upper() const
        {
            QTransform m; m.translate(at.x(), at.y()); m.scale(scale, scale); m.translate(0, -bounce); return m;
        }
        QRectF own() const { return hat.isEmpty() ? head | body : head | body | hat; }
        QRectF region() const { return upper().mapRect(own()); }
    };
    struct PropPlacement {
        QString theme; bool worn = false, ok = false, raised = false; double scale = 1; int side = 1;
        bool moving = false;   // the drawn prop is still on its way to its place
        double speed = 0, resizing = 0;   // pixels per second, and fraction of its scale per second
        QPointF grip; QRectF box; QStringList collisions;
    };
    struct Obstacle { QString name; QRectF box; };   // in the carrier's units
    static constexpr double propMargin = 6;
    // A held prop's drawn grip, in its carrier's units, and its drawn scale.
    // When the prop changes hand, height or size they follow its new place by
    // party_motion's rule from where it was drawn.
    struct PropMotion { QString theme; party_motion::Follower grip; party_motion::Scale scale; };
    // A held prop is drawn at the largest of these scales that finds free space.
    static constexpr std::array<double, 7> heldScales{1.35, 1.2, 1.05, .9, .75, .6, .45};
    void invalidateScene() { if (scene_) scene_->invalidate(); }
    // Beats raise the pulse; it decays with elapsed time between frames.
    void decayPulse()
    {
        pulse_ *= std::exp(-std::max(0.0, frameClock_.restart() / 1000.0) / .55);
    }
    void submit(party_scene::Frame& frame)
    {
        if (!isVisible()) return;
        decayPulse();
        QElapsedTimer work; work.start();
        const double w = width(), h = height(), u = std::min(w / 1440.0, h / 1000.0);
        const double t = seconds();
        if (w < 2 || h < 2) return;
        // A held prop's extent comes from its own drawing. It is measured here,
        // before any actor is recorded, because measuring inside an actor's
        // callback would end that actor's recording.
        propReport_ = {}; propBounds_.clear();
        for (const QString& theme : {theme_, QStringLiteral("cocktail")})
            if (!wornTheme(theme) && !propBounds_.contains(theme))
                propBounds_.insert(theme, frame.measure([&](QPainter& p) { drawHeld(p, theme, t); }));
        // Who stands where, what the set asks to keep clear, and where each
        // carried prop goes, decided once for the frame before anything is drawn.
        cast_ = cast(currentAct(), w, h, u, t);
        regions_ = actRegions(currentAct(), cast_, w, h, u, t);
        placeProps(t);
        // Frame::add executes each painter callback immediately and records its drawing.
        // The controller itself is the seventh act. Each act is a fade group
        // of the scene (party_scene::Fade): the act that comes on fades in,
        // and the one it replaces fades out where it last stood.
        {
            const auto act = frame.group(actGroup(currentAct()));
            if (currentAct() == QStringLiteral("matrix") && des_) { mirror_.refresh(des_); view_.submit(frame, mirror_, w, h, t, pulse_, devicePixelRatioF()); }
            else if (currentAct() == QStringLiteral("kolo")) submitKolo(frame, w, h, u, t);
            else if (currentAct() == QStringLiteral("tram")) submitTram(frame, w, h, u, t);
            else if (currentAct() == QStringLiteral("stadium")) submitStadium(frame, w, h, u, t);
            else if (currentAct() == QStringLiteral("conga")) submitConga(frame, w, h, u, t);
            else if (currentAct() == QStringLiteral("streamers")) submitStreamers(frame, w, h, u, t);
            else submitDisco(frame, w, h, u, t);
            if (currentAct() == QStringLiteral("disco") || currentAct() == QStringLiteral("streamers"))
                for (const auto& fan : cast_)
                    frame.add(fan.name, party_scene::groundDepth(fan.at.y() / h), [&](QPainter& p) { drawFan(p, fan, placementOf(fan), t); });
        }
        submitConfetti(frame, w, h, u, t);
        placeLensButton();
        submitBurst(frame, w, h, u, t);
        ++frames_; drawMs_ = work.nsecsElapsed() / 1000000.0;
    }
    // The act on the floor: the one the controller started last.
    QString currentAct() const { return onStage_; }
    // The scene's fade group of an act's actors.
    static QString actGroup(const QString& act) { return QStringLiteral("dance.act.") + act; }
    // Whether the matrix act's lens enlarges the flow in focus (DesBoard::
    // setLensZoom). The button and /matrica zumiraj set it, the handover
    // carries it.
    void setLensZoom(bool on)
    {
        lensZoom_ = on;
        view_.setLensZoom(on);
        if (lensButton_) {
            const QSignalBlocker quiet(lensButton_);
            lensButton_->setChecked(on);
            lensButton_->setToolTip(on ? QStringLiteral("Povećavanje aktivnog dijela je uključeno; klik ga isključuje")
                                       : QStringLiteral("Povećavanje aktivnog dijela je isključeno; klik ga uključuje"));
        }
        saveFormCycle(); invalidateScene();
    }
    // Sets the lens's enlarging and says so: the setting "zumiranje" and
    // /matrica zumiraj both answer through it.
    void zoomLens(bool on, party_scene::CommandReply reply)
    {
        setLensZoom(on);
        reply(true, lensZoom_ ? QStringLiteral("Povećavanje aktivnog dijela je uključeno.")
                              : QStringLiteral("Povećavanje aktivnog dijela je isključeno; ostatak se samo zatamni."));
    }
    // The lens button stands in the board's lower right corner while the
    // matrix act is on stage (DesView::lensButtonPlace).
    void placeLensButton()
    {
        if (!lensButton_) return;
        const bool shown = isVisible() && currentAct() == QStringLiteral("matrix");
        if (shown) {
            const QRect place = party_scene::DesView::lensButtonPlace(width(), height()).toAlignedRect();
            if (lensButton_->geometry() != place) {
                lensButton_->setGeometry(place);
                lensButton_->setIconSize(place.size() * lensIconShare);
                lensButton_->setIcon(lensIcon(place.height()));
                lensButton_->setStyleSheet(lensButtonStyle(place.height()));
            }
        }
        if (lensButton_->isVisible() != shown) { lensButton_->setVisible(shown); if (shown) lensButton_->raise(); }
    }
    // A play triangle with a magnifying glass over its corner, in the board's
    // colour; the button's own state says whether it is on.
    static constexpr double lensIconShare = .72;
    static QIcon lensIcon(int side)
    {
        QIcon icon;
        for (const bool on : {true, false}) {
            const int size = std::max(16, qRound(side * lensIconShare));
            QPixmap pixmap(size, size); pixmap.fill(Qt::transparent);
            QPainter p(&pixmap); p.setRenderHint(QPainter::Antialiasing);
            QColor ink = party_scene::DesBoard::Ink::board(); ink.setAlphaF(on ? 1.0 : .45);
            const double s = size;
            QPainterPath play;
            play.moveTo(s * .10, s * .12); play.lineTo(s * .62, s * .42); play.lineTo(s * .10, s * .72); play.closeSubpath();
            p.setPen(Qt::NoPen); p.setBrush(ink); p.drawPath(play);
            p.setPen(QPen(ink, s * .09, Qt::SolidLine, Qt::RoundCap)); p.setBrush(QColor(0, 0, 0, 0));
            const QPointF glass(s * .64, s * .60);
            p.drawEllipse(glass, s * .17, s * .17);
            p.drawLine(glass + QPointF(s * .12, s * .12), QPointF(s * .92, s * .92));
            if (!on) { p.setPen(QPen(ink, s * .07, Qt::SolidLine, Qt::RoundCap)); p.drawLine(QPointF(s * .08, s * .92), QPointF(s * .92, s * .08)); }
            p.end();
            icon.addPixmap(pixmap, QIcon::Normal, on ? QIcon::On : QIcon::Off);
        }
        return icon;
    }
    static QString lensButtonStyle(int side)
    {
        const QColor edge = party_scene::DesBoard::Ink::board(), ground = party_scene::DesBoard::Ink::paper();
        return QStringLiteral("QPushButton { background: rgba(%1,%2,%3,200); border: 1px solid rgba(%4,%5,%6,90); border-radius: %7px; }"
                              "QPushButton:checked { border: 2px solid rgba(%4,%5,%6,220); }"
                              "QPushButton:hover { background: rgba(%1,%2,%3,235); }")
            .arg(ground.red()).arg(ground.green()).arg(ground.blue()).arg(edge.red()).arg(edge.green()).arg(edge.blue()).arg(side / 4);
    }
    // Asks for an act, or for the next one in turn when none is named. The act
    // on the floor gives way, its rule releases the floor, and the dispatcher
    // lets the wanted act take it.
    // A run that asked for the act gets its console lines from the binding.
    qtra::DesOffer callAct(const QString& act = {}, const party_scene::CommandCall* call = nullptr)
    {
        qtra::DesOffer offer; offer.accepted = offer.started = true;
        if (!act.isEmpty() && act == onStage_ && actToken_) return offer;
        if (!des_) {
            // Without the controller the module still dances.
            onStage_ = act.isEmpty() ? nextAct() : act;
            cycle_ = std::max(0, int(danceActs().indexOf(onStage_))); saveFormCycle(); invalidateScene();
            return offer;
        }
        const QJsonObject data = act.isEmpty() ? QJsonObject() : QJsonObject{{QStringLiteral("act"), act}};
        return call ? danceCommand_.post(des_, *call, data) : des_->post(danceCommand_.input(), data);
    }
    // The act after the one on the floor, in the rotation's order.
    QString nextAct() const { return danceActs().at((danceActs().indexOf(onStage_) + 1) % danceActs().size()); }
    // The Magic box commands whose runs are events for the controller, each
    // with its input.
    const party_scene::DesCommand danceCommand_{QStringLiteral("ples"), QStringLiteral("dance")};
    const party_scene::DesCommand confettiCommand_{QStringLiteral("konfeti"), QStringLiteral("confetti")};
    // The dance's part of the party's discrete-event model: the acts share the
    // floor, and the confetti cannons fire one volley at a time.
    void registerDes()
    {
        if (!des_) return;
        // Nothing is evaluated inside a widget's drawing: the act's callbacks
        // must not run inside the cube's paint.
        des_->guard(this, party_scene::drawingGuard(QStringLiteral("the dance's"), cube_));
        using namespace Qt::StringLiterals;
        using qtra::DesInput;
        using qtra::DesToken;
        const QString dance = u"ples"_s;
        des_->addResource(this, {u"floor"_s, u"podij"_s, dance, 1});
        danceCommand_.declare(des_, this, dance, DesInput::Queue);
        des_->addOutput(this, {u"acts"_s, u"otplesano"_s, dance, {}});
        for (const auto& [act, label] : danceActTable()) {
            const QString job = u"act."_s + act;
            des_->addJob(this, {job, label, dance,
                [this, act](const DesToken& part) {
                    onStage_ = act; actToken_ = part.id;
                    cycle_ = std::max(0, int(danceActs().indexOf(act))); saveFormCycle(); invalidateScene();
                },
                // An act lasts until another is called; then it leaves the floor.
                [this, job](const DesToken& part) { if (part.id == actToken_) actToken_ = 0; des_->complete(job, part.id); }});
        }
        // The dispatching rule for the floor: the act that was called, or the
        // next one in the rotation. It finds the act by the job a rule starts.
        des_->setPolicy(this, danceCommand_.input(), [this](const DesToken& part, const std::vector<qtra::DesChoice>& choices) {
            QString wanted = part.data.value(QStringLiteral("act")).toString();
            if (wanted.isEmpty()) wanted = nextAct();
            for (std::size_t i = 0; i < choices.size(); ++i) if (choices[i].marks.contains(u"act."_s + wanted)) return int(i);
            return -1;
        });
        const QString confetti = u"konfeti"_s;
        des_->addResource(this, {u"cannons"_s, u"topovi konfeta"_s, confetti, 1});
        confettiCommand_.declare(des_, this, confetti, DesInput::Queue);
        des_->addOutput(this, {u"volleys"_s, u"ispaljeno"_s, confetti, {}});
        des_->addJob(this, {u"volley"_s, u"salva"_s, confetti, [this](const DesToken& part) {
            burstStart_ = seconds(); ++bursts_; invalidateScene();
            // /konfeti waits for this answer; a volley that a rule fed, such
            // as the countdown's finale, has no run to answer.
            if (part.data.contains(u"run"_s))
                if (const auto reply = volleyReplies_.take(qint64(part.data.value(u"run"_s).toDouble()))) reply(true, u"Konfeti!"_s);
            // The cannons are busy while the pieces leave them and they reload.
            QTimer::singleShot(2000, this, [this, token = part.id] { if (des_) des_->complete(QStringLiteral("volley"), token); });
        }, {}});
        // The rules. Every act takes the floor from the dance input and gives
        // it back when it ends; the confetti's input is also fed by the
        // stage's countdown finale.
        // What is wrong with them is in the controller's problems.
        des_->addRules(this, u"A = "_s + danceActs().join(QLatin1Char(' ')) + uR"(
            {A}.on:  dance ⊗ floor → act.{A}
            {A}.off: act.{A} → floor, acts
            fire:    confetti ⊗ cannons → volley
            reload:  volley → cannons, volleys
        )"_s, dance);
    }
    void saveFormCycle() { keep(); }
    // Writes the handover entry (module_handover.h), once this generation has
    // come up.
    void keep();
    bool cameUp_ = false;
    void rotateForms()
    {
        if (act_ != QStringLiteral("auto")) return;
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (now < formStartedAt_) { formStartedAt_ = now; saveFormCycle(); return; }
        const qint64 elapsed = (now - formStartedAt_) / formIntervalMs_;
        if (!elapsed) return;
        formStartedAt_ += elapsed * formIntervalMs_;
        // One interval: the next act in turn, which the dispatcher picks. More
        // than one, after a pause: the act that would be on by now.
        if (elapsed == 1) callAct();
        else callAct(danceActs().at((cycle_ + elapsed % danceActs().size()) % danceActs().size()));
        saveFormCycle(); invalidateScene();
    }
    void stackBelowStage()
    {
        if (cube_) if (auto* stage = cube_->findChild<QWidget*>(QStringLiteral("partyStage"), Qt::FindDirectChildrenOnly)) stackUnder(stage);
    }
    void connectAudio()
    {
        if (!socketPath_.isEmpty() && socket_.state() == QLocalSocket::UnconnectedState) socket_.connectToServer(socketPath_);
    }
    void readBeats()
    {
        buffer_ += socket_.readAll();
        if (buffer_.size() > 65536) { buffer_.clear(); audioError_ = QStringLiteral("Oversized audio event"); return; }
        qsizetype newline;
        while ((newline = buffer_.indexOf('\n')) >= 0) {
            const auto message = QJsonDocument::fromJson(buffer_.left(newline)).object(); buffer_.remove(0, newline + 1);
            if (message.value(QStringLiteral("event")).toString() != QStringLiteral("audio.beat")) continue;
            const auto data = message.value(QStringLiteral("data")).toObject();
            const auto count = static_cast<quint64>(data.value(QStringLiteral("count")).toDouble());
            if (count == beats_) continue;
            beats_ = count;
            const double strength = data.value(QStringLiteral("strength")).toDouble();
            decayPulse();
            if (std::isfinite(strength)) pulse_ = std::max(pulse_, std::clamp(strength, 0.0, 1.5));
            const double bpm = data.value(QStringLiteral("bpm")).toDouble();
            if (std::isfinite(bpm)) bpm_ = std::clamp(bpm, 0.0, 240.0);
        }
    }
    void readState()
    {
        if (stateFile_.isEmpty()) return;
        QFile file(stateFile_);
        if (!file.open(QIODevice::ReadOnly)) { stateError_ = file.errorString(); return; }
        const auto bytes = file.read(1024 * 1024 + 1);
        if (bytes.size() > 1024 * 1024) { stateError_ = QStringLiteral("State exceeds 1 MiB"); return; }
        if (!bytes_.isEmpty() && bytes == bytes_) { stateError_.clear(); return; }
        QJsonParseError error; const auto document = QJsonDocument::fromJson(bytes, &error);
        if (error.error != QJsonParseError::NoError || !document.isObject()) { stateError_ = QStringLiteral("Invalid party state"); return; }
        bytes_ = bytes; stateError_.clear();
        const auto scene = document.object().value(QStringLiteral("scene")).toObject();
        energy_ = std::clamp(scene.value(QStringLiteral("energy")).toDouble(.7), 0.0, 1.0);
        cool_ = scene.value(QStringLiteral("palette")).toString() == QStringLiteral("ice");
        const auto track = document.object().value(QStringLiteral("nowPlaying")).toObject();
        const QString title = track.value(QStringLiteral("title")).toString();
        if (!title.isEmpty()) {
            const QString key = track.value(QStringLiteral("uid")).toString() + QLatin1Char('|')
                + track.value(QStringLiteral("uri")).toString() + QLatin1Char('|') + title + QLatin1Char('|')
                + track.value(QStringLiteral("artist")).toString();
            if (key != songKey_) {
                songKey_ = key; ++songRevision_;
            }
            automaticTheme_ = booth::titleTheme(title);
            if (automaticTheme_.isEmpty()) {
                const QStringList rotation = booth::rotationThemes();
                automaticTheme_ = rotation.isEmpty() ? QString() : rotation.at(songRevision_ % rotation.size());
            }
        }
        theme_ = automaticTheme_; themeSource_ = QStringLiteral("automatic");
        const auto cue = scene.value(QStringLiteral("songVisual")).toObject();
        const QString uid = track.value(QStringLiteral("uid")).toString();
        const QString requested = cue.value(QStringLiteral("theme")).toString();
        if (!title.isEmpty() && !uid.isEmpty() && cue.value(QStringLiteral("trackUid")).toString() == uid && supportedTheme(requested)) {
            theme_ = requested; themeSource_ = QStringLiteral("cue");
        }
        keep();
    }
    // The act's Magic box commands: /ples with one alias per act, and /konfeti.
    void registerCommands()
    {
        if (!commands_) return;
        QList<QPair<QString, QString>> names;
        for (const auto& [act, croatian] : danceActTable()) names.append({croatian, act});
        QStringList aliases{QStringLiteral("dance")}, choices, jumps;
        for (const auto& [croatian, act] : names) { aliases << croatian; choices << croatian; jumps << QStringLiteral("/") + croatian; }
        choices << QStringLiteral("auto") << QStringLiteral("zadrži");
        // Resuming the rotation and holding the act only set the dance's own
        // timer and never post to its input, so a blocked input does not mark
        // them.
        const QStringList free{QStringLiteral("auto"), QStringLiteral("zadrži"), QStringLiteral("hold")};
        // The help names every act's own command, from the same table.
        const QString last = jumps.takeLast();
        commands_->add(this, {danceCommand_.name(), aliases, QStringLiteral("<ples>|auto|zadrži"),
            QStringLiteral("Mijenja ples; %1 i %2 odmah skaču na njega; %3 zumiraj uključeno|isključeno uključuje i isključuje povećavanje aktivnog dijela")
                .arg(jumps.join(QStringLiteral(", ")), last, QStringLiteral("/") + matrixWord()), QStringLiteral("Ples"), choices,
            [this, names, choices](const party_scene::CommandCall& call, party_scene::CommandReply reply) {
                // "/kolo" names the act itself; "/ples kolo" names it as an argument.
                const QString word = party_scene::foldCommand(call.word) == party_scene::foldCommand(danceCommand_.name())
                    || party_scene::foldCommand(call.word) == QStringLiteral("dance") ? call.arguments : call.word;
                const QString folded = party_scene::foldCommand(word.simplified());
                // "/matrica zumiraj uključeno|isključeno" turns the lens's
                // enlarging on or off without changing the act.
                if (folded == party_scene::foldCommand(matrixWord()) && !call.arguments.trimmed().isEmpty()) {
                    QStringList parts = party_scene::foldCommand(call.arguments.simplified()).split(QRegularExpression(QStringLiteral("[\\s=]+")), Qt::SkipEmptyParts);
                    const auto on = party_scene::switchValue(parts.value(1));
                    if (parts.value(0) != QStringLiteral("zumiraj") || !on) {
                        reply(false, QStringLiteral("Upiši /matrica zumiraj uključeno ili /matrica zumiraj isključeno.")); return;
                    }
                    zoomLens(*on, reply);
                    return;
                }
                QString act;
                for (const auto& [croatian, name] : names)
                    if (folded == party_scene::foldCommand(croatian) || folded == name) act = name;
                const qint64 now = QDateTime::currentMSecsSinceEpoch();
                if (!act.isEmpty()) {
                    // Jump to the act; the automatic rotation continues from it.
                    act_ = QStringLiteral("auto"); formStartedAt_ = now;
                    const auto offer = callAct(act, &call);
                    if (!offer.accepted) { reply(false, QStringLiteral("Ples nije promijenjen: ") + party_scene::DesCommand::refusal(offer) + QLatin1Char('.')); return; }
                    reply(true, QStringLiteral("Ples: %1. Sljedeća promjena za %2 s.").arg(word.simplified()).arg(formIntervalMs_ / 1000));
                } else if (folded == QStringLiteral("auto")) {
                    act_ = QStringLiteral("auto"); formStartedAt_ = now;
                    reply(true, QStringLiteral("Plesovi se opet izmjenjuju."));
                } else if (folded == QStringLiteral("zadrzi") || folded == QStringLiteral("hold")) {
                    act_ = currentAct();
                    reply(true, QStringLiteral("Ples ostaje: %1. /ples auto nastavlja izmjenu.").arg(act_));
                } else {
                    reply(false, QStringLiteral("Odaberi ples: ") + choices.mid(0, choices.size() - 1).join(QStringLiteral(", "))
                                     + QStringLiteral(" ili ") + choices.last() + QLatin1Char('.')); return;
                }
                saveFormCycle(); invalidateScene();
            }, [this, names] {
                // The act on stage, or "samo kolo" while one is held.
                QString shown = currentAct();
                for (const auto& [croatian, act] : names) if (act == shown) shown = croatian;
                return act_ == QStringLiteral("auto") ? shown : QStringLiteral("samo ") + shown;
            }, danceCommand_.blockedHook(des_, free)});
        // The same switch for /postavi zumiranje=uključeno|isključeno.
        commands_->addSetting(this, {QStringLiteral("zumiranje"), {QStringLiteral("zoom"), QStringLiteral("lensZoom")},
            {party_scene::switchWord(true), party_scene::switchWord(false)},
            QStringLiteral("Matrica povećava aktivni dio; isključeno samo zatamni ostatak"),
            [this] { return party_scene::switchWord(lensZoom_); },
            [this](const QString& value, party_scene::CommandReply reply) {
                const auto on = party_scene::switchValue(value);
                if (!on) { reply(false, QStringLiteral("zumiranje: upiši uključeno ili isključeno.")); return; }
                zoomLens(*on, reply);
            }});
        commands_->add(this, {confettiCommand_.name(), {QStringLiteral("confetti"), QStringLiteral("bum")}, QString(),
            QStringLiteral("Topovi konfeta iz oba donja kuta"), QStringLiteral("Ples"), {},
            [this](const party_scene::CommandCall& call, party_scene::CommandReply reply) {
                if (!des_) { burstStart_ = seconds(); ++bursts_; invalidateScene(); reply(true, QStringLiteral("Konfeti!")); return; }
                // The volley's job answers the run when the cannons fire.
                const qint64 run = ++volleyRuns_;
                volleyReplies_.insert(run, reply);
                const auto offer = confettiCommand_.post(des_, call, {{QStringLiteral("run"), run}});
                if (offer.accepted) return;
                volleyReplies_.remove(run);
                reply(false, QStringLiteral("Konfeti nisu ispaljeni: ") + party_scene::DesCommand::refusal(offer) + QLatin1Char('.'));
            }, {}, confettiCommand_.blockedHook(des_)});
    }
    // Two confetti cannons in the bottom corners. Each piece leaves its cannon
    // at its own moment, angle and speed; air drag slows it, gravity turns it
    // back down, and it flips as it falls. Every piece is a front actor of its
    // own, drawn over the whole stage, so the scene's atlas holds each piece in
    // a slot of its own size.
    // Places every carried prop of the frame, in cast order: each prop keeps
    // clear of the regions except its own carrier's, and of the props placed
    // before it. When moving scenery takes a held prop's place it changes hand,
    // height or size, and the drawn prop follows by party_motion's rule.
    void placeProps(double t)
    {
        const QHash<QString, PropPlacement> previous = placements_;
        placements_.clear();
        std::vector<Obstacle> placed;   // device pixels
        // The stage's own panels over the set, such as the card of the song
        // playing, which a prop raised overhead could otherwise reach.
        const std::vector<party_scene::KeepClear> panels = formations_ ? formations_->panels() : std::vector<party_scene::KeepClear>{};
        for (const auto& performer : cast_) {
            if (!performer.carries) continue;
            const QTransform toPerformer = performer.upper().inverted();
            std::vector<Obstacle> obstacles;
            for (const auto& region : regions_)
                if (region.name != performer.name) obstacles.push_back({region.name, toPerformer.mapRect(region.box)});
            for (const auto& panel : panels) obstacles.push_back({panel.name, toPerformer.mapRect(panel.box)});
            for (const auto& prop : placed) obstacles.push_back({prop.name, toPerformer.mapRect(prop.box)});
            const auto last = previous.constFind(performer.name);
            PropPlacement place = placeProp(performer, propTheme(performer.toast), obstacles,
                                            last == previous.constEnd() ? nullptr : &*last);
            if (!place.worn) {
                // A prop of another theme, such as a toast's glass, appears in
                // its place; the same prop moves there from where it was drawn.
                auto& motion = propMotion_[performer.name];
                if (motion.theme != place.theme) motion = {place.theme, {}, {}};
                const QPointF target = place.grip;
                const double targetScale = place.scale;
                place.scale = party_motion::follow(motion.scale, targetScale, t);
                place.grip = party_motion::follow(motion.grip, target, t, width(), performer.scale);
                place.moving = place.grip != target || place.scale != targetScale;
                place.speed = party_motion::pixelsPerSecond(motion.grip, performer.scale);
                place.resizing = motion.scale.rate();
                if (place.moving) {
                    // On its way the prop reports what it crosses where it is drawn.
                    const QRectF shape = propBounds_.value(place.theme);
                    place.box = QRectF(place.grip + place.scale * shape.topLeft(), place.scale * shape.size());
                    double area = 0;
                    place.collisions = crossings(performer, place.box, true, obstacles, area);
                    place.ok = place.collisions.isEmpty();
                }
            }
            placements_.insert(performer.name, place);
            placed.push_back({QStringLiteral("prop.") + performer.name, performer.upper().mapRect(place.box)});
        }
        // A carrier that put its prop down, or wears it, starts afresh.
        for (auto it = propMotion_.begin(); it != propMotion_.end();)
            if (const auto held = placements_.constFind(it.key()); held == placements_.constEnd() || held->worn) it = propMotion_.erase(it);
            else ++it;
        // The visiting robots keep clear of the props as drawn in this frame;
        // the stage reads them with the marks before the next frame is drawn.
        propRegions_.clear();
        for (const auto& prop : placed) propRegions_.push_back({prop.name, prop.box, true, QStringLiteral("prop")});
        regionReport_ = {};
        std::vector<party_scene::KeepClear> reported = regions_;
        reported.insert(reported.end(), panels.begin(), panels.end());
        for (const auto& region : reported) {
            const QRectF& b = region.box;
            regionReport_.append(QJsonObject{{QStringLiteral("name"), region.name}, {QStringLiteral("kind"), region.kind},
                {QStringLiteral("shown"), region.shown}, {QStringLiteral("box"), QJsonArray{b.x(), b.y(), b.width(), b.height()}}});
        }
    }
    const PropPlacement* placementOf(const Performer& performer) const
    {
        const auto found = placements_.constFind(performer.name);
        return found == placements_.constEnd() ? nullptr : &*found;
    }
    void submitBurst(party_scene::Frame& frame, double w, double h, double u, double t)
    {
        const double age = t - burstStart_, life = 4.6;
        if (age < 0 || age > life) return;
        const double fade = std::clamp((life - age) / 1.1, 0.0, 1.0);
        for (int i = 0; i < 120; ++i) {
            const double r1 = fraction(i * .6180340), r2 = fraction(i * .4142136 + .3), r3 = fraction(i * .7320508 + .7);
            const double flight = age - r3 * .35;
            if (flight < 0) continue;
            const int side = i % 2 ? 1 : -1;
            const double angle = (60 + 24 * r1) * pi / 180, speed = h * (1.5 + .7 * r2), drag = 1.4;
            const double travelled = speed * (1 - std::exp(-drag * flight)) / drag;
            const QPointF cannon(side < 0 ? w * .02 : w * .98, h * 1.02);
            const QPointF at = cannon + QPointF(-side * std::cos(angle) * travelled,
                                                -std::sin(angle) * travelled + .5 * h * .45 * flight * flight);
            const double flip = std::abs(std::sin(flight * (6 + 7 * r2) + i));
            frame.front(QStringLiteral("dance.confetti.burst.%1").arg(i), [&](QPainter& p) {
                p.setPen(Qt::NoPen);
                p.translate(at); p.rotate(flight * (220 + 300 * r1) * (i % 3 ? 1 : -1));
                p.setBrush(opacity(color(i), .92 * fade));
                p.drawRect(QRectF(-5 * u, -9 * u * flip, 10 * u, 18 * u * flip + 1));
            });
        }
    }
    // The act's clock in seconds. A test can set it (clockSeconds) to reach a
    // moment of an act, such as the stadium card.
    double seconds() const { return clock_.elapsed() / 1000.0 + clockOffset_; }
    KoloSet koloSet(double w, double h) const { return {QPointF(w * .5, h * .65), w * .32, h * .13}; }
    // The acts' text areas. The drawing and the keep-clear regions published
    // with the marks use these same boxes.
    QRectF tramSignPanel(const TramSet& set, double u) const { return QRectF(set.x + 20 * u, set.y + 9 * u, set.width - 40 * u, 26 * u); }
    QRectF stadiumCard(double w, double h, double u) const { return QRectF(w * .5 - 140 * u, h * .27 - 47 * u, 280 * u, 94 * u); }
    static double stadiumCardOutline(double u) { return 4 * u; }
    // The card shows from cardFrom to cardUntil seconds of every cardCycle
    // seconds of the stadium act; performers are told cardLead seconds ahead.
    static constexpr double cardCycle = 22, cardFrom = 1, cardUntil = 5, cardLead = .6;
    static double stadiumCardPhase(double t) { return std::fmod(t, cardCycle); }
    TramSet tramSet(double w, double h, double u, double t) const
    {
        const double rail = h * .79, width = w * .79, height = 245 * u;
        const double x = w * .5 - width * .5 + w * .065 * std::sin(t * .17);
        const double y = rail - height - 24 * u + 2 * u * std::sin(t * 4);
        return {rail, x, y, width, height, y - 65 * u};
    }
    QPointF congaPoint(double w, double h, double t, double progress) const
    {
        return {w * (progress * 1.3 - .15), h * (.63 + .07 * std::sin(progress * 2 * pi + t * .20))};
    }
    Performer fanPerformer(const QString& name, QPointF at, double scale, double lift, int id, bool carries, int handSide) const
    {
        Performer fan; fan.name = name; fan.at = at; fan.scale = scale; fan.lift = lift; fan.id = id;
        fan.bounce = 10 * lift + pulse_; fan.carries = carries; fan.handSide = handSide; fan.toast = carries && handSide < 0;
        fan.head = fanHead(); fan.body = fanBody(); fan.reach = 78; fan.maxReach = 112; fan.handY = -61 - 43 * lift;
        return fan;
    }
    Performer congaPerformer(int robot, double w, double h, double u, double t) const
    {
        Performer r; r.name = QStringLiteral("dance.conga.robot.%1").arg(robot); r.robot = true; r.id = robot;
        r.at = congaPoint(w, h, t, fraction(.8 + t * .018 - robot * .11)); r.scale = u * 1.45;
        r.gait = std::sin(t * 3.2 - robot * .64); r.bounce = 4 * std::abs(r.gait) + 2 * pulse_;
        r.carries = robot == 0 || robot == 3; r.toast = robot == 3; r.handSide = 1;
        r.head = congaHead(robot); r.body = congaBody(); r.hat = congaHat(robot);
        r.reach = 80; r.maxReach = 116; r.handY = -82 + 5 * r.gait;
        return r;
    }
    // The performers of an act that can carry props, in drawing order. The
    // kolo's dancers hold hands and the tram's passengers ride inside it, so
    // those acts have none.
    std::vector<Performer> cast(const QString& act, double w, double h, double u, double t) const
    {
        std::vector<Performer> performers;
        if (act == QStringLiteral("disco") || act == QStringLiteral("streamers")) {
            for (int fan = 0; fan < 2; ++fan)
                performers.push_back(fanPerformer(QStringLiteral("dance.fan.%1").arg(fan), QPointF(w * (fan ? .75 : .25), h * .69),
                                                  u * 1.6, .45 + .12 * std::sin(t * .7 + fan), fan, true, fan ? -1 : 1));
        } else if (act == QStringLiteral("stadium")) {
            for (int row = 0; row < 2; ++row) for (int col = 0; col < 4; ++col)
                performers.push_back(fanPerformer(QStringLiteral("dance.stadium.fan.%1").arg(row * 4 + col),
                    QPointF(w * (.17 + col * .22), h * (.51 + row * .24)), u * (1.05 + row * .25),
                    std::pow(std::max(0.0, std::cos(t * .65 - col * .8 - row * .35)), 3), row * 4 + col,
                    row == 1 && (col == 1 || col == 2), col < 2 ? 1 : -1));
        } else if (act == QStringLiteral("conga")) {
            for (int robot = 5; robot >= 0; --robot) performers.push_back(congaPerformer(robot, w, h, u, t));
        }
        return performers;
    }
    struct Disc { QPointF center; double radius; };
    Disc discoBall(double w, double h, double u) const { return {QPointF(w * .5, h * .36), 105 * u}; }
    Disc streamerRecord(int record, double w, double h, double u, double t) const
    {
        const double phase = t * .16 + record * 2 * pi / 5;
        return {QPointF(w * (.5 + .29 * std::cos(phase)), h * (.58 + .14 * std::sin(phase))), (43 + 9 * std::sin(phase) + 3 * pulse_) * u};
    }
    static QRectF discBox(const Disc& disc) { return QRectF(disc.center - QPointF(disc.radius, disc.radius), QSizeF(2, 2) * disc.radius); }
    // Everything on the set that something keeps clear of, by kind: the act's
    // text, its performers and its scenery. The marks publish these; the act's
    // props keep clear of all of them and visiting performers of the text.
    std::vector<party_scene::KeepClear> actRegions(const QString& act, const std::vector<Performer>& performers,
                                                   double w, double h, double u, double t) const
    {
        std::vector<party_scene::KeepClear> regions;
        if (act == QStringLiteral("tram")) {
            regions.push_back({QStringLiteral("dance.tram.sign"), tramSignPanel(tramSet(w, h, u, t), u), true});
        } else if (act == QStringLiteral("stadium")) {
            // The card is announced before it fades in, so performers move
            // away before it shows. Half its outline lies outside its box.
            const double phase = stadiumCardPhase(t), rim = stadiumCardOutline(u) / 2;
            if (phase >= cardFrom - cardLead && phase < cardUntil + cardLead)
                regions.push_back({QStringLiteral("dance.stadium.card"), stadiumCard(w, h, u).adjusted(-rim, -rim, rim, rim),
                                   phase >= cardFrom && phase < cardUntil});
        }
        for (const auto& performer : performers)
            regions.push_back({performer.name, performer.region(), true, QStringLiteral("performer")});
        if (act == QStringLiteral("disco"))
            regions.push_back({QStringLiteral("dance.disco.ball"), discBox(discoBall(w, h, u)), true, QStringLiteral("scenery")});
        if (act == QStringLiteral("streamers"))
            for (int record = 0; record < 5; ++record)
                regions.push_back({QStringLiteral("dance.record.%1").arg(record), discBox(streamerRecord(record, w, h, u, t)), true,
                                   QStringLiteral("scenery")});
        return regions;
    }
    // Marks for visiting performers. Each act places them where they take part
    // in its scene instead of standing in its dancers' path.
    party_scene::Formation formation() const
    {
        party_scene::Formation result;
        const double w = width(), h = height(), u = std::min(w / 1440.0, h / 1000.0), t = seconds();
        if (!isVisible() || w < 2 || h < 2) return result;
        const auto facing = [](double velocity) { return velocity < 0 ? -1.0 : 1.0; };
        const QString act = currentAct();
        if (act == QStringLiteral("matrix") && des_) return view_.formation(w, h, t);
        if (act == QStringLiteral("kolo")) {
            // Two walkers turn a small ring inside the kolo, against its
            // direction; the flyer circles above the dancers with a record.
            const auto set = koloSet(w, h);
            for (int k = 0; k < 2; ++k) {
                const double a = -t * .34 + k * pi;
                result.walkers.push_back({set.center + QPointF(set.rx * .42 * std::cos(a), set.ry * .42 * std::sin(a)), 0,
                                          facing(std::sin(a)), false});
            }
            const double b = t * .21;
            result.flyers.push_back({set.center + QPointF(set.rx * .62 * std::cos(b), set.ry * .62 * std::sin(b)), h * .27,
                                     facing(-std::sin(b)), true});
            result.laneY = set.center.y() + set.ry + h * .07; result.laneAltitude = result.laneY - h * .40;
        } else if (act == QStringLiteral("tram")) {
            // Walkers wait on the platform in front of the tram; the flyer
            // patrols above its roof, in front of the overhead wire.
            const auto set = tramSet(w, h, u, t);
            const double platform = set.rail + 70 * u, flight = set.wire - 70 * u, s = t * .23;
            result.walkers = {{QPointF(w * .30, platform), 0, 1, false}, {QPointF(w * .70, platform), 0, -1, false}};
            result.flyers.push_back({QPointF(w * (.5 + .30 * std::sin(s)), set.rail + 34 * u), set.rail + 34 * u - flight,
                                     facing(std::cos(s)), false});
            result.laneY = platform; result.laneAltitude = platform - flight;
        } else if (act == QStringLiteral("conga")) {
            // The walkers join the end of the line; the flyer leads it.
            for (int k = 0; k < 2; ++k)
                result.walkers.push_back({congaPoint(w, h, t, fraction(.8 + t * .018 - (6 + k) * .11)), 0, 1, false});
            result.flyers.push_back({congaPoint(w, h, t, fraction(.8 + t * .018 + .07)), h * .24, 1, true});
            result.laneY = h * .80; result.laneAltitude = h * .40;
        } else if (act == QStringLiteral("stadium")) {
            // Walkers stand in the aisle between the rows; the flyer films the crowd.
            const double s = t * .19;
            result.walkers = {{QPointF(w * .28, h * .63), 0, 1, false}, {QPointF(w * .72, h * .63), 0, -1, false}};
            result.flyers.push_back({QPointF(w * (.5 + .34 * std::sin(s)), h * .63), h * .27, facing(std::cos(s)), false});
            result.laneY = h * .63; result.laneAltitude = h * .25;
        } else if (act == QStringLiteral("streamers")) {
            // Walkers dance between the fans; the flyer weaves along the ribbons.
            const double s = t * .2;
            result.walkers = {{QPointF(w * .40, h * .78), 0, 1, false}, {QPointF(w * .60, h * .78), 0, -1, false}};
            result.flyers.push_back({QPointF(w * (.5 + .32 * std::sin(s)), h * .74), h * (.20 + .05 * std::sin(s * 2.3)),
                                     facing(std::cos(s)), false});
            result.laneY = h * .80; result.laneAltitude = h * .40;
        } else {
            // Walkers dance on the floor in front of the fans; the flyer
            // circles the disco ball, passing in front of and behind it.
            const double b = t * .5;
            result.walkers = {{QPointF(w * .41, h * .79), 0, 1, false}, {QPointF(w * .59, h * .79), 0, -1, false}};
            result.flyers.push_back({QPointF(w * (.5 + .17 * std::cos(b)), h * (.62 + .045 * std::sin(b))), h * .26,
                                     facing(-std::sin(b)), false});
            result.laneY = h * .80; result.laneAltitude = h * .40;
        }
        result.keepClear = actRegions(act, cast(act, w, h, u, t), w, h, u, t);
        result.keepClear.insert(result.keepClear.end(), propRegions_.begin(), propRegions_.end());
        return result;
    }
    QColor color(int index) const
    {
        const QColor palette[] = {QColor("#63efff"), QColor("#ff6bc9"), QColor("#ffd166"), QColor("#8b81ff")};
        return palette[(index + songRevision_ + (cool_ ? 0 : 2)) % 4];
    }
    void submitDisco(party_scene::Frame& frame, double w, double h, double u, double t)
    {
        const Disc disc = discoBall(w, h, u); const QPointF ball = disc.center; const double radius = disc.radius;
        const double horizon = h * .59, bottom = h * 1.03;
        frame.add(QStringLiteral("dance.disco.lights"), party_scene::groundDepth(.59), [&](QPainter& p) {
            p.setPen(Qt::NoPen);
            for (int i = 0; i < 4; ++i) {
                const double end = w * (.12 + i * .255 + .045 * std::sin(t * .13 + i));
                QLinearGradient light(ball, QPointF(end, bottom));
                light.setColorAt(0, opacity(color(i), .02)); light.setColorAt(1, opacity(color(i), .11 + .025 * pulse_));
                p.setBrush(light); p.drawPolygon(QPolygonF{ball + QPointF(-radius * .4, 0), ball + QPointF(radius * .4, 0),
                    QPointF(end + w * .11, bottom), QPointF(end - w * .11, bottom)});
            }
        });
        frame.ground(QStringLiteral("dance.disco.floor"), [&](QPainter& p) {
            for (int row = 0; row < 6; ++row) {
                const double a = std::pow(row / 6.0, 1.8), b = std::pow((row + 1) / 6.0, 1.8);
                const double y1 = horizon + (bottom - horizon) * a, y2 = horizon + (bottom - horizon) * b;
                for (int col = 0; col < 8; ++col) {
                    const double left = (col - 4) / 4.0, right = (col - 3) / 4.0;
                    const QPolygonF tile{QPointF(w * .5 + left * w * (.11 + .48 * a), y1),
                        QPointF(w * .5 + right * w * (.11 + .48 * a), y1),
                        QPointF(w * .5 + right * w * (.11 + .48 * b), y2),
                        QPointF(w * .5 + left * w * (.11 + .48 * b), y2)};
                    const QColor shade = color(col + row);
                    p.setBrush(opacity(shade, .045 + .035 * (1 + std::sin(t * .65 + col * .7 + row)) + .045 * pulse_));
                    p.setPen(QPen(opacity(shade, .25 + .09 * pulse_), 1.1 * u)); p.drawPolygon(tile);
                }
            }
        });
        frame.add(QStringLiteral("dance.disco.ball"), party_scene::groundDepth(.59), [&](QPainter& p) {
            p.setPen(QPen(QColor(160, 190, 210, 65), 1.4 * u)); p.drawLine(QPointF(ball.x(), 0), ball - QPointF(0, radius));
            p.setPen(Qt::NoPen); p.setBrush(QColor(15, 21, 35, 210)); p.drawEllipse(ball, radius, radius);
            for (int row = 0; row < 6; ++row) for (int col = 0; col < 14; ++col) {
                const double lat1 = -pi / 2 + row * pi / 6, lat2 = lat1 + pi / 6;
                const double lon1 = col * 2 * pi / 14 + t * .14, lon2 = lon1 + 2 * pi / 14;
                const double face = std::cos((lon1 + lon2) / 2);
                if (face <= 0) continue;
                auto point = [&](double lat, double lon) { return ball + QPointF(std::cos(lat) * std::sin(lon), std::sin(lat)) * radius; };
                const double shine = .27 + .55 * face * std::cos((lat1 + lat2) / 2);
                QColor tile = ((row + col) % 5 == 0) ? color(row + col) : QColor::fromRgbF(shine * .8, shine * .91, shine);
                p.setBrush(opacity(tile, .83)); p.setPen(QPen(QColor(12, 18, 32, 145), .9 * u));
                p.drawPolygon(QPolygonF{point(lat1, lon1), point(lat1, lon2), point(lat2, lon2), point(lat2, lon1)});
            }
            p.setBrush(Qt::NoBrush); p.setPen(QPen(opacity(color(0), .55), 2 * u)); p.drawEllipse(ball, radius, radius);
        });
    }
    void submitStreamers(party_scene::Frame& frame, double w, double h, double u, double t)
    {
        for (int ribbon = 0; ribbon < 7; ++ribbon) {
            QPainterPath path;
            for (int point = 0; point <= 48; ++point) {
                const double a = point / 48.0;
                const double x = w * (a * 1.2 - .1);
                const double y = h * (.51 + .18 * std::sin(a * pi * 2 + t * .2 + ribbon * .34)) + ribbon * 13 * u;
                point ? path.lineTo(x, y) : path.moveTo(x, y);
            }
            frame.add(QStringLiteral("dance.streamer.%1").arg(ribbon),
                      party_scene::groundDepth(.51 + ribbon * 13 * u / h), [&](QPainter& p) {
                p.setBrush(Qt::NoBrush); p.setPen(QPen(opacity(color(ribbon), .12), (11 + 2 * pulse_) * u, Qt::SolidLine, Qt::RoundCap)); p.drawPath(path);
                p.setPen(QPen(opacity(color(ribbon), .60), 2.7 * u, Qt::SolidLine, Qt::RoundCap)); p.drawPath(path);
            });
        }
        for (int record = 0; record < 5; ++record) {
            const Disc disc = streamerRecord(record, w, h, u, t); const QPointF center = disc.center; const double r = disc.radius;
            frame.add(QStringLiteral("dance.record.%1").arg(record), party_scene::groundDepth(center.y() / h), [&](QPainter& p) {
                p.setPen(QPen(opacity(color(record), .8), 2 * u)); p.setBrush(QColor(10, 15, 28, 220)); p.drawEllipse(center, r, r);
                p.setBrush(Qt::NoBrush); p.setPen(QPen(QColor(120, 150, 180, 65), u));
                for (int groove = 1; groove < 4; ++groove) p.drawEllipse(center, r * (.35 + groove * .14), r * (.35 + groove * .14));
                p.setPen(Qt::NoPen); p.setBrush(color(record)); p.drawEllipse(center, r * .24, r * .24);
                p.setBrush(QColor("#101522")); p.drawEllipse(center, 3 * u, 3 * u);
            });
        }
    }
    QString propTheme(bool toast) const { return toast ? QStringLiteral("cocktail") : theme_; }
    QJsonArray propThemeReport() const
    {
        QJsonArray themes;
        for (const auto& prop : booth::songThemes())
            themes.append(QJsonObject{{QStringLiteral("name"), prop.id},
                                      {QStringLiteral("carry"), prop.worn ? QStringLiteral("worn") : QStringLiteral("held")}});
        return themes;
    }
    // The headphones, fitted to a head box: a cup over each side of the head
    // and the band over its top. Drawing and placement both read this.
    struct WornShape { QRectF left, right, box; QPainterPath band; double bandPen = 0, cupPen = 0; };
    static WornShape headphonesAround(const QRectF& head)
    {
        WornShape shape;
        const double w = head.width() * .34, h = std::max(head.height() * .95, w * 1.5);
        shape.left = QRectF(head.left() - w * .55, head.center().y() - h / 2, w, h);
        shape.right = QRectF(head.right() - w * .45, head.center().y() - h / 2, w, h);
        const double crown = head.top() - head.height() * .9;
        shape.band.moveTo(shape.left.center().x(), shape.left.top());
        shape.band.cubicTo(shape.left.center().x(), crown, shape.right.center().x(), crown, shape.right.center().x(), shape.right.top());
        shape.bandPen = head.width() * .13; shape.cupPen = head.width() * .05;
        const double b = shape.bandPen / 2, c = shape.cupPen / 2;
        shape.box = shape.band.boundingRect().adjusted(-b, -b, b, b) | shape.left.adjusted(-c, -c, c, c)
            | shape.right.adjusted(-c, -c, c, c);
        return shape;
    }
    // Each cup covers its side of the head at the head's height, and the band
    // rises above the head.
    static bool wornFits(const WornShape& shape, const QRectF& head)
    {
        const auto covers = [&](const QRectF& cup, double edge) {
            return cup.left() < edge && cup.right() > edge && cup.center().y() > head.top() && cup.center().y() < head.bottom();
        };
        return covers(shape.left, head.left()) && covers(shape.right, head.right()) && shape.box.top() < head.top()
            && shape.box.width() < head.width() * 2;
    }
    // Where a prop goes on its carrier, clear of the carrier's own head and
    // body and of every obstacle: the act's other performers, its scenery,
    // its text and the props placed before this one. A worn prop takes the
    // carrier's head box. A held prop is tried beside the body on the
    // carrying hand's side, then on the other side, then raised above the
    // head on either side, at each scale from the largest down; the first
    // free place wins. The side and pose it had last frame are tried first, so
    // a prop changes hands only when its place is taken. Where nothing is
    // free, the place with the least overlap wins and its collisions are named.
    // What `box` crosses, in the carrier's units: the obstacles and, when
    // `own`, the carrier's head and body. `area` is the area crossed.
    static QStringList crossings(const Performer& carrier, const QRectF& box, bool own, const std::vector<Obstacle>& obstacles, double& area)
    {
        QStringList names; area = 0;
        const auto hit = [&](const QString& name, const QRectF& other) {
            const QRectF cut = box & other;
            if (!cut.isEmpty()) { names << name; area += cut.width() * cut.height(); }
        };
        if (own) hit(carrier.name, carrier.own());
        for (const auto& obstacle : obstacles) hit(obstacle.name, obstacle.box);
        return names;
    }
    PropPlacement placeProp(const Performer& carrier, const QString& theme, const std::vector<Obstacle>& obstacles,
                            const PropPlacement* last) const
    {
        PropPlacement place; place.theme = theme; place.worn = wornTheme(theme); place.side = carrier.handSide;
        const auto collisions = [&](const QRectF& box, bool own, double& area) { return crossings(carrier, box, own, obstacles, area); };
        double area = 0;
        if (place.worn) {
            // A worn prop moves with the head, so whatever crosses it crosses
            // the head too. Its crossings are reported; it is placed by fitting.
            const WornShape shape = headphonesAround(carrier.head);
            place.box = shape.box; place.collisions = collisions(shape.box, false, area);
            place.ok = wornFits(shape, carrier.head);
            return place;
        }
        // A held prop's extent comes from its own drawing, measured this frame.
        const QRectF shape = propBounds_.value(theme);
        struct Pose { int side; bool raised; };
        std::vector<Pose> poses{{carrier.handSide, false}, {-carrier.handSide, false}, {carrier.handSide, true}, {-carrier.handSide, true}};
        if (last && !last->worn) {
            const auto previous = std::find_if(poses.begin(), poses.end(),
                [&](const Pose& pose) { return pose.side == last->side && pose.raised == last->raised; });
            std::rotate(poses.begin(), previous, previous + 1);
        }
        PropPlacement best = place; double bestArea = std::numeric_limits<double>::infinity();
        for (const double scale : heldScales) for (const Pose& pose : poses) {
            PropPlacement candidate = place; candidate.scale = scale; candidate.side = pose.side; candidate.raised = pose.raised;
            if (pose.raised) {
                // Held up beside the top of the head, the prop's base just above it.
                candidate.grip = QPointF(pose.side * carrier.head.width() / 2,
                                         carrier.own().top() - propMargin - scale * std::max(0.0, shape.bottom()));
            } else {
                // Out on this side just far enough that the prop clears the head and the body.
                const double clear = pose.side > 0 ? carrier.own().right() + propMargin : carrier.own().left() - propMargin;
                const double inward = pose.side > 0 ? -shape.left() : shape.right();
                const double out = std::max(carrier.reach, pose.side * clear + scale * inward);
                if (out > carrier.maxReach) continue;
                candidate.grip = QPointF(pose.side * out, carrier.handY);
            }
            candidate.box = QRectF(candidate.grip + scale * shape.topLeft(), scale * shape.size());
            candidate.collisions = collisions(candidate.box, true, area);
            if (candidate.collisions.isEmpty()) { candidate.ok = true; return candidate; }
            if (area < bestArea) { bestArea = area; best = candidate; }
        }
        return best;
    }
    // Draws a placed prop on its carrier, in the carrier's upper-body units,
    // and reports the placement in the dance's status, in device pixels.
    void drawPlacedProp(QPainter& p, const Performer& carrier, const PropPlacement& place, double t)
    {
        if (place.worn) {
            const WornShape shape = headphonesAround(carrier.head);
            const QColor accent = color(0), ink("#0a1423"), white("#f2fbff");
            p.save();
            p.setBrush(Qt::NoBrush); p.setPen(QPen(accent, shape.bandPen, Qt::SolidLine, Qt::RoundCap)); p.drawPath(shape.band);
            p.setBrush(ink); p.setPen(QPen(white, shape.cupPen));
            const double round = shape.left.width() * .3;
            p.drawRoundedRect(shape.left, round, round); p.drawRoundedRect(shape.right, round, round);
            p.restore();
        } else {
            p.save(); p.translate(place.grip); p.scale(place.scale, place.scale); drawHeld(p, place.theme, t); p.restore();
        }
        const QTransform map = p.worldTransform();
        const auto rect = [&](const QRectF& r) {
            const QRectF d = map.mapRect(r); return QJsonArray{d.x(), d.y(), d.width(), d.height()};
        };
        const QPointF grip = map.map(place.grip);
        propReport_.append(QJsonObject{{QStringLiteral("carrier"), carrier.name}, {QStringLiteral("theme"), place.theme},
            {QStringLiteral("carry"), place.worn ? QStringLiteral("worn") : QStringLiteral("held")},
            {QStringLiteral("side"), place.side > 0 ? QStringLiteral("right") : QStringLiteral("left")},
            {QStringLiteral("pose"), place.worn ? QStringLiteral("on head") : place.raised ? QStringLiteral("raised") : QStringLiteral("beside")},
            {QStringLiteral("scale"), place.scale}, {QStringLiteral("grip"), QJsonArray{grip.x(), grip.y()}},
            {QStringLiteral("moving"), place.moving}, {QStringLiteral("speed"), place.speed},
            {QStringLiteral("resizing"), place.resizing},
            {QStringLiteral("box"), rect(place.box)}, {QStringLiteral("head"), rect(carrier.head)},
            {QStringLiteral("body"), rect(carrier.body)}, {QStringLiteral("own"), rect(carrier.own())},
            {QStringLiteral("collisions"), QJsonArray::fromStringList(place.collisions)},
            {place.worn ? QStringLiteral("fits") : QStringLiteral("clear"), place.ok}});
    }
    // A held prop at its grip, in prop units: it rises from (0, 0).
    void drawHeld(QPainter& p, const QString& theme, double t)
    {
        p.save(); p.rotate(3 * std::sin(t * .6));
        const QColor accent = color(0), ink("#0a1423"), white("#f2fbff");
        p.setPen(QPen(accent, 5, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin)); p.setBrush(ink);
        if (theme == QStringLiteral("bottles")) {
            p.setBrush(QColor("#087c68")); p.drawRoundedRect(QRectF(-29, -98, 58, 98), 13, 13);
            p.drawRoundedRect(QRectF(-12, -139, 24, 48), 5, 5);
            p.setBrush(accent); p.drawRoundedRect(QRectF(-16, -148, 32, 13), 4, 4);
            p.setPen(Qt::NoPen); p.setBrush(white); p.drawRoundedRect(QRectF(-22, -72, 44, 38), 5, 5);
            p.setBrush(ink); p.drawEllipse(QPointF(0, -53), 11, 11);
        } else if (theme == QStringLiteral("cocktail")) {
            p.setBrush(opacity(accent, .65)); p.drawPolygon(QPolygonF{QPointF(-60, -123), QPointF(60, -123), QPointF(0, -56)});
            p.drawLine(QPointF(0, -56), QPointF(0, -8)); p.drawLine(QPointF(-35, -8), QPointF(35, -8));
            p.setPen(QPen(white, 7, Qt::SolidLine, Qt::RoundCap)); p.drawLine(QPointF(22, -92), QPointF(47, -162));
            p.setPen(QPen(QColor("#a7ff85"), 5)); p.setBrush(QColor("#53933a")); p.drawEllipse(QPointF(-44, -123), 20, 20);
        } else if (theme == QStringLiteral("compass")) {
            p.drawEllipse(QPointF(0, -76), 64, 64);
            p.setPen(QPen(white, 5));
            for (int direction = 0; direction < 4; ++direction) {
                const double angle = direction * pi / 2;
                p.drawLine(QPointF(std::sin(angle) * 45, -76 + std::cos(angle) * 45), QPointF(std::sin(angle) * 55, -76 + std::cos(angle) * 55));
            }
            p.setPen(Qt::NoPen); p.setBrush(QColor("#ff795e")); p.drawPolygon(QPolygonF{QPointF(0, -129), QPointF(-16, -70), QPointF(15, -76)});
            p.setBrush(QColor("#75e7ff")); p.drawPolygon(QPolygonF{QPointF(0, -25), QPointF(-16, -70), QPointF(15, -76)});
        } else if (theme == QStringLiteral("dandelion")) {
            p.setPen(QPen(QColor("#88d88b"), 7, Qt::SolidLine, Qt::RoundCap)); p.drawLine(QPointF(0, 0), QPointF(0, -140));
            p.setBrush(QColor("#88d88b")); p.drawEllipse(QRectF(-42, -68, 40, 18)); p.drawEllipse(QRectF(2, -93, 40, 18));
            p.setPen(QPen(white, 4, Qt::SolidLine, Qt::RoundCap));
            for (int seed = 0; seed < 12; ++seed) {
                const double a = seed * 2 * pi / 12;
                const QPointF end(std::sin(a) * 54, -143 + std::cos(a) * 54);
                p.drawLine(QPointF(0, -143), end); p.drawLine(end + QPointF(-8, -5), end + QPointF(8, 5));
                p.drawLine(end + QPointF(5, -8), end + QPointF(-5, 8));
            }
            p.setPen(Qt::NoPen); p.setBrush(QColor("#ffe797")); p.drawEllipse(QPointF(0, -143), 10, 10);
        } else if (theme == QStringLiteral("embers")) {
            QPainterPath flame; flame.moveTo(0, 0); flame.cubicTo(-73, -32, -55, -91, -28, -143);
            flame.cubicTo(-20, -100, 8, -103, 12, -162); flame.cubicTo(80, -91, 76, -22, 0, 0);
            p.setPen(QPen(QColor("#ffc575"), 5)); p.setBrush(QColor("#ec5b38")); p.drawPath(flame);
            p.scale(.48, .65); p.setPen(Qt::NoPen); p.setBrush(QColor("#ffde72")); p.drawPath(flame);
        } else if (theme == QStringLiteral("speaker")) {
            p.drawRoundedRect(QRectF(-48, -144, 96, 144), 11, 11);
            p.setBrush(opacity(accent, .4)); p.drawEllipse(QPointF(0, -99), 28, 28); p.drawEllipse(QPointF(0, -37), 31, 31);
            p.setBrush(accent); p.drawEllipse(QPointF(0, -37), 11, 11);
        } else if (theme == QStringLiteral("microphone")) {
            p.setPen(QPen(accent, 20, Qt::SolidLine, Qt::RoundCap)); p.drawLine(QPointF(0, -5), QPointF(20, -93));
            p.setPen(QPen(white, 5)); p.setBrush(ink); p.drawEllipse(QRectF(-15, -165, 70, 86));
            p.drawLine(QPointF(-7, -127), QPointF(47, -127)); p.drawLine(QPointF(-6, -111), QPointF(45, -111));
        } else {
            p.drawEllipse(QPointF(0, -74), 64, 64); p.setPen(QPen(white, 3)); p.drawEllipse(QPointF(0, -74), 45, 45);
            p.setPen(Qt::NoPen); p.setBrush(accent); p.drawEllipse(QPointF(0, -74), 24, 24);
            p.setBrush(ink); p.drawEllipse(QPointF(0, -74), 5, 5);
        }
        p.restore();
    }
    static QRectF fanHead() { return QRectF(-33, -121, 66, 35); }
    static QRectF fanBody() { return QRectF(-27, -80, 54, 49); }
    void drawFan(QPainter& p, const Performer& fan, const PropPlacement* place, double t)
    {
        p.save(); p.translate(fan.at); p.scale(fan.scale, fan.scale);
        const QColor accent = color(fan.id + 1); const double bounce = fan.bounce, lift = fan.lift;
        const bool holding = place && !place->worn;
        p.setPen(QPen(accent, 5, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        for (int side : {-1, 1}) {
            p.drawPolyline(QPolygonF{QPointF(side * 13, -31 - bounce), QPointF(side * 21, -13), QPointF(side * 27, 0)});
            p.drawLine(QPointF(side * 27 - 9, 0), QPointF(side * 27 + 9, 0));
            const QPointF hand = holding && side == place->side ? place->grip - QPointF(0, bounce)
                                                                : QPointF(side * 43, -61 - 43 * lift - bounce);
            p.drawPolyline(QPolygonF{QPointF(side * 24, -67 - bounce), QPointF(side * 37, -56 - 24 * lift - bounce), hand});
            p.setBrush(accent); p.drawEllipse(hand, 5, 5);
        }
        p.translate(0, -bounce); p.setBrush(QColor("#0b1829")); p.setPen(QPen(accent, 3.5));
        p.drawRoundedRect(fanBody(), 8, 8); p.drawRoundedRect(fanHead(), 10, 10);
        p.setBrush(opacity(accent, .45)); p.drawEllipse(QPointF(0, -56), 16, 16);
        p.setPen(Qt::NoPen); p.setBrush(QColor("#e4fcff")); p.drawEllipse(QPointF(-12, -105), 4.5, 6); p.drawEllipse(QPointF(12, -105), 4.5, 6);
        p.setPen(QPen(QColor("#e4fcff"), 3, Qt::SolidLine, Qt::RoundCap)); p.drawArc(QRectF(-9, -105, 18, 15), 205 * 16, 130 * 16);
        if (place) drawPlacedProp(p, fan, *place, t);
        p.restore();
    }
    void submitStadium(party_scene::Frame& frame, double w, double h, double u, double t)
    {
        for (const auto& fan : cast_)
            frame.add(fan.name, party_scene::groundDepth(fan.at.y() / h), [&](QPainter& p) { drawFan(p, fan, placementOf(fan), t); });
        const double phase = stadiumCardPhase(t);
        if (phase >= cardFrom && phase < cardUntil) {
            const QRectF card = stadiumCard(w, h, u);
            QFont font(QStringLiteral("DejaVu Sans")); font.setPixelSize(qRound(46 * u)); font.setBold(true);
            const auto words = party_text::fit(static_cast<int>(t / 22) % 2 ? QStringLiteral("BIS!") : QStringLiteral("OPA!"), font,
                                               card.adjusted(14 * u, 8 * u, -14 * u, -8 * u), Qt::AlignCenter, 1, font.pixelSize() * .8);
            frame.text.insert(QStringLiteral("dance.stadium.card"), party_text::record(words));
            frame.add(QStringLiteral("dance.stadium.card"), party_scene::groundDepth(.51), [&](QPainter& p) {
                p.save(); p.setOpacity(std::clamp(std::min((phase - cardFrom) / .7, (cardUntil - phase) / .7), 0.0, 1.0));
                p.setPen(QPen(color(2), stadiumCardOutline(u))); p.setBrush(QColor("#0b1829")); p.drawRoundedRect(card, 14 * u, 14 * u);
                p.setPen(QColor("#f7fcff")); party_text::draw(p, words);
                p.restore();
            });
        }
    }
    // The conga leader's head is a disc; the others' heads are rounded boxes.
    static QRectF congaHead(int robot) { return robot == 0 ? QRectF(-34, -147, 68, 68) : QRectF(-30, -132, 60, 39); }
    static QRectF congaBody() { return QRectF(-25, -88, 50, 53); }
    // What rises above a robot's head: the leader's hat, the others' antennae.
    static QRectF congaHat(int robot) { return robot == 0 ? QRectF(-15, -171, 30, 26) : QRectF(-10, -153, 20, 22); }
    void submitConga(party_scene::Frame& frame, double w, double h, double u, double t)
    {
        QPainterPath trail;
        for (int point = 0; point <= 64; ++point) {
            const QPointF at = congaPoint(w, h, t, (point / 64.0 + .15) / 1.3) + QPointF(0, 8 * u);
            point ? trail.lineTo(at) : trail.moveTo(at);
        }
        frame.ground(QStringLiteral("dance.conga.trail"), [&](QPainter& p) {
            p.setBrush(Qt::NoBrush); p.setPen(QPen(opacity(color(0), .23), 2 * u, Qt::DashLine)); p.drawPath(trail);
        });
        for (const auto& performer : cast_) {
            const int robot = performer.id;
            const double x = performer.at.x(), y = performer.at.y(), gait = performer.gait, bounce = performer.bounce;
            const QColor accent = color(robot);
            frame.ground(QStringLiteral("dance.conga.shadow.%1").arg(robot), [&](QPainter& p) {
                p.save(); p.translate(x, y); p.scale(u * 1.45, u * 1.45);
                p.setPen(Qt::NoPen); p.setBrush(QColor(0, 0, 0, 70)); p.drawEllipse(QRectF(-38, -1, 76, 10));
                p.restore();
            });
            frame.add(performer.name, party_scene::groundDepth(y / h), [&](QPainter& p) {
                p.save(); p.translate(x, y); p.scale(performer.scale, performer.scale);
                const PropPlacement* place = placementOf(performer);
                p.setPen(QPen(opacity(accent, .88), 6, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
                for (int side : {-1, 1}) {
                    const double step = side * gait;
                    const QPointF hip(side * 13, -36 - bounce);
                    const QPointF knee(side * (20 + 6 * step), -17 - 3 * step);
                    const QPointF foot(side * (22 - 7 * step), -2 - std::max(0.0, step) * 8);
                    p.drawPolyline(QPolygonF{hip, knee, foot});
                    p.drawLine(foot - QPointF(7, 0), foot + QPointF(9, 0));
                    const QPointF shoulder(side * 24, -75 - bounce);
                    const QPointF elbow(side * 41, -69 - bounce + 9 * step);
                    const bool holding = place && !place->worn && side == place->side;
                    const bool waving = robot % 3 == 1 && side == -1 && !holding;
                    const QPointF hand = holding ? place->grip - QPointF(0, bounce)
                                                 : QPointF(side * 59, (waving ? -116 : -82) - bounce + 5 * step);
                    p.drawPolyline(QPolygonF{shoulder, elbow, hand});
                    p.setBrush(opacity(accent, .95)); p.drawEllipse(hand, 5, 5);
                }
                p.translate(0, -bounce);
                p.setPen(QPen(opacity(accent, .9), 2.5)); p.setBrush(QColor(13, 22, 36, 235));
                p.drawRoundedRect(congaBody(), 9, 9);
                p.setBrush(opacity(accent, .15)); p.drawEllipse(QPointF(0, -61), 16, 16);
                p.setBrush(opacity(accent, .65)); p.drawEllipse(QPointF(0, -61), 6 + 2 * pulse_, 6 + 2 * pulse_);
                if (robot == 0) {
                    p.setBrush(QColor(8, 13, 25, 245)); p.drawEllipse(congaHead(robot));
                    p.setBrush(Qt::NoBrush); p.setPen(QPen(opacity(accent, .35), 1));
                    for (int ring = 0; ring < 3; ++ring) p.drawEllipse(QPointF(0, -113), 20 + ring * 4, 20 + ring * 4);
                    p.setPen(Qt::NoPen); p.setBrush(color(1)); p.drawEllipse(QPointF(0, -113), 14, 14);
                    p.setBrush(color(2)); p.drawPolygon(QPolygonF{QPointF(-13, -146), QPointF(0, -169), QPointF(13, -146)});
                } else {
                    p.setPen(QPen(opacity(accent, .9), 2.5)); p.setBrush(QColor(13, 22, 36, 245));
                    p.drawRoundedRect(congaHead(robot), 10, 10);
                    p.drawLine(QPointF(0, -132), QPointF(5 * gait, -145));
                    p.setBrush(accent); p.drawEllipse(QPointF(5 * gait, -148), 4, 4);
                }
                p.setPen(Qt::NoPen); p.setBrush(QColor("#ccfbff"));
                p.drawEllipse(QPointF(-11, -115), 4, 6); p.drawEllipse(QPointF(11, -115), 4, 6);
                p.setBrush(Qt::NoBrush); p.setPen(QPen(QColor("#ccfbff"), 2));
                p.drawArc(QRectF(-8, -115, 16, 16), 205 * 16, 130 * 16);
                if (place) drawPlacedProp(p, performer, *place, t);
                p.restore();
            });
        }
    }
    void submitKolo(party_scene::Frame& frame, double w, double h, double u, double t)
    {
        struct Dancer { QPointF foot, shoulder; double scale, step, bounce; int id; };
        std::array<Dancer, 8> dancers;
        std::array<QPointF, 8> hands;
        const auto set = koloSet(w, h);
        const QPointF center = set.center;
        const double rx = set.rx, ry = set.ry;
        frame.ground(QStringLiteral("dance.kolo.floor"), [&](QPainter& p) {
            p.setBrush(QColor(8, 20, 34, 70)); p.setPen(QPen(opacity(color(0), .26), 3 * u));
            p.drawEllipse(center + QPointF(0, 9 * u), rx + 35 * u, ry + 20 * u);
        });
        for (int i = 0; i < 8; ++i) {
            const double angle = t * .15 + i * 2 * pi / 8, depth = std::sin(angle);
            const double step = std::sin(t * 3.6 + i * .12), scale = u * (1.40 + .20 * depth);
            const QPointF foot = center + QPointF(rx * std::cos(angle), ry * depth);
            const double bounce = (5 * std::abs(step) + 2 * pulse_) * scale;
            dancers[i] = {foot, foot - QPointF(0, 73 * scale + bounce), scale, step, bounce, i};
        }
        for (int i = 0; i < 8; ++i)
            hands[i] = (dancers[i].shoulder + dancers[(i + 1) % 8].shoulder) * .5 + QPointF(0, -12 * u * std::sin(t * 1.8));
        std::sort(dancers.begin(), dancers.end(), [](const Dancer& a, const Dancer& b) { return a.foot.y() < b.foot.y(); });
        for (const auto& d : dancers) {
            const QColor accent = color(d.id);
            frame.ground(QStringLiteral("dance.kolo.shadow.%1").arg(d.id), [&](QPainter& p) {
                p.save(); p.translate(d.foot); p.scale(d.scale, d.scale);
                p.setPen(Qt::NoPen); p.setBrush(QColor(0, 0, 0, 65)); p.drawEllipse(QRectF(-36, -2, 72, 12));
                p.restore();
            });
            frame.add(QStringLiteral("dance.kolo.dancer.%1").arg(d.id), party_scene::groundDepth(d.foot.y() / h), [&](QPainter& p) {
                // Each dancer keeps both arms at the shared hand coordinates.
                p.setPen(QPen(opacity(color(d.id), .95), 6 * u, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
                for (const auto& hand : {hands[(d.id + 7) % 8], hands[d.id]}) {
                    const double side = hand.x() < d.shoulder.x() ? -1 : 1;
                    const QPointF shoulder = d.shoulder + QPointF(side * 23 * d.scale, 0);
                    p.drawPolyline(QPolygonF{shoulder, (shoulder + hand) * .5 + QPointF(0, 8 * u), hand});
                }
                p.setBrush(QColor("#fff1b8")); p.drawEllipse(hands[d.id], 5 * u, 5 * u);
                p.save(); p.translate(d.foot); p.scale(d.scale, d.scale);
                const double bounce = d.bounce / d.scale;
                p.setPen(QPen(accent, 5, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
                for (int side : {-1, 1}) {
                    const double step = side * d.step;
                    const QPointF foot(side * 27 + d.step * 7, -std::max(0.0, step) * 10);
                    p.drawPolyline(QPolygonF{QPointF(side * 13, -34 - bounce), QPointF(side * 21, -17 - step * 5), foot});
                    p.drawLine(foot - QPointF(9, 0), foot + QPointF(9, 0));
                }
                p.translate(0, -bounce); p.setBrush(QColor("#0b2033")); p.setPen(QPen(accent, 3.5));
                p.drawRoundedRect(QRectF(-27, -83, 54, 49), 8, 8);
                p.drawRoundedRect(QRectF(-34, -128, 68, 37), 10, 10);
                p.drawLine(QPointF(0, -128), QPointF(0, -143));
                p.setBrush(accent); p.drawEllipse(QPointF(0, -146), 5, 5);
                p.setBrush(opacity(accent, .45)); p.drawEllipse(QPointF(0, -59), 15 + pulse_, 15 + pulse_);
                p.setPen(Qt::NoPen); p.setBrush(QColor("#edffff"));
                p.drawEllipse(QPointF(-12, -112), 5, 6); p.drawEllipse(QPointF(12, -112), 5, 6);
                p.setPen(QPen(QColor("#edffff"), 3, Qt::SolidLine, Qt::RoundCap));
                p.drawArc(QRectF(-10, -111, 20, 16), 205 * 16, 130 * 16);
                p.restore();
            });
        }
    }
    void submitTram(party_scene::Frame& frame, double w, double h, double u, double t)
    {
        // A travelling city backdrop and one large blue tram, with dancing passengers.
        for (int building = 0; building < 9; ++building) {
            const double x = w * (fraction(building / 9.0 - t * .011) * 1.2 - .1);
            const double height = (125 + (building * 53) % 110) * u, bottom = h * .69;
            frame.add(QStringLiteral("dance.tram.building.%1").arg(building), party_scene::groundDepth(.49), [&](QPainter& p) {
                p.setPen(QPen(opacity(color(building), .35), 2 * u));
                p.setBrush(QColor(15, 34 + building % 3 * 7, 56, 210));
                p.drawRoundedRect(QRectF(x, bottom - height, w * .12, height), 5 * u, 5 * u);
                for (int row = 0; row < 4; ++row) for (int col = 0; col < 3; ++col) {
                    p.setPen(Qt::NoPen); p.setBrush(opacity(color(building + row), .28 + .15 * pulse_));
                    p.drawRect(QRectF(x + (15 + col * 27) * u, bottom - height + (20 + row * 35) * u, 13 * u, 20 * u));
                }
            });
        }
        const auto set = tramSet(w, h, u, t);
        const double rail = set.rail;
        frame.ground(QStringLiteral("dance.tram.rails"), [&](QPainter& p) {
            p.setPen(QPen(QColor("#92b9ca"), 3 * u)); p.drawLine(QPointF(0, rail), QPointF(w, rail));
            p.drawLine(QPointF(0, rail + 17 * u), QPointF(w, rail + 17 * u));
            for (int tie = 0; tie < 28; ++tie) {
                const double x = w * fraction(tie / 28.0 - t * .04);
                p.setPen(QPen(QColor(72, 93, 108, 150), 4 * u)); p.drawLine(QPointF(x, rail), QPointF(x - 8 * u, rail + 17 * u));
            }
        });
        const double tw = set.width, th = set.height, x = set.x, y = set.y;
        const float depth = party_scene::groundDepth(rail / h);
        // The destination sign: the line number on the left, then, as on a
        // real tram, the destination and the next stop in turn.
        const QRectF sign = tramSignPanel(set, u).adjusted(10 * u, 0, -10 * u, 0);
        QFont signFont(QStringLiteral("DejaVu Sans")); signFont.setPixelSize(qRound(18 * u)); signFont.setBold(true);
        const auto route = party_text::fit(QStringLiteral("30"), signFont, QRectF(sign.left(), sign.top(), 34 * u, sign.height()),
                                           Qt::AlignLeft | Qt::AlignVCenter, 1, signFont.pixelSize() * .8);
        const auto stop = party_text::fit(static_cast<int>(t / 4) % 2 ? QStringLiteral("SLJEDEĆA: REFREN") : QStringLiteral("LARICS"), signFont,
                                          sign.adjusted(46 * u, 0, -46 * u, 0), Qt::AlignCenter, 1, signFont.pixelSize() * .8);
        frame.text.insert(QStringLiteral("dance.tram.route"), party_text::record(route));
        frame.text.insert(QStringLiteral("dance.tram.sign"), party_text::record(stop));
        frame.add(QStringLiteral("dance.tram.wire"), depth, [&](QPainter& p) {
            p.setPen(QPen(QColor("#c5e0ea"), 3 * u));
            p.drawLine(QPointF(0, set.wire), QPointF(w, set.wire));
        });
        frame.add(QStringLiteral("dance.tram.body"), depth, [&](QPainter& p) {
            p.setPen(QPen(QColor("#c5e0ea"), 3 * u));
            const double pole = x + tw * .55;
            p.drawPolyline(QPolygonF{QPointF(pole - 35 * u, y), QPointF(pole + 15 * u, y - 34 * u),
                QPointF(pole - 20 * u, y - 65 * u), QPointF(pole + 35 * u, y - 65 * u)});
            for (double fraction : {.16, .25, .72, .81}) {
                const QPointF axle(x + tw * fraction, y + th + 10 * u);
                p.setPen(QPen(QColor("#c8e6f3"), 3 * u)); p.setBrush(QColor("#081320")); p.drawEllipse(axle, 25 * u, 25 * u);
                p.drawLine(axle - QPointF(std::cos(t * 4) * 18 * u, std::sin(t * 4) * 18 * u),
                           axle + QPointF(std::cos(t * 4) * 18 * u, std::sin(t * 4) * 18 * u));
            }
            QLinearGradient body(0, y, 0, y + th); body.setColorAt(0, QColor("#55bfff")); body.setColorAt(1, QColor("#0752b6"));
            p.setPen(QPen(QColor("#bceeff"), 3 * u)); p.setBrush(body); p.drawRoundedRect(QRectF(x, y, tw, th), 25 * u, 25 * u);
            const double windowGap = 12 * u, windowWidth = (tw - 38 * u - 5 * windowGap) / 6;
            for (int passenger = 0; passenger < 6; ++passenger) {
                const QRectF window(x + 19 * u + passenger * (windowWidth + windowGap), y + 43 * u, windowWidth, 147 * u);
                p.setPen(QPen(QColor("#c6edff"), 3 * u)); p.setBrush(QColor("#0b243d")); p.drawRoundedRect(window, 10 * u, 10 * u);
                p.save(); p.setClipRect(window.adjusted(2 * u, 2 * u, -2 * u, -2 * u));
                drawFan(p, fanPerformer(QStringLiteral("dance.tram.passenger.%1").arg(passenger),
                                        QPointF(window.center().x(), window.bottom() + 25 * u), u * 1.13,
                                        .6 + .35 * std::sin(t * 2.6 + passenger * .8), passenger, false, 1), nullptr, t);
                p.restore();
            }
            p.setPen(Qt::NoPen); p.setBrush(QColor("#07263e"));
            p.drawRoundedRect(tramSignPanel(set, u), 5 * u, 5 * u);
            p.setPen(QColor("#ffe59b")); party_text::draw(p, route); party_text::draw(p, stop);
            p.setPen(QPen(QColor("#e1f7ff"), 3 * u)); p.drawLine(QPointF(x + 16 * u, y + 207 * u), QPointF(x + tw - 16 * u, y + 207 * u));
            p.setPen(Qt::NoPen); p.setBrush(QColor("#ffe9aa"));
            p.drawRoundedRect(QRectF(x + tw - 38 * u, y + 215 * u, 24 * u, 12 * u), 4 * u, 4 * u);
            p.setBrush(QColor("#ff9275")); p.drawRoundedRect(QRectF(x + 14 * u, y + 215 * u, 15 * u, 12 * u), 4 * u, 4 * u);
        });
    }
    // The act's confetti drift over the whole stage, photographs and captions
    // included, so each piece is a front actor rather than part of scene depth.
    void submitConfetti(party_scene::Frame& frame, double w, double h, double u, double t)
    {
        for (int i = 0; i < 24; ++i) {
            const double age = fraction(i * .61803398875 + t * (.025 + (i % 5) * .002));
            const double fade = std::sin(age * pi);
            const double x = w * fraction(i * .754877666 + .027 * std::sin(t * .3 + i));
            const double y = h * (1.08 - age * .88);
            frame.front(QStringLiteral("dance.confetti.%1").arg(i), [&](QPainter& p) {
                p.setPen(Qt::NoPen);
                p.translate(x, y); p.rotate(t * (12 + i % 9) + i * 37);
                p.setBrush(opacity(color(i), fade * (.24 + .17 * energy_ + .12 * pulse_)));
                p.drawRoundedRect(QRectF(-4.5 * u, -12 * u, 9 * u, (18 + i % 6) * u), u, u);
            });
        }
    }
    QPointer<CubeWidget> cube_;
    QPointer<party_scene::Scene> scene_;
    QPointer<party_scene::Formations> formations_;
    QPointer<party_scene::Commands> commands_;
    QPointer<qtra::Des> des_;
    bool quitting_ = false;   // the application is about to quit (aboutToQuit)
    party_scene::DesView view_;
    qtra::DesMirror mirror_;   // the controller as the board reads it
    QString onStage_ = QStringLiteral("disco");
    QPointer<QPushButton> lensButton_;
    bool lensZoom_ = true;
    quint64 actToken_ = 0;
    QHash<qint64, party_scene::CommandReply> volleyReplies_;
    qint64 volleyRuns_ = 0;
    double burstStart_ = -100; int bursts_ = 0;
    QTimer poll_; QElapsedTimer clock_, frameClock_; QLocalSocket socket_;
    double clockOffset_ = 0;
    QByteArray buffer_, bytes_; QString stateFile_, socketPath_, audioError_, stateError_, act_, songKey_;
    QString theme_ = QStringLiteral("record"), automaticTheme_ = QStringLiteral("record"), themeSource_ = QStringLiteral("automatic");
    quint64 frames_ = 0, beats_ = 0; qint64 formStartedAt_ = 0, formIntervalMs_ = 60000;
    QHash<QString, QRectF> propBounds_; QJsonArray propReport_, regionReport_;
    std::vector<Performer> cast_; std::vector<party_scene::KeepClear> regions_, propRegions_; QHash<QString, PropPlacement> placements_;
    QHash<QString, PropMotion> propMotion_;
    int cycle_ = 0, songRevision_ = 0; double pulse_ = 0, bpm_ = 0, drawMs_ = 0, energy_ = .7; bool cool_ = true;
};

QPointer<PartyDance> dance;
constexpr const char* descriptorName = "LARICS procedural party dance";
// Defined below; run answers describe from it.
extern const RuntimeAgentSnippet descriptor;
module_handover::Keeper keeper;
// Everything a new generation needs to come up as this one is, in the fields
// of a run request (module_handover.h). "resume" is what it continues from
// rather than sets: the act, its cycle and the form timer as they run, and the
// song and theme the props follow.
QJsonObject handover(const PartyDance& d)
{
    return {{QStringLiteral("stateFile"), d.stateFile_}, {QStringLiteral("agentSocket"), d.socketPath_},
            {QStringLiteral("act"), d.act_},
            {QStringLiteral("startAct"), danceActs().value(d.cycle_)},
            {QStringLiteral("formSeconds"), double(d.formIntervalMs_ / 1000)},
            {QStringLiteral("resume"), QJsonObject{
                {QStringLiteral("act"), d.act_}, {QStringLiteral("cycle"), d.cycle_},
                {QStringLiteral("formStartedAt"), d.formStartedAt_}, {QStringLiteral("formIntervalMs"), d.formIntervalMs_},
                {QStringLiteral("songKey"), d.songKey_}, {QStringLiteral("songRevision"), d.songRevision_},
                {QStringLiteral("automaticTheme"), d.automaticTheme_}, {QStringLiteral("theme"), d.theme_},
                {QStringLiteral("themeSource"), d.themeSource_}}},
            {QStringLiteral("lensZoom"), d.lensZoom_}};
}
void PartyDance::keep()
{
    if (cameUp_) keeper.write(handover(*this));
}
void release(const RuntimeAgentHost* host)
{
    if (!host || host->abi_version != RUNTIME_AGENT_ABI) return;
    if (!qApp || QThread::currentThread() != qApp->thread()) {
        host->fail(host->invocation_context, "Use the GUI executor to release party dance"); return;
    }
    // The render executor runs on the GUI thread as well, inside the cube's
    // paintGL with the cube's own context current; a widget deleted there goes
    // in the middle of Qt's repaint.
    if (qtra::drawingWidget()) {
        host->fail(host->invocation_context, "Use the GUI executor (executor=gui) to release party dance; under the render executor it would "
                                             "delete its widget in the middle of the cube's paint"); return;
    }
    if (!dance) { host->complete_json(host->invocation_context, "{\"removed\":false}"); return; }
    keeper.writeLast(handover(*dance));
    delete dance.data();
    module_handover::markReleased(host, descriptorName);
    host->complete_json(host->invocation_context, "{\"removed\":true}");
}
void run(const RuntimeAgentHost* host)
{
    if (!host || host->abi_version != RUNTIME_AGENT_ABI) return;
    auto request = module_handover::request(host);
    if (module_handover::answerDescribe(host, request, descriptor, !dance.isNull())) return;
    auto* cube = static_cast<CubeWidget*>(host->find_qobject(host->agent_context, "cubeView"));
    if (!cube || QThread::currentThread() != cube->thread()) { host->fail(host->invocation_context, "Use the GUI executor with cubeView available"); return; }
    if (request.value(QStringLiteral("handover")).toBool()) {
        module_handover::complete(host, dance ? handover(*dance) : module_handover::handed(host, descriptorName)); return;
    }
    // The render executor runs on the GUI thread as well, inside the cube's
    // paintGL with the cube's own context current. A widget built and shown
    // there goes in the middle of Qt's repaint.
    if (qtra::drawingWidget()) {
        host->fail(host->invocation_context, "Use the GUI executor (executor=gui) to run party dance; under the render executor it would build "
                                             "and show its widget in the middle of the cube's paint"); return;
    }
    if (request.value(QStringLiteral("restore")).toBool()) { release(host); return; }
    keeper.attach(host, descriptorName);
    // A generation coming up takes what the previous one handed over as
    // defaults under the request's own fields. With "resume" it continues the
    // act, its cycle and the form timer where they are, so the fields that
    // would set them anew, and restart the timer, are not applied from the
    // handover.
    const bool comingUp = !dance;
    if (comingUp) {
        QJsonObject handed = module_handover::handed(host, descriptorName);
        if (handed.contains(QStringLiteral("resume")) || request.contains(QStringLiteral("resume")))
            for (const char* field : {"act", "startAct", "formSeconds"}) handed.remove(QLatin1String(field));
        request = module_handover::withHandover(handed, request);
    }
    // Read when this generation comes up; a running one has nothing to resume.
    const QJsonObject resume = request.take(QStringLiteral("resume")).toObject();
    if (request.contains(QStringLiteral("act"))) {
        const QString act = request.value(QStringLiteral("act")).toString();
        if (act != QStringLiteral("auto") && !danceActs().contains(act)) {
            host->fail(host->invocation_context, ("act must be auto or one of " + danceActs().join(QStringLiteral(", "))).toUtf8().constData()); return;
        }
    }
    if (request.contains(QStringLiteral("startAct")) && !danceActs().contains(request.value(QStringLiteral("startAct")).toString())) {
        host->fail(host->invocation_context, "startAct must name a supported dance act"); return;
    }
    if (request.contains(QStringLiteral("clockSeconds"))) {
        const auto value = request.value(QStringLiteral("clockSeconds"));
        if (!value.isDouble() || !std::isfinite(value.toDouble()) || value.toDouble() < 0 || value.toDouble() > 1e6) {
            host->fail(host->invocation_context, "clockSeconds must be a number from 0 to 1000000"); return;
        }
    }
    if (request.contains(QStringLiteral("formSeconds"))) {
        const auto value = request.value(QStringLiteral("formSeconds")); const double seconds = value.toDouble();
        if (!value.isDouble() || !std::isfinite(seconds) || seconds < 1 || seconds > 600 || seconds != std::floor(seconds)) {
            host->fail(host->invocation_context, "formSeconds must be a whole number from 1 to 600"); return;
        }
    }
    if (!dance) {
        if (cube->findChild<QWidget*>(QStringLiteral("partyDance"), Qt::FindDirectChildrenOnly)) {
            host->fail(host->invocation_context, "Release the previous party dance module first"); return;
        }
        auto* scene = party_scene::Scene::acquire(cube);
        if (!scene) { host->fail(host->invocation_context, "Release the incompatible party scene owners first"); return; }
        dance = new PartyDance(cube, scene, resume);
    }
    if (!request.isEmpty()) dance->configure(request);
    module_handover::markInstalled(host, descriptorName);
    dance->cameUp_ = true;
    dance->keep();
    host->complete_json(host->invocation_context, QJsonDocument(dance->status()).toJson(QJsonDocument::Compact).constData());
}
const RuntimeAgentSnippet descriptor{RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), descriptorName, &run, &release,
                                     "gui"};
}
extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init() { return &descriptor; }
