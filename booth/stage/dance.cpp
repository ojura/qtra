// The dance is a party layer in a module of its own. It subscribes to the
// audio.beat events published by the audio module and submits its actors to
// the shared scene.
#include "agent/agent_abi.h"
#include "cube_widget.h"
#include "agent/discrete_events.h"
#include "commands.h"
#include "des_commands.h"
#include "des_view.h"
#include "formation.h"
#include "scene_defaults.h"
#include "themes.h"
#include "widget_looks.h"
#include "demo/scene.h"
#include "agent/module_handover.h"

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
#include <utility>
#include <vector>

namespace {
using scene::arcUnits;
using scene::lapSeconds;
using scene::msPerSecond;
using scene::nsPerMs;
using text_fit::rectJson;
constexpr double pi = 3.14159265358979323846;
double fraction(double value) { return value - std::floor(value); }
QColor opacity(QColor color, double value) { color.setAlphaF(std::clamp(value, 0.0, 1.0)); return color; }
// This table lists the acts in the order of the rotation, each with its
// Croatian name. The rotation, the controller's jobs and rules, and the act
// names in the Magic box are all built from it.
struct DanceAct { QString key, label; };
const std::vector<DanceAct>& danceActTable()
{
    static const std::vector<DanceAct> acts{{QStringLiteral("disco"), QStringLiteral("disko")}, {QStringLiteral("streamers"), QStringLiteral("trake")},
        {QStringLiteral("conga"), QStringLiteral("konga")}, {QStringLiteral("stadium"), QStringLiteral("stadion")}, {QStringLiteral("kolo"), QStringLiteral("kolo")},
        {QStringLiteral("tram"), QStringLiteral("tramvaj")}, {QStringLiteral("matrix"), QStringLiteral("matrica")}};
    return acts;
}
// Returns the Croatian name of the act that draws the controller.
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
// prop is drawn upward from a grip at its base, beside its carrier's body; a
// worn prop is drawn around the carrier's head, fitted to the head's drawn
// box.
bool supportedTheme(const QString& theme) { return booth::songTheme(theme) != nullptr; }
bool wornTheme(const QString& theme)
{
    const auto* found = booth::songTheme(theme);
    return found && found->worn;
}

// Geometry of a set, shared by an act's drawing and by the marks offered to
// visiting performers.
struct KoloSet { QPointF center; double rx, ry; };
struct TramSet { double rail, x, y, width, height, wire; };

// The dance's layout unit: one unit is a pixel on a 1440 x 1000 pane.
struct DanceLayout { static constexpr double referenceWidth = 1440, referenceHeight = 1000; };
double danceUnit(double w, double h) { return std::min(w / DanceLayout::referenceWidth, h / DanceLayout::referenceHeight); }

// The structs below hold each act's measures, colours and marks. Places on the
// pane are shares of its width (x) and of its height (y, a row). Sizes are in
// the dance's layout unit, unless they are shares of the pane or in a
// performer's own units. Speeds are in radians, degrees or shares per second,
// depending on how the drawing code uses each value. A palette colour is the
// act's colour(i), and each struct defines the act's other colours. The marks
// are the places where the act puts the stage's visiting walkers and flyer,
// and its delivery lane (laneRow; a flyer crosses it at laneAltitude of the
// height).

// The disco: a mirror ball hangs on a thread over a lit floor, its lights
// falling from it to below the floor, and two fans dance at the sides.
struct DiscoAct {
    // The mirror ball: (ballX, ballY) is its centre, ball its radius and spin
    // its turning speed, and latitudes and longitudes divide it into tiles.
    // Every mirrorEvery-th tile is in a palette colour; the others are mirrors
    // with a brightness of shine, plus up to shineFace where they face the
    // viewer, tinted by mirrorRed and mirrorGreen. The remaining values are
    // the opacities and widths of the thread, the body, the tile edges and the
    // rim.
    static constexpr double ballX = .5, ballY = .36, ball = 105, spin = .14;
    static constexpr int latitudes = 6, longitudes = 14, mirrorEvery = 5;
    static constexpr double shine = .27, shineFace = .55, mirrorRed = .8, mirrorGreen = .91, tile = .83, tileEdge = .9, thread = 1.4, rim = 2, rimInk = .55;
    static QColor threadInk() { return QColor(160, 190, 210, 65); }
    static QColor body() { return QColor(15, 21, 35, 210); }
    static QColor tileEdgeInk() { return QColor(12, 18, 32, 145); }
    // The lights: one per palette colour, the first at lightFrom of the width
    // and each next one lightSpacing further, swaying by lightSway at
    // lightSwaySpeed. Each light reaches lightBase of the ball's radius to
    // each side at the ball, and lightSpread of the width to each side at
    // floorBottom.
    static constexpr int lights = 4;
    static constexpr double lightFrom = .12, lightSpacing = .255, lightSway = .045, lightSwaySpeed = .13, lightBase = .4, lightSpread = .11;
    static constexpr double lightTop = .02, lightInk = .11, lightPulse = .025;
    // The floor has rows x columns tiles from the horizon to floorBottom, and
    // the rows grow towards the bottom by the power rowGrowth. The floor
    // reaches floorTop of the width to each side at the horizon and
    // floorSpread more at the bottom, and the opacity of each tile breathes.
    static constexpr int rows = 6, columns = 8;
    static constexpr double horizon = .59, floorBottom = 1.03, rowGrowth = 1.8, floorTop = .11, floorSpread = .48;
    static constexpr double tileInk = .045, tileBreath = .035, tileBreathSpeed = .65, tileColumnPhase = .7, tilePulse = .045;
    static constexpr double tileEdgeAlpha = .25, tileEdgePulse = .09, tileEdgeWidth = 1.1;
    // The marks: the walkers are in front of the fans, and the flyer circles
    // the ball, passing in front of it and behind it.
    static constexpr double walkerX = .41, walkerRow = .79, circleSpeed = .5, circleX = .17, circleRow = .62, circleY = .045, flyerAltitude = .26;
    static constexpr double laneRow = .80, laneAltitude = .40;
};

// Streamers: ribbons wave across the floor and records turn among them;
// the fans dance as in the disco.
struct StreamersAct {
    // The ribbons have `points` segments each and run from ribbonFrom of the
    // width across ribbonSpan, along ribbonRow and waving by ribbonWave, each
    // one ribbonSpacing lower than the one before. Each ribbon is drawn as a
    // glow and a core.
    static constexpr int ribbons = 7, points = 48;
    static constexpr double ribbonFrom = -.1, ribbonSpan = 1.2, ribbonRow = .51, ribbonWave = .18, waveSpeed = .2, ribbonPhase = .34, ribbonSpacing = 13;
    static constexpr double glow = .12, glowWidth = 11, glowPulse = 2, core = .60, coreWidth = 2.7;
    // The records circle (recordX, recordRow) at recordSpeed, recordReach of
    // the width to each side and recordRise of the height up and down. A
    // record's radius is recordRadius; it breathes by recordBreath and beats
    // by recordPulse.
    static constexpr int records = 5, grooves = 3;
    static constexpr double recordSpeed = .16, recordX = .5, recordReach = .29, recordRow = .58, recordRise = .14;
    static constexpr double recordRadius = 43, recordBreath = 9, recordPulse = 3, rim = .8, rimWidth = 2;
    static constexpr double grooveFrom = .35, grooveStep = .14, label = .24, hole = 3;
    static QColor vinyl() { return QColor(10, 15, 28, 220); }
    static QColor groove() { return QColor(120, 150, 180, 65); }
    static QColor holeInk() { return QColor("#101522"); }
    // The marks: the walkers are between the fans, and the flyer weaves along
    // the ribbons.
    static constexpr double walkerX = .40, walkerRow = .78, weaveSpeed = .2, weave = .32, flyerRow = .74, flyerAltitude = .20, flyerBob = .05, bobSpeed = 2.3;
    static constexpr double laneRow = .80, laneAltitude = .40;
};

// The disco and the streamers have two fans, at fanX and 1 - fanX of the
// width.
struct FansAct {
    static constexpr int fans = 2;
    static constexpr double fanX = .25, row = .69, scale = 1.6, lift = .45, liftSwing = .12, liftSpeed = .7;
};

// The stadium: two rows of fans do the wave, and a card rises over them from
// second cardFrom to second cardUntil of every cardCycle seconds. The act
// publishes the card's region cardLead seconds before the card shows and keeps
// it cardLead seconds after, so performers move away in time.
struct StadiumAct {
    static constexpr int rows = 2, columns = 4;
    static constexpr double fanX = .17, columnSpacing = .22, firstRow = .51, rowSpacing = .24, scale = 1.05, rowGrowth = .25;
    static constexpr double waveSpeed = .65, columnPhase = .8, rowPhase = .35, waveSharpness = 3;
    // The card is centred at (cardX, cardRow); the other values are its size,
    // outline, corners and words. It fades in and out over cardFade, and its
    // words change every cycle.
    static constexpr double cardCycle = 22, cardFrom = 1, cardUntil = 5, cardLead = .6, cardFade = .7;
    static constexpr double cardX = .5, cardRow = .27, cardWidth = 280, cardHeight = 94, outline = 4, corner = 14;
    static constexpr double words = 46, padX = 14, padY = 8, smallestShare = .8;
    static QColor cardInk() { return QColor("#0b1829"); }
    static QColor wordsInk() { return QColor("#f7fcff"); }
    // The marks: the walkers are in the aisle between the rows, and the flyer
    // films the crowd.
    static constexpr double walkerX = .28, aisle = .63, filmSpeed = .19, film = .34, flyerAltitude = .27, laneAltitude = .25;
};

// The conga: a line of six robots winds across the floor along a path through
// the pane, led by a robot in a hat.
struct CongaAct {
    // The path: progress from 0 to 1 runs from pathFrom across pathSpan of the
    // width, along pathRow and waving by pathWave.
    static constexpr double pathFrom = -.15, pathSpan = 1.3, pathRow = .63, pathWave = .07, pathSpeed = .20;
    // The line: the leader starts at progress `start`, each robot follows
    // `spacing` behind the one before, and the line moves `speed` of the path
    // a second.
    static constexpr int robots = 6, trailPoints = 64;
    static constexpr double start = .8, speed = .018, spacing = .11, scale = 1.45;
    static constexpr double gaitSpeed = 3.2, gaitPhase = .64, gaitBounce = 4, pulseBounce = 2;
    static constexpr double reach = 80, maxReach = 116, handY = -82, handStep = 5, wavingHandY = -116;
    // The trail followed by the robots, and the shadow under each robot.
    static constexpr double trailDrop = 8, trailInk = .23, trailWidth = 2;
    static QColor shadow() { return QColor(0, 0, 0, 70); }
    static constexpr QRectF shadowBox{-38, -1, 76, 10};
    // A robot's drawing in its own units: its limbs, body, chest light and
    // head. The leader's head is a disc with rings and a hat, and the other
    // robots' heads are rounded boxes with an antenna.
    static constexpr double limbInk = .88, limbWidth = 6, handInk = .95, hand = 5;
    static constexpr double bodyEdge = .9, bodyEdgeWidth = 2.5, bodyCorner = 9, headCorner = 10;
    static constexpr double chestLight = .15, chest = 16, chestCore = .65, chestCoreSize = 6, chestCorePulse = 2, chestY = -61;
    static constexpr int rings = 3;
    static constexpr double ringInk = .35, ringRadius = 20, ringStep = 4, headY = -113, face = 14, antennaSway = 5, antennaTip = 4;
    static QColor body() { return QColor(13, 22, 36, 235); }
    static QColor head() { return QColor(13, 22, 36, 245); }
    static QColor leaderHead() { return QColor(8, 13, 25, 245); }
    static QColor eyes() { return QColor("#ccfbff"); }
    // The marks: the walkers join the end of the line; the flyer leads it.
    static constexpr int firstWalker = robots;
    static constexpr double flyerAhead = .07, flyerAltitude = .24, laneRow = .80, laneAltitude = .40;
};

// The kolo: eight dancers hold hands in a ring on an oval floor.
struct KoloAct {
    static constexpr int dancers = 8;
    static constexpr double centreX = .5, centreRow = .65, radiusX = .32, radiusY = .13;
    static constexpr double turnSpeed = .15, stepSpeed = 3.6, stepPhase = .12, scale = 1.40, depthScale = .20;
    static constexpr double stepBounce = 5, pulseBounce = 2, shoulderHeight = 73, handSway = 12, handSpeed = 1.8;
    // The floor under the ring.
    static constexpr double floorDrop = 9, floorX = 35, floorY = 20, floorEdge = .26, floorEdgeWidth = 3;
    static QColor floor() { return QColor(8, 20, 34, 70); }
    static QColor shadow() { return QColor(0, 0, 0, 65); }
    static constexpr QRectF shadowBox{-36, -2, 72, 12};
    // The arms from each dancer to the hands shared with its neighbours, in
    // layout units, and the dancer's drawing, in its own units.
    static constexpr double armInk = .95, armWidth = 6, shoulderX = 23, elbowSag = 8, hand = 5;
    static constexpr double limbWidth = 5, bodyEdgeWidth = 3.5, bodyCorner = 8, headCorner = 10, antennaTip = 5, chestLight = .45, chest = 15;
    static constexpr QRectF bodyBox{-27, -83, 54, 49}, headBox{-34, -128, 68, 37};
    static QColor handInk() { return QColor("#fff1b8"); }
    static QColor bodyInk() { return QColor("#0b2033"); }
    static QColor eyes() { return QColor("#edffff"); }
    // The marks: two walkers turn a small ring inside the kolo against its
    // direction; the flyer circles above the dancers with a record.
    static constexpr double walkerSpeed = .34, walkerRing = .42, flyerSpeed = .21, flyerRing = .62, flyerAltitude = .27;
    static constexpr double laneBelow = .07, laneAltitude = .40;
};

// The tram: a large blue tram sways on its rails through a travelling city,
// dancing passengers in its windows and its destination sign above them.
struct TramAct {
    // The tram's rail row, width, height, sway, lift and bob, and the distance
    // of its wire above the tram's roof.
    static constexpr double rail = .79, widthShare = .79, height = 245, swayX = .065, swaySpeed = .17, lift = 24, bob = 2, bobSpeed = 4, wire = 65;
    // The destination sign: its inset in the tram's top, the inset of its
    // text, and the widths for the route number and for the stop. The stop's
    // text changes every stopSeconds.
    static constexpr double signX = 20, signY = 9, signHeight = 26, signCorner = 5, signInset = 10, signPixels = 18;
    static constexpr double routeWidth = 34, stopInset = 46, stopSeconds = 4, smallestShare = .8;
    static QColor signInk() { return QColor("#07263e"); }
    static QColor signWords() { return QColor("#ffe59b"); }
    // The city: the buildings passing behind the tram.
    static constexpr int buildings = 9, windowRows = 4, windowColumns = 3;
    static constexpr double cityRow = .49, cityBottom = .69, cityFrom = -.1, citySpan = 1.2, citySpeed = .011, buildingWidth = .12;
    static constexpr double buildingHeight = 125, buildingSpread = 110, buildingStep = 53, buildingCorner = 5, buildingEdge = .35, buildingEdgeWidth = 2;
    static constexpr double windowX = 15, windowY = 20, windowSpacingX = 27, windowSpacingY = 35, windowWidth = 13, windowHeight = 20;
    static constexpr double windowInk = .28, windowPulse = .15;
    static QColor building(int index) { return QColor(15, 34 + index % 3 * 7, 56, 210); }
    // The rails and their ties.
    static constexpr int ties = 28;
    static constexpr double gauge = 17, railWidth = 3, tieSpeed = .04, tieWidth = 4, tieSlant = 8;
    static QColor railInk() { return QColor("#92b9ca"); }
    static QColor tieInk() { return QColor(72, 93, 108, 150); }
    // The pole from the roof to the wire, the wheels, the body and its
    // windows.
    static constexpr double wireWidth = 3, poleAt = .55, poleFoot = 35, poleKnee = 15, poleKneeY = 34, poleHead = 20;
    static constexpr std::array<double, 4> axles{.16, .25, .72, .81};
    static constexpr double axleDrop = 10, wheel = 25, spoke = 18, spin = 4, wheelEdge = 3, bodyEdge = 3, bodyCorner = 25;
    static constexpr int windows = 6;
    static constexpr double windowGap = 12, windowSide = 19, windowTop = 43, passengerWindow = 147, windowCorner = 10, windowEdge = 3, clipInset = 2;
    static constexpr double passengerDrop = 25, passengerScale = 1.13, passengerLift = .6, passengerSwing = .35, passengerSpeed = 2.6, passengerPhase = .8;
    static constexpr double stripeY = 207, stripeInset = 16, stripeWidth = 3, lampY = 215, lampHeight = 12, lampCorner = 4, headlampWidth = 24, headlampInset = 38, taillampWidth = 15, taillampInset = 14;
    static QColor wireInk() { return QColor("#c5e0ea"); }
    static QColor wheelEdgeInk() { return QColor("#c8e6f3"); }
    static QColor wheelInk() { return QColor("#081320"); }
    static QColor bodyTop() { return QColor("#55bfff"); }
    static QColor bodyBottom() { return QColor("#0752b6"); }
    static QColor bodyEdgeInk() { return QColor("#bceeff"); }
    static QColor windowEdgeInk() { return QColor("#c6edff"); }
    static QColor windowInkDark() { return QColor("#0b243d"); }
    static QColor stripe() { return QColor("#e1f7ff"); }
    static QColor headlamp() { return QColor("#ffe9aa"); }
    static QColor taillamp() { return QColor("#ff9275"); }
    // The marks: the walkers wait on the platform in front of the tram, and
    // the flyer patrols above its roof, in front of the overhead wire.
    static constexpr double platform = 70, walkerX = .30, patrolSpeed = .23, patrol = .30, patrolFloor = 34, belowWire = 70;
};

// The dance's colours outside the palette: the dark of the fans' bodies and
// the stadium's card, and the ink and white of the props.
struct DanceInk {
    static QColor dark() { return QColor("#0b1829"); }
    static QColor propInk() { return QColor("#0a1423"); }
    static QColor propWhite() { return QColor("#f2fbff"); }
};

// A fan in its own units: its head and body, the bounce that follows its lift
// (liftBounce), the natural and the longest reach of its carrying hand, the
// resting place of its waving hand and how far the lift raises that hand, and
// the widths and sizes of its limbs, body and face.
struct Fan {
    static constexpr QRectF head{-33, -121, 66, 35}, body{-27, -80, 54, 49};
    static constexpr double liftBounce = 10, reach = 78, maxReach = 112;
    static constexpr double handX = 43, handY = -61, handLift = 43;
    static constexpr double limbWidth = 5, edgeWidth = 3.5, bodyCorner = 8, headCorner = 10, hand = 5, toe = 9, chestLight = .45, chest = 16, smileWidth = 3;
    static QPointF restingHand(double side, double lift) { return QPointF(side * handX, handY - handLift * lift); }
    static QColor eyes() { return QColor("#e4fcff"); }
};

class PartyDance final : public QWidget {
public:
    // `resume` holds the values kept by the previous generation in its
    // handover entry, for this generation to continue from: the act, its
    // cycle, the form timer, the song and the theme.
    PartyDance(CubeWidget* cube, const QJsonObject& resume)
        : QWidget(cube), cube_(cube), scene_(scene::Scene::acquire(cube, this))
    {
        setObjectName(QStringLiteral("partyDance")); setFocusPolicy(Qt::NoFocus);
        setAttribute(Qt::WA_TransparentForMouseEvents); setAttribute(Qt::WA_NoSystemBackground);
        setAutoFillBackground(false); setGeometry(cube->rect()); cube->installEventFilter(this);
        cycle_ = std::max(0, resume.value(QStringLiteral("cycle")).toInt()) % danceActs().size();
        const qint64 storedInterval = resume.value(QStringLiteral("formIntervalMs")).toInteger();
        if (storedInterval >= Pace::shortestFormMs && storedInterval <= Pace::longestFormMs) formIntervalMs_ = storedInterval;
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
        // The matrix act's lens button is a child of the cube, as the stage's
        // buttons are, because the dance's own layer lets mouse events through
        // to the cube.
        lensButton_ = new QPushButton(cube);
        lensButton_->setObjectName(QStringLiteral("partyLensZoomButton"));
        lensButton_->setCheckable(true); lensButton_->setFocusPolicy(Qt::NoFocus); lensButton_->setCursor(Qt::PointingHandCursor);
        lensButton_->hide();
        connect(lensButton_, &QPushButton::toggled, this, [this](bool on) { setLensZoom(on); });
        setLensZoom(resume.value(QStringLiteral("lensZoom")).toBool(true));
        saveFormCycle();
        // The shared scene records every rendered frame, so this layer does
        // not run a repaint timer of its own.
        clock_.start(); frameClock_.start();
        // The act's clock and the confetti's start continue from the previous
        // generation, plus the time since its handover, so the dancers are
        // where the act puts them at this moment.
        if (resume.contains(QStringLiteral("clockSeconds"))) {
            const qint64 away = std::max<qint64>(0, now - resume.value(QStringLiteral("clockAt")).toInteger());
            clockOffset_ = resume.value(QStringLiteral("clockSeconds")).toDouble() + away / double(msPerSecond);
            burstStart_ = resume.value(QStringLiteral("burstStart")).toDouble(burstStart_);
        }
        connect(&socket_, &QLocalSocket::connected, this, [this] {
            audioError_.clear();
            socket_.write("{\"id\":1,\"command\":\"event.subscribe\",\"params\":{\"prefixes\":[\"audio.beat\"]}}\n");
        });
        connect(&socket_, &QLocalSocket::readyRead, this, [this] { readBeats(); });
        connect(&socket_, &QLocalSocket::errorOccurred, this, [this](QLocalSocket::LocalSocketError) {
            audioError_ = socket_.errorString();
        });
        poll_.setInterval(Pace::pollMs);
        connect(&poll_, &QTimer::timeout, this, [this] {
            rotateForms(); readState(); connectAudio();
            // The controller's board is laid out before its act starts,
            // whenever the model or the window has changed, so the act starts
            // without a pause.
            if (des_ && isVisible() && width() > 2 && height() > 2) { mirror_.refresh(des_); view_.prepare(mirror_, width(), height(), devicePixelRatioF()); }
        });
        scene_->addOwner(this, [this](scene::Frame& frame) { submit(frame); });
        // The lens button is a widget, so it is placed, shown and hidden in
        // the scene's frame step. submit runs inside the cube's paint, and the
        // scene counts a widget change made there in providerWidgetChanges.
        scene_->onFrame(this, [this] { placeLensButton(); endVolley(); });
        formations_ = party::Formations::acquire(cube, this);
        if (formations_) formations_->setProvider(this, [this] { return formation(); });
        commands_ = party::Commands::acquire(cube, this);
        des_ = qtra::Des::acquire();
        connect(qApp, &QCoreApplication::aboutToQuit, this, [this] { quitting_ = true; });
        registerDes();
        registerCommands();
        // Calls the held act, or, while the acts rotate, the act of the
        // current cycle.
        callAct(act_ == QStringLiteral("auto") ? danceActs().at(cycle_) : act_);
        poll_.start(); show(); stackBelowStage();
    }
    ~PartyDance() override
    {
        poll_.stop();
        if (des_) des_->removeOwner(this);
        // A /konfeti run whose volley still waits is answered here with a
        // refusal, so its console row ends with the cannons. At host exit the
        // console that would show the answer is being destroyed as well, so
        // the replies are skipped.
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
        if (request.contains(QStringLiteral("formSeconds"))) formIntervalMs_ = qRound64(request.value(QStringLiteral("formSeconds")).toDouble() * msPerSecond);
        if (request.contains(QStringLiteral("clockSeconds")))
            clockOffset_ = request.value(QStringLiteral("clockSeconds")).toDouble() - clock_.elapsed() / double(msPerSecond);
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
                // The rotation's position in its interval: the start of the
                // form timer modulo the interval. rotateForms keeps this
                // value, and a new generation takes the timer over from the
                // handover's resume, so a reload that keeps the timer also
                // keeps this value.
                {QStringLiteral("formPhaseMs"), formIntervalMs_ > 0 ? formStartedAt_ % formIntervalMs_ : 0},
                {QStringLiteral("formation"), currentAct() == QStringLiteral("kolo") ? QStringLiteral("closed-ring")
                    : currentAct() == QStringLiteral("tram") ? QStringLiteral("tram-passengers") : currentAct()},
                {QStringLiteral("frames"), static_cast<qint64>(frames_)},
                {QStringLiteral("beats"), static_cast<qint64>(beats_)}, {QStringLiteral("pulse"), pulse_},
                {QStringLiteral("bpm"), bpm_}, {QStringLiteral("drawMs"), drawMs_},
                {QStringLiteral("audioConnected"), socket_.state() == QLocalSocket::ConnectedState},
                {QStringLiteral("audioError"), audioError_}, {QStringLiteral("stateError"), stateError_},
                {QStringLiteral("width"), width()}, {QStringLiteral("height"), height()},
                {QStringLiteral("parentWidth"), cube_ ? cube_->width() : 0},
                {QStringLiteral("particleLimit"), Confetti::pieces},
                {QStringLiteral("theme"), theme_}, {QStringLiteral("songKey"), songKey_},
                {QStringLiteral("themeSource"), themeSource_}, {QStringLiteral("automaticTheme"), automaticTheme_},
                {QStringLiteral("songRevision"), songRevision_}, {QStringLiteral("bursts"), bursts_},
                {QStringLiteral("burstActive"), seconds() - burstStart_ < Burst::life},
                {QStringLiteral("clockSeconds"), seconds()},
                // The last frame drawn by the dance: the act's clock at that
                // frame and the box of each of its actors, read together.
                {QStringLiteral("drawn"), QJsonObject{{QStringLiteral("clockSeconds"), drawnClock_}, {QStringLiteral("actors"), [this] {
                    QJsonObject actors;
                    for (const auto& [name, box] : drawnActors_) actors.insert(name, QJsonArray{box.x(), box.y(), box.width(), box.height()});
                    return actors;
                }()}}},
                {QStringLiteral("props"), propReport_}, {QStringLiteral("propThemes"), propThemeReport()},
                {QStringLiteral("lensZoom"), view_.lensZoom()},
                {QStringLiteral("lensButton"), QJsonObject{
                    {QStringLiteral("visible"), lensButton_ && lensButton_->isVisible()},
                    {QStringLiteral("checked"), lensButton_ && lensButton_->isChecked()},
                    {QStringLiteral("showsSetting"), lensButton_ && lensButton_->isChecked() == view_.lensZoom()},
                    {QStringLiteral("bounds"), lensButton_ ? rectJson(lensButton_->geometry()) : QJsonArray()},
                    {QStringLiteral("wanted"), rectJson(lensPlace_.wanted)},
                    {QStringLiteral("keptClearOf"), lensPlace_.covered},
                    {QStringLiteral("placedAgainst"), [this] {
                        QJsonArray panels;
                        for (const auto& panel : lensPanels_)
                            panels.append(QJsonObject{{QStringLiteral("name"), panel.name}, {QStringLiteral("kind"), panel.kind},
                                                      {QStringLiteral("shown"), panel.shown}, {QStringLiteral("box"), rectJson(panel.box)}});
                        return panels;
                    }()}}},
                {QStringLiteral("keepClear"), regionReport_}, {QStringLiteral("motion"), scene::motion::report(width())},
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
    // A performer drawn by the act in this frame: its place, its size, the
    // bounce of its upper body, and whether it carries a prop. The drawing,
    // the regions published by the act with its marks and the placement of
    // props all read this struct, so a performer is drawn where its region is.
    struct Performer {
        QString name; QPointF at; double scale = 1, lift = 0, gait = 0, bounce = 0;
        int id = 0; bool robot = false, carries = false, toast = false; int handSide = 1;
        QRectF head, body, hat;          // in the performer's upper-body units; hat is the part that rises above the head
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
    // When the prop changes hand, height or size, the grip and the scale move
    // from the drawn place to the new one by the motion rule (scene::motion).
    struct PropMotion { QString theme; scene::motion::Follower grip; scene::motion::Scale scale; };
    // placeProp tries these scales for a held prop from the largest down, and
    // the first one with free space wins.
    static constexpr std::array<double, 7> heldScales{1.35, 1.2, 1.05, .9, .75, .6, .45};
    // The dance's pace: how often it polls the state file and the act
    // rotation; the rotation's default interval and the shortest and longest
    // intervals accepted; the decay of the beat's pulse, the strongest beat
    // and the fastest tempo read from the audio events, and the longest audio
    // event kept in the buffer. When the state does not give the scene's
    // energy, the dance uses booth::sceneDefaults().energy.
    struct Pace {
        static constexpr int pollMs = 500;
        static constexpr qint64 formMs = 60000, shortestFormMs = 1000, longestFormMs = 600000;
        static constexpr double pulseDecay = .55, strongestBeat = 1.5, fastestBpm = 240;
        static constexpr qsizetype longestEvent = 65536;
    };
    void invalidateScene() { if (scene_) scene_->invalidate(); }
    // Beats raise the pulse, and the pulse decays with the time elapsed
    // between frames.
    void decayPulse()
    {
        pulse_ *= std::exp(-std::max(0.0, frameClock_.restart() / double(msPerSecond)) / Pace::pulseDecay);
    }
    void submit(scene::Frame& frame)
    {
        if (!isVisible()) return;
        decayPulse();
        QElapsedTimer work; work.start();
        const double w = width(), h = height(), u = danceUnit(w, h);
        const double t = seconds();
        if (w < 2 || h < 2) return;
        const std::size_t firstActor = frame.sprites.size();
        // A held prop's extent comes from its own drawing. It is measured here,
        // before any actor is recorded, because measuring inside an actor's
        // callback would end that actor's recording.
        propReport_ = {}; propBounds_.clear();
        for (const QString& theme : {theme_, QStringLiteral("cocktail")})
            if (!wornTheme(theme) && !propBounds_.contains(theme))
                propBounds_.insert(theme, frame.measure([&](QPainter& p) { drawHeld(p, theme, t); }));
        // The cast's places, the set's regions to be kept clear and the place
        // of each carried prop are decided once per frame, before any actor is
        // drawn.
        cast_ = cast(currentAct(), w, h, u, t);
        regions_ = actRegions(currentAct(), cast_, w, h, u, t);
        placeProps(t);
        // Frame::add runs each painter callback immediately and records its
        // drawing. The controller itself is the seventh act. Each act is a
        // fade group of the scene (scene::Fade): the act that comes on fades
        // in, and the replaced act fades out where it was last drawn.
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
                    frame.stand(fan.name, fan.at.y() / h, [&](QPainter& p) { drawFan(p, fan, placementOf(fan), t); });
        }
        submitConfetti(frame, w, h, u, t);
        submitBurst(frame, w, h, u, t);
        drawnClock_ = t; drawnActors_.clear();
        for (std::size_t i = firstActor; i < frame.sprites.size(); ++i) drawnActors_.emplace_back(frame.sprites[i].name, frame.sprites[i].bounds);
        ++frames_; drawMs_ = work.nsecsElapsed() / nsPerMs;
    }
    // Returns the act on the floor: the act started last by the controller.
    QString currentAct() const { return onStage_; }
    // Returns the name of the scene's fade group for an act's actors.
    static QString actGroup(const QString& act) { return QStringLiteral("dance.act.") + act; }
    // Sets whether the matrix act's lens enlarges the flow in focus. The board
    // holds the only copy of this setting (DesBoard::Settings), and the
    // setting stays through the board's new layouts. The button shows the
    // setting; the button and /matrica zumiraj set it here, and the handover
    // passes it on to the next generation.
    void setLensZoom(bool on)
    {
        view_.setLensZoom(on);
        if (lensButton_) {
            const QSignalBlocker quiet(lensButton_);
            lensButton_->setChecked(on);
            booth::showLook(lensButton_, {.tip = on ? QStringLiteral("Povećavanje aktivnog dijela je uključeno; klik ga isključuje")
                                                    : QStringLiteral("Povećavanje aktivnog dijela je isključeno; klik ga uključuje")});
        }
        saveFormCycle(); invalidateScene();
    }
    // Sets the lens's enlarging and replies with the new state. The setting
    // "zumiranje" and /matrica zumiraj both reply through this function.
    void zoomLens(bool on, party::CommandReply reply)
    {
        setLensZoom(on);
        reply(true, view_.lensZoom() ? QStringLiteral("Povećavanje aktivnog dijela je uključeno.")
                              : QStringLiteral("Povećavanje aktivnog dijela je isključeno; ostatak se samo zatamni."));
    }
    // The lens button is in the board's lower right corner while the matrix
    // act is on stage (DesView::lensButtonPlace). The rule for every act's
    // control places it (party::placeControl): the button moves inside the
    // board out of every panel or control shown there by the stage, such as
    // the karaoke card, and stays hidden while placeControl does not find a
    // clear place on the board. The button is placed after each frame, against
    // the panels published at that moment, and the status reports those panels
    // as lensButton.placedAgainst. A panel published after the placement can
    // meet the button until the next frame places it again.
    void placeLensButton()
    {
        if (!lensButton_) return;
        lensPlace_ = {}; lensPanels_.clear();
        if (isVisible() && currentAct() == QStringLiteral("matrix")) {
            const auto room = party::DesView::lensButtonRoom(width(), height());
            if (formations_) lensPanels_ = formations_->panels();
            lensPlace_ = party::placeControl(room.wanted, lensPanels_, room.gap, room.limit);
        }
        const bool shown = !lensPlace_.box.isEmpty();
        if (shown) {
            const QRect place = lensPlace_.box.toAlignedRect();
            if (lensButton_->geometry() != place) {
                lensButton_->setGeometry(place);
                lensButton_->setIconSize(place.size() * lensIconShare);
                lensButton_->setIcon(lensIcon(place.height()));
                booth::showLook(lensButton_, {.sheet = lensButtonStyle(place.height())});
            }
        }
        if (lensButton_->isVisible() != shown) { lensButton_->setVisible(shown); if (shown) booth::raiseInOrder({lensButton_}); }
    }
    // The lens icon is a play triangle with a magnifying glass over its
    // corner, in the board's colour, and it has a pixmap for each checked
    // state of the button. The icon covers lensIconShare of the button, and at
    // least smallestIcon pixels. When the button is off, the icon is faint
    // (offInk) and struck through. The icon's paths give its outline in shares
    // of its size, and its strokes are lensStroke and strikeStroke of its
    // size.
    static constexpr double lensIconShare = .72, offInk = .45, lensStroke = .09, strikeStroke = .07;
    static constexpr int smallestIcon = 16;
    static QIcon lensIcon(int side)
    {
        QIcon icon;
        for (const bool on : {true, false}) {
            const int size = std::max(smallestIcon, qRound(side * lensIconShare));
            QPixmap pixmap(size, size); pixmap.fill(Qt::transparent);
            QPainter p(&pixmap); p.setRenderHint(QPainter::Antialiasing);
            QColor ink = party::DesBoard::Ink::board(); ink.setAlphaF(on ? 1.0 : offInk);
            const double s = size;
            QPainterPath play;
            play.moveTo(s * .10, s * .12); play.lineTo(s * .62, s * .42); play.lineTo(s * .10, s * .72); play.closeSubpath();
            p.setPen(Qt::NoPen); p.setBrush(ink); p.drawPath(play);
            p.setPen(QPen(ink, s * lensStroke, Qt::SolidLine, Qt::RoundCap)); p.setBrush(Qt::NoBrush);
            const QPointF glass(s * .64, s * .60);
            p.drawEllipse(glass, s * .17, s * .17);
            p.drawLine(glass + QPointF(s * .12, s * .12), QPointF(s * .92, s * .92));
            if (!on) { p.setPen(QPen(ink, s * strikeStroke, Qt::SolidLine, Qt::RoundCap)); p.drawLine(QPointF(s * .08, s * .92), QPointF(s * .92, s * .08)); }
            p.end();
            icon.addPixmap(pixmap, QIcon::Normal, on ? QIcon::On : QIcon::Off);
        }
        return icon;
    }
    // The lens button's style: its background is the board's paper at alpha
    // `ground` (hoverGround under the pointer), its edge is in the board's
    // colour at alpha `edge`, wider and at checkedEdge while the button is on,
    // and its corner radius is a quarter of its side.
    struct LensButton { static constexpr int ground = 200, hoverGround = 235, edge = 90, checkedEdge = 220, edgeWidth = 1, checkedWidth = 2, cornerShare = 4; };
    static QString lensButtonStyle(int side)
    {
        using L = LensButton;
        const QColor edge = party::DesBoard::Ink::board(), ground = party::DesBoard::Ink::paper();
        const auto rgba = [](const QColor& c, int alpha) { return QStringLiteral("rgba(%1,%2,%3,%4)").arg(c.red()).arg(c.green()).arg(c.blue()).arg(alpha); };
        return QStringLiteral("QPushButton { background: %1; border: %2px solid %3; border-radius: %4px; }"
                              "QPushButton:checked { border: %5px solid %6; }"
                              "QPushButton:hover { background: %7; }")
            .arg(rgba(ground, L::ground)).arg(L::edgeWidth).arg(rgba(edge, L::edge)).arg(side / L::cornerShare)
            .arg(L::checkedWidth).arg(rgba(edge, L::checkedEdge)).arg(rgba(ground, L::hoverGround));
    }
    // Asks for an act, or for the next act in turn when `act` is empty. The
    // act on the floor gives way, its rule releases the floor, and the
    // dispatcher lets the requested act take the floor. A run that asked for
    // the act gets its console lines from the DesCommand (danceCommand_.post).
    qtra::DesOffer callAct(const QString& act = {}, const party::CommandCall* call = nullptr)
    {
        qtra::DesOffer offer; offer.accepted = offer.started = true;
        if (!act.isEmpty() && act == onStage_ && actToken_) return offer;
        if (!des_) {
            // Without the controller, the module switches the act itself and
            // still dances.
            onStage_ = act.isEmpty() ? nextAct() : act;
            cycle_ = std::max(0, int(danceActs().indexOf(onStage_))); saveFormCycle(); invalidateScene();
            return offer;
        }
        const QJsonObject data = act.isEmpty() ? QJsonObject() : QJsonObject{{QStringLiteral("act"), act}};
        return call ? danceCommand_.post(des_, *call, data) : des_->post(danceCommand_.input(), data);
    }
    // Returns the act after the one on the floor, in the rotation's order.
    QString nextAct() const { return danceActs().at((danceActs().indexOf(onStage_) + 1) % danceActs().size()); }
    // The Magic box commands whose runs post events to the controller, each
    // with its input.
    const party::DesCommand danceCommand_{QStringLiteral("ples"), QStringLiteral("dance")};
    const party::DesCommand confettiCommand_{QStringLiteral("konfeti"), QStringLiteral("confetti")};
    // Registers the dance's part of the party's discrete-event model: the acts
    // share the floor, and the confetti cannons fire one volley at a time.
    void registerDes()
    {
        if (!des_) return;
        // The controller does not evaluate inside a widget's drawing, because
        // the act's callbacks must not run inside the cube's paint.
        des_->guard(this, party::drawingGuard(QStringLiteral("the dance's"), cube_));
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
                [this, job](const DesToken& part) {
                    if (part.id == actToken_) {
                        actToken_ = 0;
                        resumeStoppedAct_ = des_->producerDrain().value(u"paused"_s).toBool();
                    }
                    des_->complete(job, part.id);
                }, true, {}, true});
        }
        // The dispatching rule for the floor picks the act that was called, or
        // the next one in the rotation. It finds the act's choice by the job
        // started by that choice's rule (the mark act.<name>).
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
            // /konfeti waits for this answer. A volley fed by a rule, such as
            // the countdown's finale, does not come from a run, so it is not
            // answered.
            if (part.data.contains(u"run"_s))
                if (const auto reply = volleyReplies_.take(qint64(part.data.value(u"run"_s).toDouble()))) reply(true, u"Konfeti!"_s);
            // The cannons stay busy until this volley's pieces have fallen
            // (endVolley).
            volleyToken_ = part.id;
        }, {}});
        // The rules: every act takes the floor from the dance input and gives
        // it back when it ends, and the stage's countdown finale also feeds
        // the confetti's input. The controller lists any problem with these
        // rules among its problems.
        des_->addRules(this, u"A = "_s + danceActs().join(QLatin1Char(' ')) + uR"(
            {A}.on:  dance ⊗ floor → act.{A}
            {A}.off: act.{A} → floor, acts
            fire:    confetti ⊗ cannons → volley
            reload:  volley → cannons, volleys
        )"_s, dance);
    }
    // Ends the cannons' current volley in the first frame step after its
    // pieces have fallen, Burst::life on the act's clock after it fired. The
    // dance draws one volley at a time, so the next volley waits for the
    // pieces of this one and does not cut them off in the air. A frame step
    // runs outside the cube's paint, so the controller may evaluate there.
    void endVolley()
    {
        if (!volleyToken_ || !des_ || seconds() - burstStart_ < Burst::life) return;
        des_->complete(QStringLiteral("volley"), std::exchange(volleyToken_, 0));
    }
    void saveFormCycle() { keep(); }
    // Writes the handover entry (module_handover.h), once this generation has
    // come up.
    void keep();
    bool cameUp_ = false;
    void rotateForms()
    {
        if (des_ && des_->producerDrain().value(QStringLiteral("paused")).toBool()) return;
        if (std::exchange(resumeStoppedAct_, false) && !actToken_) {
            callAct(onStage_);
            return;
        }
        if (act_ != QStringLiteral("auto")) return;
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (now < formStartedAt_) { formStartedAt_ = now; saveFormCycle(); return; }
        const qint64 elapsed = (now - formStartedAt_) / formIntervalMs_;
        if (!elapsed) return;
        formStartedAt_ += elapsed * formIntervalMs_;
        // After one interval, the dispatcher picks the next act in turn. After
        // more than one, following a pause, the act that would be on by now is
        // called.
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
        if (buffer_.size() > Pace::longestEvent) { buffer_.clear(); audioError_ = QStringLiteral("Oversized audio event"); return; }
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
            if (std::isfinite(strength)) pulse_ = std::max(pulse_, std::clamp(strength, 0.0, Pace::strongestBeat));
            const double bpm = data.value(QStringLiteral("bpm")).toDouble();
            if (std::isfinite(bpm)) bpm_ = std::clamp(bpm, 0.0, Pace::fastestBpm);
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
        energy_ = std::clamp(scene.value(QStringLiteral("energy")).toDouble(booth::sceneDefaults().energy), 0.0, 1.0);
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
    // Registers the dance's Magic box commands: /ples with one alias per act,
    // and /konfeti.
    void registerCommands()
    {
        if (!commands_) return;
        QList<QPair<QString, QString>> names;
        for (const auto& [act, croatian] : danceActTable()) names.append({croatian, act});
        QStringList aliases{QStringLiteral("dance")}, choices, jumps;
        for (const auto& [croatian, act] : names) { aliases << croatian; choices << croatian; jumps << QStringLiteral("/") + croatian; }
        choices << QStringLiteral("auto") << QStringLiteral("zadrži");
        // Resuming the rotation and holding the act only set the dance's own
        // timer and do not post to its input, so a blocked input does not mark
        // them as blocked.
        const QStringList free{QStringLiteral("auto"), QStringLiteral("zadrži"), QStringLiteral("hold")};
        // The help text lists every act's own command, built from the same
        // table.
        const QString last = jumps.takeLast();
        commands_->add(this, {danceCommand_.name(), aliases, QStringLiteral("<ples>|auto|zadrži"),
            QStringLiteral("Mijenja ples; %1 i %2 odmah skaču na njega; %3 zumiraj uključeno|isključeno uključuje i isključuje povećavanje aktivnog dijela")
                .arg(jumps.join(QStringLiteral(", ")), last, QStringLiteral("/") + matrixWord()), QStringLiteral("Ples"), choices,
            [this, names, choices](const party::CommandCall& call, party::CommandReply reply) {
                // "/kolo" gives the act as the command word, and "/ples kolo"
                // gives it as an argument.
                const QString word = party::foldCommand(call.word) == party::foldCommand(danceCommand_.name())
                    || party::foldCommand(call.word) == QStringLiteral("dance") ? call.arguments : call.word;
                const QString folded = party::foldCommand(word.simplified());
                // "/matrica zumiraj uključeno|isključeno" turns the lens's
                // enlarging on or off without changing the act.
                if (folded == party::foldCommand(matrixWord()) && !call.arguments.trimmed().isEmpty()) {
                    QStringList parts = party::foldCommand(call.arguments.simplified()).split(QRegularExpression(QStringLiteral("[\\s=]+")), Qt::SkipEmptyParts);
                    const auto on = party::switchValue(parts.value(1));
                    if (parts.value(0) != QStringLiteral("zumiraj") || !on) {
                        reply(false, QStringLiteral("Upiši /matrica zumiraj uključeno ili /matrica zumiraj isključeno.")); return;
                    }
                    zoomLens(*on, reply);
                    return;
                }
                QString act;
                for (const auto& [croatian, name] : names)
                    if (folded == party::foldCommand(croatian) || folded == name) act = name;
                const qint64 now = QDateTime::currentMSecsSinceEpoch();
                if (!act.isEmpty()) {
                    // Jumps to the act; the automatic rotation continues from
                    // it.
                    act_ = QStringLiteral("auto"); formStartedAt_ = now;
                    const auto offer = callAct(act, &call);
                    if (!offer.accepted) { reply(false, QStringLiteral("Ples nije promijenjen: ") + party::DesCommand::refusal(offer) + QLatin1Char('.')); return; }
                    reply(true, QStringLiteral("Ples: %1. Sljedeća promjena za %2 s.").arg(word.simplified()).arg(formIntervalMs_ / msPerSecond));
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
                // Shows the act on stage, or "samo kolo" while an act is held.
                QString shown = currentAct();
                for (const auto& [croatian, act] : names) if (act == shown) shown = croatian;
                return act_ == QStringLiteral("auto") ? shown : QStringLiteral("samo ") + shown;
            }, danceCommand_.blockedHook(des_, free)});
        // The same switch for /postavi zumiranje=uključeno|isključeno.
        commands_->addSetting(this, {QStringLiteral("zumiranje"), {QStringLiteral("zoom"), QStringLiteral("lensZoom")},
            {party::switchWord(true), party::switchWord(false)},
            QStringLiteral("Matrica povećava aktivni dio; isključeno samo zatamni ostatak"),
            [this] { return party::switchWord(view_.lensZoom()); },
            [this](const QString& value, party::CommandReply reply) {
                const auto on = party::switchValue(value);
                if (!on) { reply(false, QStringLiteral("zumiranje: upiši uključeno ili isključeno.")); return; }
                zoomLens(*on, reply);
            }});
        commands_->add(this, {confettiCommand_.name(), {QStringLiteral("confetti"), QStringLiteral("bum")}, QString(),
            QStringLiteral("Topovi konfeta iz oba donja kuta"), QStringLiteral("Ples"), {},
            [this](const party::CommandCall& call, party::CommandReply reply) {
                if (!des_) { burstStart_ = seconds(); ++bursts_; invalidateScene(); reply(true, QStringLiteral("Konfeti!")); return; }
                // The volley's job answers the run when the cannons fire.
                const qint64 run = ++volleyRuns_;
                volleyReplies_.insert(run, reply);
                const auto offer = confettiCommand_.post(des_, call, {{QStringLiteral("run"), run}});
                if (offer.accepted) return;
                volleyReplies_.remove(run);
                reply(false, QStringLiteral("Konfeti nisu ispaljeni: ") + party::DesCommand::refusal(offer) + QLatin1Char('.'));
            }, {}, confettiCommand_.blockedHook(des_)});
    }
    // Places every carried prop of the frame, in cast order. Each prop keeps
    // clear of the act's regions except its own carrier's, of the stage's
    // panels and of the props placed before it. When moving scenery takes a
    // held prop's place, the prop changes hand, height or size, and the drawn
    // prop follows by the motion rule (scene::motion).
    void placeProps(double t)
    {
        const QHash<QString, PropPlacement> previous = placements_;
        placements_.clear();
        std::vector<Obstacle> placed;   // the pane's logical pixels
        // The stage's own panels over the set, such as the card of the playing
        // song: a prop raised overhead could otherwise reach them.
        const std::vector<party::KeepClear> panels = formations_ ? formations_->panels() : std::vector<party::KeepClear>{};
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
                // A prop of another theme, such as a toast's glass, appears at
                // its place at once; the same prop moves there from where it
                // was last drawn.
                auto& motion = propMotion_[performer.name];
                if (motion.theme != place.theme) motion = {place.theme, {}, {}};
                const QPointF target = place.grip;
                const double targetScale = place.scale;
                place.scale = scene::motion::follow(motion.scale, targetScale, t);
                place.grip = scene::motion::follow(motion.grip, target, t, width(), performer.scale);
                place.moving = place.grip != target || place.scale != targetScale;
                place.speed = scene::motion::pixelsPerSecond(motion.grip, performer.scale);
                place.resizing = motion.scale.rate();
                if (place.moving) {
                    // While it moves, the prop reports the obstacles crossed
                    // at its drawn place.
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
        // The motion of a carrier that put its prop down, or that wears it, is
        // dropped, so its next held prop starts afresh.
        for (auto it = propMotion_.begin(); it != propMotion_.end();)
            if (const auto held = placements_.constFind(it.key()); held == placements_.constEnd() || held->worn) it = propMotion_.erase(it);
            else ++it;
        // The props as drawn in this frame are published with the act's other
        // regions. The stage reads them with the marks before the next frame
        // is drawn, and its clearRules make its visiting robots keep clear of
        // the act's text and pass props by depth.
        propRegions_.clear();
        for (const auto& prop : placed) propRegions_.push_back({prop.name, prop.box, true, QStringLiteral("prop")});
        regionReport_ = {};
        std::vector<party::KeepClear> reported = regions_;
        reported.insert(reported.end(), panels.begin(), panels.end());
        for (const auto& region : reported) {
            const QRectF& b = region.box;
            regionReport_.append(QJsonObject{{QStringLiteral("name"), region.name}, {QStringLiteral("kind"), region.kind},
                {QStringLiteral("shown"), region.shown}, {QStringLiteral("box"), rectJson(b)}});
        }
    }
    const PropPlacement* placementOf(const Performer& performer) const
    {
        const auto found = placements_.constFind(performer.name);
        return found == placements_.constEnd() ? nullptr : &*found;
    }
    // A volley of the two confetti cannons in the bottom corners (cannonX from
    // each side, cannonRow down): `pieces` pieces over `life` seconds, fading
    // over the last `fade` seconds. Each piece leaves its cannon at its own
    // moment, angle and speed, taken from the fractional parts of i times an
    // irrational number: its angle (from `angle` to angle + angleSpread
    // degrees), its speed (in pane heights a second) and its delay. Air drag
    // (`drag`) slows a piece, gravity (`gravity` pane heights per second
    // squared) turns it back down, and it flips and spins as it falls. Every
    // piece is a front actor of its own, drawn over the whole stage, so the
    // scene's atlas holds each piece in a slot of its own size.
    struct Burst {
        static constexpr int pieces = 120;
        static constexpr double life = 4.6, fade = 1.1, firstSpread = .6180340, secondSpread = .4142136, secondFrom = .3, thirdSpread = .7320508, thirdFrom = .7;
        static constexpr double delay = .35, angle = 60, angleSpread = 24, speed = 1.5, speedSpread = .7, drag = 1.4, gravity = .45;
        static constexpr double cannonX = .02, cannonRow = 1.02, flip = 6, flipSpread = 7, spin = 220, spinSpread = 300, ink = .92;
        static constexpr double pieceWidth = 10, pieceHeight = 18;
    };
    void submitBurst(scene::Frame& frame, double w, double h, double u, double t)
    {
        using B = Burst;
        const double age = t - burstStart_;
        if (age < 0 || age > B::life) return;
        const double fade = scene::Ease::steady((B::life - age) / B::fade);
        for (int i = 0; i < B::pieces; ++i) {
            const double r1 = fraction(i * B::firstSpread), r2 = fraction(i * B::secondSpread + B::secondFrom), r3 = fraction(i * B::thirdSpread + B::thirdFrom);
            const double flight = age - r3 * B::delay;
            if (flight < 0) continue;
            const int side = i % 2 ? 1 : -1;
            const double angle = (B::angle + B::angleSpread * r1) * pi / 180, speed = h * (B::speed + B::speedSpread * r2), drag = B::drag;
            const double travelled = speed * (1 - std::exp(-drag * flight)) / drag;
            const QPointF cannon(side < 0 ? w * B::cannonX : w * (1 - B::cannonX), h * B::cannonRow);
            const QPointF at = cannon + QPointF(-side * std::cos(angle) * travelled,
                                                -std::sin(angle) * travelled + .5 * h * B::gravity * flight * flight);
            const double flip = std::abs(std::sin(flight * (B::flip + B::flipSpread * r2) + i));
            frame.front(QStringLiteral("dance.confetti.burst.%1").arg(i), [&](QPainter& p) {
                p.setPen(Qt::NoPen);
                p.translate(at); p.rotate(flight * (B::spin + B::spinSpread * r1) * (i % 3 ? 1 : -1));
                p.setBrush(opacity(color(i), B::ink * fade));
                p.drawRect(QRectF(-B::pieceWidth / 2 * u, -B::pieceHeight / 2 * u * flip, B::pieceWidth * u, B::pieceHeight * u * flip + 1));
            });
        }
    }
    // Returns the act's clock in seconds; the dancers' motion and the confetti
    // follow it. A new generation continues it from the handover (resume), and
    // a test can set it (clockSeconds) to reach a moment of an act, such as
    // the stadium card.
    double seconds() const { return clock_.elapsed() / double(msPerSecond) + clockOffset_; }
    KoloSet koloSet(double w, double h) const
    {
        using K = KoloAct;
        return {QPointF(w * K::centreX, h * K::centreRow), w * K::radiusX, h * K::radiusY};
    }
    // These functions return the acts' text areas. The drawing and the
    // keep-clear regions published with the marks use the same boxes.
    QRectF tramSignPanel(const TramSet& set, double u) const
    {
        using T = TramAct;
        return QRectF(set.x + T::signX * u, set.y + T::signY * u, set.width - 2 * T::signX * u, T::signHeight * u);
    }
    QRectF stadiumCard(double w, double h, double u) const
    {
        using S = StadiumAct;
        return QRectF(w * S::cardX - S::cardWidth / 2 * u, h * S::cardRow - S::cardHeight / 2 * u, S::cardWidth * u, S::cardHeight * u);
    }
    static double stadiumCardOutline(double u) { return StadiumAct::outline * u; }
    static double stadiumCardPhase(double t) { return std::fmod(t, StadiumAct::cardCycle); }
    TramSet tramSet(double w, double h, double u, double t) const
    {
        using T = TramAct;
        const double rail = h * T::rail, width = w * T::widthShare, height = T::height * u;
        const double x = w / 2 - width / 2 + w * T::swayX * std::sin(t * T::swaySpeed);
        const double y = rail - height - T::lift * u + T::bob * u * std::sin(t * T::bobSpeed);
        return {rail, x, y, width, height, y - T::wire * u};
    }
    QPointF congaPoint(double w, double h, double t, double progress) const
    {
        using C = CongaAct;
        return {w * (progress * C::pathSpan + C::pathFrom), h * (C::pathRow + C::pathWave * std::sin(progress * 2 * pi + t * C::pathSpeed))};
    }
    // Returns the progress along the conga's path of the dancer at `place` in
    // the line: the robots are places 0 to 5, and the walkers who join the end
    // of the line follow them.
    static double congaProgress(double t, int place) { using C = CongaAct; return fraction(C::start + t * C::speed - place * C::spacing); }
    Performer fanPerformer(const QString& name, QPointF at, double scale, double lift, int id, bool carries, int handSide) const
    {
        Performer fan; fan.name = name; fan.at = at; fan.scale = scale; fan.lift = lift; fan.id = id;
        fan.bounce = Fan::liftBounce * lift + pulse_; fan.carries = carries; fan.handSide = handSide; fan.toast = carries && handSide < 0;
        fan.head = Fan::head; fan.body = Fan::body; fan.reach = Fan::reach; fan.maxReach = Fan::maxReach; fan.handY = Fan::restingHand(1, lift).y();
        return fan;
    }
    Performer congaPerformer(int robot, double w, double h, double u, double t) const
    {
        using C = CongaAct;
        Performer r; r.name = QStringLiteral("dance.conga.robot.%1").arg(robot); r.robot = true; r.id = robot;
        r.at = congaPoint(w, h, t, congaProgress(t, robot)); r.scale = u * C::scale;
        r.gait = std::sin(t * C::gaitSpeed - robot * C::gaitPhase); r.bounce = C::gaitBounce * std::abs(r.gait) + C::pulseBounce * pulse_;
        r.carries = congaCarries(robot); r.toast = congaToasts(robot); r.handSide = 1;
        r.head = congaHead(robot); r.body = congaBody(); r.hat = congaHat(robot);
        r.reach = C::reach; r.maxReach = C::maxReach; r.handY = C::handY + C::handStep * r.gait;
        return r;
    }
    // The conga's leader and its fourth robot carry props; the fourth toasts.
    static bool congaCarries(int robot) { return robot == 0 || robot == 3; }
    static bool congaToasts(int robot) { return robot == 3; }
    // Returns the performers of an act that can carry props, in drawing order.
    // The kolo's dancers hold hands and the tram's passengers ride inside the
    // tram, so the list is empty for those acts.
    std::vector<Performer> cast(const QString& act, double w, double h, double u, double t) const
    {
        std::vector<Performer> performers;
        if (act == QStringLiteral("disco") || act == QStringLiteral("streamers")) {
            using F = FansAct;
            for (int fan = 0; fan < F::fans; ++fan)
                performers.push_back(fanPerformer(QStringLiteral("dance.fan.%1").arg(fan), QPointF(w * (fan ? 1 - F::fanX : F::fanX), h * F::row),
                                                  u * F::scale, F::lift + F::liftSwing * std::sin(t * F::liftSpeed + fan), fan, true, fan ? -1 : 1));
        } else if (act == QStringLiteral("stadium")) {
            using S = StadiumAct;
            for (int row = 0; row < S::rows; ++row) for (int col = 0; col < S::columns; ++col)
                performers.push_back(fanPerformer(QStringLiteral("dance.stadium.fan.%1").arg(row * S::columns + col),
                    QPointF(w * (S::fanX + col * S::columnSpacing), h * (S::firstRow + row * S::rowSpacing)), u * (S::scale + row * S::rowGrowth),
                    std::pow(std::max(0.0, std::cos(t * S::waveSpeed - col * S::columnPhase - row * S::rowPhase)), S::waveSharpness), row * S::columns + col,
                    stadiumCarries(row, col), col < S::columns / 2 ? 1 : -1));
        } else if (act == QStringLiteral("conga")) {
            for (int robot = CongaAct::robots - 1; robot >= 0; --robot) performers.push_back(congaPerformer(robot, w, h, u, t));
        }
        return performers;
    }
    // The two middle fans of the stadium's front row carry props.
    static bool stadiumCarries(int row, int col) { return row == StadiumAct::rows - 1 && (col == 1 || col == 2); }
    struct Disc { QPointF center; double radius; };
    Disc discoBall(double w, double h, double u) const { using D = DiscoAct; return {QPointF(w * D::ballX, h * D::ballY), D::ball * u}; }
    Disc streamerRecord(int record, double w, double h, double u, double t) const
    {
        using S = StreamersAct;
        const double phase = t * S::recordSpeed + record * 2 * pi / S::records;
        return {QPointF(w * (S::recordX + S::recordReach * std::cos(phase)), h * (S::recordRow + S::recordRise * std::sin(phase))),
                (S::recordRadius + S::recordBreath * std::sin(phase) + S::recordPulse * pulse_) * u};
    }
    static QRectF discBox(const Disc& disc) { return QRectF(disc.center - QPointF(disc.radius, disc.radius), QSizeF(2, 2) * disc.radius); }
    // Returns the regions of the set to be kept clear, by kind: the act's
    // text, its performers and its scenery. The marks publish these regions;
    // the act's props keep clear of all of them, and visiting performers keep
    // clear of the text.
    std::vector<party::KeepClear> actRegions(const QString& act, const std::vector<Performer>& performers,
                                                   double w, double h, double u, double t) const
    {
        std::vector<party::KeepClear> regions;
        if (act == QStringLiteral("tram")) {
            regions.push_back({QStringLiteral("dance.tram.sign"), tramSignPanel(tramSet(w, h, u, t), u), true});
        } else if (act == QStringLiteral("stadium")) {
            // The card's region is published cardLead seconds before the card
            // fades in, so performers move away before it shows. Half of the
            // card's outline lies outside its box, so the region is grown by
            // that half.
            using S = StadiumAct;
            const double phase = stadiumCardPhase(t), rim = stadiumCardOutline(u) / 2;
            if (phase >= S::cardFrom - S::cardLead && phase < S::cardUntil + S::cardLead)
                regions.push_back({QStringLiteral("dance.stadium.card"), stadiumCard(w, h, u).adjusted(-rim, -rim, rim, rim),
                                   phase >= S::cardFrom && phase < S::cardUntil});
        }
        for (const auto& performer : performers)
            regions.push_back({performer.name, performer.region(), true, QStringLiteral("performer")});
        if (act == QStringLiteral("disco"))
            regions.push_back({QStringLiteral("dance.disco.ball"), discBox(discoBall(w, h, u)), true, QStringLiteral("scenery")});
        if (act == QStringLiteral("streamers"))
            for (int record = 0; record < StreamersAct::records; ++record)
                regions.push_back({QStringLiteral("dance.record.%1").arg(record), discBox(streamerRecord(record, w, h, u, t)), true,
                                   QStringLiteral("scenery")});
        return regions;
    }
    // Returns the marks for visiting performers. Each act places them where
    // they take part in its scene and stay out of its dancers' path.
    party::Formation formation() const
    {
        party::Formation result;
        const double w = width(), h = height(), u = danceUnit(w, h), t = seconds();
        if (!isVisible() || w < 2 || h < 2) return result;
        const auto facing = [](double velocity) { return velocity < 0 ? -1.0 : 1.0; };
        const QString act = currentAct();
        if (act == QStringLiteral("matrix") && des_) return view_.formation(w, h, t);
        if (act == QStringLiteral("kolo")) {
            // Two walkers turn a small ring inside the kolo, against its
            // direction; the flyer circles above the dancers with a record.
            using K = KoloAct;
            const auto set = koloSet(w, h);
            for (int k = 0; k < 2; ++k) {
                const double a = -t * K::walkerSpeed + k * pi;
                result.walkers.push_back({set.center + QPointF(set.rx * K::walkerRing * std::cos(a), set.ry * K::walkerRing * std::sin(a)), 0,
                                          facing(std::sin(a)), false});
            }
            const double b = t * K::flyerSpeed;
            result.flyers.push_back({set.center + QPointF(set.rx * K::flyerRing * std::cos(b), set.ry * K::flyerRing * std::sin(b)), h * K::flyerAltitude,
                                     facing(-std::sin(b)), true});
            result.laneY = set.center.y() + set.ry + h * K::laneBelow; result.laneAltitude = result.laneY - h * K::laneAltitude;
        } else if (act == QStringLiteral("tram")) {
            // Walkers wait on the platform in front of the tram; the flyer
            // patrols above its roof, in front of the overhead wire.
            using T = TramAct;
            const auto set = tramSet(w, h, u, t);
            const double platform = set.rail + T::platform * u, flight = set.wire - T::belowWire * u, s = t * T::patrolSpeed;
            result.walkers = {{QPointF(w * T::walkerX, platform), 0, 1, false}, {QPointF(w * (1 - T::walkerX), platform), 0, -1, false}};
            result.flyers.push_back({QPointF(w * (.5 + T::patrol * std::sin(s)), set.rail + T::patrolFloor * u), set.rail + T::patrolFloor * u - flight,
                                     facing(std::cos(s)), false});
            result.laneY = platform; result.laneAltitude = platform - flight;
        } else if (act == QStringLiteral("conga")) {
            // The walkers join the end of the line; the flyer leads it.
            using C = CongaAct;
            for (int k = 0; k < 2; ++k)
                result.walkers.push_back({congaPoint(w, h, t, congaProgress(t, C::firstWalker + k)), 0, 1, false});
            result.flyers.push_back({congaPoint(w, h, t, fraction(C::start + t * C::speed + C::flyerAhead)), h * C::flyerAltitude, 1, true});
            result.laneY = h * C::laneRow; result.laneAltitude = h * C::laneAltitude;
        } else if (act == QStringLiteral("stadium")) {
            // The walkers wait in the aisle between the rows; the flyer films
            // the crowd.
            using S = StadiumAct;
            const double s = t * S::filmSpeed;
            result.walkers = {{QPointF(w * S::walkerX, h * S::aisle), 0, 1, false}, {QPointF(w * (1 - S::walkerX), h * S::aisle), 0, -1, false}};
            result.flyers.push_back({QPointF(w * (.5 + S::film * std::sin(s)), h * S::aisle), h * S::flyerAltitude, facing(std::cos(s)), false});
            result.laneY = h * S::aisle; result.laneAltitude = h * S::laneAltitude;
        } else if (act == QStringLiteral("streamers")) {
            // Walkers dance between the fans; the flyer weaves along the ribbons.
            using S = StreamersAct;
            const double s = t * S::weaveSpeed;
            result.walkers = {{QPointF(w * S::walkerX, h * S::walkerRow), 0, 1, false}, {QPointF(w * (1 - S::walkerX), h * S::walkerRow), 0, -1, false}};
            result.flyers.push_back({QPointF(w * (.5 + S::weave * std::sin(s)), h * S::flyerRow), h * (S::flyerAltitude + S::flyerBob * std::sin(s * S::bobSpeed)),
                                     facing(std::cos(s)), false});
            result.laneY = h * S::laneRow; result.laneAltitude = h * S::laneAltitude;
        } else {
            // Walkers dance on the floor in front of the fans; the flyer
            // circles the disco ball, passing in front of and behind it.
            using D = DiscoAct;
            const double b = t * D::circleSpeed;
            result.walkers = {{QPointF(w * D::walkerX, h * D::walkerRow), 0, 1, false}, {QPointF(w * (1 - D::walkerX), h * D::walkerRow), 0, -1, false}};
            result.flyers.push_back({QPointF(w * (D::ballX + D::circleX * std::cos(b)), h * (D::circleRow + D::circleY * std::sin(b))), h * D::flyerAltitude,
                                     facing(-std::sin(b)), false});
            result.laneY = h * D::laneRow; result.laneAltitude = h * D::laneAltitude;
        }
        result.keepClear = actRegions(act, cast(act, w, h, u, t), w, h, u, t);
        result.keepClear.insert(result.keepClear.end(), propRegions_.begin(), propRegions_.end());
        return result;
    }
    // Returns a colour of the palette used by the acts for their parts. Each
    // new song turns the palette by one colour, and while the scene's palette
    // is not "ice", the palette starts warmShift colours further along.
    QColor color(int index) const
    {
        static const std::array<QColor, 4> palette{QColor("#63efff"), QColor("#ff6bc9"), QColor("#ffd166"), QColor("#8b81ff")};
        constexpr int warmShift = 2;
        return palette[std::size_t((index + songRevision_ + (cool_ ? 0 : warmShift)) % int(palette.size()))];
    }
    void submitDisco(scene::Frame& frame, double w, double h, double u, double t)
    {
        using D = DiscoAct;
        const Disc disc = discoBall(w, h, u); const QPointF ball = disc.center; const double radius = disc.radius;
        const double horizon = h * D::horizon, bottom = h * D::floorBottom;
        frame.add(QStringLiteral("dance.disco.lights"), scene::groundDepth(D::horizon), [&](QPainter& p) {
            p.setPen(Qt::NoPen);
            for (int i = 0; i < D::lights; ++i) {
                const double end = w * (D::lightFrom + i * D::lightSpacing + D::lightSway * std::sin(t * D::lightSwaySpeed + i));
                QLinearGradient light(ball, QPointF(end, bottom));
                light.setColorAt(0, opacity(color(i), D::lightTop)); light.setColorAt(1, opacity(color(i), D::lightInk + D::lightPulse * pulse_));
                p.setBrush(light); p.drawPolygon(QPolygonF{ball + QPointF(-radius * D::lightBase, 0), ball + QPointF(radius * D::lightBase, 0),
                    QPointF(end + w * D::lightSpread, bottom), QPointF(end - w * D::lightSpread, bottom)});
            }
        });
        frame.ground(QStringLiteral("dance.disco.floor"), [&](QPainter& p) {
            for (int row = 0; row < D::rows; ++row) {
                const double a = std::pow(row / double(D::rows), D::rowGrowth), b = std::pow((row + 1) / double(D::rows), D::rowGrowth);
                const double y1 = horizon + (bottom - horizon) * a, y2 = horizon + (bottom - horizon) * b;
                const double half = D::columns / 2;
                for (int col = 0; col < D::columns; ++col) {
                    const double left = (col - half) / half, right = (col + 1 - half) / half;
                    const auto x = [&](double side, double depth) { return w / 2 + side * w * (D::floorTop + D::floorSpread * depth); };
                    const QPolygonF tile{QPointF(x(left, a), y1), QPointF(x(right, a), y1), QPointF(x(right, b), y2), QPointF(x(left, b), y2)};
                    const QColor shade = color(col + row);
                    p.setBrush(opacity(shade, D::tileInk + D::tileBreath * (1 + std::sin(t * D::tileBreathSpeed + col * D::tileColumnPhase + row))
                                                  + D::tilePulse * pulse_));
                    p.setPen(QPen(opacity(shade, D::tileEdgeAlpha + D::tileEdgePulse * pulse_), D::tileEdgeWidth * u)); p.drawPolygon(tile);
                }
            }
        });
        frame.add(QStringLiteral("dance.disco.ball"), scene::groundDepth(D::horizon), [&](QPainter& p) {
            p.setPen(QPen(D::threadInk(), D::thread * u)); p.drawLine(QPointF(ball.x(), 0), ball - QPointF(0, radius));
            p.setPen(Qt::NoPen); p.setBrush(D::body()); p.drawEllipse(ball, radius, radius);
            for (int row = 0; row < D::latitudes; ++row) for (int col = 0; col < D::longitudes; ++col) {
                const double lat1 = -pi / 2 + row * pi / D::latitudes, lat2 = lat1 + pi / D::latitudes;
                const double lon1 = col * 2 * pi / D::longitudes + t * D::spin, lon2 = lon1 + 2 * pi / D::longitudes;
                const double face = std::cos((lon1 + lon2) / 2);
                if (face <= 0) continue;
                auto point = [&](double lat, double lon) { return ball + QPointF(std::cos(lat) * std::sin(lon), std::sin(lat)) * radius; };
                const double shine = D::shine + D::shineFace * face * std::cos((lat1 + lat2) / 2);
                QColor tile = ((row + col) % D::mirrorEvery == 0) ? color(row + col) : QColor::fromRgbF(shine * D::mirrorRed, shine * D::mirrorGreen, shine);
                p.setBrush(opacity(tile, D::tile)); p.setPen(QPen(D::tileEdgeInk(), D::tileEdge * u));
                p.drawPolygon(QPolygonF{point(lat1, lon1), point(lat1, lon2), point(lat2, lon2), point(lat2, lon1)});
            }
            p.setBrush(Qt::NoBrush); p.setPen(QPen(opacity(color(0), D::rimInk), D::rim * u)); p.drawEllipse(ball, radius, radius);
        });
    }
    void submitStreamers(scene::Frame& frame, double w, double h, double u, double t)
    {
        using S = StreamersAct;
        for (int ribbon = 0; ribbon < S::ribbons; ++ribbon) {
            QPainterPath path;
            for (int point = 0; point <= S::points; ++point) {
                const double a = point / double(S::points);
                const double x = w * (a * S::ribbonSpan + S::ribbonFrom);
                const double y = h * (S::ribbonRow + S::ribbonWave * std::sin(a * pi * 2 + t * S::waveSpeed + ribbon * S::ribbonPhase)) + ribbon * S::ribbonSpacing * u;
                point ? path.lineTo(x, y) : path.moveTo(x, y);
            }
            frame.add(QStringLiteral("dance.streamer.%1").arg(ribbon),
                      scene::groundDepth(S::ribbonRow + ribbon * S::ribbonSpacing * u / h), [&](QPainter& p) {
                p.setBrush(Qt::NoBrush); p.setPen(QPen(opacity(color(ribbon), S::glow), (S::glowWidth + S::glowPulse * pulse_) * u, Qt::SolidLine, Qt::RoundCap));
                p.drawPath(path);
                p.setPen(QPen(opacity(color(ribbon), S::core), S::coreWidth * u, Qt::SolidLine, Qt::RoundCap)); p.drawPath(path);
            });
        }
        for (int record = 0; record < S::records; ++record) {
            const Disc disc = streamerRecord(record, w, h, u, t); const QPointF center = disc.center; const double r = disc.radius;
            frame.add(QStringLiteral("dance.record.%1").arg(record), scene::groundDepth(center.y() / h), [&](QPainter& p) {
                p.setPen(QPen(opacity(color(record), S::rim), S::rimWidth * u)); p.setBrush(S::vinyl()); p.drawEllipse(center, r, r);
                p.setBrush(Qt::NoBrush); p.setPen(QPen(S::groove(), u));
                for (int groove = 1; groove <= S::grooves; ++groove)
                    p.drawEllipse(center, r * (S::grooveFrom + groove * S::grooveStep), r * (S::grooveFrom + groove * S::grooveStep));
                p.setPen(Qt::NoPen); p.setBrush(color(record)); p.drawEllipse(center, r * S::label, r * S::label);
                p.setBrush(S::holeInk()); p.drawEllipse(center, S::hole * u, S::hole * u);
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
    // and the band over its top. Both the drawing and the placement read this
    // shape.
    struct WornShape { QRectF left, right, box; QPainterPath band; double bandPen = 0, cupPen = 0; };
    // The headphones' measures as shares of the head: a cup's width and
    // height (at least cupAspect times its width), how far each cup reaches
    // past its side of the head, the band's crown above the head, the band's
    // and the cups' strokes, the cups' corners, and how much wider than the
    // head the whole may be and still fit.
    struct Headphones {
        static constexpr double cupWidth = .34, cupHeight = .95, cupAspect = 1.5, leftOut = .55, rightOut = .45, crown = .9;
        static constexpr double bandPen = .13, cupPen = .05, cupCorner = .3, widest = 2;
    };
    static WornShape headphonesAround(const QRectF& head)
    {
        using H = Headphones;
        WornShape shape;
        const double w = head.width() * H::cupWidth, h = std::max(head.height() * H::cupHeight, w * H::cupAspect);
        shape.left = QRectF(head.left() - w * H::leftOut, head.center().y() - h / 2, w, h);
        shape.right = QRectF(head.right() - w * H::rightOut, head.center().y() - h / 2, w, h);
        const double crown = head.top() - head.height() * H::crown;
        shape.band.moveTo(shape.left.center().x(), shape.left.top());
        shape.band.cubicTo(shape.left.center().x(), crown, shape.right.center().x(), crown, shape.right.center().x(), shape.right.top());
        shape.bandPen = head.width() * H::bandPen; shape.cupPen = head.width() * H::cupPen;
        const double b = shape.bandPen / 2, c = shape.cupPen / 2;
        shape.box = shape.band.boundingRect().adjusted(-b, -b, b, b) | shape.left.adjusted(-c, -c, c, c)
            | shape.right.adjusted(-c, -c, c, c);
        return shape;
    }
    // Returns whether the headphones fit: each cup covers its side of the head
    // at the head's height, the band rises above the head, and the whole is
    // less than `widest` times as wide as the head.
    static bool wornFits(const WornShape& shape, const QRectF& head)
    {
        const auto covers = [&](const QRectF& cup, double edge) {
            return cup.left() < edge && cup.right() > edge && cup.center().y() > head.top() && cup.center().y() < head.bottom();
        };
        return covers(shape.left, head.left()) && covers(shape.right, head.right()) && shape.box.top() < head.top()
            && shape.box.width() < head.width() * Headphones::widest;
    }
    // Returns the names of the obstacles crossed by `box`, in the carrier's
    // units, and with `own` also the carrier's head and body; `area` receives
    // the crossed area.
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
    // Returns the place of a prop on its carrier, clear of the carrier's own
    // head and body and of every obstacle: the act's other performers, its
    // scenery, its text, the stage's panels and the props placed before this
    // one. A worn prop takes the carrier's head box. A held prop is tried
    // beside the body on the carrying hand's side, then on the other side,
    // then raised above the head on either side, at each scale from the
    // largest down, and the first free place wins. At each scale the side and
    // pose from the last frame are tried first, so a prop keeps its place
    // while that place is free at the largest scale that is free in any pose.
    // When another pose has room for a larger scale, the prop moves there,
    // also to its other hand or above its head, though its own place is still
    // free. Keeping a shrunk prop in its own place would make it resize for
    // most of the streamers act, because each passing record takes room
    // beside it and gives the room back. When every place overlaps something,
    // the place with the least overlap wins, and its collisions are listed.
    PropPlacement placeProp(const Performer& carrier, const QString& theme, const std::vector<Obstacle>& obstacles,
                            const PropPlacement* last) const
    {
        PropPlacement place; place.theme = theme; place.worn = wornTheme(theme); place.side = carrier.handSide;
        const auto collisions = [&](const QRectF& box, bool own, double& area) { return crossings(carrier, box, own, obstacles, area); };
        double area = 0;
        if (place.worn) {
            // A worn prop moves with the head, so an obstacle that crosses it
            // crosses the head too. Its crossings are reported, but it is
            // placed by fitting (wornFits) and does not move away from them.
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
                // Raised: the prop is held up beside the top of the head, with
                // its base just above the head.
                candidate.grip = QPointF(pose.side * carrier.head.width() / 2,
                                         carrier.own().top() - propMargin - scale * std::max(0.0, shape.bottom()));
            } else {
                // Beside the body: the hand reaches out on this side just far
                // enough for the prop to clear the head and the body, and at
                // least as far as its natural reach; a pose that needs more
                // than maxReach is skipped.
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
    // and reports the placement in the dance's status, in the pane's logical
    // pixels.
    void drawPlacedProp(QPainter& p, const Performer& carrier, const PropPlacement& place, double t)
    {
        if (place.worn) {
            const WornShape shape = headphonesAround(carrier.head);
            const QColor accent = color(0);
            p.save();
            p.setBrush(Qt::NoBrush); p.setPen(QPen(accent, shape.bandPen, Qt::SolidLine, Qt::RoundCap)); p.drawPath(shape.band);
            p.setBrush(DanceInk::propInk()); p.setPen(QPen(DanceInk::propWhite(), shape.cupPen));
            const double round = shape.left.width() * Headphones::cupCorner;
            p.drawRoundedRect(shape.left, round, round); p.drawRoundedRect(shape.right, round, round);
            p.restore();
        } else {
            p.save(); p.translate(place.grip); p.scale(place.scale, place.scale); drawHeld(p, place.theme, t); p.restore();
        }
        const QTransform map = p.worldTransform();
        const auto rect = [&](const QRectF& r) { return rectJson(map.mapRect(r)); };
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
    // A held prop sways by `sway` degrees at swaySpeed and is drawn with edges
    // `stroke` wide. Each theme's own colours are defined here, and its shape
    // is written in drawHeld() as its outline in prop units.
    struct HeldProp {
        static constexpr double sway = 3, swaySpeed = .6, stroke = 5;
        static QColor bottle() { return QColor("#087c68"); }
        static QColor olive() { return QColor("#53933a"); }
        static QColor oliveEdge() { return QColor("#a7ff85"); }
        static QColor north() { return QColor("#ff795e"); }
        static QColor south() { return QColor("#75e7ff"); }
        static QColor stem() { return QColor("#88d88b"); }
        static QColor seedHead() { return QColor("#ffe797"); }
        static QColor flame() { return QColor("#ec5b38"); }
        static QColor flameEdge() { return QColor("#ffc575"); }
        static QColor flameCore() { return QColor("#ffde72"); }
    };
    // Draws a held prop at its grip, in prop units; the prop rises from the
    // origin.
    void drawHeld(QPainter& p, const QString& theme, double t)
    {
        using H = HeldProp;
        p.save(); p.rotate(H::sway * std::sin(t * H::swaySpeed));
        const QColor accent = color(0), ink = DanceInk::propInk(), white = DanceInk::propWhite();
        p.setPen(QPen(accent, H::stroke, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin)); p.setBrush(ink);
        if (theme == QStringLiteral("bottles")) {
            p.setBrush(H::bottle()); p.drawRoundedRect(QRectF(-29, -98, 58, 98), 13, 13);
            p.drawRoundedRect(QRectF(-12, -139, 24, 48), 5, 5);
            p.setBrush(accent); p.drawRoundedRect(QRectF(-16, -148, 32, 13), 4, 4);
            p.setPen(Qt::NoPen); p.setBrush(white); p.drawRoundedRect(QRectF(-22, -72, 44, 38), 5, 5);
            p.setBrush(ink); p.drawEllipse(QPointF(0, -53), 11, 11);
        } else if (theme == QStringLiteral("cocktail")) {
            p.setBrush(opacity(accent, .65)); p.drawPolygon(QPolygonF{QPointF(-60, -123), QPointF(60, -123), QPointF(0, -56)});
            p.drawLine(QPointF(0, -56), QPointF(0, -8)); p.drawLine(QPointF(-35, -8), QPointF(35, -8));
            p.setPen(QPen(white, 7, Qt::SolidLine, Qt::RoundCap)); p.drawLine(QPointF(22, -92), QPointF(47, -162));
            p.setPen(QPen(H::oliveEdge(), H::stroke)); p.setBrush(H::olive()); p.drawEllipse(QPointF(-44, -123), 20, 20);
        } else if (theme == QStringLiteral("compass")) {
            p.drawEllipse(QPointF(0, -76), 64, 64);
            p.setPen(QPen(white, H::stroke));
            for (int direction = 0; direction < 4; ++direction) {
                const double angle = direction * pi / 2;
                p.drawLine(QPointF(std::sin(angle) * 45, -76 + std::cos(angle) * 45), QPointF(std::sin(angle) * 55, -76 + std::cos(angle) * 55));
            }
            p.setPen(Qt::NoPen); p.setBrush(H::north()); p.drawPolygon(QPolygonF{QPointF(0, -129), QPointF(-16, -70), QPointF(15, -76)});
            p.setBrush(H::south()); p.drawPolygon(QPolygonF{QPointF(0, -25), QPointF(-16, -70), QPointF(15, -76)});
        } else if (theme == QStringLiteral("dandelion")) {
            p.setPen(QPen(H::stem(), 7, Qt::SolidLine, Qt::RoundCap)); p.drawLine(QPointF(0, 0), QPointF(0, -140));
            p.setBrush(H::stem()); p.drawEllipse(QRectF(-42, -68, 40, 18)); p.drawEllipse(QRectF(2, -93, 40, 18));
            p.setPen(QPen(white, 4, Qt::SolidLine, Qt::RoundCap));
            for (int seed = 0; seed < 12; ++seed) {
                const double a = seed * 2 * pi / 12;
                const QPointF end(std::sin(a) * 54, -143 + std::cos(a) * 54);
                p.drawLine(QPointF(0, -143), end); p.drawLine(end + QPointF(-8, -5), end + QPointF(8, 5));
                p.drawLine(end + QPointF(5, -8), end + QPointF(-5, 8));
            }
            p.setPen(Qt::NoPen); p.setBrush(H::seedHead()); p.drawEllipse(QPointF(0, -143), 10, 10);
        } else if (theme == QStringLiteral("embers")) {
            QPainterPath flame; flame.moveTo(0, 0); flame.cubicTo(-73, -32, -55, -91, -28, -143);
            flame.cubicTo(-20, -100, 8, -103, 12, -162); flame.cubicTo(80, -91, 76, -22, 0, 0);
            p.setPen(QPen(H::flameEdge(), H::stroke)); p.setBrush(H::flame()); p.drawPath(flame);
            p.scale(.48, .65); p.setPen(Qt::NoPen); p.setBrush(H::flameCore()); p.drawPath(flame);
        } else if (theme == QStringLiteral("speaker")) {
            p.drawRoundedRect(QRectF(-48, -144, 96, 144), 11, 11);
            p.setBrush(opacity(accent, .4)); p.drawEllipse(QPointF(0, -99), 28, 28); p.drawEllipse(QPointF(0, -37), 31, 31);
            p.setBrush(accent); p.drawEllipse(QPointF(0, -37), 11, 11);
        } else if (theme == QStringLiteral("microphone")) {
            p.setPen(QPen(accent, 20, Qt::SolidLine, Qt::RoundCap)); p.drawLine(QPointF(0, -5), QPointF(20, -93));
            p.setPen(QPen(white, H::stroke)); p.setBrush(ink); p.drawEllipse(QRectF(-15, -165, 70, 86));
            p.drawLine(QPointF(-7, -127), QPointF(47, -127)); p.drawLine(QPointF(-6, -111), QPointF(45, -111));
        } else {
            p.drawEllipse(QPointF(0, -74), 64, 64); p.setPen(QPen(white, 3)); p.drawEllipse(QPointF(0, -74), 45, 45);
            p.setPen(Qt::NoPen); p.setBrush(accent); p.drawEllipse(QPointF(0, -74), 24, 24);
            p.setBrush(ink); p.drawEllipse(QPointF(0, -74), 5, 5);
        }
        p.restore();
    }
    void drawFan(QPainter& p, const Performer& fan, const PropPlacement* place, double t)
    {
        using F = Fan;
        p.save(); p.translate(fan.at); p.scale(fan.scale, fan.scale);
        const QColor accent = color(fan.id + 1); const double bounce = fan.bounce, lift = fan.lift;
        const bool holding = place && !place->worn;
        p.setPen(QPen(accent, F::limbWidth, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        for (int side : {-1, 1}) {
            p.drawPolyline(QPolygonF{QPointF(side * 13, -31 - bounce), QPointF(side * 21, -13), QPointF(side * 27, 0)});
            p.drawLine(QPointF(side * 27 - F::toe, 0), QPointF(side * 27 + F::toe, 0));
            const QPointF hand = holding && side == place->side ? place->grip - QPointF(0, bounce)
                                                                : F::restingHand(side, lift) - QPointF(0, bounce);
            p.drawPolyline(QPolygonF{QPointF(side * 24, -67 - bounce), QPointF(side * 37, -56 - 24 * lift - bounce), hand});
            p.setBrush(accent); p.drawEllipse(hand, F::hand, F::hand);
        }
        p.translate(0, -bounce); p.setBrush(DanceInk::dark()); p.setPen(QPen(accent, F::edgeWidth));
        p.drawRoundedRect(F::body, F::bodyCorner, F::bodyCorner); p.drawRoundedRect(F::head, F::headCorner, F::headCorner);
        p.setBrush(opacity(accent, F::chestLight)); p.drawEllipse(QPointF(0, -56), F::chest, F::chest);
        p.setPen(Qt::NoPen); p.setBrush(F::eyes()); p.drawEllipse(QPointF(-12, -105), 4.5, 6); p.drawEllipse(QPointF(12, -105), 4.5, 6);
        p.setPen(QPen(F::eyes(), F::smileWidth, Qt::SolidLine, Qt::RoundCap)); p.drawArc(QRectF(-9, -105, 18, 15), 205 * arcUnits, 130 * arcUnits);
        if (place) drawPlacedProp(p, fan, *place, t);
        p.restore();
    }
    void submitStadium(scene::Frame& frame, double w, double h, double u, double t)
    {
        using S = StadiumAct;
        for (const auto& fan : cast_)
            frame.stand(fan.name, fan.at.y() / h, [&](QPainter& p) { drawFan(p, fan, placementOf(fan), t); });
        const double phase = stadiumCardPhase(t);
        if (phase >= S::cardFrom && phase < S::cardUntil) {
            const QRectF card = stadiumCard(w, h, u);
            QFont font(QStringLiteral("DejaVu Sans")); font.setPixelSize(qRound(S::words * u)); font.setBold(true);
            const auto words = text_fit::fit(static_cast<int>(t / S::cardCycle) % 2 ? QStringLiteral("BIS!") : QStringLiteral("OPA!"), font,
                                               card.adjusted(S::padX * u, S::padY * u, -S::padX * u, -S::padY * u), Qt::AlignCenter, 1,
                                               font.pixelSize() * S::smallestShare);
            frame.text.insert(QStringLiteral("dance.stadium.card"), text_fit::record(words));
            frame.add(QStringLiteral("dance.stadium.card"), scene::groundDepth(S::firstRow), [&](QPainter& p) {
                using scene::Ease;
                p.save(); p.setOpacity(std::min(Ease::steady((phase - S::cardFrom) / S::cardFade), Ease::steady((S::cardUntil - phase) / S::cardFade)));
                p.setPen(QPen(color(2), stadiumCardOutline(u))); p.setBrush(DanceInk::dark()); p.drawRoundedRect(card, S::corner * u, S::corner * u);
                p.setPen(S::wordsInk()); text_fit::draw(p, words);
                p.restore();
            });
        }
    }
    // A conga robot's head, body and the part above its head, in its own
    // units: the leader's head is a disc under a hat, and the other robots'
    // heads are rounded boxes under an antenna.
    static QRectF congaHead(int robot) { return robot == 0 ? QRectF(-34, -147, 68, 68) : QRectF(-30, -132, 60, 39); }
    static QRectF congaBody() { return QRectF(-25, -88, 50, 53); }
    static QRectF congaHat(int robot) { return robot == 0 ? QRectF(-15, -171, 30, 26) : QRectF(-10, -153, 20, 22); }
    void submitConga(scene::Frame& frame, double w, double h, double u, double t)
    {
        using C = CongaAct;
        QPainterPath trail;
        for (int point = 0; point <= C::trailPoints; ++point) {
            // The trail's points take the path's progress at x from 0 to 1 of
            // the width, so the trail spans the pane.
            const QPointF at = congaPoint(w, h, t, (point / double(C::trailPoints) - C::pathFrom) / C::pathSpan) + QPointF(0, C::trailDrop * u);
            point ? trail.lineTo(at) : trail.moveTo(at);
        }
        frame.ground(QStringLiteral("dance.conga.trail"), [&](QPainter& p) {
            p.setBrush(Qt::NoBrush); p.setPen(QPen(opacity(color(0), C::trailInk), C::trailWidth * u, Qt::DashLine)); p.drawPath(trail);
        });
        for (const auto& performer : cast_) {
            const int robot = performer.id;
            const double x = performer.at.x(), y = performer.at.y(), gait = performer.gait, bounce = performer.bounce;
            const QColor accent = color(robot);
            frame.ground(QStringLiteral("dance.conga.shadow.%1").arg(robot), [&](QPainter& p) {
                p.save(); p.translate(x, y); p.scale(performer.scale, performer.scale);
                p.setPen(Qt::NoPen); p.setBrush(C::shadow()); p.drawEllipse(C::shadowBox);
                p.restore();
            });
            frame.stand(performer.name, y / h, [&](QPainter& p) {
                p.save(); p.translate(x, y); p.scale(performer.scale, performer.scale);
                const PropPlacement* place = placementOf(performer);
                p.setPen(QPen(opacity(accent, C::limbInk), C::limbWidth, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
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
                                                 : QPointF(side * 59, (waving ? C::wavingHandY : C::handY) - bounce + C::handStep * step);
                    p.drawPolyline(QPolygonF{shoulder, elbow, hand});
                    p.setBrush(opacity(accent, C::handInk)); p.drawEllipse(hand, C::hand, C::hand);
                }
                p.translate(0, -bounce);
                p.setPen(QPen(opacity(accent, C::bodyEdge), C::bodyEdgeWidth)); p.setBrush(C::body());
                p.drawRoundedRect(congaBody(), C::bodyCorner, C::bodyCorner);
                p.setBrush(opacity(accent, C::chestLight)); p.drawEllipse(QPointF(0, C::chestY), C::chest, C::chest);
                const double core = C::chestCoreSize + C::chestCorePulse * pulse_;
                p.setBrush(opacity(accent, C::chestCore)); p.drawEllipse(QPointF(0, C::chestY), core, core);
                if (robot == 0) {
                    p.setBrush(C::leaderHead()); p.drawEllipse(congaHead(robot));
                    p.setBrush(Qt::NoBrush); p.setPen(QPen(opacity(accent, C::ringInk), 1));
                    for (int ring = 0; ring < C::rings; ++ring)
                        p.drawEllipse(QPointF(0, C::headY), C::ringRadius + ring * C::ringStep, C::ringRadius + ring * C::ringStep);
                    p.setPen(Qt::NoPen); p.setBrush(color(1)); p.drawEllipse(QPointF(0, C::headY), C::face, C::face);
                    p.setBrush(color(2)); p.drawPolygon(QPolygonF{QPointF(-13, -146), QPointF(0, -169), QPointF(13, -146)});
                } else {
                    p.setPen(QPen(opacity(accent, C::bodyEdge), C::bodyEdgeWidth)); p.setBrush(C::head());
                    p.drawRoundedRect(congaHead(robot), C::headCorner, C::headCorner);
                    p.drawLine(QPointF(0, -132), QPointF(C::antennaSway * gait, -145));
                    p.setBrush(accent); p.drawEllipse(QPointF(C::antennaSway * gait, -148), C::antennaTip, C::antennaTip);
                }
                p.setPen(Qt::NoPen); p.setBrush(C::eyes());
                p.drawEllipse(QPointF(-11, -115), 4, 6); p.drawEllipse(QPointF(11, -115), 4, 6);
                p.setBrush(Qt::NoBrush); p.setPen(QPen(C::eyes(), 2));
                p.drawArc(QRectF(-8, -115, 16, 16), 205 * arcUnits, 130 * arcUnits);
                if (place) drawPlacedProp(p, performer, *place, t);
                p.restore();
            });
        }
    }
    void submitKolo(scene::Frame& frame, double w, double h, double u, double t)
    {
        using K = KoloAct;
        struct Dancer { QPointF foot, shoulder; double scale, step, bounce; int id; };
        std::array<Dancer, K::dancers> dancers;
        std::array<QPointF, K::dancers> hands;
        const auto set = koloSet(w, h);
        const QPointF center = set.center;
        const double rx = set.rx, ry = set.ry;
        frame.ground(QStringLiteral("dance.kolo.floor"), [&](QPainter& p) {
            p.setBrush(K::floor()); p.setPen(QPen(opacity(color(0), K::floorEdge), K::floorEdgeWidth * u));
            p.drawEllipse(center + QPointF(0, K::floorDrop * u), rx + K::floorX * u, ry + K::floorY * u);
        });
        for (int i = 0; i < K::dancers; ++i) {
            const double angle = t * K::turnSpeed + i * 2 * pi / K::dancers, depth = std::sin(angle);
            const double step = std::sin(t * K::stepSpeed + i * K::stepPhase), scale = u * (K::scale + K::depthScale * depth);
            const QPointF foot = center + QPointF(rx * std::cos(angle), ry * depth);
            const double bounce = (K::stepBounce * std::abs(step) + K::pulseBounce * pulse_) * scale;
            dancers[i] = {foot, foot - QPointF(0, K::shoulderHeight * scale + bounce), scale, step, bounce, i};
        }
        for (int i = 0; i < K::dancers; ++i)
            hands[i] = (dancers[i].shoulder + dancers[(i + 1) % K::dancers].shoulder) * .5 + QPointF(0, -K::handSway * u * std::sin(t * K::handSpeed));
        std::sort(dancers.begin(), dancers.end(), [](const Dancer& a, const Dancer& b) { return a.foot.y() < b.foot.y(); });
        for (const auto& d : dancers) {
            const QColor accent = color(d.id);
            frame.ground(QStringLiteral("dance.kolo.shadow.%1").arg(d.id), [&](QPainter& p) {
                p.save(); p.translate(d.foot); p.scale(d.scale, d.scale);
                p.setPen(Qt::NoPen); p.setBrush(K::shadow()); p.drawEllipse(K::shadowBox);
                p.restore();
            });
            frame.stand(QStringLiteral("dance.kolo.dancer.%1").arg(d.id), d.foot.y() / h, [&](QPainter& p) {
                // Each dancer's arms end at the hands shared with its two
                // neighbours.
                p.setPen(QPen(opacity(color(d.id), K::armInk), K::armWidth * u, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
                for (const auto& hand : {hands[(d.id + K::dancers - 1) % K::dancers], hands[d.id]}) {
                    const double side = hand.x() < d.shoulder.x() ? -1 : 1;
                    const QPointF shoulder = d.shoulder + QPointF(side * K::shoulderX * d.scale, 0);
                    p.drawPolyline(QPolygonF{shoulder, (shoulder + hand) * .5 + QPointF(0, K::elbowSag * u), hand});
                }
                p.setBrush(K::handInk()); p.drawEllipse(hands[d.id], K::hand * u, K::hand * u);
                p.save(); p.translate(d.foot); p.scale(d.scale, d.scale);
                const double bounce = d.bounce / d.scale;
                p.setPen(QPen(accent, K::limbWidth, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
                for (int side : {-1, 1}) {
                    const double step = side * d.step;
                    const QPointF foot(side * 27 + d.step * 7, -std::max(0.0, step) * 10);
                    p.drawPolyline(QPolygonF{QPointF(side * 13, -34 - bounce), QPointF(side * 21, -17 - step * 5), foot});
                    p.drawLine(foot - QPointF(9, 0), foot + QPointF(9, 0));
                }
                p.translate(0, -bounce); p.setBrush(K::bodyInk()); p.setPen(QPen(accent, K::bodyEdgeWidth));
                p.drawRoundedRect(K::bodyBox, K::bodyCorner, K::bodyCorner);
                p.drawRoundedRect(K::headBox, K::headCorner, K::headCorner);
                p.drawLine(QPointF(0, K::headBox.top()), QPointF(0, -143));
                p.setBrush(accent); p.drawEllipse(QPointF(0, -146), K::antennaTip, K::antennaTip);
                p.setBrush(opacity(accent, K::chestLight)); p.drawEllipse(QPointF(0, -59), K::chest + pulse_, K::chest + pulse_);
                p.setPen(Qt::NoPen); p.setBrush(K::eyes());
                p.drawEllipse(QPointF(-12, -112), 5, 6); p.drawEllipse(QPointF(12, -112), 5, 6);
                p.setPen(QPen(K::eyes(), 3, Qt::SolidLine, Qt::RoundCap));
                p.drawArc(QRectF(-10, -111, 20, 16), 205 * arcUnits, 130 * arcUnits);
                p.restore();
            });
        }
    }
    void submitTram(scene::Frame& frame, double w, double h, double u, double t)
    {
        using T = TramAct;
        // The act draws a travelling city backdrop and one large blue tram
        // with dancing passengers.
        for (int building = 0; building < T::buildings; ++building) {
            const double x = w * (fraction(building / double(T::buildings) - t * T::citySpeed) * T::citySpan + T::cityFrom);
            const double height = (T::buildingHeight + (building * int(T::buildingStep)) % int(T::buildingSpread)) * u, bottom = h * T::cityBottom;
            frame.add(QStringLiteral("dance.tram.building.%1").arg(building), scene::groundDepth(T::cityRow), [&](QPainter& p) {
                p.setPen(QPen(opacity(color(building), T::buildingEdge), T::buildingEdgeWidth * u));
                p.setBrush(T::building(building));
                p.drawRoundedRect(QRectF(x, bottom - height, w * T::buildingWidth, height), T::buildingCorner * u, T::buildingCorner * u);
                for (int row = 0; row < T::windowRows; ++row) for (int col = 0; col < T::windowColumns; ++col) {
                    p.setPen(Qt::NoPen); p.setBrush(opacity(color(building + row), T::windowInk + T::windowPulse * pulse_));
                    p.drawRect(QRectF(x + (T::windowX + col * T::windowSpacingX) * u, bottom - height + (T::windowY + row * T::windowSpacingY) * u,
                                      T::windowWidth * u, T::windowHeight * u));
                }
            });
        }
        const auto set = tramSet(w, h, u, t);
        const double rail = set.rail;
        frame.ground(QStringLiteral("dance.tram.rails"), [&](QPainter& p) {
            p.setPen(QPen(T::railInk(), T::railWidth * u)); p.drawLine(QPointF(0, rail), QPointF(w, rail));
            p.drawLine(QPointF(0, rail + T::gauge * u), QPointF(w, rail + T::gauge * u));
            for (int tie = 0; tie < T::ties; ++tie) {
                const double x = w * fraction(tie / double(T::ties) - t * T::tieSpeed);
                p.setPen(QPen(T::tieInk(), T::tieWidth * u)); p.drawLine(QPointF(x, rail), QPointF(x - T::tieSlant * u, rail + T::gauge * u));
            }
        });
        const double tw = set.width, th = set.height, x = set.x, y = set.y;
        const float depth = scene::groundDepth(rail / h);
        // The destination sign: the line number on the left, then, as on a
        // real tram, the destination and the next stop in turn.
        const QRectF sign = tramSignPanel(set, u).adjusted(T::signInset * u, 0, -T::signInset * u, 0);
        QFont signFont(QStringLiteral("DejaVu Sans")); signFont.setPixelSize(qRound(T::signPixels * u)); signFont.setBold(true);
        const auto route = text_fit::fit(QStringLiteral("30"), signFont, QRectF(sign.left(), sign.top(), T::routeWidth * u, sign.height()),
                                           Qt::AlignLeft | Qt::AlignVCenter, 1, signFont.pixelSize() * T::smallestShare);
        const auto stop = text_fit::fit(static_cast<int>(t / T::stopSeconds) % 2 ? QStringLiteral("SLJEDEĆA: REFREN") : QStringLiteral("LARICS"), signFont,
                                          sign.adjusted(T::stopInset * u, 0, -T::stopInset * u, 0), Qt::AlignCenter, 1, signFont.pixelSize() * T::smallestShare);
        frame.text.insert(QStringLiteral("dance.tram.route"), text_fit::record(route));
        frame.text.insert(QStringLiteral("dance.tram.sign"), text_fit::record(stop));
        frame.add(QStringLiteral("dance.tram.wire"), depth, [&](QPainter& p) {
            p.setPen(QPen(T::wireInk(), T::wireWidth * u));
            p.drawLine(QPointF(0, set.wire), QPointF(w, set.wire));
        });
        // frame.stand gives the car its floor point on the rails, and the wire
        // above it is added with a depth only (frame.add).
        frame.stand(QStringLiteral("dance.tram.body"), rail / h, [&](QPainter& p) {
            // The pole runs from the roof to the wire.
            p.setPen(QPen(T::wireInk(), T::wireWidth * u));
            const double pole = x + tw * T::poleAt;
            p.drawPolyline(QPolygonF{QPointF(pole - T::poleFoot * u, y), QPointF(pole + T::poleKnee * u, y - T::poleKneeY * u),
                QPointF(pole - T::poleHead * u, set.wire), QPointF(pole + T::poleFoot * u, set.wire)});
            for (double fraction : T::axles) {
                const QPointF axle(x + tw * fraction, y + th + T::axleDrop * u);
                p.setPen(QPen(T::wheelEdgeInk(), T::wheelEdge * u)); p.setBrush(T::wheelInk()); p.drawEllipse(axle, T::wheel * u, T::wheel * u);
                const QPointF spoke(std::cos(t * T::spin) * T::spoke * u, std::sin(t * T::spin) * T::spoke * u);
                p.drawLine(axle - spoke, axle + spoke);
            }
            QLinearGradient body(0, y, 0, y + th); body.setColorAt(0, T::bodyTop()); body.setColorAt(1, T::bodyBottom());
            p.setPen(QPen(T::bodyEdgeInk(), T::bodyEdge * u)); p.setBrush(body); p.drawRoundedRect(QRectF(x, y, tw, th), T::bodyCorner * u, T::bodyCorner * u);
            const double windowGap = T::windowGap * u, windowWidth = (tw - 2 * T::windowSide * u - (T::windows - 1) * windowGap) / T::windows;
            for (int passenger = 0; passenger < T::windows; ++passenger) {
                const QRectF window(x + T::windowSide * u + passenger * (windowWidth + windowGap), y + T::windowTop * u, windowWidth, T::passengerWindow * u);
                p.setPen(QPen(T::windowEdgeInk(), T::windowEdge * u)); p.setBrush(T::windowInkDark()); p.drawRoundedRect(window, T::windowCorner * u, T::windowCorner * u);
                const double clip = T::clipInset * u;
                p.save(); p.setClipRect(window.adjusted(clip, clip, -clip, -clip));
                drawFan(p, fanPerformer(QStringLiteral("dance.tram.passenger.%1").arg(passenger),
                                        QPointF(window.center().x(), window.bottom() + T::passengerDrop * u), u * T::passengerScale,
                                        T::passengerLift + T::passengerSwing * std::sin(t * T::passengerSpeed + passenger * T::passengerPhase), passenger, false, 1),
                        nullptr, t);
                p.restore();
            }
            p.setPen(Qt::NoPen); p.setBrush(T::signInk());
            p.drawRoundedRect(tramSignPanel(set, u), T::signCorner * u, T::signCorner * u);
            p.setPen(T::signWords()); text_fit::draw(p, route); text_fit::draw(p, stop);
            p.setPen(QPen(T::stripe(), T::stripeWidth * u));
            p.drawLine(QPointF(x + T::stripeInset * u, y + T::stripeY * u), QPointF(x + tw - T::stripeInset * u, y + T::stripeY * u));
            p.setPen(Qt::NoPen); p.setBrush(T::headlamp());
            p.drawRoundedRect(QRectF(x + tw - T::headlampInset * u, y + T::lampY * u, T::headlampWidth * u, T::lampHeight * u), T::lampCorner * u, T::lampCorner * u);
            p.setBrush(T::taillamp());
            p.drawRoundedRect(QRectF(x + T::taillampInset * u, y + T::lampY * u, T::taillampWidth * u, T::lampHeight * u), T::lampCorner * u, T::lampCorner * u);
        });
    }
    // The drifting confetti: `pieces` pieces rise from below the pane (from
    // `bottom` across `rise` of its height), each at its own speed, spread
    // across the width by the fractional parts of i times irrational numbers,
    // and swaying. They spin, and they glow with the energy and the beat. The
    // confetti drift over the whole stage, photographs and captions included,
    // so each piece is a front actor, outside the scene's depth order.
    struct Confetti {
        static constexpr int pieces = 24, speeds = 5, spins = 9, lengths = 6;
        static constexpr double ageSpread = .61803398875, speed = .025, speedStep = .002, xSpread = .754877666, sway = .027, swaySpeed = .3;
        static constexpr double bottom = 1.08, rise = .88, spin = 12, turn = 37, ink = .24, energyInk = .17, pulseInk = .12;
        static constexpr double width = 9, length = 18, lift = 12, corner = 1;
    };
    void submitConfetti(scene::Frame& frame, double w, double h, double u, double t)
    {
        using C = Confetti;
        for (int i = 0; i < C::pieces; ++i) {
            const double age = fraction(i * C::ageSpread + t * (C::speed + (i % C::speeds) * C::speedStep));
            const double fade = std::sin(age * pi);
            const double x = w * fraction(i * C::xSpread + C::sway * std::sin(t * C::swaySpeed + i));
            const double y = h * (C::bottom - age * C::rise);
            frame.front(QStringLiteral("dance.confetti.%1").arg(i), [&](QPainter& p) {
                p.setPen(Qt::NoPen);
                p.translate(x, y); p.rotate(t * (C::spin + i % C::spins) + i * C::turn);
                p.setBrush(opacity(color(i), fade * (C::ink + C::energyInk * energy_ + C::pulseInk * pulse_)));
                p.drawRoundedRect(QRectF(-C::width / 2 * u, -C::lift * u, C::width * u, (C::length + i % C::lengths) * u), C::corner * u, C::corner * u);
            });
        }
    }
    QPointer<CubeWidget> cube_;
    QPointer<scene::Scene> scene_;
    QPointer<party::Formations> formations_;
    QPointer<party::Commands> commands_;
    QPointer<qtra::Des> des_;
    bool quitting_ = false;   // the application is about to quit (aboutToQuit)
    party::DesView view_;
    qtra::DesMirror mirror_;   // the mirror of the controller's state, read by the board
    QString onStage_ = QStringLiteral("disco");
    QPointer<QPushButton> lensButton_;
    party::ControlPlace lensPlace_;   // the lens button's place (party::ControlPlace), with the name of the covered panel
    std::vector<party::KeepClear> lensPanels_;   // the stage's panels at the button's last placement
    quint64 actToken_ = 0;
    bool resumeStoppedAct_ = false;
    QHash<qint64, party::CommandReply> volleyReplies_;
    qint64 volleyRuns_ = 0;
    quint64 volleyToken_ = 0;   // the token of the volley being fired by the cannons (endVolley)
    double burstStart_ = -100; int bursts_ = 0;
    QTimer poll_; QElapsedTimer clock_, frameClock_; QLocalSocket socket_;
    double clockOffset_ = 0;
    // The act's clock at the last drawn frame, and the box of each of the
    // dance's actors in that frame.
    double drawnClock_ = 0;
    std::vector<std::pair<QString, QRect>> drawnActors_;
    QByteArray buffer_, bytes_; QString stateFile_, socketPath_, audioError_, stateError_, act_, songKey_;
    QString theme_ = QStringLiteral("record"), automaticTheme_ = QStringLiteral("record"), themeSource_ = QStringLiteral("automatic");
    quint64 frames_ = 0, beats_ = 0; qint64 formStartedAt_ = 0, formIntervalMs_ = Pace::formMs;
    QHash<QString, QRectF> propBounds_; QJsonArray propReport_, regionReport_;
    std::vector<Performer> cast_; std::vector<party::KeepClear> regions_, propRegions_; QHash<QString, PropPlacement> placements_;
    QHash<QString, PropMotion> propMotion_;
    int cycle_ = 0, songRevision_ = 0; double pulse_ = 0, bpm_ = 0, drawMs_ = 0, energy_ = booth::sceneDefaults().energy; bool cool_ = true;
};

QPointer<PartyDance> dance;
// QTRA_KEEP lists the status fields that agentctl compares before and after a
// change to the host (module_handover.h): the lens setting, the act timer's
// interval and the rotation's position in it must be equal, and the act clock
// must be the same or larger, because a new generation continues all of them.
QTRA_KEEP(R"({"requests": [{"request": {"status": true},
    "fields": {"lensZoom": "equal", "formIntervalMs": "equal", "formPhaseMs": "equal", "clockSeconds": "rising"}}]})");
constexpr const char* descriptorName = "LARICS procedural party dance";
module_handover::Keeper keeper;
// Returns the fields of a run request that bring a new generation up in this
// generation's state (module_handover.h). The new generation continues from
// the values in "resume" and does not set them anew: the act, its cycle and
// the form timer as they run, the act's clock with the wall time of its
// reading and the confetti's start on that clock, and the song and theme
// followed by the props.
QJsonObject handover(const PartyDance& d)
{
    return {{QStringLiteral("stateFile"), d.stateFile_}, {QStringLiteral("agentSocket"), d.socketPath_},
            {QStringLiteral("act"), d.act_},
            {QStringLiteral("startAct"), danceActs().value(d.cycle_)},
            {QStringLiteral("formSeconds"), double(d.formIntervalMs_ / msPerSecond)},
            {QStringLiteral("resume"), QJsonObject{
                {QStringLiteral("act"), d.act_}, {QStringLiteral("cycle"), d.cycle_},
                {QStringLiteral("formStartedAt"), d.formStartedAt_}, {QStringLiteral("formIntervalMs"), d.formIntervalMs_},
                {QStringLiteral("songKey"), d.songKey_}, {QStringLiteral("songRevision"), d.songRevision_},
                {QStringLiteral("automaticTheme"), d.automaticTheme_}, {QStringLiteral("theme"), d.theme_},
                {QStringLiteral("themeSource"), d.themeSource_},
                {QStringLiteral("clockSeconds"), d.seconds()}, {QStringLiteral("clockAt"), QDateTime::currentMSecsSinceEpoch()},
                {QStringLiteral("burstStart"), d.burstStart_}}},
            {QStringLiteral("lensZoom"), d.view_.lensZoom()}};
}
void PartyDance::keep()
{
    if (cameUp_) keeper.write(handover(*this));
}
void release(const RuntimeAgentHost* host)
{
    if (!host || host->abi_version != RUNTIME_AGENT_ABI) return;
    // The descriptor declares the gui executor, and the host runs and releases
    // the module only there, so the module's widget is built and deleted on
    // the GUI thread and not inside the cube's paint.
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
    auto* cube = static_cast<CubeWidget*>(host->find_qobject(host->agent_context, "cubeView"));
    if (!cube) { host->fail(host->invocation_context, "cubeView was not found"); return; }
    if (request.value(QStringLiteral("handover")).toBool()) {
        module_handover::complete(host, dance ? handover(*dance) : module_handover::handed(host, descriptorName)); return;
    }
    // A status request only reads (module_handover.h): it does not mark the
    // generation installed or write the handover entry.
    if (request.value(QStringLiteral("status")).toBool()) {
        module_handover::complete(host, dance ? dance->status() : QJsonObject{{QStringLiteral("active"), false}}); return;
    }
    if (request.value(QStringLiteral("restore")).toBool()) { release(host); return; }
    keeper.attach(host, descriptorName);
    // A generation coming up uses the previous generation's handover as
    // defaults under the request's own fields. With "resume", it continues the
    // act, its cycle and the form timer where they are, so the fields of the
    // handover that would set them anew and restart the timer (act, startAct
    // and formSeconds) are dropped.
    const bool comingUp = !dance;
    if (comingUp) {
        QJsonObject handed = module_handover::handed(host, descriptorName);
        if (handed.contains(QStringLiteral("resume")) || request.contains(QStringLiteral("resume")))
            for (const char* field : {"act", "startAct", "formSeconds"}) handed.remove(QLatin1String(field));
        request = module_handover::withHandover(handed, request);
    }
    // resume is used only when this generation comes up (new PartyDance
    // below); a running generation ignores it.
    const QJsonObject resume = request.take(QStringLiteral("resume")).toObject();
    if (request.contains(QStringLiteral("act"))) {
        const QString act = request.value(QStringLiteral("act")).toString();
        if (act != QStringLiteral("auto") && !danceActs().contains(act)) {
            host->fail(host->invocation_context, ("act must be auto or one of " + danceActs().join(QStringLiteral(", "))).toUtf8().constData()); return;
        }
    }
    if (request.contains(QStringLiteral("startAct")) && !danceActs().contains(request.value(QStringLiteral("startAct")).toString())) {
        host->fail(host->invocation_context, "startAct must give a supported dance act"); return;
    }
    if (request.contains(QStringLiteral("clockSeconds"))) {
        const auto value = request.value(QStringLiteral("clockSeconds"));
        constexpr qint64 latestClock = 1000000;   // the latest act clock allowed in a test's clockSeconds, in seconds
        if (!value.isDouble() || !std::isfinite(value.toDouble()) || value.toDouble() < 0 || value.toDouble() > latestClock) {
            host->fail(host->invocation_context, QStringLiteral("clockSeconds must be a number from 0 to %1").arg(latestClock).toUtf8().constData()); return;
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
        dance = new PartyDance(cube, resume);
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
