#include "agent/drawing_generation.h"
#include "stage_draw.h"
// The party stage: a display that follows the JSON state file of booth/service
// while qtra keeps rendering and analysing the system audio. The fleet's
// colours and silhouettes follow the LARICS Spomenar robots, and their cargo
// is a record.
#include "agent/agent_abi.h"
#include "cube_widget.h"
#include "agent/discrete_events.h"
#include "commands.h"
#include "des_commands.h"
#include "formation.h"
#include "scene_defaults.h"
#include "themes.h"
#include "widget_looks.h"
#include "demo/scene.h"
#include "demo/text_fit.h"
#include "playback_intent.h"
#ifdef QTRA_WAYLAND_PRESENTATION
// The generated C protocol descriptors use the declarations above, and are
// compiled in the same C++ unit as the stage's receipt reader.
#include "presentation-time-code.inc"
#endif
#include "agent/module_handover.h"
#include "scene_toggle.h"

#include <QAction>
#include <QApplication>
#include <QBuffer>
#include <QCache>
#include <QClipboard>
#include <QCursor>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QDockWidget>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QFontMetricsF>
#include <QHash>
#include <QHelpEvent>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHideEvent>
#include <QImageReader>
#include <QIcon>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QKeySequence>
#include <QLabel>
#include <QLineEdit>
#include <QAbstractItemView>
#include <QListWidget>
#include <QMap>
#include <QMainWindow>
#include <QMenuBar>
#include <QMouseEvent>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPainter>
#include <QPainterPath>
#include <QPlainTextEdit>
#include <QPixmap>
#include <QPointer>
#include <QProgressBar>
#include <QProcess>
#include <QPropertyAnimation>
#include <QQueue>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollBar>
#include <QSet>
#include <QSettings>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QStackedWidget>
#include <QStyledItemDelegate>
#include <QStatusBar>
#include <QStyleHints>
#include <QTextBrowser>
#include <QTextCursor>
#include <QTextLayout>
#include <QTextDocumentFragment>
#include <QTimer>
#include <QThread>
#include <QUrl>
#include <QUrlQuery>
#include <QUuid>
#include <QVariantAnimation>
#include <QVBoxLayout>
#include <QScreen>
#include <QWindow>

#include <algorithm>
#include <array>
#include <cmath>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>

namespace {
extern qtra::drawing::Runtime drawing;
using text_fit::rectJson;
constexpr double pi = 3.14159265358979323846;
using scene::arcUnits;
using scene::Ease;
using scene::lapSeconds;
using scene::msPerSecond;
using scene::nsPerMs;
double unit(double x) { return std::clamp(x, 0.0, 1.0); }
// The stage's layout unit: one unit is a pixel on a 1280 x 800 stage, kept
// between smallestUnit and largestUnit pixels. The overlay's measures are in
// it; `margin` is the space between its cards and the pane's edges.
struct StageLayout {
    static constexpr double referenceWidth = 1280, referenceHeight = 800, smallestUnit = .65, largestUnit = 2.0;
    static constexpr double margin = 34;
};
double layoutUnit(double w, double h)
{
    using L = StageLayout;
    return std::clamp(std::min(w / L::referenceWidth, h / L::referenceHeight), L::smallestUnit, L::largestUnit);
}
double number(const QJsonObject& o, const char* key, double fallback)
{
    const double value = o.value(QLatin1String(key)).toDouble(fallback);
    return std::isfinite(value) ? value : fallback;
}
QString text(const QJsonObject& o, const char* key, const QString& fallback = {})
{
    return o.value(QLatin1String(key)).toString(fallback);
}
QColor alpha(QColor c, double opacity) { c.setAlphaF(unit(opacity)); return c; }
QFont stageFont(double pixels, bool bold = false)
{
    QFont result(QStringLiteral("DejaVu Sans"));
    result.setPixelSize(std::max(10, qRound(pixels)));
    result.setWeight(bold ? QFont::DemiBold : QFont::Normal);
    return result;
}
// UiMetrics holds one readable native text scale for the controls and the
// painted metadata; `reference` is the stage's scale on the free pane beside
// the 600-pixel desk on the target laptop.
struct UiMetrics {
    static constexpr int body = 29, secondary = 26, small = 24, icon = 34;
    static constexpr double reference = 1.5;
};
QFont uiFont(double scale, int pixels = UiMetrics::body, bool bold = false)
{
    return stageFont(pixels * scale / UiMetrics::reference, bold);
}
enum class GuestShortcut : std::size_t { Spotify, Playback, Search, Previous, Next, Lyrics, Count };
struct ShortcutSpec { const char* objectName; const char* key; const char* label; const char* alias; };
constexpr std::array<ShortcutSpec, static_cast<std::size_t>(GuestShortcut::Count)> guestShortcuts{{
    // Ctrl+Tab leaves plain Tab to the Magic box's command completion and to
    // ordinary focus movement.
    {"partySpotifyAction", "Ctrl+Tab", "Spotify", ""},
    {"partyPlaybackAction", "Ctrl+P", "Pauza", ""},
    {"partyRequestAction", "Ctrl+K", "Traži", "R"},
    {"partyPreviousAction", "Ctrl+B", "Natrag", ""},
    {"partyNextAction", "Ctrl+N", "Dalje", ""},
    {"partyLyricsAction", "Ctrl+L", "Stihovi", ""}
}};
const ShortcutSpec& shortcutSpec(GuestShortcut kind) { return guestShortcuts[static_cast<std::size_t>(kind)]; }
QString shortcutKey(GuestShortcut kind)
{
    return QKeySequence(QString::fromUtf8(shortcutSpec(kind).key)).toString(QKeySequence::NativeText);
}
// The stage's push buttons: their border, corner and padding in pixels at a
// layout unit. A button's text needs its width plus twice the padding and the
// border (controlFrame).
struct ControlButton {
    static constexpr int border = 1, corner = 6, smallestCorner = 3, padding = 2, smallestPadding = 1;
};
int controlPadding(double scale) { return std::max(ControlButton::smallestPadding, qRound(ControlButton::padding * scale)); }
double controlFrame(double scale) { return 2.0 * (controlPadding(scale) + ControlButton::border); }
QString controlStyle(double scale, int pixels = UiMetrics::body)
{
    using B = ControlButton;
    return QStringLiteral("QPushButton { font:600 %1px 'DejaVu Sans'; color:#ddfff4; background:#1b4a44; border:%4px solid #6bc6ab; border-radius:%2px; padding:%3px; } QPushButton:disabled { color:#aab5c5; background:#263141; border-color:#536174; } QPushButton:hover:enabled { background:#276258; } QPushButton:checked { color:#fff1d9; background:#654a29; border-color:#ffd089; }")
        .arg(uiFont(scale, pixels).pixelSize()).arg(std::max(B::smallestCorner, qRound(B::corner * scale))).arg(controlPadding(scale)).arg(B::border);
}
// The card of the playing song, in layout units (layoutUnit, or the smaller
// unit of an act's place for the card): its place at the pane's top left, its
// largest width, and the places of its cover, words and progress line.
struct SongCard {
    static constexpr double top = 89, height = 105, widthUnits = 690, widthShare = .53;
    static constexpr double coverInset = 10, coverTop = 11, coverSide = 82, coverRadius = 7, noteSize = 37;
    static constexpr double textInset = 106, textRight = 19, stateTop = 12, stateBottom = 64, titleTop = 33, titleBottom = 30,
                            titleSize = 25, artistTop = 71, artistBottom = 6;
    static constexpr double barInset = 17, barBottom = 5, barHeight = 3, barRadius = 1.5;
    static constexpr double coverEdgeAlpha = .35, noteAlpha = .8, barAlpha = .14;
    // width() returns the card's width on a pane `w` wide, and usual() returns
    // its usual place, used while an act does not keep another place for it.
    static double width(double w, double u) { return std::min(w * widthShare, widthUnits * u); }
    static QRectF usual(double w, double u) { return QRectF(StageLayout::margin * u, top * u, width(w, u), height * u); }
};

// The header at the top left, and the shade behind the header and the
// cards: shadeShare of the pane's height, fading out downward.
struct Header {
    static constexpr double titleTop = 22, titleHeight = 28, subtitleTop = 49, subtitleHeight = 21, widthShare = .55, shadeShare = .34;
    static constexpr int shadeAlpha = 235;
};
// The queue strip along the bottom: a card per cardWidth of the pane, at
// most mostCards, `height` high and `bottom` above the pane's bottom, over a
// shade `shade` high that is darkest at the bottom. While the queue is
// empty, the mood line takes its place: the call for requests at the left,
// nextShare of the pane wide, and the mood from moodFrom to the right margin
// (moodShare, the rest of the width).
//
// When the queue changes, as when the next song starts, each card goes to
// its new place by the scene's passage (scene::Fade::pass): in one
// continuous move that dims on its way, its old number crossfading into its
// new one. A card new on the strip comes from the place to its right, fading
// in; a card that left the queue goes towards the place to its left, and one
// pushed past the strip towards the place past its end, fading out.
struct QueueStrip {
    static constexpr int mostCards = 4, shadeMiddleAlpha = 190;
    static constexpr double shade = 110, shadeMiddle = .35, cardWidth = 250, gap = 8, bottom = 70, height = 62, opacity = .92;
    static constexpr double numberLeft = 8, numberWidth = 25, textLeft = 38, textRight = 8;
    static constexpr double titleTop = 5, titleHeight = 28, detailTop = 34, detailHeight = 23;
    static constexpr double moodBottom = 34, moodHeight = 24, nextShare = .68, moodFrom = .71, moodShare = 1 - moodFrom;
    // Returns the number of cards that fit on a pane `w` wide.
    static int fitting(double w, double u) { return std::clamp(int(w / (cardWidth * u)), 1, mostCards); }
    // Returns the box of the card at `place` (0 for the first) while `shown`
    // cards share the strip; for a place before the first or past the last, it
    // returns the box of a card at that place.
    static QRectF box(int place, int shown, double w, double h, double u)
    {
        const double margin = StageLayout::margin * u, space = gap * u, cell = (w - 2 * margin - space * (shown - 1)) / shown;
        return QRectF(margin + place * (cell + space), h - bottom * u, cell, height * u);
    }
};
// The playback button and its status line above the song card's right end, and
// the row of shortcut buttons from beside them to the right margin, no
// narrower than the request card. A shortcut's cell is wide enough for its key
// and label in the buttons' font and frame, plus cellText.
struct PlaybackControls {
    static constexpr double top = 27, height = 43, buttonWidth = 190, statusTop = 70, statusWidth = 240, statusHeight = 19;
    static constexpr double gap = 6, narrowestCell = 76, cellText = 10, rowGap = 14;
};
// A caption's card, centred over the bottom: its words at `pixels` in at most
// `lines` lines, and not smaller than smallestShare of that or smallestPixels,
// padded by padX and padY; at least `narrowest` wide and at most widthShare of
// the pane or `widest`, at most `tallest` high, with its bottom `bottom` above
// the pane's. Robots keep robotClearance above the tallest caption
// (graphicsBottom).
struct Caption {
    static constexpr int lines = 3;
    static constexpr double pixels = 24, smallestShare = .6, smallestPixels = 12;
    static constexpr double widthShare = .79, widest = 1000, narrowest = 360, tallest = 128, padX = 27, padY = 18, bottom = 134;
    static constexpr double opacity = .93, robotClearance = 14;
};
// The countdown's dial: a square at most `side` high, and at most widthShare
// and heightShare of the pane, centred across and at centreY down, in an area
// `aspect` times as wide. Its ring's radius is radiusShare of the area's
// height, on a backing `backing` times as large. The digits swell on each
// second by beatGrowth, and beatSharpness makes each swell short. At zero the
// finale's card grows from finaleFrom of its size, for
// PartyStage::finaleSeconds and finalePopSeconds. The finale's sizes are
// shares of the ring's radius.
struct Countdown {
    static constexpr double side = 560, widthShare = .8, heightShare = .7, centreY = .47, aspect = 1.5;
    static constexpr double radiusShare = .40, backing = 1.08, ring = .07, ringInk = .25;
    static constexpr double digits = 1.05, beatGrowth = .18, beatSharpness = 6, digitsBox = .95, smallestDigits = .3;
    static constexpr int backingAlpha = 205, finaleAlpha = 215, finaleLines = 2;
    static constexpr double finaleFrom = .7, finaleCorner = .2;
    // A countdown's length when the command does not give one, and its longest
    // length, in seconds.
    static constexpr int defaultSeconds = 10, longestSeconds = 60;
    static constexpr double finalePad = .14, finaleWords = .62, finaleHalf = .55, finaleSmallest = 12;
};
// The lyrics card under the header's cards (contentTop), between the margins:
// at most `tallest` high, and ending aboveRobots above the robots' lowest
// place. A card less than `lowest` high or `narrowest` wide is not shown.
// Measures across are in the layout unit, and measures down in the card's own
// unit, its height over `tallest`. The title takes titleShare of the title
// row, and the state takes stateShare, starting at stateFrom.
struct LyricsCard {
    static constexpr double tallest = 390, aboveRobots = 310, lowest = 230, narrowest = 240, contentTop = 292, opacity = .95;
    static constexpr double inset = 28, titleInset = 24, titleTop = 18, titleBottom = 330, titleShare = .68, stateFrom = .70, stateShare = 1 - stateFrom;
    static constexpr double lineTop = 92, lineBottom = 124, nextTop = 308, nextHeight = 62, sourceNextHeight = 45;
    static constexpr double ruleTop = 282, nextLabelTop = 286, nextLabelHeight = 19, attributionBottom = 30, attributionHeight = 24;
    static constexpr double untimedTop = 78, untimedBottom = 42, untimedPixels = 38;
    static constexpr int reasonLines = 3, lineLines = 4, nextLines = 2;
    static constexpr double reasonPixels = 32, reasonSmallest = 14, linePixels = 58, nextPixels = 30;
    // Both cards' current and next lines shrink down to their smallest sizes,
    // in layout units and in pixels, and not further, and keep `gap` between
    // wrapped lines; the synced card's sung line keeps noteGap instead, to
    // leave room for the note that bounces over the syllable sung.
    static constexpr double lineSmallest = 16, nextSmallest = 13, nextSmallestPixels = 14, gap = 4, noteGap = 30;
    static int lineFloor(double u) { return std::max(int(lineSmallest), qRound(lineSmallest * u)); }
    static int nextFloor(double u) { return std::max(int(nextSmallestPixels), qRound(nextSmallest * u)); }
    // The note over the syllable sung: its bounce, its lift above the line
    // and its box.
    static constexpr double noteBounce = 16, noteLift = 7, notePixels = 32, noteWidth = 50, noteHeight = 40;
};
// The book's photograph over the queue strip, at most widthShare of the pane
// wide, on its caption band; the band's bottom is `bottom` above the pane's
// bottom. The band holds the title and the source with its paddings, keeps
// sideMargin from the pane's sides, and is at least as wide as the photo.
struct BookPhoto {
    static constexpr double widthShare = .75, bottom = 80, imageGap = 6, padTop = 12, lineGap = 3, padBottom = 10, padX = 18, sideMargin = 16, opacity = .95;
};
// The request card at the top right, level with the song card. Its width is
// the width beside the song card less the margins at both edges and between
// the two cards, kept from narrowest to widest. A card at least wideFrom wide
// shows the QR code at its right, with the heading, the body text, the
// shortcut and the guest page's address beside it; a narrower one shows the
// heading, the QR code under it and the shortcut, centred. `inset` is a wide
// card's text inset, and narrowInset a narrow card's.
struct RequestCard {
    static constexpr double narrowest = 120, widest = 400, height = 180, wideFrom = 300;
    static constexpr double inset = 16, narrowInset = 8, headingTop = 12, headingHeight = 27;
    static constexpr double wideQr = 152, narrowQr = 116, qrSpare = 28, qrRight = 14, qrGap = 18, wideQrTop = 14, narrowQrTop = 42;
    static constexpr double qrQuietZone = 4, qrCorner = 12, notePixels = 28, placeholderEdge = .45;
    static constexpr double bodyTop = 49, bodyHeight = 61, shortcutTop = 123, narrowShortcutTop = 158, shortcutHeight = 24;
    static constexpr double urlTop = 151, urlHeight = 22;
};
double requestCardWidth(double width, double u)
{
    using R = RequestCard;
    const double beside = width - SongCard::width(width, u) - 3 * StageLayout::margin * u;
    return std::min(R::widest * u, std::max(R::narrowest * u, beside));
}
// A song's cover: its address is at most longestUrl characters, its file at
// most largestBytes, and its image at most largestSide pixels on a side. A
// download is abandoned after downloadMs, and a failed one is tried again
// after retryMs. The stage's song card decodes a cover at cardSide pixels, and
// the cache keeps the covers of the songs ahead together with the playing
// song's and the previous song's (besidesAhead); the desk's search results
// decode covers at resultSide.
struct Cover {
    static constexpr int longestUrl = 2048, largestSide = 4096, downloadMs = 8000, retryMs = 30000, cardSide = 320, resultSide = 144;
    // The number of covers kept besides the songs ahead: the playing song's
    // and the previous song's.
    static constexpr int besidesAhead = 2;
    static constexpr qsizetype largestBytes = 2 * 1024 * 1024;
    static QString tooLarge() { return QStringLiteral("Cover exceeds %1 MiB").arg(largestBytes / (1024 * 1024)); }
};
// replyBody reads what `reply` has, at most `limit` bytes when a limit is
// given. readBounded appends what `reply` has to `bytes`, reading at most one
// byte past `limit`, and returns true once `bytes` holds more than `limit`
// bytes. dropReply cuts the owner's handlers from a reply and aborts it. Every
// read of a network reply and every release of a reply goes through these
// three. A reply aborted by its transfer timeout, by an overflow or by its
// owner is closed, and Qt reports a read of a closed reply as a fault on the
// host's output ("QIODevice::read: device not open"). Here such a reply reads
// as empty, and its handler acts on its error. An owner that lets a reply go
// cuts its handlers first (dropReply), so the handlers do not run for a
// dropped reply. booth/tests/test_reply_reads.py checks that this file reads
// and drops replies only through these functions.
QByteArray replyBody(QNetworkReply* reply, qsizetype limit = -1)
{
    if (!reply || !reply->isOpen()) return {};
    return limit < 0 ? reply->readAll() : reply->read(std::max<qsizetype>(0, limit));
}
bool readBounded(QNetworkReply* reply, QByteArray& bytes, qsizetype limit)
{
    bytes += replyBody(reply, limit + 1 - bytes.size());
    return bytes.size() > limit;
}
void dropReply(QNetworkReply* reply, QObject* owner)
{
    if (!reply) return;
    QObject::disconnect(reply, nullptr, owner, nullptr);
    reply->abort(); reply->deleteLater();
}
// A widget's content and the stacking of widgets change only through these
// helpers (booth/stage/widget_looks.h).
using booth::Look;
using booth::showLook;
using booth::raiseInOrder;
using booth::FrameCarets;
using booth::opacityShare;
using booth::showOpacity;
QString coverUrl(const QJsonObject& track)
{
    QString wanted = text(track, "artUrl");
    if (wanted.isEmpty()) wanted = text(track, "image");
    if (wanted.isEmpty()) wanted = text(track.value(QStringLiteral("image")).toObject(), "url");
    const QUrl url(wanted, QUrl::StrictMode);
    return url.isValid() && !url.host().isEmpty() && url.userInfo().isEmpty() && wanted.size() <= Cover::longestUrl
        && (url.scheme() == QStringLiteral("http") || url.scheme() == QStringLiteral("https")) ? wanted : QString();
}
QImage decodeCover(QByteArray& bytes, int side, QString& error)
{
    if (bytes.size() > Cover::largestBytes) { error = Cover::tooLarge(); return {}; }
    QBuffer buffer(&bytes); buffer.open(QIODevice::ReadOnly); QImageReader reader(&buffer);
    const QSize size = reader.size(); const QByteArray format = reader.format().toLower();
    if (!size.isValid() || size.width() > Cover::largestSide || size.height() > Cover::largestSide
        || (format != "jpeg" && format != "png" && format != "webp")) {
        error = QStringLiteral("Unsupported cover size or format"); return {};
    }
    reader.setScaledSize(size.scaled(side, side, Qt::KeepAspectRatio)); reader.setAutoTransform(true);
    QImage image = reader.read(); if (image.isNull()) error = reader.errorString();
    return image;
}
// The DJ window's cursors, drawn on an image `side` pixels square: a dark
// outline under a light stroke or fill. Each shape's path is its outline in
// that image. A cursor's hot spot is the image's centre, except for the hand
// and the arrow, where it is their tip (handTip, arrowTip).
struct CursorDrawing {
    static constexpr int side = 48, centre = side / 2;
    static constexpr double outline = 7, stroke = 3, filledOutline = 3, hands = 4;
    static constexpr QPoint handTip{18, 5}, arrowTip{7, 4};
    static QColor dark() { return QColor("#07111e"); }
    static QColor light() { return QColor("#f1fbff"); }
};
QCursor djCursor(Qt::CursorShape shape = Qt::ArrowCursor)
{
    using C = CursorDrawing;
    QPixmap image(C::side, C::side); image.fill(Qt::transparent);
    QPainter p(&image); p.setRenderHint(QPainter::Antialiasing);
    if (shape == Qt::IBeamCursor) {
        QPainterPath beam; beam.moveTo(24, 5); beam.lineTo(24, 43);
        beam.moveTo(16, 5); beam.lineTo(32, 5); beam.moveTo(16, 43); beam.lineTo(32, 43);
        p.setPen(QPen(C::dark(), C::outline, Qt::SolidLine, Qt::RoundCap)); p.drawPath(beam);
        p.setPen(QPen(C::light(), C::stroke, Qt::SolidLine, Qt::RoundCap)); p.drawPath(beam);
        p.end(); return QCursor(image, C::centre, C::centre);
    }

    if (shape == Qt::PointingHandCursor || shape == Qt::OpenHandCursor || shape == Qt::ClosedHandCursor) {
        QPainterPath hand;
        hand.moveTo(14, 26); hand.lineTo(14, 7); hand.cubicTo(14, 1, 22, 1, 22, 7);
        hand.lineTo(22, 20); hand.cubicTo(25, 15, 29, 17, 29, 22);
        hand.cubicTo(33, 17, 37, 20, 37, 24); hand.cubicTo(42, 21, 44, 25, 42, 33);
        hand.lineTo(38, 44); hand.lineTo(20, 44); hand.lineTo(7, 29);
        hand.cubicTo(4, 24, 8, 21, 12, 25); hand.closeSubpath();
        p.setPen(QPen(C::dark(), C::filledOutline, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.setBrush(C::light()); p.drawPath(hand); p.end(); return QCursor(image, C::handTip.x(), C::handTip.y());
    }
    if (shape == Qt::SizeHorCursor || shape == Qt::SplitHCursor || shape == Qt::SizeVerCursor || shape == Qt::SplitVCursor
        || shape == Qt::SizeFDiagCursor || shape == Qt::SizeBDiagCursor || shape == Qt::SizeAllCursor
        || shape == Qt::CrossCursor) {
        p.translate(C::centre, C::centre);
        if (shape == Qt::SizeVerCursor || shape == Qt::SplitVCursor) p.rotate(90);
        if (shape == Qt::SizeFDiagCursor) p.rotate(45);
        if (shape == Qt::SizeBDiagCursor) p.rotate(-45);
        QPainterPath arrows;
        const auto axis = [&arrows](bool vertical, bool tips) {
            const auto point = [vertical](double x, double y) { return vertical ? QPointF(y, x) : QPointF(x, y); };
            arrows.moveTo(point(-18, 0)); arrows.lineTo(point(18, 0));
            if (tips) for (int sign : {-1, 1}) {
                arrows.moveTo(point(sign * 11, -7)); arrows.lineTo(point(sign * 18, 0)); arrows.lineTo(point(sign * 11, 7));
            }
        };
        axis(false, shape != Qt::CrossCursor);
        if (shape == Qt::SizeAllCursor || shape == Qt::CrossCursor) axis(true, shape != Qt::CrossCursor);
        p.setPen(QPen(C::dark(), C::outline, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin)); p.drawPath(arrows);
        p.setPen(QPen(C::light(), C::stroke, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin)); p.drawPath(arrows);
        p.end(); return QCursor(image, C::centre, C::centre);
    }
    if (shape == Qt::ForbiddenCursor || shape == Qt::WaitCursor || shape == Qt::BusyCursor) {
        const QRectF ring(7, 7, 34, 34);
        p.setPen(QPen(C::dark(), C::outline)); p.setBrush(Qt::NoBrush); p.drawEllipse(ring);
        p.setPen(QPen(C::light(), C::stroke)); p.drawEllipse(ring);
        p.setPen(QPen(C::light(), C::hands, Qt::SolidLine, Qt::RoundCap));
        if (shape == Qt::ForbiddenCursor) p.drawLine(QPointF(12, 12), QPointF(36, 36));
        else { p.drawLine(QPointF(24, 24), QPointF(24, 12)); p.drawLine(QPointF(24, 24), QPointF(33, 28)); }
        p.end(); return QCursor(image, C::centre, C::centre);
    }
    QPainterPath arrow; arrow.moveTo(7, 4); arrow.lineTo(7, 36); arrow.lineTo(16, 28);
    arrow.lineTo(23, 44); arrow.lineTo(30, 40); arrow.lineTo(23, 25); arrow.lineTo(37, 25); arrow.closeSubpath();
    p.setPen(QPen(C::dark(), C::filledOutline, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin)); p.setBrush(C::light()); p.drawPath(arrow);
    p.end(); return QCursor(image, C::arrowTip.x(), C::arrowTip.y());
}
// DjCursorScope owns the cursors of the DJ window, of its children, including
// those created later, and of the pop-up surfaces owned by the window. It does
// not change the application's cursor or the desktop's. The window's tooltips
// are its own children (StageToolTip), so the scope covers them as children
// and does not handle a separate surface for them.
class DjCursorScope final : public QObject {
public:
    explicit DjCursorScope(QWidget* root, QObject* parent) : QObject(parent), root_(root)
    {
        setObjectName(QStringLiteral("partyCursorScope"));
        qApp->installEventFilter(this); refresh();
    }
    ~DjCursorScope() override
    {
        qApp->removeEventFilter(this); changing_ = true;
        for (const auto& saved : widgets_) restore(saved);
        for (const auto& saved : surfaces_) if (saved.window) saved.window->setCursor(saved.cursor);
    }
protected:
    bool eventFilter(QObject* object, QEvent* event) override
    {
        if (changing_ || !root_) return false;
        auto* widget = qobject_cast<QWidget*>(object);
        if (!widget) return false;
        if (event->type() == QEvent::ParentAboutToChange) {
            restoreSubtree(widget); schedule(); return false;
        }
        if (event->type() == QEvent::ParentChange) prune();
        if (!belongs(widget)) return false;
        if (event->type() == QEvent::CursorChange) manage(widget, true);
        switch (event->type()) {
        case QEvent::CursorChange: case QEvent::Enter: case QEvent::Leave:
        case QEvent::MouseMove: case QEvent::MouseButtonPress: case QEvent::MouseButtonRelease:
        case QEvent::EnabledChange: case QEvent::StyleChange:
        case QEvent::Show: case QEvent::Hide: case QEvent::WinIdChange:
        case QEvent::ParentChange:
            schedule(); break;
        default: break;
        }
        return false;
    }
private:
    struct WidgetCursor {
        QPointer<QWidget> widget; QCursor cursor, applied; bool explicitCursor;
    };
    struct SurfaceCursor {
        QPointer<QWindow> window; QPointer<QWidget> widget; QCursor cursor;
    };
    static bool sameBitmap(const QCursor& a, const QCursor& b)
    {
        return a.shape() == Qt::BitmapCursor && b.shape() == Qt::BitmapCursor
            && a.pixmap().cacheKey() == b.pixmap().cacheKey() && a.hotSpot() == b.hotSpot();
    }
    bool attached(QWidget* widget) const
    {
        if (!root_ || !widget) return false;
        if (widget == root_ || root_->isAncestorOf(widget)) return true;
        for (auto* parent = widget->window()->parentWidget(); parent; parent = parent->parentWidget())
            if (parent == root_ || root_->isAncestorOf(parent)) return true;
        if (widget->window()->windowType() != Qt::Popup) return false;
        const auto* main = root_->windowHandle();
        for (auto* surface = widget->window()->windowHandle(); surface; surface = surface->transientParent())
            if (main && surface == main) return true;
        return false;
    }
    bool belongs(QWidget* widget) const { return widget && attached(widget); }
    // QTextBrowser chooses its viewport's cursor by comparing the current
    // cursor's shape with PointingHandCursor. This scope's bitmaps do not
    // match, because their shape is Qt::BitmapCursor, so the browser saves the
    // enlarged hand as its cursor away from links, and the hand stays
    // everywhere once a link was hovered. For a browser viewport, the scope
    // therefore takes the role from what is under the pointer: the hand over a
    // link whose scheme appears in the browser's partyClickableLinkSchemes
    // property (over every link when the property is not set), elsewhere the
    // text cursor when the browser lets the mouse select its text, and the
    // arrow otherwise.
    static QTextBrowser* browserOf(QWidget* widget)
    {
        auto* browser = widget ? qobject_cast<QTextBrowser*>(widget->parentWidget()) : nullptr;
        return browser && browser->viewport() == widget ? browser : nullptr;
    }
    static Qt::CursorShape browserRole(QTextBrowser* browser)
    {
        QWidget* viewport = browser->viewport();
        const QPoint at = viewport->mapFromGlobal(QCursor::pos());
        if (viewport->rect().contains(at)) {
            const QString anchor = browser->anchorAt(at);
            if (!anchor.isEmpty()) {
                const QVariant clickable = browser->property("partyClickableLinkSchemes");
                if (!clickable.isValid() || clickable.toStringList().contains(QUrl(anchor).scheme())) return Qt::PointingHandCursor;
            }
        }
        return browser->textInteractionFlags() & Qt::TextSelectableByMouse ? Qt::IBeamCursor : Qt::ArrowCursor;
    }
    QCursor unscopedCursor(QWidget* widget) const
    {
        for (auto* current = widget; current; current = current->parentWidget()) {
            const auto found = widgets_.constFind(current);
            if (found != widgets_.cend()) {
                if (found->explicitCursor) return found->cursor;
            } else if (current->testAttribute(Qt::WA_SetCursor)) return current->cursor();
        }
        return QCursor(Qt::ArrowCursor);
    }
    void rememberSurface(QWidget* widget)
    {
        auto* surface = widget ? widget->windowHandle() : nullptr;
        if (!surface || surfaces_.contains(surface)) return;
        QCursor original = surface->cursor();
        for (const auto& installed : widgets_) if (sameBitmap(original, installed.applied)) {
            original = unscopedCursor(widget); break;
        }
        surfaces_.insert(surface, {surface, widget, original});
        connect(surface, &QObject::destroyed, this, [this, surface] { surfaces_.remove(surface); });
    }
    void manage(QWidget* widget, bool changedByQt = false)
    {
        if (!widget || !belongs(widget)) return;
        rememberSurface(widget);
        QTextBrowser* browser = browserOf(widget);
        const QCursor current = browser ? QCursor(browserRole(browser)) : widget->cursor();
        const auto existing = widgets_.find(widget);
        if (existing != widgets_.end() && sameBitmap(current, existing->applied)) return;
        // A browser viewport keeps its cursor while its role is unchanged and
        // it still shows the bitmap applied by this scope for that role.
        if (browser && existing != widgets_.end() && existing->cursor.shape() == current.shape()
            && sameBitmap(widget->cursor(), existing->applied)) return;
        // An inherited bitmap belongs to the widget's ancestor: it must not be
        // made explicit, and the scope's own cursor must not be saved as this
        // child's previous value.
        if (!widget->testAttribute(Qt::WA_SetCursor)) {
            for (const auto& installed : widgets_) if (sameBitmap(current, installed.applied)) return;
        }
        if (changedByQt) if (auto* surface = widget->windowHandle()) {
            if (auto saved = surfaces_.find(surface); saved != surfaces_.end()) saved->cursor = current;
        }
        if (current.shape() == Qt::BlankCursor) {
            if (existing != widgets_.end()) { existing->cursor = current; existing->applied = current; }
            return;
        }
        QCursor large;
        if (current.shape() == Qt::BitmapCursor) {
            const QPixmap original = current.pixmap();
            if (original.isNull()) return;
            const QPixmap image = original.scaled(48, 48, Qt::KeepAspectRatio, Qt::SmoothTransformation);
            const QPoint hot(qRound(current.hotSpot().x() * double(image.width()) / original.width()),
                             qRound(current.hotSpot().y() * double(image.height()) / original.height()));
            large = QCursor(image, hot.x(), hot.y());
        } else large = djCursor(current.shape());
        if (existing == widgets_.end()) {
            widgets_.insert(widget, {widget, current, large, widget->testAttribute(Qt::WA_SetCursor)});
            connect(widget, &QObject::destroyed, this, [this, widget] { widgets_.remove(widget); });
        } else {
            existing->cursor = current; existing->applied = large;
            existing->explicitCursor = widget->testAttribute(Qt::WA_SetCursor);
        }
        changing_ = true; widget->setCursor(large); changing_ = false;
    }
    static void restore(const WidgetCursor& saved)
    {
        if (!saved.widget) return;
        if (saved.explicitCursor) saved.widget->setCursor(saved.cursor); else saved.widget->unsetCursor();
    }
    void restoreSubtree(QWidget* root)
    {
        changing_ = true;
        for (auto it = widgets_.begin(); it != widgets_.end();) {
            if (it->widget && (it->widget == root || root->isAncestorOf(it->widget))) { restore(*it); it = widgets_.erase(it); }
            else ++it;
        }
        for (auto it = surfaces_.begin(); it != surfaces_.end();) {
            if (it->widget && (it->widget == root || root->isAncestorOf(it->widget))) {
                if (it->window) it->window->setCursor(it->cursor);
                it = surfaces_.erase(it);
            } else ++it;
        }
        changing_ = false; prune();
    }
    void prune()
    {
        changing_ = true;
        for (auto it = widgets_.begin(); it != widgets_.end();) {
            if (!it->widget || !belongs(it->widget)) { restore(*it); it = widgets_.erase(it); } else ++it;
        }
        for (auto it = surfaces_.begin(); it != surfaces_.end();) {
            if (!it->widget || !belongs(it->widget)) {
                if (it->window) it->window->setCursor(it->cursor);
                it = surfaces_.erase(it);
            } else ++it;
        }
        changing_ = false;
    }
    void schedule()
    {
        if (queued_) return;
        queued_ = true;
        QTimer::singleShot(0, this, [this] { queued_ = false; refresh(); });
    }
    void refresh()
    {
        if (!root_) return;
        prune(); rememberSurface(root_);
        for (auto* top : QApplication::topLevelWidgets()) if (belongs(top)) rememberSurface(top);
        manage(root_);
        for (auto* child : root_->findChildren<QWidget*>()) manage(child);
        for (auto* top : QApplication::topLevelWidgets()) if (belongs(top)) {
            manage(top);
            for (auto* child : top->findChildren<QWidget*>()) manage(child);
        }
        const QPoint position = QCursor::pos();
        QWidget* hovered = QApplication::widgetAt(position);
        for (auto* top : QApplication::topLevelWidgets())
            if (belongs(top) && top->isVisible() && top->windowType() == Qt::Popup
                && top->rect().contains(top->mapFromGlobal(position)))
                hovered = top->childAt(top->mapFromGlobal(position)) ? top->childAt(top->mapFromGlobal(position)) : top;
        if (!belongs(hovered)) return;
        manage(hovered);
        QWidget* nativeOwner = hovered->windowHandle() ? hovered : hovered->nativeParentWidget();
        if (nativeOwner && nativeOwner->windowHandle()) {
            rememberSurface(nativeOwner);
            // Qt may change a native cursor after dispatch without changing the
            // QWidget cache. Reapply the actual hovered role after that event.
            const QCursor cursor = hovered->cursor();
            changing_ = true;
            if (cursor.shape() == Qt::BitmapCursor)
                nativeOwner->windowHandle()->setCursor(QCursor(cursor.pixmap(), cursor.hotSpot().x(), cursor.hotSpot().y()));
            else nativeOwner->windowHandle()->setCursor(cursor);
            changing_ = false;
        }
    }
    QPointer<QWidget> root_;
    QHash<QWidget*, WidgetCursor> widgets_;
    QHash<QWindow*, SurfaceCursor> surfaces_;
    bool changing_ = false, queued_ = false;
};

// A card on the stage: its edge at 30% of the stroke colour, its fill dark at
// `opacity`, its corners rounded.
struct Panel {
    static constexpr double edge = .30, corner = 16, opacity = .84;
    static QColor fill(double opacity) { return QColor(11, 15, 29, qRound(255 * opacity)); }
};
// Only PartyStage::drawPanel calls this, so every panel drawn by the stage is
// also published (panelRegions).
void panelShape(QPainter& p, const QRectF& r, const QColor& stroke, double opacity)
{
    p.setPen(QPen(alpha(stroke, Panel::edge), 1));
    p.setBrush(Panel::fill(opacity));
    p.drawRoundedRect(r, Panel::corner, Panel::corner);
}
void line(QPainter& p, QPointF a, QPointF b, QColor c, double width = 2)
{
    p.setPen(QPen(c, width, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.drawLine(a, b);
}
// A record: a dark disc with `grooves` rings from grooveFrom of its radius,
// grooveStep apart, its label in the given colour, the spindle hole and a
// shine; all but the hole in shares of the radius.
struct Record {
    static constexpr int grooves = 3;
    static constexpr double grooveFrom = .43, grooveStep = .13, grooveWidth = .8, label = .32, hole = 2.2, shineWidth = 2;
    static constexpr QPointF shineFrom{.4, -.3}, shineTo{.74, -.48};
    static QColor edge() { return QColor("#46536c"); }
    static QColor vinyl() { return QColor("#101522"); }
    static QColor groove() { return QColor(96, 114, 141, 90); }
    static QColor holeInk() { return QColor("#141a2a"); }
    static QColor shine() { return QColor(220, 237, 255, 110); }
};
void disc(QPainter& p, QPointF at, double radius, QColor colour, double turn)
{
    using R = Record;
    p.save();
    p.translate(at); p.rotate(turn);
    p.setPen(QPen(R::edge(), 1));
    p.setBrush(R::vinyl()); p.drawEllipse(QPointF(), radius, radius);
    p.setBrush(Qt::NoBrush);
    for (int i = 1; i <= R::grooves; ++i) {
        p.setPen(QPen(R::groove(), R::grooveWidth));
        p.drawEllipse(QPointF(), radius * (R::grooveFrom + i * R::grooveStep), radius * (R::grooveFrom + i * R::grooveStep));
    }
    p.setPen(Qt::NoPen); p.setBrush(colour);
    p.drawEllipse(QPointF(), radius * R::label, radius * R::label);
    p.setBrush(R::holeInk()); p.drawEllipse(QPointF(), R::hole, R::hole);
    line(p, QPointF(radius * R::shineFrom.x(), radius * R::shineFrom.y()), QPointF(radius * R::shineTo.x(), radius * R::shineTo.y()),
         R::shine(), R::shineWidth);
    p.restore();
}

// Lab jokes for automatic asides and /vic.
const QStringList& partyAsides()
{
    static const QStringList asides{
        QStringLiteral("Did you mean LYRICS? Večeras da."),
        QStringLiteral("Tri desetljeća robotike. I još uvijek ručno biramo pjesme."),
        QStringLiteral("DJ ima neuronsku mrežu. Publika ima pravo veta."),
        QStringLiteral("Ovaj drop prošao je recenziju. Recenzent 2 traži još basa."),
        QStringLiteral("Navines je došao po paletu. Dobio je playlistu."),
        QStringLiteral("MORUS nosi teret. Večeras je to refren."),
        QStringLiteral("Ako plešeš dovoljno nasumično, to je istraživanje."),
        QStringLiteral("Pozicioniranje bez GPS-a: slijedi glasnu osobu."),
        QStringLiteral("EagleRed drži visinu. Netko neka drži ritam."),
        QStringLiteral("Senzori tvrde da je sve pod kontrolom. Senzori su na godišnjem."),
        QStringLiteral("Ovo je jedini eksperiment u kojem je drift poželjan."),
        QStringLiteral("Ne, MOJE lijevo."),
        QStringLiteral("Biti ili ne biti... u redu za pjesmu. NAO zna taj monolog."),
        QStringLiteral("NAO je već pjevao Azru. Ovo mu je samo povratni koncert."),
        QStringLiteral("Hexapod-FP traži alku. DJ mu je dao još jedan krug.")};
    return asides;
}
const QStringList& commandJokes()
{
    static const QStringList jokes{
        QStringLiteral("Robot ulazi u bar. Barmen pita: što će biti? Robot kaže: ovisi o senzorima."),
        QStringLiteral("Kalmanov filtar večeras procjenjuje samo jedno stanje: plesno."),
        QStringLiteral("Naš SLAM algoritam mapirao je plesni podij. Šank je i dalje nepoznato područje."),
        QStringLiteral("PID regulator za ples: proporcionalno ritmu, integralno uz refren, derivacija na dropu."),
        QStringLiteral("Dron je dobio dozvolu za let. Za ples još čeka papire."),
        QStringLiteral("Ovaj DJ ima nula stupnjeva slobode. Publika ima šest."),
        QStringLiteral("Lokalizacija uspješna: svi smo u laboratoriju, nitko ne zna zašto.")};
    return jokes;
}

// The fleet: robots 0 to fleetSize - 1. Each has its name; its own colour,
// used for its body here and for its track and dock wherever the controller's
// model is drawn; whether it flies; its mark in an act's formation, as an
// index into the flyers' or the walkers' marks, or -1 when it does not have a
// mark (MORUS only delivers); whether it carries on a fork; its scale on its
// mark and on the delivery lane; the half span of its rotor arms if it flies;
// and the distance of its resting row from FleetRest::row while the act does
// not have marks.
struct FleetRobot {
    const char* name;
    const char* tint;
    bool flies;
    int mark;
    bool forklift;
    double markScale, deliveryScale, rotorSpan, restShift;
};
constexpr std::array<FleetRobot, 4> fleetRobots{{
    {"EagleRed", "#d9534f", true, 0, false, 1.05, 1.45, 31, -.07},
    {"VIV", "#f17c75", false, 0, false, 1.15, 1.45, 0, .03},
    {"Navines", "#729bef", false, 1, true, 1.15, 1.45, 0, .03},
    {"MORUS", "#ffbd70", true, -1, false, 1.15, 3.3, 43, .03},
}};
constexpr int fleetSize = int(fleetRobots.size());
// Returns a robot's facts by its kind. A kind outside the fleet gives the last
// robot, so the status shows MORUS before the first delivery.
const FleetRobot& fleetRobot(int kind) { return fleetRobots[std::size_t(kind >= 0 && kind < fleetSize ? kind : fleetSize - 1)]; }
QString robotName(int kind) { return QString::fromLatin1(fleetRobot(kind).name); }
QStringList fleetNames()
{
    QStringList names;
    for (int kind = 0; kind < fleetSize; ++kind) names << robotName(kind);
    return names;
}
// A robot's elements in the controller: the resource that is the robot, and
// its delivery's jobs "arrive", "tell" and "leave".
QString robotResource(int kind) { return QStringLiteral("robot.") + robotName(kind); }
QString deliveryJob(const char* step, int kind) { return QLatin1String(step) + QLatin1Char('.') + robotName(kind); }
bool robotFlies(int kind) { return fleetRobot(kind).flies; }
bool robotHasMark(int kind) { return fleetRobot(kind).mark >= 0; }
QColor robotTint(int kind) { return QColor(fleetRobot(kind).tint); }

// A robot's drawing, in its own units: x to the right, y down from its body's
// reference point. A flyer bobs and tilts, its four rotors spin at the ends of
// its arms, and a carried record hangs on two ropes and swings. A walker rolls
// on three wheels, bobs with the beat and waves a two-link arm; the forklift
// carries a record on its fork, and the others carry it on their roof. Every
// robot blinks.
struct RobotDrawing {
    static QColor ink() { return QColor("#0a1728"); }
    static QColor steel() { return QColor("#647b95"); }
    static QColor light() { return QColor("#e6f4ff"); }
    static QColor motor() { return QColor("#33485f"); }
    static QColor cab() { return QColor("#9babb6"); }
    static QColor eye() { return QColor("#9af6ff"); }
    static QColor record() { return QColor("#ff843b"); }
    static constexpr double outline = 1.3, boxCorner = 4;
    // A flyer's bob and tilt; its arms, motors and rotors.
    static constexpr double bobSpeed = 2.4, bob = 2.5, tiltSpeed = .9, tilt = 3, tiltPerFacing = 3;
    static constexpr double armDepth = 11, armWidth = 6, armCore = 3, armCoreLift = 1, motorWidth = 5, motorHeight = 3;
    static constexpr double rotorRing = .7, rotorRingWidth = 2, rotor = 12, rotorFlicker = 3, rotorSpin = 42, rotorHeight = 2.2, rotorLift = 3;
    static constexpr QRectF flyerBody{-14, -15, 28, 29}, flyerVisor{-10, -10, 20, 12};
    static constexpr double flyerBodyCorner = 9, legWidth = 2;
    static constexpr QPointF legHip{8, 9}, legKnee{15, 24}, legFoot{23, 24};
    // A record carried by a flyer: its ropes, its swing and its hanging point.
    static constexpr double swingSpeed = 2.1, swing = 7, ropeX = 7, ropeTop = 14, ropeBottom = 43, ropeWidth = 1.3;
    static constexpr double hangingRecord = 15, carriedRecord = 16, recordSpin = 30;
    static constexpr QPointF hanging{0, 54}, onFork{47, -12}, onRoof{0, -39};
    // A walker's beat bob, wheels, base, cab and window.
    static constexpr double beatBob = 2.0, wheelY = 15, wheelRadius = 8, wheelSpacing = 20, spoke = 5, rollPerTurn = 7, wheelEdge = 1.5;
    static constexpr QRectF walkerBase{-28, -7, 55, 22}, walkerCab{-18, -23, 36, 19}, walkerWindow{-11, -18, 23, 11};
    static constexpr double baseCorner = 5, windowCorner = 3;
    // The forklift's mast and fork; another walker's antenna.
    static constexpr double mastLeft = 24, mastRight = 32, mastTop = -35, mastBottom = 18, forkY = 4, forkFrom = 27, forkTo = 51, mastWidth = 3;
    static constexpr double antennaX = -21, antennaFrom = -22, antennaTo = -36, antennaWidth = 2, antennaTipWidth = 4, antennaTipHeight = 2;
    // The waving arm: its joints, the elbow's sway and the hand's lift on the beat.
    static constexpr QPointF shoulder{-22, -4}, elbow{-37, -7}, hand{-39, -26};
    static constexpr double elbowSway = 3, elbowSpeed = 3, handLift = 15, upperArm = 3, forearm = 2;
    // The eyes: their place, how far they look with the facing, and the blink.
    static constexpr double eyeX = 4, eyeLook = 1.1, flyerEyeY = -5, walkerEyeY = -13, eyeWidth = 2;
    static constexpr double blinkPeriod = 5.7, blinkPhase = 1.3, blinkLength = .13, closedEye = .6, openEye = 2.4;
    // The height of the body's reference point above the floor: the distance
    // down to the bottom of a walker's wheels.
    static constexpr double groundClearance = wheelY + wheelRadius;
    // The place of a carried record on a robot at rest.
    static QPointF cargo(int kind)
    {
        const FleetRobot& robot = fleetRobot(kind);
        return robot.flies ? hanging : robot.forklift ? onFork : onRoof;
    }
};

// Vehicle coordinates are independent of the view. The name tag is a separate
// scene item (see fleetTag), so it keeps its readable screen size and depth.
void robot(QPainter& p, int kind, QPointF at, double scale, double time,
           double travelled, double direction, double pulse, bool carrying)
{
    using D = RobotDrawing;
    const FleetRobot& facts = fleetRobot(kind);
    const bool air = facts.flies;
    const QColor ink = D::ink(), steel = D::steel(), light = D::light();
    const QColor colour = robotTint(kind);
    p.save(); p.translate(at); p.scale(scale, scale);
    const double bob = air ? std::sin(time * D::bobSpeed + kind) * D::bob : -pulse * D::beatBob;
    p.translate(0, bob);
    if (air) p.rotate(std::sin(time * D::tiltSpeed + kind) * D::tilt + direction * D::tiltPerFacing);
    const auto box = [&](QRectF r, QColor fill, double radius = D::boxCorner) {
        p.setPen(QPen(ink, D::outline)); p.setBrush(fill); p.drawRoundedRect(r, radius, radius);
    };
    const auto mirrored = [](QPointF point, double sign) { return QPointF(sign * point.x(), point.y()); };
    if (air) {
        const double span = facts.rotorSpan;
        for (double sign : {-1.0, 1.0}) {
            for (double depth : {-1.0, 1.0}) {
                const QPointF motor(sign * span, depth * D::armDepth);
                line(p, QPointF(), motor, ink, D::armWidth);
                line(p, QPointF(0, -D::armCoreLift), motor - QPointF(0, D::armCoreLift), steel, D::armCore);
                p.setPen(QPen(light, 1)); p.setBrush(D::motor());
                p.drawEllipse(motor, D::motorWidth, D::motorHeight);
                p.setPen(QPen(alpha(colour, D::rotorRing), D::rotorRingWidth));
                const double rotor = D::rotor + D::rotorFlicker * std::sin(time * D::rotorSpin + sign + depth);
                p.drawEllipse(motor - QPointF(0, D::rotorLift), rotor, D::rotorHeight);
                line(p, motor - QPointF(rotor, D::rotorLift), motor + QPointF(rotor, -D::rotorLift), light, 1);
            }
        }
        box(D::flyerBody, colour, D::flyerBodyCorner);
        box(D::flyerVisor, ink);
        for (double sign : {-1.0, 1.0}) {
            line(p, mirrored(D::legHip, sign), mirrored(D::legKnee, sign), steel, D::legWidth);
            line(p, mirrored(D::legKnee, sign), mirrored(D::legFoot, sign), steel, D::legWidth);
        }
        if (carrying) {
            const double swing = std::sin(time * D::swingSpeed) * D::swing;
            line(p, QPointF(-D::ropeX, D::ropeTop), QPointF(swing, D::ropeBottom), light, D::ropeWidth);
            line(p, QPointF(D::ropeX, D::ropeTop), QPointF(swing, D::ropeBottom), light, D::ropeWidth);
            disc(p, D::cargo(kind) + QPointF(swing, 0), D::hangingRecord, D::record(), time * D::recordSpin);
        }
    } else {
        for (double x : {-D::wheelSpacing, 0.0, D::wheelSpacing}) {
            p.setPen(QPen(steel, D::wheelEdge)); p.setBrush(ink); p.drawEllipse(QPointF(x, D::wheelY), D::wheelRadius, D::wheelRadius);
            const double a = travelled / D::rollPerTurn;
            line(p, QPointF(x, D::wheelY), QPointF(x + std::cos(a) * D::spoke, D::wheelY + std::sin(a) * D::spoke), light, 1);
        }
        box(D::walkerBase, colour, D::baseCorner);
        box(D::walkerCab, D::cab(), D::boxCorner);
        box(D::walkerWindow, ink, D::windowCorner);
        if (facts.forklift) {
            for (double x : {D::mastLeft, D::mastRight}) line(p, QPointF(x, D::mastTop), QPointF(x, D::mastBottom), light, D::mastWidth);
            line(p, QPointF(D::mastLeft, D::mastTop), QPointF(D::mastRight, D::mastTop), light, D::mastWidth);
            line(p, QPointF(D::forkFrom, D::forkY), QPointF(D::forkTo, D::forkY), light, D::mastWidth);
        } else {
            line(p, QPointF(D::antennaX, D::antennaFrom), QPointF(D::antennaX, D::antennaTo), steel, D::antennaWidth);
            p.setPen(Qt::NoPen); p.setBrush(light); p.drawEllipse(QPointF(D::antennaX, D::antennaTo), D::antennaTipWidth, D::antennaTipHeight);
        }
        if (carrying) disc(p, D::cargo(kind), D::carriedRecord, D::record(), time * D::recordSpin);
        // A two-link waving arm. Its end follows the beat while the body and
        // its cargo stay where they are.
        const QPointF hand = D::hand - QPointF(0, pulse * D::handLift);
        const QPointF elbow = D::elbow + QPointF(std::sin(time * D::elbowSpeed) * D::elbowSway, 0);
        line(p, D::shoulder, elbow, steel, D::upperArm); line(p, elbow, hand, light, D::forearm);
    }
    const double blink = std::fmod(time + kind * D::blinkPhase, D::blinkPeriod) < D::blinkLength ? D::closedEye : D::openEye;
    const double eyeY = air ? D::flyerEyeY : D::walkerEyeY;
    p.setPen(Qt::NoPen); p.setBrush(D::eye());
    p.drawEllipse(QPointF(-D::eyeX + direction * D::eyeLook, eyeY), D::eyeWidth, blink);
    p.drawEllipse(QPointF(D::eyeX + direction * D::eyeLook, eyeY), D::eyeWidth, blink);
    p.restore();
}

// A caption on the stage, shown for `seconds`.
struct Cue {
    QString id, text;
    double seconds = 0;
    qint64 createdAt = 0;
};
// CaptionTime holds the timing of captions. Every caption's duration comes
// from one rule, booth::captionSeconds (scene_defaults.h), and the party
// service applies the same rule. A caption from the state file counts only
// while it is younger than freshMs. The stage's own asides start firstAside
// seconds in and follow each other asideEvery seconds apart, plus asideStep
// for each of asideSteps in turn, and wait until an external caption is
// quietAfter seconds old.
struct CaptionTime {
    static constexpr qint64 freshMs = 180000;
    static constexpr double firstAside = 18, asideEvery = 48, asideStep = 11, quietAfter = 42;
    static constexpr int asideSteps = 4;
};

// The longest name kept for a guest, a console run or a command line's sender.
constexpr int longestSender = 48;
// The Magic box popup: command completions and song results are rows of one
// list, drawn by one delegate from one palette (DeskPalette). The panel around
// them fits its rows, and its height, the highlight and its appearance change
// with easing.
struct DeskPalette {
    QColor surface{19, 30, 50}, surfaceLow{12, 19, 33}, edge{125, 228, 237, 60};
    QColor text{240, 242, 247}, muted{133, 147, 166}, faint{96, 110, 132};
    QColor accent{125, 228, 237}, warm{255, 188, 117};
    // The console's transcript text and its outcome colours.
    QColor consoleText{216, 227, 242}, ok{142, 216, 189}, error{255, 154, 138}, warning{242, 196, 118};
    // The desk itself: its ground and title bar, the ground of its fields
    // (a mark in that colour is not seen), their edge and the labels' text.
    QColor dock{16, 23, 39}, titleBar{32, 42, 60}, field{8, 15, 29}, fieldEdge{52, 65, 88}, label{193, 204, 224};
    // The chat: the DJ's name, a message the DJ read, a message being worked
    // on and one waiting, the recall mark, and the DJ's presence.
    QColor dj{255, 154, 88}, read{137, 148, 166}, active{255, 177, 108}, waiting{168, 185, 203}, recall{179, 244, 250};
    QColor online{152, 231, 200}, offline{177, 189, 207};
    // A text area's scroll bar: its groove and its handle.
    QColor scrollGroove{19, 36, 58}, scrollHandle{155, 181, 209};
};
const DeskPalette& deskPalette() { static const DeskPalette palette; return palette; }
// A row of the Magic box popup, in pixels: its closed height by kind, its
// margins inside the list and the corners of its highlight and hover; the
// text inset from both ends and the gaps between texts. A song row starts
// with its cover, a command or choice row with its group icon; the text
// column starts past it. Rows of a list share their texts' sizes; an open
// row grows to show its whole help (up to helpLines lines) or its whole
// title and artist (up to titleLines lines each) and how a description
// matched it (up to matchLines lines).
struct MagicRow {
    static constexpr int songHeight = 88, choiceHeight = 58, commandHeight = 76;
    static constexpr double marginX = 4, marginY = 2, corner = 12, inset = 14, gap = 14, blockedOpacity = .45;
    // A song's cover, centred on the closed row, and its column.
    static constexpr double coverOut = 4, cover = 62, coverCorner = 11, coverGap = 16;
    static constexpr int coverPixels = 124;
    // A command's or choice's icon, its column, and its hop when highlighted.
    static constexpr double iconCentre = 15, iconColumn = 46, commandIcon = 28, choiceIcon = 24, hop = 1.4, hopRise = 6;
    // The texts' sizes in pixels.
    static constexpr int titlePixels = 25, artistPixels = 22, timePixels = 20, matchPixels = 20;
    static constexpr int namePixels = 26, choiceNamePixels = 24, nowPixels = 21, keyPixels = 19, usagePixels = 22, choiceUsagePixels = 21, helpPixels = 21;
    // A closed song row: the time's box and share, the title's and artist's
    // boxes, the match's share of the artist line.
    static constexpr double timeTop = 12, timeHeight = 30, timeShare = .4, titleTop = 10, titleHeight = 34, artistTop = 44, artistHeight = 30, matchShare = .55;
    // An open song row: its title, artist and match, each line no lower than
    // its closed line.
    static constexpr double openTop = 12, titleLine = 32, titleGap = 2, artistLine = 28, matchGap = 8, openBottom = 12;
    static constexpr int titleLines = 2, artistLines = 2, matchLines = 14, helpLines = 8;
    // A command or choice row: its first line, the name's share, the value's
    // smallest share and the room left for the name, the gaps after the value
    // and after the name, the help's line and the gap below an open help.
    static constexpr double commandLineTop = 8, lineHeight = 34, nameShare = .55, nowShare = .34, nowRoom = 24, nowGap = 16, usageGap = 12;
    static constexpr double helpHeight = 28, commandHelpTop = 42, choiceHelpTop = 46, helpBottom = 10;
    static QString tabKey() { return QStringLiteral("Tab ⇥"); }
    static QColor hoverInk() { return QColor(255, 255, 255, 12); }
    static QColor coverBlank() { return QColor(43, 86, 109); }
    static QColor coverRim() { return QColor(255, 255, 255, 28); }
    static int closedHeight(int kind);
    // Returns the start of a row's text column: past the cover on a song row,
    // and past the icon otherwise.
    static double songText(const QRectF& row) { return row.left() + inset - coverOut + cover + coverGap; }
    static double commandText(const QRectF& row) { return row.left() + inset + iconColumn; }
    // A row's area inside its item rectangle.
    static QRectF area(const QRectF& item) { return item.adjusted(marginX, marginY, -marginX, -marginY); }
};
// The 3-D effects around the cube. The scene's "effect" holds one bit per
// effect, in this order, and each effect has a host action, a word in the
// /efekt command and the aliases accepted for it by the command.
struct SceneEffect { QString action, word; QStringList aliases; };
const std::array<SceneEffect, 3>& sceneEffects()
{
    static const std::array<SceneEffect, 3> effects{{
        {QStringLiteral("actionOrbitSphere"), QStringLiteral("sfera"), {QStringLiteral("sphere"), QStringLiteral("orbit")}},
        {QStringLiteral("actionMobiusRing"), QStringLiteral("möbius"), {QStringLiteral("mobius")}},
        {QStringLiteral("actionWireframe"), QStringLiteral("mreža"), {QStringLiteral("wireframe")}}}};
    return effects;
}
constexpr int effectBit(std::size_t index) { return 1 << index; }
constexpr int allEffects = effectBit(3) - 1;
// The stage overlay's colours. The warm accent follows the scene's palette:
// orange, or ice blue under "ice"; the cool accent is the desk's.
struct StageInk {
    static QColor warm(const QString& palette) { return palette == QStringLiteral("ice") ? QColor("#7bdffc") : QColor("#ff8a42"); }
    static QColor cool() { return deskPalette().accent; }
    static QColor words() { return QColor("#f7f2ea"); }               // titles, captions and the sung part of a line
    static QColor shade(int alpha) { return QColor(6, 10, 22, alpha); }  // the dark under the header, the queue and the countdown
    // The cards' secondary text.
    static QColor subtitle() { return QColor("#b7bfd1"); }
    static QColor artist() { return QColor("#b9c7db"); }
    static QColor requestBody() { return QColor("#c1d1e5"); }
    static QColor requestUrl() { return QColor("#b2c5df"); }
    static QColor queueDetail() { return QColor("#c3d1e3"); }
    static QColor mood() { return QColor("#a3b3c9"); }
    static QColor playbackStatus() { return QColor("#9eafc2"); }
    static QColor coverBacking() { return QColor("#142135"); }
    static QColor countdownDigits() { return QColor(255, 244, 228); }
    static QColor bookTitle() { return QColor("#f9e6d5"); }
    static QColor bookSource() { return QColor("#a6b6ca"); }
    static QColor tag() { return QColor("#eaf6ff"); }                  // a robot's name tag
    static QColor bubble() { return QColor("#ffe4cc"); }               // a delivery robot's words
    // The lyrics card: its state and attribution, the text explaining an empty
    // card, the hint and the next line, the label over the next line, the rule
    // above it, and the line's base colour and its syllables not sung yet.
    static QColor lyricsState() { return QColor("#b6c5dc"); }
    static QColor lyricsReason() { return QColor("#d5e0ee"); }
    static QColor lyricsNext() { return QColor("#aebcd0"); }
    static QColor lyricsNextLabel() { return QColor("#a8bad2"); }
    static QColor lyricsRule() { return QColor("#34475f"); }
    static QColor lyricsLine() { return QColor("#d5e0ee"); }
    static QColor lyricsUnsung() { return QColor("#97a8c1"); }
};
// A colour for a style sheet, with its alpha when it has one.
QString cssColour(const QColor& c)
{
    return c.alpha() == 255 ? c.name() : QStringLiteral("rgba(%1,%2,%3,%4)").arg(c.red()).arg(c.green()).arg(c.blue()).arg(c.alpha());
}
// The stage window's tooltip (StageToolTip), in the desk's colours and size:
// its edge is the accent at edgeAlpha, its corners and padding in pixels.
struct ToolTipLook { static constexpr int edgeAlpha = 110, corner = 8, padY = 10, padX = 14; };
QString tooltipStyle(int pixels)
{
    using T = ToolTipLook;
    const auto& palette = deskPalette();
    QColor edge = palette.accent; edge.setAlpha(T::edgeAlpha);
    return QStringLiteral("QLabel#partyToolTip { font:%1px 'DejaVu Sans'; color:%2; background:%3; border:1px solid %4;"
                          " border-radius:%5px; padding:%6px %7px; }")
        .arg(pixels).arg(palette.text.name(), palette.surface.name(), cssColour(edge))
        .arg(T::corner).arg(T::padY).arg(T::padX);
}

enum MagicRole {
    MagicKindRole = Qt::UserRole + 20,  // MagicKind
    MagicNameRole,                       // command, choice or song title
    MagicUsageRole,                      // command arguments, a choice's command, or the artist
    MagicDetailRole,                     // command help, or how a song matched
    MagicGroupRole,                      // command group; it selects the row's icon
    MagicMatchRole,                      // characters of the name matched by the typed text
    MagicTimeRole,                       // song duration
    MagicNowRole,                        // a setting's current value, or "sada" on the active choice
    MagicTagRole,                        // "upravo svira" or "već u redu" on a song
    MagicLiveRole,                       // the tag belongs to the song playing now
    MagicBlockedRole,                    // the missing resource that blocks the command in this state
    MagicMoreRole,                       // the extra line of an open song row below its artist: how a description matched the song
    MagicWholeRole                       // choosing the row leaves a whole command, with no more to pick or type
};
enum MagicKind { MagicSong = 1, MagicCommand, MagicChoice };
int MagicRow::closedHeight(int kind) { return kind == MagicSong ? songHeight : kind == MagicChoice ? choiceHeight : commandHeight; }

// Line icons for the command groups, in the stage's rounded line-art style.
// Each icon is drawn on a `grid` units square around its centre, with
// strokes `stroke` units wide; its paths are its outline in that grid.
struct GroupIcon { static constexpr double grid = 24, stroke = 1.9; };
void paintGroupIcon(QPainter& p, const QString& group, const QPointF& centre, double size, const QColor& ink)
{
    p.save(); p.translate(centre); p.scale(size / GroupIcon::grid, size / GroupIcon::grid);
    p.setPen(QPen(ink, GroupIcon::stroke, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin)); p.setBrush(Qt::NoBrush);
    const auto dot = [&](QPointF at, double radius) { p.save(); p.setPen(Qt::NoPen); p.setBrush(ink); p.drawEllipse(at, radius, radius); p.restore(); };
    if (group == QStringLiteral("Govor")) {
        QPainterPath bubble; bubble.addRoundedRect(QRectF(-10, -8, 14, 11), 4, 4);
        bubble.moveTo(-6, 3); bubble.lineTo(-8, 8); bubble.lineTo(-2, 3);
        p.drawPath(bubble);
        p.drawArc(QRectF(2, -6, 6, 7), -60 * arcUnits, 120 * arcUnits); p.drawArc(QRectF(3, -9, 9, 13), -55 * arcUnits, 110 * arcUnits);
    } else if (group == QStringLiteral("Izgled")) {
        QPainterPath palette; palette.moveTo(0, -9);
        palette.cubicTo(7, -9, 10, -4, 10, 0); palette.cubicTo(10, 4, 6, 4, 4.5, 4);
        palette.cubicTo(2.5, 4, 2, 6, 3, 7.5); palette.cubicTo(4, 9.5, 2, 10, 0, 10);
        palette.cubicTo(-6, 10, -10, 5, -10, 0); palette.cubicTo(-10, -5, -6, -9, 0, -9);
        p.drawPath(palette);
        dot({-5, -1}, 1.6); dot({-2, -5}, 1.6); dot({3, -5}, 1.6);
    } else if (group == QStringLiteral("Ples")) {
        p.drawLine(QPointF(-4, 6), QPointF(-4, -8)); p.drawLine(QPointF(7, 3), QPointF(7, -10));
        p.drawLine(QPointF(-4, -8), QPointF(7, -10));
        p.save(); p.setPen(Qt::NoPen); p.setBrush(ink);
        p.translate(-7, 6); p.rotate(-20); p.drawEllipse(QPointF(), 3.4, 2.5); p.restore();
        p.save(); p.setPen(Qt::NoPen); p.setBrush(ink);
        p.translate(4, 3); p.rotate(-20); p.drawEllipse(QPointF(), 3.4, 2.5); p.restore();
    } else if (group == QStringLiteral("Prizor")) {
        QPainterPath star; star.moveTo(-1, -10);
        star.quadTo(0.5, -2.5, 8, -1); star.quadTo(0.5, 0.5, -1, 8); star.quadTo(-2.5, 0.5, -10, -1); star.quadTo(-2.5, -2.5, -1, -10);
        p.drawPath(star);
        p.drawLine(QPointF(7.5, -9), QPointF(7.5, -5)); p.drawLine(QPointF(5.5, -7), QPointF(9.5, -7));
    } else if (group == QStringLiteral("Razgovor")) {
        QPainterPath bubble; bubble.addRoundedRect(QRectF(-10, -8, 20, 13), 5, 5);
        bubble.moveTo(-4, 5); bubble.lineTo(-6, 9); bubble.lineTo(1, 5);
        p.drawPath(bubble);
        dot({-4.5, -1.5}, 1.3); dot({0, -1.5}, 1.3); dot({4.5, -1.5}, 1.3);
    } else if (group == QStringLiteral("Reprodukcija")) {
        QPainterPath play; play.moveTo(-6, -8); play.lineTo(7, 0); play.lineTo(-6, 8); play.closeSubpath();
        p.drawPath(play);
    } else if (group == QStringLiteral("Show")) {
        p.drawLine(QPointF(-9, 7), QPointF(-3, 1)); p.drawLine(QPointF(-3, 1), QPointF(0, 4));
        p.drawLine(QPointF(1, -9), QPointF(1, -5)); p.drawLine(QPointF(-1, -7), QPointF(3, -7));
        p.drawLine(QPointF(5, -2), QPointF(9, -4)); dot({8, 5}, 1.5); dot({-6, -5}, 1.3);
    } else {
        p.drawEllipse(QPointF(), 4, 4);
    }
    p.restore();
}

// A label drawn by the shared fitting rule (include/demo/text_fit.h). Its text
// shrinks from the label's font size down to its minimum, wraps at word
// boundaries up to its line count, and is cut at a whole word with "…" when it
// still does not fit. QLabel keeps the whole text, so the `text` property and
// the tooltip stay complete; record() reports how the text is drawn.
class FitLabel : public QLabel {
public:
    explicit FitLabel(QWidget* parent, int lines = 1, double minimumScale = .8)
        : QLabel(parent), lines_(std::max(1, lines)), scale_(minimumScale)
    {
        setTextFormat(Qt::PlainText); setWordWrap(lines_ > 1);
    }
    // Ranges of the text set apart by weight or colour; positions count
    // characters of text().
    void setFormats(const QList<QTextLayout::FormatRange>& formats) { formats_ = formats; update(); }
    text_fit::Fit fitted() const
    {
        const QFont base = font();
        const int pixels = base.pixelSize() > 0 ? base.pixelSize() : QFontInfo(base).pixelSize();
        return text_fit::fit(text(), base, QRectF(contentsRect()), int(alignment()), lines_, pixels * scale_, 0, formats_);
    }
    // Returns how the text fits now, for status, or an empty object while the
    // label is hidden or empty.
    QJsonObject record() const { return isVisible() && !text().isEmpty() ? text_fit::record(fitted()) : QJsonObject{}; }
    bool hasHeightForWidth() const override { return lines_ > 1; }
    // Returns the height of the text at its own size, up to the line count.
    int heightForWidth(int width) const override
    {
        if (text().isEmpty()) return height() - contentsRect().height();
        const int frameX = width - (this->width() - contentsRect().width()), frameY = height() - contentsRect().height();
        const QFont base = font();
        const auto natural = text_fit::fit(text(), base, QRectF(0, 0, std::max(1, frameX), text_fit::unbounded), Qt::AlignLeft | Qt::AlignTop,
                                             lines_, base.pixelSize() > 0 ? base.pixelSize() : QFontInfo(base).pixelSize(), 0, formats_);
        return int(std::ceil(natural.bounds.height())) + frameY;
    }
    QSize sizeHint() const override
    {
        const QFontMetricsF metrics(font());
        const int frameX = width() - contentsRect().width(), frameY = height() - contentsRect().height();
        const QString first = text().section(QLatin1Char('\n'), 0, 0);
        return {int(std::ceil(metrics.horizontalAdvance(first))) + frameX + 2, int(std::ceil(metrics.height() * lines_)) + frameY};
    }
    QSize minimumSizeHint() const override { return {0, 0}; }
protected:
    void paintEvent(QPaintEvent* event) override
    {
        QFrame::paintEvent(event);
        if (text().isEmpty()) return;
        QPainter p(this); p.setRenderHint(QPainter::TextAntialiasing);
        p.setPen(palette().color(isEnabled() ? QPalette::Active : QPalette::Disabled, foregroundRole()));
        text_fit::draw(p, fitted());
    }
private:
    int lines_;
    double scale_;
    QList<QTextLayout::FormatRange> formats_;
};

// QWidget deletes a widget's children, and QListWidget its model, after the
// subclass's members are destroyed, and that teardown emits signals: a dock
// hides, a scroll range changes, a running animation stops, a model is
// cleared. A destructor whose class has handlers that use its members calls
// this first, so those signals do not reach the half-destroyed object. It cuts
// only the connections whose receiver is the object, from its own signals and
// its children's. Other objects' connections to its signals stay, above all
// those to destroyed(): the command registry, the cursor scope, the tooltips
// and qtra::join learn from destroyed() that the object is gone, and a
// wildcard disconnect() would cut those connections and leave those objects
// holding a pointer to it.
inline void cutConnectionsInto(QObject* self)
{
    QObject::disconnect(self, nullptr, self, nullptr);
    for (QObject* child : self->findChildren<QObject*>()) child->disconnect(self);
}

// The stage window's one tooltip. Qt shows a tooltip as a window of its own,
// and a Wayland compositor may place that window anywhere, even in a corner of
// the screen far from the widget explained by the tooltip. This tooltip is a
// child of the stage window instead: it opens next to the pointer and stays
// inside the window. Every tooltip of a widget in the window comes here. The
// filter takes each tooltip request (QEvent::ToolTip) for a widget in the
// window: a widget's toolTip, an item view's row by its ToolTipRole, or the
// text given at the pointer by a source registered for the widget, as the chat
// registers for its work marks. Qt does not open its own tooltip window for
// any of them; a Qt tooltip window opened by a widget that calls QToolTip
// itself is closed and counted in status (qtWindows).
class StageToolTip final : public QObject {
public:
    // A widget's tooltip text at a point, and the test that keeps the tooltip
    // up while the pointer moves; by default, it stays up while the pointer is
    // on the widget.
    struct Tip { QString text; std::function<bool(QPoint)> keeps; };
    using Source = std::function<Tip(QPoint)>;
    StageToolTip(QWidget* window, QObject* parent) : QObject(parent), window_(window)
    {
        setObjectName(QStringLiteral("partyToolTips"));
        label_ = new FitLabel(window, 16, 1);
        label_->setObjectName(QStringLiteral("partyToolTip"));
        showLook(label_, {.sheet = tooltipStyle(UiMetrics::secondary)});
        label_->setAttribute(Qt::WA_TransparentForMouseEvents);
        label_->hide();
        expire_.setSingleShot(true);
        connect(&expire_, &QTimer::timeout, this, &StageToolTip::hide);
        qApp->installEventFilter(this);
    }
    ~StageToolTip() override { qApp->removeEventFilter(this); delete label_.data(); }
    // Registers a widget whose tooltip depends on the pointer's place on it.
    void setSource(QWidget* widget, Source source)
    {
        sources_.insert(widget, std::move(source));
        connect(widget, &QObject::destroyed, this, [this, widget] { sources_.remove(widget); });
    }
    void show(QWidget* owner, QPoint global, Tip tip)
    {
        if (!label_ || !window_) return;
        owner_ = owner; keeps_ = tip.keeps ? std::move(tip.keeps) : [owner](QPoint at) { return owner->rect().contains(at); };
        showLook(label_, {.text = tip.text}); label_->ensurePolished();
        // The tooltip is as wide as its widest line, up to a reading measure
        // and the window.
        const QRect area = window_->rect().adjusted(margin, margin, -margin, -margin);
        const QFontMetricsF metrics(label_->font());
        double widest = 0;
        for (const auto& line : tip.text.split(QLatin1Char('\n'))) widest = std::max(widest, metrics.horizontalAdvance(line));
        label_->resize(measuringSize, measuringSize);
        const int frameX = label_->width() - label_->contentsRect().width();
        const int width = std::min({int(std::ceil(widest)) + frameX + 2, int(readingMeasure * metrics.height()), area.width()});
        const int height = std::min(label_->heightForWidth(width), area.height());
        // It goes below the pointer's drawn cursor, or above the pointer when
        // there is not enough room below, and it is kept inside the window.
        const QPoint at = window_->mapFromGlobal(global);
        const QCursor cursor = owner->cursor();
        const int below = cursor.shape() == Qt::BitmapCursor
            ? int(cursor.pixmap().height() / cursor.pixmap().devicePixelRatio()) - cursor.hotSpot().y() : cursorBelow;
        int y = at.y() + below + gapBelow;
        if (y + height > area.bottom() + 1) y = at.y() - height - gapAbove;
        const int x = std::clamp(at.x() - width / leftShare, area.left(), std::max(area.left(), area.right() + 1 - width));
        y = std::clamp(y, area.top(), std::max(area.top(), area.bottom() + 1 - height));
        label_->setGeometry(x, y, width, height); raiseInOrder({label_}); label_->show();
        ++shown_;
        // Like Qt's own tooltips, this one stays up for ten seconds, and
        // longer for long text.
        expire_.start(shownMs + msPerExtraChar * std::max(0, int(tip.text.size()) - shortText));
    }
    void hide()
    {
        expire_.stop(); owner_.clear(); keeps_ = {};
        if (label_) label_->hide();
    }
    QJsonObject status() const
    {
        const bool shown = label_ && label_->isVisible();
        QJsonObject result{{QStringLiteral("shown"), shown}, {QStringLiteral("shows"), shown_}, {QStringLiteral("qtWindows"), qtWindows_}};
        if (!shown) return result;
        const QRect box = label_->geometry();
        result.insert(QStringLiteral("text"), label_->text());
        result.insert(QStringLiteral("box"), rectJson(box));
        result.insert(QStringLiteral("window"), QJsonArray{window_->width(), window_->height()});
        result.insert(QStringLiteral("owner"), owner_ ? owner_->objectName() : QString());
        result.insert(QStringLiteral("fit"), label_->record());
        return result;
    }
protected:
    bool eventFilter(QObject* object, QEvent* event) override
    {
        auto* widget = qobject_cast<QWidget*>(object);
        if (!widget || !window_ || widget == label_) return false;
        const bool open = label_ && label_->isVisible();
        switch (event->type()) {
        case QEvent::ToolTip: {
            if (widget->window() != window_) { asking_.clear(); return false; }
            asking_ = widget;
            auto* help = static_cast<QHelpEvent*>(event);
            Tip tip = tipAt(widget, help->pos());
            // This widget does not have a tooltip here, so Qt passes the
            // request on to the widget's parent.
            if (tip.text.isEmpty()) { if (owner_ == widget) hide(); return false; }
            show(widget, help->globalPos(), std::move(tip));
            return true;
        }
        case QEvent::Show:
            // Qt's own tooltip window, opened by a widget of this window that
            // calls QToolTip itself.
            if (widget->windowType() == Qt::ToolTip && asking_ && asking_->window() == window_) { ++qtWindows_; widget->hide(); }
            return false;
        case QEvent::MouseMove:
            if (open && owner_ && !keeps_(owner_->mapFromGlobal(static_cast<QMouseEvent*>(event)->globalPosition().toPoint()))) hide();
            return false;
        case QEvent::Leave:
            if (open && widget == owner_) hide();
            return false;
        case QEvent::Hide:
            if (open && (widget == owner_ || widget == window_)) hide();
            return false;
        case QEvent::WindowDeactivate:
            if (open && widget == window_) hide();
            return false;
        case QEvent::MouseButtonPress: case QEvent::MouseButtonDblClick: case QEvent::Wheel: case QEvent::KeyPress:
            if (open) hide();
            return false;
        default:
            return false;
        }
    }
private:
    // The tooltip keeps `margin` pixels inside the window, is at most
    // readingMeasure line heights wide, and is placed gapBelow pixels under
    // the drawn cursor (cursorBelow pixels when the cursor is Qt's own) or
    // gapAbove pixels over the pointer, a leftShare-th of its width left of
    // it. It stays shownMs, and msPerExtraChar more per character past
    // shortText. Its label is measured at measuringSize to find its frame.
    static constexpr int margin = 8, readingMeasure = 34, cursorBelow = 20, gapBelow = 4, gapAbove = 8, leftShare = 6;
    static constexpr int shownMs = 10000, msPerExtraChar = 40, shortText = 100, measuringSize = 100;
    Tip tipAt(QWidget* widget, QPoint at) const
    {
        if (const auto source = sources_.constFind(widget); source != sources_.constEnd()) return source.value()(at);
        if (auto* view = qobject_cast<QAbstractItemView*>(widget->parentWidget()); view && view->viewport() == widget) {
            const QPersistentModelIndex index = view->indexAt(at);
            return {plain(index.data(Qt::ToolTipRole).toString()), [view, index](QPoint p) { return view->indexAt(p) == index; }};
        }
        return {plain(widget->toolTip()), {}};
    }
    // The tooltip is plain text, fitted like every text box of the booth.
    static QString plain(const QString& text)
    {
        return Qt::mightBeRichText(text) ? QTextDocumentFragment::fromHtml(text).toPlainText() : text;
    }
    QPointer<QWidget> window_, owner_, asking_;
    QPointer<FitLabel> label_;
    QHash<QWidget*, Source> sources_;
    std::function<bool(QPoint)> keeps_;
    QTimer expire_;
    qint64 shown_ = 0, qtWindows_ = 0;
};

// A key and its action, set apart by weight and colour instead of a separator:
// "Ctrl+Tab" in the accent, then the action in the label's colour.
inline QList<QTextLayout::FormatRange> keyFormats(int keyLength, const QColor& key)
{
    QTextLayout::FormatRange range; range.start = 0; range.length = keyLength;
    range.format.setFontWeight(QFont::Bold); range.format.setForeground(key);
    return {range};
}

// The popup's list: a highlight that springs between rows behind them, and
// scrolling that eases to the highlighted row. While completing a command the
// first row is the default target even before an arrow key picks one.
class MagicList final : public QListWidget {
public:
    // The highlight springs to its row in slideMs (scene::Ease::spring) and
    // pops in over popMs; the list scrolls to a row in scrollMs and keeps
    // scrollMargin pixels around it; rows open and close one step per frame of
    // the scene's frame clock, through the desk's frame step (stepFrame). The
    // highlight is warm on the left and cool on the right, and quieter
    // (defaultStrength) on the default target.
    struct Motion {
        static constexpr int slideMs = 260, popMs = 420, scrollMs = 200, scrollMargin = 6;
        static constexpr double defaultStrength = .55, warm = .20, cool = .07, edge = .34;
    };
    explicit MagicList(QWidget* parent) : QListWidget(parent)
    {
        slide_.setDuration(Motion::slideMs); slide_.setEasingCurve(Ease::spring());
        connect(&slide_, &QVariantAnimation::valueChanged, this, [this](const QVariant& value) {
            highlight_ = value.toRectF(); viewport()->update();
        });
        pop_.setDuration(Motion::popMs); pop_.setStartValue(0.0); pop_.setEndValue(1.0);
        connect(&pop_, &QVariantAnimation::valueChanged, this, [this] { viewport()->update(); });
        scroll_ = new QPropertyAnimation(verticalScrollBar(), QByteArrayLiteral("value"), this);
        scroll_->setDuration(Motion::scrollMs); scroll_->setEasingCurve(Ease::settle());
        const auto later = [this] { QTimer::singleShot(0, this, [this] { retarget(false); }); };
        connect(model(), &QAbstractItemModel::rowsInserted, this, later);
        connect(model(), &QAbstractItemModel::rowsRemoved, this, later);
        connect(model(), &QAbstractItemModel::modelReset, this, later);
        // New rows are painted afresh, and their fits replace the old ones. An
        // open row is identified by its content and not by its place, so a row
        // that is still in the new list stays open, and the rest starts again.
        const auto replaced = [this] { text_.clear(); restRow_ = -1; hover_ = -1; rest_.stop(); };
        connect(model(), &QAbstractItemModel::rowsRemoved, this, replaced);
        connect(model(), &QAbstractItemModel::modelReset, this, replaced);
        connect(verticalScrollBar(), &QScrollBar::valueChanged, viewport(), qOverload<>(&QWidget::update));
        rest_.setSingleShot(true); rest_.setInterval(restMs);
        connect(&rest_, &QTimer::timeout, this, [this] { open(restRow_, restBy_); });
    }
    // ~QListWidget clears the model, whose signals reach the handlers above.
    ~MagicList() override { cutConnectionsInto(this); }
    // The keyboard selection or the pointer must rest on a row this long before
    // the row opens to its whole description.
    static constexpr int restMs = 650;
    // Called while rows open or close, so the panel follows the rows' height
    // in the same frame.
    std::function<void()> layoutChanged;
    void setCompletion(bool completion) { completion_ = completion; retarget(false); }
    int targetRow() const { return currentRow() >= 0 ? currentRow() : completion_ && count() > 0 ? 0 : -1; }
    // Returns the row meant to be open with its whole text, or -1. A list of
    // one row keeps it open; otherwise it is the row where the selection or
    // the pointer rested. A command or choice row opens to its whole help, and
    // a song row to its whole title and artist and how a description matched
    // it.
    int expandedRow() const
    {
        const QString wanted = wantedKey();
        for (int row = 0; !wanted.isEmpty() && row < count(); ++row)
            if (keyOf(row) == wanted) return row;
        return -1;
    }
    // Returns how far a row has opened, eased, from 0 closed to 1 open. Rows
    // open and close at the fade's pace (scene::Fade), and the row that closes
    // moves at the same time as the row that opens, so the list changes height
    // in one motion.
    double openLevel(int row) const
    {
        const auto it = row >= 0 && row < count() ? levels_.find(keyOf(row)) : levels_.end();
        return it == levels_.end() ? 0.0 : it->second.value();
    }
    // Returns the reason the row is open: "single", "selection" or "pointer".
    QString expandedBy() const
    {
        if (expandedRow() < 0) return {};
        return count() == 1 ? QStringLiteral("single") : expandedBy_;
    }
    // True while rows are opening or closing.
    bool opening() const { return pacing_; }
    // One frame of the rows opening and closing, from the desk's frame step,
    // so their repaint joins the cube's frame.
    void stepFrame() { if (pacing_) step(); }
    // Returns a value between 0 and 1 while the highlight arrives at its row,
    // and 1 otherwise.
    double arrival(int row) const { return row == targetRow() && pop_.state() == QAbstractAnimation::Running ? pop_.currentValue().toDouble() : 1; }
    // Records how the painted rows' texts fit, as "popup.<row>.<part>" in the
    // list's viewport coordinates; the delegate records each text as it paints
    // it.
    void noteText(int row, const QString& part, const text_fit::Fit& fit) const
    {
        text_.insert(QStringLiteral("popup.%1.%2").arg(row + 1).arg(part), text_fit::record(fit));
    }
    QJsonObject textRecords() const
    {
        QJsonObject result;
        if (!isVisible()) return result;
        for (auto it = text_.cbegin(); it != text_.cend(); ++it)
            if (it.key().section(QLatin1Char('.'), 1, 1).toInt() <= count()) result.insert(it.key(), it.value());
        return result;
    }
protected:
    void currentChanged(const QModelIndex& current, const QModelIndex& previous) override
    {
        QListWidget::currentChanged(current, previous); retarget(true);
    }
    void scrollTo(const QModelIndex& index, ScrollHint hint = EnsureVisible) override
    {
        if (!index.isValid()) return;
        if (hint != EnsureVisible) { QListWidget::scrollTo(index, hint); return; }
        // The row's place once a running scroll reaches its end.
        const QRect rect = visualRect(index);
        auto* bar = verticalScrollBar(); int target = scroll_->state() == QAbstractAnimation::Running ? scroll_->endValue().toInt() : bar->value();
        const int top = rect.top() + bar->value() - target, bottom = rect.bottom() + bar->value() - target;
        if (top < 0) target += top - Motion::scrollMargin;
        else if (bottom > viewport()->height()) target += bottom - viewport()->height() + Motion::scrollMargin;
        target = std::clamp(target, bar->minimum(), bar->maximum());
        if (target == bar->value()) return;
        scroll_->stop(); scroll_->setStartValue(bar->value()); scroll_->setEndValue(target); scroll_->start();
    }
    void resizeEvent(QResizeEvent* event) override { QListWidget::resizeEvent(event); retarget(false); }
    // The pointer resting on a row opens it, as the keyboard selection does.
    // Only the pointer moving counts: when rows open, close or scroll under a
    // pointer that does not move, Qt reports a move or a leave at the same
    // place. Taking that for the user pointing elsewhere would close the row
    // that just opened and open the row pushed under the pointer, over and
    // over.
    void mouseMoveEvent(QMouseEvent* event) override
    {
        QListWidget::mouseMoveEvent(event);
        const QPoint at = event->globalPosition().toPoint();
        if (pointed_ && at == pointerAt_) return;
        pointed_ = true; pointerAt_ = at;
        const int row = indexAt(event->position().toPoint()).row();
        if (row == hover_) return;
        hover_ = row;
        if (row >= 0) rest(row, QStringLiteral("pointer"));
    }
    bool viewportEvent(QEvent* event) override
    {
        // Leaving the list hands the rest back to the keyboard selection.
        if (event->type() == QEvent::Leave && hover_ >= 0 && !(pointed_ && QCursor::pos() == pointerAt_)) {
            hover_ = -1; rest(targetRow(), QStringLiteral("selection"));
        }
        return QListWidget::viewportEvent(event);
    }
    void paintEvent(QPaintEvent* event) override
    {
        if (shown_ && !highlight_.isEmpty()) {
            // Warm on the left, cool on the right; quieter for the default target.
            const auto& palette = deskPalette();
            QPainter p(viewport()); p.setRenderHint(QPainter::Antialiasing);
            const QRectF band = highlight_.translated(0, -verticalOffset());
            const double strength = currentRow() >= 0 ? 1 : Motion::defaultStrength;
            QLinearGradient fill(band.topLeft(), band.topRight());
            QColor warm = palette.warm, cool = palette.accent;
            warm.setAlphaF(Motion::warm * strength); cool.setAlphaF(Motion::cool * strength);
            fill.setColorAt(0, warm); fill.setColorAt(1, cool);
            QColor edge = palette.warm; edge.setAlphaF(Motion::edge * strength);
            p.setPen(QPen(edge, 1)); p.setBrush(fill); p.drawRoundedRect(band.adjusted(.5, .5, -.5, -.5), MagicRow::corner, MagicRow::corner);
        }
        QListWidget::paintEvent(event);
    }
private:
    void retarget(bool animate)
    {
        executeDelayedItemsLayout();
        const int row = targetRow();
        if (row < 0 || !item(row)) { shown_ = false; target_ = -1; slide_.stop(); viewport()->update(); return; }
        placeHighlight(row, animate);
        const bool moved = row != target_;
        if (moved && isVisible()) { pop_.stop(); pop_.start(); }
        target_ = row; viewport()->update();
        // A new selection, or new rows under it, starts its rest.
        if (moved || restRow_ < 0) rest(row, QStringLiteral("selection"));
        settle();
    }
    // Starts the rows moving when a row should be open and is not yet, or a
    // row that should be closed is still open, as after a new list of one row.
    void settle()
    {
        const QString wanted = wantedKey();
        bool needed = !wanted.isEmpty() && (!levels_.count(wanted) || !levels_.at(wanted).shown());
        for (const auto& entry : levels_) needed = needed || entry.first != wanted;
        if (needed && !pacing_) { clock_.start(); pacing_ = true; }
    }
    void placeHighlight(int row, bool animate)
    {
        QRectF to = MagicRow::area(visualItemRect(item(row))); to.translate(0, verticalOffset());
        if (!shown_ || !animate || !isVisible()) { slide_.stop(); highlight_ = to; shown_ = true; }
        else if (slide_.state() != QAbstractAnimation::Running || slide_.endValue().toRectF() != to) {
            slide_.stop(); slide_.setStartValue(highlight_); slide_.setEndValue(to); slide_.start();
        }
    }
    // Returns the content of a row; the content identifies the row across new
    // lists of rows.
    QString keyOf(int row) const
    {
        const QListWidgetItem* entry = item(row);
        if (!entry) return {};
        return entry->data(MagicKindRole).toString() + QLatin1Char('\n') + entry->data(MagicNameRole).toString()
            + QLatin1Char('\n') + entry->data(MagicUsageRole).toString();
    }
    QString wantedKey() const { return count() == 1 ? keyOf(0) : openKey_; }
    // Counts a rest on `row`. The open row stays open until the rest ends, and
    // then it closes while the rested row opens.
    void rest(int row, const QString& by)
    {
        if (row == restRow_) return;
        restRow_ = row; restBy_ = by; rest_.stop();
        if (row >= 0 && row < count()) rest_.start();
        else open(-1, {});
    }
    void open(int row, const QString& by)
    {
        const QString key = row >= 0 ? keyOf(row) : QString();
        if (key == openKey_) return;
        openKey_ = key; expandedBy_ = key.isEmpty() ? QString() : by;
        settle();
    }
    // One frame of rows opening and closing: each row's level moves towards
    // open for the wanted row and towards closed for the rest, the rows are
    // laid out at their new heights, and the row watched by the user keeps its
    // place in the list while rows above it change.
    void step()
    {
        const double elapsed = lapSeconds(clock_);
        const QString wanted = wantedKey();
        if (!wanted.isEmpty() && !levels_.count(wanted)) levels_.emplace(wanted, scene::Fade::Level());
        bool moving = false;
        for (auto it = levels_.begin(); it != levels_.end();) {
            moving = it->second.advance(it->first == wanted, elapsed) || moving;
            if (it->first != wanted && it->second.hidden()) it = levels_.erase(it); else ++it;
        }
        const int anchor = hover_ >= 0 && hover_ < count() ? hover_ : target_;
        const int before = anchor >= 0 && item(anchor) ? visualItemRect(item(anchor)).top() : 0;
        doItemsLayout();
        if (anchor >= 0 && item(anchor)) {
            if (const int moved = visualItemRect(item(anchor)).top() - before; moved != 0 && verticalScrollBar()->maximum() > 0) {
                scroll_->stop(); verticalScrollBar()->setValue(verticalScrollBar()->value() + moved);
            }
        }
        if (target_ >= 0 && item(target_)) placeHighlight(target_, false);
        viewport()->update();
        if (layoutChanged) layoutChanged();
        if (moving) return;
        pacing_ = false;
        // A row opened by the selection is kept in view; a row opened by the
        // pointer stays under the pointer.
        if (const int shown = expandedRow(); shown >= 0 && expandedBy_ != QStringLiteral("pointer")) scrollTo(indexFromItem(item(shown)));
    }
    QVariantAnimation slide_, pop_;
    QPropertyAnimation* scroll_ = nullptr;
    QTimer rest_;
    // Rows are opening or closing; the desk's frame step moves them on.
    bool pacing_ = false;
    QElapsedTimer clock_;
    mutable QMap<QString, QJsonObject> text_;
    std::map<QString, scene::Fade::Level> levels_;
    QRectF highlight_;
    QString restBy_, expandedBy_, openKey_;
    QPoint pointerAt_;
    bool shown_ = false, completion_ = false, pointed_ = false;
    int target_ = -1, hover_ = -1, restRow_ = -1;
};

// One painter for every row of the Magic box popup.
class MagicDelegate final : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;
    // A closed row's height; an open row grows by the lines of its help.
    static int closedHeight(int kind) { return MagicRow::closedHeight(kind); }
    QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        const int kind = index.data(MagicKindRole).toInt();
        const auto* list = dynamic_cast<const MagicList*>(option.widget);
        const QString detail = index.data(MagicDetailRole).toString();
        const double level = list ? list->openLevel(index.row()) : 0;
        if (level <= 0) return {0, closedHeight(kind)};
        using M = MagicRow;
        const QRectF row = M::area(QRectF(0, 0, list->viewport()->width(), closedHeight(kind)));
        double open = closedHeight(kind);
        if (kind == MagicSong) open = std::max(open, 2 * M::marginY + openSong(row, index).height);
        // The row's margins, the help's top inside the row, its lines and a
        // gap below.
        else if (!detail.isEmpty()) open = std::max(open, 2 * M::marginY + helpTop(kind) + openHelp(detail, helpBox(row, kind)).bounds.height() + M::helpBottom);
        // A row that is opening or closing is as tall as it has opened.
        return {0, int(std::ceil(closedHeight(kind) + (open - closedHeight(kind)) * level))};
    }
    void paint(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        using M = MagicRow;
        const auto& palette = deskPalette();
        auto& p = *painter; p.save(); p.setRenderHint(QPainter::Antialiasing); p.setRenderHint(QPainter::SmoothPixmapTransform);
        const auto* list = dynamic_cast<const MagicList*>(option.widget);
        const bool target = list && list->targetRow() == index.row();
        const double arrival = list ? list->arrival(index.row()) : 1;
        // Stale rows wait for their replacement, and blocked commands lie
        // outside the actions allowed by the current state.
        const QString blocked = index.data(MagicBlockedRole).toString();
        if (!(option.state & QStyle::State_Enabled) || !blocked.isEmpty()) p.setOpacity(M::blockedOpacity);
        const QRectF row = M::area(QRectF(option.rect));
        if ((option.state & QStyle::State_MouseOver) && !target) {
            p.setPen(Qt::NoPen); p.setBrush(M::hoverInk()); p.drawRoundedRect(row, M::corner, M::corner);
        }
        const int kind = index.data(MagicKindRole).toInt();
        const QString name = index.data(MagicNameRole).toString(), usage = index.data(MagicUsageRole).toString();
        const QString detail = index.data(MagicDetailRole).toString();
        const auto font = [](int pixels, bool bold = false, bool italic = false) {
            QFont result = stageFont(pixels, bold); result.setItalic(italic); return result;
        };
        // The leading mark (icon or cover) and where the text starts.
        double left = row.left() + M::inset;
        // The closed row's middle: the cover and the icon stay there in an
        // open row, beside its first line.
        const double middle = row.top() + (closedHeight(kind) - 2 * M::marginY) / 2.0;
        if (kind == MagicSong) {
            const QRectF cover(left - M::coverOut, middle - M::cover / 2, M::cover, M::cover);
            QPainterPath round; round.addRoundedRect(cover, M::coverCorner, M::coverCorner);
            const QIcon icon = qvariant_cast<QIcon>(index.data(Qt::DecorationRole));
            p.save(); p.setClipPath(round);
            if (!icon.isNull()) p.drawPixmap(cover.toRect(), icon.pixmap(QSize(M::coverPixels, M::coverPixels)));
            else p.fillRect(cover, M::coverBlank());
            p.restore();
            p.setPen(QPen(M::coverRim(), 1)); p.setBrush(Qt::NoBrush); p.drawPath(round);
            left = M::songText(row);
        } else {
            // The highlighted row's icon turns warm and gives one small hop.
            const double hop = std::sin(std::clamp(arrival, 0.0, 1.0) * pi) * (1 - arrival) * M::hop;
            paintGroupIcon(p, index.data(MagicGroupRole).toString(), QPointF(left + M::iconCentre, middle - hop * M::hopRise),
                           kind == MagicChoice ? M::choiceIcon : M::commandIcon, target ? palette.warm : palette.muted);
            left = M::commandText(row);
        }
        // Each text of a row is cut at a whole word by the shared fitting
        // rule, at its own size, so the rows of one list keep one size. The
        // list keeps the fit of each text for status.
        const auto line = [&](const QString& part, const QString& words, const QFont& f, const QRectF& box, int alignment,
                              const QList<QTextLayout::FormatRange>& formats = {}) {
            const auto fit = text_fit::fit(words, f, box, alignment | Qt::AlignVCenter, 1, f.pixelSize(), 0, formats);
            text_fit::draw(p, fit);
            if (list) list->noteText(index.row(), part, fit);
            return fit;
        };
        const double right = row.right() - M::inset;
        // An open song row shows its title and artist over up to two lines
        // each, and how a description matched it below them; the same layout
        // gives the row its height (sizeHint). An opening or closing row shows
        // its open and closed texts crossfaded by how far it has opened, each
        // inside the row's height.
        const double level = list ? list->openLevel(index.row()) : 0;
        const auto faded = [&](double share, const auto& draw) {
            if (share <= 0) return;
            p.save(); p.setClipRect(option.rect); p.setOpacity(p.opacity() * share); draw(); p.restore();
        };
        if (kind == MagicSong && level > 0) faded(level, [&] {
            const auto song = openSong(row, index);
            const QString tag = index.data(MagicTagRole).toString();
            if (!song.time.text.isEmpty()) {
                p.setPen(tag.isEmpty() ? palette.faint : index.data(MagicLiveRole).toBool() ? palette.warm : palette.accent);
                text_fit::draw(p, song.time); list->noteText(index.row(), QStringLiteral("time"), song.time);
            }
            p.setPen(palette.text); text_fit::draw(p, song.title); list->noteText(index.row(), QStringLiteral("title"), song.title);
            p.setPen(palette.muted); text_fit::draw(p, song.artist); list->noteText(index.row(), QStringLiteral("artist"), song.artist);
            if (!song.more.text.isEmpty()) {
                p.setPen(palette.accent); text_fit::draw(p, song.more); list->noteText(index.row(), QStringLiteral("match"), song.more);
            }
        });
        if (kind == MagicSong) {
            faded(1 - level, [&] {
            const QFont titleFont = font(M::titlePixels, true), artistFont = font(M::artistPixels), timeFont = font(M::timePixels);
            // A song that is playing or already waiting in the queue shows
            // that in the place of its length; the length matters less once
            // the song is chosen.
            const QString tag = index.data(MagicTagRole).toString();
            const QString time = tag.isEmpty() ? index.data(MagicTimeRole).toString() : tag;
            double titleRight = right;
            if (!time.isEmpty()) {
                const QFont timeShown = tag.isEmpty() ? timeFont : font(M::timePixels, true);
                p.setPen(tag.isEmpty() ? palette.faint : index.data(MagicLiveRole).toBool() ? palette.warm : palette.accent);
                const double width = std::min(QFontMetricsF(timeShown).horizontalAdvance(time) + 1, (right - left) * M::timeShare);
                line(QStringLiteral("time"), time, timeShown, QRectF(right - width, row.top() + M::timeTop, width, M::timeHeight), Qt::AlignRight);
                titleRight -= width + M::gap;
            }
            p.setPen(palette.text);
            line(QStringLiteral("title"), name, titleFont, QRectF(left, row.top() + M::titleTop, titleRight - left, M::titleHeight), Qt::AlignLeft);
            // The artist, then how a description matched, set apart by a gap
            // and the accent colour.
            const double room = right - left;
            const double howWidth = detail.isEmpty() ? 0 : std::min(room * M::matchShare, QFontMetricsF(artistFont).horizontalAdvance(detail) + 1);
            p.setPen(palette.muted);
            const auto artist = line(QStringLiteral("artist"), usage, artistFont,
                                     QRectF(left, row.top() + M::artistTop, room - howWidth - (detail.isEmpty() ? 0 : M::gap), M::artistHeight), Qt::AlignLeft);
            if (!detail.isEmpty()) {
                p.setPen(palette.accent);
                line(QStringLiteral("match"), detail, artistFont, QRectF(left + artist.bounds.width() + M::gap, row.top() + M::artistTop, howWidth, M::artistHeight),
                     Qt::AlignLeft);
            }
            });
            p.restore();
            return;
        }
        // Commands and choices. The right side shows the row's current value
        // and the effect of Tab. For a blocked command, ⊗ precedes the missing
        // resource, as in the console, after LARICS's matrix-based
        // discrete-event notation.
        const QString now = blocked.isEmpty() ? index.data(MagicNowRole).toString() : QStringLiteral("⊗ ") + blocked;
        const QString key = target ? M::tabKey() : QString();
        const QFont nameFont = font(kind == MagicChoice ? M::choiceNamePixels : M::namePixels, true), nowFont = font(M::nowPixels), keyFont = font(M::keyPixels, true);
        const QFontMetricsF nameMetrics(nameFont), nowMetrics(nowFont);
        const double keyWidth = key.isEmpty() ? 0 : QFontMetricsF(keyFont).horizontalAdvance(key) + 1;
        // An open row grows below its first line; the first line stays where a
        // closed row has it.
        const double open = detail.isEmpty() ? 0 : level;
        const double lineTop = kind == MagicChoice ? row.top() : row.top() + M::commandLineTop;
        const double lineHeight = kind == MagicChoice ? closedHeight(kind) - 2 * M::marginY : M::lineHeight;
        const auto drawKey = [&](double top, double height) {
            p.setPen(palette.accent);
            line(QStringLiteral("key"), key, keyFont, QRectF(right - keyWidth, top, keyWidth, height), Qt::AlignRight);
        };
        // A choice row is one line: the key, then the self-loop on the current state.
        double nameRight = right;
        if (kind == MagicChoice && !key.isEmpty()) { drawKey(lineTop, lineHeight); nameRight -= keyWidth + M::gap; }
        // The value takes the room left by the name, so a transition such as
        // "zatvoreni → otvoreni" stays whole beside a short name.
        const double nameWidth = std::min(nameMetrics.horizontalAdvance(name), (nameRight - left) * M::nameShare);
        const double nowWidth = now.isEmpty() ? 0
            : std::min(nowMetrics.horizontalAdvance(now) + 1, std::max((nameRight - left) * M::nowShare, nameRight - left - nameWidth - M::nowRoom));
        if (!now.isEmpty()) {
            p.setPen(!blocked.isEmpty() ? palette.muted : kind == MagicChoice ? palette.warm : palette.accent);
            line(QStringLiteral("now"), now, nowFont, QRectF(nameRight - nowWidth, lineTop, nowWidth, lineHeight), Qt::AlignRight);
            nameRight -= nowWidth + M::nowGap;
        }
        // Typed letters of the name glow warm; the rest stays white.
        const int matched = std::clamp(index.data(MagicMatchRole).toInt(), 0, int(name.size()));
        QList<QTextLayout::FormatRange> typed;
        if (matched > 0) { QTextLayout::FormatRange range; range.start = 0; range.length = matched; range.format.setForeground(palette.warm); typed = {range}; }
        p.setPen(palette.text);
        const auto shownName = line(QStringLiteral("name"), name, nameFont, QRectF(left, lineTop, nameRight - left, lineHeight), Qt::AlignLeft, typed);
        if (!usage.isEmpty()) {
            const QFont usageFont = font(kind == MagicChoice ? M::choiceUsagePixels : M::usagePixels);
            p.setPen(kind == MagicChoice ? palette.faint : palette.muted);
            const double from = left + shownName.bounds.width() + M::usageGap;
            if (nameRight - from > M::usageGap)
                line(QStringLiteral("usage"), usage, usageFont, QRectF(from, lineTop, nameRight - from, lineHeight), Qt::AlignLeft);
        }
        // A command row's second line: its help, and the key if Tab completes it.
        // An open row shows the whole help over as many lines as it takes; an
        // open choice row shows its command's help below the choice.
        if (kind == MagicCommand && !key.isEmpty()) drawKey(row.top() + helpTop(kind), M::helpHeight);
        faded(open, [&] {
            p.setPen(palette.muted);
            const auto help = openHelp(detail, helpBox(row, kind));
            text_fit::draw(p, help);
            if (list) list->noteText(index.row(), QStringLiteral("help"), help);
        });
        if (kind == MagicCommand && !detail.isEmpty()) faded(1 - open, [&] {
            const double detailRight = right - (key.isEmpty() ? 0 : keyWidth + M::gap);
            p.setPen(palette.muted);
            line(QStringLiteral("help"), detail, font(M::helpPixels), QRectF(left, row.top() + helpTop(kind), detailRight - left, M::helpHeight), Qt::AlignLeft);
        });
        p.restore();
    }
private:
    // An open song row: the time or tag at the top right, the title over up to
    // two lines beside it, the artist over up to two lines, then how a
    // description matched the song (MagicMoreRole). `height` is the row's
    // height from its top margin to the gap below the last line.
    struct OpenSong { text_fit::Fit time, title, artist, more; double height = 0; };
    static OpenSong openSong(const QRectF& row, const QModelIndex& index)
    {
        using M = MagicRow;
        OpenSong song;
        const double left = M::songText(row), right = row.right() - M::inset, room = std::max(1.0, right - left);
        const QString tag = index.data(MagicTagRole).toString();
        const QString time = tag.isEmpty() ? index.data(MagicTimeRole).toString() : tag;
        double titleRight = right;
        if (!time.isEmpty()) {
            const QFont timeFont = stageFont(M::timePixels, !tag.isEmpty());
            const double width = std::min(QFontMetricsF(timeFont).horizontalAdvance(time) + 1, room * M::timeShare);
            song.time = text_fit::fit(time, timeFont, QRectF(right - width, row.top() + M::timeTop, width, M::timeHeight), Qt::AlignRight | Qt::AlignVCenter, 1,
                                        M::timePixels);
            titleRight -= width + M::gap;
        }
        const auto wrapped = [](const QString& words, const QFont& f, const QRectF& box, int lines) {
            return text_fit::fit(words, f, box, Qt::AlignLeft | Qt::AlignTop, lines, f.pixelSize());
        };
        double y = row.top() + M::openTop;
        song.title = wrapped(index.data(MagicNameRole).toString(), stageFont(M::titlePixels, true), QRectF(left, y, std::max(1.0, titleRight - left), text_fit::unbounded),
                             M::titleLines);
        y += std::max(M::titleLine, song.title.bounds.height()) + M::titleGap;
        song.artist = wrapped(index.data(MagicUsageRole).toString(), stageFont(M::artistPixels), QRectF(left, y, room, text_fit::unbounded), M::artistLines);
        y += std::max(M::artistLine, song.artist.bounds.height());
        if (const QString more = index.data(MagicMoreRole).toString(); !more.isEmpty()) {
            song.more = wrapped(more, stageFont(M::matchPixels), QRectF(left, y + M::matchGap, room, text_fit::unbounded), M::matchLines);
            y += M::matchGap + song.more.bounds.height();
        }
        song.height = std::max(double(closedHeight(MagicSong) - 2 * M::marginY), y + M::openBottom - row.top());
        return song;
    }
    // Returns the help's top below a row's top: the second line of a command
    // row, or under the name of an open choice row.
    static double helpTop(int kind) { return kind == MagicChoice ? MagicRow::choiceHelpTop : MagicRow::commandHelpTop; }
    // Returns the help's box in a row: from the text column to the right edge,
    // less the Tab key on a command row's second line. An open row keeps the
    // key's room whether or not it is the target, so its height does not
    // depend on the selection.
    static QRectF helpBox(const QRectF& row, int kind)
    {
        using M = MagicRow;
        const double left = M::commandText(row), right = row.right() - M::inset;
        const double key = kind == MagicCommand ? QFontMetricsF(stageFont(M::keyPixels, true)).horizontalAdvance(M::tabKey()) + 1 + M::gap : 0;
        return {left, row.top() + helpTop(kind), std::max(1.0, right - key - left), text_fit::unbounded};
    }
    // Returns the whole help, at the size of a closed row's help, over up to
    // eight lines; the shared fitting rule wraps it, preferring sentence ends.
    static text_fit::Fit openHelp(const QString& detail, const QRectF& box)
    {
        const QFont f = stageFont(MagicRow::helpPixels);
        return text_fit::fit(detail, f, box, Qt::AlignLeft | Qt::AlignTop, MagicRow::helpLines, f.pixelSize());
    }
};

// MagicPanel draws the panel behind the popup's content: a soft shadow and a
// rounded panel that fits its rows and unfolds upwards from the composer when
// it appears.
class MagicPanel final : public QWidget {
public:
    // The panel's margin at the sides and below the rounded panel, the
    // content's inset, the time needed to grow to its content, its corners,
    // its shadow (shadowLayers layers, each shadowInk dark, shadowDrop lower)
    // and the light line along its top (glossInset from the corners, glossDrop
    // down).
    static constexpr int side = 10, below = 9, inset = 6, growMs = 220, shadowLayers = 9;
    static constexpr double corner = 16, shadowDrop = 3, glossInset = 16, glossDrop = 1.5;
    static QColor shadowInk() { return QColor(0, 0, 0, 9); }
    static QColor glossInk() { return QColor(255, 255, 255, 16); }
    explicit MagicPanel(QWidget* parent) : QWidget(parent)
    {
        setAttribute(Qt::WA_NoSystemBackground); setAutoFillBackground(false);
        grow_.setDuration(growMs); grow_.setEasingCurve(Ease::settle());
        connect(&grow_, &QVariantAnimation::valueChanged, this, [this](const QVariant& value) { apply(value.toDouble()); });
        // The panel fades in and out through its "shown" share of its opacity
        // (showOpacity), and it is hidden once a fade-out ends.
        fade_.setEasingCurve(Ease::responseFade());
        connect(&fade_, &QVariantAnimation::valueChanged, this, [this](const QVariant& value) { showOpacity(this, QStringLiteral("shown"), value.toDouble()); });
        connect(&fade_, &QVariantAnimation::finished, this, [this] {
            if (hiding_) { grow_.stop(); setVisible(false); hiding_ = false; }
        });
    }
    // Sets the content area's natural height. The panel follows it, up to its
    // available room, with its own ease, or in the same frame when the content
    // is already easing (`following`, as with rows that open and close).
    void setContentHeight(int content, bool following = false)
    {
        const double target = std::clamp(double(content + 2 * inset), smallest, std::max(smallest, double(height() - below - 1)));
        if (std::abs(target - target_) < .5 && surface_ > 0) return;
        target_ = target;
        if (!isVisible() || (following && !hiding_)) { grow_.stop(); apply(target); return; }
        grow_.stop(); grow_.setStartValue(surface_); grow_.setEndValue(target); grow_.start();
    }
    // Showing fades the panel in while it unfolds, and hiding fades it out,
    // at the pace of an answer to the user's own input
    // (scene::Fade::responseSeconds).
    void setShown(bool shown)
    {
        if (shown == (isVisible() && !hiding_)) return;
        const double from = isVisible() ? opacityShare(this, QStringLiteral("shown")) : 0.0;
        showOpacity(this, QStringLiteral("shown"), from);
        if (shown && !isVisible()) {
            apply(std::max(smallest, target_ * unfoldsFrom)); setVisible(true);
            grow_.stop(); grow_.setStartValue(surface_); grow_.setEndValue(target_); grow_.start();
        }
        hiding_ = !shown;
        fade_.stop();
        fade_.setDuration(int(scene::Fade::responseSeconds * msPerSecond * std::abs((shown ? 1.0 : 0.0) - from)));
        fade_.setStartValue(from); fade_.setEndValue(shown ? 1.0 : 0.0);
        fade_.start();
    }
    QRectF surface() const { return {double(side), height() - below - surface_, double(width() - 2 * side), surface_}; }
protected:
    void resizeEvent(QResizeEvent* event) override
    {
        QWidget::resizeEvent(event);
        target_ = std::min(target_, std::max(smallest, double(height() - below - 1)));
        apply(std::min(surface_ > 0 ? surface_ : target_, target_));
    }
    void paintEvent(QPaintEvent*) override
    {
        const auto& palette = deskPalette();
        QPainter p(this); p.setRenderHint(QPainter::Antialiasing);
        const QRectF panel = surface();
        if (panel.height() < 2) return;
        p.setPen(Qt::NoPen);
        for (int i = shadowLayers; i >= 1; --i) {
            p.setBrush(shadowInk()); p.drawRoundedRect(panel.adjusted(-i, -i + shadowDrop, i, i + shadowDrop), corner + i, corner + i);
        }
        QLinearGradient fill(panel.topLeft(), panel.bottomLeft());
        fill.setColorAt(0, palette.surface); fill.setColorAt(1, palette.surfaceLow);
        p.setBrush(fill); p.setPen(QPen(palette.edge, 1)); p.drawRoundedRect(panel.adjusted(.5, .5, -.5, -.5), corner, corner);
        p.setPen(QPen(glossInk(), 1));
        p.drawLine(QPointF(panel.left() + glossInset, panel.top() + glossDrop), QPointF(panel.right() - glossInset, panel.top() + glossDrop));
    }
private:
    void apply(double value)
    {
        surface_ = std::max(0.0, value);
        // The content follows the surface in the same frame, not one event later.
        if (auto* box = layout()) {
            box->setContentsMargins(side + inset, int(std::round(height() - below - surface_)) + inset, side + inset, below + inset);
            box->activate();
        }
        setMask(QRegion(surface().toAlignedRect().adjusted(-side, -side, side, below)));
        update();
    }
    QVariantAnimation grow_;
    QVariantAnimation fade_;   // the panel's "shown" share of its opacity while it fades in or out
    // The panel's smallest height, and its height before the content's height
    // is known. It unfolds from the share of its height that leaves
    // scene::Fade::unfoldShare of the way to travel.
    static constexpr double smallest = 56, firstHeight = 120, unfoldsFrom = 1 - scene::Fade::unfoldShare;
    double surface_ = 0, target_ = firstHeight;
    bool hiding_ = false;   // fading out after setShown(false); hidden when the fade ends
};

// Colours of the desk console's rows, from the desk's one palette. The console
// is HTML in the chat transcript; these are its only colours.
struct ConsoleStyle {
    static inline const QString command = deskPalette().warm.name();
    static inline const QString arguments = deskPalette().text.name();
    static inline const QString muted = deskPalette().muted.name();
    static inline const QString text = deskPalette().consoleText.name();
    static inline const QString ok = deskPalette().ok.name();
    static inline const QString error = deskPalette().error.name();
    static inline const QString progress = deskPalette().accent.name();
    static inline const QString warning = deskPalette().warning.name();
};

// The request desk's layout, in pixels: its width; the title bar's and the
// body's margins and the body's spacing; the fixed heights of the DJ's
// presence, the composer, the action buttons and the key help, and the
// transcript's least height; the key help's spacing and its columns' shares.
// The Magic box popup is at most popupHeight high and ends where the
// transcript ends; its content is inset by popupMargin under an activity
// line activityHeight high, and its list scrolls resultStep pixels a step.
// The hint over an empty popup has at most hintLines lines, and the rows'
// height adds rowsSlack. The selected song's page has its margins and
// spacing, smaller below compactBelow, its title's and artist's heights, and
// the match text's most lines and smallest share. The notice keeps
// noticeInset from the transcript's edges; the transcript counts as at its
// end within atEnd pixels of it.
struct DeskLayout {
    static constexpr int width = 600, titleX = 21, titleY = 13, bodyX = 21, bodyTop = 19, bodyBottom = 10, spacing = 11;
    static constexpr int presenceHeight = 73, chatLeast = 175, composerHeight = 178, actionsHeight = 62, keysHeight = 73;
    static constexpr int keyColumnGap = 22, keyRowGap = 4, keyShare = 5, actionShare = 3;
    static constexpr int popupHeight = 340, popupMargin = 3, activityHeight = 3, resultStep = 23, hintLines = 6, rowsSlack = 4;
    static constexpr int pageX = 15, pageY = 13, compactPageY = 6, pageSpacing = 6, compactSpacing = 4, compactBelow = 230;
    static constexpr int titleHeight = 73, compactTitleHeight = 36, artistHeight = 36, matchLines = 14;
    static constexpr double matchShrink = .7;
    static constexpr int noticeInset = 8, atEnd = 8;
};
// The request desk's pace: the search's wait after typing, how often it polls
// a description search and the chat, how often its clocks tick, when the
// transcript returns to its end after a time without input, how long its
// scrolls take, and how many past scrolls its status keeps. A notice stays
// noticeBase plus noticePerChar per character, from noticeShortest to
// noticeLongest. A request to the party service is abandoned after
// requestTimeoutMs, and the cancellation of a search after cancelTimeoutMs.
struct DeskPace {
    static constexpr int searchDelayMs = 330, descriptionPollMs = 1500, chatPollMs = 1500, tickMs = 250, idleReturnMs = 120000;
    static constexpr int followMs = 450, layoutFollowMs = 220, idleScrollMs = 800, keptScrolls = 16;
    static constexpr int noticeBase = 4000, noticePerChar = 45, noticeShortest = 6000, noticeLongest = 14000;
    static constexpr int requestTimeoutMs = 12000, cancelTimeoutMs = 3000;
};
// The limits of the request desk. The service bounds the desk's requests: it
// publishes its bounds in its state (limits.guestInput, from
// booth/service/limits.py) and enforces them, and the desk reads them there
// (RequestDesk::setGuestInput). The service bounds a match's reasoning and its
// sources too: it refuses a match whose words or sources exceed its bounds, so
// the desk shows them as they come. The desk shows up to mostResults songs,
// downloads resultDownloads covers at a time and keeps cachedResultCovers of
// them, lists at most mostSources of a match's sources, and shows a failure's
// detail of at most longestDetail. The console keeps a command line of at most
// longestLine characters, output lines of at most longestOutput, mostNotes
// notes, mostHistory commands, the last keptJobs runs in its handover and
// statusHistory of the history in status; its history command shows
// shownHistory lines unless asked for another count. A draft with
// conversationSpaces spaces or more is taken as a message to the DJ and not as
// a song search.
struct DeskLimits {
    static constexpr int mostResults = 20, resultDownloads = 2, cachedResultCovers = 24;
    static constexpr int mostSources = 4, longestDetail = 800;
    static constexpr int longestLine = 400, longestOutput = 600, mostNotes = 120, mostHistory = 200, keptJobs = 40, statusHistory = 20, shownHistory = 15;
    static constexpr int conversationSpaces = 8;
};
// The booth's wait texts, in one table: the words shown by the desk, the
// console and the stage while a command is being confirmed, a reply is awaited
// or content is read. A wait text is shown only through a wait
// (scene::Fade::Wait, ShownWait): the text fades in once the wait has lasted,
// so a short wait leaves the screen as it was until the outcome replaces its
// content. Status lists the table (waits.words), and booth/tests/test_stage.py
// checks that every wait text in this file comes from this table and is
// written only here.
namespace WaitWords {
inline const QString sendingRequest = QStringLiteral("Šaljem pjesmu i posvetu…");
inline const QString sendingToSpotify = QStringLiteral("Šaljem Spotifyju…");
inline const QString findingNext = QStringLiteral("Tražim sljedeću pjesmu…");
inline const QString goingBack = QStringLiteral("Vraćam pjesmu…");
inline const QString jobRunning = QStringLiteral("radi već %1");
inline const QString jobSlow = QStringLiteral("još bez odgovora nakon %1");
inline const QString checkingPlayback = QStringLiteral("Provjeravam promjenu reprodukcije…");
inline const QString spotifyAway = QStringLiteral("Spotify nije povezan.");
inline const QString freshSpotify = QStringLiteral("Čekam svježe stanje Spotifyja.");
inline const QString spotifyLoading = QStringLiteral("Spotify učitava pjesmu.");
inline const QString positionUnconfirmed = QStringLiteral("Položaj i stanje pjesme još nisu potvrđeni.");
inline const QString exactTrack = QStringLiteral("Čekam točnu pjesmu i uređaj.");
inline const QString needsLocalDj = QStringLiteral("Kontrola treba privatnu lokalnu DJ vezu.");
inline const QString confirmedTrackAndSpotify = QStringLiteral("Čekam potvrđenu pjesmu i Spotify vezu.");
inline const QString loadingLyrics = QStringLiteral("Učitavam stihove ove pjesme…");
inline const QString freshStateForLyrics = QStringLiteral("Čekam svježe stanje za čitanje stihova.");
inline const QString confirmedCurrentTrack = QStringLiteral("Čekam potvrđenu trenutnu pjesmu.");
inline const QString spotifyAwayForLyrics = QStringLiteral("Spotify nije povezan. Čekam stanje pjesme.");
inline const QString songPosition = QStringLiteral("Čekam položaj pjesme");
inline const QString waitingForSong = QStringLiteral("Čekamo pjesmu");
inline const QString waitingForPosition = QStringLiteral("Čekamo položaj pjesme");
inline QStringList all()
{
    return {sendingRequest, sendingToSpotify, findingNext, goingBack, jobRunning, jobSlow, checkingPlayback, spotifyAway, freshSpotify,
            spotifyLoading, positionUnconfirmed, exactTrack, needsLocalDj, confirmedTrackAndSpotify, loadingLyrics, freshStateForLyrics,
            confirmedCurrentTrack, spotifyAwayForLyrics, songPosition, waitingForSong, waitingForPosition};
}
} // namespace WaitWords

// One way to show a wait in a widget: the wait (scene::Fade::Wait) and its
// words, kept while the wait fades out after it ends. advance() takes the
// current words, or an empty string between waits, and returns whether the
// wait moved (scene::Fade::Wait::advance).
class ShownWait {
public:
    bool advance(const QString& words, double elapsed)
    {
        if (!words.isEmpty()) words_ = words;
        const bool moved = wait_.advance(!words.isEmpty(), elapsed);
        if (words.isEmpty() && wait_.hidden()) words_.clear();
        return moved;
    }
    const scene::Fade::Wait& wait() const { return wait_; }
    QString words() const { return wait_.hidden() ? QString() : words_; }
    QJsonObject status() const
    {
        return {{QStringLiteral("lastedSeconds"), wait_.lasted()}, {QStringLiteral("thresholdSeconds"), scene::Fade::waitSeconds},
                {QStringLiteral("shown"), wait_.shown()}, {QStringLiteral("strength"), wait_.value()}, {QStringLiteral("words"), words()}};
    }
private:
    scene::Fade::Wait wait_;
    QString words_;
};
// Shows a wait's words in a label at the wait's strength, through an opacity
// effect that is on only while the words are partly shown. Returns true while
// the wait shows its words.
inline bool presentWait(QLabel* label, const ShownWait& wait)
{
    if (!label) return false;
    const QString words = wait.words();
    showLook(label, {.text = words});
    const double strength = wait.wait().value();
    showOpacity(label, QStringLiteral("wait"), strength);
    return strength > 0 && !words.isEmpty();
}

// PressedRow lets a double click run the popup row under its first press, when
// that row leaves a whole command. The first press puts the row's command into
// the box, the box lists the rows again, and the popup shrinks or grows with
// them, so the double click's second press may land on another row or outside
// the popup. Qt delivers that press and the double click to the widget under
// the pointer, so from the first press until the double click this filter
// watches the whole application. A left press within Qt's double-click
// interval and distance of the first (QStyleHints) is the double click's
// second press, and the double click after it runs the pressed row; the filter
// takes both, wherever they land. Any other press or double click ends the
// watch and is delivered as usual.
class PressedRow final : public QObject {
public:
    PressedRow(std::function<void(const QString&)> run, QObject* parent) : QObject(parent), run_(std::move(run)) {}
    ~PressedRow() override { qApp->removeEventFilter(this); }
    // Records a left press in the popup: on a row that leaves the whole
    // command `line`, or on another row with an empty line.
    void press(const QString& line, const QMouseEvent* event)
    {
        line_ = line; at_ = event->globalPosition(); time_ = event->timestamp();
        if (line_.isEmpty()) qApp->removeEventFilter(this); else qApp->installEventFilter(this);
    }
    // Returns the whole command to be run by a double click now, or an empty
    // string.
    QString line() const { return line_; }
protected:
    bool eventFilter(QObject*, QEvent* event) override
    {
        if (event->type() != QEvent::MouseButtonPress && event->type() != QEvent::MouseButtonDblClick) return false;
        const auto* mouse = static_cast<QMouseEvent*>(event);
        const auto* hints = QGuiApplication::styleHints();
        const QPointF moved = mouse->globalPosition() - at_;
        const double distance = hints->mouseDoubleClickDistance();
        const bool paired = !line_.isEmpty() && mouse->button() == Qt::LeftButton && mouse->timestamp() >= time_
            && mouse->timestamp() - time_ < quint64(hints->mouseDoubleClickInterval())
            && std::abs(moved.x()) <= distance && std::abs(moved.y()) <= distance;
        if (!paired) { line_.clear(); qApp->removeEventFilter(this); return false; }
        if (event->type() == QEvent::MouseButtonDblClick) {
            const QString line = std::exchange(line_, QString());
            qApp->removeEventFilter(this);
            run_(line);
        }
        return true;
    }
private:
    std::function<void(const QString&)> run_;
    QString line_;
    QPointF at_;
    quint64 time_ = 0;
};

class RequestDesk final : public QDockWidget {
public:
    // The transcript's links that act when clicked. The click handler, the
    // cursor scope (through the chat's partyClickableLinkSchemes property) and
    // chatLink read this list; a work mark's link only shows a tooltip.
    static const QStringList& clickableChatSchemes()
    {
        static const QStringList schemes{QStringLiteral("recall"), QStringLiteral("job"), QStringLiteral("insert")};
        return schemes;
    }
    // Builds every link in the transcript. A link that acts when clicked is
    // not underlined; a link that only shows a tooltip gets a dotted underline
    // in its own colour, set through text-underline-style, the property read
    // by Qt's HTML import.
    static QString chatLink(const QString& scheme, const QString& target, const QString& style, const QString& text)
    {
        const QString decoration = clickableChatSchemes().contains(scheme) ? QStringLiteral("text-decoration:none")
                                                                           : QStringLiteral("text-underline-style:dotted");
        return QStringLiteral("<a href='%1:%2' style='%3;%4'>%5</a>").arg(scheme, target, style, decoration, text);
    }
    // `console` is the console state kept by the previous stage generation in
    // its handover entry (consoleState()).
    RequestDesk(QMainWindow* window, const QString& baseUrl, party::Commands* commands, const QJsonObject& console)
        : QDockWidget(QStringLiteral("Pjesme i razgovor s DJ-em"), window), base_(baseUrl), commands_(commands)
    {
        setObjectName(QStringLiteral("partyRequestPanel"));
        setAllowedAreas(Qt::RightDockWidgetArea);
        setFeatures(QDockWidget::NoDockWidgetFeatures);
        setFixedWidth(DeskLayout::width);
        showLook(this, {.sheet = QStringLiteral(
            "QDockWidget,QLabel,QLineEdit,QPlainTextEdit,QListWidget,QTextBrowser,QPushButton { font:%1px 'DejaVu Sans'; }"
            "QDockWidget { color:%3; background:%4; }"
            "QDockWidget::title { background:%5; padding:15px; }"
            "QWidget#partyDeskBody { background:%4; }"
            "QLabel { color:%6; }"
            "QLineEdit,QPlainTextEdit,QListWidget,QTextBrowser,QLabel#partySuggestionHint,QWidget#partySelectedSong { background:%7; color:%3; border:1px solid %8; border-radius:10px; padding:11px; }"
            "QListWidget#partyResults,QLabel#partySuggestionHint,QWidget#partySelectedSong,QStackedWidget#partySuggestionPages { background:transparent; border:0; padding:0; }"
            "QLabel#partySuggestionHint { color:#aebcce; padding:14px 18px; }"
            "QLabel#partySelectedTitle { color:%9; font-weight:600; }"
            "QLabel#partySelectedArtist { color:%10; }"
            "QLabel#partySelectedMatch { color:%11; }"
            "QPushButton#partyCancelSong { background:transparent; color:#d6e1ef; border:1px solid #3c4b63; font-weight:400; font-size:%2px; }"
            "QPushButton#partyCancelSong:hover { border-color:%12; color:#ffffff; background:transparent; }"
            "QLineEdit:focus,QPlainTextEdit:focus { border-color:%11; }"
            "QScrollBar:vertical { background:%14; border:0; }"
            "QScrollBar::handle:vertical { background:%15; border-radius:4px; }"
            "QScrollBar::handle:vertical:hover { background:#d4efff; }"
            "QPushButton { background:%13; color:#121725; border:0; border-radius:10px; padding:14px; font-weight:600; }"
            "QPushButton#partyDescribeButton,QPushButton#partyDraftButton { background:#234250; color:#ddf8ff; font-size:%2px; }"
            "QPushButton:disabled { background:#364258; color:#9ba9be; }"
            "QPushButton#partyDescribeButton:disabled,QPushButton#partyDraftButton:disabled { background:#263545; color:#91a0b5; }"
            "QPushButton:hover { background:#ffad72; }")
            .arg(UiMetrics::body).arg(UiMetrics::secondary)
            .arg(StageInk::words().name(), deskPalette().dock.name(), deskPalette().titleBar.name(), deskPalette().label.name(),
                 deskPalette().field.name(), deskPalette().fieldEdge.name(), deskPalette().text.name())
            .arg(deskPalette().muted.name(), deskPalette().accent.name(), deskPalette().warm.name(), StageInk::warm(QString()).name())
            .arg(deskPalette().scrollGroove.name(), deskPalette().scrollHandle.name())});
        auto* titleBar = new QWidget(this); titleBar->setObjectName(QStringLiteral("partyDeskTitleBar"));
        showLook(titleBar, {.sheet = QStringLiteral("QWidget#partyDeskTitleBar { background:%1; }").arg(deskPalette().titleBar.name())});
        auto* titleLayout = new QHBoxLayout(titleBar); titleLayout->setContentsMargins(DeskLayout::titleX, DeskLayout::titleY, DeskLayout::titleX, DeskLayout::titleY);
        title_ = new FitLabel(titleBar); title_->setObjectName(QStringLiteral("partyDeskTitle"));
        showLook(title_, {.text = QStringLiteral("Razgovor s DJ-em")}); titleLayout->addWidget(title_, 1);
        onlineBadge_ = new FitLabel(titleBar); onlineBadge_->setObjectName(QStringLiteral("partyDjOnlineBadge"));
        onlineBadge_->setAlignment(Qt::AlignRight | Qt::AlignVCenter); titleLayout->addWidget(onlineBadge_);
        setTitleBarWidget(titleBar); presenceClock_.start(); updateDjPresence();
        auto* body = new QWidget(this); body->setObjectName(QStringLiteral("partyDeskBody"));
        using L = DeskLayout;
        auto* layout = new QVBoxLayout(body); layout->setContentsMargins(L::bodyX, L::bodyTop, L::bodyX, L::bodyBottom); layout->setSpacing(L::spacing);
        // Every editable field's caret blinks on the scene's frame clock
        // (FrameCarets, widget_looks.h), stepped in stepFrame.
        carets_ = new FrameCarets(this);
        name_ = carets_->add(new QLineEdit(body)); name_->setObjectName(QStringLiteral("partyName"));
        name_->setPlaceholderText(QStringLiteral("Tvoje ime (po želji)"));
        QSettings settings(QStringLiteral("qtra"), QStringLiteral("party"));
        guestId_ = settings.value(QStringLiteral("guestId")).toString();
        if (guestId_.isEmpty()) { guestId_ = uuid(); settings.setValue(QStringLiteral("guestId"), guestId_); }
        composerId_ = uuid();
        showLook(name_, {.text = settings.value(QStringLiteral("name"), QStringLiteral("Laptop")).toString()});
        connect(name_, &QLineEdit::editingFinished, this, [this] {
            QSettings(QStringLiteral("qtra"), QStringLiteral("party")).setValue(QStringLiteral("name"), name_->text().trimmed());
        });
        layout->addWidget(name_);
        presence_ = new FitLabel(body, 2); showLook(presence_, {.text = presenceWords_}); layout->addWidget(presence_);
        presence_->setObjectName(QStringLiteral("partyDjPresence"));
        presence_->setFixedHeight(L::presenceHeight); presence_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        chat_ = new QTextBrowser(body); chat_->setObjectName(QStringLiteral("partyChat"));
        chat_->setOpenLinks(false);
        chat_->setProperty("partyClickableLinkSchemes", clickableChatSchemes());
        connect(chat_, &QTextBrowser::anchorClicked, this, [this](const QUrl& url) {
            if (!clickableChatSchemes().contains(url.scheme())) return;
            if (url.scheme() == QStringLiteral("recall") && url.path().toLongLong() == lastSentId_) recallMessage();
            // A console job's line, or a command shown in the console, goes
            // back into the Magic box for editing.
            if (url.scheme() == QStringLiteral("job")) if (const auto* job = consoleJob(url.path().toULongLong())) putInComposer(job->line);
            if (url.scheme() == QStringLiteral("insert")) putInComposer(QUrl::fromPercentEncoding(url.path().toUtf8()));
        });
        chat_->setOpenExternalLinks(false); chat_->setMinimumHeight(L::chatLeast); layout->addWidget(chat_, 1);
        chat_->verticalScrollBar()->setObjectName(QStringLiteral("partyChatScroll"));
        chatScroll_ = new QPropertyAnimation(chat_->verticalScrollBar(), QByteArrayLiteral("value"), this);
        chatScroll_->setObjectName(QStringLiteral("partyChatScrollAnimation"));
        chatScroll_->setEasingCurve(Ease::scrollToNew());
        connect(chatScroll_, &QAbstractAnimation::stateChanged, this, [this](QAbstractAnimation::State state, QAbstractAnimation::State) {
            if (state != QAbstractAnimation::Stopped || chatScrollRuns_.empty() || chatScrollRuns_.back().ended >= 0) return;
            auto& run = chatScrollRuns_.back();
            run.ended = consoleClock_.elapsed(); run.reached = chat_->verticalScrollBar()->value();
            run.outcome = chatScroll_->currentTime() >= chatScroll_->duration() ? QStringLiteral("finished")
                : chatScrollStop_.isEmpty() ? QStringLiteral("stopped") : chatScrollStop_;
        });
        connect(chat_->verticalScrollBar(), &QScrollBar::rangeChanged, this, [this](int, int) {
            // QTextBrowser can finish laying out new paragraphs after setHtml.
            // Keep following that later extent until the reader interacts.
            if (followingBottom_) animateChatToBottom(DeskPace::layoutFollowMs, QStringLiteral("layout"));
        });
        suggestionArea_ = new MagicPanel(body); auto* suggestionArea = suggestionArea_;
        suggestionArea->setObjectName(QStringLiteral("partySuggestions"));
        suggestionArea->setFixedHeight(L::popupHeight); suggestionArea->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        auto* suggestionLayout = new QVBoxLayout(suggestionArea); suggestionLayout->setContentsMargins(L::popupMargin, L::popupMargin, L::popupMargin, L::popupMargin); suggestionLayout->setSpacing(0);
        searchActivity_ = new QProgressBar(suggestionArea); searchActivity_->setObjectName(QStringLiteral("partySearchActivity"));
        searchActivity_->setTextVisible(false); searchActivity_->setFixedHeight(L::activityHeight); searchActivity_->setRange(0, 1); searchActivity_->setValue(0);
        showLook(searchActivity_, {.sheet = QStringLiteral("QProgressBar { background:transparent; border:0; border-radius:1px; margin:0 14px; }"
                                                      " QProgressBar::chunk { background:%1; border-radius:1px; }").arg(deskPalette().accent.name())});
        suggestionLayout->addWidget(searchActivity_);
        suggestions_ = new QStackedWidget(suggestionArea); suggestions_->setObjectName(QStringLiteral("partySuggestionPages"));
        suggestions_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Expanding); suggestionLayout->addWidget(suggestions_, 1);
        results_ = new MagicList(suggestions_); results_->setObjectName(QStringLiteral("partyResults"));
        results_->setItemDelegate(new MagicDelegate(results_)); results_->setFrameShape(QFrame::NoFrame);
        // The list's own sheet outranks the desk's general scroll bar rules.
        showLook(results_, {.sheet = QStringLiteral(
            "QScrollBar:vertical { background:transparent; width:9px; margin:6px 2px 6px 0; border:0; }"
            "QScrollBar::handle:vertical { background:#334259; border-radius:3px; min-height:36px; }"
            "QScrollBar::handle:vertical:hover { background:%1; }"
            "QScrollBar::add-line:vertical,QScrollBar::sub-line:vertical { height:0; border:0; background:transparent; }"
            "QScrollBar::add-page:vertical,QScrollBar::sub-page:vertical { background:transparent; }").arg(deskPalette().muted.name())});
        results_->viewport()->setAutoFillBackground(false);
        results_->setWordWrap(false); results_->setTextElideMode(Qt::ElideRight);
        results_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        results_->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
        results_->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel); results_->verticalScrollBar()->setSingleStep(L::resultStep);
        results_->setMouseTracking(true);
        // A row that opens changes the rows' height, and the panel follows
        // that height.
        results_->layoutChanged = [this] { updateSuggestionOverlay(); };
        suggestions_->addWidget(results_);
        suggestionHint_ = new FitLabel(suggestions_, L::hintLines); suggestionHint_->setObjectName(QStringLiteral("partySuggestionHint"));
        suggestionHint_->setAlignment(Qt::AlignCenter); suggestionHint_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
        suggestions_->addWidget(suggestionHint_);
        selectedPage_ = new QWidget(suggestions_); selectedPage_->setObjectName(QStringLiteral("partySelectedSong"));
        auto* selectedLayout = new QVBoxLayout(selectedPage_); selectedLayout->setContentsMargins(L::pageX, L::pageY, L::pageX, L::pageY); selectedLayout->setSpacing(L::pageSpacing);
        selectedTitle_ = new FitLabel(selectedPage_, 2); selectedTitle_->setObjectName(QStringLiteral("partySelectedTitle"));
        selectedTitle_->setFixedHeight(L::titleHeight);
        selectedTitle_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed); selectedLayout->addWidget(selectedTitle_);
        selectedArtist_ = new FitLabel(selectedPage_, 2); selectedArtist_->setObjectName(QStringLiteral("partySelectedArtist"));
        selectedArtist_->setFixedHeight(L::artistHeight);
        selectedArtist_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed); selectedLayout->addWidget(selectedArtist_);
        // How a description matched the selected song, in the page itself; it
        // takes the room between the artist and the button, and the fitting
        // rule shrinks it there before it cuts a word.
        selectedMatch_ = new FitLabel(selectedPage_, L::matchLines, L::matchShrink); selectedMatch_->setObjectName(QStringLiteral("partySelectedMatch"));
        selectedMatch_->setAlignment(Qt::AlignLeft | Qt::AlignTop);
        selectedMatch_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored); selectedMatch_->hide();
        // The match text takes any extra room; when the match text is hidden,
        // the spacer takes it.
        selectedLayout->addWidget(selectedMatch_, 1);
        selectedLayout->addStretch();
        cancelSong_ = new QPushButton(QStringLiteral("Odustani od pjesme"), selectedPage_);
        cancelSong_->setObjectName(QStringLiteral("partyCancelSong")); selectedLayout->addWidget(cancelSong_);
        suggestions_->addWidget(selectedPage_);
        message_ = carets_->add(new QPlainTextEdit(body)); message_->setObjectName(QStringLiteral("partyMessage"));
        message_->setPlaceholderText(QStringLiteral("Magic box: pjesma, izvođač, poruka DJ-u ili /naredba…"));
        message_->setLineWrapMode(QPlainTextEdit::WidgetWidth); message_->setTabChangesFocus(true);
        message_->installEventFilter(this);
        message_->setFixedHeight(L::composerHeight); layout->addWidget(message_);
        auto* actions = new QWidget(body); actions->setObjectName(QStringLiteral("partyMessageActions")); actions->setFixedHeight(L::actionsHeight);
        auto* actionLayout = new QHBoxLayout(actions); actionLayout->setContentsMargins(0, 0, 0, 0); actionLayout->setSpacing(L::spacing);
        describe_ = new QPushButton(QStringLiteral("Traži po opisu"), actions); describe_->setObjectName(QStringLiteral("partyDescribeButton"));
        alternate_ = new QPushButton(QStringLiteral("Vrati skicu"), actions); alternate_->setObjectName(QStringLiteral("partyDraftButton"));
        for (auto* button : {describe_, alternate_}) { button->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Expanding); actionLayout->addWidget(button, 1); }
        layout->addWidget(actions);
        send_ = new QPushButton(QStringLiteral("Pošalji poruku (Enter)"), body); send_->setObjectName(QStringLiteral("partySendButton")); layout->addWidget(send_);
        // The Magic box's keys, each with its action, in two columns below the
        // send button: the key in the accent, and the action in the label
        // colour.
        magicHelp_ = new QWidget(body); magicHelp_->setObjectName(QStringLiteral("partyMagicHelp"));
        magicHelp_->setFixedHeight(L::keysHeight); magicHelp_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        auto* keyGrid = new QGridLayout(magicHelp_); keyGrid->setContentsMargins(0, 0, 0, 0);
        keyGrid->setHorizontalSpacing(L::keyColumnGap); keyGrid->setVerticalSpacing(L::keyRowGap);
        for (std::size_t i = 0; i < keys_.size(); ++i) {
            keys_[i] = new FitLabel(magicHelp_); keys_[i]->setObjectName(QStringLiteral("partyMagicKey%1").arg(i + 1));
            showLook(keys_[i], {.sheet = QStringLiteral("font-size:%1px;").arg(UiMetrics::small)});
            keys_[i]->setAlignment(Qt::AlignLeft | Qt::AlignVCenter); keys_[i]->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
            keyGrid->addWidget(keys_[i], int(i % 2), int(i / 2));
        }
        keyGrid->setColumnStretch(0, L::keyShare); keyGrid->setColumnStretch(1, L::actionShare);
        layout->addWidget(magicHelp_);
        searchDelay_.setSingleShot(true); searchDelay_.setInterval(DeskPace::searchDelayMs);
        connect(message_, &QPlainTextEdit::textChanged, this, [this] { composerChanged(); });
        connect(&searchDelay_, &QTimer::timeout, this, [this] { search(); });
        connect(results_, &QListWidget::itemSelectionChanged, this, [this] { chooseSong(); });
        connect(cancelSong_, &QPushButton::clicked, this, [this] { cancelSong(); });
        connect(send_, &QPushButton::clicked, this, [this] { sendMagic(); });
        connect(describe_, &QPushButton::clicked, this, [this] { beginDescription(); });
        connect(alternate_, &QPushButton::clicked, this, [this] { restoreAlternateDraft(); });
        descriptionPoll_.setInterval(DeskPace::descriptionPollMs);
        connect(&descriptionPoll_, &QTimer::timeout, this, [this] { pollDescription(); });
        // The notice shows its whole message at its own size; only a message
        // taller than the chat area is cut.
        notice_ = new FitLabel(body, 1000, 1); notice_->setObjectName(QStringLiteral("partyNotice"));
        notice_->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
        notice_->setAttribute(Qt::WA_TransparentForMouseEvents);
        showLook(notice_, {.sheet = QStringLiteral("background:#1d3446; color:#e7f8ff; border:1px solid #6bafc6; border-radius:10px; padding:9px; font-size:%1px;").arg(UiMetrics::secondary)});
        notice_->hide(); noticeDismiss_.setSingleShot(true); noticeDismiss_.setInterval(DeskPace::noticeShortest);
        connect(&noticeDismiss_, &QTimer::timeout, notice_, &QWidget::hide);
        for (QWidget* control : std::array<QWidget*, 13>{name_, message_, message_->viewport(), chat_, chat_->viewport(),
                                chat_->verticalScrollBar(), results_, results_->viewport(), results_->verticalScrollBar(), send_, cancelSong_, describe_, alternate_})
        {
            control->installEventFilter(this);
        }
        pressedRow_ = new PressedRow([this](const QString& line) { runWholeCommand(line); }, this);
        idleClock_.start(); deskTick_.start();
        registerDeskCommands();
        history_ = settings.value(QStringLiteral("commandHistory")).toStringList();
        consoleClock_.start(); restoreConsole(console); connectConsole();
        updateComposerMode(); composerChanged();
        setWidget(body);
        chatPoll_.setInterval(DeskPace::chatPollMs);
        connect(&chatPoll_, &QTimer::timeout, this, [this] { fetchChat(); });
        connect(this, &QDockWidget::visibilityChanged, this, [this](bool visible) {
            if (visible) {
                chatPoll_.start(); fetchChat(); message_->setFocus();
                QTimer::singleShot(0, this, [this] { updateSuggestionOverlay(); });
            }
            else chatPoll_.stop();
        });
        window->addDockWidget(Qt::RightDockWidgetArea, this); hide();
    }
    ~RequestDesk() override
    {
        // The popup's list outlives this destructor's body, and its layout
        // callback refers to the desk, so the callback is cleared.
        results_->layoutChanged = nullptr;
        // The double click's watch refers to the desk and filters the whole
        // application, so it is deleted here.
        delete pressedRow_; pressedRow_ = nullptr;
        if (commands_) commands_->clearConsole(this);
        cancelSearch(); cancelResultArtwork();
        // The base classes' teardown would otherwise reach the desk's handlers:
        // the dock hides (visibilityChanged stops chatPoll_), the transcript's
        // scroll range changes (a follow scroll is pushed into chatScrollRuns_),
        // a running scroll stops, the focused name field finishes editing.
        cutConnectionsInto(this);
        chatScroll_->stop();
    }
    void setBase(const QString& url)
    {
        const QUrl next(url);
        if (next == base_) return;
        invalidateSearchIntent(); ++serviceGeneration_; chatBusy_ = false;
        base_ = next; cursor_.clear(); messages_ = {}; messageIds_.clear(); messageWork_ = {}; workPresentation_ = {}; chatFetches_ = 0;
        presenceExpiryWatermark_ = 0; presenceWatermarkDeadline_ = 0;
        observeDjPresence({});
        withdrawnIds_.clear(); lastSentId_ = 0; recallBusy_ = false; alternateDraft_ = {}; cancelDescription(); ++searchVersion_;
        clearSearchResults();
        stopChatScroll(QStringLiteral("reset")); followingBottom_ = false; showLook(chat_, {.html = QString()});
        if (isVisible()) fetchChat();
    }
    // Sets the service's bounds on a guest's input, as published in its state
    // (limits.guestInput, defined in booth/service/limits.py). The stage
    // passes them here from every state read by it. Until a state has provided
    // them, every bound reads as missing, and the desk does not send the
    // fields covered by the bounds.
    void setGuestInput(const QJsonObject& bounds)
    {
        if (bounds == guestInput_) return;
        guestInput_ = bounds;
        const int longestName = guestBound("name", "longest");
        // QLineEdit's own default maximum length, in effect no limit for a
        // guest's typing.
        constexpr int lineEditDefault = 32767;
        name_->setMaxLength(longestName > 0 ? longestName : lineEditDefault);
        updateComposerMode();
    }
    // Returns a bound of one field, or -1 when the service has not published
    // it.
    int guestBound(const char* field, const char* bound) const
    {
        const auto value = guestInput_.value(QLatin1String(field)).toObject().value(QLatin1String(bound));
        return value.isDouble() && value.toDouble() >= 0 && value.toDouble() == std::floor(value.toDouble()) ? value.toInt() : -1;
    }
    bool describable(const QString& words) const
    {
        const int shortest = guestBound("description", "shortest"), longest = guestBound("description", "longest");
        return shortest >= 0 && longest >= 0 && words.size() >= shortest && words.size() <= longest;
    }
    static QString boundsMissing() { return QStringLiteral("Servis još nije javio koliko teksta prima; pokušaj kad stigne njegovo stanje."); }
    QJsonObject status() const
    {
        int thumbnails = 0;
        for (int i = 0; i < results_->count(); ++i) if (results_->item(i)->data(Qt::UserRole + 1).toBool()) ++thumbnails;
        const auto rect = [](const QWidget* widget) {
            const QRect r = widget->geometry();
            return QJsonObject{{QStringLiteral("x"), r.x()}, {QStringLiteral("y"), r.y()},
                               {QStringLiteral("width"), r.width()}, {QStringLiteral("height"), r.height()}};
        };
        const QJsonObject bounds{{QStringLiteral("partyRequestPanel"), rect(this)},
            {QStringLiteral("partySuggestions"), rect(suggestionArea_)}, {QStringLiteral("partyChat"), rect(chat_)},
            {QStringLiteral("partyMessage"), rect(message_)}, {QStringLiteral("partyMagicHelp"), rect(magicHelp_)},
            {QStringLiteral("partySendButton"), rect(send_)}};
        return {{QStringLiteral("panelVisible"), isVisible()}, {QStringLiteral("chatCount"), messages_.size()},
                {QStringLiteral("panelBounds"), bounds}, {QStringLiteral("guestInput"), guestInput_},
                {QStringLiteral("selectedCancelFits"), selectedPage_->rect().contains(cancelSong_->geometry())},
                {QStringLiteral("processingCount"), activeWorkCount()}, {QStringLiteral("workStates"), workStates()},
                {QStringLiteral("lastSentMessageId"), lastSentId_}, {QStringLiteral("recallBusy"), recallBusy_},
                {QStringLiteral("alternateDraftAvailable"), !alternateDraft_.isEmpty()},
                {QStringLiteral("descriptionId"), descriptionId_}, {QStringLiteral("descriptionStatus"), descriptionStatus_},
                {QStringLiteral("searchArtwork"), QJsonObject{{QStringLiteral("loaded"), thumbnails},
                    {QStringLiteral("active"), resultArtReplies_.size()}, {QStringLiteral("cached"), resultArtCache_.size()}}},
                {QStringLiteral("searchIntent"), searchIntent()}, {QStringLiteral("automaticSearchIntent"), automaticSearchIntent()},
                {QStringLiteral("djPresence"), djPresence()},
                {QStringLiteral("chatQuietMs"), idleClock_.elapsed()}, {QStringLiteral("chatIdleReturnMs"), DeskPace::idleReturnMs},
                {QStringLiteral("chatQuietCause"), quietCause_}, {QStringLiteral("chatQuietRestarts"), qint64(quietRestarts_)},
                {QStringLiteral("chatScrolls"), chatScrollStatus()},
                {QStringLiteral("transcript"), QJsonObject{{QStringLiteral("renders"), qint64(transcriptRenders_)},
                    {QStringLiteral("sameHtml"), qint64(transcriptSameHtml_)}, {QStringLiteral("writes"), qint64(transcriptWrites_)}}},
                {QStringLiteral("composerCursorPixels"), message_->viewport()->cursor().pixmap().width()},
                {QStringLiteral("searchCount"), results_->count()}, {QStringLiteral("panelNotice"), notice_->text()},
                {QStringLiteral("panelNoticeVisible"), notice_->isVisible()},
                {QStringLiteral("panelBottomGap"), widget()->height() - magicHelp_->geometry().bottom() - 1},
                {QStringLiteral("composerMode"), selectedTrack_.isEmpty() ? QStringLiteral("message") : QStringLiteral("dedication")},
                {QStringLiteral("suggestionState"), suggestionState_}, {QStringLiteral("selectedTrack"), text(selectedTrack_, "title")},
                {QStringLiteral("commands"), commandStatus()}, {QStringLiteral("console"), consoleStatus()},
                {QStringLiteral("carets"), carets_->status()}};
    }
    QJsonObject draft() const
    {
        auto result = editorDraft();
        result.insert(QStringLiteral("guestId"), guestId_);
        result.insert(QStringLiteral("composerId"), composerId_);
        result.insert(QStringLiteral("draftRevision"), static_cast<qint64>(draftRevision_));
        result.insert(QStringLiteral("editorMode"), selectedTrack_.isEmpty() ? QStringLiteral("message") : QStringLiteral("dedication"));
        result.insert(QStringLiteral("lastSentMessageId"), lastSentId_);
        result.insert(QStringLiteral("alternateDraft"), alternateDraft_);
        result.insert(QStringLiteral("alternateDraftLabel"), alternateLabel_);
        if (descriptionActive_) result.insert(QStringLiteral("description"),
            QJsonObject{{QStringLiteral("text"), descriptionText_}, {QStringLiteral("requestId"), descriptionRequestId_}});
        return result;
    }
    QJsonObject editorDraft() const
    {
        const auto cursor = message_->textCursor();
        return {{QStringLiteral("text"), message_->toPlainText()}, {QStringLiteral("cursor"), cursor.position()},
                {QStringLiteral("anchor"), cursor.anchor()}, {QStringLiteral("query"), savedQuery_},
                {QStringLiteral("queryCursor"), savedQueryCursor_}, {QStringLiteral("queryAnchor"), savedQueryAnchor_},
                {QStringLiteral("selectedTrack"), selectedTrack_}};
    }
    void showNotice(const QString& words) { setNotice(words); }
    // Returns the fit of each desk text, by name, for the stage's status: the
    // labels, the Magic box keys, the notice and the popup's rows; hidden
    // texts are left out.
    QJsonObject textRecords() const
    {
        QJsonObject result = results_->textRecords();
        const auto note = [&](const QString& name, const FitLabel* label) {
            if (const auto record = label->record(); !record.isEmpty()) result.insert(name, record);
        };
        note(QStringLiteral("desk.title"), title_); note(QStringLiteral("desk.online"), onlineBadge_);
        note(QStringLiteral("desk.presence"), presence_); note(QStringLiteral("desk.hint"), suggestionHint_);
        note(QStringLiteral("desk.song.title"), selectedTitle_); note(QStringLiteral("desk.song.artist"), selectedArtist_);
        note(QStringLiteral("desk.song.match"), selectedMatch_);
        for (std::size_t i = 0; i < keys_.size(); ++i) note(QStringLiteral("desk.keys.%1").arg(i + 1), keys_[i]);
        note(QStringLiteral("notice"), notice_);
        return result;
    }
    void restoreDraft(const QJsonObject& draft)
    {
        if (draft.contains(QStringLiteral("lastSentMessageId"))) lastSentId_ = static_cast<qint64>(number(draft, "lastSentMessageId", 0));
        if (draft.contains(QStringLiteral("alternateDraft"))) {
            alternateDraft_ = draft.value(QStringLiteral("alternateDraft")).toObject();
            alternateLabel_ = text(draft, "alternateDraftLabel", QStringLiteral("Vrati skicu"));
        }
        applyEditorDraft(draft);
        const auto description = draft.value(QStringLiteral("description")).toObject();
        if (!description.isEmpty() && text(description, "text") == message_->toPlainText().trimmed() && selectedTrack_.isEmpty()) {
            descriptionRequestId_ = text(description, "requestId"); beginDescription(true);
        }
        // A draft handed over by the predecessor continues the same composer,
        // so a cue bound to it by the DJ's desk (setSearchIntent) before a
        // reload still applies after the reload. Applying the draft above
        // counted as edits.
        if (const QString composer = text(draft, "composerId"); !composer.isEmpty() && draft.value(QStringLiteral("draftRevision")).isDouble()) {
            composerId_ = composer;
            draftRevision_ = static_cast<quint64>(draft.value(QStringLiteral("draftRevision")).toDouble());
        }
    }
    void recallLatest() { recallMessage(); }
    QJsonObject setSearchIntent(const QJsonObject& cue)
    {
        const QString intent = text(cue, "intent");
        const auto revision = cue.value(QStringLiteral("draftRevision"));
        const bool same = cue.size() == 6 && text(cue, "guestId") == guestId_ && text(cue, "composerId") == composerId_
            && revision.isDouble() && revision.toDouble() == double(draftRevision_)
            && cue.value(QStringLiteral("text")).isString() && text(cue, "text") == message_->toPlainText()
            && text(cue, "editorMode") == (selectedTrack_.isEmpty() ? QStringLiteral("message") : QStringLiteral("dedication"));
        if (!same || (intent != QStringLiteral("chat") && intent != QStringLiteral("music") && intent != QStringLiteral("auto")))
            return {{QStringLiteral("applied"), false}, {QStringLiteral("error"), QStringLiteral("Composer identity, revision, text or mode changed.")}};
        searchOverride_ = intent == QStringLiteral("auto") ? QString() : intent;
        cancelSearch(); ++searchVersion_; searchDelay_.stop(); cancelDescription(); cancelResultArtwork(); scheduleSearch();
        if (intent == QStringLiteral("music")) { searchDelay_.stop(); search(); }
        return {{QStringLiteral("applied"), true}, {QStringLiteral("effectiveIntent"), searchIntent()}};
    }
    // The chat's work marks show the state of the DJ's work in the stage
    // window's tooltip while the pointer rests on a mark.
    void useToolTip(StageToolTip* tips)
    {
        tips->setSource(chat_->viewport(), [this](QPoint at) -> StageToolTip::Tip {
            const QString anchor = chat_->anchorAt(at);
            if (!anchor.startsWith(QStringLiteral("work:"))) return {};
            return {workTooltip(messageWork_.value(anchor.mid(5)).toObject()),
                    [this, anchor](QPoint p) { return chat_->anchorAt(p) == anchor; }};
        });
    }
    void focusSearch()
    {
        if (selectedTrack_.isEmpty() && message_->toPlainText().trimmed().size() >= 2) {
            searchOverride_ = QStringLiteral("music"); cancelSearch(); ++searchVersion_; searchDelay_.stop(); cancelDescription(); scheduleSearch();
            searchDelay_.stop(); search();
        }
        message_->setFocus();
    }
protected:
    bool eventFilter(QObject* watched, QEvent* event) override
    {
        if (event->type() == QEvent::KeyPress || event->type() == QEvent::Wheel || event->type() == QEvent::MouseButtonPress
            || event->type() == QEvent::MouseButtonRelease
            || (event->type() == QEvent::MouseMove && static_cast<QMouseEvent*>(event)->buttons() != Qt::NoButton)) {
            restartQuiet(QStringLiteral("input")); stopChatScroll(QStringLiteral("input")); followingBottom_ = false;
        }
        if ((watched == message_ || watched == chat_) && (event->type() == QEvent::Move || event->type() == QEvent::Resize))
            updateSuggestionOverlay();
        // A double click on a row that leaves a whole command runs that
        // command; the row is the one under the first press, and PressedRow
        // takes the double click wherever it lands. A double click on any
        // other row stays two clicks.
        if (watched == results_->viewport() && event->type() == QEvent::MouseButtonPress
            && static_cast<QMouseEvent*>(event)->button() == Qt::LeftButton) {
            const auto* mouse = static_cast<QMouseEvent*>(event);
            const auto* row = results_->itemAt(mouse->position().toPoint());
            pressedRow_->press(commandMode() && row && row->data(MagicWholeRole).toBool() ? row->data(commandRole).toString() : QString(), mouse);
        }
        if (event->type() == QEvent::KeyPress) {
            auto* key = static_cast<QKeyEvent*>(event);
            auto* toggle = window()->findChild<QAction*>(QStringLiteral("partySpotifyAction"));
            if (toggle && toggle->isEnabled() && toggle->shortcut().matches(QKeySequence(key->keyCombination())) == QKeySequence::ExactMatch) {
                if (!key->isAutoRepeat()) toggle->trigger();
                return true;
            }
        }
        if (watched == message_ && event->type() == QEvent::KeyPress) {
            auto* key = static_cast<QKeyEvent*>(event);
            const auto modifiers = key->modifiers() & ~Qt::KeypadModifier;
            if ((key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter) && modifiers == Qt::NoModifier) {
                sendMagic(); return true;
            }
            // Up in an empty box, or while it still shows a recalled line,
            // browses the command history; Down returns toward the draft.
            if (modifiers == Qt::NoModifier && (key->key() == Qt::Key_Up || key->key() == Qt::Key_Down)
                && (browsingHistory() || (key->key() == Qt::Key_Up && message_->toPlainText().isEmpty() && !history_.isEmpty()))) {
                stepHistory(key->key() == Qt::Key_Up ? -1 : 1); return true;
            }
            if (commandMode() && modifiers == Qt::NoModifier && key->key() == Qt::Key_Tab) {
                completeCommand(commandPick_ >= 0 ? results_->item(commandPick_) : results_->item(0)); return true;
            }
            if (commandMode() && modifiers == Qt::NoModifier && (key->key() == Qt::Key_Down || key->key() == Qt::Key_Up)
                && results_->count() > 0) {
                // Arrows move the highlight without completing; Tab or Enter completes.
                const int count = results_->count();
                commandPick_ = commandPick_ < 0 ? (key->key() == Qt::Key_Down ? 0 : count - 1)
                                                : (commandPick_ + (key->key() == Qt::Key_Down ? 1 : count - 1)) % count;
                const QSignalBlocker block(results_);
                results_->setCurrentRow(commandPick_); results_->scrollToItem(results_->item(commandPick_));
                return true;
            }
        }
        return QDockWidget::eventFilter(watched, event);
    }
private:
    QJsonObject djPresence() const
    {
        const qint64 remaining = std::max<qint64>(0, presenceDeadline_ - presenceClock_.elapsed());
        return {{QStringLiteral("status"), !presenceKnown_ ? QStringLiteral("unavailable") : remaining > 0 ? QStringLiteral("online") : QStringLiteral("offline")},
                {QStringLiteral("remainingMs"), remaining}, {QStringLiteral("activeCount"), remaining > 0 ? presenceActiveCount_ : 0}};
    }
    void observeDjPresence(const QJsonObject& dj)
    {
        const auto llm = dj.value(QStringLiteral("llm")).toObject();
        if (llm == observedPresence_ && presenceSeen_) { presenceDue_ = true; return; }
        observedPresence_ = llm; presenceSeen_ = true; presenceKnown_ = false; presenceDeadline_ = 0; presenceActiveCount_ = 0;
        const QString status = text(llm, "status");
        if (status == QStringLiteral("offline")) presenceKnown_ = true;
        else if (status == QStringLiteral("online")) {
            const auto last = llm.value(QStringLiteral("lastSeen")), expiry = llm.value(QStringLiteral("expiresAt"));
            const auto remaining = llm.value(QStringLiteral("remainingMs")), count = llm.value(QStringLiteral("activeCount"));
            const double now = QDateTime::currentMSecsSinceEpoch();
            const bool valid = last.isDouble() && expiry.isDouble() && remaining.isDouble() && count.isDouble()
                && std::isfinite(last.toDouble()) && last.toDouble() > 0 && last.toDouble() <= now
                && std::isfinite(expiry.toDouble()) && expiry.toDouble() >= last.toDouble() + 30000 && expiry.toDouble() <= last.toDouble() + 120000
                && std::isfinite(remaining.toDouble()) && remaining.toDouble() >= 0 && remaining.toDouble() <= expiry.toDouble() - last.toDouble()
                && count.toDouble() >= 1 && count.toDouble() <= 256 && count.toDouble() == std::floor(count.toDouble());
            if (valid) {
                presenceKnown_ = true; presenceActiveCount_ = count.toInt();
                const double lease = std::clamp(std::min(remaining.toDouble(), expiry.toDouble() - now), 0.0, 120000.0);
                presenceDeadline_ = presenceClock_.elapsed() + static_cast<qint64>(lease);
                // A state with the same expiry does not renew the lease, even
                // when its other fields or the wall clock have changed: the
                // deadline stays at most the one computed for that expiry. The
                // watermark is kept through an offline or unavailable state in
                // between, and a new service gets a watermark of its own in
                // setBase.
                if (expiry.toDouble() == presenceExpiryWatermark_)
                    presenceDeadline_ = std::min(presenceDeadline_, presenceWatermarkDeadline_);
                presenceExpiryWatermark_ = expiry.toDouble(); presenceWatermarkDeadline_ = presenceDeadline_;
            }
        }
        presenceDue_ = true;
    }
    void updateDjPresence()
    {
        if (!onlineBadge_) return;
        const auto state = djPresence(); const QString status = text(state, "status");
        const bool online = status == QStringLiteral("online");
        showLook(onlineBadge_, {
            .sheet = QStringLiteral("font:%1px 'DejaVu Sans'; color:%2;").arg(UiMetrics::secondary)
                         .arg((online ? deskPalette().online : deskPalette().offline).name()),
            .text = online ? QStringLiteral("● DJ online") : status == QStringLiteral("offline") ? QStringLiteral("○ DJ offline") : QStringLiteral("○ DJ nedostupan"),
            .tip = online ? QStringLiteral("LLM DJ je potvrdio dostupnost. Potvrda vrijedi još %1 s.").arg(static_cast<int>(std::ceil(number(state, "remainingMs", 0) / msPerSecond)))
                          : QStringLiteral("Nema važeće potvrde dostupnosti LLM DJ-a.")});
    }
    void invalidateSearchIntent() { cancelSearch(); ++draftRevision_; searchOverride_.clear(); }
    QString automaticSearchIntent() const
    {
        const QString words = message_->toPlainText().simplified().toCaseFolded();
        if (commandMode()) return QStringLiteral("command");
        if (!selectedTrack_.isEmpty() || words.size() < 2) return QStringLiteral("chat");
        if (words.startsWith(QStringLiteral("spotify:track:"))) return QStringLiteral("music");
        // The draft's intent is classified here by a few regular expressions,
        // without a request to the service. A short text outside these
        // patterns is searched in the catalogue as music, and Ctrl+K searches
        // any text explicitly.
        static const QRegularExpression controls(QStringLiteral("\\b(?:gumb\\p{L}*|font\\p{L}*|dpi|scroll\\p{L}*|cursor\\p{L}*|kursor\\p{L}*|pokaziva\\p{L}*|popup\\p{L}*|pop.?up|sučelj\\p{L}*|sucelj\\p{L}*|layout|margin\\p{L}*|tipk\\p{L}*|shortcut\\p{L}*|ctrl|panel\\p{L}*|qtra|interface|button\\p{L}*|slova|poruk\\p{L}*|llm)\\b"), QRegularExpression::UseUnicodePropertiesOption);
        if (controls.match(words).hasMatch()) return QStringLiteral("chat");
        static const QRegularExpression music(QStringLiteral("\\b(?:pjesm\\p{L}*|song\\p{L}*|izvođa\\p{L}*|izvodja\\p{L}*|artist\\p{L}*|album\\p{L}*|refren\\p{L}*|stih\\p{L}*|lyrics|pusti|sviraj|play|karaoke)\\b"), QRegularExpression::UseUnicodePropertiesOption);
        if (music.match(words).hasMatch()) return QStringLiteral("music");
        static const QRegularExpression conversation(QStringLiteral("^(?:hvala|super|dobro|ok|zašto|zasto|kako|možeš|mozes|molim te|ovo je|ovo mi|nije mi|čini se|cini se|can you|please|why|thank)\\b"), QRegularExpression::UseUnicodePropertiesOption);
        return conversation.match(words).hasMatch() || words.count(QChar(' ')) >= DeskLimits::conversationSpaces || message_->toPlainText().contains(QChar('\n'))
            ? QStringLiteral("chat") : QStringLiteral("music");
    }
    QString searchIntent() const
    {
        if (!selectedTrack_.isEmpty()) return QStringLiteral("chat");
        if (commandMode()) return QStringLiteral("command");
        return searchOverride_.isEmpty() ? automaticSearchIntent() : searchOverride_;
    }
    void applyEditorDraft(const QJsonObject& draft)
    {
        selectedTrack_ = draft.value(QStringLiteral("selectedTrack")).toObject();
        if (text(selectedTrack_, "uri").isEmpty()) selectedTrack_ = {};
        savedQuery_ = text(draft, "query");
        savedQueryCursor_ = static_cast<int>(number(draft, "queryCursor", savedQuery_.size()));
        savedQueryAnchor_ = static_cast<int>(number(draft, "queryAnchor", savedQueryCursor_));
        setComposerText(text(draft, "text"), static_cast<int>(number(draft, "cursor", text(draft, "text").size())),
                        static_cast<int>(number(draft, "anchor", number(draft, "cursor", text(draft, "text").size()))));
        updateComposerMode(); composerChanged();
    }
    static QString uuid() { return QUuid::createUuid().toString(QUuid::WithoutBraces); }
    QString name() const { return name_->text().trimmed().isEmpty() ? QStringLiteral("Gost") : name_->text().trimmed(); }
    // `reason` gives the cause of the scroll: new content to follow, a later
    // layout of that content, or the return after two quiet minutes.
    void animateChatToBottom(int duration = DeskPace::followMs, const QString& reason = QStringLiteral("follow"))
    {
        auto* scroll = chat_->verticalScrollBar();
        stopChatScroll(QStringLiteral("replaced")); followingBottom_ = true;
        if (scroll->value() >= scroll->maximum()) return;
        chatScroll_->setDuration(duration); chatScroll_->setStartValue(scroll->value()); chatScroll_->setEndValue(scroll->maximum());
        chatScrollRuns_.push_back({++chatScrollCount_, reason, scroll->value(), scroll->maximum(), duration,
                                   idleClock_.elapsed(), quietRestarts_, consoleClock_.elapsed()});
        while (chatScrollRuns_.size() > DeskPace::keptScrolls) chatScrollRuns_.pop_front();
        chatScroll_->start();
    }
    // Stopping a scroll records why it stopped before it reached its end.
    void stopChatScroll(const QString& cause)
    {
        chatScrollStop_ = cause; chatScroll_->stop(); chatScrollStop_.clear();
    }
    // The quiet clock measures the time since the last conversation activity
    // or input; the idle return waits for two quiet minutes on it.
    void restartQuiet(const QString& cause)
    {
        idleClock_.restart(); quietCause_ = cause; ++quietRestarts_;
    }
    QJsonArray chatScrollStatus() const
    {
        QJsonArray result;
        for (const auto& run : chatScrollRuns_)
            result.append(QJsonObject{{QStringLiteral("id"), qint64(run.id)}, {QStringLiteral("reason"), run.reason},
                {QStringLiteral("from"), run.from}, {QStringLiteral("to"), run.to}, {QStringLiteral("durationMs"), run.duration},
                {QStringLiteral("quietMs"), run.quietMs}, {QStringLiteral("quietRestarts"), qint64(run.quietRestarts)},
                {QStringLiteral("startedMs"), run.started}, {QStringLiteral("endedMs"), run.ended},
                {QStringLiteral("outcome"), run.outcome}, {QStringLiteral("reached"), run.reached}});
        return result;
    }
    void updateSuggestionOverlay()
    {
        // This child floats over the transcript and is not part of its layout,
        // so showing results or a selected song does not move the composer.
        // Its panel lines up with the composer; the widget is wider and taller
        // than the panel by the panel's shadow, and the shadow also fills most
        // of the gap below it.
        using L = DeskLayout;
        const QRect composer = message_->geometry();
        const QRect chat = chat_->geometry();
        const int height = std::max(1, std::min(int(L::popupHeight), chat.height()));
        suggestionArea_->setFixedHeight(height);
        suggestionArea_->setGeometry(composer.x() - MagicPanel::side, std::max(chat.y(), composer.y() - L::spacing + MagicPanel::below - height),
                                     composer.width() + 2 * MagicPanel::side, height);
        const bool compact = height < L::compactBelow;
        selectedTitle_->setFixedHeight(compact ? L::compactTitleHeight : L::titleHeight);
        // The artist takes a second line when it needs one, as an open song row does.
        selectedArtist_->setFixedHeight(std::max(int(L::artistHeight), selectedArtist_->heightForWidth(std::max(1, suggestions_->width() - 2 * L::pageX))));
        auto* selectedLayout = selectedPage_->layout();
        const int pageY = compact ? L::compactPageY : L::pageY;
        selectedLayout->setContentsMargins(L::pageX, pageY, L::pageX, pageY);
        selectedLayout->setSpacing(compact ? L::compactSpacing : L::pageSpacing);
        const bool selected = !selectedTrack_.isEmpty();
        const bool results = results_->count() > 0 && (suggestionState_ == QStringLiteral("results")
            || suggestionState_ == QStringLiteral("loading") || suggestionState_ == QStringLiteral("commands"));
        // For an unknown command, the popup shows a hint and stays open.
        const bool commandHint = suggestionState_ == QStringLiteral("commands") && suggestions_->currentWidget() == suggestionHint_;
        const bool shown = selected || results || commandHint || descriptionActive_;
        suggestionArea_->setContentHeight(suggestionContentHeight(), suggestions_->currentWidget() == results_ && results_->opening());
        suggestionArea_->setShown(shown);
        // The bubble's height follows its wrapped text in the label's own
        // stylesheet font, up to the height of the chat area.
        const int noticeWidth = std::max(1, chat.width() - 2 * L::noticeInset);
        notice_->ensurePolished();
        notice_->setGeometry(chat.x() + L::noticeInset, chat.y() + L::noticeInset, noticeWidth,
                             std::clamp(notice_->heightForWidth(noticeWidth), 1, std::max(1, chat.height() - 2 * L::noticeInset)));
        raiseInOrder({shown ? suggestionArea_ : nullptr, notice_->isVisible() ? notice_ : nullptr});
    }
    // Sets the playing song and the queued songs, for the song rows' markers.
    void setPlaybackContext(const QString& playingUri, const QSet<QString>& queuedUris)
    {
        playingUri_ = playingUri; queuedUris_ = queuedUris;
    }
    // Returns the height needed by the popup's current page: its rows, its
    // hint text or the selected song with its Cancel button.
    int suggestionContentHeight() const
    {
        const int width = std::max(1, suggestions_->width());
        if (suggestions_->currentWidget() == results_) {
            int rows = 0;
            for (int i = 0; i < results_->count(); ++i) rows += results_->sizeHintForRow(i);
            return rows + searchActivity_->height() + DeskLayout::rowsSlack;
        }
        if (suggestions_->currentWidget() == suggestionHint_)
            return suggestionHint_->heightForWidth(width) + searchActivity_->height();
        // The match text's label is left out of the layout's size hint
        // (Ignored); its natural height is added here.
        const int match = selectedMatch_->isVisibleTo(selectedPage_)
            ? selectedMatch_->heightForWidth(std::max(1, width - 2 * DeskLayout::pageX)) + DeskLayout::pageSpacing : 0;
        return selectedPage_->sizeHint().height() + match + searchActivity_->height();
    }
    // The desk's own work every DeskPace::tickMs (its badges, the DJ's
    // presence, the console's running rows, the return to the chat's end when
    // idle) runs on the scene's frame clock, through the stage's frame step,
    // so its changes are painted in the cube's frame; a timer of its own would
    // make the window composite apart from the cube's frames four times a
    // second.
    void stepFrame(double elapsed)
    {
        carets_->step();
        advanceWaits(elapsed);
        results_->stepFrame();
        const bool tick = deskTick_.elapsed() >= DeskPace::tickMs;
        // The DJ's presence and the line above the transcript, as the chat's
        // reply or the desk's own state left them (observeDjPresence,
        // showPresence), show with the next frame, and the badge's countdown
        // with the desk's tick.
        if (std::exchange(presenceDue_, false) || tick) { updateDjPresence(); showLook(presence_, {.text = presenceWords_}); }
        if (!tick) return;
        deskTick_.restart();
        refreshWorkBadges(); tickConsole();
        if (isVisible() && idleClock_.elapsed() >= DeskPace::idleReturnMs && QApplication::mouseButtons() == Qt::NoButton
            && !chat_->verticalScrollBar()->isSliderDown()) {
            animateChatToBottom(DeskPace::idleScrollMs, QStringLiteral("idle")); restartQuiet(QStringLiteral("idle return"));
        }
    }
    // A notice shows an outcome (setNotice) or a wait (waitNotice). A wait's
    // words are shown only once the wait has lasted (ShownWait), and the
    // outcome that ends the wait replaces them.
    void waitNotice(const QString& words) { noticeWaitWords_ = words; }
    void advanceWaits(double elapsed)
    {
        const bool moved = noticeWait_.advance(noticeWaitWords_, elapsed);
        if (!moved && noticeWait_.wait().hidden()) return;
        if (presentWait(notice_, noticeWait_)) { noticeDismiss_.stop(); notice_->setVisible(true); raiseInOrder({notice_}); }
        else if (noticeWait_.wait().hidden()) notice_->setVisible(false);
    }
    QJsonObject noticeWaitStatus() const { return noticeWait_.status(); }
    void setNotice(const QString& words)
    {
        noticeWaitWords_.clear(); noticeWait_ = {};
        showOpacity(notice_, QStringLiteral("wait"), 1);
        showLook(notice_, {.text = words, .tip = words});
        notice_->setVisible(!words.isEmpty());
        if (words.isEmpty()) { noticeDismiss_.stop(); return; }
        updateSuggestionOverlay();
        raiseInOrder({notice_});
        // Longer messages stay up longer.
        using P = DeskPace;
        noticeDismiss_.start(std::clamp(int(P::noticeBase + words.size() * P::noticePerChar), P::noticeShortest, P::noticeLongest));
    }
    void suggestionHint(const QString& words, const QString& state)
    {
        showLook(suggestionHint_, {.text = words, .tip = words});
        suggestions_->setCurrentWidget(suggestionHint_); suggestionState_ = state;
        updateSuggestionOverlay();
    }
    void setComposerText(const QString& words, int position, int anchor)
    {
        ++composerGeneration_; invalidateSearchIntent();
        const QSignalBlocker block(message_);
        showLook(message_, {.plainText = words});
        auto cursor = message_->textCursor();
        cursor.setPosition(std::clamp(anchor, 0, static_cast<int>(words.size())));
        cursor.setPosition(std::clamp(position, 0, static_cast<int>(words.size())), QTextCursor::KeepAnchor);
        message_->setTextCursor(cursor);
    }
    void updateComposerMode()
    {
        const bool song = !selectedTrack_.isEmpty();
        message_->setPlaceholderText(song ? QStringLiteral("Posveta uz pjesmu (po želji)…")
                                         : QStringLiteral("Magic box: pjesma, izvođač ili poruka DJ-u…"));
        const std::array<std::pair<QString, QString>, 4> keys{{{shortcutKey(GuestShortcut::Spotify), QStringLiteral("qtra ↔ Spotify")},
            {QStringLiteral("Shift+Enter"), QStringLiteral("novi red")}, {QStringLiteral("/"), QStringLiteral("naredbe")},
            {QStringLiteral("Esc"), QStringLiteral("vrati")}}};
        for (std::size_t i = 0; i < keys.size(); ++i) {
            showLook(keys_[i], {.text = keys[i].first + QStringLiteral("  ") + keys[i].second});
            keys_[i]->setFormats(keyFormats(int(keys[i].first.size()), deskPalette().accent));
        }
        const bool command = commandMode();
        showLook(send_, {.text = song ? QStringLiteral("Pošalji pjesmu (Enter)") : command ? QStringLiteral("Izvrši naredbu (Enter)")
                                                                          : QStringLiteral("Pošalji poruku (Enter)")});
        const bool busy = requestBusy_ || messageBusy_ || recallBusy_ || commandBusy_;
        send_->setEnabled(!busy && (song || !message_->toPlainText().trimmed().isEmpty()));
        cancelSong_->setEnabled(!busy);
        describe_->setEnabled(!busy && !song && !command && !descriptionBusy_
            && !(descriptionActive_ && descriptionStatus_ == QStringLiteral("pending"))
            && describable(message_->toPlainText().trimmed()));
        alternate_->setEnabled(!busy && !alternateDraft_.isEmpty());
        showLook(alternate_, {.text = alternateLabel_});
        if (song) {
            searchActivity_->setRange(0, 1); searchActivity_->setValue(0);
            showLook(selectedTitle_, {.text = text(selectedTrack_, "title")});
            showLook(selectedArtist_, {.text = text(selectedTrack_, "artist")});
            showLook(selectedMatch_, {.text = matchText(selectedTrack_)}); selectedMatch_->setVisible(!selectedMatch_->text().isEmpty());
            suggestions_->setCurrentWidget(selectedPage_); suggestionState_ = QStringLiteral("selected");
        }
        updateSuggestionOverlay();
    }
    void composerChanged()
    {
        commandPick_ = -1;
        ++composerGeneration_; invalidateSearchIntent(); ++searchVersion_; cancelDescription(); cancelResultArtwork(); updateComposerMode(); scheduleSearch();
    }
    void scheduleSearch()
    {
        if (!selectedTrack_.isEmpty()) { searchDelay_.stop(); return; }
        if (commandMode()) { searchDelay_.stop(); showCommands(); return; }
        if (message_->toPlainText().trimmed().size() < 2 || searchIntent() == QStringLiteral("chat")) {
            { const QSignalBlocker block(results_); results_->clear(); }
            results_->setEnabled(true); searchActivity_->setRange(0, 1); searchActivity_->setValue(0);
            searchDelay_.stop();
            suggestionHint(QStringLiteral("Poruku možeš odmah poslati DJ-u. %1 traži pjesmu.").arg(shortcutKey(GuestShortcut::Search)), QStringLiteral("empty"));
        } else {
            // Keep the current page and rows still while the query changes.
            // Stale choices stay visible but are disabled until they are
            // replaced.
            results_->setEnabled(false); searchActivity_->setRange(0, 0);
            if (suggestions_->currentWidget() == selectedPage_) suggestions_->setCurrentWidget(results_);
            suggestionState_ = QStringLiteral("loading");
            updateSuggestionOverlay();
            searchDelay_.start();
        }
    }
    void clearSearchResults()
    {
        searchDelay_.stop(); cancelResultArtwork();
        { const QSignalBlocker block(results_); results_->clear(); }
        results_->setEnabled(true); searchActivity_->setRange(0, 1); searchActivity_->setValue(0);
        if (selectedTrack_.isEmpty()) suggestionHint(QString(), QStringLiteral("empty"));
        else updateSuggestionOverlay();
    }
    void chooseSong()
    {
        if (commandMode()) { if (results_->currentItem()) completeCommand(results_->currentItem()); return; }
        if (requestBusy_ || messageBusy_ || recallBusy_ || !selectedTrack_.isEmpty() || !results_->currentItem() || results_->selectedItems().isEmpty()) return;
        const auto track = QJsonObject::fromVariantMap(results_->currentItem()->data(Qt::UserRole).toMap());
        if (text(track, "uri").isEmpty()) return;
        savedQuery_ = message_->toPlainText();
        savedQueryCursor_ = message_->textCursor().position(); savedQueryAnchor_ = message_->textCursor().anchor();
        selectedTrack_ = track; ++searchVersion_; searchDelay_.stop(); cancelDescription(); setComposerText(QString(), 0, 0);
        cancelResultArtwork();
        updateComposerMode(); setNotice(QStringLiteral("Pjesma je odabrana. Možeš dodati posvetu.")); message_->setFocus();
    }
    void cancelSong()
    {
        if (requestBusy_ || messageBusy_ || recallBusy_) return;
        selectedTrack_ = {};
        setComposerText(savedQuery_, savedQueryCursor_, savedQueryAnchor_); savedQuery_.clear();
        updateComposerMode(); composerChanged(); setNotice(QStringLiteral("Pjesma nije poslana. Upit je vraćen.")); message_->setFocus();
    }
    void sendMagic()
    {
        if (requestBusy_ || messageBusy_ || recallBusy_ || commandBusy_) return;
        if (commandMode()) { runCommand(); return; }
        invalidateSearchIntent(); ++searchVersion_; cancelDescription(); clearSearchResults();
        selectedTrack_.isEmpty() ? sendMessage() : requestTrack();
    }
    // The Magic box runs a slash command when its text starts with "/" and no
    // song is selected; "//" sends text that starts with a slash as a message.
    bool commandMode() const
    {
        party::CommandCall call;
        return selectedTrack_.isEmpty() && commands_ && party::parseCommand(message_->toPlainText(), call);
    }
    QJsonObject commandStatus() const
    {
        QJsonArray rows, names, words;
        QJsonArray whole;      // the listed rows that leave a whole command; a double click runs such a row
        QJsonObject blocked;   // each listed row marked with ⊗, with its missing resource
        QJsonObject details;   // each listed row's help, as the row shows it when it opens
        for (int i = 0; i < results_->count() && suggestionState_ == QStringLiteral("commands"); ++i) {
            const auto* item = results_->item(i);
            rows.append(item->data(commandRole).toString());
            if (item->data(MagicWholeRole).toBool()) whole.append(item->data(commandRole).toString());
            details.insert(item->data(commandRole).toString(), item->data(MagicDetailRole).toString());
            if (const QString missing = item->data(MagicBlockedRole).toString(); !missing.isEmpty())
                blocked.insert(item->data(commandRole).toString(), missing);
        }
        if (commands_) for (const auto* command : commands_->list()) names.append(command->name);
        // Each number command's range, with its current value as shown by the
        // command.
        QJsonObject ranges;
        if (commands_) for (const auto* command : commands_->list())
            if (command->range)
                ranges.insert(command->name, QJsonObject{{QStringLiteral("smallest"), command->range->smallest},
                                                         {QStringLiteral("largest"), command->range->largest},
                                                         {QStringLiteral("step"), command->range->step},
                                                         {QStringLiteral("now"), command->now ? command->now() : QString()}});
        if (commands_) for (const auto& word : commands_->words()) words.append(word.word);
        // The modules' settings as listed by /postavi, with their current
        // values.
        QJsonArray settings;
        if (commands_) for (const auto* setting : commands_->settings())
            settings.append(QJsonObject{{QStringLiteral("key"), setting->key}, {QStringLiteral("aliases"), QJsonArray::fromStringList(setting->aliases)},
                                        {QStringLiteral("values"), QJsonArray::fromStringList(setting->values)},
                                        {QStringLiteral("help"), setting->help},
                                        {QStringLiteral("value"), setting->now ? setting->now() : QString()}});
        // The row drawn open with its whole help, and the reason: it is the
        // only row, or the selection or the pointer rested on it.
        QJsonObject expanded;
        if (const int open = results_->expandedRow(); open >= 0 && suggestionState_ == QStringLiteral("commands"))
            expanded = {{QStringLiteral("row"), results_->item(open)->data(commandRole).toString()},
                        {QStringLiteral("by"), results_->expandedBy()}, {QStringLiteral("level"), results_->openLevel(open)},
                        {QStringLiteral("opening"), results_->opening()}};
        return {{QStringLiteral("mode"), commandMode()}, {QStringLiteral("busy"), commandBusy_}, {QStringLiteral("runs"), commandRuns_},
                {QStringLiteral("suggestions"), rows}, {QStringLiteral("whole"), whole},
                {QStringLiteral("pressed"), pressedRow_ ? pressedRow_->line() : QString()}, {QStringLiteral("details"), details},
                {QStringLiteral("blocked"), blocked},
                {QStringLiteral("names"), names}, {QStringLiteral("ranges"), ranges},
                {QStringLiteral("words"), words}, {QStringLiteral("settings"), settings}, {QStringLiteral("expanded"), expanded},
                {QStringLiteral("last"), lastCommand_}};
    }
    // Lists the commands that match the typed name, or the first argument's
    // choices once the name is complete.
    void showCommands()
    {
        cancelResultArtwork();
        party::CommandCall call; party::parseCommand(message_->toPlainText(), call);
        // A space after the name, as left by Tab, already lists the choices.
        const QString typedText = message_->toPlainText();
        const bool naming = !typedText.mid(typedText.indexOf(QLatin1Char('/')) + 1).contains(QRegularExpression(QStringLiteral("\\s")));
        // Each row keeps its plain label for status; the popup's delegate
        // paints the name, arguments and help from the item roles. The help is
        // not a tooltip: a row where the selection or the pointer rests opens
        // to show all of it inside the popup (MagicList::expandedRow). `whole`
        // is true when choosing the row leaves a whole command, with no more
        // to pick or type, and a double click on such a row runs it.
        struct Row { QString label, completion; int kind; QString name, usage, detail, group; int matched; QString now = {}, blocked = {};
                     bool whole = false; };
        const auto takesArgument = [](const party::Command* command) {
            return !command->usage.isEmpty() || !command->choices.isEmpty() || bool(command->complete);
        };
        const auto value = [](const std::function<QString()>& read) { return read ? read() : QString(); };
        std::vector<Row> rows;
        // "<tekst>" is written as "tekst", and "a|b|c" as "a, b ili c".
        const auto arguments = [](QString usage) {
            QStringList choices = usage.remove(QLatin1Char('<')).remove(QLatin1Char('>')).split(QLatin1Char('|'));
            if (choices.size() < 2) return choices.join(QString());
            const QString last = choices.takeLast();
            return choices.join(QStringLiteral(", ")) + QStringLiteral(" ili ") + last;
        };
        const party::Command* chosen = naming ? nullptr : commands_->find(call.word);
        if (chosen) {
            const QString typed = party::foldCommand(call.arguments);
            // The choice that is already the state is a self-loop: picking it
            // leaves the state as it is.
            const QString current = party::foldCommand(value(chosen->now));
            const auto offers = chosen->completions(call.arguments);
            QStringList offered;
            for (const auto& offer : offers) offered << party::foldCommand(offer.text);
            // A choice leads on when the command's completions for the choice
            // include a longer text that starts with the choice and is not
            // among the current offers, as /postavi offers "govor=uključeno"
            // after "govor=".
            const auto leadsOn = [&](const QString& choice) {
                if (!chosen->complete) return false;
                const QString folded = party::foldCommand(choice);
                for (const auto& next : chosen->completions(choice)) {
                    const QString longer = party::foldCommand(next.text);
                    if (longer != folded && longer.startsWith(folded) && !offered.contains(longer)) return true;
                }
                return false;
            };
            for (const auto& [choice, help] : offers)
                if (party::foldCommand(choice).startsWith(typed))
                    rows.push_back({QStringLiteral("/%1 %2").arg(call.word, choice), QStringLiteral("/%1 %2").arg(call.word, choice),
                                    MagicChoice, choice, QStringLiteral("/") + call.word, help.isEmpty() ? chosen->help : help, chosen->group,
                                    int(typed.size()),
                                    !current.isEmpty() && party::foldCommand(choice) == current ? QStringLiteral("sada ↺") : QString(),
                                    chosen->blockedWith(choice), !leadsOn(choice)});
            // When the typed text does not match a choice, the row is the
            // command as typed; it is whole once it has its argument, or when
            // it does not take one.
            if (rows.empty())
                rows.push_back({QStringLiteral("/%1 %2").arg(call.word, chosen->usage).simplified() + QStringLiteral(": ") + chosen->help,
                                message_->toPlainText().trimmed(), MagicCommand, QStringLiteral("/") + call.word,
                                arguments(chosen->usage), chosen->help, chosen->group, int(call.word.size()) + 1,
                                value(chosen->now), chosen->blockedWith(call.arguments),
                                !takesArgument(chosen) || !call.arguments.trimmed().isEmpty()});
        } else if (naming) {
            // A row for every word that starts with what was typed: "/" lists
            // every name and alias, and /ko offers /kolo as well as /konga.
            const QString typed = party::foldCommand(call.word);
            for (const auto& [name, command, alias] : commands_->words()) {
                if (!party::foldCommand(name).startsWith(typed)) continue;
                const bool argument = takesArgument(command);
                rows.push_back({QStringLiteral("/%1 %2").arg(name, alias ? QString() : command->usage).simplified() + QStringLiteral(": ") + command->help,
                                QStringLiteral("/") + name + (argument && !alias ? QStringLiteral(" ") : QString()),
                                MagicCommand, QStringLiteral("/") + name,
                                alias ? QStringLiteral("= /") + command->name : arguments(command->usage), command->help, command->group,
                                int(typed.size()) + 1, value(command->now), command->blockedWith(), !argument});
            }
        }
        {
            const QSignalBlocker block(results_); results_->clear();
            for (const auto& row : rows) {
                auto* item = new QListWidgetItem(row.label, results_);
                item->setData(commandRole, row.completion);
                item->setData(MagicKindRole, row.kind); item->setData(MagicNameRole, row.name); item->setData(MagicUsageRole, row.usage);
                item->setData(MagicDetailRole, row.detail); item->setData(MagicGroupRole, row.group); item->setData(MagicMatchRole, row.matched);
                item->setData(MagicNowRole, row.now); item->setData(MagicBlockedRole, row.blocked);
                item->setData(MagicWholeRole, row.whole);
            }
        }
        results_->setCompletion(true);
        results_->setEnabled(true); searchActivity_->setRange(0, 1); searchActivity_->setValue(0);
        if (rows.empty()) suggestionHint(QStringLiteral("Roboti ne znaju /%1.\nUpiši samo / i vidi što znaju.").arg(call.word), QStringLiteral("commands"));
        else { suggestions_->setCurrentWidget(results_); suggestionState_ = QStringLiteral("commands"); updateSuggestionOverlay(); }
    }
    void completeCommand(QListWidgetItem* item)
    {
        if (!item) return;
        const QString completion = item->data(commandRole).toString();
        if (completion.isEmpty() || completion == message_->toPlainText()) return;
        setComposerText(completion, int(completion.size()), int(completion.size()));
        composerChanged(); message_->setFocus();
    }
    // Runs `line`, a whole command left by a row: puts it into the box when
    // the box holds something else, and sends it as Enter does. The keyboard's
    // highlight may rest on another row; the clicked row is the one that runs.
    void runWholeCommand(const QString& line)
    {
        if (requestBusy_ || messageBusy_ || recallBusy_ || commandBusy_) return;
        if (message_->toPlainText().trimmed() != line.trimmed()) { setComposerText(line, int(line.size()), int(line.size())); composerChanged(); }
        commandPick_ = -1;
        sendMagic();
    }
    void runCommand()
    {
        party::CommandCall call; party::parseCommand(message_->toPlainText(), call);
        // Enter on a highlighted or partial name completes it first.
        if (commandPick_ >= 0 && results_->item(commandPick_)
            && results_->item(commandPick_)->data(commandRole).toString().trimmed() != message_->toPlainText().trimmed()) {
            completeCommand(results_->item(commandPick_)); return;
        }
        if (!commands_->find(call.word) && results_->count() > 0 && suggestionState_ == QStringLiteral("commands")) {
            completeCommand(results_->item(0)); return;
        }
        commandBusy_ = true; updateComposerMode();
        const quint64 generation = composerGeneration_;
        const QPointer<RequestDesk> self(this);
        const QString line = message_->toPlainText().trimmed();
        remember(line);
        const auto settled = std::make_shared<bool>(false);
        // The handler may reply at once or after a service round trip.
        commands_->run(line, name(), [self, generation, line, settled](bool ok, const QString& notice) {
            if (!self) return;
            *settled = true;
            self->commandBusy_ = false; ++self->commandRuns_;
            self->lastCommand_ = {{QStringLiteral("line"), line}, {QStringLiteral("ok"), ok}, {QStringLiteral("notice"), notice}};
            if (ok && generation == self->composerGeneration_) { self->setComposerText(QString(), 0, 0); self->composerChanged(); }
            else self->updateComposerMode();
            // The console shows every outcome. The bubble repeats failures, and
            // every outcome while the console rows are out of view.
            if (!ok || !self->consoleVisible()) self->setNotice(notice);
        });
        if (*settled) return;
        // The run continues as a console job; the box takes the next command.
        commandBusy_ = false;
        if (generation == composerGeneration_) { setComposerText(QString(), 0, 0); composerChanged(); }
        updateComposerMode();
    }
    // Registers the desk's own commands: an explicit catalogue search and the
    // list.
    void registerDeskCommands()
    {
        if (!commands_) return;
        commands_->add(this, {QStringLiteral("pjesma"), {QStringLiteral("song"), QStringLiteral("trazi")}, QStringLiteral("<upit>"),
            QStringLiteral("Traži pjesmu, i kad upit izgleda kao poruka"), QStringLiteral("Razgovor"), {},
            [this](const party::CommandCall& call, party::CommandReply reply) {
                if (call.arguments.size() < 2) { reply(false, QStringLiteral("Napiši što tražiš: /pjesma Dino Dvornik.")); return; }
                // Leave the query in the box and search it as music.
                const QString query = call.arguments;
                reply(true, QString());
                QTimer::singleShot(0, this, [this, query] {
                    setComposerText(query, int(query.size()), int(query.size())); composerChanged();
                    searchOverride_ = QStringLiteral("music"); cancelSearch(); ++searchVersion_; searchDelay_.stop(); search();
                });
            }});
        party::Command help{QStringLiteral("pomoć"), {QStringLiteral("pomoc"), QStringLiteral("help"), QStringLiteral("?")}, QStringLiteral("[naredba]"),
            QStringLiteral("Popis naredbi, ili sve o jednoj"), QStringLiteral("Razgovor"), {},
            [this](const party::CommandCall& call, party::CommandReply reply) {
                if (!call.arguments.isEmpty()) { describeCommand(call, reply); return; }
                if (!consoleVisible()) {
                    // Without console rows the list opens above the box instead.
                    reply(true, QStringLiteral("Upiši / i odaberi naredbu. Tab dovršava, strelice biraju, Enter izvršava."));
                    QTimer::singleShot(0, this, [this] { setComposerText(QStringLiteral("/"), 1, 1); composerChanged(); message_->setFocus(); });
                    return;
                }
                // Every command once, from the registry's list of every word
                // (Commands::words lists a command's words together): its
                // first word with its arguments and help, then its other words
                // on the same row.
                const auto words = commands_->words();
                QString group; int commands = 0;
                for (std::size_t i = 0; i < words.size();) {
                    const auto* command = words[i].command;
                    QStringList others;
                    std::size_t next = i + 1;
                    for (; next < words.size() && words[next].command == command; ++next) others << QStringLiteral("/") + words[next].word;
                    if (command->group != group || !commands) {
                        group = command->group;
                        call.say(group.isEmpty() ? QStringLiteral("Ostalo") : group, party::Output::Progress);
                    }
                    QString row = QStringLiteral("/%1 %2 %3").arg(words[i].word, command->usage, command->help).simplified();
                    if (!others.isEmpty()) row += QStringLiteral("  = ") + others.join(QStringLiteral(", "));
                    call.say(row);
                    ++commands; i = next;
                }
                reply(true, QStringLiteral("%1 naredbi, %2 imena. Klik na naredbu stavlja je u Magic box; Tab dovršava, ↑ vraća prošle.")
                                .arg(commands).arg(words.size()));
            }};
        // /pomoć completes the name of the command to be described.
        help.complete = [this](const QString&) {
            QList<party::Completion> words;
            for (const auto& word : commands_->words()) words.push_back({word.word, word.command->help});
            return words;
        };
        commands_->add(this, std::move(help));
        // /postavi lists the modules' settings, or sets one: key=value. It
        // completes the keys, then the values of the key typed.
        party::Command settings{QStringLiteral("postavi"), {QStringLiteral("set"), QStringLiteral("postavke")}, QStringLiteral("[ključ=vrijednost]"),
            QStringLiteral("Postavke modula: bez argumenta popis s vrijednostima, ključ=vrijednost mijenja jednu"), QStringLiteral("Razgovor"), {},
            [this](const party::CommandCall& call, party::CommandReply reply) {
                const auto all = commands_->settings();
                QStringList keys;
                for (const auto* setting : all) keys << setting->key;
                const QString arguments = call.arguments.trimmed();
                if (arguments.isEmpty()) {
                    for (const auto* setting : all)
                        call.say(QStringLiteral("%1 = %2   (%3)   %4").arg(setting->key, setting->now ? setting->now() : QString(),
                                                                          setting->values.join(QLatin1Char('|')), setting->help));
                    reply(true, QStringLiteral("%1 postavki. /postavi ključ=vrijednost mijenja jednu.").arg(all.size()));
                    return;
                }
                static const QRegularExpression separator(QStringLiteral("\\s*=\\s*|\\s+"));
                const QStringList parts = arguments.split(separator, Qt::SkipEmptyParts);
                const auto* setting = commands_->findSetting(parts.value(0));
                if (!setting) { reply(false, QStringLiteral("Nema postavke %1. Postavke: %2.").arg(parts.value(0), keys.join(QStringLiteral(", ")))); return; }
                if (parts.size() < 2) { reply(true, QStringLiteral("%1 = %2").arg(setting->key, setting->now ? setting->now() : QString())); return; }
                // The setter is copied, because it may run after its owner has
                // gone and the registry has dropped the entry.
                const auto set = setting->set;
                set(parts.mid(1).join(QLatin1Char(' ')), reply);
            }};
        // Each offer's help describes the offer: a key shows its setting's
        // help and current value, and a value shows its setting's help and
        // whether it is already set.
        settings.complete = [this](const QString& arguments) {
            QList<party::Completion> offers;
            const auto now = [](const party::Setting& setting) { return setting.now ? setting.now() : QString(); };
            const qsizetype equals = arguments.indexOf(QLatin1Char('='));
            if (equals < 0) {
                for (const auto* setting : commands_->settings()) {
                    const QString value = now(*setting);
                    offers.push_back({setting->key + QLatin1Char('='),
                                      value.isEmpty() ? setting->help : QStringLiteral("%1. Sada %2.").arg(setting->help, value)});
                }
                return offers;
            }
            if (const auto* setting = commands_->findSetting(arguments.left(equals))) {
                const QString current = party::foldCommand(now(*setting));
                for (const auto& value : setting->values)
                    offers.push_back({setting->key + QLatin1Char('=') + value,
                                      party::foldCommand(value) == current ? QStringLiteral("%1. Već je %2.").arg(setting->help, value) : setting->help});
            }
            return offers;
        };
        commands_->add(this, std::move(settings));
        registerConsoleCommands();
    }
    // Registers the console's own commands: its view, history, re-runs and
    // housekeeping.
    void registerConsoleCommands()
    {
        using party::CommandCall; using party::CommandReply; using party::Output;
        const QString group = QStringLiteral("Konzola");
        const auto add = [this, group](QString name, QStringList aliases, QString usage, QString help, QStringList choices,
                                       std::function<void(const CommandCall&, CommandReply)> run) {
            commands_->add(this, {std::move(name), std::move(aliases), std::move(usage), std::move(help), group, std::move(choices), std::move(run)});
        };
        add(QStringLiteral("očisti"), {QStringLiteral("ocisti"), QStringLiteral("clear"), QStringLiteral("cls")}, QString(),
            QStringLiteral("Briše retke konzole; razgovor ostaje"), {},
            [this](const CommandCall& call, CommandReply reply) {
                // Runs still in progress are kept, so their outcome has a row.
                jobs_.erase(std::remove_if(jobs_.begin(), jobs_.end(), [&](const ConsoleJob& job) {
                    return job.state != JobRunning && job.id != call.job; }), jobs_.end());
                notes_.clear(); consoleChanged();
                reply(true, QStringLiteral("Konzola je očišćena; razgovor je ostao."));
            });
        add(QStringLiteral("povijest"), {QStringLiteral("history")}, QStringLiteral("[broj]"),
            QStringLiteral("Zadnje naredbe; ↑ u praznom Magic boxu ih vraća"), {QStringLiteral("10"), QStringLiteral("50")},
            [this](const CommandCall& call, CommandReply reply) {
                bool number = false; const int wanted = call.arguments.toInt(&number);
                const int count = std::clamp(number ? wanted : DeskLimits::shownHistory, 1, DeskLimits::mostHistory);
                const qsizetype first = std::max<qsizetype>(0, history_.size() - count);
                for (qsizetype i = first; i < history_.size(); ++i) call.say(QStringLiteral("%1  %2").arg(i + 1, 3).arg(history_[i]));
                reply(true, history_.isEmpty() ? QStringLiteral("Povijest je prazna.")
                                               : QStringLiteral("%1 od %2 naredbi u povijesti.").arg(history_.size() - first).arg(history_.size()));
            });
        add(QStringLiteral("ponovi"), {QStringLiteral("again"), QStringLiteral("!!")}, QStringLiteral("[#posao]"),
            QStringLiteral("Ponovo pokreće zadnju naredbu ili posao s brojem"), {},
            [this](const CommandCall& call, CommandReply reply) {
                QString line;
                const QString wanted = QString(call.arguments).remove(QLatin1Char('#')).trimmed();
                if (!wanted.isEmpty()) {
                    bool number = false; const quint64 id = wanted.toULongLong(&number);
                    if (const auto* job = number ? consoleJob(id) : nullptr) line = job->line;
                    else { reply(false, QStringLiteral("U konzoli nema posla #%1.").arg(wanted)); return; }
                } else {
                    for (auto job = jobs_.rbegin(); job != jobs_.rend() && line.isEmpty(); ++job) {
                        party::CommandCall parsed;
                        if (job->id != call.job && !job->parent && party::parseCommand(job->line, parsed)
                            && commands_->find(parsed.word) != commands_->find(call.word)) line = job->line;
                    }
                    if (line.isEmpty()) { reply(false, QStringLiteral("Nema prethodne naredbe za ponoviti.")); return; }
                }
                call.say(QStringLiteral("ponavljam: ") + line, Output::Progress);
                commands_->run(line, call.sender, reply, &call);
            });
        add(QStringLiteral("prikaz"), {QStringLiteral("view"), QStringLiteral("filtar"), QStringLiteral("filter")}, QStringLiteral("sve|razgovor|konzola"),
            QStringLiteral("Što transkript prikazuje"), {QStringLiteral("sve"), QStringLiteral("razgovor"), QStringLiteral("konzola")},
            [this](const CommandCall& call, CommandReply reply) {
                const QString folded = party::foldCommand(call.arguments.simplified());
                QString view;
                if (folded == QStringLiteral("sve") || folded == QStringLiteral("all")) view = QStringLiteral("sve");
                else if (folded == QStringLiteral("razgovor") || folded == QStringLiteral("chat")) view = QStringLiteral("razgovor");
                else if (folded == QStringLiteral("konzola") || folded == QStringLiteral("console")) view = QStringLiteral("konzola");
                if (view.isEmpty()) { reply(false, QStringLiteral("Odaberi: /prikaz sve, /prikaz razgovor ili /prikaz konzola.")); return; }
                setConsoleView(view);
                reply(true, view == QStringLiteral("sve") ? QStringLiteral("Transkript prikazuje razgovor i konzolu.")
                          : view == QStringLiteral("razgovor") ? QStringLiteral("Transkript prikazuje samo razgovor; /prikaz sve vraća konzolu.")
                                                               : QStringLiteral("Transkript prikazuje samo konzolu; nove poruke broji redak iznad."));
            });
        add(QStringLiteral("moduli"), {QStringLiteral("modules")}, QString(), QStringLiteral("Koji modul nosi koje naredbe"), {},
            [this](const CommandCall& call, CommandReply reply) {
                // Each module's commands with all of their words.
                QMap<QString, QStringList> owned; QMap<QString, QSet<const party::Command*>> counted; qsizetype size = 0;
                for (const auto& [name, command, alias] : commands_->words()) {
                    const QString owner = commands_->ownerOf(command);
                    owned[owner] << QStringLiteral("/") + name;
                    counted[owner].insert(command);
                }
                for (auto owner = owned.begin(); owner != owned.end(); ++owner) {
                    const qsizetype commands = counted.value(owner.key()).size();
                    call.say(QStringLiteral("⊕ %1, %2 naredbi, %3 imena").arg(ownerLabel(owner.key())).arg(commands).arg(owner.value().size()),
                             Output::Progress);
                    call.say(owner.value().join(QStringLiteral(", ")));
                    size += commands;
                }
                reply(true, QStringLiteral("%1 naredbi u %2 modula.").arg(size).arg(owned.size()));
            });
        add(QStringLiteral("ispiši"), {QStringLiteral("ispisi"), QStringLiteral("echo")}, QStringLiteral("<tekst>"),
            QStringLiteral("Ispisuje tekst u konzolu, korisno u naredbama iz datoteke"), {},
            [](const CommandCall& call, CommandReply reply) {
                if (call.arguments.isEmpty()) { reply(false, QStringLiteral("Što da ispišem? /ispiši Sve spremno.")); return; }
                call.say(call.arguments); reply(true, QString());
            });
        add(QStringLiteral("kopiraj"), {QStringLiteral("copy")}, QString(), QStringLiteral("Kopira prikazani transkript kao tekst"), {},
            [this](const CommandCall&, CommandReply reply) {
                const QString words = chat_->toPlainText();
                QApplication::clipboard()->setText(words);
                reply(true, QStringLiteral("Kopirano je %1 redaka transkripta.").arg(words.count(QLatin1Char('\n')) + 1));
            });
    }
    // Describes one command: its names, arguments, choices and module.
    void describeCommand(const party::CommandCall& call, party::CommandReply reply)
    {
        const QString word = QString(call.arguments).remove(QLatin1Char('/')).section(QLatin1Char(' '), 0, 0);
        const auto* command = commands_->find(word);
        if (!command) { reply(false, QStringLiteral("Nepoznata naredba /%1. Upiši / za popis.").arg(word)); return; }
        call.say(QStringLiteral("/%1 %2").arg(command->name, command->usage).simplified(), party::Output::Progress);
        call.say(command->help);
        QStringList names; for (const auto& word : commands_->wordsOf(command)) names << QStringLiteral("/") + word.word;
        if (names.size() > 1) call.say(QStringLiteral("imena: ") + names.join(QStringLiteral(", ")));
        if (!command->choices.isEmpty()) call.say(QStringLiteral("izbori: ") + command->choices.join(QStringLiteral(", ")));
        // The state also shown in the popup: the current value or transition,
        // or the resource missing for the command right now.
        const QString missing = command->blockedWith();
        if (!missing.isEmpty()) call.say(missing, party::Output::Missing);
        else if (command->now && !command->now().isEmpty()) call.say(QStringLiteral("sada: ") + command->now());
        call.say(QStringLiteral("skupina %1, modul %2").arg(command->group, ownerLabel(commands_->ownerOf(command))));
        reply(true, QString());
    }
    // The console's model: one job per command run, nested under the run that
    // started it, with output lines and one outcome; notes record changes in
    // the set of commands.
    enum JobState { JobRunning, JobDone, JobFailed, JobInterrupted };
    // seq orders lines and runs exactly as they were created; several can
    // share one millisecond.
    struct ConsoleLine { qint64 at = 0; party::Output kind = party::Output::Info; QString text; quint64 seq = 0; };
    struct ConsoleJob {
        quint64 id = 0, parent = 0, seq = 0; int depth = 0;
        qint64 started = 0, finished = 0;
        QString line, sender, notice;
        JobState state = JobRunning;
        std::vector<ConsoleLine> output;
        // A run keeps its last consoleOutputLimit lines; this many earlier
        // lines were left out, and the run's row shows the number.
        int omitted = 0;
    };
    struct ConsoleNote { qint64 at = 0; QString text; };
    static constexpr int consoleJobLimit = 240, consoleOutputLimit = 80;
    const ConsoleJob* consoleJob(quint64 id) const
    {
        for (const auto& job : jobs_) if (job.id == id) return &job;
        return nullptr;
    }
    ConsoleJob* consoleJob(quint64 id)
    {
        for (auto& job : jobs_) if (job.id == id) return &job;
        return nullptr;
    }
    void connectConsole()
    {
        if (!commands_) return;
        party::CommandConsole console;
        console.started = [this](const party::CommandCall& call, const QString& line, quint64 parent) {
            ConsoleJob job; job.id = nextJob_++; job.parent = parent; job.depth = call.depth; job.seq = ++consoleSeq_;
            job.started = QDateTime::currentMSecsSinceEpoch(); job.line = line.left(DeskLimits::longestLine);
            job.sender = call.sender.isEmpty() ? QStringLiteral("pozornica") : call.sender.left(longestSender);
            jobs_.push_back(std::move(job));
            const quint64 id = jobs_.back().id;
            while (int(jobs_.size()) > consoleJobLimit) jobs_.pop_front();
            consoleChanged();
            return id;
        };
        console.output = [this](quint64 id, party::Output kind, const QString& line) {
            auto* job = consoleJob(id); if (!job) return;
            if (int(job->output.size()) >= consoleOutputLimit) { job->output.erase(job->output.begin()); ++job->omitted; }
            job->output.push_back({QDateTime::currentMSecsSinceEpoch(), kind, line.left(DeskLimits::longestOutput), ++consoleSeq_});
            consoleChanged();
        };
        console.finished = [this](quint64 id, bool ok, const QString& notice) {
            auto* job = consoleJob(id); if (!job) return;
            job->state = ok ? JobDone : JobFailed; job->finished = QDateTime::currentMSecsSinceEpoch(); job->notice = notice.left(DeskLimits::longestOutput);
            consoleChanged();
        };
        commands_->setConsole(this, std::move(console));
        snapshotCommands(false);
    }
    // Console changes in one event-loop pass render once.
    void consoleChanged()
    {
        if (renderQueued_) return;
        renderQueued_ = true;
        QTimer::singleShot(0, this, [this] { renderQueued_ = false; renderTimeline(); });
    }
    // Runs on every desk tick, a quarter second apart: notes the commands that
    // came or went, and refreshes the elapsed time of runs still in progress
    // once a second.
    void tickConsole()
    {
        if (!commands_) return;
        if (commands_->revision() != commandRevision_) snapshotCommands(consoleClock_.elapsed() > 2000);
        const bool running = std::any_of(jobs_.begin(), jobs_.end(), [](const ConsoleJob& job) { return job.state == JobRunning; });
        if (running && consoleClock_.elapsed() - renderedAt_ >= 1000) consoleChanged();
    }
    static QString ownerLabel(const QString& owner)
    {
        if (owner == QStringLiteral("partyStage")) return QStringLiteral("pozornica");
        if (owner == QStringLiteral("partyRequestPanel")) return QStringLiteral("konzola");
        if (owner == QStringLiteral("partyDance")) return QStringLiteral("ples");
        if (owner == QStringLiteral("partyCommandsFile")) return QStringLiteral("datoteka");
        if (owner == QStringLiteral("partyCommandsAgent")) return QStringLiteral("agent");
        return owner.isEmpty() ? QStringLiteral("modul") : owner;
    }
    // Notes the commands added (⊕) or removed (⊖) by modules since the last
    // check, with the number of live commands afterwards.
    void snapshotCommands(bool announce)
    {
        commandRevision_ = commands_->revision();
        QMap<QString, QString> now;
        for (const auto* command : commands_->list()) now.insert(command->name, commands_->ownerOf(command));
        if (announce) {
            QMap<QString, QStringList> added, removed;
            for (auto i = now.begin(); i != now.end(); ++i)
                if (!commandOwners_.contains(i.key()) || commandOwners_.value(i.key()) != i.value()) added[i.value()] << QStringLiteral("/") + i.key();
            for (auto i = commandOwners_.begin(); i != commandOwners_.end(); ++i)
                if (!now.contains(i.key())) removed[i.value()] << QStringLiteral("/") + i.key();
            const qint64 at = QDateTime::currentMSecsSinceEpoch();
            const QString live = QStringLiteral("(%1 naredbi)").arg(now.size());
            for (auto i = added.begin(); i != added.end(); ++i)
                notes_.push_back({at, QStringLiteral("⊕ %1: %2 %3").arg(ownerLabel(i.key()), i.value().join(QStringLiteral(", ")), live)});
            for (auto i = removed.begin(); i != removed.end(); ++i)
                notes_.push_back({at, QStringLiteral("⊖ %1: %2 %3").arg(ownerLabel(i.key()), i.value().join(QStringLiteral(", ")), live)});
            while (notes_.size() > DeskLimits::mostNotes) notes_.erase(notes_.begin());
            if (!added.isEmpty() || !removed.isEmpty()) consoleChanged();
        }
        commandOwners_ = now;
    }
    // A /name in console text that refers to a live command becomes a link
    // that puts the command into the Magic box.
    QString linkCommands(const QString& words) const
    {
        static const QRegularExpression token(QStringLiteral("(^|[\\s(,·:])/([\\p{L}\\p{N}_!?-]+)"), QRegularExpression::UseUnicodePropertiesOption);
        QString html; qsizetype last = 0;
        auto matches = token.globalMatch(words);
        while (matches.hasNext()) {
            const auto match = matches.next();
            const auto* command = commands_ ? commands_->find(match.captured(2)) : nullptr;
            if (!command) continue;
            const QString inserted = QStringLiteral("/") + match.captured(2) + (command->usage.isEmpty() ? QString() : QStringLiteral(" "));
            html += words.mid(last, match.capturedStart(2) - 1 - last).toHtmlEscaped();
            html += chatLink(QStringLiteral("insert"), QString::fromUtf8(QUrl::toPercentEncoding(inserted)), QStringLiteral("color:") + ConsoleStyle::command,
                             QStringLiteral("/") + match.captured(2).toHtmlEscaped());
            last = match.capturedEnd(2);
        }
        return html + words.mid(last).toHtmlEscaped();
    }
    // A non-breaking space keeps a number and its unit on one line.
    static QString duration(qint64 ms)
    {
        const QChar keep(0x00A0);
        constexpr qint64 minute = 60 * msPerSecond;
        if (ms < msPerSecond) return QString::number(ms) + keep + QStringLiteral("ms");
        if (ms < minute) return QString::number(ms / double(msPerSecond), 'f', 1).replace(QLatin1Char('.'), QLatin1Char(',')) + keep + QStringLiteral("s");
        return QString::number(ms / minute) + keep + QStringLiteral("min") + keep + QString::number((ms % minute) / msPerSecond) + keep + QStringLiteral("s");
    }
    // The console's layout in pixels: a run nested `depth` deep is indented
    // indent plus nestStep per level, at most deepest levels; a nested run's
    // heading moves left by its mark's width; a top run's heading has
    // headingTop above it and its last row lastGap below, and a nested run's
    // last row nestedGap; a note has noteTop above and noteBottom below. A run
    // waiting longer than slowMs shows that it is still waiting for an answer.
    struct ConsoleLayout {
        static constexpr int indent = 14, nestStep = 22, deepest = 6, markWidth = 18, headingTop = 9, lastGap = 10, nestedGap = 2, noteTop = 6, noteBottom = 8;
        static constexpr qint64 slowMs = 60000;
        static int left(int depth) { return indent + nestStep * depth; }
        static int endGap(int depth) { return depth ? nestedGap : lastGap; }
    };
    QString consoleRow(int depth, const QString& mark, const QString& colour, const QString& html, int top = 0, int bottom = 0) const
    {
        return QStringLiteral("<p style='margin:%1px 0 %2px %3px;font-family:\"DejaVu Sans Mono\",monospace;font-size:%4px;color:%5'>"
                              "<span style='color:%6'>%7</span> %8</p>")
            .arg(top).arg(bottom).arg(ConsoleLayout::left(depth)).arg(UiMetrics::small).arg(ConsoleStyle::text, colour, mark, html);
    }
    QString jobHtml(const ConsoleJob& job) const
    {
        using C = ConsoleLayout;
        const int depth = std::min(job.depth, C::deepest);
        party::CommandCall parsed; party::parseCommand(job.line, parsed);
        const QString arguments = parsed.arguments.isEmpty() ? QString()
            : QStringLiteral(" <span style='color:%1'>%2</span>").arg(ConsoleStyle::arguments, parsed.arguments.toHtmlEscaped());
        // A nested run shares its parent's time and usually its sender, so its
        // heading shows only its number, and its sender when that differs.
        const auto* parent = job.parent ? consoleJob(job.parent) : nullptr;
        const QString meta = parent ? (parent->sender == job.sender ? QStringLiteral("#%1").arg(job.id)
                                                                     : QStringLiteral("#%1&nbsp;&nbsp;%2").arg(job.id).arg(job.sender.toHtmlEscaped()))
            : QStringLiteral("#%1&nbsp;&nbsp;%2&nbsp;&nbsp;%3").arg(job.id)
                  .arg(QDateTime::fromMSecsSinceEpoch(job.started).toString(QStringLiteral("HH:mm:ss")), job.sender.toHtmlEscaped());
        const QString link = chatLink(QStringLiteral("job"), QString::number(job.id), QStringLiteral("color:") + ConsoleStyle::command,
                                      (depth ? QStringLiteral("↳") : QStringLiteral("›")) + QStringLiteral(" /") + parsed.word.toHtmlEscaped());
        QString html = QStringLiteral("<p style='margin:%1px 0 2px %2px;font-family:\"DejaVu Sans Mono\",monospace;font-size:%3px'>%4%5"
                                      "<span style='color:%6;font-size:%7px'>&nbsp;&nbsp;%8</span></p>")
            .arg(QString::number(depth ? C::nestedGap : C::headingTop), QString::number(depth ? C::left(depth) - C::markWidth : 0), QString::number(UiMetrics::secondary),
                 link, arguments, ConsoleStyle::muted, QString::number(UiMetrics::small), meta);
        // Output lines and the runs started by this run, in chronological
        // order; a step's announcement comes before the run started by the
        // step.
        struct Item { quint64 seq; const ConsoleLine* line; const ConsoleJob* child; };
        std::vector<Item> items;
        for (const auto& line : job.output) items.push_back({line.seq, &line, nullptr});
        for (const auto& child : jobs_) if (child.parent == job.id) items.push_back({child.seq, nullptr, &child});
        std::stable_sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.seq < b.seq; });
        if (job.omitted)
            html += consoleRow(depth, QStringLiteral("⋯"), ConsoleStyle::warning,
                               QStringLiteral("izostavljeno ranijih redaka: %1 (konzola čuva zadnjih %2)").arg(job.omitted).arg(consoleOutputLimit));
        for (const auto& item : items) {
            if (item.child) { html += jobHtml(*item.child); continue; }
            const auto& line = *item.line;
            const bool error = line.kind == party::Output::Error, warning = line.kind == party::Output::Warning;
            const bool progress = line.kind == party::Output::Progress, missing = line.kind == party::Output::Missing;
            html += consoleRow(depth, error ? QStringLiteral("✗") : warning ? QStringLiteral("⚠") : progress ? QStringLiteral("→")
                                      : missing ? QStringLiteral("⊗") : QStringLiteral("&nbsp;"),
                               error ? ConsoleStyle::error : warning || missing ? ConsoleStyle::warning : progress ? ConsoleStyle::progress : ConsoleStyle::muted,
                               linkCommands(line.text));
        }
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (job.state == JobRunning) {
            // A running job's row is a wait: it shows once the job has lasted
            // (scene::Fade::waitSeconds), so a quick command shows only its
            // outcome. The console is a log redrawn when it changes, so the
            // row comes in with the next redraw and does not fade.
            const qint64 waited = now - job.started;
            if (waited >= qint64(scene::Fade::waitSeconds * 1000))
                html += waited >= C::slowMs
                    ? consoleRow(depth, QStringLiteral("⋯"), ConsoleStyle::warning, WaitWords::jobSlow.arg(duration(waited)), 0, C::endGap(depth))
                    : consoleRow(depth, QStringLiteral("⋯"), ConsoleStyle::progress, WaitWords::jobRunning.arg(duration(waited)), 0, C::endGap(depth));
        } else if (job.state == JobInterrupted) {
            html += consoleRow(depth, QStringLiteral("⊘"), ConsoleStyle::warning, QStringLiteral("prekinuto: pozornica je ponovo učitana"), 0, C::endGap(depth));
        } else {
            const bool ok = job.state == JobDone;
            const QString words = job.notice.isEmpty() ? (ok ? QStringLiteral("gotovo") : QStringLiteral("nije uspjelo")) : job.notice;
            html += consoleRow(depth, ok ? QStringLiteral("✓") : QStringLiteral("✗"), ok ? ConsoleStyle::ok : ConsoleStyle::error,
                               linkCommands(words) + QStringLiteral("&nbsp;&nbsp;<span style='color:%1'>%2</span>").arg(ConsoleStyle::muted, duration(job.finished - job.started)),
                               0, C::endGap(depth));
        }
        return html;
    }
    QString noteHtml(const ConsoleNote& note) const
    {
        return consoleRow(0, QStringLiteral("&nbsp;"), ConsoleStyle::muted, QStringLiteral("<span style='color:%1'>%2&nbsp;&nbsp;%3</span>")
            .arg(ConsoleStyle::muted, QDateTime::fromMSecsSinceEpoch(note.at).toString(QStringLiteral("HH:mm:ss")), linkCommands(note.text)),
            ConsoleLayout::noteTop, ConsoleLayout::noteBottom);
    }
    bool consoleVisible() const { return commands_ && commands_->hasConsole() && consoleView_ != QStringLiteral("razgovor"); }
    void setConsoleView(const QString& view)
    {
        consoleView_ = view; unseenMessages_ = 0;
        showPresence(presenceBase_); renderTimeline(true);
    }
    // The line above the transcript shows the view's name when the view hides
    // a part of the transcript.
    void showPresence(const QString& base)
    {
        presenceBase_ = base;
        QString words = base;
        if (consoleView_ == QStringLiteral("konzola"))
            words += unseenMessages_ ? QStringLiteral(" (samo konzola, skrivenih poruka: %1)").arg(unseenMessages_) : QStringLiteral(" (samo konzola)");
        else if (consoleView_ == QStringLiteral("razgovor")) words += QStringLiteral(" (samo razgovor)");
        presenceWords_ = words; presenceDue_ = true;
    }
    void putInComposer(const QString& line)
    {
        if (line.isEmpty()) return;
        setComposerText(line, int(line.size()), int(line.size())); composerChanged(); message_->setFocus();
    }
    // Shell-style history of the commands typed here, kept across restarts.
    void remember(const QString& line)
    {
        if (history_.isEmpty() || history_.last() != line) history_.append(line);
        while (history_.size() > DeskLimits::mostHistory) history_.removeFirst();
        QSettings(QStringLiteral("qtra"), QStringLiteral("party")).setValue(QStringLiteral("commandHistory"), history_);
        historyIndex_ = -1;
    }
    bool browsingHistory() const
    {
        return historyIndex_ >= 0 && historyIndex_ < history_.size() && message_->toPlainText() == history_[historyIndex_];
    }
    void stepHistory(int direction)
    {
        if (!browsingHistory()) { historyDraft_ = message_->toPlainText(); historyIndex_ = int(history_.size()); }
        historyIndex_ = std::max(0, historyIndex_ + direction);
        if (historyIndex_ >= history_.size()) {
            // Past the newest line the draft returns, even an empty one.
            historyIndex_ = -1;
            setComposerText(historyDraft_, int(historyDraft_.size()), int(historyDraft_.size())); composerChanged();
            return;
        }
        const QString line = history_[historyIndex_];
        const int index = historyIndex_;
        putInComposer(line);
        historyIndex_ = index;
    }
    // Returns the console's state for the stage's handover entry, so the
    // console survives a reload of the stage module.
    QJsonObject consoleState() const
    {
        QJsonArray jobs, notes;
        for (const auto& job : jobs_) {
            QJsonArray output;
            for (const auto& line : job.output)
                output.append(QJsonObject{{QStringLiteral("at"), line.at}, {QStringLiteral("kind"), int(line.kind)}, {QStringLiteral("text"), line.text},
                                          {QStringLiteral("seq"), qint64(line.seq)}});
            jobs.append(QJsonObject{{QStringLiteral("id"), qint64(job.id)}, {QStringLiteral("parent"), qint64(job.parent)}, {QStringLiteral("depth"), job.depth},
                {QStringLiteral("seq"), qint64(job.seq)}, {QStringLiteral("started"), job.started}, {QStringLiteral("finished"), job.finished}, {QStringLiteral("line"), job.line},
                {QStringLiteral("sender"), job.sender}, {QStringLiteral("notice"), job.notice}, {QStringLiteral("state"), int(job.state)},
                {QStringLiteral("output"), output}, {QStringLiteral("omitted"), job.omitted}});
        }
        for (const auto& note : notes_) notes.append(QJsonObject{{QStringLiteral("at"), note.at}, {QStringLiteral("text"), note.text}});
        return QJsonObject{{QStringLiteral("next"), qint64(nextJob_)}, {QStringLiteral("seq"), qint64(consoleSeq_)},
                {QStringLiteral("view"), consoleView_}, {QStringLiteral("jobs"), jobs}, {QStringLiteral("notes"), notes}};
    }
    void restoreConsole(const QJsonObject& saved)
    {
        if (saved.isEmpty()) return;
        nextJob_ = std::max<quint64>(1, quint64(number(saved, "next", 1))); consoleSeq_ = quint64(number(saved, "seq", 0));
        const QString view = text(saved, "view");
        if (view == QStringLiteral("razgovor") || view == QStringLiteral("konzola")) consoleView_ = view;
        for (const auto& value : saved.value(QStringLiteral("jobs")).toArray()) {
            const auto object = value.toObject();
            ConsoleJob job; job.id = quint64(number(object, "id", 0)); job.parent = quint64(number(object, "parent", 0)); job.seq = quint64(number(object, "seq", 0));
            job.depth = int(number(object, "depth", 0)); job.started = qint64(number(object, "started", 0));
            job.finished = qint64(number(object, "finished", 0)); job.line = text(object, "line"); job.sender = text(object, "sender");
            job.notice = text(object, "notice"); job.state = JobState(std::clamp(int(number(object, "state", 0)), 0, 3));
            job.omitted = std::max(0, int(number(object, "omitted", 0)));
            // Their callbacks belonged to the previous generation.
            if (job.state == JobRunning) job.state = JobInterrupted;
            for (const auto& line : object.value(QStringLiteral("output")).toArray()) {
                const auto row = line.toObject();
                job.output.push_back({qint64(number(row, "at", 0)), party::Output(std::clamp(int(number(row, "kind", 0)), 0, 4)), text(row, "text"),
                                      quint64(number(row, "seq", 0))});
            }
            if (job.id) jobs_.push_back(std::move(job));
        }
        for (const auto& value : saved.value(QStringLiteral("notes")).toArray())
            notes_.push_back({qint64(number(value.toObject(), "at", 0)), text(value.toObject(), "text")});
        showPresence(presenceBase_); renderTimeline(true);
    }
    QJsonObject consoleStatus() const
    {
        static const char* states[] = {"running", "ok", "failed", "interrupted"};
        static const char* kinds[] = {"info", "progress", "warning", "error", "missing"};
        QJsonArray jobs, notes;
        for (auto job = jobs_.size() > DeskLimits::keptJobs ? jobs_.end() - DeskLimits::keptJobs : jobs_.begin(); job != jobs_.end(); ++job) {
            QJsonArray output;
            for (const auto& line : job->output) output.append(QJsonObject{{QStringLiteral("kind"), kinds[int(line.kind)]}, {QStringLiteral("text"), line.text}});
            jobs.append(QJsonObject{{QStringLiteral("id"), qint64(job->id)}, {QStringLiteral("parent"), qint64(job->parent)}, {QStringLiteral("depth"), job->depth},
                {QStringLiteral("line"), job->line}, {QStringLiteral("sender"), job->sender}, {QStringLiteral("state"), states[job->state]},
                {QStringLiteral("notice"), job->notice}, {QStringLiteral("output"), output}, {QStringLiteral("omitted"), job->omitted}});
        }
        for (const auto& note : notes_) notes.append(note.text);
        return {{QStringLiteral("view"), consoleView_}, {QStringLiteral("attached"), commands_ && commands_->hasConsole()},
                {QStringLiteral("jobs"), jobs}, {QStringLiteral("notes"), notes}, {QStringLiteral("unseenMessages"), unseenMessages_},
                {QStringLiteral("history"), QJsonArray::fromStringList(history_.mid(std::max<qsizetype>(0, history_.size() - DeskLimits::statusHistory)))},
                {QStringLiteral("browsingHistory"), browsingHistory()}, {QStringLiteral("presence"), presenceWords_}};
    }
    quint64 nextJobId() const { return nextJob_; }
    using Done = std::function<void(QJsonObject, QString)>;
    QNetworkReply* call(const QString& path, const QJsonObject* data, Done done)
    {
        const QUrl endpoint = base_.resolved(QUrl(path));
        QNetworkRequest request(endpoint); request.setTransferTimeout(DeskPace::requestTimeoutMs);
        request.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
        auto* reply = data ? network_.post(request, QJsonDocument(*data).toJson(QJsonDocument::Compact)) : network_.get(request);
        connect(reply, &QNetworkReply::finished, this, [reply, done = std::move(done)] {
            const QJsonDocument document = QJsonDocument::fromJson(replyBody(reply));
            const QJsonObject object = document.object();
            QString error = text(object, "error");
            if (error.isEmpty() && reply->error() != QNetworkReply::NoError) error = reply->errorString();
            if (error.isEmpty() && !document.isObject()) error = QStringLiteral("DJ service returned an unreadable response");
            done(object, error); reply->deleteLater();
        });
        return reply;
    }
    void cancelSearch()
    {
        if (activeSearchId_.isEmpty()) return;
        const QString id = activeSearchId_; const QUrl base = activeSearchBase_;
        activeSearchId_.clear();
        const auto reply = activeSearchReply_; activeSearchReply_.clear();
        dropReply(reply, this);
        // The cancellation's network manager is a child of the application, so
        // the request outlives this desk during a hot reload of the stage
        // alone. The request contains only the opaque ID of the search already
        // dispatched, and not the draft.
        auto* cancellation = new QNetworkAccessManager(QCoreApplication::instance());
        QNetworkRequest request(base.resolved(QUrl(QStringLiteral("/api/search/cancel"))));
        request.setTransferTimeout(DeskPace::cancelTimeoutMs); request.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
        const QJsonObject data{{QStringLiteral("searchId"), id}};
        auto* cancelled = cancellation->post(request, QJsonDocument(data).toJson(QJsonDocument::Compact));
        connect(cancelled, &QNetworkReply::finished, cancellation, &QObject::deleteLater);
    }
    void search()
    {
        if (!selectedTrack_.isEmpty() || searchIntent() == QStringLiteral("chat")) return;
        const int shortest = guestBound("query", "shortest"), longest = guestBound("query", "longest");
        if (shortest < 0 || longest < 0) return;
        const QString query = message_->toPlainText().simplified().left(longest);
        if (query.size() < shortest) return;
        cancelSearch();
        const quint64 version = searchVersion_; const QString id = uuid();
        activeSearchId_ = id; activeSearchBase_ = base_;
        QUrlQuery args; args.addQueryItem(QStringLiteral("q"), query); args.addQueryItem(QStringLiteral("searchId"), id);
        activeSearchReply_ = call(QStringLiteral("/api/search?") + args.toString(QUrl::FullyEncoded), nullptr, [this, version, id](QJsonObject data, QString error) {
            if (id != activeSearchId_ || version != searchVersion_ || !selectedTrack_.isEmpty()) return;
            if (error.isEmpty() && text(data, "searchId") != id) error = QStringLiteral("Odgovor pretrage ne pripada ovom upitu.");
            if (!error.isEmpty()) cancelSearch();
            else { activeSearchId_.clear(); activeSearchReply_.clear(); }
            results_->setEnabled(true); searchActivity_->setRange(0, 1); searchActivity_->setValue(0);
            if (error.isEmpty() && data.value(QStringLiteral("cancelled")).toBool()) { clearSearchResults(); return; }
            if (!error.isEmpty()) {
                { const QSignalBlocker block(results_); results_->clear(); }
                suggestionHint(QStringLiteral("Pretraga trenutačno ne radi.\nPoruku i dalje možeš poslati DJ-u."), QStringLiteral("error"));
                setNotice(error); return;
            }
            showTracks(data.value(QStringLiteral("tracks")).toArray());
        });
    }
    static QJsonObject matchDetails(const QJsonObject& track)
    {
        if (track.contains(QStringLiteral("matchBasis")))
            return {{QStringLiteral("basis"), track.value(QStringLiteral("matchBasis"))},
                    {QStringLiteral("rationale"), track.value(QStringLiteral("rationale"))},
                    {QStringLiteral("confidence"), track.value(QStringLiteral("confidence"))},
                    {QStringLiteral("sources"), track.value(QStringLiteral("sources"))}};
        return track.value(QStringLiteral("match")).toObject();
    }
    static QString matchBasis(const QJsonObject& track)
    {
        const QString basis = text(matchDetails(track), "basis");
        if (basis == QStringLiteral("title")) return QStringLiteral("Po naslovu");
        if (basis == QStringLiteral("literal_lyrics")) return QStringLiteral("Doslovni stih");
        if (basis == QStringLiteral("semantic")) return QStringLiteral("Po značenju");
        return {};
    }
    // Returns how a description matched a song, as plain text for an open song
    // row and the selected song's page: the basis, the resolver's rationale,
    // its confidence and up to four http(s) sources. The text is empty for a
    // plain catalogue result, so such a result does not get an invented
    // explanation. The text is plain, so the supplied words are shown as
    // written and not read as markup.
    static QString matchText(const QJsonObject& track)
    {
        const QString basis = matchBasis(track);
        if (basis.isEmpty()) return {};
        const auto match = matchDetails(track);
        QString words = basis;
        if (const QString rationale = text(match, "rationale").trimmed(); !rationale.isEmpty())
            words += QStringLiteral(": ") + rationale;
        const auto confidence = match.value(QStringLiteral("confidence"));
        constexpr int percent = 100;
        if (confidence.isDouble() && std::isfinite(confidence.toDouble()) && confidence.toDouble() >= 0 && confidence.toDouble() <= 1)
            words += QStringLiteral("\nProcjena podudaranja: %1%").arg(qRound(confidence.toDouble() * percent));
        int shown = 0;
        for (const auto& value : match.value(QStringLiteral("sources")).toArray()) {
            const auto source = value.toObject(); const QUrl url(text(source, "url"), QUrl::StrictMode);
            if (!url.isValid() || url.host().isEmpty() || !url.userInfo().isEmpty()
                || (url.scheme() != QStringLiteral("https") && url.scheme() != QStringLiteral("http"))) continue;
            words += QStringLiteral("\n%1 %2").arg(text(source, "label", url.host()), url.toDisplayString(QUrl::FullyEncoded));
            if (++shown == DeskLimits::mostSources) break;
        }
        return words;
    }
    void showTracks(const QJsonArray& tracks, const QString& note = {})
    {
        cancelResultArtwork();
        const QSignalBlocker block(results_); results_->clear(); results_->setEnabled(true);
        // The delegate does not draw the items' own text; that text is elided
        // to the width beside a cover.
        constexpr int narrowest = 100, beside = 140;
        const QFontMetrics fm(stageFont(UiMetrics::body)); const int width = std::max(narrowest, suggestions_->width() - beside);
        // A cover that has not arrived yet: a quiet gradient with a note.
        constexpr int side = MagicRow::coverPixels;
        QPixmap placeholder(side, side); placeholder.fill(Qt::transparent);
        {
            constexpr int noteAlpha = 150, notePixels = 54;
            QPainter p(&placeholder); p.setRenderHint(QPainter::Antialiasing);
            QLinearGradient shade(0, 0, side, side); shade.setColorAt(0, QColor("#2a4a63")); shade.setColorAt(1, QColor("#16263a"));
            p.fillRect(placeholder.rect(), shade);
            QColor note = deskPalette().accent; note.setAlpha(noteAlpha);
            p.setPen(note); p.setFont(stageFont(notePixels)); p.drawText(placeholder.rect(), Qt::AlignCenter, QStringLiteral("♪"));
        }
        for (const auto& value : tracks) {
            if (results_->count() >= DeskLimits::mostResults) break;
            const QJsonObject track = value.toObject();
            if (text(track, "uri").isEmpty()) continue;
            const QString basis = matchBasis(track);
            QString label = fm.elidedText(text(track, "title"), Qt::ElideRight, width)
                + QStringLiteral("\n") + fm.elidedText(text(track, "artist"), Qt::ElideRight, width);
            if (!basis.isEmpty()) label += QStringLiteral("\n") + basis;
            auto* item = new QListWidgetItem(label, results_);
            const QString artwork = coverUrl(track);
            const QImage* cached = resultArtCache_.object(artwork);
            item->setIcon(QIcon(cached ? QPixmap::fromImage(*cached) : placeholder));
            item->setData(Qt::UserRole + 1, cached != nullptr);
            item->setData(Qt::UserRole, track.toVariantMap());
            item->setData(MagicKindRole, MagicSong); item->setData(MagicNameRole, text(track, "title"));
            item->setData(MagicMoreRole, matchText(track));
            // Asking for the playing song, or for one already queued, does not
            // change the queue, so such a row is tagged.
            const QString uri = text(track, "uri");
            if (uri == playingUri_) { item->setData(MagicTagRole, QStringLiteral("upravo svira")); item->setData(MagicLiveRole, true); }
            else if (queuedUris_.contains(uri)) item->setData(MagicTagRole, QStringLiteral("već u redu"));
            item->setData(MagicUsageRole, text(track, "artist")); item->setData(MagicDetailRole, basis.toLower());
            const double duration = number(track, "durationMs", 0);
            if (duration > 0) {
                const int seconds = int(std::round(duration / msPerSecond));
                item->setData(MagicTimeRole, QStringLiteral("%1:%2").arg(seconds / 60).arg(seconds % 60, 2, 10, QLatin1Char('0')));
            }
            if (!artwork.isEmpty() && !cached && !resultArtQueue_.contains(artwork)) resultArtQueue_.enqueue(artwork);
        }
        results_->setCurrentRow(-1); results_->setCompletion(false);
        if (results_->count()) {
            suggestions_->setCurrentWidget(results_); suggestionState_ = QStringLiteral("results"); updateSuggestionOverlay();
        } else suggestionHint(note.isEmpty() ? QStringLiteral("Nema pjesama za taj upit.\nPoruku možeš poslati DJ-u.") : note,
                              QStringLiteral("empty"));
        if (!note.isEmpty()) setNotice(note);
        fetchResultArtwork();
    }
    void cancelResultArtwork()
    {
        ++resultArtVersion_; resultArtQueue_.clear();
        const auto pending = resultArtReplies_; resultArtReplies_.clear();
        for (const auto& reply : pending) dropReply(reply, this);
    }
    void fetchResultArtwork()
    {
        while (resultArtReplies_.size() < DeskLimits::resultDownloads && !resultArtQueue_.isEmpty()) {
            const QString url = resultArtQueue_.dequeue(); const quint64 version = resultArtVersion_;
            QNetworkRequest request{QUrl(url)}; request.setTransferTimeout(Cover::downloadMs);
            request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
            auto* reply = resultArtNetwork_.get(request); resultArtReplies_.insert(url, reply);
            auto bytes = std::make_shared<QByteArray>(); auto oversized = std::make_shared<bool>(false);
            const auto consume = [this, reply, version, bytes, oversized] {
                if (version != resultArtVersion_ || *oversized) return;
                if (readBounded(reply, *bytes, Cover::largestBytes)) { *oversized = true; reply->abort(); }
            };
            connect(reply, &QNetworkReply::readyRead, this, consume);
            connect(reply, &QNetworkReply::finished, this, [this, reply, url, version, bytes, oversized, consume] {
                if (version != resultArtVersion_) { reply->deleteLater(); return; }
                consume(); resultArtReplies_.remove(url);
                if (!*oversized && reply->error() == QNetworkReply::NoError) {
                    QString error; const QImage image = decodeCover(*bytes, Cover::resultSide, error);
                    if (!image.isNull()) {
                        resultArtCache_.insert(url, new QImage(image));
                        for (int i = 0; i < results_->count(); ++i) {
                            auto* item = results_->item(i);
                            if (coverUrl(QJsonObject::fromVariantMap(item->data(Qt::UserRole).toMap())) == url) {
                                item->setIcon(QIcon(QPixmap::fromImage(image))); item->setData(Qt::UserRole + 1, true);
                            }
                        }
                    }
                }
                reply->deleteLater(); fetchResultArtwork();
            });
        }
    }
    void cancelDescription()
    {
        descriptionPoll_.stop(); descriptionActive_ = false; descriptionBusy_ = false;
        descriptionId_.clear(); descriptionStatus_.clear();
    }
    void applyDescriptionReply(const QJsonObject& data, const QString& error)
    {
        descriptionBusy_ = false;
        const auto search = data.value(QStringLiteral("search")).toObject();
        const QString id = search.value(QStringLiteral("id")).toVariant().toString(), status = text(search, "status");
        if (!error.isEmpty() || id.isEmpty() || (status != QStringLiteral("pending") && status != QStringLiteral("resolved"))
            || (!descriptionId_.isEmpty() && descriptionId_ != id)) {
            descriptionPoll_.stop(); descriptionStatus_ = QStringLiteral("error");
            searchActivity_->setRange(0, 1); searchActivity_->setValue(0);
            suggestionHint(QStringLiteral("Pretraga po opisu nije dovršena.\nMožeš pokušati ponovno ili urediti upit."), QStringLiteral("description-error"));
            setNotice(error.isEmpty() ? QStringLiteral("DJ je vratio nečitljiv odgovor pretrage.") : error);
            updateComposerMode(); return;
        }
        descriptionId_ = id; descriptionStatus_ = status;
        if (status == QStringLiteral("pending")) {
            const QString note = text(search, "note");
            suggestionHint(note.isEmpty() ? QStringLiteral("DJ traži pjesmu po opisu…\nRezultati će se pojaviti ovdje.") : note,
                           QStringLiteral("description-pending"));
            searchActivity_->setRange(0, 0); descriptionPoll_.start();
        } else {
            descriptionPoll_.stop(); searchActivity_->setRange(0, 1); searchActivity_->setValue(0);
            showTracks(search.value(QStringLiteral("tracks")).toArray(), text(search, "note"));
        }
        updateComposerMode();
    }
    void beginDescription(bool restoring = false)
    {
        const QString words = message_->toPlainText().trimmed();
        if (!describable(words) || !selectedTrack_.isEmpty() || requestBusy_ || messageBusy_ || recallBusy_ || descriptionBusy_) return;
        searchOverride_ = QStringLiteral("music");
        if (!restoring && !(descriptionStatus_ == QStringLiteral("error") && descriptionText_ == words)) descriptionRequestId_ = uuid();
        if (descriptionRequestId_.isEmpty()) descriptionRequestId_ = uuid();
        cancelSearch(); cancelResultArtwork(); ++searchVersion_; searchDelay_.stop(); descriptionPoll_.stop();
        descriptionText_ = words; descriptionId_.clear(); descriptionStatus_ = QStringLiteral("pending");
        descriptionActive_ = true; descriptionBusy_ = true; results_->setEnabled(false);
        suggestionHint(QStringLiteral("DJ traži pjesmu po opisu…\nRezultati će se pojaviti ovdje."), QStringLiteral("description-pending"));
        searchActivity_->setRange(0, 0); updateComposerMode();
        const quint64 version = searchVersion_;
        const QJsonObject data{{QStringLiteral("guestId"), guestId_}, {QStringLiteral("requestId"), descriptionRequestId_},
                              {QStringLiteral("text"), words}};
        call(QStringLiteral("/api/search/describe"), &data, [this, version](QJsonObject data, QString error) {
            if (version != searchVersion_ || !descriptionActive_ || !selectedTrack_.isEmpty()) return;
            applyDescriptionReply(data, error);
        });
    }
    void pollDescription()
    {
        if (!descriptionActive_ || descriptionBusy_ || descriptionId_.isEmpty() || !selectedTrack_.isEmpty()) return;
        descriptionBusy_ = true; const quint64 version = searchVersion_; const QString id = descriptionId_;
        QUrlQuery query; query.addQueryItem(QStringLiteral("id"), id);
        call(QStringLiteral("/api/search/describe?") + query.toString(QUrl::FullyEncoded), nullptr,
             [this, version, id](QJsonObject data, QString error) {
            if (version != searchVersion_ || !descriptionActive_ || id != descriptionId_ || !selectedTrack_.isEmpty()) return;
            applyDescriptionReply(data, error);
        });
    }
    void requestTrack()
    {
        if (requestBusy_ || selectedTrack_.isEmpty()) return;
        const QString uri = text(selectedTrack_, "uri"); if (uri.isEmpty()) return;
        const QString words = message_->toPlainText().trimmed();
        const int longestDedication = guestBound("dedication", "longest");
        if (longestDedication < 0) { setNotice(boundsMissing()); return; }
        if (words.size() > longestDedication) {
            setNotice(QStringLiteral("Posveta može imati do %1 znakova.").arg(longestDedication)); return;
        }
        const QString signature = uri + QChar('\n') + name() + QChar('\n') + words;
        if (signature != lastRequestSignature_) { requestId_ = uuid(); lastRequestSignature_ = signature; }
        QJsonObject data{{QStringLiteral("requestId"), requestId_}, {QStringLiteral("uri"), uri},
                         {QStringLiteral("requestedBy"), name()}, {QStringLiteral("dedication"), words}};
        requestBusy_ = true; updateComposerMode(); waitNotice(WaitWords::sendingRequest);
        call(QStringLiteral("/api/request"), &data, [this, title = text(selectedTrack_, "title"), words](QJsonObject data, QString error) {
            requestBusy_ = false;
            if (!error.isEmpty()) { updateComposerMode(); setNotice(error); return; }
            const QString status = text(data, "status", text(data.value(QStringLiteral("request")).toObject(), "status"));
            setNotice(title + (status == QStringLiteral("queued") ? QStringLiteral(" — dodano u red.") : QStringLiteral(" — zahtjev je stigao DJ-u.")));
            selectedTrack_ = {}; savedQuery_.clear(); lastRequestSignature_.clear();
            if (message_->toPlainText().trimmed() == words) setComposerText(QString(), 0, 0);
            updateComposerMode(); composerChanged();
        });
    }
    void appendMessages(const QJsonArray& incoming, bool changed = false, bool followBottom = false)
    {
        bool conversationActivity = false;
        for (const auto& value : incoming) {
            const auto message = value.toObject(); const QString id = message.value(QStringLiteral("id")).toVariant().toString();
            if (id.isEmpty() || withdrawnIds_.contains(id)) continue;
            if (messageIds_.contains(id)) {
                for (qsizetype i = 0; i < messages_.size(); ++i) {
                    const auto previous = messages_[i].toObject();
                    if (previous.value(QStringLiteral("id")).toVariant().toString() == id) {
                        if (previous != message) {
                            conversationActivity |= text(previous, "text") != text(message, "text");
                            messages_[i] = message; changed = true;
                        }
                        break;
                    }
                }
                continue;
            }
            messageIds_.insert(id); messages_.append(message); changed = true; conversationActivity = true;
            if (consoleView_ == QStringLiteral("konzola")) ++unseenMessages_;
        }
        if (conversationActivity) restartQuiet(QStringLiteral("conversation"));
        if (!changed) {
            if (followBottom) animateChatToBottom();
            return;
        }
        renderTimeline(followBottom);
    }
    // The transcript is one timeline: guest and DJ messages, and the console's
    // command runs and notes, in chronological order. The view can show all of
    // it, only the conversation or only the console.
    void renderTimeline(bool followBottom = false)
    {
        auto* scroll = chat_->verticalScrollBar();
        const bool atBottom = followBottom || scroll->value() >= scroll->maximum() - DeskLayout::atEnd || followingBottom_;
        stopChatScroll(QStringLiteral("rendered")); followingBottom_ = false;
        const int oldScroll = scroll->value();
        struct Entry { qint64 at; quint64 order; QString html; };
        std::vector<Entry> entries;
        if (consoleView_ != QStringLiteral("konzola")) {
            for (const auto& value : messages_) {
                const auto message = value.toObject();
                entries.push_back({qint64(number(message, "createdAt", 0)), message.value(QStringLiteral("id")).toVariant().toULongLong(),
                                   messageHtml(message)});
            }
        }
        if (consoleView_ != QStringLiteral("razgovor")) {
            for (const auto& job : jobs_) if (!job.parent || !consoleJob(job.parent)) entries.push_back({job.started, job.id, jobHtml(job)});
            for (const auto& note : notes_) entries.push_back({note.at, 0, noteHtml(note)});
        }
        std::stable_sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
            return a.at != b.at ? a.at < b.at : a.order < b.order;
        });
        QString html;
        for (const auto& entry : entries) html += entry.html;
        ++transcriptRenders_;
        // setHtml puts the scroll bar back at the top; the same HTML is not written.
        if (showLook(chat_, {.html = html})) { ++transcriptWrites_; scroll->setValue(oldScroll); }
        else ++transcriptSameHtml_;
        workPresentation_ = workStates();
        renderedAt_ = consoleClock_.elapsed();
        if (atBottom) animateChatToBottom();
    }
    QString messageHtml(const QJsonObject& message) const
    {
        const bool dj = text(message, "role") == QStringLiteral("assistant");
        const QString author = dj ? QStringLiteral("DJ") : text(message, "name", QStringLiteral("Gost"));
        const QString id = message.value(QStringLiteral("id")).toVariant().toString();
        const auto& palette = deskPalette();
        const QString receipt = dj ? QString() : QStringLiteral(" <span style='font-family:monospace;color:%1'>%2</span>")
            .arg(text(message, "status") == QStringLiteral("read") ? palette.read.name() : palette.field.name(),
                 text(message, "status") == QStringLiteral("read") ? QStringLiteral("✓") : QStringLiteral("&nbsp;"));
        QString work;
        if (!dj) {
            const bool recorded = messageWork_.contains(id);
            const QString state = recorded ? effectiveWork(messageWork_.value(id).toObject()) : QString();
            // Each state of a message's work, its mark and its colour; a
            // message without work gets a blank in the field's colour.
            QString mark = QStringLiteral("&nbsp;"), colour = palette.field.name();
            if (state == QStringLiteral("active")) { mark = QStringLiteral("●"); colour = palette.active.name(); }
            else if (state == QStringLiteral("waiting")) { mark = QStringLiteral("◷"); colour = palette.waiting.name(); }
            else if (state == QStringLiteral("blocked")) { mark = QStringLiteral("◇"); colour = palette.warning.name(); }
            else if (state == QStringLiteral("unconfirmed")) { mark = QStringLiteral("?"); colour = palette.warning.name(); }
            else if (state == QStringLiteral("completed")) { mark = QStringLiteral("◆"); colour = palette.ok.name(); }
            else if (state == QStringLiteral("cancelled")) { mark = QStringLiteral("–"); colour = palette.muted.name(); }
            work = recorded ? QStringLiteral(" ") + chatLink(QStringLiteral("work"), id.toHtmlEscaped(), QStringLiteral("font-family:monospace;color:") + colour, mark)
                : QStringLiteral(" <span style='font-family:monospace;color:%1'>%2</span>").arg(colour, mark);
        }
        const QString recall = dj ? QString() : canRecall(message)
            ? QStringLiteral(" ") + chatLink(QStringLiteral("recall"), QString::number(lastSentId_),
                                             QStringLiteral("color:%1;font-family:monospace;font-size:%2px;font-weight:bold").arg(palette.recall.name()).arg(UiMetrics::icon),
                                             QStringLiteral("&nbsp;×&nbsp;"))
            : QStringLiteral(" <span style='font-family:monospace;font-size:%1px'>&nbsp;&nbsp;&nbsp;</span>").arg(UiMetrics::icon);
        return QStringLiteral("<p style='margin:8px 0 13px'><b style='color:%1'>%2</b>%3%4%5<br><span style='color:%6'>%7</span></p>")
            .arg((dj ? palette.dj : palette.accent).name(), author.toHtmlEscaped(), receipt,
                 work, recall, palette.text.name(),
                 text(message, "text").toHtmlEscaped().replace(QChar('\n'), QStringLiteral("<br>")));
    }
    void fetchChat()
    {
        if (chatBusy_) return;
        chatBusy_ = true;
        const quint64 service = serviceGeneration_;
        QString path = QStringLiteral("/api/chat");
        const bool receipts = !cursor_.isEmpty() && (++chatFetches_ % 2 == 0);
        if (!cursor_.isEmpty() && !receipts) { QUrlQuery query; query.addQueryItem(QStringLiteral("after"), cursor_); path += QChar('?') + query.toString(QUrl::FullyEncoded); }
        call(path, nullptr, [this, receipts, service](QJsonObject data, QString error) {
            if (service != serviceGeneration_) return;
            chatBusy_ = false;
            if (!error.isEmpty()) { presenceWords_ = QStringLiteral("DJ veza: ") + error; observeDjPresence({}); return; }
            const auto incoming = data.value(QStringLiteral("messages")).toArray();
            const bool withdrawn = withdrawMessages(data.value(QStringLiteral("withdrawnMessageIds")).toArray());
            const auto dj = data.value(QStringLiteral("dj")).toObject();
            observeDjPresence(dj);
            const bool workChanged = mergeWork(incoming, dj.value(QStringLiteral("messageWork")).toObject());
            appendMessages(incoming, withdrawn || workChanged);
            // Only a fetched history response advances the read cursor. A POST
            // can finish while older replies are still in flight.
            // Receipt refreshes revisit recent IDs without skipping any IDs that
            // still need to arrive through the incremental history cursor.
            if (!receipts && !incoming.isEmpty()) cursor_ = incoming.last().toObject().value(QStringLiteral("id")).toVariant().toString();
            showPresence(activeWorkCount() == 0 ? QStringLiteral("Poruke i zahtjevi DJ-u") : QStringLiteral("DJ radi na poruci…"));
        });
    }
    void sendMessage()
    {
        QString words = message_->toPlainText().trimmed(); if (messageBusy_ || words.isEmpty()) return;
        if (words.startsWith(QStringLiteral("//"))) words.remove(0, 1);
        const int longestMessage = guestBound("message", "longest");
        if (longestMessage < 0) { setNotice(boundsMissing()); return; }
        if (words.size() > longestMessage) { setNotice(QStringLiteral("Poruka može imati do %1 znakova.").arg(longestMessage)); return; }
        if (words != lastMessage_) { messageId_ = uuid(); lastMessage_ = words; }
        const QJsonObject data{{QStringLiteral("guestId"), guestId_}, {QStringLiteral("name"), name()},
                              {QStringLiteral("text"), words}, {QStringLiteral("requestId"), messageId_},
                              {QStringLiteral("source"), QStringLiteral("native")}};
        const quint64 generation = composerGeneration_;
        messageBusy_ = true; updateComposerMode();
        call(QStringLiteral("/api/message"), &data, [this, words, generation](QJsonObject data, QString error) {
            messageBusy_ = false; updateComposerMode();
            if (!error.isEmpty()) { setNotice(error); return; }
            const auto sent = data.value(QStringLiteral("message")).toObject();
            lastSentId_ = static_cast<qint64>(number(sent, "id", 0));
            appendMessages(QJsonArray{sent}, false, true);
            const QString shown = message_->toPlainText().trimmed();
            if (generation == composerGeneration_ && (shown == words || shown == QLatin1Char('/') + words)) message_->clear();
            lastMessage_.clear(); setNotice(QString()); fetchChat();
        });
    }
    bool withdrawMessages(const QJsonArray& ids)
    {
        bool changed = false;
        for (const auto& value : ids) {
            const QString id = value.toVariant().toString(); if (id.isEmpty()) continue;
            withdrawnIds_.insert(id);
            for (qsizetype i = messages_.size(); i-- > 0;) {
                if (messages_[i].toObject().value(QStringLiteral("id")).toVariant().toString() == id) {
                    messages_.removeAt(i); messageIds_.remove(id); changed = true;
                }
            }
        }
        if (changed) restartQuiet(QStringLiteral("withdrawn"));
        return changed;
    }
    void restoreAlternateDraft()
    {
        if (alternateDraft_.isEmpty() || requestBusy_ || messageBusy_ || recallBusy_) return;
        const auto current = editorDraft(), alternate = alternateDraft_;
        alternateDraft_ = current; alternateLabel_ = QStringLiteral("Vrati skicu");
        applyEditorDraft(alternate); setNotice(QStringLiteral("Skica je vraćena. Druga je i dalje sačuvana.")); message_->setFocus();
    }
    bool canRecall(const QJsonObject& message) const
    {
        const QString id = message.value(QStringLiteral("id")).toVariant().toString();
        return lastSentId_ > 0 && id == QString::number(lastSentId_) && text(message, "role") == QStringLiteral("user")
            && (text(message, "status", QStringLiteral("delivered")) == QStringLiteral("delivered") || text(message, "status") == QStringLiteral("read"))
            && number(message, "acceptedAt", 0) <= 0 && !messageWork_.contains(id)
            && !message.value(QStringLiteral("work")).isObject() && !withdrawnIds_.contains(id);
    }
    void recallMessage()
    {
        if (recallBusy_ || requestBusy_ || messageBusy_) return;
        if (lastSentId_ <= 0) { setNotice(QStringLiteral("Nema tvoje zadnje poslane poruke za povlačenje.")); return; }
        for (const auto& value : messages_) {
            const auto message = value.toObject();
            if (number(message, "id", 0) == lastSentId_ && !canRecall(message)) {
                setNotice(QStringLiteral("DJ je već preuzeo tu poruku. Skica je sačuvana.")); return;
            }
        }
        invalidateSearchIntent(); ++searchVersion_; cancelDescription(); clearSearchResults();
        const qint64 id = lastSentId_; const quint64 generation = composerGeneration_;
        const auto before = editorDraft(); const QUrl base = base_;
        const QPointer<QWidget> focus = QApplication::focusWidget();
        const QJsonObject data{{QStringLiteral("guestId"), guestId_}, {QStringLiteral("messageId"), id}};
        recallBusy_ = true; updateComposerMode();
        call(QStringLiteral("/api/message/recall"), &data, [this, id, generation, before, base, focus](QJsonObject data, QString error) {
            if (base != base_) return;
            recallBusy_ = false;
            const auto recalled = data.value(QStringLiteral("recalled")).toObject();
            if (!error.isEmpty() || number(recalled, "id", -1) != id || !recalled.value(QStringLiteral("text")).isString()) {
                setNotice(error.isEmpty() ? QStringLiteral("Poruka nije povučena. Skica je sačuvana.") : error); updateComposerMode(); return;
            }
            const QString words = text(recalled, "text");
            const QJsonObject recovered{{QStringLiteral("text"), words}, {QStringLiteral("cursor"), words.size()},
                                       {QStringLiteral("anchor"), words.size()}};
            const bool unchanged = generation == composerGeneration_ && before == editorDraft();
            const bool removed = withdrawMessages(QJsonArray{id}); appendMessages({}, removed);
            lastSentId_ = 0;
            if (unchanged) {
                alternateDraft_ = before; alternateLabel_ = QStringLiteral("Vrati skicu"); applyEditorDraft(recovered);
                setNotice(QStringLiteral("Poruka je povučena. Uredi je; prethodna skica je sačuvana."));
                if (QApplication::focusWidget() == focus.data()) message_->setFocus();
            } else {
                alternateDraft_ = recovered; alternateLabel_ = QStringLiteral("Uredi povučenu");
                setNotice(QStringLiteral("Poruka je povučena. Nova skica je ostala; „Uredi povučenu” otvara povučeni tekst."));
            }
            updateComposerMode();
        });
    }
    static QString effectiveWork(const QJsonObject& work)
    {
        QString state = text(work, "effectiveState", text(work, "state"));
        if (state == QStringLiteral("active") && number(work, "activeUntil", 0) <= QDateTime::currentMSecsSinceEpoch())
            return QStringLiteral("unconfirmed");
        if (state == QStringLiteral("active") || state == QStringLiteral("waiting") || state == QStringLiteral("blocked")
            || state == QStringLiteral("completed") || state == QStringLiteral("cancelled") || state == QStringLiteral("unconfirmed")) return state;
        return QStringLiteral("unconfirmed");
    }
    // Returns a work mark's tooltip text: the work's state, then its summary,
    // outcome and evidence, one to a line.
    static QString workTooltip(const QJsonObject& work)
    {
        const QString state = effectiveWork(work);
        QString words = state == QStringLiteral("active") ? QStringLiteral("DJ radi na ovome.")
            : state == QStringLiteral("waiting") ? QStringLiteral("Čeka sljedeći korak.")
            : state == QStringLiteral("blocked") ? QStringLiteral("Rad je blokiran.")
            : state == QStringLiteral("completed") ? QStringLiteral("Rad je dovršen.")
            : state == QStringLiteral("cancelled") ? QStringLiteral("Rad je otkazan.")
            : QStringLiteral("Aktivni rad nije ponovno potvrđen.");
        for (const auto& field : {QStringLiteral("summary"), QStringLiteral("outcome"), QStringLiteral("evidence")}) {
            const auto value = work.value(field); QString detail;
            if (value.isString()) detail = value.toString();
            else if (value.isArray()) detail = QString::fromUtf8(QJsonDocument(value.toArray()).toJson(QJsonDocument::Compact));
            else if (value.isObject()) detail = QString::fromUtf8(QJsonDocument(value.toObject()).toJson(QJsonDocument::Compact));
            if (!detail.isEmpty()) words += QChar('\n') + detail.left(DeskLimits::longestDetail);
        }
        return words;
    }
    bool mergeWork(const QJsonArray& incoming, const QJsonObject& updates)
    {
        auto next = messageWork_;
        const auto remember = [&](const QString& id, const QJsonObject& work) {
            if (id.isEmpty()) return;
            const auto previous = next.value(id).toObject();
            if (!previous.isEmpty() && number(work, "updatedAt", 0) < number(previous, "updatedAt", 0)) return;
            next.insert(id, work);
        };
        for (const auto& value : incoming) {
            const auto message = value.toObject();
            if (message.value(QStringLiteral("work")).isObject())
                remember(message.value(QStringLiteral("id")).toVariant().toString(), message.value(QStringLiteral("work")).toObject());
        }
        for (auto it = updates.begin(); it != updates.end(); ++it) if (it.value().isObject()) remember(it.key(), it.value().toObject());
        if (next == messageWork_) return false;
        messageWork_ = next; return true;
    }
    QJsonObject workStates() const
    {
        QJsonObject states;
        for (auto it = messageWork_.begin(); it != messageWork_.end(); ++it) states.insert(it.key(), effectiveWork(it.value().toObject()));
        return states;
    }
    int activeWorkCount() const
    {
        int active = 0;
        for (auto it = messageWork_.begin(); it != messageWork_.end(); ++it)
            if (effectiveWork(it.value().toObject()) == QStringLiteral("active")) ++active;
        return active;
    }
    void refreshWorkBadges()
    {
        if (workStates() == workPresentation_) return;
        appendMessages({}, true);
        if (activeWorkCount() == 0 && presenceBase_ == QStringLiteral("DJ radi na poruci…"))
            showPresence(QStringLiteral("Razgovor s DJ-em"));
    }
    QNetworkAccessManager network_{this};
    QTimer searchDelay_, chatPoll_, descriptionPoll_, noticeDismiss_;
    QElapsedTimer deskTick_;        // the interval between the desk's own work steps (stepFrame)
    ShownWait noticeWait_;          // the notice's wait (waitNotice)
    QString noticeWaitWords_;
    QElapsedTimer idleClock_;
    QString quietCause_ = QStringLiteral("start"); quint64 quietRestarts_ = 0;
    QPropertyAnimation* chatScroll_;
    // Each smooth scroll of the transcript, newest last: why it ran, its start
    // and end values, the quiet time when it started, and how it ended
    // ("running", "finished", or why it was stopped). Status reports them, so
    // tests check the animation's recorded runs and do not need to sample the
    // scroll bar while it moves. Times are on consoleClock_.
    struct ChatScrollRun {
        quint64 id = 0; QString reason; int from = 0, to = 0, duration = 0; qint64 quietMs = 0; quint64 quietRestarts = 0;
        qint64 started = 0, ended = -1; QString outcome = QStringLiteral("running"); int reached = -1;
    };
    std::deque<ChatScrollRun> chatScrollRuns_;
    quint64 chatScrollCount_ = 0;
    QString chatScrollStop_;
    QUrl base_;
    QPointer<party::Commands> commands_;
    std::deque<ConsoleJob> jobs_;
    std::vector<ConsoleNote> notes_;
    quint64 nextJob_ = 1, commandRevision_ = 0, consoleSeq_ = 0;
    QMap<QString, QString> commandOwners_;
    QString consoleView_ = QStringLiteral("sve"), presenceBase_ = QStringLiteral("Razgovor s DJ-em"), historyDraft_;
    QStringList history_;
    int historyIndex_ = -1, unseenMessages_ = 0;
    bool renderQueued_ = false;
    QElapsedTimer consoleClock_;
    qint64 renderedAt_ = 0;
    // How often the transcript was rendered, how many renders gave the HTML
    // already shown (showLook does not write it again), and how many wrote it
    // (status "transcript").
    quint64 transcriptRenders_ = 0, transcriptSameHtml_ = 0, transcriptWrites_ = 0;
    static constexpr int commandRole = Qt::UserRole + 7;
    int commandPick_ = -1;
    PressedRow* pressedRow_ = nullptr;   // the double click that runs the row under its first press
    qint64 commandRuns_ = 0;
    bool commandBusy_ = false;
    QJsonObject lastCommand_;
    QUrl activeSearchBase_;
    QString activeSearchId_;
    QPointer<QNetworkReply> activeSearchReply_;
    QJsonObject guestInput_;
    FrameCarets* carets_ = nullptr;
    QLineEdit* name_;
    QPlainTextEdit* message_;
    MagicList* results_;
    QString playingUri_;
    QSet<QString> queuedUris_;
    QStackedWidget* suggestions_;
    QProgressBar* searchActivity_;
    QWidget* selectedPage_;
    MagicPanel* suggestionArea_;
    QPushButton *send_, *cancelSong_, *describe_, *alternate_;
    FitLabel *title_, *presence_, *notice_, *suggestionHint_, *selectedTitle_, *selectedArtist_, *selectedMatch_ = nullptr, *onlineBadge_ = nullptr;
    QWidget* magicHelp_;
    std::array<FitLabel*, 4> keys_{};
    QTextBrowser* chat_;
    QNetworkAccessManager resultArtNetwork_{this};
    QCache<QString, QImage> resultArtCache_{DeskLimits::cachedResultCovers};
    QHash<QString, QPointer<QNetworkReply>> resultArtReplies_;
    QQueue<QString> resultArtQueue_;
    quint64 resultArtVersion_ = 0;
    QString guestId_, composerId_, searchOverride_, cursor_, requestId_, lastRequestSignature_, messageId_, lastMessage_;
    QString savedQuery_, suggestionState_;
    QString descriptionId_, descriptionText_, descriptionRequestId_, descriptionStatus_;
    QString alternateLabel_ = QStringLiteral("Vrati skicu");
    QJsonObject alternateDraft_, messageWork_, workPresentation_;
    QJsonObject observedPresence_;
    QElapsedTimer presenceClock_;
    qint64 presenceDeadline_ = 0;
    double presenceExpiryWatermark_ = 0;
    qint64 presenceWatermarkDeadline_ = 0;
    int presenceActiveCount_ = 0;
    bool presenceKnown_ = false, presenceSeen_ = false, presenceDue_ = false;   // presenceDue_: shown with the next frame (stepFrame)
    QString presenceWords_ = presenceBase_;   // the line above the transcript (showPresence), shown with the next frame
    qint64 lastSentId_ = 0;
    int savedQueryCursor_ = 0, savedQueryAnchor_ = 0;
    QJsonObject selectedTrack_;
    QJsonArray messages_;
    QSet<QString> messageIds_, withdrawnIds_;
    quint64 searchVersion_ = 0, composerGeneration_ = 0, draftRevision_ = 0;
    quint64 chatFetches_ = 0, serviceGeneration_ = 0;
    bool chatBusy_ = false, requestBusy_ = false, messageBusy_ = false, followingBottom_ = false;
    bool recallBusy_ = false, descriptionActive_ = false, descriptionBusy_ = false;
};

class PartyStage final : public QWidget {
public:
    // `console` is the desk console kept by the previous generation in its
    // handover entry; the desk opened by this constructor continues it.
    explicit PartyStage(CubeWidget* cube, const QString& stateFile, const QString& requestBaseUrl = {},
                        const QJsonObject& console = {})
        : QWidget(cube), cube_(cube), originalTitle_(cube->window()->windowTitle()), resumeConsole_(console)
    {
        setObjectName(QStringLiteral("partyStage"));
        initMovers();
        if (!requestBaseUrl.isEmpty()) setProperty("requestBaseUrl", requestBaseUrl);
        setAttribute(Qt::WA_TransparentForMouseEvents);
        setAttribute(Qt::WA_NoSystemBackground);
        setAutoFillBackground(false);
        setGeometry(cube->rect());
        cube->installEventFilter(this);
        clock_.start();
        frame_.setTimerType(Qt::PreciseTimer);
        // The overlay steps on the scene's frame clock (scene::Scene::onFrame,
        // below), so its changes are painted in the same pass as the cube's
        // frame and the window composites once per frame. This timer ticks
        // only while the clock has stopped, that is, when the clock has not
        // stepped for Pace::stallMs, as when the stage does not have a scene
        // or the cube's window is hidden. A clock that steps slower than the
        // timer, as in a software-rendered host under load, keeps the overlay
        // on the clock.
        frame_.setInterval(Pace::frameMs);
        connect(&frame_, &QTimer::timeout, this, [this] {
            const bool stalled = !stepped_.isValid() || stepped_.elapsed() >= Pace::stallMs;
            if (stalled && (!ticked_.isValid() || ticked_.elapsed() >= Pace::frameMs)) tick();
        });
        poll_.setInterval(Pace::pollMs);
        // A state read changes the content of the overlay and its controls,
        // and that change is painted with the next frame (repaintDue_,
        // controlsDue_).
        connect(&poll_, &QTimer::timeout, this, [this] { readState(); controlsDue_ = true; });
        poll_.start();
        auto* window = cube->window();
        playbackButton_ = overSet(new PlaybackIntentButton(cube_)); playbackButton_->setObjectName(QStringLiteral("partyPlaybackButton"));
        playbackButton_->setFocusPolicy(Qt::NoFocus); playbackButton_->setCursor(Qt::ArrowCursor);
        playbackButton_->installEventFilter(this);
        connect(playbackButton_, &QPushButton::clicked, this, [this] { playbackButton_->activate([this](auto intent) { activatePlayback(std::move(intent)); }); });
        playbackStatus_ = overSet(new FitLabel(cube_)); playbackStatus_->setObjectName(QStringLiteral("partyPlaybackStatus"));
        playbackStatus_->setAttribute(Qt::WA_TransparentForMouseEvents);
        playbackStatus_->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        // Its words are a wait's words (presentWait), shown at the wait's
        // strength.
        showLook(playbackStatus_, {.sheet = QStringLiteral("color:%1; background:transparent;").arg(StageInk::playbackStatus().name(QColor::HexArgb))});
        sourceLyricsText_ = overSet(new QTextBrowser(cube_)); sourceLyricsText_->setObjectName(QStringLiteral("partySourceLyricsText"));
        sourceLyricsText_->setReadOnly(true); sourceLyricsText_->setFocusPolicy(Qt::NoFocus);
        sourceLyricsText_->setTextInteractionFlags(Qt::NoTextInteraction);
        sourceLyricsText_->setOpenLinks(false); sourceLyricsText_->setOpenExternalLinks(false);
        sourceLyricsText_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        sourceLyricsText_->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
        showLook(sourceLyricsText_, {.sheet = QStringLiteral(
            "QTextBrowser { color:%1; background:transparent; border:0; padding:0; }"
            "QScrollBar:vertical { background:%2; width:9px; border:0; }"
            "QScrollBar::handle:vertical { background:%3; border-radius:4px; min-height:30px; }"
            "QScrollBar::add-line:vertical,QScrollBar::sub-line:vertical { height:0; }")
            .arg(StageInk::words().name(), deskPalette().scrollGroove.name(), deskPalette().scrollHandle.name())});
        sourceLyricsText_->verticalScrollBar()->setObjectName(QStringLiteral("partySourceLyricsScroll"));
        for (QWidget* widget : {static_cast<QWidget*>(sourceLyricsText_.data()), sourceLyricsText_->viewport(),
                               static_cast<QWidget*>(sourceLyricsText_->verticalScrollBar())}) {
            widget->setCursor(Qt::ArrowCursor); widget->installEventFilter(this);
        }
        sourceLyricsText_->hide();
        playbackAction_ = createShortcut(GuestShortcut::Playback, [this] { activatePlayback(playbackButton_->intent()); });
        previousAction_ = createShortcut(GuestShortcut::Previous, [this] { navigatePlayback(QStringLiteral("previous")); });
        nextAction_ = createShortcut(GuestShortcut::Next, [this] { navigatePlayback(QStringLiteral("next")); });
        lyricsAction_ = createShortcut(GuestShortcut::Lyrics, [this] { setLyricsMode(!lyricsMode_); });
        lyricsAction_->setCheckable(true); lyricsAction_->setChecked(lyricsMode_);
        if (auto* main = qobject_cast<QMainWindow*>(window)) {
            menuWasVisible_ = main->menuBar()->isVisible(); statusWasVisible_ = main->statusBar()->isVisible();
            main->menuBar()->hide(); main->statusBar()->hide();
        }
        requestAction_ = createShortcut(GuestShortcut::Search, [this] { openRequests(); });
        fullAction_ = new QAction(QStringLiteral("Party fullscreen"), this);
        fullAction_->setObjectName(QStringLiteral("partyFullscreenAction"));
        fullAction_->setShortcut(QKeySequence(QStringLiteral("F11")));
        window->addAction(fullAction_);
        connect(fullAction_, &QAction::triggered, this, [this] {
            QWidget* w = cube_->window();
            w->isFullScreen() ? w->showNormal() : w->showFullScreen();
        });
        escapeAction_ = new QAction(this);
        escapeAction_->setObjectName(QStringLiteral("partyRecallAction")); escapeAction_->setAutoRepeat(false);
        escapeAction_->setShortcut(QKeySequence(Qt::Key_Escape));
        window->addAction(escapeAction_);
        connect(escapeAction_, &QAction::triggered, this, [this] { if (desk_) desk_->recallLatest(); });
        spotifyAction_ = createShortcut(GuestShortcut::Spotify, [this] { showSpotify(); });
        returnAction_ = new QAction(this); returnAction_->setObjectName(QStringLiteral("partyReturnAction"));
        window->addAction(returnAction_);
        connect(returnAction_, &QAction::triggered, this, [this] {
            auto* window = cube_->window(); window->showFullScreen(); window->raise(); window->activateWindow();
            QTimer::singleShot(0, this, [this] {
                if (returnFocus_) returnFocus_->setFocus();
                else if (desk_) if (auto* composer = desk_->findChild<QPlainTextEdit*>(QStringLiteral("partyMessage"))) composer->setFocus();
            });
        });
        for (std::size_t i = 0; i < guestShortcuts.size(); ++i) {
            const auto kind = static_cast<GuestShortcut>(i);
            auto* action = shortcutAction(kind);
            auto* button = kind == GuestShortcut::Playback
                ? static_cast<QPushButton*>(overSet(new PlaybackIntentButton(cube_))) : overSet(new QPushButton(cube_));
            shortcutButtons_[i] = button;
            button->setObjectName(QString::fromUtf8(guestShortcuts[i].objectName).replace(QStringLiteral("Action"), QStringLiteral("ShortcutButton")));
            button->setFocusPolicy(Qt::NoFocus); button->setCursor(Qt::ArrowCursor); button->installEventFilter(this);
            if (kind == GuestShortcut::Playback) {
                auto* playback = static_cast<PlaybackIntentButton*>(button);
                connect(playback, &QPushButton::clicked, this, [this, playback] { playback->activate([this](auto intent) { activatePlayback(std::move(intent)); }); });
            } else connect(button, &QPushButton::clicked, action, &QAction::trigger);
        }
#ifdef QTRA_WAYLAND_PRESENTATION
        if (QGuiApplication::platformName().startsWith(QStringLiteral("wayland"))) {
            auto* shortcut = static_cast<PlaybackIntentButton*>(shortcutButtons_[std::size_t(GuestShortcut::Playback)].data());
            playbackButton_->trackPresentation();
            shortcut->trackPresentation();
            connect(cube, &QOpenGLWidget::aboutToCompose, this, [this, shortcut] {
                auto* window = cube_->window()->windowHandle();
                playbackButton_->submitPresentation(playbackPresentation_, window);
                shortcut->submitPresentation(playbackPresentation_, window);
            });
            auto* feedback = new QTimer(this);
            connect(feedback, &QTimer::timeout, this, [this] { playbackPresentation_.dispatch(); });
            feedback->start(5);
        }
#endif
        configureWindowToggle({});
        window->setWindowTitle(QStringLiteral("LARICS / LYRICS after hours"));
        // The desk lists the shared commands, so the registry exists before it.
        commands_ = party::Commands::acquire(cube_, this);
        // The controller exists before the commands: a command is an input to it.
        des_ = qtra::Des::acquire();
        // At host exit the window deletes this stage as one of its children;
        // the window is half destroyed then, so it is not restored.
        connect(qApp, &QCoreApplication::aboutToQuit, this, [this] { quitting_ = true; });
        registerDes();
        registerCommands();
        connect(&commandsWatcher_, &QFileSystemWatcher::fileChanged, this, [this] { scheduleCommandsReload(); });
        connect(&commandsWatcher_, &QFileSystemWatcher::directoryChanged, this, [this] { scheduleCommandsReload(); });
        karaokeReport_.setInterval(Pace::karaokeReportMs);
        connect(&karaokeReport_, &QTimer::timeout, this, [this] { reportKaraoke(true); });
        commandsReload_.setSingleShot(true); commandsReload_.setInterval(Pace::commandsReloadMs);
        connect(&commandsReload_, &QTimer::timeout, this, [this] { loadCommandsFile(); });
        setStateFile(stateFile);
        toolTip_ = new StageToolTip(window, this);
        showRequests(true);
        cursorScope_ = new DjCursorScope(window, this);
        scene_ = scene::Scene::acquire(cube_, this);
        if (scene_) scene_->addOwner(this, [this](scene::Frame& frame) { submitScene(frame); });
        if (scene_) scene_->onFrame(this, [this] { stepped_.restart(); ++frameTicks_; tick(); });
        formations_ = party::Formations::acquire(cube_, this);
        // The act's props keep clear of the stage's own panels.
        if (formations_) formations_->setPanels(this, [this] { return panelRegions(); });
        show(); raiseInOrder({this});
    }
    ~PartyStage() override
    {
        karaokeReport_.stop();
        if (des_) des_->removeOwner(this);
        if (scene_) scene_->removeOwner(this);
        delete cursorScope_;
        delete toolTip_; toolTip_ = nullptr;
        stopReads();
        delete sourceLyricsText_.data();
        delete playbackButton_;
        delete playbackStatus_;
        for (const auto& button : shortcutButtons_) delete button.data();
        delete desk_.data();
        if (cube_ && !quitting_) {
            for (auto it = effectBefore_.begin(); it != effectBefore_.end(); ++it) {
                if (auto* action = cube_->window()->findChild<QAction*>(it.key())) {
                    if (action->isChecked() != it.value()) action->trigger();
                }
            }
            cube_->removeEventFilter(this);
            cube_->window()->setWindowTitle(originalTitle_);
            if (auto* main = qobject_cast<QMainWindow*>(cube_->window())) {
                main->menuBar()->setVisible(menuWasVisible_); main->statusBar()->setVisible(statusWasVisible_);
            }
            for (QAction* a : {requestAction_, fullAction_, escapeAction_, spotifyAction_, returnAction_, playbackAction_, previousAction_, nextAction_, lyricsAction_}) cube_->window()->removeAction(a);
        }
    }
    void setStateFile(const QString& file) { stateFile_ = file; bytes_.clear(); readState(); }
    void readState()
    {
        QFile file(stateFile_);
        if (!file.open(QIODevice::ReadOnly)) { fileError_ = file.errorString(); return; }
        const QByteArray data = file.read(Pace::largestFile + 1);
        if (data.size() > Pace::largestFile) { fileError_ = QStringLiteral("State exceeds %1 MiB").arg(Pace::largestFile / (1024 * 1024)); return; }
        if (!data.isEmpty() && data == bytes_) { fileError_.clear(); return; }
        QJsonParseError error;
        const QJsonDocument document = QJsonDocument::fromJson(data, &error);
        if (error.error != QJsonParseError::NoError || !document.isObject()) {
            fileError_ = QStringLiteral("State JSON: ") + error.errorString(); return;
        }
        bytes_ = data; fileError_.clear();
        // The path of the admin token's file comes from the state file written
        // by the service on this disk, and not from the service's network
        // answer: the stage sends that file's contents to the service, so it
        // takes the file's path only from the local state file
        // (booth/service/state_dir.py defines the name).
        adminTokenFile_ = text(document.object(), "adminTokenFile");
        applyState(document.object());
    }
    static QJsonObject guestInputOf(const QJsonObject& state)
    {
        return state.value(QStringLiteral("limits")).toObject().value(QStringLiteral("guestInput")).toObject();
    }
    void applyState(const QJsonObject& state)
    {
        if (!lyricsCard_.hidden() && lyricsContentKeyOf(state) != lyricsContentKeyOf(state_)) takeLyricsLeaving();
        // A change of the queue starts its cards' passage to their new
        // places (QueueStrip); the first state this stage reads only places
        // them.
        const auto queueThen = state_.value(QStringLiteral("queue")).toArray(), queueNow = state.value(QStringLiteral("queue")).toArray();
        const auto keys = [](const QJsonArray& queue) {
            QStringList result;
            for (const auto& track : queue) result.append(queueKey(track.toObject()));
            return result;
        };
        if (queueKnown_ && keys(queueThen) != keys(queueNow)) { queueBefore_ = queueThen; queueChanged_ = seconds(); queueSprites_.clear(); }
        queueKnown_ = true;
        state_ = state;
        if (desk_) desk_->setGuestInput(guestInputOf(state_));
        // The scene's state is a condition read by the rules: while the scene
        // is quiet, the stage does not show anything of its own accord. The
        // condition is set before this state's events are posted, and clearing
        // it asks the photograph and the aside that started under it to
        // finish.
        reportScene();
        // The transport conditions are set the same way: whether Spotify plays
        // or is paused, and whether the karaoke is ready for the next, the
        // current and the previous song.
        reportTransport();
        reportKaraoke();
        // graphicsScale is in the scene's state.
        measureFootprints();
        const auto caption = state.value(QStringLiteral("caption")).toObject();
        const QString id = text(caption, "id");
        const QString words = text(caption, "text");
        if (!words.isEmpty() && !id.isEmpty() && !seenCues_.contains(id)) {
            seenCues_.insert(id);
            const qint64 created = static_cast<qint64>(number(caption, "createdAt", QDateTime::currentMSecsSinceEpoch()));
            // An old state file can survive a restart. A caption is a live cue,
            // so a cue from more than three minutes ago is already finished.
            using C = CaptionTime;
            if (QDateTime::currentMSecsSinceEpoch() - created < C::freshMs && des_) {
                const double shown = booth::captionSeconds(words, number(caption, "seconds", 0));
                des_->post(QStringLiteral("cue"), {{QStringLiteral("id"), id}, {QStringLiteral("text"), words},
                                                   {QStringLiteral("seconds"), shown}, {QStringLiteral("createdAt"), double(created)}});
                lastExternalCue_ = seconds();
            }
        }
        const QJsonObject now = state.value(QStringLiteral("nowPlaying")).toObject();
        updateTrackClock(now);
        loadArtwork(now);
        readCoversAhead(state.value(QStringLiteral("ahead")).toArray());
        const QString track = text(now, "uri", text(now, "id", text(now, "title") + text(now, "artist")));
        if (!text(now, "title").isEmpty() && track != lastTrack_) {
            lastTrack_ = track;
            announce(QStringLiteral("Posebna dostava: ") + text(now, "title"));
        }
        const auto queue = state.value(QStringLiteral("queue")).toArray();
        if (!queue.isEmpty()) {
            const auto last = queue.last().toObject();
            const QString key = text(last, "id", text(last, "uri", text(last, "title") + text(last, "requestedBy")));
            if (key != lastRequest_) {
                if (seconds() - lastAnnounced_ > Pace::announceGap)
                    announce(text(last, "requestedBy", QStringLiteral("Ekipa")) + QStringLiteral(" šalje: ") + text(last, "title"));
                lastRequest_ = key;
            }
        }
        loadImage(text(state, "qrPath"), qrPath_, qr_, Pace::largestQr);
        const auto book = state.value(QStringLiteral("bookMoment")).toObject();
        loadImage(text(book, "imagePath"), bookPath_, book_, Pace::largestPhoto);
        observePhoto();
        reportVoice();
        if (desk_) {
            desk_->setBase(requestUrl());
            QSet<QString> queued;
            for (const auto& entry : state.value(QStringLiteral("queue")).toArray()) queued.insert(text(entry.toObject(), "uri"));
            queued.remove(QString());
            desk_->setPlaybackContext(text(state.value(QStringLiteral("nowPlaying")).toObject(), "uri"), queued);
        }
        setProperty("revision", state.value(QStringLiteral("revision")).toVariant());
        setProperty("scene", sceneMode());
        setProperty("graphicsScale", graphicsScale());
        setProperty("trackTitle", text(now, "title"));
        applyEffect();
        controlsDue_ = true;
        invalidateLayer();
    }
    QJsonObject status() const
    {
        QJsonObject result{{QStringLiteral("active"), true}, {QStringLiteral("stateFile"), stateFile_},
                {QStringLiteral("revision"), state_.value(QStringLiteral("revision"))},
                {QStringLiteral("scene"), sceneMode()}, {QStringLiteral("graphicsScale"), graphicsScale()},
                {QStringLiteral("captionId"), cue_.id},
                {QStringLiteral("caption"), cue_.text}, {QStringLiteral("captionSeconds"), cue_.seconds},
                {QStringLiteral("pendingCaptions"), des_ ? des_->waiting(QStringLiteral("cue")) : 0},
                {QStringLiteral("effect"), effectIndex_}, {QStringLiteral("effectError"), effectError_},
                {QStringLiteral("fileError"), fileError_}, {QStringLiteral("paintCount"), QString::number(paints_)}, {QStringLiteral("tickCount"), QString::number(ticks_)}, {QStringLiteral("frameTickCount"), QString::number(frameTicks_)}, {QStringLiteral("movers"), moverStatus()}, {QStringLiteral("waits"), waitsStatus()}, {QStringLiteral("overlayPaintMs"), paintMs_}, {QStringLiteral("overlayLayerPaints"), qint64(layerPaints_)},
                {QStringLiteral("requestUrl"), requestUrl()},
                {QStringLiteral("djCursorPixels"), cube_->window()->cursor().pixmap().width()},
                {QStringLiteral("tooltip"), toolTip_ ? toolTip_->status() : QJsonObject{}},
                {QStringLiteral("windowToggleConfigured"), spotifyAction_->isEnabled()},
                {QStringLiteral("windowToggleBusy"), !toggleProcess_.isNull()}, {QStringLiteral("windowToggleError"), windowToggleError_},
                {QStringLiteral("trackTitle"), text(state_.value(QStringLiteral("nowPlaying")).toObject(), "title")},
                {QStringLiteral("bookLoaded"), !book_.isNull()}, {QStringLiteral("qrLoaded"), !qr_.isNull()}};
        result.insert(QStringLiteral("artwork"), QJsonObject{{QStringLiteral("loaded"), !artwork_.isNull()},
            {QStringLiteral("url"), artworkUrl_}, {QStringLiteral("error"), artworkError_},
            {QStringLiteral("cacheSize"), artworkCache_.size()}, {QStringLiteral("busy"), coverReads_.contains(artworkUrl_)},
            {QStringLiteral("reading"), QJsonArray::fromStringList(coverReads_.keys())}, {QStringLiteral("shown"), coverShown_.value()},
            {QStringLiteral("ahead"), state_.value(QStringLiteral("ahead")).toArray().size()}, {QStringLiteral("cacheLimit"), artworkCache_.maxCost()}});
        const auto control = playbackView();
        const QRect r = playbackButton_->geometry();
        const auto* top = cube_->window();
        const auto* nativeWindow = top->windowHandle();
        const auto* screen = nativeWindow ? nativeWindow->screen() : nullptr;
        const QJsonObject presentationWindow{
            {QStringLiteral("widget"), top->objectName()},
            {QStringLiteral("handle"), nativeWindow ? QString::number(quintptr(nativeWindow), 16) : QString()},
            {QStringLiteral("screen"), screen ? screen->name() : QString()},
            {QStringLiteral("exposed"), nativeWindow ? QJsonValue(nativeWindow->isExposed()) : QJsonValue()},
            {QStringLiteral("visible"), top->isVisible()},
            {QStringLiteral("minimized"), top->isMinimized()},
            {QStringLiteral("active"), top->isActiveWindow()},
            {QStringLiteral("buttonVisible"), playbackButton_->isVisible()},
            {QStringLiteral("buttonOnWindow"), playbackButton_->window() == top}};
        result.insert(QStringLiteral("playbackControl"), QJsonObject{{QStringLiteral("enabled"), control.enabled},
            {QStringLiteral("paused"), control.paused}, {QStringLiteral("known"), control.known},
            {QStringLiteral("busy"), transportBusy()}, {QStringLiteral("reason"), control.reason},
            {QStringLiteral("label"), playbackButton_->text()}, {QStringLiteral("verification"), playbackStatus_->text()},
            {QStringLiteral("presentation"), playbackButton_->presentation()},
            {QStringLiteral("presentationWindow"), presentationWindow},
            {QStringLiteral("presentationCounters"), playbackButton_->presentationCounters()},
            {QStringLiteral("confirmedIntent"), playbackButton_->confirmedIntent()},
#ifdef QTRA_WAYLAND_PRESENTATION
            {QStringLiteral("presentationReporter"), playbackPresentation_.status()},
#endif
            {QStringLiteral("looksEnabled"), playbackButton_->isEnabled()}, {QStringLiteral("wait"), playbackWait_.status()},
            {QStringLiteral("cursorPixels"), playbackButton_->cursor().pixmap().width()},
            {QStringLiteral("bounds"), rectJson(r)}});
        QJsonArray shortcutStatus;
        for (std::size_t i = 0; i < guestShortcuts.size(); ++i) {
            const auto kind = static_cast<GuestShortcut>(i); const auto* action = shortcutAction(kind);
            const auto* button = shortcutButtons_[i].data(); const QRect bounds = button ? button->geometry() : QRect();
            shortcutStatus.append(QJsonObject{{QStringLiteral("action"), action->objectName()},
                {QStringLiteral("key"), action->shortcut().toString(QKeySequence::NativeText)},
                {QStringLiteral("label"), button ? button->text() : QString()}, {QStringLiteral("enabled"), action->isEnabled()},
                {QStringLiteral("looksEnabled"), button && button->isEnabled()},
                {QStringLiteral("checked"), action->isChecked()},
                {QStringLiteral("autoRepeat"), action->autoRepeat()},
                {QStringLiteral("bounds"), rectJson(bounds)}});
        }
        result.insert(QStringLiteral("shortcutControls"), shortcutStatus);
        result.insert(QStringLiteral("queuePreview"), queuePreview_);
        result.insert(QStringLiteral("queuePassage"), queuePassageStatus());
        result.insert(QStringLiteral("requestCardBounds"), rectJson(requestRect_));
        result.insert(QStringLiteral("qrBounds"), rectJson(qrBounds_));
        result.insert(QStringLiteral("bookImageBounds"), rectJson(bookImage_));
        result.insert(QStringLiteral("bookCaptionBounds"), rectJson(bookCaption_));
        result.insert(QStringLiteral("playingCardBounds"), rectJson(playingBounds_));
        QJsonArray covers;
        for (const auto& cover : covers_) covers.append(rectJson(cover));
        result.insert(QStringLiteral("actCovers"), covers);
        result.insert(QStringLiteral("songCardPlace"), rectJson(songCard_));
        result.insert(QStringLiteral("faintControls"), QJsonArray::fromStringList(faintControls_));
        // How strongly each control over the set is drawn: the product of its
        // opacity's shares (showOpacity), the cover's among them.
        QJsonObject controlOpacity;
        QList<QWidget*> controls{playbackButton_, playbackStatus_};
        for (const auto& button : shortcutButtons_) controls.append(button.data());
        for (auto* control : controls) if (control) controlOpacity.insert(control->objectName(), booth::drawnOpacity(control));
        result.insert(QStringLiteral("controlOpacity"), controlOpacity);
        result.insert(QStringLiteral("covered"), covered_.value());
        result.insert(QStringLiteral("coverTransition"), coverTransition_.status());
        result.insert(QStringLiteral("trackProgressMs"), trackProgress());
        result.insert(QStringLiteral("trackClockValid"), trackClockValid());
        result.insert(QStringLiteral("panelVisible"), false);
        if (desk_) {
            const auto values = desk_->status();
            for (auto it = values.begin(); it != values.end(); ++it) result.insert(it.key(), it.value());
        }
        const auto karaoke = karaokeFrame();
        QJsonObject singing{{QStringLiteral("active"), karaoke.visible && karaoke.available}, {QStringLiteral("mode"), lyricsMode_},
            {QStringLiteral("panelVisible"), karaoke.visible}, {QStringLiteral("available"), karaoke.available},
            {QStringLiteral("manual"), karaoke.manual}, {QStringLiteral("title"), karaoke.title}, {QStringLiteral("reason"), karaoke.reason},
            {QStringLiteral("positionMs"), karaoke.position},
            {QStringLiteral("status"), karaoke.status}, {QStringLiteral("phase"), karaoke.phase},
            {QStringLiteral("clockState"), karaoke.clockState},
            {QStringLiteral("countInMs"), karaoke.countIn},
            {QStringLiteral("lineIndex"), karaoke.lineIndex}, {QStringLiteral("syllableIndex"), karaoke.syllableIndex},
            {QStringLiteral("text"), text(karaoke.line, "text")}, {QStringLiteral("nextText"), text(karaoke.next, "text")}};
        if (karaoke.visible) for (auto it = karaokeGeometry_.begin(); it != karaokeGeometry_.end(); ++it) singing.insert(it.key(), it.value());
        const auto source = sourceLyricsFrame();
        if (source.visible) {
            singing.insert(QStringLiteral("active"), source.available);
            singing.insert(QStringLiteral("available"), source.available);
            singing.insert(QStringLiteral("manual"), false);
            singing.insert(QStringLiteral("source"), QStringLiteral("provider"));
            singing.insert(QStringLiteral("title"), source.title);
            singing.insert(QStringLiteral("reason"), source.reason);
            singing.insert(QStringLiteral("status"), source.state);
            singing.insert(QStringLiteral("phase"), source.untimed ? QStringLiteral("static") : QStringLiteral("line"));
            singing.insert(QStringLiteral("clockState"), source.clockState);
            singing.insert(QStringLiteral("positionMs"), source.position);
            singing.insert(QStringLiteral("countInMs"), source.countIn);
            singing.insert(QStringLiteral("lineIndex"), source.lineIndex);
            singing.insert(QStringLiteral("syllableIndex"), -1);
            singing.insert(QStringLiteral("text"), text(source.line, "text"));
            singing.insert(QStringLiteral("nextText"), text(source.next, "text"));
        }
        singing.insert(QStringLiteral("waiting"), lyricsWaiting());
        singing.insert(QStringLiteral("wait"), waitStatus(lyricsWait_));
        singing.insert(QStringLiteral("cardShown"), lyricsCard_.value());
        singing.insert(QStringLiteral("contentShown"), lyricsContent_.value());
        singing.insert(QStringLiteral("leaving"), lyricsLeavingImage_.isNull() ? 0.0 : lyricsLeaving_.value());
        result.insert(QStringLiteral("karaoke"), singing);
        result.insert(QStringLiteral("karaokeReport"), karaokeReportStatus_);
        result.insert(QStringLiteral("sourceLyrics"), sourceLyricsStatus());
        result.insert(QStringLiteral("magicCommands"), commandsStatus());
        result.insert(QStringLiteral("countdown"), QJsonObject{{QStringLiteral("active"), countdownActive()},
            {QStringLiteral("seconds"), countdownSeconds_}, {QStringLiteral("finale"), countdownFinale_}});
        {
            // The finale card at full size, as painted, so its fit can be checked.
            const double u = layoutUnit(width(), height());
            const auto card = finaleCard(width(), height(), u);
            result.insert(QStringLiteral("countdownCard"), QJsonObject{
                {QStringLiteral("area"), rectJson(countdownRect(width(), height(), u))}, {QStringLiteral("band"), rectJson(card.band)},
                {QStringLiteral("words"), rectJson(card.words.bounds)}, {QStringLiteral("pixels"), card.words.font.pixelSize()}});
        }
        {
            // Every fitted text box: the overlay as last drawn, the desk's
            // labels and popup rows, and the scene's name tags and signs.
            // `overflow` lists the texts that left their box, and `shortened`
            // the texts cut with "…".
            QJsonObject boxes; QJsonArray overflow, shortened;
            const auto collect = [&](const QString& name, const QJsonObject& fit) {
                boxes.insert(name, fit);
                if (!fit.value(QStringLiteral("fits")).toBool(true)) overflow.append(name);
                if (fit.value(QStringLiteral("shortened")).toBool()) shortened.append(name);
            };
            for (const auto* pass : {&layerText_, &animatedText_})
                for (auto i = pass->begin(); i != pass->end(); ++i) collect(i.key(), i.value());
            if (desk_) {
                const auto desk = desk_->textRecords();
                for (auto i = desk.begin(); i != desk.end(); ++i) collect(i.key(), i.value().toObject());
            }
            if (const auto* playback = dynamic_cast<const FitLabel*>(playbackStatus_.data()))
                if (const auto record = playback->record(); !record.isEmpty()) collect(QStringLiteral("playback.status"), record);
            if (scene_) {
                const auto tags = scene_->status().value(QStringLiteral("text")).toObject();
                for (auto i = tags.begin(); i != tags.end(); ++i) collect(i.key(), i.value().toObject());
            }
            result.insert(QStringLiteral("text"), QJsonObject{{QStringLiteral("boxes"), boxes},
                {QStringLiteral("overflow"), overflow}, {QStringLiteral("shortened"), shortened}});
        }
        {
            // The delivery that set off last, the bubble of the robot telling
            // its message, and everyone on the lane.
            const double t = seconds();
            QJsonObject last{{QStringLiteral("kind"), robotName(lastDeliveryKind_)},
                {QStringLiteral("text"), lastDeliveryText_}, {QStringLiteral("age"), t - lastDeliveryStart_}};
            QJsonArray lane;
            for (const auto& delivery : deliveries_) {
                QJsonObject entry{{QStringLiteral("kind"), robotName(delivery.kind)}, {QStringLiteral("text"), delivery.words},
                    {QStringLiteral("phase"), QLatin1String(deliveryPhases[std::size_t(delivery.phase)])},
                    {QStringLiteral("place"), lanePlace(delivery, t)}, {QStringLiteral("token"), qint64(delivery.token)}};
                if (telling(delivery, t) && width() > 0 && height() > 0) {
                    const double w = width(), h = height(), u = layoutUnit(w, h);
                    const QRectF box = deliveryBubble(w, h, u, delivery, t).box;
                    entry.insert(QStringLiteral("bubble"), rectJson(box));
                    last.insert(QStringLiteral("bubble"), entry.value(QStringLiteral("bubble")));
                }
                lane.append(entry);
            }
            result.insert(QStringLiteral("delivery"), last);
            result.insert(QStringLiteral("deliveries"), lane);
            result.insert(QStringLiteral("des"), desStatus());
            result.insert(QStringLiteral("footprints"), footprintStatus());
            // The act's keep-clear regions as used by the last scene frame,
            // and how far each performer moved out of them.
            QJsonArray regions;
            for (const auto& region : keepClear_)
                regions.append(QJsonObject{{QStringLiteral("name"), region.name}, {QStringLiteral("shown"), region.shown},
                    {QStringLiteral("kind"), region.kind},
                    {QStringLiteral("box"), rectJson(region.box)}});
            // The kinds of region kept clear by each performer (avoids) and by
            // each name tag (tagAvoids), listed apart because a tag is not a
            // performer. Both lists come from clearRules and are the same for
            // every performer and every tag.
            QJsonObject shifts, avoids, tagAvoids;
            for (const auto& [key, clearing] : clearings_) {
                shifts.insert(key, QJsonArray{clearing.offset.x(), clearing.offset.y()});
                avoids.insert(key, avoidedKinds());
            }
            for (const auto& tag : tags_) tagAvoids.insert(tag, avoidedKinds());
            result.insert(QStringLiteral("keepClear"), QJsonObject{{QStringLiteral("regions"), regions}, {QStringLiteral("shifts"), shifts},
                                                                   {QStringLiteral("avoids"), avoids}, {QStringLiteral("tagAvoids"), tagAvoids}});
            // For each performer, its kept side of each overlapping actor,
            // decided by the floor points or held, and its refused changes of
            // side (OverlapSides).
            result.insert(QStringLiteral("overlapSides"), overlapSides_.status());
            // The motion rule and the elements moving by it now: each move out
            // of the way in pixels per second, and each delivery's change of
            // size as a fraction per second.
            QJsonObject motion = scene::motion::report(width()), moving, resizing;
            const double now = seconds();
            for (const auto& [key, clearing] : clearings_)
                if (now - clearing.motion.time < .5 && scene::motion::pixelsPerSecond(clearing.motion) > 0)
                    moving.insert(key, scene::motion::pixelsPerSecond(clearing.motion));
            for (const auto& delivery : deliveries_)
                if (delivery.fit.size.rate() > 0)
                    resizing.insert(QStringLiteral("fleet-delivery-") + robotName(delivery.kind), delivery.fit.size.rate());
            motion.insert(QStringLiteral("moving"), moving); motion.insert(QStringLiteral("resizing"), resizing);
            result.insert(QStringLiteral("motion"), motion);
            // The marks read by the last scene frame, and whether an act that
            // shares this stage's marks registry provides them.
            QJsonArray walkers, flyers;
            for (const auto& mark : marks_.walkers) walkers.append(QJsonArray{mark.ground.x(), mark.ground.y()});
            for (const auto& mark : marks_.flyers) flyers.append(QJsonArray{mark.ground.x(), mark.ground.y(), mark.altitude});
            result.insert(QStringLiteral("marks"), QJsonObject{{QStringLiteral("active"), marksActive_},
                {QStringLiteral("identity"), qtra::joinIdentity<party::Formations>()},
                {QStringLiteral("walkers"), walkers}, {QStringLiteral("flyers"), flyers}, {QStringLiteral("laneY"), marks_.laneY}});
        }
        result.insert(QStringLiteral("sceneDepth"), scene_ ? scene_->status()
            : QJsonObject{{QStringLiteral("error"), QStringLiteral("Shared scene compositor is unavailable")}});
        return result;
    }
    QString requestUrl() const
    {
        const QString override = property("requestBaseUrl").toString();
        if (!override.isEmpty()) return override;
        return text(state_, "requestLocalUrl", QStringLiteral("http://127.0.0.1:8787"));
    }
    void setRequestBaseUrl(const QString& url)
    {
        setProperty("requestBaseUrl", url);
        if (desk_) desk_->setBase(requestUrl());
        updateSourceLyrics();
    }
    // The service's switches, each changed in one place: /postavi and the
    // commands that change the same thing (/govor, /vic, /slika) call these.
    // An empty `on` returns the state without changing it.
    void configureSpeech(std::optional<bool> on, party::CommandReply reply)
    {
        QJsonObject body; if (on) body.insert(QStringLiteral("speechEnabled"), *on);
        adminPost(QStringLiteral("configure"), body, [reply](QJsonObject data, QString error) {
            if (!error.isEmpty()) { reply(false, QStringLiteral("Govor nije promijenjen: ") + error); return; }
            const auto speech = data.value(QStringLiteral("speech")).toObject();
            reply(true, !speech.value(QStringLiteral("available")).toBool() ? QStringLiteral("Govor nije dostupan na ovom računalu.")
                        : speech.value(QStringLiteral("enabled")).toBool() ? QStringLiteral("Govor je uključen.") : QStringLiteral("Govor je isključen."));
        });
    }
    void configureAutoJokes(bool on, party::CommandReply reply)
    {
        adminPost(QStringLiteral("configure"), {{QStringLiteral("autoJokes"), on}}, [reply](QJsonObject data, QString error) {
            if (!error.isEmpty()) { reply(false, QStringLiteral("Vicevi nisu promijenjeni: ") + error); return; }
            reply(true, data.value(QStringLiteral("autoJokes")).toBool(true) ? QStringLiteral("Pozornica opet sama ubaci vic kad je tiho.")
                                                                             : QStringLiteral("Pozornica više sama ne ubacuje viceve; /vic ih i dalje govori."));
        });
    }
    void configurePhotos(bool on, party::CommandReply reply)
    {
        adminPost(QStringLiteral("configure"), {{QStringLiteral("bookEnabled"), on}}, [reply](QJsonObject data, QString error) {
            if (!error.isEmpty()) { reply(false, QStringLiteral("Fotografije nisu promijenjene: ") + error); return; }
            reply(true, data.value(QStringLiteral("bookEnabled")).toBool() ? QStringLiteral("Fotografije su uključene.") : QStringLiteral("Fotografije su isključene."));
        });
    }
    void setLyricsMode(bool enabled)
    {
        // The lines are read in the background (updateSourceLyrics); opening
        // the screen tries a read that failed once more.
        if (enabled && !lyricsMode_ && sourceLyricsState_ == QStringLiteral("error")) sourceLyricsAttempted_ = false;
        lyricsMode_ = enabled;
        // The card opens on what is there already, at once; content that
        // arrives later comes in at the fade's pace.
        lyricsContentKey_ = lyricsContentKeyOf(state_); lyricsContent_ = scene::Fade::Level(lyricsContentPresent());
        lyricsWait_ = {};
        if (enabled) lyricsLeavingImage_ = {};
        lyricsAction_->setChecked(enabled);
        karaokeGeometry_ = {};
        reportKaraoke();
        controlsDue_ = true; requestRepaint();
    }
    void showRequests(bool visible)
    {
        Q_UNUSED(visible);
        if (!desk_) {
            auto* window = qobject_cast<QMainWindow*>(cube_->window());
            if (!window) { QDesktopServices::openUrl(QUrl(requestUrl())); return; }
            desk_ = new RequestDesk(window, requestUrl(), commands_, resumeConsole_);
            desk_->setGuestInput(guestInputOf(state_));
            if (toolTip_) desk_->useToolTip(toolTip_);
            resumeConsole_ = {};
        }
        desk_->show();
    }
    QJsonObject composerDraft() const { return desk_ ? desk_->draft() : QJsonObject(); }
    void restoreComposerDraft(const QJsonObject& draft)
    {
        if (!desk_) showRequests(true);
        if (desk_) desk_->restoreDraft(draft);
    }
    QJsonObject setSearchIntent(const QJsonObject& cue)
    {
        return desk_ ? desk_->setSearchIntent(cue) : QJsonObject{{QStringLiteral("applied"), false}, {QStringLiteral("error"), QStringLiteral("Request desk is unavailable.")}};
    }
    void configureWindowToggle(const QJsonObject& config)
    {
        windowToggle_ = config;
        spotifyAction_->setEnabled(QFileInfo::exists(text(config, "script")) && !text(config, "socket").isEmpty()
                                  && !text(config, "data").isEmpty());
    }
protected:
    void showEvent(QShowEvent* e) override { frame_.start(); QWidget::showEvent(e); updatePlaybackControl(); measureFootprints(); }
    void resizeEvent(QResizeEvent* e) override { QWidget::resizeEvent(e); measureFootprints(); }
    void hideEvent(QHideEvent* e) override {
        frame_.stop(); if (playbackButton_) playbackButton_->hide(); if (playbackStatus_) playbackStatus_->hide();
        for (const auto& button : shortcutButtons_) if (button) button->hide();
        if (sourceLyricsText_) sourceLyricsText_->hide();
        QWidget::hideEvent(e);
    }
    bool eventFilter(QObject* o, QEvent* e) override
    {
        if ((e->type() == QEvent::Enter || e->type() == QEvent::Leave) && isControl(o))
            QMetaObject::invokeMethod(this, [this] { applyControlCover(); }, Qt::QueuedConnection);
        if (o == cube_) {
            if (e->type() == QEvent::Resize) { setGeometry(cube_->rect()); raiseInOrder({this}); updatePlaybackControl(); }
            if (e->type() == QEvent::MouseButtonRelease) {
                auto* mouse = static_cast<QMouseEvent*>(e);
                if (mouse->button() == Qt::LeftButton && requestRect_.contains(mouse->position())) {
                    openRequests(); return true;
                }
            }
        }
        return QWidget::eventFilter(o, e);
    }
    void paintEvent(QPaintEvent* event) override
    {
        ++paints_;
        QElapsedTimer paintClock; paintClock.start();
        StageDrawFrame frame{this, event->rect(), layer_, layerDirty_, layerPaints_,
            [](QWidget* widget, QPainter& painter) { static_cast<PartyStage*>(widget)->paintLayer(painter); },
            [](QWidget* widget, QPainter& painter, const QRect& rect) {
                static_cast<PartyStage*>(widget)->paintAnimated(painter, rect);
            }};
        drawing.draw(&frame);
        paintMs_ = paintMs_ * (1 - paintTimingWeight) + paintClock.nsecsElapsed() / nsPerMs * paintTimingWeight;
    }
    // Draws the parts of the overlay that change with time, over the cached
    // layer.
    void paintAnimated(QPainter& p, const QRect& dirty)
    {
        animatedText_.clear(); textPass_ = &animatedText_;
        animatedPanels_.clear(); panelPass_ = &animatedPanels_;
        p.setRenderHint(QPainter::Antialiasing); p.setRenderHint(QPainter::TextAntialiasing);
        const double w = width(), h = height(), t = seconds();
        const double u = layoutUnit(w, h);
        const QColor orange = warm();
        const QRectF bar = progressBar();
        if (!bar.isEmpty() && dirty.intersects(bar.toAlignedRect())) {
            p.setPen(Qt::NoPen); p.setBrush(orange);
            p.drawRoundedRect(QRectF(bar.topLeft(), QSizeF(bar.width() * progressFraction(), bar.height())), SongCard::barRadius, SongCard::barRadius);
        }
        for (auto& mover : movers_) if (mover.leftOut) { mover.draw(p); ++mover.framePaints; }
        for (const auto& delivery : deliveries_) if (telling(delivery, t)) drawDeliveryBubble(p, w, h, u, orange, delivery, t);
        drawKaraoke(p, w, h, u, orange);
        drawCaption(p, w, h, u, StageInk::words(), orange);
        if (countdownActive()) drawCountdown(p, w, h, u, orange);
    }
    bool countdownActive() const
    {
        return countdownToken_ || finaleToken_;
    }
    // How long the finale word stays after the count reaches zero, and how
    // fast it pops in at zero.
    static constexpr double finaleSeconds = 2.2, finalePopSeconds = .25;
    // How long past a fade a timed region is still repainted, so the fade's
    // last step is drawn.
    static constexpr double fadeRepaintSlack = .1;
    QRectF countdownRect(double w, double h, double u) const
    {
        using C = Countdown;
        const double side = std::min({C::side * u, w * C::widthShare, h * C::heightShare});
        return QRectF(w / 2 - side * C::aspect / 2, h * C::centreY - side / 2, side * C::aspect, side);
    }
    // Draws the countdown: a huge number for each second with a sweeping ring,
    // a beat on each second and the finale word at zero.
    void drawCountdown(QPainter& p, double w, double h, double u, QColor orange)
    {
        const double age = seconds() - countdownStart_, left = countdownSeconds_ - age;
        using C = Countdown;
        const QRectF area = countdownRect(w, h, u);
        const QPointF centre = area.center();
        const double radius = area.height() * C::radiusShare;
        p.save();
        // The count fades in at the scene's pace (scene::Fade); the
        // finale pops in, then fades out at that pace.
        using scene::Fade;
        if (left > 0) {
            p.setOpacity(Ease::inOut(age / Fade::seconds));
            const double second = left - std::floor(left);                     // 1 → 0 within each second
            const double beat = std::pow(second, C::beatSharpness);           // a short swell at each tick
            const QString digits = QString::number(int(std::ceil(left)));
            p.setPen(Qt::NoPen); p.setBrush(StageInk::shade(C::backingAlpha)); p.drawEllipse(centre, radius * C::backing, radius * C::backing);
            p.setPen(QPen(alpha(orange, C::ringInk), radius * C::ring)); p.setBrush(Qt::NoBrush); p.drawEllipse(centre, radius, radius);
            p.setPen(QPen(orange, radius * C::ring, Qt::SolidLine, Qt::RoundCap));
            p.drawArc(QRectF(centre - QPointF(radius, radius), QSizeF(radius * 2, radius * 2)), 90 * arcUnits, int(-360 * arcUnits * second));
            p.setPen(StageInk::countdownDigits());
            drawFitted(p, QStringLiteral("countdown.number"), digits, stageFont(radius * (C::digits + C::beatGrowth * beat), true),
                       QRectF(centre - QPointF(radius * C::digitsBox, radius * C::digitsBox), QSizeF(radius * 2 * C::digitsBox, radius * 2 * C::digitsBox)),
                       Qt::AlignCenter, 1, radius * C::smallestDigits);
        } else {
            const double finale = -left;                                      // 0 → finaleSeconds
            const double grow = Ease::inOut(std::min(1.0, finale / finalePopSeconds)), fade = Ease::inOut((finaleSeconds - finale) / Fade::seconds);
            const auto card = finaleCard(w, h, u);
            p.setOpacity(fade);
            // The entrance scales the finished card, so the words keep the
            // layout they were fitted to while the card grows.
            const double scale = C::finaleFrom + (1 - C::finaleFrom) * grow;
            p.translate(centre); p.scale(scale, scale); p.translate(-centre);
            p.setPen(Qt::NoPen); p.setBrush(StageInk::shade(C::finaleAlpha));
            p.drawRoundedRect(card.band, radius * C::finaleCorner, radius * C::finaleCorner);
            p.setPen(orange); text_fit::draw(p, card.words);
            textPass_->insert(QStringLiteral("countdown.finale"), text_fit::record(card.words));
        }
        p.restore();
    }
    // The finale's card and words. The words follow the shared fitting rule in
    // the countdown area less its padding, in at most two lines, and the card
    // grows to hold them. Painting is clipped to the countdown area.
    struct FinaleCard { QRectF band; text_fit::Fit words; };
    FinaleCard finaleCard(double w, double h, double u) const
    {
        using C = Countdown;
        const QRectF area = countdownRect(w, h, u);
        const double radius = area.height() * C::radiusShare, pad = radius * C::finalePad;
        const QFont font = stageFont(radius * C::finaleWords, true);
        const auto fitIn = [&](const QRectF& box) {
            return text_fit::fit(countdownFinale_, font, box.adjusted(pad, pad, -pad, -pad), Qt::AlignCenter, C::finaleLines, C::finaleSmallest);
        };
        const double half = std::max(radius * C::finaleHalf, fitIn(area).bounds.height() / 2 + pad);
        const QRectF band(area.x(), area.center().y() - half, area.width(), 2 * half);
        return {band, fitIn(band)};
    }
    // Returns the track's progress line on the playing song's card, in the
    // card's own layout unit (paintLayer).
    QRectF progressBar() const
    {
        const auto now = state_.value(QStringLiteral("nowPlaying")).toObject();
        if (playingBounds_.isEmpty() || number(now, "durationMs", 0) <= 0 || !trackClockKnown_) return {};
        return progressLine(playingBounds_, playingUnit_);
    }
    // Returns the place of a song card's progress line, for a card at `card`
    // in its unit `u`.
    static QRectF progressLine(const QRectF& card, double u)
    {
        return QRectF(card.x() + SongCard::barInset * u, card.bottom() - SongCard::barBottom * u,
                      card.width() - 2 * SongCard::barInset * u, SongCard::barHeight * u);
    }
    // Returns how far an act covers `box` (Formation::covers): 0 where it does
    // not cover it, and otherwise the cover's fade-in level (covered_).
    double coverOver(const QRectF& box) const
    {
        const bool under = std::any_of(covers_.begin(), covers_.end(), [&](const QRectF& cover) { return cover.intersects(box); });
        return under ? covered_.value() : 0;
    }
    // Over an act that covers the stage's panels, the control buttons are
    // faint until the pointer is on one of them; the playback status follows
    // its button. Elsewhere they are drawn in full. They grow faint and come
    // back as the cover fades.
    void applyControlCover()
    {
        faintControls_ = {};
        const auto dim = [&](QWidget* widget, bool hovered) {
            if (!widget) return;
            const double faint = hovered ? 0 : coverOver(QRectF(widget->geometry()));
            showOpacity(widget, QStringLiteral("cover"), 1 - (1 - faintControlOpacity) * faint);
            if (faint > 0) faintControls_.append(widget->objectName());
        };
        const bool playbackHovered = playbackButton_ && playbackButton_->underMouse();
        dim(playbackButton_, playbackHovered);
        dim(playbackStatus_, playbackHovered);
        for (const auto& button : shortcutButtons_) dim(button.data(), button && button->underMouse());
    }
    bool isControl(const QObject* object) const
    {
        if (object == playbackButton_.data()) return true;
        return std::any_of(shortcutButtons_.begin(), shortcutButtons_.end(), [&](const auto& button) { return button.data() == object; });
    }
    double progressFraction() const
    {
        const double duration = number(state_.value(QStringLiteral("nowPlaying")).toObject(), "durationMs", 0);
        return duration > 0 ? unit(trackProgress() / duration) : 0;
    }
    void invalidateLayer() { layerDirty_ = true; requestRepaint(); }
    // The overlay is repainted with the next frame, in the same pass as the
    // cube's (scene::Scene::onFrame): a repaint asked for between two frames
    // waits for the next step, so the window composites once per frame.
    void requestRepaint() { repaintDue_ = true; }
    // The stage window's pace and limits: its frame and state poll intervals,
    // how often it repeats the karaoke report, how long it waits to reload a
    // changed commands file, the size limits of the state or commands file
    // read by it and of the QR code and book photograph loaded by it, the
    // shortest interval between its request announcements, how far a repainted
    // region reaches past the moved elements, how long before a bubble appears
    // its region is repainted, and how long each automatic scene mode lasts. A
    // time long ago starts a clock that has not run yet.
    struct Pace {
        static constexpr int frameMs = 33, pollMs = 250, karaokeReportMs = 10000, commandsReloadMs = 150, repaintSlack = 4;
        // The scene's frame clock counts as stopped when it has not stepped
        // for this long: slower than a frame a second.
        static constexpr int stallMs = 1000;
        // A declared command runs at most mostSteps steps, each delayed at
        // most longestDelay seconds.
        static constexpr int mostSteps = 24, longestDelay = 600;
        static constexpr qint64 largestFile = 1024 * 1024;
        static constexpr double announceGap = 10, bubbleRepaint = .12, sceneModeSeconds = 85;
        static inline const QSize largestQr{320, 320}, largestPhoto{2200, 1600};
    };
    static constexpr double longAgo = -100;
    // Draws text in its box by the shared fitting rule (include/demo/text_fit.h)
    // and records how it fit, under `name`, for stage status. The pen gives the
    // colour. Unless given, the minimum size is 80% of the design size.
    text_fit::Fit drawFitted(QPainter& p, const QString& name, const QString& words, const QFont& font, const QRectF& box,
                               int alignment, int maxLines = 1, double minimumPixels = -1, double gap = 0,
                               const QList<QTextLayout::FormatRange>& formats = {})
    {
        const auto fit = text_fit::fit(words, font, box, alignment, maxLines,
                                         minimumPixels >= 0 ? minimumPixels : std::max(11.0, font.pixelSize() * .8), gap, formats);
        text_fit::draw(p, fit);
        textPass_->insert(name, text_fit::record(fit));
        return fit;
    }
    // Draws one of the stage's panels and records it, under `name`, among the
    // pass's panels. These are the panels published by the stage over the set
    // (panelRegions), and the acts' props and controls keep clear of them. A
    // panel taken into the act's set is drawn without being published.
    void drawPanel(QPainter& p, const QString& name, const QRectF& box, const QColor& stroke, double opacity = Panel::opacity,
                   bool published = true)
    {
        panelShape(p, box, stroke, opacity);
        if (published) recordPanel(name, box, p.opacity());
    }
    // A part of a panel drawn otherwise, such as the QR code and the book's
    // photograph, published the same way.
    void recordPanel(const QString& name, const QRectF& box, double opacity = 1)
    {
        if (!box.isEmpty() && opacity > 0) panelPass_->push_back({name, box, true, QStringLiteral("panel")});
    }
    // Registers a widget shown by the stage over the set, such as its playback
    // button and shortcut buttons; it is published as the panels are while it
    // is visible.
    template <class W> W* overSet(W* widget) { overSet_.emplace_back(widget); return widget; }
    // Draws the parts of the overlay that change with the state: the header,
    // the playing song, the request card, the book photograph and the queue.
    void paintLayer(QPainter& p)
    {
        for (auto& mover : movers_) { mover.leftOut = mover.leaves(); mover.framePaints = 0; }
        layerText_.clear(); textPass_ = &layerText_;
        layerPanels_.clear(); panelPass_ = &layerPanels_;
        p.setRenderHint(QPainter::Antialiasing); p.setRenderHint(QPainter::TextAntialiasing);
        const double w = width(), h = height();
        const double u = layoutUnit(w, h);
        const QColor orange = warm(), cyan = StageInk::cool(), white = StageInk::words();
        const double margin = StageLayout::margin * u;
        {
            // An act that covers the stage's panels (Formation::covers) is
            // drawn where the header, the cards and their shade would be;
            // they fade out under it and back after it (coverOver).
            const QRectF shade(0, 0, w, h * Header::shadeShare);
            if (const double shown = 1 - coverOver(shade); shown > 0) {
                QLinearGradient top(0, 0, 0, shade.height());
                top.setColorAt(0, StageInk::shade(Header::shadeAlpha)); top.setColorAt(1, StageInk::shade(0));
                p.save(); p.setOpacity(shown); p.fillRect(shade, top); p.restore();
            }
            // The bottom shade only backs the queue strip. Above it the scene's
            // actors keep their full brightness.
            using Q = QueueStrip;
            QLinearGradient bottom(0, h - Q::shade * u, 0, h);
            bottom.setColorAt(0, StageInk::shade(0)); bottom.setColorAt(Q::shadeMiddle, StageInk::shade(Q::shadeMiddleAlpha));
            bottom.setColorAt(1, StageInk::shade(Header::shadeAlpha));
            p.fillRect(QRectF(0, h - Q::shade * u, w, Q::shade * u), bottom);

            const QRectF titleBox(margin, Header::titleTop * u, w * Header::widthShare, Header::titleHeight * u);
            const QRectF subtitleBox(margin, Header::subtitleTop * u, w * Header::widthShare, Header::subtitleHeight * u);
            if (const double shown = 1 - coverOver(titleBox.united(subtitleBox)); shown > 0) {
                p.save(); p.setOpacity(shown);
                p.setPen(orange);
                drawFitted(p, QStringLiteral("header.title"), QStringLiteral("LARICS / LYRICS"), uiFont(u, UiMetrics::body, true),
                           titleBox, Qt::AlignLeft | Qt::AlignVCenter);
                p.setPen(StageInk::subtitle());
                drawFitted(p, QStringLiteral("header.subtitle"), QStringLiteral("after hours, robots have requests too"),
                           uiFont(u, UiMetrics::small), subtitleBox, Qt::AlignLeft | Qt::AlignVCenter);
                p.restore();
            }

            const auto now = state_.value(QStringLiteral("nowPlaying")).toObject();
            const QRectF usual = SongCard::usual(w, u);
            // While an act keeps a place for the card (Formation::songCard),
            // the card is drawn there, as wide as the place and at the largest
            // scale allowed by the place's height; while an act only covers
            // the usual place, the card is left out there. As the cover fades
            // in, the card fades out of its usual place and into the act's,
            // and as the cover fades out, the card goes back.
            const double usualShown = 1 - coverOver(usual), placeShown = songCard_.isEmpty() ? 0 : covered_.value();
            const double placeUnit = songCard_.isEmpty() ? u : std::min(u, songCard_.height() / SongCard::height);
            const QRectF place = songCard_.isEmpty() ? QRectF()
                : QRectF(QPointF(songCard_.left(), songCard_.center().y() - SongCard::height * placeUnit / 2), QSizeF(songCard_.width(), SongCard::height * placeUnit));
            // The card in the place kept for it by an act is part of the act's
            // set: it is not published, so performers and props do not keep
            // clear of it there.
            if (usualShown > 0) drawSongCard(p, now, usual, u, usualShown, orange, white, true);
            if (placeShown > 0) drawSongCard(p, now, place, placeUnit, placeShown, orange, white, false);
            // The card counts at the place where it shows more: its status,
            // its progress line and the panel to be kept clear by the act's
            // props follow that place.
            if (placeShown > usualShown) { playingBounds_ = place; playingUnit_ = placeUnit; }
            else if (usualShown > 0) { playingBounds_ = usual; playingUnit_ = u; }
            else { playingBounds_ = QRectF(); playingUnit_ = u; }

            drawRequestCard(p, w, u, usual.y(), cyan, white);
        }
        drawBook(p, w, h, u, orange);
        queuePreview_ = {};
        using Q = QueueStrip;
        const auto queue = state_.value(QStringLiteral("queue")).toArray();
        drawQueue(p, w, h, u, orange, white);
        if (!queue.isEmpty()) return;
        p.setPen(StageInk::mood());
        const auto mood = state_.value(QStringLiteral("mood")).toObject();
        QString moodLabel = text(mood, "label", QStringLiteral("Dobra frekvencija"));
        // The strip shows only while the queue is empty; the queue cards
        // take its place otherwise.
        const double moodTop = h - Q::moodBottom * u;
        drawFitted(p, QStringLiteral("mood.next"), QStringLiteral("Tvoj zahtjev može biti sljedeći."), uiFont(u, UiMetrics::secondary),
                   QRectF(margin, moodTop, w * Q::nextShare, Q::moodHeight * u), Qt::AlignLeft | Qt::AlignVCenter);
        // The mood in orange, then F11, the full-screen key, in bold cyan.
        p.setPen(orange);
        const QString fullScreen = QStringLiteral("F11"), moodLine = moodLabel + QStringLiteral("  ") + fullScreen;
        QTextLayout::FormatRange fullScreenKey;
        fullScreenKey.start = int(moodLine.size() - fullScreen.size()); fullScreenKey.length = int(fullScreen.size());
        fullScreenKey.format.setFontWeight(QFont::Bold); fullScreenKey.format.setForeground(cyan);
        drawFitted(p, QStringLiteral("mood.label"), moodLine, uiFont(u, UiMetrics::secondary),
                   QRectF(w * Q::moodFrom, moodTop, w * Q::moodShare - margin, Q::moodHeight * u), Qt::AlignRight | Qt::AlignVCenter, 1, -1, 0, {fullScreenKey});
    }
    // A queue card's places before the queue's last change and now, counted
    // from 0, with the cards on the strip then (`shownBefore`) and now
    // (`shown`). `from` is -1 for a card that was not on the strip; `to` is
    // -1 for a card that left the queue and `shown` for one now past the
    // strip's end.
    struct QueueMove { QJsonObject track; int from = -1, to = -1; };
    struct QueuePassage { std::vector<QueueMove> moves; int shownBefore = 0, shown = 0; double progress = 1; };
    static QString queueKey(const QJsonObject& track) { return text(track, "uid", text(track, "uri") + QLatin1Char('\n') + text(track, "title")); }
    // Returns how far the queue's passage has come, from 0 when the queue
    // changed to 1 once its cards are at their new places.
    double queueProgress() const { return std::clamp((seconds() - queueChanged_) / scene::Fade::seconds, 0.0, 1.0); }
    // Returns each card's move from the queue `before` to the current queue.
    QueuePassage queuePassage(const QJsonArray& before, double w, double u) const
    {
        using Q = QueueStrip;
        const auto queue = state_.value(QStringLiteral("queue")).toArray();
        QueuePassage result;
        result.progress = queueProgress();
        result.shown = std::min(int(queue.size()), Q::fitting(w, u));
        result.shownBefore = std::min(int(before.size()), Q::fitting(w, u));
        QHash<QString, int> now;
        for (int i = 0; i < queue.size(); ++i) now.insert(queueKey(queue[i].toObject()), i);
        QSet<QString> was;
        for (int i = 0; i < result.shownBefore; ++i) {
            const auto track = before[i].toObject();
            const int to = now.value(queueKey(track), -1);
            was.insert(queueKey(track));
            result.moves.push_back({track, i, to < 0 ? -1 : std::min(to, result.shown)});
        }
        for (int i = 0; i < result.shown; ++i)
            if (const auto track = queue[i].toObject(); !was.contains(queueKey(track))) result.moves.push_back({track, -1, i});
        return result;
    }
    // Where a queue card is drawn on its move: its old box and its current box
    // (empty where it is not on the strip), whether it stays where it was, and
    // where its move starts and ends: its old place, or the place to the right
    // of its new one, and its new place, the place past the strip's end, or
    // the place to the left of its old one.
    struct QueueCardMove { QRectF from, to; QPointF origin, destination; bool still = false; };
    static QueueCardMove queueCardMove(const QueueMove& move, const QueuePassage& passage, double w, double h, double u)
    {
        using Q = QueueStrip;
        QueueCardMove result;
        const bool stands = move.to >= 0 && move.to < passage.shown;
        if (stands) result.to = Q::box(move.to, passage.shown, w, h, u);
        if (move.from >= 0) result.from = Q::box(move.from, passage.shownBefore, w, h, u);
        result.still = stands && move.from == move.to && result.from == result.to;
        result.origin = move.from >= 0 ? result.from.topLeft() : Q::box(move.to + 1, passage.shown, w, h, u).topLeft();
        result.destination = move.to >= 0 ? Q::box(move.to, passage.shown, w, h, u).topLeft()
                                           : Q::box(move.from - 1, passage.shownBefore, w, h, u).topLeft();
        return result;
    }
    // Returns true while the queue's cards pass to their new places after a
    // change (QueueStrip).
    bool queuePassing() const { return queueProgress() < 1; }
    void drawQueue(QPainter& p, double w, double h, double u, QColor orange, QColor white)
    {
        if (movers_[QueueMover].leftOut) {
            // The cards pass in the time-driven pass (drawQueuePassage). The
            // layer records the cards at their new places, for status and for
            // the panels kept clear by an act, without drawing them.
            QImage scratch(1, 1, QImage::Format_ARGB32_Premultiplied); QPainter record(&scratch);
            const auto passage = queuePassage(queueBefore_, w, u);
            for (const auto& move : passage.moves)
                if (const auto card = queueCardMove(move, passage, w, h, u); !card.to.isEmpty())
                    drawQueueCard(record, move.to, move.track, card.to, {}, 1, u, orange, white, true);
            return;
        }
        const auto passage = queuePassage(state_.value(QStringLiteral("queue")).toArray(), w, u);
        for (const auto& move : passage.moves)
            if (const auto card = queueCardMove(move, passage, w, h, u); !card.to.isEmpty())
                drawQueueCard(p, move.to, move.track, card.to, {}, 1, u, orange, white, true);
    }
    static scene::Fade::Way queueWay(const QueueCardMove& card)
    {
        using W = scene::Fade::Way;
        return card.from.isEmpty() ? W::Arrives : card.to.isEmpty() ? W::Leaves : W::Moves;
    }
    // The stage's moving elements: the parts of the cached layer that move or
    // fade over time, namely the queue's passage, a cover that comes in after
    // its song, and the photograph's fade. For each element, `leaves` returns
    // whether it moves now, `region` returns where the frame draws it, `draw`
    // draws it from images rendered once for the move, and `settle` drops
    // those images once the element is at rest. Every element goes through
    // this one list, in three places: each time the layer is drawn, it records
    // the elements left out (paintLayer); the tick draws the layer again when
    // an element starts or ends a move; and the frame draws an element exactly
    // while the last layer left it out, regardless of the clock's value at
    // that paint (paintAnimated). The layer is drawn again only at the next
    // tick, so an element whose move ended between two ticks stays drawn by
    // the frame at its end until the layer takes it over, and in every paint
    // exactly one of the two draws it. Status reports the elements under
    // movers, with each element's drawer.
    struct Mover {
        QString name;
        std::function<bool()> leaves;
        std::function<QRectF()> region;
        std::function<void(QPainter&)> draw;
        std::function<void()> settle;
        bool leftOut = false;     // the last layer was drawn without it
        quint64 framePaints = 0;  // paints of the frame that drew it since that layer
    };
    enum MoverIndex { QueueMover, CoverMover, BookMover, moverCount };
    void initMovers()
    {
        const auto size = [this] { const double w = width(), h = height(); return std::tuple(w, h, layoutUnit(w, h)); };
        movers_[QueueMover] = {QStringLiteral("queue"), [this] { return queuePassing(); },
            [this, size] { const auto [w, h, u] = size(); return queuePassageBounds(w, h, u); },
            [this, size](QPainter& p) { const auto [w, h, u] = size(); drawQueuePassage(p, w, h, u); },
            [this] { queueSprites_.clear(); }};
        movers_[CoverMover] = {QStringLiteral("cover"), [this] { return !artwork_.isNull() && !coverShown_.shown(); },
            [this] { return coverRect_; }, [this](QPainter& p) { drawMovingCover(p); }, [] {}};
        movers_[BookMover] = {QStringLiteral("book"), [this] { return bookMoving(); },
            [this, size] {
                if (bookMoving()) { const auto [w, h, u] = size(); prepareBookSprite(w, h, u); }
                return bookSprite_.isNull() ? QRectF() : bookSpriteBounds_;
            },
            [this](QPainter& p) { drawMovingBook(p); }, [this] { bookSprite_ = {}; }};
    }
    // Returns every wait shown by the stage and its desk, with the table of
    // wait texts (WaitWords); a wait text appears on the screen only through
    // one of these waits.
    QJsonObject waitsStatus() const
    {
        QJsonObject lyrics = waitStatus(lyricsWait_);
        lyrics.insert(QStringLiteral("words"), lyricsWait_.hidden() ? QString() : lyricsWaitLabel_.isEmpty() ? lyricsWaitReason_ : lyricsWaitLabel_);
        return {{QStringLiteral("words"), QJsonArray::fromStringList(WaitWords::all())}, {QStringLiteral("playback"), playbackWait_.status()},
                {QStringLiteral("lyrics"), lyrics}, {QStringLiteral("notice"), desk_ ? desk_->noticeWaitStatus() : QJsonObject()}};
    }
    QJsonArray moverStatus() const
    {
        QJsonArray list;
        for (const auto& mover : movers_)
            list.append(QJsonObject{{QStringLiteral("name"), mover.name}, {QStringLiteral("moving"), mover.leaves()},
                                    {QStringLiteral("drawnBy"), mover.leftOut ? QStringLiteral("frame") : QStringLiteral("layer")},
                                    {QStringLiteral("framePaints"), qint64(mover.framePaints)}});
        return list;
    }
    // The queue's passage, drawn in the time-driven pass over the strip only
    // (animatedRegion), each card from a sprite rendered once for the passage
    // (queueSprite): a frame copies images and does not lay out text.
    static constexpr double spriteMargin = 2; // pixels around a card for its edge
    void drawQueuePassage(QPainter& p, double w, double h, double u)
    {
        passageSprites_ = 0;
        const double progress = std::min(1.0, queueProgress());
        const auto passage = queuePassage(queueBefore_, w, u);
        for (const auto& move : passage.moves) {
            const auto card = queueCardMove(move, passage, w, h, u);
            if (card.still) { drawQueueSprite(p, move.to, move.track, card.to, {}, 1, u); continue; }
            // One card on one path; its old number crossfades into its new one.
            const auto way = queueWay(card);
            const auto pass = scene::Fade::pass(card.origin, card.destination, progress, way);
            using W = scene::Fade::Way;
            if (!card.from.isEmpty())
                drawQueueSprite(p, move.from, move.track, card.from, pass.at - card.from.topLeft(), way == W::Leaves ? pass.strength : pass.before, u);
            if (!card.to.isEmpty())
                drawQueueSprite(p, move.to, move.track, card.to, pass.at - card.to.topLeft(), way == W::Arrives ? pass.strength : pass.after, u);
        }
    }
    // Returns the area drawn by the passage: every place left, occupied or
    // crossed by a card.
    QRectF queuePassageBounds(double w, double h, double u) const
    {
        QRectF bounds;
        const auto passage = queuePassage(queueBefore_, w, u);
        for (const auto& move : passage.moves) {
            const auto card = queueCardMove(move, passage, w, h, u);
            const QSizeF size = (card.to.isEmpty() ? card.from : card.to).size();
            for (const auto& r : {card.from, card.to, QRectF(card.origin, size), QRectF(card.destination, size)}) if (!r.isEmpty()) bounds |= r;
        }
        return bounds.adjusted(-spriteMargin, -spriteMargin, spriteMargin, spriteMargin);
    }
    const QImage& queueSprite(int place, const QJsonObject& track, const QRectF& box, double u)
    {
        const QString key = QStringLiteral("%1|%2|%3x%4|%5|%6|%7").arg(place).arg(queueKey(track)).arg(box.width()).arg(box.height())
            .arg(text(track, "title"), text(track, "artist"), text(track, "status"));
        if (const auto it = queueSprites_.constFind(key); it != queueSprites_.constEnd()) return *it;
        const qreal ratio = devicePixelRatioF();
        const QRectF bounds = box.adjusted(-spriteMargin, -spriteMargin, spriteMargin, spriteMargin);
        QImage image(QSize(int(std::ceil(bounds.width() * ratio)), int(std::ceil(bounds.height() * ratio))), QImage::Format_ARGB32_Premultiplied);
        image.setDevicePixelRatio(ratio); image.fill(Qt::transparent);
        {
            QPainter sprite(&image); sprite.setRenderHint(QPainter::Antialiasing); sprite.setRenderHint(QPainter::TextAntialiasing);
            sprite.translate(-bounds.topLeft());
            drawQueueCard(sprite, place, track, box, {}, 1, u, warm(), StageInk::words(), false);
        }
        return *queueSprites_.insert(key, image);
    }
    void drawQueueSprite(QPainter& p, int place, const QJsonObject& track, const QRectF& box, QPointF offset, double shown, double u)
    {
        if (shown <= 0 || box.isEmpty()) return;
        ++passageSprites_;
        const QImage& sprite = queueSprite(place, track, box, u);
        p.save(); p.setOpacity(p.opacity() * shown);
        p.drawImage(box.topLeft() + offset - QPointF(spriteMargin, spriteMargin), sprite); p.restore();
    }
    // Draws one queue card at `place` (0 for the first), laid out in `box` and
    // moved by `offset`, at `shown` of its opacity. The card at its current
    // place is recorded for status at that place and published there as a
    // panel; a copy leaving its old place is only drawn.
    void drawQueueCard(QPainter& p, int place, const QJsonObject& track, const QRectF& box, QPointF offset, double shown,
                       double u, QColor orange, QColor white, bool stands)
    {
        using Q = QueueStrip;
        if (shown <= 0 && !stands) return;
        QMap<QString, QJsonObject> unrecorded;
        QMap<QString, QJsonObject>* const recorded = textPass_;
        if (!stands) textPass_ = &unrecorded;
        p.save(); p.translate(offset); p.setOpacity(p.opacity() * shown);
        panelShape(p, box, orange, Q::opacity);
        const QString card = QStringLiteral("queue.%1.").arg(place + 1);
        const double textWidth = box.width() - (Q::textLeft + Q::textRight) * u;
        p.setPen(orange);
        drawFitted(p, card + QStringLiteral("number"), QString::number(place + 1), uiFont(u, UiMetrics::icon, true),
                   QRectF(box.x() + Q::numberLeft * u, box.y(), Q::numberWidth * u, box.height()), Qt::AlignLeft | Qt::AlignVCenter);
        p.setPen(white);
        const auto title = drawFitted(p, card + QStringLiteral("title"), text(track, "title"), uiFont(u, UiMetrics::body, true),
                                      QRectF(box.x() + Q::textLeft * u, box.y() + Q::titleTop * u, textWidth, Q::titleHeight * u),
                                      Qt::AlignLeft | Qt::AlignVCenter);
        const QString detail = text(track, "status") == QStringLiteral("pending") ? QStringLiteral("Zahtjev čeka DJ-a") : text(track, "artist");
        p.setPen(StageInk::queueDetail());
        const auto detailFit = drawFitted(p, card + QStringLiteral("detail"), detail, uiFont(u, UiMetrics::secondary),
                                          QRectF(box.x() + Q::textLeft * u, box.y() + Q::detailTop * u, textWidth, Q::detailHeight * u),
                                          Qt::AlignLeft | Qt::AlignVCenter);
        p.restore();
        textPass_ = recorded;
        if (!stands) return;
        recordPanel(QStringLiteral("stage.queue.%1").arg(place + 1), box);
        queuePreview_.append(QJsonObject{{QStringLiteral("title"), text(track, "title")},
            {QStringLiteral("titleFontPixels"), title.font.pixelSize()},
            {QStringLiteral("detailFontPixels"), detailFit.font.pixelSize()},
            {QStringLiteral("uid"), text(track, "uid")}, {QStringLiteral("bounds"), rectJson(box)}});
    }
    // The queue's last passage for status: how far it has come, and each card
    // that changed its place, with its places counted from 1 (0 where it is
    // not on the strip), whether it left the queue, its boxes, its way, its
    // current place and strength, and the shares of that strength taken by its
    // old and its new number. A card that stays where it was is left out.
    QJsonObject queuePassageStatus() const
    {
        const double w = width(), h = height(), u = layoutUnit(w, h);
        const auto point = [](QPointF at) { return QJsonArray{at.x(), at.y()}; };
        QJsonArray cards;
        double progress = 1;
        if (queueChanged_ > longAgo) {
            const auto passage = queuePassage(queueBefore_, w, u);
            progress = passage.progress;
            for (const auto& move : passage.moves) {
                const auto card = queueCardMove(move, passage, w, h, u);
                if (card.still) continue;
                using scene::Fade;
                const auto way = queueWay(card);
                const auto now = Fade::pass(card.origin, card.destination, passage.progress, way);
                cards.append(QJsonObject{{QStringLiteral("uid"), text(move.track, "uid")}, {QStringLiteral("title"), text(move.track, "title")},
                    {QStringLiteral("from"), move.from + 1}, {QStringLiteral("to"), card.to.isEmpty() ? 0 : move.to + 1},
                    {QStringLiteral("left"), move.to < 0},
                    {QStringLiteral("fromBounds"), card.from.isEmpty() ? QJsonValue() : QJsonValue(rectJson(card.from))},
                    {QStringLiteral("toBounds"), card.to.isEmpty() ? QJsonValue() : QJsonValue(rectJson(card.to))},
                    {QStringLiteral("origin"), point(card.origin)}, {QStringLiteral("destination"), point(card.destination)},
                    {QStringLiteral("way"), way == Fade::Way::Arrives ? QStringLiteral("arrives") : way == Fade::Way::Leaves ? QStringLiteral("leaves")
                                                                                                    : QStringLiteral("moves")},
                    {QStringLiteral("at"), point(now.at)}, {QStringLiteral("strength"), now.strength},
                    {QStringLiteral("leaving"), way == Fade::Way::Leaves ? now.strength : way == Fade::Way::Arrives ? 0.0 : now.before},
                    {QStringLiteral("arriving"), way == Fade::Way::Arrives ? now.strength : way == Fade::Way::Leaves ? 0.0 : now.after}});
            }
        }
        return {{QStringLiteral("progress"), progress}, {QStringLiteral("seconds"), scene::Fade::seconds},
                {QStringLiteral("passStrength"), scene::Fade::passStrength}, {QStringLiteral("cards"), cards},
                {QStringLiteral("layerLeftOut"), movers_[QueueMover].leftOut}, {QStringLiteral("spritesLastFrame"), passageSprites_}};
    }
    // Draws the card of the playing song at `playing`, in its own layout unit
    // `cu`, at opacity `shown`.
    void drawSongCard(QPainter& p, const QJsonObject& now, const QRectF& playing, double cu, double shown, const QColor& orange, const QColor& white,
                      bool published)
    {
        using C = SongCard;
        const QString title = text(now, "title", QStringLiteral("The lab is warming up"));
        const QString artist = text(now, "artist", QStringLiteral("Odaberi pjesmu. Roboti čekaju."));
        p.save(); p.setOpacity(shown);
        drawPanel(p, QStringLiteral("stage.playing"), playing, orange, Panel::opacity, published);
        const QRectF cover(playing.x() + C::coverInset * cu, playing.y() + C::coverTop * cu, C::coverSide * cu, C::coverSide * cu);
        p.setPen(QPen(alpha(orange, C::coverEdgeAlpha), 1)); p.setBrush(StageInk::coverBacking());
        p.drawRoundedRect(cover, C::coverRadius * cu, C::coverRadius * cu);
        // A cover that arrives after its song comes in over the note at the
        // fade's pace (scene::Fade), drawn meanwhile in the time-driven pass
        // (drawMovingCover); a cover read before its song started is shown
        // with the song at once.
        coverRect_ = cover; coverCardOpacity_ = p.opacity();
        if (!artwork_.isNull() && !movers_[CoverMover].leftOut) drawCover(p, cover);
        else { p.setPen(alpha(orange, C::noteAlpha)); p.setFont(stageFont(C::noteSize * cu)); p.drawText(cover, Qt::AlignCenter, QStringLiteral("♪")); }
        const double inset = C::textInset * cu, right = C::textRight * cu;
        p.setPen(orange);
        drawFitted(p, QStringLiteral("playing.state"),
                   now.value(QStringLiteral("playing")).toBool() ? QStringLiteral("Sada svira") : QStringLiteral("Na repertoaru"),
                   uiFont(cu, UiMetrics::body, true), playing.adjusted(inset, C::stateTop * cu, -right, -C::stateBottom * cu), Qt::AlignLeft | Qt::AlignTop);
        p.setPen(white);
        drawFitted(p, QStringLiteral("playing.title"), title, stageFont(C::titleSize * cu, true),
                   playing.adjusted(inset, C::titleTop * cu, -right, -C::titleBottom * cu), Qt::AlignLeft | Qt::AlignVCenter);
        p.setPen(StageInk::artist());
        drawFitted(p, QStringLiteral("playing.artist"), artist, uiFont(cu, UiMetrics::secondary),
                   playing.adjusted(inset, C::artistTop * cu, -right, -C::artistBottom * cu), Qt::AlignLeft | Qt::AlignTop);
        if (number(now, "durationMs", 0) > 0 && trackClockKnown_) {
            // The filled part is time-driven (paintAnimated).
            p.setPen(Qt::NoPen); p.setBrush(alpha(orange, C::barAlpha));
            p.drawRoundedRect(progressLine(playing, cu), C::barRadius, C::barRadius);
        }
        p.restore();
    }
    // Draws the request card at the top right, its top at `top`, fading out
    // under an act's cover; requestRect_ and qrBounds_ record the places of
    // the card and its QR code.
    void drawRequestCard(QPainter& p, double w, double u, double top, const QColor& cyan, const QColor& white)
    {
        using R = RequestCard;
        const double requestWidth = requestCardWidth(w, u);
        requestRect_ = QRectF(w - StageLayout::margin * u - requestWidth, top, requestWidth, R::height * u);
        qrBounds_ = QRectF();
        const double requestShown = 1 - coverOver(requestRect_);
        if (requestShown <= 0) { requestRect_ = QRectF(); return; }
        p.save(); p.setOpacity(requestShown);
        const bool wideQr = requestWidth >= R::wideFrom * u;
        const double qrSide = std::min((wideQr ? R::wideQr : R::narrowQr) * u, requestWidth - R::qrSpare * u);
        drawPanel(p, QStringLiteral("stage.request"), requestRect_, cyan);
        p.setPen(white);
        const double headingSpare = wideQr ? qrSide + (R::inset + R::qrRight + R::qrGap) * u : 2 * R::inset * u;
        const QRectF requestHeading(requestRect_.x() + R::inset * u, requestRect_.y() + R::headingTop * u,
                                    requestWidth - headingSpare, R::headingHeight * u);
        drawFitted(p, QStringLiteral("request.heading"), QStringLiteral("Daj pjesmu."), uiFont(u, UiMetrics::body, true),
                   requestHeading, (wideQr ? Qt::AlignLeft : Qt::AlignHCenter) | Qt::AlignTop);
        const QRectF qrRect(wideQr ? requestRect_.right() - qrSide - R::qrRight * u : requestRect_.center().x() - qrSide / 2,
                            requestRect_.y() + (wideQr ? R::wideQrTop : R::narrowQrTop) * u, qrSide, qrSide);
        qrBounds_ = qrRect; recordPanel(QStringLiteral("stage.qr"), qrRect);
        if (!qr_.isNull()) {
            const double quiet = R::qrQuietZone * u;
            p.fillRect(qrRect.adjusted(-quiet, -quiet, quiet, quiet), Qt::white);
            p.setRenderHint(QPainter::SmoothPixmapTransform, false);
            p.drawImage(qrRect, qr_);
        } else {
            p.setPen(alpha(cyan, R::placeholderEdge)); p.setBrush(Qt::NoBrush);
            p.drawRoundedRect(qrRect, R::qrCorner, R::qrCorner);
            p.setFont(stageFont(R::notePixels * u, true)); p.setPen(cyan);
            p.drawText(qrRect, Qt::AlignCenter, QStringLiteral("♪"));
        }
        const double labelWidth = wideQr ? requestHeading.width() : requestWidth - 2 * R::narrowInset * u;
        if (wideQr) {
            p.setPen(StageInk::requestBody());
            drawFitted(p, QStringLiteral("request.body"), QStringLiteral("Skeniraj i pošalji pjesmu DJ-u."), uiFont(u, UiMetrics::secondary),
                       QRectF(requestHeading.x(), requestRect_.y() + R::bodyTop * u, labelWidth, R::bodyHeight * u), Qt::AlignLeft | Qt::AlignTop, 2);
        }
        // The key in bold cyan, then its action in the card's text colour.
        p.setPen(StageInk::requestBody());
        const QString searchKey = shortcutKey(GuestShortcut::Search);
        drawFitted(p, QStringLiteral("request.shortcut"), searchKey + (wideQr ? QStringLiteral("  zatraži") : QString()),
                   uiFont(u, UiMetrics::secondary),
                   QRectF(requestRect_.x() + (wideQr ? R::inset : R::narrowInset) * u, requestRect_.y() + (wideQr ? R::shortcutTop : R::narrowShortcutTop) * u,
                          labelWidth, R::shortcutHeight * u),
                   wideQr ? Qt::AlignLeft | Qt::AlignVCenter : Qt::AlignCenter, 1, -1, 0, keyFormats(int(searchKey.size()), cyan));
        const QString guestUrl = text(state_, "requestUrl");
        if (!guestUrl.isEmpty() && wideQr) {
            p.setPen(StageInk::requestUrl());
            drawFitted(p, QStringLiteral("request.url"), guestUrl, uiFont(u, UiMetrics::small),
                       QRectF(requestHeading.x(), requestRect_.y() + R::urlTop * u, labelWidth, R::urlHeight * u), Qt::AlignLeft | Qt::AlignVCenter);
        }
        p.restore();
    }
private:
    QAction* createShortcut(GuestShortcut kind, std::function<void()> triggered)
    {
        const auto& spec = shortcutSpec(kind);
        auto* action = new QAction(QString::fromUtf8(spec.label), this);
        action->setObjectName(QString::fromUtf8(spec.objectName)); action->setAutoRepeat(false);
        QList<QKeySequence> bindings{QKeySequence(QString::fromUtf8(spec.key))};
        if (*spec.alias) bindings.append(QKeySequence(QString::fromUtf8(spec.alias)));
        action->setShortcuts(bindings); cube_->window()->addAction(action);
        connect(action, &QAction::triggered, this, std::move(triggered));
        return action;
    }
    QAction* shortcutAction(GuestShortcut kind) const
    {
        switch (kind) {
        case GuestShortcut::Spotify: return spotifyAction_;
        case GuestShortcut::Playback: return playbackAction_;
        case GuestShortcut::Search: return requestAction_;
        case GuestShortcut::Previous: return previousAction_;
        case GuestShortcut::Next: return nextAction_;
        case GuestShortcut::Lyrics: return lyricsAction_;
        default: return nullptr;
        }
    }
    // How long an observation of Spotify holds: a playing track's clock runs
    // on from it this long, and an older observation is stale. An observation
    // stamped up to clockSkewMs in the future still counts, to allow for the
    // service's clock. A position at least restartBackMs earlier than before,
    // and within restartBackMs of the song's start plus the time since the
    // request, is a restart; Ctrl+B restarts a song played longer than
    // previousRestartsMs and goes back otherwise.
    struct TrackClock { static constexpr double holdsMs = 10000, clockSkewMs = 1000, restartBackMs = 1000, previousRestartsMs = 3000; };
    // Returns whether the track clock is known, trusted and, while playing,
    // observed recently enough to run on.
    bool trackClockValid() const
    {
        return trackClockKnown_ && trackClockTrusted_ && (!trackClockPlaying_ || QDateTime::currentMSecsSinceEpoch() <= trackClockStamp_ + TrackClock::holdsMs);
    }
    double trackProgress() const
    {
        if (!trackClockKnown_) return 0;
        const double elapsed = trackClockPlaying_ ? std::clamp(double(QDateTime::currentMSecsSinceEpoch()) - trackClockStamp_, 0.0, TrackClock::holdsMs) : 0;
        return std::clamp(trackClockPosition_ + elapsed, 0.0, std::max(0.0, trackClockDuration_));
    }
    void updateTrackClock(const QJsonObject& track)
    {
        const QString key = text(track, "uid", text(track, "uri", text(track, "id", text(track, "title"))));
        double held = trackProgress();
        if (key != trackClockKey_) { trackClockKnown_ = false; held = 0; trackClockKey_ = key; }
        const auto position = track.value(QStringLiteral("progressMs"));
        const auto spotify = state_.value(QStringLiteral("spotify")).toObject();
        const auto playback = state_.value(QStringLiteral("playbackState")).toObject();
        const auto stampValue = track.contains(QStringLiteral("observedAt")) ? track.value(QStringLiteral("observedAt")) : spotify.value(QStringLiteral("observedAt"));
        const double stamp = stampValue.toDouble();
        const bool running = track.value(QStringLiteral("playing")).toBool() && !track.value(QStringLiteral("paused")).toBool()
            && !track.value(QStringLiteral("buffering")).toBool() && !playback.value(QStringLiteral("paused")).toBool()
            && !playback.value(QStringLiteral("buffering")).toBool();
        const bool valid = !key.isEmpty() && position.isDouble() && std::isfinite(position.toDouble()) && position.toDouble() >= 0
            && (!track.contains(QStringLiteral("clockValid")) || track.value(QStringLiteral("clockValid")).toBool())
            && (!playback.contains(QStringLiteral("clockValid")) || playback.value(QStringLiteral("clockValid")).toBool())
            && (!spotify.contains(QStringLiteral("connected")) || spotify.value(QStringLiteral("connected")).toBool())
            && (!running || (stampValue.isDouble() && std::isfinite(stamp) && stamp > 0 && stamp <= QDateTime::currentMSecsSinceEpoch()));
        trackClockTrusted_ = valid;
        if (valid) {
            trackClockKnown_ = true; trackClockPosition_ = position.toDouble(); trackClockStamp_ = stamp;
            trackClockDuration_ = std::max(0.0, number(track, "durationMs", 0)); trackClockPlaying_ = running;
        } else { trackClockPosition_ = held; trackClockPlaying_ = false; }
    }
    // A transport command: its binding, the job that sends it, the job's
    // label, the direction given in the service's request (empty for pause and
    // resume) and whether the request pauses. /pauza is one input with two
    // jobs: the rules start the pausing job while Spotify plays and the
    // resuming job while it is paused, and each job sends an explicit pause or
    // resume, not a toggle.
    struct Transport { party::DesCommand command; QString job, label, direction; bool pauses = false; };
    static const std::array<Transport, 4>& transports()
    {
        static const std::array<Transport, 4> all{{
            {{QStringLiteral("pauza"), QStringLiteral("pause")}, QStringLiteral("pausing"), QStringLiteral("pauza"), QString(), true},
            {{QStringLiteral("pauza"), QStringLiteral("pause")}, QStringLiteral("resuming"), QStringLiteral("nastavak"), QString(), false},
            {{QStringLiteral("dalje"), QStringLiteral("next")}, QStringLiteral("skipping"), QStringLiteral("sljedeća pjesma"), QStringLiteral("next")},
            {{QStringLiteral("natrag"), QStringLiteral("previous")}, QStringLiteral("returning"), QStringLiteral("prethodna pjesma"), QStringLiteral("previous")}}};
        return all;
    }
    struct PlaybackView {
        bool enabled = false, known = false, paused = true;
        QString uid, device, reason;
    };
    // A transport command holds Spotify from its dispatch until the service's
    // state has been read again.
    bool transportBusy() const { return transportToken_ != 0; }
    // Returns the actions available to the playback controls now. With
    // `ready`, the command in flight is left out: it is part of the resource's
    // own state, and the controller is told about it.
    PlaybackView playbackView(bool ready = false) const
    {
        PlaybackView view;
        const auto now = state_.value(QStringLiteral("nowPlaying")).toObject();
        const auto playback = state_.value(QStringLiteral("playbackState")).toObject();
        const auto spotify = state_.value(QStringLiteral("spotify")).toObject();
        const auto paused = playback.value(QStringLiteral("paused"));
        view.known = paused.isBool() && !now.isEmpty(); view.paused = paused.toBool(true);
        view.uid = text(now, "uid"); view.device = text(playback.value(QStringLiteral("device")).toObject(), "id");
        const auto stampValue = spotify.value(QStringLiteral("observedAt"));
        const double stamp = stampValue.toDouble(), age = QDateTime::currentMSecsSinceEpoch() - stamp;
        if (!ready && transportBusy()) view.reason = WaitWords::checkingPlayback;
        else if (!spotify.value(QStringLiteral("connected")).toBool()) view.reason = WaitWords::spotifyAway;
        else if (!stampValue.isDouble() || !std::isfinite(stamp) || age < -TrackClock::clockSkewMs || age > TrackClock::holdsMs || stamp < playbackRefreshAfter_
                 || spotify.value(QStringLiteral("stale")).toBool()) view.reason = WaitWords::freshSpotify;
        else if (now.value(QStringLiteral("buffering")).toBool() || playback.value(QStringLiteral("buffering")).toBool()) view.reason = WaitWords::spotifyLoading;
        else if (!view.known || !now.value(QStringLiteral("clockValid")).isBool() || !now.value(QStringLiteral("clockValid")).toBool()
                 || (playback.contains(QStringLiteral("clockValid")) && !playback.value(QStringLiteral("clockValid")).toBool())
                 || (now.value(QStringLiteral("paused")).isBool() && now.value(QStringLiteral("paused")).toBool() != view.paused))
            view.reason = WaitWords::positionUnconfirmed;
        else if (view.uid.isEmpty() || view.device.isEmpty()) view.reason = WaitWords::exactTrack;
        else if (!serviceIsLocal() || !QFileInfo::exists(adminTokenFile()))
            view.reason = WaitWords::needsLocalDj;
        else view.enabled = true;
        return view;
    }
    void updatePlaybackControl()
    {
        if (!playbackButton_ || !cube_) return;
        using C = PlaybackControls;
        const double u = layoutUnit(width(), height()), cardRight = SongCard::usual(width(), u).right();
        playbackButton_->setGeometry(qRound(cardRight - C::buttonWidth * u), qRound(C::top * u), qRound(C::buttonWidth * u), qRound(C::height * u));
        playbackStatus_->setGeometry(qRound(cardRight - C::statusWidth * u), qRound(C::statusTop * u), qRound(C::statusWidth * u), qRound(C::statusHeight * u));
        reportSpotify();
        const auto control = playbackView();
        const auto intent = control.known
            ? std::optional<PlaybackIntent>(PlaybackIntent{!control.paused, control.uid, control.device}) : std::nullopt;
        playbackButton_->present(intent);
        if (auto* button = shortcutButtons_[std::size_t(GuestShortcut::Playback)].data())
            static_cast<PlaybackIntentButton*>(button)->present(intent);
        playbackAction_->setEnabled(control.enabled);
        showLook(playbackAction_, {.text = control.known && control.paused ? QStringLiteral("Nastavi") : QString::fromUtf8(shortcutSpec(GuestShortcut::Playback).label)});
        previousAction_->setEnabled(control.enabled); nextAction_->setEnabled(control.enabled);
        showLook(playbackButton_, {
            .sheet = controlStyle(u),
            .text = !control.known ? QStringLiteral("Reprodukcija") : control.paused ? QStringLiteral("Pauzirano  ▶") : QStringLiteral("Svira  Ⅱ"),
            .tip = control.enabled ? (control.paused ? QStringLiteral("Nastavi ovu pjesmu na istom uređaju.")
                                                     : QStringLiteral("Pauziraj ovu pjesmu na istom uređaju.")) + QStringLiteral("  ") + shortcutKey(GuestShortcut::Playback)
                                   : control.reason});
        playbackStatus_->setFont(uiFont(u, UiMetrics::small));
        showLook(playbackStatus_, {.tip = control.reason});
        playbackStatus_->setVisible(isVisible()); playbackButton_->setVisible(isVisible());
        QList<QWidget*> controls{playbackStatus_, playbackButton_};
        const double gap = C::gap * u, margin = StageLayout::margin * u;
        // A cell fits the widest key or label in the controls' own font and
        // padding (controlStyle), so a longer key such as Ctrl+Tab is not clipped.
        const QFontMetricsF controlText(uiFont(u, UiMetrics::small, true));
        double widest = 0;
        for (std::size_t i = 0; i < guestShortcuts.size(); ++i) {
            const auto kind = static_cast<GuestShortcut>(i);
            widest = std::max({widest, controlText.horizontalAdvance(shortcutKey(kind)),
                               controlText.horizontalAdvance(shortcutAction(kind)->text())});
        }
        const double cellWidth = std::max(C::narrowestCell * u, widest + controlFrame(u) + C::cellText * u);
        const double preferredWidth = guestShortcuts.size() * cellWidth + gap * (guestShortcuts.size() - 1);
        const double availableWidth = width() - margin - (playbackButton_->geometry().right() + C::rowGap * u);
        const double rowWidth = std::min(std::max(requestCardWidth(width(), u), preferredWidth), std::max(1.0, availableWidth));
        const double rowX = width() - margin - rowWidth;
        const double cell = (rowWidth - gap * (guestShortcuts.size() - 1)) / guestShortcuts.size();
        for (std::size_t i = 0; i < guestShortcuts.size(); ++i) {
            auto* button = shortcutButtons_[i].data(); if (!button) continue;
            const auto kind = static_cast<GuestShortcut>(i); auto* action = shortcutAction(kind);
            const QString label = action->text();
            showLook(button, {
                .sheet = controlStyle(u, UiMetrics::small),
                .text = shortcutKey(kind) + QChar('\n') + label,
                .tip = kind == GuestShortcut::Lyrics
                    ? QStringLiteral("%1 (%2)").arg(lyricsMode_ ? QStringLiteral("Zatvori stihove") : QStringLiteral("Prikaži stihove trenutne pjesme"),
                                                     shortcutKey(kind))
                    : action->isEnabled() ? QStringLiteral("%1 (%2)").arg(action->text(), shortcutKey(kind)) : control.reason});
            button->setCheckable(action->isCheckable()); button->setChecked(action->isChecked());
            button->setGeometry(qRound(rowX + i * (cell + gap)), qRound(C::top * u), qRound(cell), qRound(C::height * u));
            button->setVisible(isVisible()); controls.append(button);
        }
        raiseInOrder(controls);
        applyPlaybackLook(control);
        applyControlCover();
        updateSourceLyrics();
    }
    // waitsOnPlayback and applyPlaybackLook set how the playback controls
    // look. Through a wait shorter than the threshold (scene::Fade::Wait),
    // such as a pause being confirmed, a control keeps its look and the status
    // line stays empty. The control's available actions follow playbackView
    // and the controller at once, and the controller refuses a press while it
    // cannot take one.
    static bool waitsOnPlayback(GuestShortcut kind)
    {
        return kind == GuestShortcut::Playback || kind == GuestShortcut::Previous || kind == GuestShortcut::Next;
    }
    // A playback control keeps its look through a short wait: it looks
    // enabled until the wait shows (ShownWait).
    void applyPlaybackLook(const PlaybackView& control)
    {
        if (!playbackButton_ || !playbackStatus_) return;
        const bool waitShown = playbackWait_.wait().shown();
        playbackButton_->setEnabled(control.enabled || !waitShown);
        for (std::size_t i = 0; i < guestShortcuts.size(); ++i) {
            auto* button = shortcutButtons_[i].data(); if (!button) continue;
            const auto kind = static_cast<GuestShortcut>(i);
            button->setEnabled(shortcutAction(kind)->isEnabled() || (waitsOnPlayback(kind) && !waitShown));
        }
        presentWait(playbackStatus_, playbackWait_);
    }
    static QJsonObject waitStatus(const scene::Fade::Wait& wait)
    {
        return {{QStringLiteral("lastedSeconds"), wait.lasted()}, {QStringLiteral("thresholdSeconds"), scene::Fade::waitSeconds},
                {QStringLiteral("shown"), wait.shown()}, {QStringLiteral("strength"), wait.value()}};
    }
    void refreshPlaybackState()
    {
        QNetworkRequest request(QUrl(requestUrl()).resolved(QUrl(QStringLiteral("/api/state"))));
        request.setTransferTimeout(AdminService::reportMs); request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
        auto* reply = controlNetwork_.get(request);
        connect(reply, &QNetworkReply::finished, this, [this, reply] {
            const auto document = QJsonDocument::fromJson(replyBody(reply));
            const auto incoming = document.object(), spotify = incoming.value(QStringLiteral("spotify")).toObject();
            const double previousStamp = number(state_.value(QStringLiteral("spotify")).toObject(), "observedAt", 0);
            const bool revisionCurrent = number(incoming, "revision", -1) >= number(state_, "revision", 0);
            const bool observationCurrent = !spotify.value(QStringLiteral("connected")).toBool()
                || (spotify.value(QStringLiteral("observedAt")).isDouble() && number(spotify, "observedAt", -1) >= previousStamp);
            if (reply->error() == QNetworkReply::NoError && document.isObject() && !spotify.isEmpty()
                && revisionCurrent && observationCurrent) applyState(incoming);
            // The job is complete: its rule releases Spotify.
            if (const quint64 part = std::exchange(transportToken_, 0); part && des_) des_->complete(transportJob_, part);
            reply->deleteLater(); controlsDue_ = true;
        });
    }
    void activatePlayback(std::optional<PlaybackIntent> intent)
    {
        if (!intent) return;
        const auto current = playbackView();
        if (!current.enabled || current.uid != intent->uid || current.device != intent->device) {
            if (desk_) desk_->showNotice(current.reason.isEmpty() ? QStringLiteral("Pjesma ili uređaj se promijenio.") : current.reason);
            return;
        }
        if (current.paused == intent->paused) {
            if (desk_) desk_->showNotice(intent->paused ? QStringLiteral("Pjesma je već pauzirana.") : QStringLiteral("Pjesma već svira."));
            return;
        }
        dispatchPlayback(transports()[intent->paused ? 0 : 1], [this](bool, const QString& notice) {
            if (desk_) desk_->showNotice(notice);
        }, nullptr, &*intent);
    }
    void navigatePlayback(const QString& direction)
    {
        for (const auto& each : transports()) if (!direction.isEmpty() && each.direction == direction) dispatchPlayback(each);
    }
    // The verified outcome goes to done when a command asked for it, and to
    // the desk's notice for the shortcuts.
    using PlaybackDone = std::function<void(bool ok, const QString& notice)>;
    // A shortcut, a button or a command asks for a transport change. The
    // request is an input that may not wait: while Spotify is out of service
    // or another command is being confirmed, it is refused, because a decision
    // taken on an older observation must not be sent later. A command's run
    // lists the missing elements, and the refusal gives the reason. Returns
    // whether the transport job started.
    bool dispatchPlayback(const Transport& transport, PlaybackDone done = {}, const party::CommandCall* call = nullptr,
                          const PlaybackIntent* intent = nullptr)
    {
        reportSpotify();
        const qint64 run = keepRun({{}, {}, done});
        QJsonObject data{{QStringLiteral("run"), run}};
        QString input = transport.command.input();
        if (intent) {
            input = intent->paused ? QStringLiteral("pause.intent") : QStringLiteral("resume.intent");
            data.insert(QStringLiteral("intentUid"), intent->uid);
            data.insert(QStringLiteral("intentDevice"), intent->device);
        }
        const auto offer = call ? transport.command.post(des_, *call, data)
            : des_ ? des_->post(input, data) : qtra::DesOffer{};
        if (offer.started) return true;
        runs_.remove(run);
        if (done) done(false, party::DesCommand::refusalSentence(offer));
        return false;
    }
    // The transport job sends one request to the service, guarded by the
    // expected current track and device (expectedCurrentUid,
    // expectedDeviceId), and does not repeat it. The job is complete when the
    // service has answered and the service's state has been read again.
    void sendTransport(const Transport& transport, const qtra::DesToken& part)
    {
        const PlaybackDone done = takeRun(part).done;
        const QString job = transport.job, direction = transport.direction;
        const auto report = [this, done, job, part](bool ok, const QString& notice) {
            if (done) done(ok, notice); else if (desk_) desk_->showNotice(notice);
            if (des_) des_->complete(job, part.id);
        };
        const auto control = playbackView(true);
        if (part.data.contains(QStringLiteral("intentUid"))) {
            if (!control.enabled || control.uid != text(part.data, "intentUid") || control.device != text(part.data, "intentDevice")) {
                report(false, QStringLiteral("Pjesma ili uređaj se promijenio.")); return;
            }
            if (control.paused == transport.pauses) {
                report(true, control.paused ? QStringLiteral("Pjesma je već pauzirana.") : QStringLiteral("Pjesma već svira.")); return;
            }
        }
        const QByteArray token = adminToken();
        if (token.isEmpty()) { report(false, QStringLiteral("Privatna DJ kontrola nije dostupna.")); return; }
        QJsonObject data{{QStringLiteral("expectedCurrentUid"), control.uid}, {QStringLiteral("expectedDeviceId"), control.device},
                         {QStringLiteral("source"), QStringLiteral("native")}};
        const bool navigation = !direction.isEmpty();
        if (navigation) data.insert(QStringLiteral("direction"), direction);
        else data.insert(QStringLiteral("paused"), transport.pauses);
        const QNetworkRequest request = adminRequest(QUrl(requestUrl()).resolved(QUrl(navigation ? QStringLiteral("/api/admin/skip") : QStringLiteral("/api/admin/playback"))),
                                                     token, AdminService::controlMs);
        transportJob_ = job; transportToken_ = part.id;
        const qint64 started = QDateTime::currentMSecsSinceEpoch(); controlsDue_ = true;
        auto* reply = controlNetwork_.post(request, QJsonDocument(data).toJson(QJsonDocument::Compact));
        connect(reply, &QNetworkReply::finished, this, [this, reply, started, direction, done, desired = transport.pauses, uid = control.uid, device = control.device] {
            const auto document = QJsonDocument::fromJson(replyBody(reply)); const auto result = document.object();
            const auto observed = result.value(QStringLiteral("status")).toObject();
            const auto actual = observed.value(QStringLiteral("playbackState")).toObject();
            const auto current = observed.value(QStringLiteral("nowPlaying")).toObject();
            const bool freshDevice = text(actual.value(QStringLiteral("device")).toObject(), "id") == device
                && number(observed, "observedAt", 0) >= started && number(observed, "observedAt", 0) <= QDateTime::currentMSecsSinceEpoch();
            bool confirmed = reply->error() == QNetworkReply::NoError && result.value(QStringLiteral("ok")).toBool() && freshDevice;
            QString notice;
            if (direction.isEmpty()) {
                confirmed = confirmed && text(result, "action") == QStringLiteral("setPaused") && actual.value(QStringLiteral("paused")).isBool()
                    && actual.value(QStringLiteral("paused")).toBool() == desired && text(current, "uid") == uid;
                notice = desired ? QStringLiteral("Spotify potvrđuje pauzu.") : QStringLiteral("Spotify potvrđuje reprodukciju.");
            } else {
                const QString outcome = text(result, "outcome"), toUid = text(current, "uid");
                const auto position = current.value(QStringLiteral("progressMs"));
                const auto before = result.value(QStringLiteral("before")).toObject();
                const auto beforePosition = before.value(QStringLiteral("positionMs"));
                const auto beforeBuffering = before.value(QStringLiteral("buffering")), nowBuffering = current.value(QStringLiteral("buffering"));
                const auto actualBuffering = actual.value(QStringLiteral("buffering"));
                const double dispatchedAt = number(result, "dispatchedAt", -1), observedAt = number(observed, "observedAt", -1);
                const bool moved = (outcome == direction) && !toUid.isEmpty() && toUid != uid;
                const bool restarted = direction == QStringLiteral("previous") && outcome == QStringLiteral("restarted") && toUid == uid
                    && current.value(QStringLiteral("clockValid")).isBool() && current.value(QStringLiteral("clockValid")).toBool()
                    && before.value(QStringLiteral("clockValid")).isBool() && before.value(QStringLiteral("clockValid")).toBool()
                    && text(before, "currentUid") == uid && text(before, "deviceId") == device
                    && !text(before, "uri").isEmpty() && text(before, "uri") == text(current, "uri")
                    && number(before, "observedAt", -1) >= started && number(before, "observedAt", -1) <= dispatchedAt
                    && dispatchedAt >= started && observedAt >= dispatchedAt
                    && beforeBuffering.isBool() && !beforeBuffering.toBool() && nowBuffering.isBool() && !nowBuffering.toBool()
                    && actualBuffering.isBool() && !actualBuffering.toBool()
                    && beforePosition.isDouble() && std::isfinite(beforePosition.toDouble())
                    && position.isDouble() && std::isfinite(position.toDouble()) && position.toDouble() >= 0
                    && beforePosition.toDouble() - position.toDouble() >= TrackClock::restartBackMs
                    && position.toDouble() <= std::max(0.0, observedAt - dispatchedAt) + TrackClock::restartBackMs;
                confirmed = confirmed && text(result, "action") == QStringLiteral("skip") && text(result, "direction") == direction
                    && result.value(QStringLiteral("changed")).isBool() && result.value(QStringLiteral("changed")).toBool()
                    && text(result, "fromUid") == uid && text(result, "toUid") == toUid
                    && text(result.value(QStringLiteral("device")).toObject(), "id") == device && (moved || restarted);
                notice = restarted ? QStringLiteral("Spotify je vratio pjesmu na početak.")
                    : direction == QStringLiteral("next") ? QStringLiteral("Spotify je prešao na sljedeću pjesmu.")
                    : QStringLiteral("Spotify je vratio prethodnu pjesmu.");
            }
            if (confirmed) {
                if (done) done(true, notice);
                else if (desk_ && number(observed, "observedAt", 0) >= number(state_.value(QStringLiteral("spotify")).toObject(), "observedAt", 0))
                    desk_->showNotice(notice);
            } else {
                const QString error = text(result, "error", reply->error() == QNetworkReply::NoError
                    ? QStringLiteral("Spotify još nije potvrdio rezultat.") : reply->errorString());
                const bool untouched = result.value(QStringLiteral("dispatched")).isBool() && !result.value(QStringLiteral("dispatched")).toBool();
                const QString words = (untouched ? QStringLiteral("Nije promijenjeno: ") : QStringLiteral("Ishod provjeravam: ")) + error;
                if (done) done(false, words); else if (desk_) desk_->showNotice(words);
            }
            playbackRefreshAfter_ = started;
            reply->deleteLater(); refreshPlaybackState(); controlsDue_ = true;
        });
    }
    // The song card shows the cover of the song playing. Covers are read
    // into artworkCache_, one read per address at a time: the song playing's
    // when the cache lacks it, and those of the songs that can start next
    // before they do (readCoversAhead), so that the card shows a cover with
    // its song and does not wait for it (scene::Fade::Wait).
    void loadArtwork(const QJsonObject& track)
    {
        const QString wanted = coverUrl(track);
        if (wanted != artworkUrl_) {
            artworkUrl_ = wanted; artwork_ = {}; artworkError_.clear();
            coverShown_ = scene::Fade::Level(artworkCache_.contains(wanted));
        }
        if (wanted.isEmpty()) return;
        if (const auto* cached = artworkCache_.object(wanted)) { artwork_ = *cached; return; }
        readCover(wanted);
    }
    // Ends every read in flight together with its bookkeeping, so that the
    // stage does not keep a reference to a reply that will not finish: the
    // covers, the lyrics, and the control requests. The controller ends the
    // control requests' transport job with this owner (removeOwner).
    void stopReads()
    {
        for (const auto& reply : std::as_const(coverReads_)) dropReply(reply, this);
        coverReads_.clear();
        for (auto* reply : controlNetwork_.findChildren<QNetworkReply*>()) dropReply(reply, this);
        transportToken_ = 0; transportJob_.clear();
        clearSourceLyrics();
    }
    void drawCover(QPainter& p, const QRectF& cover) const
    {
        const QSizeF fitted = QSizeF(artwork_.size()).scaled(cover.size(), Qt::KeepAspectRatio);
        const QRectF image(cover.center() - QPointF(fitted.width() / 2, fitted.height() / 2), fitted);
        p.save(); p.setRenderHint(QPainter::SmoothPixmapTransform); p.drawImage(image, artwork_); p.restore();
    }
    void drawMovingCover(QPainter& p)
    {
        if (artwork_.isNull() || coverRect_.isEmpty()) return;
        p.save(); p.setOpacity(coverCardOpacity_ * coverShown_.value()); drawCover(p, coverRect_); p.restore();
    }
    // The service lists the songs ahead (its state's 'ahead',
    // booth/service/server.py SONGS_AHEAD): the next song and the songs
    // reached by the next skips. The stage reads exactly their covers as soon
    // as they are listed, so a song that starts after a skip or two has its
    // cover. The cache holds them together with the playing song's cover and
    // the previous song's (besidesAhead), so the previous song keeps the cover
    // it had while it played. A song further back is read when the service
    // lists it.
    void readCoversAhead(const QJsonArray& ahead)
    {
        coversAhead_.clear();
        for (const auto& song : ahead) if (const QString url = coverUrl(song.toObject()); !url.isEmpty()) coversAhead_.insert(url);
        artworkCache_.setMaxCost(int(ahead.size()) + Cover::besidesAhead);
        for (const auto& url : std::as_const(coversAhead_)) readCover(url);
    }
    void readCover(const QString& wanted)
    {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (wanted.isEmpty() || artworkCache_.contains(wanted) || coverReads_.contains(wanted) || now < coverRetryAt_.value(wanted)) return;
        QNetworkRequest request{QUrl(wanted)}; request.setTransferTimeout(Cover::downloadMs);
        request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
        auto* reply = artworkNetwork_.get(request); coverReads_.insert(wanted, reply);
        const auto bytes = std::make_shared<QByteArray>(); const auto error = std::make_shared<QString>();
        const auto consume = [reply, bytes, error] {
            if (error->isEmpty() && readBounded(reply, *bytes, Cover::largestBytes)) { *error = Cover::tooLarge(); reply->abort(); }
        };
        connect(reply, &QNetworkReply::readyRead, this, consume);
        connect(reply, &QNetworkReply::finished, this, [this, reply, wanted, bytes, error, consume] {
            consume(); coverReads_.remove(wanted);
            QImage cover;
            if (reply->error() == QNetworkReply::NoError && error->isEmpty()) cover = decodeCover(*bytes, Cover::cardSide, *error);
            else if (error->isEmpty()) *error = reply->errorString();
            // A cover is kept for the playing song or a song ahead. A cover
            // that arrives after its song has left both is dropped, so it does
            // not take a place in the cache from the covers held there.
            if (!cover.isNull() && (wanted == artworkUrl_ || coversAhead_.contains(wanted))) { artworkCache_.insert(wanted, new QImage(cover)); coverRetryAt_.remove(wanted); }
            else if (!cover.isNull()) coverRetryAt_.remove(wanted);
            else coverRetryAt_.insert(wanted, QDateTime::currentMSecsSinceEpoch() + Cover::retryMs);
            if (wanted == artworkUrl_) { artwork_ = cover; artworkError_ = *error; invalidateLayer(); }
            reply->deleteLater();
        });
    }

    static constexpr qsizetype sourceLyricsByteLimit = 2 * 1024 * 1024;
    QJsonObject sourceLyricsTarget() const
    {
        const auto now = state_.value(QStringLiteral("nowPlaying")).toObject();
        const auto playback = state_.value(QStringLiteral("playbackState")).toObject();
        return {{QStringLiteral("uid"), text(now, "uid")}, {QStringLiteral("uri"), text(now, "uri")},
                {QStringLiteral("deviceId"), text(playback.value(QStringLiteral("device")).toObject(), "id")}};
    }
    // The provider's lines of the playing song are read whenever the service
    // has not prepared karaoke for it, whether the lyrics screen is open or
    // not, so that opening the screen shows them at once (scene::Fade::Wait).
    // The read goes through the service to Spotify's own client and leaves
    // Spotify's screen unchanged (booth/service/lyrics.py).
    bool sourceLyricsNeeded() const { return !karaokeFrame().available; }
    bool sourceLyricsShown() const { return lyricsMode_ && sourceLyricsNeeded(); }
    void clearSourceLyrics()
    {
        ++sourceLyricsGeneration_;
        auto old = sourceLyricsReply_; sourceLyricsReply_.clear();
        dropReply(old, this);
        sourceLyricsBytes_.clear(); sourceLyricsPayload_ = {};
        sourceLyricsRequestId_.clear(); sourceLyricsState_ = QStringLiteral("idle"); sourceLyricsError_.clear();
        sourceLyricsAttempted_ = false; sourceLyricsOverflow_ = false;
        if (sourceLyricsText_) { sourceLyricsText_->clear(); sourceLyricsText_->hide(); }
    }
    // A lyrics payload comes from the service's /api/admin/lyrics, and the
    // service checks every answer against its rules before serving it
    // (booth/service/lyrics.py, validate_result). The stage takes a payload
    // that answers its own request (its requestId and target) within
    // sourceLyricsByteLimit bytes, and does not keep a second copy of those
    // rules.
    void updateSourceLyrics()
    {
        const QJsonObject target = sourceLyricsTarget();
        const QString base = requestUrl();
        const bool needed = sourceLyricsNeeded();
        if (needed != sourceLyricsNeeded_ || target != sourceLyricsTarget_ || base != sourceLyricsBase_
            || stateFile_ != sourceLyricsFile_) {
            clearSourceLyrics();
            sourceLyricsNeeded_ = needed; sourceLyricsTarget_ = target;
            sourceLyricsBase_ = base; sourceLyricsFile_ = stateFile_;
        }
        if (!needed) return;
        // Reads use the same fresh, private observation of the occurrence and
        // the device as the transport. A poll for the clock alone does not
        // issue an admitted lyric read again.
        const auto guard = playbackView();
        if (sourceLyricsAttempted_ || !guard.enabled || !fileError_.isEmpty()
            || text(target, "uri").isEmpty()) return;
        const QByteArray secret = adminToken();
        if (secret.isEmpty()) return;
        sourceLyricsAttempted_ = true; sourceLyricsState_ = QStringLiteral("loading");
        sourceLyricsError_.clear(); sourceLyricsBytes_.clear(); sourceLyricsOverflow_ = false;
        const quint64 generation = ++sourceLyricsGeneration_;
        const QString requestId = QUuid::createUuid().toString(QUuid::WithoutBraces);
        sourceLyricsRequestId_ = requestId;
        QUrl url = QUrl(base).resolved(QUrl(QStringLiteral("/api/admin/lyrics")));
        QUrlQuery query;
        query.addQueryItem(QStringLiteral("requestId"), requestId);
        query.addQueryItem(QStringLiteral("expectedCurrentUid"), text(target, "uid"));
        query.addQueryItem(QStringLiteral("expectedUri"), text(target, "uri"));
        query.addQueryItem(QStringLiteral("expectedDeviceId"), text(target, "deviceId"));
        url.setQuery(query);
        const QNetworkRequest request = adminRequest(url, secret, AdminService::lyricsMs, false);
        auto* reply = sourceLyricsNetwork_.get(request); sourceLyricsReply_ = reply;
        reply->setReadBufferSize(sourceLyricsByteLimit + 1);
        connect(reply, &QNetworkReply::readyRead, this, [this, reply, generation] {
            if (generation != sourceLyricsGeneration_ || sourceLyricsReply_ != reply) return;
            sourceLyricsBytes_ += replyBody(reply, sourceLyricsByteLimit + 1 - sourceLyricsBytes_.size());
            if (sourceLyricsBytes_.size() > sourceLyricsByteLimit) {
                sourceLyricsOverflow_ = true; reply->abort();
            }
        });
        connect(reply, &QNetworkReply::finished, this, [this, reply, generation, target, base, requestId, file = stateFile_] {
            if (generation != sourceLyricsGeneration_ || sourceLyricsReply_ != reply) { reply->deleteLater(); return; }
            sourceLyricsReply_.clear();
            sourceLyricsBytes_ += replyBody(reply, sourceLyricsByteLimit + 1 - sourceLyricsBytes_.size());
            const auto document = QJsonDocument::fromJson(sourceLyricsBytes_);
            const auto payload = document.object();
            const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const bool current = sourceLyricsNeeded() && sourceLyricsTarget() == target
                && requestUrl() == base && stateFile_ == file;
            if (!current) { reply->deleteLater(); return; }
            sourceLyricsState_ = QStringLiteral("error"); sourceLyricsPayload_ = {};
            if (!sourceLyricsOverflow_ && sourceLyricsBytes_.size() <= sourceLyricsByteLimit
                && reply->error() == QNetworkReply::NoError && code == 200 && document.isObject()
                && text(payload, "requestId") == requestId
                && payload.value(QStringLiteral("target")).toObject() == target) {
                sourceLyricsPayload_ = payload; sourceLyricsState_ = text(payload, "availability");
                sourceLyricsError_.clear();
                if (text(payload, "timing") == QStringLiteral("none")) {
                    QStringList words;
                    for (const auto value : payload.value(QStringLiteral("lines")).toArray()) words.append(text(value.toObject(), "text"));
                    showLook(sourceLyricsText_, {.plainText = words.join(QChar('\n'))});
                }
            } else if (code == 409 && text(payload, "code") == QStringLiteral("stale_target")) {
                sourceLyricsError_ = QStringLiteral("Pjesma ili uređaj su se promijenili. Čekam potvrđeno stanje.");
            } else if (code == 401) {
                sourceLyricsError_ = QStringLiteral("Lokalna veza za stihove nije potvrđena.");
            } else if (sourceLyricsOverflow_ || sourceLyricsBytes_.size() > sourceLyricsByteLimit) {
                sourceLyricsError_ = QStringLiteral("Odgovor sa stihovima je prevelik za ovaj prikaz.");
            } else {
                sourceLyricsError_ = QStringLiteral("Stihovi trenutačno nisu dostupni. Zatvori i ponovno otvori prikaz za novi pokušaj.");
            }
            sourceLyricsBytes_.clear(); reply->deleteLater(); requestRepaint();
        });
    }
    struct SourceLyricsFrame {
        bool visible = false, available = false, untimed = false;
        QString title, state, reason, clockState, provider, sourceUrl;
        QJsonArray lines;
        QJsonObject line, next;
        int lineIndex = -1;
        double position = 0, countIn = 0;
    };
    SourceLyricsFrame sourceLyricsFrame() const
    {
        SourceLyricsFrame frame; frame.visible = sourceLyricsShown();
        const auto now = state_.value(QStringLiteral("nowPlaying")).toObject();
        const auto spotify = state_.value(QStringLiteral("spotify")).toObject();
        const auto playback = state_.value(QStringLiteral("playbackState")).toObject();
        frame.title = text(now, "title", QStringLiteral("Nema potvrđene pjesme"));
        frame.state = sourceLyricsState_;
        if (!sourceLyricsNeeded()) return frame;
        // The lines belong to the occurrence that was current when they were
        // read. While Spotify's connection or the state file is away, they
        // stay, with their clock held, so a short drop does not blank them.
        const auto target = sourceLyricsTarget();
        const bool matches = !text(target, "uid").isEmpty() && !text(target, "uri").isEmpty()
            && !text(target, "deviceId").isEmpty() && target == sourceLyricsTarget_
            && sourceLyricsBase_ == requestUrl() && sourceLyricsFile_ == stateFile_;
        if (!matches) {
            frame.state = QStringLiteral("waiting"); frame.reason = WaitWords::confirmedTrackAndSpotify; return frame;
        }
        const bool live = spotify.value(QStringLiteral("connected")).toBool() && fileError_.isEmpty();
        const auto provider = sourceLyricsPayload_.value(QStringLiteral("provider")).toObject();
        frame.provider = text(provider, "attribution", text(provider, "name"));
        if (frame.provider.isEmpty()) frame.provider = text(provider, "name");
        const QUrl url(text(provider, "sourceUrl"));
        if ((url.scheme() == QStringLiteral("https") || url.scheme() == QStringLiteral("http")) && url.userInfo().isEmpty())
            frame.sourceUrl = url.toString();
        if (frame.state == QStringLiteral("loading")) frame.reason = WaitWords::loadingLyrics;
        else if (frame.state == QStringLiteral("instrumental")) frame.reason = QStringLiteral("Ova je snimka označena kao instrumental.");
        else if (frame.state == QStringLiteral("unavailable")) frame.reason = QStringLiteral("Za ovu snimku izvor nema dostupne stihove.");
        else if (frame.state == QStringLiteral("error")) frame.reason = sourceLyricsError_;
        else if (frame.state != QStringLiteral("ready")) frame.reason = WaitWords::freshStateForLyrics;
        if (frame.state != QStringLiteral("ready")) return frame;
        frame.available = true; frame.lines = sourceLyricsPayload_.value(QStringLiteral("lines")).toArray();
        frame.untimed = text(sourceLyricsPayload_, "timing") == QStringLiteral("none");
        if (frame.untimed) { frame.clockState = QStringLiteral("untimed"); return frame; }
        frame.position = trackProgress();
        const bool validClock = trackClockValid();
        const bool paused = playback.value(QStringLiteral("paused")).toBool() || now.value(QStringLiteral("paused")).toBool();
        const bool buffering = playback.value(QStringLiteral("buffering")).toBool() || now.value(QStringLiteral("buffering")).toBool();
        frame.clockState = !live || !validClock || buffering ? QStringLiteral("held") : paused ? QStringLiteral("paused") : QStringLiteral("running");
        for (qsizetype i = 0; i < frame.lines.size(); ++i) {
            if (number(frame.lines[i].toObject(), "startMs", 0) > frame.position) break;
            frame.lineIndex = static_cast<int>(i);
        }
        if (frame.lineIndex >= 0) frame.line = frame.lines[frame.lineIndex].toObject();
        if (frame.lineIndex + 1 < frame.lines.size()) {
            frame.next = frame.lines[frame.lineIndex + 1].toObject();
            if (frame.lineIndex < 0) frame.countIn = std::max(0.0, number(frame.next, "startMs", 0) - frame.position);
        }
        return frame;
    }
    QJsonObject sourceLyricsStatus() const
    {
        const auto frame = sourceLyricsFrame();
        QJsonObject result{{QStringLiteral("open"), frame.visible}, {QStringLiteral("needed"), sourceLyricsNeeded_},
            {QStringLiteral("panelVisible"), frame.visible},
            {QStringLiteral("available"), frame.available}, {QStringLiteral("state"), frame.state},
            {QStringLiteral("target"), sourceLyricsTarget_}, {QStringLiteral("requestId"), sourceLyricsRequestId_},
            {QStringLiteral("generation"), QString::number(sourceLyricsGeneration_)},
            {QStringLiteral("timing"), frame.untimed ? QStringLiteral("none") : text(sourceLyricsPayload_, "timing")},
            {QStringLiteral("lineCount"), frame.lines.size()}, {QStringLiteral("lineIndex"), frame.lineIndex},
            {QStringLiteral("positionMs"), frame.position}, {QStringLiteral("clockState"), frame.clockState},
            {QStringLiteral("provider"), frame.provider}, {QStringLiteral("reason"), frame.reason},
            {QStringLiteral("text"), text(frame.line, "text")}, {QStringLiteral("nextText"), text(frame.next, "text")}};
        if (sourceLyricsText_) {
            const auto r = sourceLyricsText_->geometry();
            result.insert(QStringLiteral("staticTextVisible"), sourceLyricsText_->isVisible());
            result.insert(QStringLiteral("staticTextOpacity"), sourceLyricsText_->isVisible() ? staticTextShown() : 0.0);
            result.insert(QStringLiteral("staticBounds"), rectJson(r));
            result.insert(QStringLiteral("scrollValue"), sourceLyricsText_->verticalScrollBar()->value());
            result.insert(QStringLiteral("scrollMaximum"), sourceLyricsText_->verticalScrollBar()->maximum());
        }
        return result;
    }

    struct KaraokeFrame {
        bool visible = false, available = false, manual = false;
        QJsonObject sheet, line, next;
        QString status, phase, clockState, title, reason;
        double position = 0, progress = 0, countIn = 0;
        int lineIndex = -1, syllableIndex = -1;
    };
    KaraokeFrame karaokeFrame() const
    {
        KaraokeFrame frame;
        frame.visible = lyricsMode_;
        const auto playback = state_.value(QStringLiteral("nowPlaying")).toObject();
        frame.title = text(playback, "title", QStringLiteral("Nema potvrđene pjesme"));
        frame.status = frame.phase = QStringLiteral("unavailable");
        frame.reason = QStringLiteral("Za ovu pjesmu još nema pripremljenih stihova.");
        const auto sheet = state_.value(QStringLiteral("karaoke")).toObject();
        const auto lines = sheet.value(QStringLiteral("lines")).toArray();
        if (!sheet.value(QStringLiteral("enabled")).toBool() || lines.isEmpty()) return frame;
        const QString source = text(sheet, "source");
        const bool spotify = source == QStringLiteral("spotify");
        if (spotify) {
            const QString uid = text(playback, "uid");
            if (uid.isEmpty()) {
                frame.status = frame.phase = QStringLiteral("waiting");
                frame.reason = WaitWords::confirmedCurrentTrack; return frame;
            }
            // An occurrence stays authoritative across relinked Spotify URIs.
            // A preloaded URI-only sheet is not current until the service binds it.
            if (text(sheet, "trackUid").isEmpty() || text(sheet, "trackUid") != uid
                || text(sheet, "clockState") == QStringLiteral("unmatched")) return frame;
            const auto connection = state_.value(QStringLiteral("spotify")).toObject();
            if (text(sheet, "clockState") == QStringLiteral("disconnected")
                || (connection.contains(QStringLiteral("connected")) && !connection.value(QStringLiteral("connected")).toBool())) {
                frame.status = frame.phase = QStringLiteral("waiting");
                frame.reason = WaitWords::spotifyAwayForLyrics; return frame;
            }
            if (text(sheet, "status") == QStringLiteral("waiting")) return frame;
        } else if (source == QStringLiteral("manual")) {
            frame.manual = true; frame.title = text(sheet, "title", QStringLiteral("Ručna proba"));
        } else return frame;
        frame.sheet = sheet; frame.available = true; frame.reason.clear();
        frame.status = text(frame.sheet, "status", QStringLiteral("waiting"));
        const double stamp = QDateTime::currentMSecsSinceEpoch();
        const auto sampleValue = frame.sheet.value(QStringLiteral("sampledAt"));
        const auto positionValue = frame.sheet.value(QStringLiteral("positionMs"));
        const bool finiteClock = sampleValue.isDouble() && std::isfinite(sampleValue.toDouble()) && sampleValue.toDouble() <= stamp
            && positionValue.isDouble() && std::isfinite(positionValue.toDouble());
        const double sampledAt = number(frame.sheet, "sampledAt", stamp);
        frame.clockState = text(frame.sheet, "clockState", frame.status == QStringLiteral("playing") ? QStringLiteral("running") : frame.status);
        const bool valid = !frame.sheet.contains(QStringLiteral("clockValid")) || frame.sheet.value(QStringLiteral("clockValid")).toBool();
        const bool playbackHeld = spotify && ((playback.contains(QStringLiteral("clockValid")) && !playback.value(QStringLiteral("clockValid")).toBool())
            || playback.value(QStringLiteral("paused")).toBool() || playback.value(QStringLiteral("buffering")).toBool()
            || (playback.contains(QStringLiteral("playing")) && !playback.value(QStringLiteral("playing")).toBool()));
        const double deadline = number(frame.sheet, "clockValidUntil", 0);
        const bool canAdvance = frame.status == QStringLiteral("playing") && finiteClock && valid && !playbackHeld
            && (!spotify || (deadline > 0 && frame.clockState == QStringLiteral("running")));
        const double elapsed = canAdvance ? std::max(0.0, (spotify ? std::min(stamp, deadline) : stamp) - sampledAt) : 0;
        if (frame.status == QStringLiteral("playing") && (!canAdvance || (spotify && stamp >= deadline))) {
            frame.status = QStringLiteral("held");
            if (spotify && canAdvance && stamp >= deadline) frame.clockState = QStringLiteral("stale");
            else if (!finiteClock || !valid) frame.clockState = QStringLiteral("invalid");
            else if (playbackHeld) frame.clockState = QStringLiteral("held");
        }
        // The backend already applies the offset. A negative anchor must stay
        // signed until elapsed time has been added, or delayed lyrics jump early.
        const double duration = std::max(1.0, number(frame.sheet, "durationMs", 1));
        const double signedPosition = number(frame.sheet, "positionMs", 0) + elapsed;
        frame.position = std::clamp(signedPosition, 0.0, duration);
        if (frame.status == QStringLiteral("finished")) frame.position = duration;
        const double cueClock = frame.status == QStringLiteral("finished") ? frame.position : std::min(frame.position, signedPosition);
        frame.lineIndex = 0;
        for (qsizetype i = 1; i < lines.size(); ++i) {
            if (frame.position < number(lines[i].toObject(), "startMs", duration)) break;
            frame.lineIndex = static_cast<int>(i);
        }
        frame.line = lines[frame.lineIndex].toObject();
        if (frame.lineIndex + 1 < lines.size()) frame.next = lines[frame.lineIndex + 1].toObject();
        const auto syllables = frame.line.value(QStringLiteral("syllables")).toArray();
        frame.phase = QStringLiteral("gap");
        if (!syllables.isEmpty()) {
            frame.syllableIndex = 0;
            for (qsizetype i = 0; i < syllables.size(); ++i) {
                const auto syllable = syllables[i].toObject();
                const double start = number(syllable, "startMs", 0), end = number(syllable, "endMs", start + 1);
                if (cueClock < start) {
                    frame.countIn = start - cueClock;
                    frame.phase = i == 0 ? QStringLiteral("count-in") : QStringLiteral("gap");
                    break;
                }
                frame.syllableIndex = static_cast<int>(i);
                frame.progress = unit((frame.position - start) / std::max(1.0, end - start));
                if (frame.position < end) { frame.phase = QStringLiteral("syllable"); break; }
            }
        }
        if (frame.position >= number(frame.line, "endMs", duration)) {
            frame.phase = frame.next.isEmpty() ? QStringLiteral("outro") : QStringLiteral("gap");
            if (!frame.next.isEmpty()) frame.countIn = std::max(0.0, number(frame.next, "startMs", duration) - frame.position);
        }
        if (frame.status == QStringLiteral("waiting") || frame.status == QStringLiteral("finished")) frame.phase = frame.status;
        return frame;
    }
    // Returns whether the lyrics card is in a wait (scene::Fade::Wait): its
    // lines are not there yet, or their clock is held. An outcome, such as a
    // song without lines or a failed read, is not a wait.
    bool lyricsWaiting() const
    {
        if (sourceLyricsNeeded()) {
            const auto source = sourceLyricsFrame();
            if (source.available) return source.clockState == QStringLiteral("held");
            static const QStringList outcomes{QStringLiteral("instrumental"), QStringLiteral("unavailable"), QStringLiteral("error")};
            return !outcomes.contains(source.state);
        }
        const auto karaoke = karaokeFrame();
        return karaoke.status == QStringLiteral("waiting") || (karaoke.available && karaoke.status == QStringLiteral("held"));
    }
    // Draws a wait's content at the wait's current strength; while the wait is
    // shorter than its threshold, the content is not drawn.
    template <class Draw> static void drawWait(QPainter& p, const scene::Fade::Wait& wait, Draw draw)
    {
        if (wait.value() <= 0) return;
        p.save(); p.setOpacity(p.opacity() * wait.value()); draw(); p.restore();
    }
    // The places of the lyrics card's parts: across in the layout unit, and
    // down in the card's own unit `v`. The card rectangle is empty when the
    // card is too small to show.
    struct LyricsPlaces { QRectF card, line, next, title, state, nextLabel; QPointF ruleFrom, ruleTo; double v = 1; };
    LyricsPlaces lyricsPlaces(double w, double h, double u, double nextHeight) const
    {
        using L = LyricsCard;
        LyricsPlaces at;
        const QRectF card = lyricsCard(w, h, u);
        if (card.height() < L::lowest * u || card.width() < L::narrowest * u) return at;
        const double v = card.height() / L::tallest, inset = L::inset * u;
        at.card = card; at.v = v;
        at.line = card.adjusted(inset, L::lineTop * v, -inset, -L::lineBottom * v);
        at.next = QRectF(card.x() + inset, card.y() + L::nextTop * v, card.width() - 2 * inset, nextHeight * v);
        const QRectF title = card.adjusted(L::titleInset * u, L::titleTop * v, -L::titleInset * u, -L::titleBottom * v);
        at.title = QRectF(title.x(), title.y(), title.width() * L::titleShare, title.height());
        at.state = QRectF(title.x() + title.width() * L::stateFrom, title.y(), title.width() * L::stateShare, title.height());
        at.nextLabel = QRectF(at.next.x(), card.top() + L::nextLabelTop * v, at.next.width(), L::nextLabelHeight * v);
        at.ruleFrom = QPointF(card.left() + inset, card.top() + L::ruleTop * v);
        at.ruleTo = QPointF(card.right() - inset, card.top() + L::ruleTop * v);
        return at;
    }
    // The card's panel and its title, with the painter clipped to the card;
    // the caller restores the painter.
    void drawLyricsFrame(QPainter& p, const LyricsPlaces& at, double u, const QString& title)
    {
        p.save(); p.setClipRect(at.card);
        if (!lyricsImaging_) drawPanel(p, QStringLiteral("stage.lyrics"), at.card, StageInk::cool(), LyricsCard::opacity);
        p.setPen(StageInk::cool());
        drawFitted(p, QStringLiteral("lyrics.title"), title.isEmpty() ? QStringLiteral("Stihovi") : title, uiFont(u, UiMetrics::body, true),
                   at.title, Qt::AlignLeft | Qt::AlignVCenter);
    }
    void drawLyricsState(QPainter& p, const LyricsPlaces& at, double u, const QString& label)
    {
        p.setPen(StageInk::lyricsState());
        drawFitted(p, QStringLiteral("lyrics.state"), label, uiFont(u, UiMetrics::secondary), at.state, Qt::AlignRight | Qt::AlignVCenter);
    }
    // Draws the reason the card does not show lines, and the hint under it.
    void drawLyricsReason(QPainter& p, const LyricsPlaces& at, double u, const QString& reason, const QString& hint, int hintLines)
    {
        using L = LyricsCard;
        p.setPen(StageInk::lyricsReason());
        drawFitted(p, QStringLiteral("lyrics.reason"), reason, stageFont(L::reasonPixels * u, true), at.line, Qt::AlignCenter, L::reasonLines, L::reasonSmallest);
        p.setPen(StageInk::lyricsNext());
        drawFitted(p, QStringLiteral("lyrics.hint"), hint, uiFont(u, UiMetrics::secondary), at.next, Qt::AlignCenter, hintLines);
    }
    // The rule between the line sung and the next one, and the label over
    // the next line.
    void drawLyricsRule(QPainter& p, const LyricsPlaces& at, double u) { line(p, at.ruleFrom, at.ruleTo, StageInk::lyricsRule(), u); }
    void drawNextLabel(QPainter& p, const LyricsPlaces& at, double u)
    {
        p.setPen(StageInk::lyricsNextLabel());
        drawFitted(p, QStringLiteral("lyrics.nextLabel"), QStringLiteral("SLJEDEĆE"), uiFont(u, UiMetrics::small, true), at.nextLabel, Qt::AlignCenter);
    }
    // The lyrics card has two layers, each coming and going by scene::Fade.
    // Its content (lines, or an outcome such as a song without lines) comes in
    // at the fade's pace when it arrives, and is there at once when the card
    // opens on it. Its wait shows only once it has lasted, and fades out as
    // the content comes in. A wait in the state slot crossfades with the
    // slot's own label.
    bool lyricsContentPresent() const
    {
        if (sourceLyricsNeeded()) return sourceLyricsFrame().available || !lyricsWaiting();
        return karaokeFrame().available || !lyricsWaiting();
    }
    // Returns the key of the content shown by the card in `state`: the playing
    // song's occurrence, from a prepared sheet or from the provider. A change
    // of the key is a change of content: the old content fades out as the new
    // comes in.
    static QString lyricsContentKeyOf(const QJsonObject& state)
    {
        const QString uid = text(state.value(QStringLiteral("nowPlaying")).toObject(), "uid");
        const auto sheet = state.value(QStringLiteral("karaoke")).toObject();
        const QString source = text(sheet, "source");
        const bool prepared = sheet.value(QStringLiteral("enabled")).toBool() && !sheet.value(QStringLiteral("lines")).toArray().isEmpty()
            && (source == QStringLiteral("manual") || (source == QStringLiteral("spotify") && text(sheet, "trackUid") == uid));
        return (prepared ? QStringLiteral("sheet:") + source + QLatin1Char(':') + text(sheet, "title") + QLatin1Char(':') : QStringLiteral("source:")) + uid;
    }
    void noteLyricsWait(const QString& label, const QString& reason, const QString& hint, int hintLines)
    {
        lyricsWaitLabel_ = label; lyricsWaitReason_ = reason; lyricsWaitHint_ = hint; lyricsWaitHintLines_ = hintLines;
    }
    void drawLyricsWait(QPainter& p, const LyricsPlaces& at, double u)
    {
        drawWait(p, lyricsWait_, [&] {
            if (!lyricsWaitLabel_.isEmpty()) drawLyricsState(p, at, u, lyricsWaitLabel_);
            if (!lyricsWaitReason_.isEmpty()) drawLyricsReason(p, at, u, lyricsWaitReason_, lyricsWaitHint_, lyricsWaitHintLines_);
        });
    }
    // The state slot's own label, giving way to a wait shown there.
    void drawLyricsSlot(QPainter& p, const LyricsPlaces& at, double u, const QString& label)
    {
        if (label.isEmpty()) return;
        p.save();
        if (!lyricsWaitLabel_.isEmpty()) p.setOpacity(p.opacity() * (1 - lyricsWait_.value()));
        drawLyricsState(p, at, u, label); p.restore();
    }
    template <class Draw> void drawLyricsContent(QPainter& p, Draw draw)
    {
        if (lyricsContent_.value() <= 0) return;
        p.save(); p.setOpacity(p.opacity() * lyricsContent_.value()); draw(); p.restore();
    }
    bool drawSourceLyrics(QPainter& p, double w, double h, double u, const QColor& accent)
    {
        using L = LyricsCard;
        const auto frame = sourceLyricsFrame();
        if (!sourceLyricsNeeded()) { if (sourceLyricsText_ && !lyricsImaging_) sourceLyricsText_->hide(); return false; }
        if (sourceLyricsText_ && !lyricsImaging_ && (!frame.available || !frame.untimed)) sourceLyricsText_->hide();
        const auto at = lyricsPlaces(w, h, u, L::sourceNextHeight);
        if (at.card.isEmpty()) return true;
        const double v = at.v, inset = L::inset * u;
        drawLyricsFrame(p, at, u, frame.title);
        QString label;
        if (frame.available) {
            label = frame.untimed ? QStringLiteral("Bez vremenskih oznaka")
                : frame.clockState == QStringLiteral("paused") ? QStringLiteral("Pauza")
                : frame.clockState == QStringLiteral("held") ? QString()
                : frame.countIn > 0 ? QStringLiteral("Za %1 s").arg(static_cast<int>(std::ceil(frame.countIn / 1000)))
                : QStringLiteral("Redak po redak");
        }
        const QString hint = QStringLiteral("%1 zatvara prikaz.").arg(shortcutKey(GuestShortcut::Lyrics));
        if (lyricsWaiting()) {
            if (frame.available) noteLyricsWait(WaitWords::songPosition, {}, {}, 1);
            else noteLyricsWait({}, frame.reason, hint, 1);
        }
        drawLyricsSlot(p, at, u, label);
        karaokeGeometry_ = {{QStringLiteral("bounds"), rectJson(at.card)}, {QStringLiteral("lineBounds"), rectJson(at.line)},
            {QStringLiteral("nextBounds"), rectJson(at.next)}, {QStringLiteral("note"), QJsonArray()}};
        if (!frame.available) {
            if (!lyricsWaiting()) drawLyricsContent(p, [&] { drawLyricsReason(p, at, u, frame.reason, hint, 1); });
        } else if (frame.untimed) {
            // The untimed text is a widget, so it comes and goes with the card
            // and its content through an opacity effect that is on only while
            // the text is partly shown; an image of the card captures the text
            // as it is (takeLyricsLeaving).
            if (!lyricsImaging_) {
                sourceLyricsText_->setGeometry(at.card.adjusted(inset, L::untimedTop * v, -inset, -L::untimedBottom * v).toAlignedRect());
                sourceLyricsText_->setFont(stageFont(L::untimedPixels * u));
                showLook(sourceLyricsText_, {.tip = frame.provider + (frame.sourceUrl.isEmpty() ? QString() : QChar('\n') + frame.sourceUrl)});
                const double shown = staticTextShown();
                showOpacity(sourceLyricsText_, QStringLiteral("fade"), shown);
                if (shown <= 0) sourceLyricsText_->hide();
                else if (!sourceLyricsText_->isVisible() && isVisible()) { sourceLyricsText_->show(); raiseInOrder({sourceLyricsText_}); }
                karaokeGeometry_.insert(QStringLiteral("lineBounds"), rectJson(sourceLyricsText_->geometry()));
            }
        } else {
            // The provider supplies line starts only. Highlight the complete
            // current line without creating words, syllables or end timestamps.
            const auto drawLine = [&](const QString& name, const QString& words, const QRectF& bounds, double size, QColor color, bool bold, int lines, int smallest) {
                p.setPen(color);
                drawFitted(p, name, words, stageFont(size * u, bold), bounds, Qt::AlignCenter, lines, smallest, L::gap * v);
            };
            drawLyricsContent(p, [&] {
                drawLine(QStringLiteral("lyrics.line"), text(frame.line, "text"), at.line, L::linePixels, accent, true, L::lineLines, L::lineFloor(u));
                drawLyricsRule(p, at, u);
                if (!frame.next.isEmpty()) {
                    drawNextLabel(p, at, u);
                    drawLine(QStringLiteral("lyrics.next"), text(frame.next, "text"), at.next, L::nextPixels, StageInk::lyricsNext(), false, L::nextLines, L::nextFloor(u));
                }
            });
        }
        if (!frame.provider.isEmpty()) drawLyricsContent(p, [&] {
            const QRectF attribution(at.card.x() + inset, at.card.bottom() - L::attributionBottom * v, at.card.width() - 2 * inset, L::attributionHeight * v);
            p.setPen(StageInk::lyricsState());
            drawFitted(p, QStringLiteral("lyrics.attribution"), QStringLiteral("Izvor: ") + frame.provider, uiFont(u, UiMetrics::small),
                       attribution, Qt::AlignCenter);
        });
        drawLyricsWait(p, at, u);
        p.restore(); return true;
    }

    // The lyrics card comes and goes as the screen opens and closes
    // (lyricsCard_), and the content shown before a change fades out over the
    // new from an image of it (lyricsLeavingImage_).
    void drawKaraoke(QPainter& p, double w, double h, double u, QColor orange)
    {
        karaokeGeometry_ = {};
        if (lyricsCard_.hidden()) { if (sourceLyricsText_) sourceLyricsText_->hide(); return; }
        p.save(); p.setOpacity(p.opacity() * lyricsCard_.value());
        drawLyricsCard(p, w, h, u, orange);
        if (!lyricsLeavingImage_.isNull()) {
            p.setOpacity(p.opacity() * lyricsLeaving_.value());
            p.drawImage(lyricsLeavingAt_.topLeft(), lyricsLeavingImage_);
        }
        p.restore();
    }
    double staticTextShown() const { return lyricsCard_.value() * lyricsContent_.value(); }
    // An image of the card's content as it is now, without its panel, for
    // the content to fade out from when it changes.
    void takeLyricsLeaving()
    {
        const double w = width(), h = height(), u = layoutUnit(w, h);
        const QRectF card = lyricsCard(w, h, u);
        if (card.isEmpty() || lyricsContent_.hidden()) return;
        const qreal ratio = devicePixelRatioF();
        QImage image(QSize(int(std::ceil(card.width() * ratio)), int(std::ceil(card.height() * ratio))), QImage::Format_ARGB32_Premultiplied);
        image.setDevicePixelRatio(ratio); image.fill(Qt::transparent);
        QMap<QString, QJsonObject> texts; std::vector<party::KeepClear> panels;
        auto* textsBefore = textPass_; auto* panelsBefore = panelPass_;
        const QJsonObject geometryBefore = karaokeGeometry_;
        textPass_ = &texts; panelPass_ = &panels; lyricsImaging_ = true;
        {
            QPainter shot(&image); shot.setRenderHint(QPainter::Antialiasing); shot.setRenderHint(QPainter::TextAntialiasing);
            shot.translate(-card.topLeft());
            drawLyricsCard(shot, w, h, u, warm());
            if (sourceLyricsText_ && sourceLyricsText_->isVisible())
                sourceLyricsText_->render(&shot, sourceLyricsText_->geometry().topLeft(), QRegion(), QWidget::DrawChildren);
        }
        lyricsImaging_ = false; textPass_ = textsBefore; panelPass_ = panelsBefore; karaokeGeometry_ = geometryBefore;
        lyricsLeavingImage_ = image; lyricsLeavingAt_ = card; lyricsLeaving_ = scene::Fade::Level(true);
    }
    void drawLyricsCard(QPainter& p, double w, double h, double u, QColor orange)
    {
        using L = LyricsCard;
        if (drawSourceLyrics(p, w, h, u, orange)) return;
        const auto frame = karaokeFrame();
        const auto at = lyricsPlaces(w, h, u, L::nextHeight);
        if (at.card.isEmpty()) return;
        const double v = at.v;
        drawLyricsFrame(p, at, u, frame.title);
        if (!frame.available) {
            const QString hint = QStringLiteral("Kad stihovi budu spremni, pojavit će se ovdje. %1 zatvara prikaz.").arg(shortcutKey(GuestShortcut::Lyrics));
            if (lyricsWaiting()) noteLyricsWait({}, frame.reason, hint, 2);
            else drawLyricsContent(p, [&] { drawLyricsReason(p, at, u, frame.reason, hint, 2); });
            drawLyricsWait(p, at, u);
            p.restore();
            karaokeGeometry_ = {{QStringLiteral("bounds"), rectJson(at.card)}, {QStringLiteral("lineBounds"), rectJson(at.line)}};
            return;
        }
        QString stateLabel, waitLabel;
        if (frame.status == QStringLiteral("waiting")) waitLabel = WaitWords::waitingForSong;
        else if (frame.status == QStringLiteral("paused")) stateLabel = QStringLiteral("Pauza");
        else if (frame.status == QStringLiteral("held")) waitLabel = WaitWords::waitingForPosition;
        else if (frame.phase == QStringLiteral("finished")) stateLabel = QStringLiteral("Bravo, ekipa!");
        else if (frame.countIn > 0) stateLabel = QStringLiteral("Za %1 s").arg(static_cast<int>(std::ceil(frame.countIn / 1000)));
        else if (frame.phase == QStringLiteral("outro")) stateLabel = QStringLiteral("Završni taktovi");
        else if (frame.manual) stateLabel = QStringLiteral("Proba stihova");
        if (!waitLabel.isEmpty()) noteLyricsWait(waitLabel, {}, {}, 1);
        drawLyricsSlot(p, at, u, stateLabel);
        // The lines come in with the card's content (lyricsContent_).
        const double cardOpacity = p.opacity();
        p.setOpacity(cardOpacity * lyricsContent_.value());

        // The sung line keeps its syllable colours, so it is laid out from its
        // fit with formats, and not drawn by drawFitted.
        const auto fitted = text_fit::fit(text(frame.line, "text"), stageFont(L::linePixels * u, true), at.line, Qt::AlignCenter, L::lineLines,
                                            L::lineFloor(u), L::noteGap * v);
        const QString words = fitted.text;
        QList<QTextLayout::FormatRange> formats;
        const auto syllables = frame.line.value(QStringLiteral("syllables")).toArray();
        int offset = 0, noteOffset = 0, noteLength = 0;
        for (qsizetype i = 0; i < syllables.size(); ++i) {
            const auto syllable = syllables[i].toObject(); const int length = text(syllable, "text").size();
            QTextLayout::FormatRange range; range.start = offset; range.length = length;
            const bool passed = frame.position >= number(syllable, "endMs", 0);
            range.format.setForeground(passed ? StageInk::words() : StageInk::lyricsUnsung());
            if (i == frame.syllableIndex) {
                noteOffset = offset; noteLength = length;
                if (frame.phase == QStringLiteral("syllable")) range.format.setForeground(orange);
            }
            formats.append(range); offset += length;
        }
        const auto layout = text_fit::layout(fitted, formats);
        p.setPen(StageInk::lyricsLine()); layout->draw(&p, QPointF());
        textPass_->insert(QStringLiteral("lyrics.line"), text_fit::record(fitted));
        QPointF note;
        if (!words.isEmpty() && noteLength > 0) {
            const double cursor = std::clamp(noteOffset + noteLength * frame.progress, 0.0, double(words.size()));
            const int left = std::min(static_cast<int>(std::floor(cursor)), static_cast<int>(words.size()) - 1);
            const QTextLine row = layout->lineForTextPosition(left);
            if (row.isValid()) {
                const int right = std::min(left + 1, row.textStart() + row.textLength());
                const double x0 = row.cursorToX(left), x1 = row.cursorToX(right);
                const double bounce = frame.phase == QStringLiteral("syllable") ? std::sin(frame.progress * pi) * L::noteBounce * v : 0;
                note = QPointF(x0 + (x1 - x0) * (cursor - left), row.y() - L::noteLift * v - bounce);
                p.setFont(stageFont(L::notePixels * u, true)); p.setPen(orange);
                p.drawText(QRectF(note.x() - L::noteWidth / 2 * u, note.y() - L::noteHeight * v, L::noteWidth * u, L::noteHeight * v), Qt::AlignCenter,
                           QStringLiteral("♪"));
            }
        }
        drawLyricsRule(p, at, u);
        if (!frame.next.isEmpty()) {
            drawNextLabel(p, at, u);
            p.setPen(StageInk::lyricsNext());
            drawFitted(p, QStringLiteral("lyrics.next"), text(frame.next, "text"), stageFont(L::nextPixels * u), at.next, Qt::AlignCenter, L::nextLines,
                       L::nextFloor(u), L::gap * v);
        }
        p.setOpacity(cardOpacity);
        drawLyricsWait(p, at, u);
        p.restore();
        karaokeGeometry_ = {{QStringLiteral("bounds"), rectJson(at.card)}, {QStringLiteral("lineBounds"), rectJson(at.line)},
                            {QStringLiteral("note"), QJsonArray{note.x(), note.y()}}};
    }
    double seconds() const { return clock_.elapsed() / double(msPerSecond); }
    QString palette() const { return text(state_.value(QStringLiteral("scene")).toObject(), "palette"); }
    QColor warm() const { return StageInk::warm(palette()); }
    QString sceneMode() const
    {
        QString mode = text(state_.value(QStringLiteral("scene")).toObject(), "mode", QStringLiteral("auto"));
        if (mode != QStringLiteral("auto")) return mode;
        const std::array<QString, 4> modes{QStringLiteral("orbit"), QStringLiteral("robots"), QStringLiteral("laser"), QStringLiteral("orbit")};
        return modes[static_cast<std::size_t>(seconds() / Pace::sceneModeSeconds) % modes.size()];
    }
    void applyEffect()
    {
        if (!cube_) return;
        effectIndex_ = std::clamp(state_.value(QStringLiteral("scene")).toObject().value(QStringLiteral("effect")).toInt(0), 0, allEffects);
        QStringList missing;
        for (std::size_t index = 0; index < sceneEffects().size(); ++index) {
            const QString& name = sceneEffects()[index].action;
            auto* action = cube_->window()->findChild<QAction*>(name);
            const bool wanted = (effectIndex_ & effectBit(index)) != 0;
            if (!action) { if (wanted) missing.append(name); continue; }
            if (!effectBefore_.contains(name)) effectBefore_.insert(name, action->isChecked());
            if (action->isChecked() != wanted) action->trigger();
        }
        effectError_ = missing.isEmpty() ? QString() : QStringLiteral("Load scene modules for: ") + missing.join(QStringLiteral(", "));
    }
    void openRequests()
    {
        showRequests(true);
        if (desk_) desk_->focusSearch();
    }
    void showSpotify()
    {
        if (!spotifyAction_->isEnabled() || toggleProcess_) return;
        returnFocus_ = QApplication::focusWidget(); windowToggleError_.clear();
        auto* process = new QProcess(this); toggleProcess_ = process;
        const auto finish = [this, process](bool failed) {
            if (toggleProcess_ != process) return;
            if (failed) {
                windowToggleError_ = QString::fromUtf8(process->readAllStandardError()).trimmed();
                if (windowToggleError_.isEmpty()) windowToggleError_ = process->errorString();
                if (desk_) desk_->showNotice(QStringLiteral("Prebacivanje na Spotify nije uspjelo. Pokušaj ponovno."));
            }
            toggleProcess_ = nullptr; process->deleteLater();
        };
        connect(process, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), this,
                [finish](int code, QProcess::ExitStatus status) { finish(code != 0 || status != QProcess::NormalExit); });
        connect(process, &QProcess::errorOccurred, this, [finish](QProcess::ProcessError error) {
            if (error == QProcess::FailedToStart) finish(true);
        });
        process->start(text(windowToggle_, "program", QStringLiteral("python3")),
                       {text(windowToggle_, "script"), QStringLiteral("spotify"), QStringLiteral("--socket"), text(windowToggle_, "socket"),
                        QStringLiteral("--data"), text(windowToggle_, "data")});
    }
    void loadImage(const QString& file, QString& previous, QImage& target, QSize maxSize)
    {
        if (file == previous && (!target.isNull() || file.isEmpty())) return;
        previous = file; target = {};
        if (file.isEmpty()) return;
        QImageReader reader(file); reader.setAutoTransform(true);
        QSize size = reader.size();
        if (size.isValid() && (size.width() > maxSize.width() || size.height() > maxSize.height()))
            reader.setScaledSize(size.scaled(maxSize, Qt::KeepAspectRatio));
        target = reader.read();
    }
    void tick()
    {
        ticked_.restart(); ++ticks_;
        // The waits move with the frame; their shown content changes only once
        // they have lasted (scene::Fade::Wait).
        const double waited = lapSeconds(waitClock_);
        if (const auto control = playbackView(); playbackWait_.advance(control.enabled ? QString() : control.reason, waited))
            applyPlaybackLook(control);
        if (desk_) desk_->stepFrame(waited);
        lyricsWait_.advance(lyricsWaiting(), waited);
        if (const QString key = lyricsContentKeyOf(state_); key != lyricsContentKey_) { lyricsContentKey_ = key; lyricsContent_ = scene::Fade::Level(); }
        // The card comes and goes as the screen opens and closes, and the
        // content it showed before a change fades out over the new.
        lyricsCard_.advance(lyricsMode_, waited);
        if (!lyricsLeaving_.advance(false, waited) && lyricsLeaving_.hidden()) lyricsLeavingImage_ = {};
        lyricsContent_.advance(lyricsContentPresent(), waited);
        coverShown_.advance(!artwork_.isNull(), waited);
        const double t = seconds();
        if (t >= nextEffectCheck_) { applyEffect(); nextEffectCheck_ = t + 1; }
        // A caption's time is up: the job is complete, and its rule frees the
        // band for the next cue.
        if (cueToken_ && t - cueStart_ >= cue_.seconds) endCaption();
        // The stage offers an aside of its own when it has been quiet; the
        // controller takes it only while the band is free.
        if (des_ && !cueToken_ && t > nextAside_ && t - lastExternalCue_ > CaptionTime::quietAfter
            && state_.value(QStringLiteral("autoJokes")).toBool(true) && des_->lacking(QStringLiteral("aside")).isEmpty())
            des_->post(QStringLiteral("aside"), {{QStringLiteral("aside"), true}});
        advanceDeliveries(t);
        if ((photoToken_ || photoWaiting_) && photoExpires_ > 0 && QDateTime::currentMSecsSinceEpoch() >= photoExpires_) endPhoto();
        // The photograph fades in and out, a cover that arrived late comes in,
        // and the queue's cards pass to new places, at the scene's pace
        // (scene::Fade). An element at rest is part of the cached layer; an
        // element in motion is drawn in the time-driven pass from a sprite,
        // over its own region only (paintAnimated). The layer is therefore
        // drawn again when an element starts or ends a move, and not on every
        // frame of the move.
        bookShown_.advance(bookVisible(), lapSeconds(bookClock_));
        QString rest;
        for (const auto& mover : movers_) rest += mover.leaves() ? QLatin1Char('m') : QLatin1Char('r');
        if (rest != restKey_) {
            restKey_ = rest;
            for (auto& mover : movers_) if (!mover.leaves() && !mover.leftOut) mover.settle();
            invalidateLayer();
        }
        // The overlay is screen UI above the GL scene. Between state updates only
        // its time-driven parts change, so only their regions are repainted; the
        // previous regions are included so that finished elements are erased.
        const QRegion animated = animatedRegion(t);
        if (controlsDue_) { controlsDue_ = false; updatePlaybackControl(); }
        if (repaintDue_) { repaintDue_ = false; update(); }
        else if (!(animated + animated_).isEmpty()) update(animated + animated_);
        animated_ = animated;
    }
    QRegion animatedRegion(double t)
    {
        const double w = width(), h = height();
        const double u = layoutUnit(w, h);
        QRegion region;
        constexpr int slack = Pace::repaintSlack;
        const auto add = [&region](const QRectF& r) { if (!r.isEmpty()) region += r.toAlignedRect().adjusted(-slack, -slack, slack, slack); };
        // The track progress line advances with the playback clock, by about
        // five pixels a second; it is repainted when its filled width changes.
        const QRectF bar = progressBar();
        const int filled = bar.isEmpty() ? -1 : int(bar.width() * progressFraction());
        if (filled != progressPixels_) { add(bar); progressPixels_ = filled; }
        // Captions fade in and out; between the fades they hold still.
        if (!cue_.text.isEmpty()) {
            const double age = t - cueStart_;
            const double fading = scene::Fade::seconds + fadeRepaintSlack;
            if (age < fading || cue_.seconds - age < fading) add(captionRect(w, h, u));
        }
        // The delivery bubble's pointer follows its moving robot.
        for (const auto& delivery : deliveries_) {
            if (!telling(delivery, t, Pace::bubbleRepaint)) continue;
            const auto bubble = deliveryBubble(w, h, u, delivery, t);
            add(bubble.box.united(QRectF(bubble.anchor, bubble.tip).normalized()));
        }
        // Lyrics advance with the playback clock.
        if (!lyricsCard_.hidden() || !lyricsLeavingImage_.isNull()) add(lyricsCard(w, h, u));
        // Elements in motion, drawn from sprites in the time-driven pass.
        for (auto& mover : movers_) if (mover.leaves() || mover.leftOut) add(mover.region());
        if (countdownActive()) add(countdownRect(w, h, u));
        return region;
    }
    bool bookVisible() const
    {
        // A photograph is on screen while its job holds the stage centre.
        return photoToken_ != 0 && !book_.isNull();
    }
    QRectF lyricsCard(double w, double h, double u) const
    {
        using L = LyricsCard;
        const double margin = StageLayout::margin * u;
        return QRectF(margin, contentTop(u), w - 2 * margin, std::min(L::tallest * u, graphicsBottom(w, h, u) - L::aboveRobots * u));
    }
    // The robots' size on the stage, as a multiple of their drawn size: 1
    // without a setting. /veličina sets it as a share of the largest.
    struct GraphicsScale { static constexpr double smallest = .4, largest = 4.0; };
    double graphicsScale() const
    {
        return std::clamp(number(state_.value(QStringLiteral("scene")).toObject(), "graphicsScale", 1), GraphicsScale::smallest, GraphicsScale::largest);
    }
    static double captionMinimum(double u) { return std::max(Caption::smallestPixels, Caption::pixels * u * Caption::smallestShare); }
    QRectF captionRect(double w, double h, double u) const
    {
        if (cue_.text.isEmpty()) return {};
        using C = Caption;
        const double widest = std::min(w * C::widthShare, C::widest * u), padX = 2 * C::padX * u, padY = 2 * C::padY * u;
        // The card holds the caption's fitted words: at most C::lines lines,
        // and a caption too long for them is cut, and not shrunk below
        // smallestShare.
        const auto words = text_fit::fit(cue_.text, stageFont(C::pixels * u, true), QRectF(0, 0, widest - padX, C::tallest * u - padY),
                                           Qt::AlignCenter, C::lines, captionMinimum(u));
        const double width = std::min(widest, std::max(C::narrowest * u, words.bounds.width() + padX));
        const double height = std::min(C::tallest * u, words.bounds.height() + padY);
        return QRectF((w - width) / 2, h - C::bottom * u - height, width, height);
    }
    // Returns the top of the stage's content, below the header's cards:
    // lyrics, the delivery robot and its bubble stay under it.
    static double contentTop(double u) { return LyricsCard::contentTop * u; }
    double graphicsBottom(double w, double h, double u) const
    {
        Q_UNUSED(w);
        // Robot paths retain a fixed caption clearance. Photographs extend
        // underneath the captions and have their own bottom-anchored bounds.
        return h - (Caption::bottom + Caption::tallest + Caption::robotClearance) * u;
    }
    void drawCaption(QPainter& p, double w, double h, double u, QColor white, QColor orange)
    {
        if (cue_.text.isEmpty()) return;
        using C = Caption;
        const double age = seconds() - cueStart_;
        using scene::Fade;
        const double opacity = std::min(Ease::inOut(age / Fade::seconds), Ease::inOut((cue_.seconds - age) / Fade::seconds));
        p.save(); p.setOpacity(opacity);
        const QRectF card = captionRect(w, h, u);
        drawPanel(p, QStringLiteral("stage.caption"), card, orange, C::opacity);
        p.setPen(white);
        drawFitted(p, QStringLiteral("caption"), cue_.text, stageFont(C::pixels * u, true),
                   card.adjusted(C::padX * u, C::padY * u, -C::padX * u, -C::padY * u), Qt::AlignCenter, C::lines, captionMinimum(u));
        p.restore();
    }
    void submitScene(scene::Frame& frame)
    {
        if (!isVisible() || !cube_) return;
        const double w = width(), h = height(), t = seconds();
        if (w <= 0 || h <= 0) return;
        const double u = layoutUnit(w, h);
        const QColor orange = warm(), cyan = StageInk::cool();
        const QString mode = sceneMode();
        using A = Ambience;
        const double energy = unit(number(state_.value(QStringLiteral("scene")).toObject(), "energy", booth::sceneDefaults().energy));
        // The host's audio module sets the cube's scale and tint, and the
        // fleet reads those values and does not open a second audio stream.
        const double pulse = unit((cube_->m_tint.y() - A::tintRest) * A::tintGain), reaction = A::calm + energy * (1 - A::calm);
        // The ambient marks are drawn on one far plane. The robots' bodies are
        // separate submissions, so foreground dancers and the scene's 3-D
        // objects can cross the fleet. The ambience and the fleet are fade
        // groups of the scene (scene::Fade): a change of scene mode fades them
        // in and out.
        if (mode != QStringLiteral("quiet")) {
            const auto ambience = frame.group(QStringLiteral("stage.ambience.") + mode);
            frame.add(QStringLiteral("fleet-ambience"), A::depth, [&](QPainter& p) {
                if (mode == QStringLiteral("laser")) {
                    p.save(); p.setCompositionMode(QPainter::CompositionMode_Plus);
                    for (int i = 0; i < A::lasers; ++i) {
                        const double a = t * A::laserSpeed + i * 2 * pi / A::lasers;
                        const QPointF start(w * (i % 2 ? 1 - A::laserFoot : A::laserFoot), h * A::laserRow);
                        const QPointF end(w / 2 + std::sin(a) * w * A::laserReach, h * (A::laserTop + A::laserDip * std::cos(a * A::laserDipSpeed)));
                        line(p, start, end, alpha(i % 2 ? cyan : orange, (A::laserInk + pulse * A::laserPulse) * reaction), A::laserWidth * u);
                    }
                    p.restore();
                } else if (mode != QStringLiteral("quiet")) {
                    // Sparks on a sunflower spiral (golden-angle steps), each
                    // ring drifting at its own speed.
                    p.save(); p.setCompositionMode(QPainter::CompositionMode_Plus);
                    for (int i = 0; i < A::sparks; ++i) {
                        const double a = i * A::goldenAngle + t * (A::drift + (i % A::driftRings) * A::driftStep);
                        const double r = A::innermost + A::spread * ((i * A::scatter) % A::scatterRing) / double(A::scatterRing);
                        const QPointF v(w / 2 + std::cos(a) * w * r, h * A::sparkRow + std::sin(a) * h * r * A::sparkAspect);
                        p.setPen(Qt::NoPen); p.setBrush(alpha(i % A::sparkSizes ? cyan : orange, A::sparkInk + pulse * A::sparkPulse));
                        const double size = (1.0 + i % A::sparkSizes + pulse) * u;
                        p.drawEllipse(v, size, size);
                    }
                    p.restore();
                }

            });
        }
        const auto formation = formations_ ? formations_->current() : party::Formation{};
        // Visiting performers keep clear of the kinds of region listed by
        // clearRules, the act's text (clearShift), and pass the act's
        // performers, props and scenery by depth (OverlapSides); the regions
        // of those kinds are there for the act's own props.
        keepClear_.clear();
        for (const auto& region : formation.keepClear)
            if (keptClear(region)) keepClear_.push_back(region);
        marksActive_ = formations_ && formations_->active();
        marks_ = formation;
        // The act may cover the stage's panels and keep a place for the song
        // card. The panels fade out under it and back after it at the
        // scene's pace (scene::Fade), the act's own actors with them;
        // the last covers stay known while the panels come back. The layer
        // is drawn again while the cover moves, and the control buttons
        // follow after this frame.
        const bool covering = !formation.covers.empty();
        if (covering && (formation.covers != covers_ || formation.songCard != songCard_)) {
            covers_ = formation.covers; songCard_ = formation.songCard; layerDirty_ = true;
        }
        const double coverElapsed = lapSeconds(coverClock_);
        if (coverTransition_.advance(covered_, covering, coverElapsed, ++coverFrame_)) layerDirty_ = true;
        if (!covering && covered_.hidden() && (!covers_.empty() || !songCard_.isEmpty())) {
            covers_.clear(); songCard_ = QRectF(); layerDirty_ = true;
        }
        // Inside the cube's paint: the overlay and the controls under the
        // cover follow with the next frame (requestRepaint, controlsDue_).
        if (layerDirty_) { requestRepaint(); controlsDue_ = true; }
        const QRectF stageArea(0, 0, w, h);
        // The scene's actors of the previous frame; every performer takes its
        // sides of these actors (OverlapSides).
        static const std::vector<scene::Sprite> none;
        const auto& composed = scene_ ? scene_->composed() : none;
        overlapSides_.beginFrame();
        if (mode == QStringLiteral("robots")) {
            using S = FleetScene;
            const auto fleet = frame.group(QStringLiteral("stage.fleet"));
            for (int kind = 0; kind < fleetSize; ++kind) {
                if (!robotHasMark(kind)) continue;
                // A robot that is out on a delivery has left its mark.
                const double present = fleetPresence(kind, t);
                if (present <= 0) continue;
                const QString id = QStringLiteral("fleet-") + robotName(kind);
                // The robot as drawn, carried record included, moves out of the
                // act's text (clearShift).
                const auto raw = fleetPose(kind, w, h, u, t, formation);
                const QRectF drawn = frame.measure([&](QPainter& p) {
                    robot(p, kind, raw.at, raw.scale, t + kind, t * S::rollSpeed, raw.facing, pulse, raw.carrying);
                });
                auto pose = moved(raw, clearShift(id, [&](QPointF shift) { return drawn.translated(shift); },
                                                  std::max(drawn.width() * S::approachShare, S::approach * u), stageArea, t), h);
                pose.depth = overlapSides_.hold(id, pose.depth, !pose.flying, drawn.translated(pose.at - raw.at), composed, id);
                if (pose.flying) frame.ground(id + QStringLiteral("-shadow"), [&](QPainter& p) {
                    // A flyer's shadow marks the floor point that gives the
                    // flyer its depth, independently of the sides held by the
                    // flyer (OverlapSides).
                    p.setPen(Qt::NoPen); p.setBrush(QColor(0, 0, 0, int(S::shadowAlpha * present)));
                    p.drawEllipse(pose.floor, S::shadowWidth * pose.scale, S::shadowHeight * pose.scale);
                });
                frame.add(id, pose.depth, [&](QPainter& p) {
                    p.setOpacity(present);
                    robot(p, kind, pose.at, pose.scale, t + kind, t * S::rollSpeed, pose.facing, pulse, pose.carrying);
                });
                if (present > S::tagFrom) fleetTag(frame, id, kind, pose, h, u, orange);
            }
        }
        for (auto& delivery : deliveries_) {
            // A delivery robot flies or drives on the act's crossing lane. Its
            // speech bubble remains screen UI, independent of scene depth, but
            // it belongs to the robot: from shortly before it shows, the robot
            // and its bubble move out of the act's text together. The lane's
            // move is vertical and starts well before the robot reaches the
            // text, so it rises or sinks smoothly as it crosses.
            const QString id = QStringLiteral("fleet-delivery-") + robotName(delivery.kind);
            fitDelivery(frame, w, h, u, delivery, formation, t);
            const auto raw = deliveryPose(w, h, u, delivery, t, formation);
            using S = FleetScene;
            const bool talking = telling(delivery, t, S::bubbleLead);
            const QRectF drawn = frame.measure([&](QPainter& p) {
                robot(p, delivery.kind, raw.at, raw.scale, t, raw.at.x(), 1, pulse, raw.carrying);
            });
            auto pose = moved(raw, clearShift(id, [&](QPointF shift) {
                const QRectF robotBox = drawn.translated(shift);
                return talking ? robotBox.united(bubbleAt(w, h, u, delivery, t, moved(raw, shift, h)).box) : robotBox;
            }, S::deliveryApproach * u, stageArea, t), h);
            const float floorDepth = pose.depth;
            pose.depth = overlapSides_.hold(id, pose.depth, !pose.flying, drawn.translated(pose.at - raw.at), composed, id);
            frame.add(id, pose.depth, [&](QPainter& p) {
                robot(p, delivery.kind, pose.at, pose.scale, t, pose.at.x(), 1, pulse, pose.carrying);
            });
            const double handed = t - handoverAt(delivery);
            if (handed >= 0 && handed < S::recordFlight) {
                // The delivered record flies from the robot to the deck. When
                // the deck lies on the act's text, the record lands next to
                // it, on the side of its approach, so its flight does not
                // cross the text. On the way it steps out of the act's text
                // like any performer (clearShift).
                const double fade = Ease::steady((S::recordFlight - handed) / S::recordFade), delivered = Ease::inOut(handed / S::recordLands);
                const double radius = S::record * u * graphicsScale(), turn = t * S::recordSpin;
                const QPointF pickup = pose.at + RobotDrawing::cargo(delivery.kind) * pose.scale;
                const QPointF deck(w * centreX, h * S::deckRow);
                const QRectF record = frame.measure([&](QPainter& p) { disc(p, deck, radius, orange, turn); });
                const QPointF landing = deck + clearShift(id + QStringLiteral("-record"),
                    [&](QPointF shift) { return record.translated(shift); }, 0, stageArea, t, QPointF(0, pickup.y() - deck.y()));
                QPointF at = pickup * (1 - delivered) + landing * delivered;
                const QPointF flying = at - deck;
                at += clearShift(id + QStringLiteral("-record-flight"), [&](QPointF shift) { return record.translated(flying + shift); },
                                 0, stageArea, t, QPointF(0, pickup.y() - at.y()));
                // The record flies too, from its robot's floor point.
                const float recordDepth = overlapSides_.hold(id + QStringLiteral("-record"), floorDepth, false,
                                                           record.translated(at - deck), composed, id);
                frame.add(id + QStringLiteral("-record"), recordDepth, [&](QPainter& p) {
                    p.save(); p.setOpacity(fade); disc(p, at, radius, orange, turn); p.restore();
                });
            }
            fleetTag(frame, id, delivery.kind, pose, h, u, orange);
        }
        // A performer absent from this frame, such as a robot out on a
        // delivery or a record that has landed, starts at its move's place
        // when it comes back, and does not move there from where it was last
        // drawn.
        for (auto it = clearings_.begin(); it != clearings_.end();)
            it = it->second.motion.time == t ? std::next(it) : clearings_.erase(it);
        // A tag lasts as long as its robot's clearing.
        for (auto it = tags_.begin(); it != tags_.end();)
            it = clearings_.count(it->chopped(tagSuffix.size())) ? std::next(it) : tags_.erase(it);
    }
    // The ambience behind the fleet, on one far plane at `depth`. The scene's
    // energy (booth::sceneDefaults().energy when unset) and the audio pulse,
    // read from the cube's tint around tintRest with tintGain, light it, and
    // at zero energy it is at `calm`. In the laser mode, `lasers` beams rise
    // from the floor's sides (laserFoot from each edge, at laserRow) and sweep
    // across; otherwise `sparks` sparks of sparkSizes sizes circle the centre.
    struct Ambience {
        static constexpr float depth = 35.F;
        static constexpr double tintRest = .5, tintGain = 2.2, calm = .20;
        static constexpr int lasers = 12;
        static constexpr double laserSpeed = .11, laserFoot = .08, laserRow = .78, laserReach = .62, laserTop = .19, laserDip = .18, laserDipSpeed = 1.3;
        static constexpr double laserInk = .05, laserPulse = .10, laserWidth = 2;
        static constexpr int sparks = 38, driftRings = 4, scatter = 17, scatterRing = 37, sparkSizes = 3;
        static constexpr double goldenAngle = 2.399963, drift = .04, driftStep = .009, innermost = .20, spread = .26;
        static constexpr double sparkRow = .49, sparkAspect = .7, sparkInk = .18, sparkPulse = .22;
    };
    // How the scene shows the fleet. A robot on its mark rolls its wheels
    // rollSpeed units a second and starts to move out of the act's text
    // `approach` layout units away, or approachShare of its width
    // (clearRules); a flyer's shadow is shadowWidth x shadowHeight robot units
    // at shadowAlpha; a tag shows while the robot is more than tagFrom
    // present. A delivery robot moves out together with its bubble from
    // bubbleLead seconds before the bubble shows, from deliveryApproach away
    // from the act's text. The record handed over by the robot flies to the
    // deck (at deckRow of the height) in recordLands seconds, spinning
    // recordSpin degrees a second, is `record` layout units in radius at the
    // graphics scale, and fades over the last recordFade of recordFlight
    // seconds.
    struct FleetScene {
        static constexpr double rollSpeed = 18, approach = 120, approachShare = .5, shadowWidth = 30, shadowHeight = 6, tagFrom = .5;
        static constexpr int shadowAlpha = 72;
        static constexpr double bubbleLead = 1.0, deliveryApproach = 240;
        static constexpr double recordFlight = 5.5, recordFade = 2, recordLands = 1.3, record = 28, recordSpin = 36, deckRow = .57;
    };
    // Where the robots rest without marks: spread from `left` of the width,
    // `spacing` apart, swaying `sway` layout units at swaySpeed, on `row` of
    // the height (shifted per robot by FleetRobot::restShift), and at least
    // `below` robot units and floorSlack pixels above the robots' lowest
    // place (graphicsBottom).
    struct FleetRest {
        static constexpr double left = .20, spacing = .30, swaySpeed = .5, sway = 24, row = .68, below = 42, floorSlack = 36;
    };
    // A robot's name tag: its text grows with the robot, pixelsPerScale per
    // unit of scale between smallest and largest pixels and up to widestChars
    // characters wide; it keeps `gap` robot units from the robot, at most
    // largestGap layout units, stays `bottom` layout units above the pane's
    // bottom, and its edge is the accent at `edge`.
    struct FleetTag {
        static constexpr double pixelsPerScale = 10, smallest = 14, largest = 32, widestChars = 12, gap = 3, largestGap = 5.5, bottom = 78, edge = .55;
    };
    // A fleet robot's place in this frame. An act's marks take precedence;
    // without them the fleet keeps its resting spread across the stage
    // (FleetRest).
    struct FleetPose {
        QPointF at, floor;        // body reference point and the floor point that sets the depth
        double scale = 1, facing = 0;
        float depth = cubeViewDistance;
        bool carrying = false, flying = false;
    };
    FleetPose fleetPose(int kind, double w, double h, double u, double t, const party::Formation& formation) const
    {
        FleetPose pose;
        pose.scale = fleetScale(kind, u);
        using F = FleetRest;
        const bool flies = robotFlies(kind);
        const auto& marks = flies ? formation.flyers : formation.walkers;
        const std::size_t slot = std::size_t(fleetRobot(kind).mark);
        const double standing = RobotDrawing::groundClearance * pose.scale;
        if (slot < marks.size()) {
            const auto& mark = marks[slot];
            pose.floor = mark.ground; pose.facing = mark.facing; pose.carrying = mark.carrying;
            pose.flying = flies && mark.altitude > 0;
            pose.at = mark.ground - QPointF(0, flies ? mark.altitude : standing);
        } else {
            const double x = w * (F::left + kind * F::spacing) + std::sin(t * F::swaySpeed + kind) * F::sway * u;
            const double y = std::min(h * (F::row + fleetRobot(kind).restShift), graphicsBottom(w, h, u) - F::below * pose.scale - F::floorSlack);
            pose.at = QPointF(x, y); pose.floor = QPointF(x, y + standing); pose.facing = std::cos(t + kind);
        }
        pose.depth = scene::groundDepth(pose.floor.y() / h);
        return pose;
    }
    // Each tag is placed against its robot's drawing in this frame
    // (scene::placeTag). A walker's tag is on the floor just in front of its
    // wheels, so the floor does not cover it. A flyer's tag is above its
    // rotors, because a carried record hangs below the flyer. A tag placed
    // above stays at its robot's depth, and a tag below a walker takes the
    // floor's depth at its own bottom. A tag keeps clear of the same kinds of
    // region as its robot, the act's text (clearRules), and passes props by
    // depth together with its robot.
    void fleetTag(scene::Frame& frame, const QString& id, int kind, const FleetPose& pose, double h, double u, QColor accent) const
    {
        using T = FleetTag;
        const QString name = robotName(kind);
        const QFont font = stageFont(std::clamp(pose.scale * T::pixelsPerScale, T::smallest, T::largest), true);
        const double widest = font.pixelSize() * T::widestChars;
        const bool flies = robotFlies(kind);
        tags_.insert(id + tagSuffix);
        // The gap grows with the robot, up to a bound in screen units, so the
        // tag of a large robot such as MORUS still sits against it.
        const auto placed = scene::placeTag(frame, id + QStringLiteral("-tag"), id, pose.at.x(),
            scene::tagSize(font, name, widest), flies ? scene::TagSide::Above : scene::TagSide::Below,
            std::min(T::gap * pose.scale, T::largestGap * u), QRectF(0, 0, width(), h - T::bottom * u), keepClearBoxes());
        if (placed.box.isEmpty()) return;
        const bool onFloor = !flies && placed.side == scene::TagSide::Below;
        const float depth = onFloor ? scene::groundDepth(placed.box.bottom() / h) : pose.depth;
        scene::addTag(frame, placed.name, depth, QPointF(placed.box.center().x(), placed.box.top()), name, font,
                            StageInk::tag(), alpha(accent, T::edge), widest);
    }
    // A delivery robot's largest scale on the act's lane (fitDelivery). `size`
    // follows the target scale by the motion rule (scene::motion), and `texts`
    // holds the act's text regions of the last frame, so a text that appears
    // already shown is noticed.
    struct DeliveryFit { double scale = std::numeric_limits<double>::infinity(); scene::motion::Scale size; QStringList texts; };
    // A delivery arrives, waits for the centre, tells its message, leaves, and
    // is then done (Told); deliveryPhases holds each phase's name for the
    // status.
    enum DeliveryPhase { Arriving, Waiting, Telling, Leaving, Told };
    static constexpr std::array<const char*, Told + 1> deliveryPhases{"arriving", "waiting", "telling", "leaving", "told"};
    // A delivery on stage. Its three jobs belong to the controller: the robot
    // arrives, tells its message at the stage centre and leaves. Its place on
    // the lane is a number: 0 is off stage on the left, 1 the centre and 2 off
    // stage on the right (DeliveryLane).
    struct Delivery {
        quint64 token = 0;
        DeliveryFit fit;
        int kind = 0;
        DeliveryPhase phase = Arriving;
        QString words;
        bool holdsText = false;       // a message keeps its words; a record delivery turns to the chorus call
        double from = 0, to = 0, moveStart = 0, moveSeconds = 1;   // its current move along the lane
        double phaseStart = 0, handover = std::numeric_limits<double>::infinity();   // when it hands its record over
    };
    static constexpr double tellSeconds = 6.5, handoverAfter = 3.0;
    // How deliveries move on the lane. A move takes secondsPerLength per lane
    // unit, at least shortestMove; robots waiting line up queueSpacing apart
    // left of the centre, no nearer the edge than nearestPlace, and move up
    // at queueSpeed. A robot given the centre moves there at tellSpeed and
    // starts telling tellLead seconds before it arrives, unless it is within
    // atCentre of it; a robot leaving takes leaveSeconds to the right edge.
    struct DeliveryLane {
        static constexpr double offLeft = 0, centre = 1, offRight = 2;
        static constexpr double shortestMove = .9, smallestMove = .05, queueSpacing = .30, nearestPlace = .08, queueSpeed = 4.5;
        static constexpr double tellSpeed = 4.0, tellLead = .5, atCentre = .02, leaveSeconds = 5.5, sameTarget = 1e-6;
        // Its size and place: the heights of a flyer and a walker in robot
        // units, the pixels kept free around it, how far off stage it starts,
        // a flyer's hop in layout units, the rows used for flying or driving
        // without the act's lane, and its distances from the header and the
        // bottom.
        static constexpr double flyerHeight = 112, walkerHeight = 90, slack = 36, offstage = 78, hop = 32;
        static constexpr double flyerRow = .40, walkerRow = .69, flyerFloor = .68, belowHeader = 32, flyerBelow = 80, walkerBelow = 42;
        // fitDelivery's bisection steps.
        static constexpr int fitSteps = 24;
    };
    // A delivery robot's speech bubble: as wide as a message or a record's
    // call, holding at most `lines` lines padded by padX and padY, at least
    // `height` high for one line; its top lies `rise` robot units above the
    // robot plus riseUnits; its pointer ends tipRise robot units above the
    // robot and stays pointerInset pixels inside the bubble's ends.
    struct DeliveryBubble {
        static constexpr int lines = 3;
        static constexpr double messageWidth = 560, callWidth = 410, padX = 14, padY = 5, textSpare = 28, textHeight = 39, height = 49;
        static constexpr double smallestPixels = 11, smallestShare = .8, rise = 42, riseUnits = 58, tipRise = 28, pointerInset = 12;
        static constexpr double opacity = .94, pointer = .55, pointerWidth = 1.2;
    };
    // The stage centre's place, as a fraction of the pane's width: the robots
    // tell their messages there, and the centre resource publishes the place
    // as its "x" attribute.
    static constexpr double centreX = .5;
    double lanePlace(const Delivery& delivery, double t) const
    {
        return delivery.from + (delivery.to - delivery.from) * Ease::inOut((t - delivery.moveStart) / std::max(DeliveryLane::smallestMove, delivery.moveSeconds));
    }
    void moveDelivery(Delivery& delivery, double to, double t, double secondsPerLength)
    {
        const double here = lanePlace(delivery, t);
        delivery.from = here; delivery.to = to; delivery.moveStart = t;
        delivery.moveSeconds = std::max(DeliveryLane::shortestMove, std::abs(to - here) * secondsPerLength);
    }
    // The robot holds its record until it has spoken for a moment.
    double handoverAt(const Delivery& delivery) const
    {
        return delivery.phase == Telling ? delivery.phaseStart + handoverAfter : delivery.handover;
    }
    // Returns whether the robot is telling its message now, with a margin for
    // repaints.
    bool telling(const Delivery& delivery, double t, double margin = 0) const
    {
        return delivery.phase == Telling && t - delivery.phaseStart > -margin && t - delivery.phaseStart < tellSeconds + margin;
    }
    Delivery* delivery(quint64 token)
    {
        for (auto& candidate : deliveries_) if (candidate.token == token) return &candidate;
        return nullptr;
    }
    // Robots that have not told their message yet line up left of the centre,
    // in the order of setting off. The first one goes straight to the centre
    // while the centre is free.
    void placeDeliveries(double t)
    {
        const bool free = des_ && des_->idle(QStringLiteral("centre"));
        int rank = 0;
        for (auto& delivery : deliveries_) {
            if (delivery.phase > Waiting) continue;
            const int slot = free ? rank - 1 : rank;
            using L = DeliveryLane;
            const double target = slot < 0 ? L::centre : std::max(L::nearestPlace, L::centre - L::queueSpacing * (slot + 1));
            // A robot still arriving heads for its new place; one that waits moves up.
            if (std::abs(target - delivery.to) > L::sameTarget) moveDelivery(delivery, target, t, L::queueSpeed);
            ++rank;
        }
    }
    // Jobs end where their motion or their time ends; the controller receives
    // the end as a completion event and decides what follows.
    void advanceDeliveries(double t)
    {
        if (!des_ || deliveries_.empty()) return;
        placeDeliveries(t);
        struct Done { QString job; quint64 token; bool left; };
        std::vector<Done> complete;
        // The controller gives the centre to the robot that reported arriving
        // first, so robots report in the order of setting off: a robot sent
        // later that reaches a nearer place in the queue first waits to report
        // until the robots ahead of it have reported.
        bool aheadArriving = false;
        for (auto& delivery : deliveries_) {
            if (delivery.phase == Arriving && (aheadArriving || t < delivery.moveStart + delivery.moveSeconds)) aheadArriving = true;
            else if (delivery.phase == Arriving) {
                delivery.phase = Waiting; delivery.phaseStart = t;
                complete.push_back({deliveryJob("arrive", delivery.kind), delivery.token, false});
            } else if (delivery.phase == Telling && t - delivery.phaseStart >= tellSeconds) {
                delivery.handover = delivery.phaseStart + handoverAfter; delivery.phase = Told;
                complete.push_back({deliveryJob("tell", delivery.kind), delivery.token, false});
            } else if (delivery.phase == Leaving && t >= delivery.moveStart + delivery.moveSeconds) {
                complete.push_back({deliveryJob("leave", delivery.kind), delivery.token, true});
            }
        }
        for (const auto& [job, token, left] : complete) {
            if (left) {
                // Off stage: the robot is back with the fleet once its rule releases it.
                const auto gone = std::find_if(deliveries_.begin(), deliveries_.end(), [&](const Delivery& d) { return d.token == token; });
                if (gone != deliveries_.end()) { backSince_[std::size_t(gone->kind)] = t; awaySince_[std::size_t(gone->kind)] = -1; deliveries_.erase(gone); }
            }
            des_->complete(job, token);
        }
    }
    // v_s: a robot sets off. The dispatcher chose it, or a command asked for
    // it.
    void deliveryArrives(int kind, const qtra::DesToken& part)
    {
        const double t = seconds();
        Delivery delivery; delivery.token = part.id; delivery.kind = kind; delivery.words = text(part.data, "text");
        delivery.holdsText = part.data.value(QStringLiteral("holdsText")).toBool();
        delivery.phaseStart = delivery.moveStart = t;
        deliveries_.push_back(delivery);
        if (!part.data.contains(QStringLiteral("named"))) lastCarrier_ = kind;
        awaySince_[std::size_t(kind)] = t;
        lastDeliveryKind_ = kind; lastDeliveryText_ = delivery.words; lastDeliveryStart_ = t;
        placeDeliveries(t);
        const Run run = takeRun(part);
        if (run.reply) run.reply(true, robotName(kind) + text(part.data, "said", QStringLiteral(" je krenuo.")));
    }
    // v_s: the stage centre is this robot's; it moves in and its bubble opens.
    void deliveryTells(const qtra::DesToken& part)
    {
        auto* found = delivery(part.id);
        if (!found) return;
        const double t = seconds();
        using L = DeliveryLane;
        const double distance = std::abs(L::centre - lanePlace(*found, t));
        moveDelivery(*found, L::centre, t, L::tellSpeed);
        found->phase = Telling; found->phaseStart = distance > L::atCentre ? t + found->moveSeconds - L::tellLead : t;
        placeDeliveries(t);
    }
    // v_s: the message is told and the centre released; the robot leaves.
    void deliveryLeaves(const qtra::DesToken& part)
    {
        auto* found = delivery(part.id);
        if (!found) return;
        const double t = seconds();
        found->phase = Leaving; found->phaseStart = t;
        found->from = lanePlace(*found, t); found->to = DeliveryLane::offRight; found->moveStart = t; found->moveSeconds = DeliveryLane::leaveSeconds;
        placeDeliveries(t);
    }
    // The dispatching rule for deliveries that do not ask for a robot: the
    // part's preferred robot when it is free, and otherwise the next free
    // robot in turn.
    int chooseCarrier(const qtra::DesToken& part, const std::vector<qtra::DesChoice>& choices) const
    {
        // A candidate is identified by its needed robot, whatever the name of
        // its rule.
        const auto candidate = [&](int kind) {
            for (std::size_t i = 0; i < choices.size(); ++i)
                if (choices[i].needs.contains(robotResource(kind))) return int(i);
            return -1;
        };
        const auto preferred = part.data.value(QStringLiteral("prefer"));
        if (preferred.isDouble()) if (const int pick = candidate(preferred.toInt()); pick >= 0) return pick;
        for (int step = 1; step <= fleetSize; ++step)
            if (const int pick = candidate((lastCarrier_ + step) % fleetSize); pick >= 0) return pick;
        return -1;
    }
    // Returns 1 while a fleet robot is on its mark and 0 while it is out on a
    // delivery, with a short fade as it goes and as it returns.
    double fleetPresence(int kind, double t) const
    {
        const double away = awaySince_[std::size_t(kind)];
        using scene::Fade;
        return away >= 0 ? 1 - Ease::inOut((t - away) / Fade::seconds) : Ease::inOut((t - backSince_[std::size_t(kind)]) / Fade::seconds);
    }
    // Announces a record or a message for automatic delivery, by the robot
    // picked by the dispatcher. A newer announcement replaces one that is
    // still waiting.
    void announce(const QString& words)
    {
        if (!des_) return;
        lastAnnounced_ = seconds();
        des_->post(QStringLiteral("news"), {{QStringLiteral("text"), words}});
    }
    // A delivery asked for by a command. The run answers when the robot sets
    // off; until then its console row shows the missing elements.
    void askDelivery(const party::DesCommand& command, QJsonObject data, const party::CommandCall& call, party::CommandReply reply)
    {
        const qint64 run = keepRun({call, reply, {}});
        data.insert(QStringLiteral("run"), run); data.insert(QStringLiteral("holdsText"), true);
        const auto offer = command.post(des_, call, data);
        if (offer.accepted) return;
        runs_.remove(run);
        reply(false, QStringLiteral("Dostava nije krenula: ") + party::DesCommand::refusal(offer) + QLatin1Char('.'));
    }
    FleetPose deliveryPose(double w, double h, double u, const Delivery& delivery, double t, const party::Formation& formation) const
    {
        using L = DeliveryLane;
        FleetPose pose;
        const bool flies = robotFlies(delivery.kind);
        const double top = contentTop(u), bottom = graphicsBottom(w, h, u);
        pose.scale = std::min({deliveryScale(delivery.kind, u),
                               std::max(smallestDelivery, (bottom - top - L::slack) / (flies ? L::flyerHeight : L::walkerHeight)), delivery.fit.scale});
        const double offscreen = L::offstage * pose.scale, place = lanePlace(delivery, t);
        const double x = place <= L::centre ? -offscreen + place * (w * centreX + offscreen)
                                            : w * centreX + (place - L::centre) * (w * (1 - centreX) + offscreen);
        const double hop = flies ? std::sin(std::clamp(place, L::offLeft, L::centre) * pi) * L::hop * u : 0;
        const double standing = RobotDrawing::groundClearance * pose.scale;
        pose.facing = 1; pose.carrying = t < handoverAt(delivery); pose.flying = flies;
        if (formation.laneY >= 0) {
            pose.floor = QPointF(x, formation.laneY);
            pose.at = QPointF(x, formation.laneY - (flies ? formation.laneAltitude + hop : standing));
        } else {
            const double minY = top + L::belowHeader * pose.scale, maxY = std::max(minY, bottom - (flies ? L::flyerBelow : L::walkerBelow) * pose.scale - L::slack);
            pose.at = QPointF(x, std::clamp(h * (flies ? L::flyerRow : L::walkerRow) - hop, minY, maxY));
            pose.floor = QPointF(x, flies ? h * L::flyerFloor : pose.at.y() + standing);
        }
        pose.depth = scene::groundDepth(pose.floor.y() / h);
        return pose;
    }
    // The delivery robot is as large as the room left by the act's text on its
    // lane: its bubble, its body and its carried record fit in the stretch of
    // the frame's height below the header that is free of the text where the
    // robot is. A robot that fits keeps its size. The size follows its target
    // by the motion rule (scene::motion), and changes at once when text
    // appears already shown.
    void fitDelivery(scene::Frame& frame, double w, double h, double u, Delivery& delivery,
                     const party::Formation& formation, double now)
    {
        auto& fit = delivery.fit;
        const double held = fit.scale;
        fit.scale = std::numeric_limits<double>::infinity();
        const auto natural = deliveryPose(w, h, u, delivery, now, formation);
        fit.scale = held;
        const QRectF drawn = frame.measure([&](QPainter& p) {
            robot(p, delivery.kind, natural.at, natural.scale, now, natural.at.x(), 1, 0, true);
        });
        // The bubble rises bubbleRise above the robot's reference point, and
        // the drawing reaches `below` robot units under it.
        const double below = (drawn.bottom() - natural.at.y()) / natural.scale, gap = keepClearGap;
        const double bubbleHeight = bubbleAt(w, h, u, delivery, now, natural).box.height();
        const auto extent = [&](double scale) {
            FleetPose pose = natural; pose.scale = scale;
            return bubbleRise(pose, bubbleHeight, u) + below * scale;
        };
        const double coverTop = natural.at.y() - bubbleRise(natural, bubbleHeight, u), coverBottom = drawn.bottom();
        std::vector<std::pair<double, double>> stretches{{contentTop(u), h}};
        const auto texts = keepClearBoxes();
        for (const auto& box : texts) {
            std::vector<std::pair<double, double>> left;
            for (const auto& [from, to] : stretches) {
                const double a = box.top() - gap, b = box.bottom() + gap;
                if (a > from) left.push_back({from, std::min(to, a)});
                if (b < to) left.push_back({std::max(from, b), to});
            }
            stretches = left;
        }
        double target = natural.scale;
        if (!texts.empty() && !stretches.empty()) {
            const double centre = (coverTop + coverBottom) / 2;
            const auto distance = [&](const std::pair<double, double>& s) {
                return centre < s.first ? s.first - centre : centre > s.second ? centre - s.second : 0.0;
            };
            const auto stretch = *std::min_element(stretches.begin(), stretches.end(),
                [&](const auto& a, const auto& b) { return distance(a) < distance(b); });
            const double room = stretch.second - stretch.first - 2 * gap;
            if (coverBottom - coverTop > room) {
                // The largest scale whose bubble, body and record fit the room.
                double fits = smallestDelivery, fails = natural.scale;
                for (int step = 0; step < DeliveryLane::fitSteps; ++step) {
                    const double middle = (fits + fails) / 2;
                    (extent(middle) <= room ? fits : fails) = middle;
                }
                target = fits;
            }
        }
        bool appeared = false;
        for (const auto& region : keepClear_)
            if (keptClear(region) && region.shown && !fit.texts.contains(region.name)) appeared = true;
        fit.scale = appeared ? scene::motion::place(fit.size, target, now) : scene::motion::follow(fit.size, target, now);
        fit.texts.clear();
        for (const auto& region : keepClear_) if (keptClear(region)) fit.texts << region.name;
    }
    // A pose moved by `shift`. A walker walks there, so its floor point and
    // depth move with it; a flyer climbs or sinks above the same floor point.
    FleetPose moved(FleetPose pose, QPointF shift, double h) const
    {
        pose.at += shift;
        if (pose.flying) pose.floor.rx() += shift.x(); else pose.floor += shift;
        pose.depth = scene::groundDepth(pose.floor.y() / h);
        return pose;
    }
    // clearRules lists the kinds of published region to be kept clear by the
    // stage's visiting performers and their name tags: the act's text. Shown
    // text is not covered: a performer starts to leave a text region
    // `approach` pixels before reaching it, so it is gone before the text
    // shows, and moves off it at once when the drift lags behind; the delivery
    // robot is drawn smaller to fit between such regions. A performer passes
    // every other kind of region (the act's performers, props and scenery) in
    // front or behind by depth (OverlapSides), as EagleRed circles the disco
    // ball and as a walker passes a dancer's raised prop.
    static constexpr const char* clearRules[] = {"text"};
    static bool keptClear(const party::KeepClear& region)
    {
        for (const auto* kind : clearRules) if (region.kind == QLatin1String(kind)) return true;
        return false;
    }
    // Returns the kinds of region kept clear by a performer and a tag, as
    // reported in keepClear.avoids and keepClear.tagAvoids.
    static QJsonArray avoidedKinds()
    {
        QJsonArray kinds;
        for (const auto* kind : clearRules) kinds.append(QString::fromLatin1(kind));
        return kinds;
    }
    // Returns the act's keep-clear regions, all of them or only the ones shown
    // now.
    std::vector<QRectF> keepClearBoxes(bool shownOnly = false) const
    {
        std::vector<QRectF> boxes;
        for (const auto& region : keepClear_)
            if (keptClear(region) && (!shownOnly || region.shown)) boxes.push_back(region.box);
        return boxes;
    }
    // Returns the regions shown now: the act's text. A performer that would
    // cover one is moved off it at once; this is the only instant move allowed
    // by the motion rule (scene::motion).
    std::vector<QRectF> shownTextBoxes() const { return keepClearBoxes(true); }
    // Returns how far a performer moves out of the act's keep-clear regions in
    // this frame. `cover(shift)` returns the area covered by the performer
    // when moved by `shift`: its measured drawing, and for the delivery robot
    // also its speech bubble. A performer starts to leave the act's text
    // `approach` pixels before reaching it. The regions repel it through a
    // potential field (party::clearPush) and a weak spring (keepClearSpring)
    // draws it back toward its mark, so it drifts around a moving region and
    // does not flip between ways out; the drift follows the motion rule
    // (scene::motion). The drift does not take a performer off the stage, and
    // it does not hold one on it either: a performer whose own path leaves the
    // stage, as EagleRed's does in the conga and a delivery robot's does as it
    // arrives and leaves, follows that path off and back. Shown text is not
    // covered: when the drift has not got far enough, or text appears already
    // shown, as when the act changes, the performer moves off it at once
    // (party::clearOffset).
    QPointF clearShift(const QString& key, const std::function<QRectF(QPointF)>& cover, double approach, const QRectF& limit,
                       double now, QPointF prefer = {}) const
    {
        constexpr double gap = keepClearGap, kept = keepClearKept;
        auto& state = clearings_[key];
        const auto early = keepClearBoxes(), text = keepClearBoxes(true);
        const QPointF from = state.motion.placed() ? state.offset : QPointF();
        const QPointF side = prefer.isNull() ? from : prefer;
        // The spring draws the performer back toward its mark for the duration
        // of this step, the same distance a second at any frame rate, and the
        // field then moves that place out of the regions within its reach. So
        // where a region holds the performer off its mark, the performer rests
        // at the field's edge, outside the gap, however far the spring drew it
        // in this step.
        const QPointF pulled = from + scene::motion::springBack(from, keepClearSpring, keepClearDrift,
                                                                scene::motion::stepSeconds(state.motion, now));
        QPointF target = pulled + party::clearPush(cover(pulled), early, gap, approach, side);
        // The stage, widened to include the place given to the performer by
        // its own path.
        const QRectF drawn = cover(target), allowed = limit.united(cover(QPointF()));
        target += QPointF(std::max(allowed.left() - drawn.left(), std::min(0.0, allowed.right() - drawn.right())),
                          std::max(allowed.top() - drawn.top(), std::min(0.0, allowed.bottom() - drawn.bottom())));
        state.offset = scene::motion::follow(state.motion, target, now, width());
        if (!party::keepsClear(cover(state.offset), text, kept))
            state.offset = scene::motion::place(
                state.motion, state.offset + party::clearOffset(cover(state.offset), text, gap, limit, state.offset), now);
        return state.offset;
    }
    // The speech bubble and its pointer to the delivery robot, in screen space.
    struct Bubble { QRectF box; QPointF anchor, tip; };
    // A robot message keeps its words for the whole bubble; an automatic
    // delivery turns to the chorus call when the record is handed over.
    QString bubbleWords(const Delivery& delivery, double t) const
    {
        return t < handoverAt(delivery) || delivery.holdsText ? delivery.words : QStringLiteral("Na tri!  Jedan, dva... refren.");
    }
    // Returns the bubble at the delivery robot's place in this frame: on its
    // lane, moved out of the act's text as the scene placed it. When the
    // bubble would still cover shown text, the text pushes the bubble off at
    // once (shownTextBoxes).
    Bubble deliveryBubble(double w, double h, double u, const Delivery& delivery, double t) const
    {
        const auto raw = deliveryPose(w, h, u, delivery, t, formations_ ? formations_->current() : party::Formation{});
        const auto clearing = clearings_.find(QStringLiteral("fleet-delivery-") + robotName(delivery.kind));
        Bubble bubble = bubbleAt(w, h, u, delivery, t, clearing == clearings_.end() ? raw : moved(raw, clearing->second.offset, h));
        const auto shown = shownTextBoxes();
        if (!party::keepsClear(bubble.box, shown, keepClearKept)) {
            const QPointF away = party::clearOffset(bubble.box, shown, keepClearGap, QRectF(0, 0, w, h));
            bubble.box.translate(QPointF(0, std::round(away.y()))); bubble.anchor.ry() += std::round(away.y());
        }
        return bubble;
    }
    // How far the bubble's top lies above the delivery robot's reference point,
    // before the bubble is held below the header (contentTop).
    double bubbleRise(const FleetPose& pose, double height, double u) const
    {
        using B = DeliveryBubble;
        return B::rise * pose.scale + B::riseUnits * u + (height - B::height * u);
    }
    Bubble bubbleAt(double w, double h, double u, const Delivery& delivery, double t, const FleetPose& pose) const
    {
        // The bubble widens and wraps up to three lines for a robot message.
        using B = DeliveryBubble;
        const double width = (delivery.holdsText ? B::messageWidth : B::callWidth) * u;
        const QFont font = uiFont(u, UiMetrics::secondary, true);
        const double line = QFontMetricsF(font).lineSpacing();
        const auto words = text_fit::fit(bubbleWords(delivery, t), font, QRectF(0, 0, width - B::textSpare * u, B::textHeight * u + (B::lines - 1) * line),
                                           Qt::AlignCenter, B::lines, std::max(B::smallestPixels, font.pixelSize() * B::smallestShare));
        const double height = B::height * u + (words.lines - 1) * QFontMetricsF(words.font).lineSpacing();
        // Screen UI that moves does so on whole pixels: the raster engine puts
        // text on whole pixels, so a box moving by fractions would slide under
        // its own words.
        const QRectF box(std::round(w * centreX - width / 2), std::round(std::max(contentTop(u), pose.at.y() - bubbleRise(pose, height, u))),
                         std::round(width), std::round(height));
        return {box, QPointF(std::clamp(pose.at.x(), box.left() + B::pointerInset, box.right() - B::pointerInset), box.bottom()),
                QPointF(pose.at.x(), pose.at.y() - B::tipRise * pose.scale)};
    }
    // The bubble is open while its robot holds the stage centre. The centre is
    // shared with the photographs, and the controller gives it to one of them
    // at a time, so the bubble and a photograph are not on screen together.
    // The bubble fades in as the robot starts telling and out before it stops,
    // at the scene's pace (scene::Fade).
    void drawDeliveryBubble(QPainter& p, double w, double h, double u, QColor orange, const Delivery& delivery, double t)
    {
        using scene::Fade;
        const double told = t - delivery.phaseStart;
        const auto bubble = deliveryBubble(w, h, u, delivery, t);
        p.save(); p.setOpacity(std::min(Ease::inOut(told / Fade::seconds), Ease::inOut((tellSeconds - told) / Fade::seconds)));
        using B = DeliveryBubble;
        drawPanel(p, QStringLiteral("stage.bubble"), bubble.box, orange, B::opacity);
        line(p, bubble.anchor, bubble.tip, alpha(orange, B::pointer), B::pointerWidth);
        p.setPen(StageInk::bubble());
        drawFitted(p, QStringLiteral("bubble"), bubbleWords(delivery, t), uiFont(u, UiMetrics::secondary, true),
                   bubble.box.adjusted(B::padX * u, B::padY * u, -B::padX * u, -B::padY * u), Qt::AlignCenter, B::lines);
        p.restore();
    }
    // The party service controlled by the stage as the native operator: only a
    // loopback service, with the admin token in the file beside the state
    // file. A token is at most longestToken bytes on one line. A call
    // identifies the operator, does not follow redirects and is abandoned
    // after its timeout: a playback change or a command after controlMs, a
    // karaoke report or a state read after reportMs, and a lyrics read after
    // lyricsMs.
    struct AdminService {
        static constexpr qsizetype longestToken = 4096;
        static constexpr int controlMs = 12000, reportMs = 8000, lyricsMs = 15000;
    };
    QString adminTokenFile() const { return adminTokenFile_; }
    bool serviceIsLocal() const
    {
        const QUrl base(requestUrl());
        return (base.scheme() == QStringLiteral("http") || base.scheme() == QStringLiteral("https"))
            && (base.host() == QStringLiteral("127.0.0.1") || base.host() == QStringLiteral("localhost") || base.host() == QStringLiteral("::1"));
    }
    // Returns the admin token, or an empty token when its file is missing,
    // empty, too long or more than one line.
    QByteArray adminToken() const
    {
        QFile file(adminTokenFile());
        if (!file.open(QIODevice::ReadOnly)) return {};
        const QByteArray token = file.read(AdminService::longestToken + 1).trimmed();
        return token.size() > AdminService::longestToken || token.contains('\n') || token.contains('\r') ? QByteArray() : token;
    }
    // A request to the service with the admin token; `json` when it posts a
    // JSON body.
    static QNetworkRequest adminRequest(const QUrl& url, const QByteArray& token, int timeoutMs, bool json = true)
    {
        QNetworkRequest request(url);
        request.setRawHeader("Authorization", "Bearer " + token);
        if (json) request.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
        request.setRawHeader("X-DJ-Operator", "qtra-native");
        request.setTransferTimeout(timeoutMs); request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
        return request;
    }
    // An authenticated call to the local party service as the native operator.
    // Only a loopback service with a readable admin token qualifies. The
    // callback gets the reply object and, when the request itself failed, an error.
    void adminPost(const QString& action, const QJsonObject& body, std::function<void(QJsonObject, QString)> done)
    {
        const QByteArray token = serviceIsLocal() ? adminToken() : QByteArray();
        if (token.isEmpty()) { done({}, QStringLiteral("naredba treba privatnu lokalnu DJ vezu")); return; }
        const QNetworkRequest request = adminRequest(QUrl(requestUrl()).resolved(QUrl(QStringLiteral("/api/admin/") + action)), token, AdminService::controlMs);
        auto* reply = controlNetwork_.post(request, QJsonDocument(body).toJson(QJsonDocument::Compact));
        connect(reply, &QNetworkReply::finished, this, [reply, done = std::move(done)] {
            const QJsonObject object = QJsonDocument::fromJson(replyBody(reply)).object();
            const QString error = reply->error() == QNetworkReply::NoError ? QString() : text(object, "error", reply->errorString());
            done(object, error); reply->deleteLater();
        });
    }
    // Speaks over the playing song through the service's mixer. The voice is a
    // resource that is in service only while speech is switched on, so a line
    // asked for while speech is off is not sent to the mixer at all: the words
    // go on screen as a caption, and the run shows the missing resource in its
    // console row.
    void speakLine(const QString& words, party::CommandReply reply, const party::CommandCall* call = nullptr)
    {
        const party::CommandCall run = call ? *call : party::CommandCall{};
        const qint64 id = keepRun({run, reply, {}});
        // A refused line's run shows the voice's missing element; the line is
        // shown anyway.
        const auto offer = sayCommand_.post(des_, run, {{QStringLiteral("run"), id}, {QStringLiteral("text"), words}});
        if (offer.started) return;
        runs_.remove(id);
        const QString why = party::DesCommand::refusal(offer);
        adminPost(QStringLiteral("cue"), {{QStringLiteral("text"), words}}, [reply, why](QJsonObject, QString error) {
            if (!error.isEmpty()) { reply(false, QStringLiteral("Nije izgovoreno: ") + error); return; }
            reply(true, QStringLiteral("Tekst je na ekranu, bez izgovora: ") + why + QLatin1Char('.'));
        });
    }
    // v_s: the speech job. The service shows the words as a caption and
    // speaks them when a fresh playing occurrence allows it.
    void speak(const qtra::DesToken& part)
    {
        const Run run = takeRun(part);
        adminPost(QStringLiteral("speak"), {{QStringLiteral("requestId"), QStringLiteral("magic-") + QUuid::createUuid().toString(QUuid::WithoutBraces)},
                                            {QStringLiteral("text"), text(part.data, "text")}, {QStringLiteral("caption"), true}},
            [this, run, token = part.id](QJsonObject data, QString error) {
                if (des_) des_->complete(QStringLiteral("speaking"), token);
                if (!run.reply) return;
                if (!error.isEmpty()) { run.reply(false, QStringLiteral("Nije izgovoreno: ") + error); return; }
                if (data.value(QStringLiteral("queued")).toBool()) { run.reply(true, QStringLiteral("Izgovaram, a tekst je i na ekranu.")); return; }
                run.call.say(voiceLabel(), party::Output::Missing);
                run.reply(true, QStringLiteral("Tekst je na ekranu, bez izgovora: ") + text(data, "error", voiceLabel() + QStringLiteral(" nije dostupan.")));
            });
    }
    // Sends a caption through the party service; the service decides its
    // duration (booth::captionSeconds), at least askedSeconds when that is
    // above 0.
    void caption(const QString& words, double askedSeconds, party::CommandReply reply)
    {
        QJsonObject cue{{QStringLiteral("text"), words}};
        if (askedSeconds > 0) cue.insert(QStringLiteral("seconds"), askedSeconds);
        adminPost(QStringLiteral("cue"), cue,
            [reply](QJsonObject, QString error) {
                reply(error.isEmpty(), error.isEmpty() ? QStringLiteral("Natpis je na ekranu.") : QStringLiteral("Natpis nije prikazan: ") + error);
            });
    }
    void scene(const QJsonObject& change, const QString& done, party::CommandReply reply)
    {
        adminPost(QStringLiteral("scene"), change, [reply, done](QJsonObject, QString error) {
            reply(error.isEmpty(), error.isEmpty() ? done : QStringLiteral("Prizor nije promijenjen: ") + error);
        });
    }
    // v_s: the countdown has the dial. Each second is a console line under its
    // run; at zero the job is complete, and the input posted at zero lets the
    // finale's rule fire.
    void countdownStarts(const qtra::DesToken& part)
    {
        const Run run = takeRun(part);
        const int secondsLeft = part.data.value(QStringLiteral("seconds")).toInt(Countdown::defaultSeconds);
        countdownStart_ = seconds(); countdownSeconds_ = secondsLeft; countdownFinale_ = text(part.data, "finale");
        countdownToken_ = part.id; countdownCall_ = run.call;
        for (int left = secondsLeft - 1; left >= 1; --left)
            QTimer::singleShot((secondsLeft - left) * msPerSecond, this, [this, call = run.call, left, token = part.id] {
                if (token == countdownToken_) call.say(QString::number(left), party::Output::Progress);
            });
        QTimer::singleShot(secondsLeft * msPerSecond, this, [this, token = part.id] {
            if (token != countdownToken_ || !des_) return;
            countdownToken_ = 0;
            des_->complete(QStringLiteral("counting"), token, {}, QStringLiteral("zero"));
        });
        if (run.reply) run.reply(true, QStringLiteral("Odbrojavam od %1.").arg(secondsLeft));
    }
    // Another countdown wants the dial: this one is cut short, without a finale.
    void countdownGivesWay(const qtra::DesToken& part)
    {
        if (part.id != countdownToken_ || !des_) return;
        countdownToken_ = 0;
        countdownCall_.say(QStringLiteral("prekinuto novim odbrojavanjem"), party::Output::Warning);
        des_->complete(QStringLiteral("counting"), part.id, {}, QStringLiteral("cut"));
    }
    // v_s: the finale word. The same rule feeds the confetti's input, so the
    // cannons fire with it when the dance module is loaded.
    void finaleStarts(const qtra::DesToken& part)
    {
        finaleToken_ = part.id;
        countdownCall_.say(countdownFinale_, party::Output::Progress);
        QTimer::singleShot(int(finaleSeconds * msPerSecond), this, [this, token = part.id] {
            if (token != finaleToken_) return;
            finaleToken_ = 0;
            if (des_) des_->complete(QStringLiteral("finale"), token);
        });
    }
    // The caption's job is complete; its rule frees the band.
    void endCaption()
    {
        const quint64 part = std::exchange(cueToken_, 0);
        if (!part) return;
        cue_ = {}; setProperty("captionId", QString()); setProperty("captionText", QString());
        invalidateLayer();
        if (des_) des_->complete(QStringLiteral("caption"), part);
    }
    // v_s: a caption has the band.
    void showCaption(const qtra::DesToken& part)
    {
        const double t = seconds();
        if (part.data.value(QStringLiteral("aside")).toBool()) {
            const auto& asides = partyAsides();
            const QString words = asides[aside_++ % asides.size()];
            using C = CaptionTime;
            cue_ = {QStringLiteral("aside-%1").arg(aside_), words, booth::captionSeconds(words), 0};
            nextAside_ = t + C::asideEvery + (aside_ % C::asideSteps) * C::asideStep;
        } else {
            const QString words = text(part.data, "text");
            cue_ = {text(part.data, "id"), words, booth::captionSeconds(words, number(part.data, "seconds", 0)), qint64(number(part.data, "createdAt", 0))};
        }
        cueStart_ = t; cueToken_ = part.id;
        setProperty("captionId", cue_.id); setProperty("captionText", cue_.text);
    }
    // A photograph from the service, whether its timer or /slika chose it, is
    // a cue for the stage centre. The controller shows it when the centre is
    // free and the scene is awake; until then it waits, and a newer cue
    // replaces it.
    void observePhoto()
    {
        if (!des_) return;
        const auto book = state_.value(QStringLiteral("bookMoment")).toObject();
        const qint64 expires = qint64(number(book, "expiresAt", 0));
        const bool wanted = !book_.isNull() && (expires <= 0 || QDateTime::currentMSecsSinceEpoch() < expires);
        const QString key = wanted ? text(book, "imagePath") + QLatin1Char('|') + QString::number(expires) : QString();
        if (key == photoKey_) return;
        photoKey_ = key;
        endPhoto();
        if (!wanted) return;
        photoExpires_ = expires;
        const auto offer = des_->post(photoCommand_.input(), {{QStringLiteral("key"), key}});
        photoWaiting_ = offer.started ? 0 : offer.token;
    }
    // The photograph's time is up, or its cue was withdrawn.
    void endPhoto()
    {
        if (const quint64 part = std::exchange(photoToken_, 0)) { invalidateLayer(); des_->complete(QStringLiteral("showing"), part); }
        else if (photoWaiting_) des_->withdraw(photoCommand_.input(), photoWaiting_);
        photoWaiting_ = 0;
    }
    // A command run's pending call and reply, kept until the job started for
    // the run by the controller picks them up.
    struct Run { party::CommandCall call; party::CommandReply reply; std::function<void(bool, const QString&)> done; };
    qint64 keepRun(Run run) { runs_.insert(++runIds_, std::move(run)); return runIds_; }
    Run takeRun(const qtra::DesToken& part) { return runs_.take(qint64(part.data.value(QStringLiteral("run")).toDouble())); }
    void reportSpotify()
    {
        if (!des_) return;
        const auto ready = playbackView(true);
        des_->setUp(QStringLiteral("spotify"), ready.enabled, ready.reason);
    }
    // The stage's part of the party's discrete-event model. Everything shown
    // or sent by the stage that needs something shared is a job here: it
    // starts when the controller's rule fires, and the stage reports when it
    // is over. The elements are declared in code, because each has code behind
    // it; the rules are text, and the overlay can replace any of them while
    // the stage runs.
    void registerDes()
    {
        if (!des_) return;
        using namespace Qt::StringLiterals;
        // The stage's callbacks build and delete widgets, and that must not
        // happen inside a widget's drawing, such as the cube's paint.
        des_->guard(this, party::drawingGuard(QStringLiteral("the stage's"), cube_));
        using qtra::DesInput;
        using qtra::DesToken;

        // The scene's state. While the scene is quiet, the stage does not act
        // of its own accord: the rules for a photograph, for the stage's own
        // aside and for the playlist's news read this condition, and a job
        // that started under it is asked to finish when the condition is
        // cleared.
        des_->addInput(this, {u"awake"_s, u"živa scena"_s, u"pozornica"_s, DesInput::Condition});
        reportScene();

        // Captions share the band at the bottom. A caption keeps the band for
        // its whole time; only an aside ends early, when the scene turns quiet.
        const QString captions = u"natpisi"_s;
        des_->addResource(this, {u"band"_s, u"traka natpisa"_s, captions, 1});
        des_->addInput(this, {u"cue"_s, u"najava"_s, captions, DesInput::Queue});
        des_->addInput(this, {u"aside"_s, u"dosjetka"_s, captions, DesInput::Now});
        des_->addJob(this, {u"caption"_s, u"natpis"_s, captions, [this](const DesToken& part) { showCaption(part); },
                            [this](const DesToken& part) { if (part.id == cueToken_) endCaption(); }, false});
        des_->addOutput(this, {u"captions"_s, u"pročitano"_s, captions, {}});

        // The fleet. A robot is held from the moment it sets off until it is
        // off stage again. A delivery comes from a command (/dostava,
        // /posveta), from a command that asks for its robot (/robot), or from
        // the playlist: a new song or a new request, and only the newest of
        // those waits.
        const QString fleet = u"flota"_s;
        // The facts needed by a view about an element, beyond those in the
        // model, are declared with the element: a tint, the kind of mark for a
        // fleet robot, and which resource is the stage centre on the floor.
        des_->addResource(this, {u"centre"_s, u"sredina pozornice"_s, fleet, 1, {{u"floor"_s, u"centre"_s}, {u"x"_s, centreX}}});
        deliveryCommand_.declare(des_, this, fleet, DesInput::Queue);
        des_->addInput(this, {u"news"_s, u"nova pjesma ili želja"_s, fleet, DesInput::Latest});
        des_->addOutput(this, {u"deliveries"_s, u"dostavljeno"_s, fleet, {}});
        for (int kind = 0; kind < fleetSize; ++kind) {
            const QString name = robotName(kind);
            des_->addResource(this, {robotResource(kind), name, fleet, 1, robotAttrs(kind)});
            robotCommand(kind).declare(des_, this, fleet, DesInput::Queue);
            des_->addJob(this, {deliveryJob("arrive", kind), name + u" dolazi"_s, fleet, [this, kind](const DesToken& part) { deliveryArrives(kind, part); }, {}});
            des_->addJob(this, {deliveryJob("tell", kind), name + u" javlja"_s, fleet, [this](const DesToken& part) { deliveryTells(part); }, {}});
            des_->addJob(this, {deliveryJob("leave", kind), name + u" odlazi"_s, fleet, [this](const DesToken& part) { deliveryLeaves(part); }, {}});
        }
        footprintKey_ = {};
        measureFootprints();
        // The robot for a delivery that does not ask for one: the part's
        // preferred robot when it is free, and otherwise the next free robot
        // in turn.
        const auto carrier = [this](const DesToken& part, const std::vector<qtra::DesChoice>& choices) { return chooseCarrier(part, choices); };
        des_->setPolicy(this, deliveryCommand_.input(), carrier);
        des_->setPolicy(this, u"news"_s, carrier);

        // A photograph keeps the stage centre for its time: a waiting robot
        // does not end it, the scene turning quiet does. Its cue comes from the
        // service's own rotation as well as from /slika, so the input keeps a
        // label of its own.
        const QString photos = u"fotografije"_s;
        des_->addInput(this, {photoCommand_.input(), u"fotografija iz knjige"_s, photos, DesInput::Latest});
        des_->addJob(this, {u"showing"_s, u"fotografija"_s, photos,
                            [this](const DesToken& part) { photoToken_ = part.id; photoWaiting_ = 0; invalidateLayer(); },
                            [this](const DesToken& part) { if (part.id == photoToken_) endPhoto(); }, false});
        des_->addOutput(this, {u"photos"_s, u"pokazano"_s, photos, {}});

        // The countdown has the dial to itself and gives way to a newer one;
        // the inputs zero and cut record how it ended.
        const QString counting = u"odbrojavanje"_s;
        des_->addResource(this, {u"dial"_s, u"brojčanik"_s, counting, 1});
        countdownCommand_.declare(des_, this, counting, DesInput::Queue);
        des_->addInput(this, {u"zero"_s, u"nula"_s, counting, DesInput::Queue});
        des_->addInput(this, {u"cut"_s, u"prekid"_s, counting, DesInput::Queue});
        des_->addJob(this, {u"counting"_s, u"odbrojavanje"_s, counting, [this](const DesToken& part) { countdownStarts(part); },
                            [this](const DesToken& part) { countdownGivesWay(part); }, true, {}, false, {u"zero"_s, u"cut"_s}});
        des_->addJob(this, {u"finale"_s, u"finale"_s, counting, [this](const DesToken& part) { finaleStarts(part); }, {}});
        des_->addOutput(this, {u"countdowns"_s, u"odbrojano"_s, counting, {}});

        // Spotify takes one transport command at a time, and does not take one
        // while its state is unconfirmed. A command that cannot start now is
        // refused.
        const QString transport = u"reprodukcija"_s;
        des_->addResource(this, {u"spotify"_s, u"Spotify"_s, transport, 1});
        des_->addOutput(this, {u"transport"_s, u"potvrđeno"_s, transport, {}});
        // Buttons supply an explicit intent. The Magic box's /pauza input
        // remains a toggle, but a gesture in progress does not post to it.
        des_->addInput(this, {u"pause.intent"_s, u"pauziraj"_s, transport, DesInput::Now});
        des_->addInput(this, {u"resume.intent"_s, u"nastavi"_s, transport, DesInput::Now});
        QSet<QString> declared;
        for (const auto& each : transports()) {
            if (!declared.contains(each.command.input())) each.command.declare(des_, this, transport, DesInput::Now);
            declared.insert(each.command.input());
            des_->addJob(this, {each.job, each.label, transport, [this, &each](const DesToken& part) { sendTransport(each, part); }, {}});
        }
        // The elements a transport command may start. The service decides
        // whether an external karaoke track is ready (state.externalKaraoke),
        // and while the service does not publish that field, every karaoke
        // condition is true. playing and paused come from its playback state,
        // and both are cleared while the state is unknown, when Spotify itself
        // is out of service.
        des_->addInput(this, {u"playing"_s, u"svira"_s, transport, DesInput::Condition});
        des_->addInput(this, {u"paused"_s, u"pauzirano"_s, transport, DesInput::Condition});
        des_->addInput(this, {u"karaoke.next"_s, u"karaoke sljedeće pjesme spreman"_s, transport, DesInput::Condition});
        des_->addInput(this, {u"karaoke.current"_s, u"karaoke ove pjesme spreman"_s, transport, DesInput::Condition});
        des_->addInput(this, {u"karaoke.previous"_s, u"karaoke prethodne pjesme spreman"_s, transport, DesInput::Condition});
        reportTransport();
        reportSpotify();

        // The voice is out of service until the service reports that speech is
        // on.
        const QString speech = voiceLabel();
        des_->addResource(this, {u"voice"_s, voiceLabel(), speech, 1});
        sayCommand_.declare(des_, this, speech, DesInput::Now);
        des_->addJob(this, {u"speaking"_s, u"izgovor"_s, speech, [this](const DesToken& part) { speak(part); }, {}});
        des_->addOutput(this, {u"speeches"_s, u"izgovoreno"_s, speech, {}});
        reportVoice();

        // The rules. A name on the left is a job that must be complete, a
        // resource that must be idle or an input that must be present; a name
        // on the right is a job to start, a resource to release, an output to
        // produce or an input to feed. A cue from the service comes before the
        // stage's own aside, a requested robot before one picked by the
        // dispatcher, and a photograph takes the centre before a waiting robot
        // does. The finale feeds the confetti's input, an input of the dance
        // module. The controller lists any problem with these rules among its
        // problems.
        des_->addRules(this, u"R = "_s + fleetNames().join(QLatin1Char(' ')) + uR"(
            caption.cue:    cue ⊗ band → caption [1]
            caption.aside:  aside ⊗ awake ⊗ band → caption
            caption.end:    caption → band, captions

            called.{R}:     call.{R} ⊗ robot.{R} → arrive.{R} [1]
            carry.{R}:      delivery ⊗ robot.{R} → arrive.{R}
            brings.{R}:     news ⊗ awake ⊗ robot.{R} → arrive.{R}
            tells.{R}:      arrive.{R} ⊗ centre → tell.{R}
            leaves.{R}:     tell.{R} → leave.{R}, centre
            home.{R}:       leave.{R} → robot.{R}, deliveries

            photo.begin:    photo ⊗ awake ⊗ centre → showing [1]
            photo.end:      showing → centre, photos

            count.begin:    countdown ⊗ dial → counting
            count.zero:     counting ⊗ zero → finale, confetti
            count.cut:      counting ⊗ cut → dial
            count.end:      finale → dial, countdowns

            pause.begin:    pause ⊗ spotify ⊗ playing → pausing
            pause.intent:   pause.intent ⊗ spotify ⊗ playing → pausing
            pause.end:      pausing → spotify, transport
            resume.begin:   pause ⊗ spotify ⊗ paused ⊗ karaoke.current → resuming
            resume.intent:  resume.intent ⊗ spotify ⊗ paused ⊗ karaoke.current → resuming
            resume.end:     resuming → spotify, transport
            next.begin:     next ⊗ spotify ⊗ karaoke.next → skipping
            next.end:       skipping → spotify, transport
            previous.begin: previous ⊗ spotify ⊗ karaoke.previous → returning
            previous.end:   returning → spotify, transport

            say.begin:      say ⊗ voice → speaking
            say.end:        speaking → voice, speeches
        )"_s, u"pozornica"_s);

        // The overlay's file is beside the commands' file, unless the request
        // gives another. The desk shows the outcome of each reading of the
        // file.
        des_->onRuleFile(this, [this](const qtra::DesEdit& edit) {
            const QString file = QFileInfo(ruleFile()).fileName();
            reportRuleEdit(file.isEmpty() ? ruleFileName() : file, edit);
        });
    }
    // Returns the facts needed by a view about a robot, beyond those in the
    // model: its tint, the kind of mark for it (MORUS only delivers and does
    // not have one), and its footprint, the fraction of the pane's width
    // covered by its drawing.
    QJsonObject robotAttrs(int kind) const
    {
        QJsonObject about{{QStringLiteral("tint"), robotTint(kind).name()}};
        if (robotHasMark(kind)) about.insert(QStringLiteral("mark"), robotFlies(kind) ? QStringLiteral("flyer") : QStringLiteral("walker"));
        if (footprints_[std::size_t(kind)] > 0) about.insert(QStringLiteral("footprint"), footprints_[std::size_t(kind)]);
        return about;
    }
    // Returns a robot's scale on its mark, and on the delivery lane before the
    // lane and the bubble limit it.
    double fleetScale(int kind, double u) const { return fleetRobot(kind).markScale * u * graphicsScale(); }
    double deliveryScale(int kind, double u) const { return fleetRobot(kind).deliveryScale * u * graphicsScale(); }
    // A robot's footprint is its size on the floor: the fraction of the pane's
    // width covered by its drawing at rest, on its mark at its mark's scale
    // (for MORUS, without a mark, at its delivery scale), facing the same way,
    // without a carried record, at one fixed moment of its animation. Its
    // walk, hops, turns and deliveries do not change it; the pane's size and
    // graphicsScale do. It is measured when one of those has changed while the
    // stage is shown, and not from every frame, and footprints.publications in
    // the status counts each published change. Footprints are published to
    // three decimals.
    static constexpr double footprintPrecision = 1000;
    void measureFootprints()
    {
        const double w = width(), h = height();
        // Measured once the stage is shown at its pane's size, not at the
        // sizes it passes through while it comes up.
        if (!des_ || !isVisible() || w <= 0 || h <= 0) return;
        const std::array<double, 3> key{w, h, graphicsScale()};
        if (key == footprintKey_) return;
        footprintKey_ = key;
        const double u = layoutUnit(w, h);
        for (int kind = 0; kind < fleetSize; ++kind) {
            const double scale = robotHasMark(kind) ? fleetScale(kind, u) : deliveryScale(kind, u);
            const QRectF drawn = scene::measureDrawing(size(), [&](QPainter& p) {
                robot(p, kind, QPointF(w / 2, h / 2), scale, 0, 0, 1, 0, false);
            });
            const double footprint = std::round(drawn.width() / w * footprintPrecision) / footprintPrecision;
            if (footprint == footprints_[std::size_t(kind)]) continue;
            footprints_[std::size_t(kind)] = footprint;
            des_->setAttrs(this, robotResource(kind), robotAttrs(kind));
            ++footprintPublications_;
        }
    }
    QJsonObject footprintStatus() const
    {
        QJsonObject values;
        for (int kind = 0; kind < fleetSize; ++kind) values.insert(robotName(kind), footprints_[std::size_t(kind)]);
        return {{QStringLiteral("values"), values}, {QStringLiteral("publications"), qint64(footprintPublications_)}};
    }
    // The scene's condition, the voice and Spotify as seen by the controller,
    // from the service's state.
    void reportScene() { if (des_) des_->setLevel(QStringLiteral("awake"), sceneMode() != QStringLiteral("quiet")); }
    // Returns the stage's panels over the set as drawn by its last paint:
    // every panel that went through drawPanel or recordPanel (the cards, the
    // karaoke card, the caption, the bubble, the book, the QR code and the
    // queue preview), and the widgets shown over the set while they are
    // visible.
    std::vector<party::KeepClear> panelRegions() const
    {
        std::vector<party::KeepClear> regions(layerPanels_);
        regions.insert(regions.end(), animatedPanels_.begin(), animatedPanels_.end());
        for (const auto& widget : overSet_)
            if (widget && widget->isVisible()) regions.push_back({widget->objectName(), QRectF(widget->geometry()), true, QStringLiteral("panel")});
        return regions;
    }
    void reportTransport()
    {
        if (!des_) return;
        const auto paused = state_.value(QStringLiteral("playbackState")).toObject().value(QStringLiteral("paused"));
        des_->setLevel(QStringLiteral("playing"), paused.isBool() && !paused.toBool());
        des_->setLevel(QStringLiteral("paused"), paused.isBool() && paused.toBool());
        const auto gate = state_.value(QStringLiteral("externalKaraoke"));
        for (const char* which : {"next", "current", "previous"}) {
            const auto entry = gate.toObject().value(QLatin1String(which)).toObject();
            des_->setLevel(QStringLiteral("karaoke.") + QLatin1String(which),
                           !gate.isObject() || entry.value(QStringLiteral("ready")).toBool(true));
        }
    }
    // The stage tells the service whether its karaoke panel shows a prepared
    // timing file, and the file's recording: at once when that changes, and
    // every 10 s while it shows one, because the service treats a report as
    // valid for 30 s. The report describes the stage's own state, so it runs
    // on a plain timer and is not a job; it does not hold Spotify.
    QString shownKaraokeTrack() const
    {
        const auto sheet = state_.value(QStringLiteral("karaoke")).toObject();
        if (!lyricsMode_ || !sheet.value(QStringLiteral("enabled")).toBool() || text(sheet, "source") != QStringLiteral("spotify")
            || sheet.value(QStringLiteral("lines")).toArray().isEmpty()) return {};
        return text(sheet, "trackUri");
    }
    void reportKaraoke(bool repeat = false)
    {
        const QString track = shownKaraokeTrack();
        const bool changed = track != karaokeReported_;
        if (!changed && (!repeat || track.isEmpty())) return;
        karaokeReported_ = track;
        if (track.isEmpty()) karaokeReport_.stop(); else if (!karaokeReport_.isActive()) karaokeReport_.start();
        const QByteArray token = adminToken();
        QJsonObject body{{QStringLiteral("command"), QStringLiteral("stage")}, {QStringLiteral("active"), !track.isEmpty()}};
        if (!track.isEmpty()) body.insert(QStringLiteral("trackUri"), track);
        karaokeReportStatus_ = {{QStringLiteral("sentAt"), double(QDateTime::currentMSecsSinceEpoch())},
                                {QStringLiteral("active"), !track.isEmpty()}, {QStringLiteral("trackUri"), track},
                                {QStringLiteral("answer"), QStringLiteral("waiting")}};
        if (token.isEmpty()) { karaokeReportStatus_.insert(QStringLiteral("answer"), QStringLiteral("no admin token")); return; }
        const QNetworkRequest request = adminRequest(QUrl(requestUrl()).resolved(QUrl(QStringLiteral("/api/admin/karaoke"))), token, AdminService::reportMs);
        auto* reply = controlNetwork_.post(request, QJsonDocument(body).toJson(QJsonDocument::Compact));
        const double sent = number(karaokeReportStatus_, "sentAt", 0);
        connect(reply, &QNetworkReply::finished, this, [this, reply, sent] {
            reply->deleteLater();
            if (number(karaokeReportStatus_, "sentAt", 0) != sent) return;
            const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            karaokeReportStatus_.insert(QStringLiteral("answer"), reply->error() == QNetworkReply::NoError
                ? QStringLiteral("accepted") : QStringLiteral("HTTP %1: %2").arg(status).arg(reply->errorString()));
        });
    }
    void reportVoice()
    {
        if (!des_) return;
        const auto speech = state_.value(QStringLiteral("speech")).toObject();
        const bool available = speech.value(QStringLiteral("available")).toBool();
        des_->setUp(QStringLiteral("voice"), available && speech.value(QStringLiteral("enabled")).toBool(),
                    voiceLabel() + (available ? QStringLiteral(" je isključen.") : QStringLiteral(" nije dostupan.")));
    }
    static QString voiceLabel() { return QStringLiteral("govor"); }
    // Returns whether a line asked for now would be spoken, as the controller
    // answers for /reci's input: the voice is in service and free.
    bool voiceTakesLine() { return des_ && !party::DesCommand::blocks(des_->lack(sayCommand_.input())); }
    // The overlay's file name when the request does not give one.
    static QString ruleFileName() { return QStringLiteral("des-rules.json"); }
    // The Magic box commands whose runs post events to the controller, each
    // with its input. registerDes() declares the inputs and registerCommands()
    // the commands, both from these bindings.
    const party::DesCommand deliveryCommand_{QStringLiteral("dostava"), QStringLiteral("delivery")};
    const party::DesCommand countdownCommand_{QStringLiteral("odbrojavanje"), QStringLiteral("countdown")};
    const party::DesCommand sayCommand_{QStringLiteral("reci"), QStringLiteral("say")};
    // /slika asks the service for a photograph, and the photograph comes back
    // as a cue on this input, like the photographs chosen by the service's own
    // rotation.
    const party::DesCommand photoCommand_{QStringLiteral("slika"), QStringLiteral("photo")};
    // /robot with one input per robot.
    static party::DesCommand robotCommand(int kind)
    {
        return {QStringLiteral("robot"), QStringLiteral("call.") + robotName(kind), robotName(kind)};
    }
    // Returns the file of the engine's overlay: the request's rulesFile, or
    // des-rules.json beside the commands file. Empty while neither is known.
    QString ruleFile() const
    {
        if (!rulesFile_.isEmpty()) return rulesFile_;
        return commandsFile_.isEmpty() ? QString() : QFileInfo(commandsFile_).dir().filePath(ruleFileName());
    }
    void setRulesFile(const QString& file) { rulesFile_ = file; useRuleFile(); }
    void useRuleFile()
    {
        if (const QString path = ruleFile(); des_ && !path.isEmpty()) des_->useRuleFile(path);
    }
    void reportRuleEdit(const QString& source, const qtra::DesEdit& edit)
    {
        QStringList notes, errors;
        for (const auto& problem : edit.notes) notes << croatian(problem);
        for (const auto& problem : edit.errors) errors << croatian(problem);
        const QString said = edit.applied
            ? (notes.isEmpty() ? QStringLiteral("Pravila iz %1 su na snazi.").arg(source)
                               : QStringLiteral("Pravila iz %1 su na snazi; ").arg(source) + notes.join(QStringLiteral("; ")))
            : QStringLiteral("Pravila iz %1 nisu primijenjena: ").arg(source) + errors.join(QStringLiteral("; "));
        if (desk_) desk_->showNotice(said);
    }
    // Returns a problem of the controller as the desk and the console show it.
    // The engine gives a code and the names involved (qtra::DesProblem).
    static QString croatian(const qtra::DesProblem& problem)
    {
        const QStringList& n = problem.names;
        const auto name = [&](int i) { return i < n.size() ? n.at(i) : QString(); };
        const auto from = [&](int i) { return n.mid(i).join(QStringLiteral(", ")); };
        const auto circuit = [&] { return n.mid(1).join(QStringLiteral(" → ")); };
        const QString& code = problem.code;
        if (code == QLatin1String("notRuleOrSet")) return QStringLiteral("„%1” nije ni pravilo ni skup").arg(name(0));
        if (code == QLatin1String("badRuleName")) return QStringLiteral("„%1” nije ime pravila").arg(name(0));
        if (code == QLatin1String("badElementName")) return QStringLiteral("%1: „%2” nije ime elementa").arg(name(0), name(1));
        if (code == QLatin1String("noArrow")) return QStringLiteral("%1: pravilo se piše kao uvjeti → posljedice").arg(name(0));
        if (code == QLatin1String("noCondition")) return QStringLiteral("%1 nema uvjet").arg(name(0));
        if (code == QLatin1String("notText")) return QStringLiteral("%1: pravilo je tekst, ili null da se isključi").arg(name(0));
        if (code == QLatin1String("kindTaken")) return QStringLiteral("„%1” je već ime elementa druge vrste, pa druga prijava nije napravljena").arg(name(0));
        if (code == QLatin1String("noSuchKind")) return QStringLiteral("„%1” nije vrsta elementa").arg(name(0));
        if (code == QLatin1String("noSuchAdmit")) return QStringLiteral("ulaz „%1” prima događaje kao „%2”, a to nije queue, now, latest ni condition").arg(name(0), name(1));
        if (code == QLatin1String("noEvent")) return QStringLiteral("%1 je izostavljeno: treba završetak posla ili događaj, ne samo uvjete i resurse").arg(name(0));
        if (code == QLatin1String("circularWait")) return QStringLiteral("%1 je izostavljeno: zatvorilo bi kružno čekanje resursa (%2)").arg(name(0), circuit());
        if (code == QLatin1String("endlessFeed")) return QStringLiteral("%1 je izostavljeno: njegovi bi se događaji hranili bez kraja (%2)").arg(name(0), circuit());
        if (code == QLatin1String("deadEnd"))
            return QStringLiteral("%1 je izostavljeno: završetak posla %2 ne preuzima nijedno pravilo na snazi, a njegovi bi dijelovi zadržali %3").arg(name(0), name(1), from(2));
        if (code == QLatin1String("unregistered")) return QStringLiteral("%1 čeka elemente koje još nijedan modul nije prijavio: %2").arg(name(0), from(1));
        if (code == QLatin1String("fileUnreadable")) return QStringLiteral("datoteka pravila se ne može pročitati");
        if (code == QLatin1String("fileNotJson")) return QStringLiteral("datoteka pravila nije JSON objekt (%1)").arg(name(0));
        if (code == QLatin1String("notTaken"))
            return QStringLiteral("posao %1 ima završenih dijelova: %2, a njih ne preuzima nijedno pravilo na snazi").arg(name(0), name(1))
                + (n.size() > 2 ? QStringLiteral("; drže ") + from(2) : QString());
        // A code this stage does not know yet: the engine's own sentence.
        return problem.text;
    }
    // Sets the agent's overlay, from the stage's run request. The agent gets
    // the engine's answer as it is, codes and English sentences.
    QJsonObject setAgentRules(const QJsonObject& document)
    {
        if (!des_) return {{QStringLiteral("error"), QStringLiteral("The discrete-event controller is unavailable.")}};
        return des_->call(QStringLiteral("overlay"), {{QStringLiteral("source"), QStringLiteral("agent")}, {QStringLiteral("document"), document}});
    }
    // Returns a short summary of the controller's state, and the whole model
    // on request.
    QJsonObject desStatus() const
    {
        if (!des_) return {{QStringLiteral("error"), QStringLiteral("The discrete-event controller is unavailable.")}};
        const QJsonObject all = des_->status();
        QJsonObject active, waiting; QJsonArray held, down, off;
        for (const auto& value : all.value(QStringLiteral("jobs")).toArray()) {
            const QJsonObject job = value.toObject();
            const qsizetype parts = job.value(QStringLiteral("active")).toArray().size() + job.value(QStringLiteral("done")).toArray().size();
            if (parts) active.insert(job.value(QStringLiteral("key")).toString(), int(parts));
        }
        for (const auto& value : all.value(QStringLiteral("inputs")).toArray()) {
            const QJsonObject input = value.toObject();
            const QString key = input.value(QStringLiteral("key")).toString();
            if (const qsizetype events = input.value(QStringLiteral("waiting")).toArray().size()) waiting.insert(key, int(events));
            if (input.value(QStringLiteral("admit")).toString() == qtra::DesInput::name(qtra::DesInput::Condition) && !input.value(QStringLiteral("on")).toBool()) off.append(key);
        }
        for (const auto& value : all.value(QStringLiteral("resources")).toArray()) {
            const QJsonObject resource = value.toObject();
            if (resource.value(QStringLiteral("idle")).toInt() < resource.value(QStringLiteral("capacity")).toInt()) held.append(resource.value(QStringLiteral("key")));
            if (!resource.value(QStringLiteral("up")).toBool()) down.append(resource.value(QStringLiteral("key")));
        }
        // The port and the engine object, by address: the port stays while
        // modules come and go, and an installed engine replaces the object.
        const auto address = [](const void* object) { return QStringLiteral("0x") + QString::number(quintptr(object), 16); };
        return {{QStringLiteral("port"), address(des_.data())}, {QStringLiteral("engineObject"), address(des_->property("qtraDesEngine").value<void*>())},
                {QStringLiteral("engine"), all.value(QStringLiteral("engine"))}, {QStringLiteral("structure"), all.value(QStringLiteral("structure"))},
                {QStringLiteral("steps"), all.value(QStringLiteral("steps"))},
                {QStringLiteral("jobs"), int(all.value(QStringLiteral("jobs")).toArray().size())}, {QStringLiteral("resources"), int(all.value(QStringLiteral("resources")).toArray().size())},
                {QStringLiteral("inputs"), int(all.value(QStringLiteral("inputs")).toArray().size())}, {QStringLiteral("rules"), int(all.value(QStringLiteral("rules")).toArray().size())},
                {QStringLiteral("active"), active}, {QStringLiteral("waiting"), waiting}, {QStringLiteral("held"), held},
                {QStringLiteral("outOfService"), down}, {QStringLiteral("conditionsOff"), off}, {QStringLiteral("problems"), all.value(QStringLiteral("problems"))},
                {QStringLiteral("ruleFile"), all.value(QStringLiteral("ruleFile"))}, {QStringLiteral("overlays"), all.value(QStringLiteral("overlays"))}};
    }
    QJsonObject desModel() const { return des_ ? des_->status() : desStatus(); }
    // Runs a command line for another program, such as the DJ agent. The
    // console shows the run under the given sender, together with its outcome.
    // Returns the run's console number, or 0 without a console.
    qint64 runCommandLine(const QString& line, const QString& sender)
    {
        if (!commands_) return -1;
        const qint64 job = desk_ && commands_->hasConsole() ? qint64(desk_->nextJobId()) : 0;
        commands_->run(line, sender.isEmpty() ? QStringLiteral("agent") : sender.left(longestSender), {});
        return job;
    }
    // Matches an argument against a choice table without case or diacritics.
    static QString choose(const QString& argument, const QList<QPair<QStringList, QString>>& table)
    {
        const QString folded = party::foldCommand(argument.simplified());
        for (const auto& [names, value] : table)
            for (const auto& name : names) if (party::foldCommand(name) == folded) return value;
        return {};
    }
    void registerCommands()
    {
        if (!commands_) return;
        using party::CommandCall; using party::CommandReply;
        const auto add = [this](QString name, QStringList aliases, QString usage, QString help, QString group, QStringList choices,
                                std::function<void(const CommandCall&, CommandReply)> run, std::function<QString()> now = {},
                                std::function<QString(const QString&)> blocked = {}) {
            commands_->add(this, {std::move(name), std::move(aliases), std::move(usage), std::move(help), std::move(group), std::move(choices),
                                  std::move(run), std::move(now), std::move(blocked)});
        };
        // A command bound to an input: its name and its blocked hook come from
        // the binding. `free` lists the arguments that do not post to the input.
        const auto bound = [this](const party::DesCommand& command, QStringList aliases, QString usage, QString help, QString group,
                                  QStringList choices, std::function<void(const CommandCall&, CommandReply)> run, std::function<QString()> now = {},
                                  const QStringList& free = {}) {
            commands_->add(this, {command.name(), std::move(aliases), std::move(usage), std::move(help), std::move(group), std::move(choices),
                                  std::move(run), std::move(now), command.blockedHook(des_, free)});
        };
        // Live values for the Magic box, in the same words the choices use.
        const auto sceneValue = [this](const char* key) { return state_.value(QStringLiteral("scene")).toObject().value(QLatin1String(key)); };
        const auto named = [](const QString& value, const QList<QPair<QString, QString>>& names) {
            for (const auto& [stored, shown] : names) if (stored == value) return shown;
            return QString();
        };
        const auto aloud = [this] { return voiceTakesLine() ? QStringLiteral("naglas") : QStringLiteral("samo natpis"); };
        const QString speech = QStringLiteral("Govor"), stage = QStringLiteral("Prizor"), look = QStringLiteral("Izgled"), playback = QStringLiteral("Reprodukcija");

        add(QStringLiteral("posveta"), {QStringLiteral("dedication")}, QStringLiteral("<tekst>"),
            QStringLiteral("Robot donosi posvetu, a DJ je izgovara preko pjesme"), speech, {},
            [this](const CommandCall& call, CommandReply reply) {
                const QString words = call.arguments.simplified();
                if (words.isEmpty()) { reply(false, QStringLiteral("Napiši posvetu: /posveta Ova je za ekipu iz C-11!")); return; }
                const bool named = !call.sender.isEmpty() && call.sender != QStringLiteral("Gost") && call.sender != QStringLiteral("Laptop");
                // Any free robot brings it, EagleRed preferably; the speech
                // answers the run.
                if (des_) des_->post(deliveryCommand_.input(), {{QStringLiteral("text"), words}, {QStringLiteral("holdsText"), true}, {QStringLiteral("prefer"), 0}});
                speakLine((named ? call.sender + QStringLiteral(" šalje posvetu: ") : QStringLiteral("Posveta: ")) + words, reply, &call);
            }, aloud);
        // A line that the voice cannot take still goes on screen, so /reci
        // does not have a blocked hook, and its value (aloud) shows which of
        // the two it will do.
        add(sayCommand_.name(), {QStringLiteral("say"), QStringLiteral("kazi")}, QStringLiteral("<tekst>"),
            QStringLiteral("DJ izgovara tekst preko pjesme"), speech, {},
            [this](const CommandCall& call, CommandReply reply) {
                if (call.arguments.simplified().isEmpty()) { reply(false, QStringLiteral("Što da kažem? /reci Dobro došli u laboratorij!")); return; }
                speakLine(call.arguments.simplified(), reply, &call);
            }, aloud);
        // The stage's settings for /postavi: switches, each read from where
        // it is kept and set by the one function that changes it.
        const auto addSwitch = [this](QString key, QStringList aliases, QString help, std::function<bool()> isOn,
                                      std::function<void(bool, CommandReply)> apply) {
            commands_->addSetting(this, {key, std::move(aliases), {party::switchWord(true), party::switchWord(false)}, std::move(help),
                [isOn] { return party::switchWord(isOn()); },
                [key, apply](const QString& value, CommandReply reply) {
                    const auto on = party::switchValue(value);
                    if (!on) { reply(false, QStringLiteral("%1: upiši %2 ili %3.").arg(key, party::switchWord(true), party::switchWord(false))); return; }
                    apply(*on, reply);
                }});
        };
        addSwitch(QStringLiteral("govor"), {QStringLiteral("speech")}, QStringLiteral("DJ izgovara posvete, /reci i viceve"),
            [this] { return state_.value(QStringLiteral("speech")).toObject().value(QStringLiteral("enabled")).toBool(); },
            [this](bool on, CommandReply reply) { configureSpeech(on, reply); });
        addSwitch(QStringLiteral("vicevi"), {QStringLiteral("jokes"), QStringLiteral("autoJokes")}, QStringLiteral("Pozornica sama ubacuje vic kad je tiho"),
            [this] { return state_.value(QStringLiteral("autoJokes")).toBool(true); },
            [this](bool on, CommandReply reply) { configureAutoJokes(on, reply); });
        addSwitch(QStringLiteral("slike"), {QStringLiteral("fotografije"), QStringLiteral("photos")}, QStringLiteral("Fotografije iz knjige na pozornici"),
            [this] { return state_.value(QStringLiteral("bookEnabled")).toBool(true); },
            [this](bool on, CommandReply reply) { configurePhotos(on, reply); });
        addSwitch(QStringLiteral("stihovi"), {QStringLiteral("lyrics")}, QStringLiteral("Stihovi trenutne pjesme"),
            [this] { return lyricsMode_; },
            [this](bool on, CommandReply reply) { setLyricsMode(on); reply(true, on ? QStringLiteral("Stihovi su otvoreni.") : QStringLiteral("Stihovi su zatvoreni.")); });
        add(QStringLiteral("govor"), {QStringLiteral("tts"), QStringLiteral("speech")}, QStringLiteral("uključi|isključi|stanje"),
            QStringLiteral("Uključuje ili isključuje izgovor"), speech, {QStringLiteral("uključi"), QStringLiteral("isključi"), QStringLiteral("stanje")},
            [this](const CommandCall& call, CommandReply reply) {
                const QString choice = choose(call.arguments, {{{QStringLiteral("uključi"), QStringLiteral("on"), QStringLiteral("da")}, QStringLiteral("on")},
                    {{QStringLiteral("isključi"), QStringLiteral("off"), QStringLiteral("ne")}, QStringLiteral("off")},
                    {{QStringLiteral("stanje"), QStringLiteral("status"), QString()}, QStringLiteral("status")}});
                if (choice.isEmpty()) { reply(false, QStringLiteral("Odaberi: /govor uključi, /govor isključi ili /govor stanje.")); return; }
                configureSpeech(choice == QStringLiteral("status") ? std::nullopt : std::optional<bool>(choice == QStringLiteral("on")), reply);
            }, [this] {
                const auto speech = state_.value(QStringLiteral("speech")).toObject();
                if (!speech.value(QStringLiteral("available")).toBool()) return QStringLiteral("bez glasa");
                return speech.value(QStringLiteral("enabled")).toBool() ? QStringLiteral("priča") : QStringLiteral("šuti");
            });
        // /vic tells a joke now; /vic uključeno and isključeno switch the
        // stage's own jokes, told when the stage has been quiet for a while.
        // The switch is the service's autoJokes, read back from its state.
        const QList<QPair<QStringList, QString>> jokeChoices{{{QString()}, QStringLiteral("tell")},
            {{QStringLiteral("uključeno"), QStringLiteral("uključi"), QStringLiteral("on"), QStringLiteral("da")}, QStringLiteral("on")},
            {{QStringLiteral("isključeno"), QStringLiteral("isključi"), QStringLiteral("off"), QStringLiteral("ne")}, QStringLiteral("off")}};
        add(QStringLiteral("vic"), {QStringLiteral("joke"), QStringLiteral("šala")}, QStringLiteral("[uključeno|isključeno]"),
            QStringLiteral("Laboratorijski vic na ekranu, i naglas kad je govor uključen; uključeno ili isključeno pali i gasi vlastite viceve pozornice"),
            speech, {QStringLiteral("uključeno"), QStringLiteral("isključeno")},
            [this, jokeChoices](const CommandCall& call, CommandReply reply) {
                const QString choice = choose(call.arguments, jokeChoices);
                if (choice.isEmpty()) { reply(false, QStringLiteral("Odaberi: /vic, /vic uključeno ili /vic isključeno.")); return; }
                if (choice != QStringLiteral("tell")) { configureAutoJokes(choice == QStringLiteral("on"), reply); return; }
                const auto& jokes = commandJokes();
                const QString words = jokes[jokeIndex_++ % jokes.size()];
                if (voiceTakesLine()) speakLine(words, reply);
                else caption(words, 0, reply);
            }, [this, aloud] {
                return aloud() + (state_.value(QStringLiteral("autoJokes")).toBool(true) ? QStringLiteral(", i sama ubacuje") : QStringLiteral(", samo na zahtjev"));
            });

        add(QStringLiteral("natpis"), {QStringLiteral("caption"), QStringLiteral("cue"), QStringLiteral("titl")}, QStringLiteral("<tekst>"),
            QStringLiteral("Natpis na pozornici"), stage, {},
            [this](const CommandCall& call, CommandReply reply) {
                const QString words = call.arguments.simplified();
                if (words.isEmpty()) { reply(false, QStringLiteral("Napiši natpis: /natpis Sljedeća stanica: refren.")); return; }
                caption(words, 0, reply);
            });
        const QStringList fleet = fleetNames();
        // One input per robot, so the robot is known only from the argument.
        add(robotCommand(0).name(), {}, QStringLiteral("<ime> [poruka]"), QStringLiteral("Robot dolijeće ili dolazi s porukom"), stage, fleet,
            [this, fleet](const CommandCall& call, CommandReply reply) {
                const QString first = call.arguments.section(QLatin1Char(' '), 0, 0);
                int kind = -1;
                for (int candidate = 0; candidate < fleetSize; ++candidate)
                    if (party::foldCommand(robotName(candidate)) == party::foldCommand(first)) kind = candidate;
                if (kind < 0) {
                    reply(false, QStringLiteral("Odaberi robota: ") + fleet.mid(0, fleetSize - 1).join(QStringLiteral(", ")) + QStringLiteral(" ili ")
                                     + fleet.last() + QLatin1Char('.'));
                    return;
                }
                const QString words = call.arguments.section(QLatin1Char(' '), 1).simplified();
                askDelivery(robotCommand(kind), {{QStringLiteral("named"), true},
                    {QStringLiteral("text"), words.isEmpty() ? robotName(kind) + QStringLiteral(" javlja: sve sustave pokreće ritam.") : words}}, call, reply);
            });
        bound(deliveryCommand_, {QStringLiteral("delivery")}, QStringLiteral("[poruka]"), QStringLiteral("Sljedeći robot dostavlja poruku ili ploču"), stage, {},
            [this](const CommandCall& call, CommandReply reply) {
                const QString title = text(state_.value(QStringLiteral("nowPlaying")).toObject(), "title");
                const QString words = call.arguments.simplified();
                askDelivery(deliveryCommand_, {{QStringLiteral("said"), QStringLiteral(" dostavlja.")},
                    {QStringLiteral("text"), words.isEmpty() ? QStringLiteral("Posebna dostava: ") + (title.isEmpty() ? QStringLiteral("ritam") : title) : words}}, call, reply);
            });
        bound(countdownCommand_, {QStringLiteral("countdown")}, QStringLiteral("[sekunde] [završni tekst]"),
            QStringLiteral("Veliko odbrojavanje, na nuli konfeti"), stage, {QStringLiteral("10"), QStringLiteral("5"), QStringLiteral("3")},
            [this](const CommandCall& call, CommandReply reply) {
                bool number = false; const int count = call.arguments.section(QLatin1Char(' '), 0, 0).toInt(&number);
                const int secondsLeft = number ? count : Countdown::defaultSeconds;
                if (secondsLeft < 1 || secondsLeft > Countdown::longestSeconds) {
                    reply(false, QStringLiteral("Odbrojavanje traje od 1 do %1 sekundi.").arg(Countdown::longestSeconds)); return;
                }
                const QString finale = (number ? call.arguments.section(QLatin1Char(' '), 1) : call.arguments).simplified();
                // The run answers when the countdown has the dial; a countdown
                // in progress gives way.
                const qint64 run = keepRun({call, reply, {}});
                const auto offer = countdownCommand_.post(des_, call, {{QStringLiteral("run"), run}, {QStringLiteral("seconds"), secondsLeft},
                    {QStringLiteral("finale"), finale.isEmpty() ? QStringLiteral("SADA!") : finale}});
                if (offer.accepted) return;
                runs_.remove(run);
                reply(false, QStringLiteral("Odbrojavanje nije počelo: ") + party::DesCommand::refusal(offer) + QLatin1Char('.'));
            });
        // /slika shows a photograph from the book: any other than the one on
        // screen, or the next or previous in the book's order. It also
        // switches the photographs on and off and reports the switch's state.
        // The switch is the service's bookEnabled, read back from its state. A
        // photograph whose cue would only wait for elements that will not
        // become available on their own, such as the scene's condition, is not
        // requested from the service. A busy stage centre does not block it:
        // the photograph waits for the centre. The switch and the status are
        // the service's and do not post to the photo input, so a blocked input
        // does not mark them.
        const QList<QPair<QStringList, QString>> photoChoices{{{QString()}, QStringLiteral("show")},
            {{QStringLiteral("iduća"), QStringLiteral("sljedeća"), QStringLiteral("next")}, QStringLiteral("next")},
            {{QStringLiteral("prethodna"), QStringLiteral("prošla"), QStringLiteral("previous")}, QStringLiteral("previous")},
            {{QStringLiteral("uključi"), QStringLiteral("on"), QStringLiteral("da")}, QStringLiteral("on")},
            {{QStringLiteral("isključi"), QStringLiteral("off"), QStringLiteral("ne")}, QStringLiteral("off")},
            {{QStringLiteral("stanje"), QStringLiteral("status")}, QStringLiteral("status")}};
        const QStringList photoShows{QStringLiteral("show"), QStringLiteral("next"), QStringLiteral("previous")};
        QStringList photoFree;
        for (const auto& [words, choice] : photoChoices) if (!photoShows.contains(choice)) photoFree << words;
        bound(photoCommand_, {QStringLiteral("foto"), QStringLiteral("photo")}, QStringLiteral("[iduća|prethodna|uključi|isključi|stanje]"),
            QStringLiteral("Fotografija iz knjige 30 godina LARICS-a: bilo koja, iduća ili prethodna; uključuje i isključuje fotografije"), stage,
            {QStringLiteral("iduća"), QStringLiteral("prethodna"), QStringLiteral("uključi"), QStringLiteral("isključi"), QStringLiteral("stanje")},
            [this, photoChoices](const CommandCall& call, CommandReply reply) {
                const QString choice = choose(call.arguments, photoChoices);
                if (choice.isEmpty()) {
                    reply(false, QStringLiteral("Odaberi: /slika, /slika iduća, /slika prethodna, /slika uključi, /slika isključi ili /slika stanje."));
                    return;
                }
                const bool enabled = state_.value(QStringLiteral("bookEnabled")).toBool(true);
                if (choice == QStringLiteral("status")) {
                    const auto moment = state_.value(QStringLiteral("bookMoment")).toObject();
                    reply(true, !enabled ? QStringLiteral("Fotografije su isključene.")
                        : moment.isEmpty() ? QStringLiteral("Fotografije su uključene; nijedna nije na ekranu.")
                        : QStringLiteral("Fotografije su uključene; na ekranu je ")
                              + text(moment, "title", text(moment, "caption", QStringLiteral("fotografija iz knjige"))) + QLatin1Char('.'));
                    return;
                }
                if (choice == QStringLiteral("on") || choice == QStringLiteral("off")) { configurePhotos(choice == QStringLiteral("on"), reply); return; }
                if (!enabled) { reply(false, QStringLiteral("Fotografije su isključene; uključi ih s /slika uključi.")); return; }
                const auto lack = des_ ? des_->lack(photoCommand_.input()) : qtra::DesOffer{};
                if (!des_ || party::DesCommand::blocks(lack)) {
                    party::DesCommand::missing(call, lack);
                    reply(false, QStringLiteral("Fotografija nije prikazana: ") + party::DesCommand::refusal(lack) + QLatin1Char('.')); return;
                }
                QJsonObject body;
                if (choice != QStringLiteral("show")) body.insert(QStringLiteral("step"), choice);
                adminPost(QStringLiteral("book"), body, [reply](QJsonObject data, QString error) {
                    const auto book = data.value(QStringLiteral("bookMoment")).toObject();
                    reply(error.isEmpty(), error.isEmpty() ? QStringLiteral("Fotografija: ") + text(book, "title", text(book, "caption", QStringLiteral("iz knjige")))
                                                           : QStringLiteral("Fotografija nije prikazana: ") + error);
                });
            }, [this] {
                return state_.value(QStringLiteral("bookEnabled")).toBool(true) ? QStringLiteral("uključene") : QStringLiteral("isključene");
            }, photoFree);
        add(QStringLiteral("stihovi"), {QStringLiteral("lyrics")}, QString(), QStringLiteral("Uključuje ili isključuje stihove (Ctrl+L)"), stage, {},
            [this](const CommandCall&, CommandReply reply) {
                setLyricsMode(!lyricsMode_); reply(true, lyricsMode_ ? QStringLiteral("Stihovi su otvoreni.") : QStringLiteral("Stihovi su zatvoreni."));
            }, [this] { return lyricsMode_ ? QStringLiteral("otvoreni → zatvoreni") : QStringLiteral("zatvoreni → otvoreni"); });
        // The controller's rule base: a count, with the problems as warnings,
        // or the rules whose key or text contains the argument.
        add(QStringLiteral("pravila"), {QStringLiteral("rules")}, QStringLiteral("[tekst]"),
            QStringLiteral("Pravila upravljača: popis, ili filtar po tekstu"), stage, {},
            [this](const CommandCall& call, CommandReply reply) {
                if (!des_) { reply(false, QStringLiteral("Upravljač događajima nije dostupan.")); return; }
                const QJsonArray rules = des_->status().value(QStringLiteral("rules")).toArray();
                const QString filter = call.arguments.simplified();
                if (filter.isEmpty()) {
                    int live = 0, out = 0;
                    for (const auto& value : rules) {
                        const QJsonObject rule = value.toObject();
                        if (!rule.value(QStringLiteral("source")).toString().isEmpty()) ++live;
                        if (rule.value(QStringLiteral("refused")).toBool()) ++out;
                    }
                    for (const auto& problem : des_->problemList()) call.say(croatian(problem), party::Output::Warning);
                    reply(true, QStringLiteral("Pravila na snazi: %1, uživo izmijenjena: %2, izostavljena: %3.").arg(rules.size() - out).arg(live).arg(out));
                    return;
                }
                int shown = 0;
                for (const auto& value : rules) {
                    const QJsonObject rule = value.toObject();
                    const QString key = rule.value(QStringLiteral("key")).toString(), body = rule.value(QStringLiteral("text")).toString();
                    if (!key.contains(filter, Qt::CaseInsensitive) && !body.contains(filter, Qt::CaseInsensitive)) continue;
                    call.say(key + QStringLiteral(": ") + body, party::Output::Info);
                    ++shown;
                }
                reply(true, QStringLiteral("Pravila koja sadrže „%1”: %2.").arg(filter).arg(shown));
            });

        add(QStringLiteral("scena"), {QStringLiteral("scene")}, QStringLiteral("roboti|laseri|orbita|tiho|auto"), QStringLiteral("Što radi pozadina pozornice"), look,
            {QStringLiteral("roboti"), QStringLiteral("laseri"), QStringLiteral("orbita"), QStringLiteral("tiho"), QStringLiteral("auto")},
            [this](const CommandCall& call, CommandReply reply) {
                const QString mode = choose(call.arguments, {{{QStringLiteral("roboti"), QStringLiteral("robots")}, QStringLiteral("robots")},
                    {{QStringLiteral("laseri"), QStringLiteral("laser")}, QStringLiteral("laser")}, {{QStringLiteral("orbita"), QStringLiteral("orbit")}, QStringLiteral("orbit")},
                    {{QStringLiteral("tiho"), QStringLiteral("quiet")}, QStringLiteral("quiet")}, {{QStringLiteral("auto")}, QStringLiteral("auto")}});
                if (mode.isEmpty()) { reply(false, QStringLiteral("Odaberi: roboti, laseri, orbita, tiho ili auto.")); return; }
                scene({{QStringLiteral("mode"), mode}}, QStringLiteral("Scena: ") + call.arguments.simplified(), reply);
            }, [sceneValue, named] {
                return named(sceneValue("mode").toString(), {{QStringLiteral("robots"), QStringLiteral("roboti")}, {QStringLiteral("laser"), QStringLiteral("laseri")},
                    {QStringLiteral("orbit"), QStringLiteral("orbita")}, {QStringLiteral("quiet"), QStringLiteral("tiho")}, {QStringLiteral("auto"), QStringLiteral("auto")}});
            });
        add(QStringLiteral("stil"), {QStringLiteral("style")}, QStringLiteral("grad|slap|prsten"), QStringLiteral("Kako zvuk crta valove"), look,
            {QStringLiteral("grad"), QStringLiteral("slap"), QStringLiteral("prsten")},
            [this](const CommandCall& call, CommandReply reply) {
                const QString style = choose(call.arguments, {{{QStringLiteral("grad"), QStringLiteral("city")}, QStringLiteral("city")},
                    {{QStringLiteral("slap"), QStringLiteral("waterfall")}, QStringLiteral("waterfall")}, {{QStringLiteral("prsten"), QStringLiteral("ring")}, QStringLiteral("ring")}});
                if (style.isEmpty()) { reply(false, QStringLiteral("Odaberi: grad, slap ili prsten.")); return; }
                scene({{QStringLiteral("audioStyle"), style}}, QStringLiteral("Stil zvuka: ") + call.arguments.simplified(), reply);
            }, [sceneValue, named] {
                return named(sceneValue("audioStyle").toString(), {{QStringLiteral("city"), QStringLiteral("grad")},
                    {QStringLiteral("waterfall"), QStringLiteral("slap")}, {QStringLiteral("ring"), QStringLiteral("prsten")}});
            });
        // The song props and their Croatian names come from
        // booth/plugins/song-themes.json.
        QList<QPair<QStringList, QString>> motifs;
        for (const auto& theme : booth::songThemes()) motifs.append({{theme.name, theme.id}, theme.id});
        motifs.append({{QStringLiteral("auto")}, QStringLiteral("auto")});
        QStringList motifChoices; for (const auto& [names, value] : motifs) motifChoices << names.first();
        const QString motifList = QStringList(motifChoices.mid(0, motifChoices.size() - 1)).join(QStringLiteral(", "))
                                  + QStringLiteral(" ili ") + motifChoices.last();
        add(QStringLiteral("motiv"), {QStringLiteral("theme"), QStringLiteral("rekvizit")}, QStringLiteral("<rekvizit>|auto"),
            QStringLiteral("Što plesači drže uz ovu pjesmu"), look, motifChoices,
            [this, motifs, motifList](const CommandCall& call, CommandReply reply) {
                const QString theme = choose(call.arguments, motifs);
                const QString uid = text(state_.value(QStringLiteral("nowPlaying")).toObject(), "uid");
                if (theme.isEmpty()) { reply(false, QStringLiteral("Odaberi rekvizit: ") + motifList + QStringLiteral(".")); return; }
                if (uid.isEmpty()) {
                    call.say(QStringLiteral("pjesma koja svira"), party::Output::Missing);
                    reply(false, QStringLiteral("Motiv se veže uz pjesmu koja svira, a nijedna ne svira.")); return;
                }
                scene({{QStringLiteral("songVisual"), theme == QStringLiteral("auto") ? QJsonValue() : QJsonValue(QJsonObject{
                          {QStringLiteral("trackUid"), uid}, {QStringLiteral("theme"), theme}})}},
                      QStringLiteral("Motiv do kraja pjesme: ") + call.arguments.simplified(), reply);
            }, [this, sceneValue, motifs] {
                // A chosen motif lasts until the song ends; otherwise the
                // song's title picks the motif.
                const auto cue = sceneValue("songVisual").toObject();
                if (text(cue, "trackUid") != text(state_.value(QStringLiteral("nowPlaying")).toObject(), "uid")) return QStringLiteral("auto");
                for (const auto& [names, value] : motifs) if (value == text(cue, "theme")) return names.first();
                return QStringLiteral("auto");
            }, [this](const QString&) {
                // Every choice, auto included, binds to the playing song.
                return text(state_.value(QStringLiteral("nowPlaying")).toObject(), "uid").isEmpty() ? QStringLiteral("pjesma koja svira") : QString();
            });
        // The scene's energy and the robots' size are numbers in a range, and
        // the commands take them in percent: the number itself, or a step from
        // the current value (party::NumberRange).
        constexpr int percent = 100;
        const party::NumberRange energies{0, percent, 10};
        const auto energyNow = [this] {
            return qRound(unit(number(state_.value(QStringLiteral("scene")).toObject(), "energy", booth::sceneDefaults().energy)) * percent);
        };
        commands_->add(this, {QStringLiteral("energija"), {QStringLiteral("energy")}, QStringLiteral("%1–%2").arg(energies.smallest).arg(energies.largest),
            QStringLiteral("Koliko je pozornica živa"), look, {},
            [this, energies, energyNow](const CommandCall& call, CommandReply reply) {
                const auto value = energies.value(call.arguments, energyNow());
                if (!value) { reply(false, QStringLiteral("Energija je broj od %1 do %2.").arg(energies.smallest).arg(energies.largest)); return; }
                scene({{QStringLiteral("energy"), *value / double(percent)}}, QStringLiteral("Energija: %1").arg(*value), reply);
            }, [sceneValue] {
                const auto energy = sceneValue("energy");
                return energy.isDouble() ? QString::number(qRound(energy.toDouble() * percent)) : QString();
            }, {},
            [energies, energyNow](const QString&) {
                return energies.completions(energyNow(), [](int value) { return QString::number(value); },
                    {QStringLiteral("Življe"), QStringLiteral("Mirnije"), QStringLiteral("Najživlje"), QStringLiteral("Najmirnije")});
            }, energies});
        add(QStringLiteral("paleta"), {QStringLiteral("palette")}, QStringLiteral("narančasta|led"), QStringLiteral("Boje pozornice"), look,
            {QStringLiteral("narančasta"), QStringLiteral("led")},
            [this](const CommandCall& call, CommandReply reply) {
                const QString palette = choose(call.arguments, {{{QStringLiteral("narančasta"), QStringLiteral("orange")}, QStringLiteral("orange")},
                    {{QStringLiteral("led"), QStringLiteral("ice"), QStringLiteral("plava")}, QStringLiteral("ice")}});
                if (palette.isEmpty()) { reply(false, QStringLiteral("Odaberi: narančasta ili led.")); return; }
                scene({{QStringLiteral("palette"), palette}}, QStringLiteral("Paleta: ") + call.arguments.simplified(), reply);
            }, [this] { return palette() == QStringLiteral("ice") ? QStringLiteral("led") : QStringLiteral("narančasta"); });
        // The robots' size in percent is their share of their largest drawing
        // size (GraphicsScale), so 100 is the largest, and their size without
        // a setting is that share of a scale of 1.
        const party::NumberRange sizes{qRound(GraphicsScale::smallest / GraphicsScale::largest * percent), percent, 5};
        const auto sizeNow = [this] { return qRound(graphicsScale() / GraphicsScale::largest * percent); };
        const auto asPercent = [](int value) { return QStringLiteral("%1 %").arg(value); };
        commands_->add(this, {QStringLiteral("veličina"), {QStringLiteral("velicina"), QStringLiteral("size")},
            QStringLiteral("%1–%2").arg(sizes.smallest).arg(sizes.largest), QStringLiteral("Veličina robota, u postocima najveće"), look, {},
            [this, sizes, sizeNow](const CommandCall& call, CommandReply reply) {
                const auto value = sizes.value(call.arguments, sizeNow());
                if (!value) { reply(false, QStringLiteral("Veličina je postotak od %1 do %2.").arg(sizes.smallest).arg(sizes.largest)); return; }
                scene({{QStringLiteral("graphicsScale"), *value / double(percent) * GraphicsScale::largest}},
                      QStringLiteral("Roboti su na %1 %.").arg(*value), reply);
            }, [sizeNow, asPercent] { return asPercent(sizeNow()); }, {},
            [sizes, sizeNow, asPercent](const QString&) {
                return sizes.completions(sizeNow(), asPercent,
                    {QStringLiteral("Veći roboti"), QStringLiteral("Manji roboti"), QStringLiteral("Najveći"), QStringLiteral("Najmanji")});
            }, sizes});
        // The effects' words, from sceneEffects(), and the word for no effect.
        const QString noEffect = QStringLiteral("ništa");
        QStringList effectWords{noEffect};
        QList<QPair<QStringList, QString>> effectTable;
        for (std::size_t index = 0; index < sceneEffects().size(); ++index) {
            const auto& effect = sceneEffects()[index];
            effectWords << effect.word;
            effectTable.append({QStringList{effect.word} + effect.aliases, QString::number(effectBit(index))});
        }
        effectTable.append({{noEffect, QStringLiteral("none")}, QStringLiteral("0")});
        add(QStringLiteral("efekt"), {QStringLiteral("effect")}, effectWords.join(QLatin1Char('|')) + QStringLiteral("…"),
            QStringLiteral("3-D efekti oko kocke; uključuje stil prsten"), look,
            effectWords + QStringList{effectWords[1] + QLatin1Char(' ') + effectWords[2]},
            [this, effectTable, effectWords](const CommandCall& call, CommandReply reply) {
                int effect = 0; bool understood = !call.arguments.isEmpty();
                for (const auto& word : call.arguments.split(QRegularExpression(QStringLiteral("[\\s,]+")), Qt::SkipEmptyParts)) {
                    const QString bit = choose(word, effectTable);
                    if (bit.isEmpty()) understood = false; else effect |= bit.toInt();
                }
                if (!understood) {
                    reply(false, QStringLiteral("Odaberi: %1 ili njihov spoj.").arg(effectWords.join(QStringLiteral(", ")))); return;
                }
                // City and waterfall styles keep the cube clear, so effects use the ring.
                QJsonObject change{{QStringLiteral("effect"), effect}};
                if (effect) change.insert(QStringLiteral("audioStyle"), QStringLiteral("ring"));
                scene(change, effect ? QStringLiteral("Efekti uz stil prsten.") : QStringLiteral("Efekti su isključeni."), reply);
            }, [sceneValue, noEffect] {
                const int effect = sceneValue("effect").toInt();
                QStringList shown;
                for (std::size_t index = 0; index < sceneEffects().size(); ++index)
                    if (effect & effectBit(index)) shown << sceneEffects()[index].word;
                if (shown.isEmpty()) return noEffect;
                const QString last = shown.takeLast();
                return shown.isEmpty() ? last : shown.join(QStringLiteral(", ")) + QStringLiteral(" i ") + last;
            });

        // The same guarded dispatch as the shortcuts; the run stays open in
        // the console until Spotify has confirmed or refused. The run's
        // console lists the elements missing for Spotify's rule, and the reply
        // gives the reason.
        const auto playbackCommand = [this](const Transport& transport, QString started) {
            return [this, &transport, started](const CommandCall& call, CommandReply reply) {
                // A request still on its way once the wait has lasted shows
                // its wait words (WaitWords); a quick request shows only its
                // outcome, and a request that failed before sending has
                // already replied.
                if (dispatchPlayback(transport, [reply](bool ok, const QString& notice) { reply(ok, notice); }, &call) && transportBusy()) {
                    const quint64 token = transportToken_;
                    QTimer::singleShot(int(scene::Fade::waitSeconds * 1000), this, [this, call, started, token] {
                        if (transportToken_ == token) call.say(started, party::Output::Progress);
                    });
                }
            };
        };
        const auto& [pause, resume, next, previous] = transports();
        Q_UNUSED(resume); // the /pauza row posts the one input both jobs share
        // Playback rows show the transition caused by the command, and the
        // missing element when Spotify cannot take the command now. The
        // blocked hook reads Spotify's state as the controller has it, and the
        // stage reports that state first.
        const auto playbackBlocked = [this](const party::DesCommand& command) {
            return [this, hook = command.blockedHook(des_)](const QString& argument) { reportSpotify(); return hook(argument); };
        };
        add(pause.command.name(), {QStringLiteral("pause"), QStringLiteral("play"), QStringLiteral("pusti")}, QString(),
            QStringLiteral("Pauza ili nastavak (Ctrl+P)"), playback, {}, playbackCommand(pause, WaitWords::sendingToSpotify),
            [this] {
                const auto now = state_.value(QStringLiteral("nowPlaying")).toObject();
                if (text(now, "title").isEmpty()) return QString();
                return now.value(QStringLiteral("playing")).toBool() ? QStringLiteral("svira → stoji") : QStringLiteral("stoji → svira");
            }, playbackBlocked(pause.command));
        add(next.command.name(), {QStringLiteral("next"), QStringLiteral("skip"), QStringLiteral("sljedeća")}, QString(),
            QStringLiteral("Sljedeća pjesma (Ctrl+N)"), playback, {}, playbackCommand(next, WaitWords::findingNext),
            [this] {
                const QString next = text(state_.value(QStringLiteral("queue")).toArray().at(0).toObject(), "title");
                return next.isEmpty() ? QString() : QStringLiteral("→ ") + next;
            }, playbackBlocked(next.command));
        // Spotify's previous restarts a song that has played for a while.
        add(previous.command.name(), {QStringLiteral("back"), QStringLiteral("prev"), QStringLiteral("previous")}, QString(),
            QStringLiteral("Prethodna pjesma ili početak ove (Ctrl+B)"), playback, {}, playbackCommand(previous, WaitWords::goingBack),
            [this] {
                if (!trackClockKnown_) return QString();
                return trackProgress() > TrackClock::previousRestartsMs ? QStringLiteral("→ početak pjesme") : QStringLiteral("→ prethodna");
            }, playbackBlocked(previous.command));
    }
    // Declared commands are data: a name, help and steps that run other
    // commands, call a service action, show a caption or speak. {args} and
    // {sender} are replaced, and a step may start after a delay in seconds.
    QString declareCommands(QObject* owner, const QJsonArray& declared, const QString& group)
    {
        static const QStringList actions{QStringLiteral("cue"), QStringLiteral("speak"), QStringLiteral("scene"), QStringLiteral("book")};
        QStringList problems; int count = 0;
        for (const auto& value : declared) {
            const auto entry = value.toObject();
            const QString name = text(entry, "name");
            const auto steps = entry.value(QStringLiteral("steps")).toArray();
            QString problem;
            if (name.isEmpty() || name.contains(QRegularExpression(QStringLiteral("[\\s/]")))) problem = QStringLiteral("ime bez razmaka i kose crte");
            else if (steps.isEmpty() || steps.size() > Pace::mostSteps) problem = QStringLiteral("od 1 do %1 koraka").arg(Pace::mostSteps);
            for (const auto& step : steps) {
                const auto object = step.toObject();
                const int kinds = int(object.contains(QStringLiteral("run"))) + int(object.contains(QStringLiteral("admin")))
                    + int(object.contains(QStringLiteral("caption"))) + int(object.contains(QStringLiteral("speak")));
                const double delay = number(object, "delay", 0);
                if (kinds != 1) problem = QStringLiteral("svaki korak ima točno jedno od run, admin, caption, speak");
                else if (!(delay >= 0 && delay <= Pace::longestDelay)) problem = QStringLiteral("odgoda od 0 do %1 sekundi").arg(Pace::longestDelay);
                else if (object.contains(QStringLiteral("admin")) && !actions.contains(text(object, "admin")))
                    problem = QStringLiteral("admin smije biti cue, speak, scene ili book");
            }
            if (!problem.isEmpty()) { problems << QStringLiteral("/%1: %2").arg(name, problem); continue; }
            QStringList aliases, choices;
            for (const auto& alias : entry.value(QStringLiteral("aliases")).toArray()) aliases << alias.toString();
            for (const auto& choice : entry.value(QStringLiteral("choices")).toArray()) choices << choice.toString();
            commands_->add(owner, {name, aliases, text(entry, "usage"), text(entry, "help", QStringLiteral("Naredba iz datoteke")),
                text(entry, "group", group), choices,
                [this, steps](const party::CommandCall& call, party::CommandReply reply) {
                    runSteps(steps, call, std::move(reply));
                }});
            ++count;
        }
        commandsDeclared_ = count;
        return problems.join(QStringLiteral("; "));
    }
    // Runs a declared command's steps. Each step announces itself in the
    // console when it starts, the commands run by a step appear nested under
    // this run, and this run answers once its last step has answered.
    void runSteps(const QJsonArray& steps, const party::CommandCall& call, party::CommandReply reply)
    {
        const auto fill = [call](QString words) {
            return words.replace(QStringLiteral("{args}"), call.arguments).replace(QStringLiteral("{sender}"), call.sender).simplified();
        };
        std::function<QJsonValue(const QJsonValue&)> fillValue = [&](const QJsonValue& value) -> QJsonValue {
            if (value.isString()) return fill(value.toString());
            if (value.isObject()) { QJsonObject object; const auto source = value.toObject();
                for (auto i = source.begin(); i != source.end(); ++i) object.insert(i.key(), fillValue(i.value())); return object; }
            if (value.isArray()) { QJsonArray array; for (const auto& item : value.toArray()) array.append(fillValue(item)); return array; }
            return value;
        };
        struct Progress { int pending = 0, failed = 0, total = 0; party::CommandReply reply; };
        const auto progress = std::make_shared<Progress>();
        progress->pending = progress->total = int(steps.size()); progress->reply = std::move(reply);
        // A nested command reports in its own row; other steps report here.
        const auto answered = [progress, call](bool ok, const QString& notice, bool nested) {
            if (!nested && !notice.isEmpty()) call.say(notice, ok ? party::Output::Info : party::Output::Error);
            if (!ok) ++progress->failed;
            if (--progress->pending > 0) return;
            progress->reply(progress->failed == 0, progress->failed == 0
                ? QStringLiteral("Svi koraci su gotovi (%1).").arg(progress->total)
                : QStringLiteral("%1 od %2 koraka nije uspjelo.").arg(progress->failed).arg(progress->total));
        };
        int index = 0;
        for (const auto& value : steps) {
            const auto step = value.toObject(); ++index;
            std::function<void()> action; QString label;
            if (step.contains(QStringLiteral("run"))) {
                const QString line = fill(text(step, "run")); label = line;
                action = [this, line, call, answered] {
                    if (!commands_) { answered(false, QStringLiteral("naredbe nisu dostupne"), false); return; }
                    commands_->run(line, call.sender, [answered](bool ok, const QString& notice) { answered(ok, notice, true); }, &call);
                };
            } else if (step.contains(QStringLiteral("admin"))) {
                const QString name = text(step, "admin"); const QJsonObject body = fillValue(step.value(QStringLiteral("body")).toObject()).toObject();
                label = QStringLiteral("služba ") + name;
                action = [this, name, body, answered] {
                    adminPost(name, body, [answered](QJsonObject, QString error) { answered(error.isEmpty(), error, false); });
                };
            } else if (step.contains(QStringLiteral("caption"))) {
                const QString words = fill(text(step, "caption")); const double shown = number(step, "seconds", 0);
                label = QStringLiteral("natpis „%1”").arg(words);
                action = [this, words, shown, answered] { caption(words, shown, [answered](bool ok, const QString& notice) { answered(ok, notice, false); }); };
            } else {
                const QString words = fill(text(step, "speak"));
                label = QStringLiteral("govor „%1”").arg(words);
                action = [this, words, answered] { speakLine(words, [answered](bool ok, const QString& notice) { answered(ok, notice, false); }); };
            }
            const QString heading = QStringLiteral("korak %1/%2: %3").arg(index).arg(steps.size()).arg(label);
            const auto begin = [call, heading, action] { call.say(heading, party::Output::Progress); action(); };
            const double delay = number(step, "delay", 0);
            if (delay <= 0) { begin(); continue; }
            call.say(QStringLiteral("korak %1/%2 počinje za %3 s").arg(index).arg(steps.size()).arg(delay));
            QTimer::singleShot(int(delay * msPerSecond), this, begin);
        }
    }
    // The commands file is watched: saving it replaces its commands at once.
    void setCommandsFile(const QString& file)
    {
        if (file == commandsFile_) return;
        if (!commandsWatcher_.files().isEmpty()) commandsWatcher_.removePaths(commandsWatcher_.files());
        if (!commandsWatcher_.directories().isEmpty()) commandsWatcher_.removePaths(commandsWatcher_.directories());
        commandsFile_ = file; loadCommandsFile();
        useRuleFile();
    }
    void scheduleCommandsReload() { commandsReload_.start(); }
    void loadCommandsFile()
    {
        delete fileCommands_.data();
        fileCommands_ = new QObject(this); fileCommands_->setObjectName(QStringLiteral("partyCommandsFile"));
        commandsError_.clear(); commandsDeclared_ = 0;
        if (commandsFile_.isEmpty()) return;
        // Editors often replace the file, so the directory is watched as well.
        const QFileInfo info(commandsFile_);
        if (!commandsWatcher_.directories().contains(info.absolutePath())) commandsWatcher_.addPath(info.absolutePath());
        if (info.exists() && !commandsWatcher_.files().contains(info.absoluteFilePath())) commandsWatcher_.addPath(info.absoluteFilePath());
        QFile file(commandsFile_);
        if (!file.open(QIODevice::ReadOnly)) { commandsError_ = QStringLiteral("Datoteka naredbi nije dostupna."); return; }
        QJsonParseError parse; const auto document = QJsonDocument::fromJson(file.read(Pace::largestFile), &parse);
        if (parse.error != QJsonParseError::NoError) { commandsError_ = QStringLiteral("JSON: ") + parse.errorString(); return; }
        commandsError_ = declareCommands(fileCommands_, document.object().value(QStringLiteral("commands")).toArray(), QStringLiteral("Iz datoteke"));
        if (!commandsError_.isEmpty() && desk_) desk_->showNotice(QStringLiteral("Naredbe iz datoteke: ") + commandsError_);
    }
    // Commands sent through the stage's run request replace the previous set.
    QString setAgentCommands(const QJsonArray& declared)
    {
        delete agentCommands_.data();
        agentCommands_ = new QObject(this); agentCommands_->setObjectName(QStringLiteral("partyCommandsAgent"));
        return declareCommands(agentCommands_, declared, QStringLiteral("Agent"));
    }
    QJsonObject commandsStatus() const
    {
        QJsonArray list;
        if (commands_) for (const auto* command : commands_->list()) {
            QStringList words; for (const auto& word : commands_->wordsOf(command)) words << word.word;
            list.append(QJsonObject{{QStringLiteral("name"), command->name}, {QStringLiteral("names"), QJsonArray::fromStringList(commands_->namesOf(command))},
                                    {QStringLiteral("words"), QJsonArray::fromStringList(words)},
                                    {QStringLiteral("group"), command->group}, {QStringLiteral("owner"), commands_->ownerOf(command)}});
        }
        return {{QStringLiteral("file"), commandsFile_}, {QStringLiteral("error"), commandsError_},
                {QStringLiteral("declared"), commandsDeclared_}, {QStringLiteral("commands"), list}};
    }
    // Returns true while the photograph fades in or out; the photograph is
    // then drawn in the time-driven pass from a sprite of it at rest, rendered
    // once for the fade.
    bool bookMoving() const { return !book_.isNull() && !bookShown_.hidden() && !bookShown_.shown(); }
    void prepareBookSprite(double w, double h, double u)
    {
        if (!bookMoving() || !bookSprite_.isNull()) return;
        const qreal ratio = devicePixelRatioF();
        QImage whole(QSize(int(std::ceil(w * ratio)), int(std::ceil(h * ratio))), QImage::Format_ARGB32_Premultiplied);
        whole.setDevicePixelRatio(ratio); whole.fill(Qt::transparent);
        QMap<QString, QJsonObject> texts; std::vector<party::KeepClear> panels;
        auto* textsBefore = textPass_; auto* panelsBefore = panelPass_;
        textPass_ = &texts; panelPass_ = &panels;
        const QRectF imageBefore = bookImage_, captionBefore = bookCaption_;
        {
            QPainter sprite(&whole); sprite.setRenderHint(QPainter::Antialiasing); sprite.setRenderHint(QPainter::TextAntialiasing);
            scene::Fade::Level rest(true); std::swap(rest, bookShown_);
            drawBook(sprite, w, h, u, warm());
            std::swap(rest, bookShown_);
        }
        bookSpriteBounds_ = (bookImage_ | bookCaption_).adjusted(-spriteMargin, -spriteMargin, spriteMargin, spriteMargin);
        bookImage_ = imageBefore; bookCaption_ = captionBefore;
        textPass_ = textsBefore; panelPass_ = panelsBefore;
        bookSprite_ = whole.copy(QRectF(bookSpriteBounds_.topLeft() * ratio, bookSpriteBounds_.size() * ratio).toAlignedRect());
        bookSprite_.setDevicePixelRatio(ratio);
    }
    void drawMovingBook(QPainter& p)
    {
        if (bookSprite_.isNull()) return;
        p.save(); p.setOpacity(bookShown_.value()); p.drawImage(bookSpriteBounds_.topLeft(), bookSprite_); p.restore();
    }
    QRectF drawBook(QPainter& p, double w, double h, double u, QColor orange)
    {
        bookImage_ = bookCaption_ = QRectF();
        if (book_.isNull() || !bookShown_.shown()) return {};
        const auto book = state_.value(QStringLiteral("bookMoment")).toObject();
        const QRectF card(0, 0, w, h);
        // The caption has its own dark band between the photograph and the
        // queue cards, so its text does not lie on the photograph.
        const QFont titleFont = uiFont(u, UiMetrics::secondary, true), sourceFont = uiFont(u, UiMetrics::small);
        const QFontMetricsF titleMetrics(titleFont), sourceMetrics(sourceFont);
        const QString title = text(book, "title"), page = book.value(QStringLiteral("page")).toVariant().toString();
        const QString source = QStringLiteral("30 godina LARICS-a") + (page.isEmpty() ? QString() : QStringLiteral(", str. ") + page);
        using B = BookPhoto;
        const double bandHeight = B::padTop * u + titleMetrics.height() + B::lineGap * u + sourceMetrics.height() + B::padBottom * u;
        const double bandBottom = h - B::bottom * u, imageBottom = bandBottom - bandHeight - B::imageGap * u;
        const QSizeF imageSize = QSizeF(book_.size()).scaled(QSizeF(w * B::widthShare, std::max(1.0, imageBottom)), Qt::KeepAspectRatio);
        const QRectF destination((w - imageSize.width()) / 2, imageBottom - imageSize.height(), imageSize.width(), imageSize.height());
        p.save();
        p.setRenderHint(QPainter::SmoothPixmapTransform); p.drawImage(destination, book_);
        const double padX = B::padX * u;
        const double textWidth = std::max(titleMetrics.horizontalAdvance(title), sourceMetrics.horizontalAdvance(source)) + 2 * padX;
        const double bandWidth = std::min(std::max(destination.width(), textWidth), w - 2 * B::sideMargin * u);
        const QRectF band((w - bandWidth) / 2, bandBottom - bandHeight, bandWidth, bandHeight);
        recordPanel(QStringLiteral("stage.book.photo"), destination);
        drawPanel(p, QStringLiteral("stage.book"), band, orange, B::opacity);
        bookImage_ = destination; bookCaption_ = band;
        const QRectF titleRect(band.left() + padX, band.top() + B::padTop * u, band.width() - 2 * padX, titleMetrics.height());
        p.setPen(StageInk::bookTitle());
        drawFitted(p, QStringLiteral("book.title"), title, titleFont, titleRect, Qt::AlignCenter);
        p.setPen(StageInk::bookSource());
        drawFitted(p, QStringLiteral("book.source"), source, sourceFont,
                   QRectF(band.left() + padX, titleRect.bottom() + B::lineGap * u, band.width() - 2 * padX, sourceMetrics.height()), Qt::AlignCenter);
        p.restore();
        return card;
    }
    QPointer<CubeWidget> cube_;
    QPointer<scene::Scene> scene_;
    QPointer<party::Formations> formations_;
    // The act's keep-clear regions as read by the last scene frame, and each
    // performer's move out of them: its place, the time when it was last
    // placed, and the regions published then (clearShift).
    std::vector<party::KeepClear> keepClear_;
    // Performers keep keepClearGap pixels from the regions to be kept clear
    // when they move out of them, and are moved off the act's shown text at
    // once when they come closer than keepClearKept. keepClearSpring is the
    // rate per second of drawing a performer's offset back toward its mark
    // (scene::motion::springBack), at most keepClearDrift pixels per second
    // sideways and up or down; the field then moves the drawn-back place out
    // of every region within its reach, so a performer held off a region rests
    // just outside it at any frame rate.
    static constexpr double keepClearGap = 6, keepClearKept = 4, keepClearSpring = 3;
    static constexpr QPointF keepClearDrift{144, 360};
    // The delivery robot is not drawn smaller than this scale.
    static constexpr double smallestDelivery = .65;
    party::Formation marks_;
    bool marksActive_ = false;
    struct Clearing { QPointF offset; scene::motion::Follower motion; };
    mutable std::map<QString, Clearing> clearings_;
    // Each name tag placed in the last frame (fleetTag), as reported in
    // keepClear.tagAvoids.
    mutable std::set<QString> tags_;
    static constexpr QLatin1StringView tagSuffix{"-tag"};
    // Every performer's depth goes through it: a performer drawn with
    // frame.stand takes the side given by the floor points against another
    // such actor, and otherwise a performer changes sides of an overlapping
    // actor only beside it (scene::OverlapSides).
    scene::OverlapSides overlapSides_;
    QPointer<party::Commands> commands_;
    QPointer<QObject> fileCommands_, agentCommands_;   // owners of declared commands
    QFileSystemWatcher commandsWatcher_;
    QTimer commandsReload_, karaokeReport_;
    QString karaokeReported_;
    QJsonObject karaokeReportStatus_;
    QString commandsFile_, commandsError_, rulesFile_;
    int commandsDeclared_ = 0;
    QPointer<qtra::Des> des_;
    bool quitting_ = false;   // the application is about to quit (aboutToQuit)
    QHash<qint64, Run> runs_;
    qint64 runIds_ = 0;
    std::vector<Delivery> deliveries_;
    std::array<double, fleetSize> awaySince_{-1, -1, -1, -1}, backSince_{longAgo, longAgo, longAgo, longAgo};
    std::array<double, fleetSize> footprints_{};   // as published in each robot's attributes
    std::array<double, 3> footprintKey_{};         // the pane's width and height and the graphicsScale at their measurement
    quint64 footprintPublications_ = 0;
    int lastCarrier_ = 2, lastDeliveryKind_ = -1;   // MORUS, the cargo drone, takes the first delivery
    QString lastDeliveryText_;
    double lastDeliveryStart_ = longAgo, lastAnnounced_ = longAgo;
    quint64 cueToken_ = 0, countdownToken_ = 0, finaleToken_ = 0, photoToken_ = 0, photoWaiting_ = 0, transportToken_ = 0;
    QString transportJob_, photoKey_;
    qint64 photoExpires_ = 0;
    party::CommandCall countdownCall_;
    int jokeIndex_ = 0;
    double countdownStart_ = longAgo, countdownSeconds_ = 0;
    QString countdownFinale_;
    QPointer<RequestDesk> desk_;
    QPointer<QWidget> returnFocus_;
    QPointer<QProcess> toggleProcess_;
    QPointer<PlaybackIntentButton> playbackButton_;
#ifdef QTRA_WAYLAND_PRESENTATION
    qtra::WaylandPresentation playbackPresentation_;
#endif
    QPointer<QLabel> playbackStatus_;
    std::array<QPointer<QPushButton>, static_cast<std::size_t>(GuestShortcut::Count)> shortcutButtons_;
    QNetworkAccessManager artworkNetwork_{this}, controlNetwork_{this}, sourceLyricsNetwork_{this};
    QPointer<QTextBrowser> sourceLyricsText_;
    QPointer<QNetworkReply> sourceLyricsReply_;
    QJsonObject sourceLyricsTarget_, sourceLyricsPayload_;
    QString sourceLyricsBase_, sourceLyricsFile_, sourceLyricsRequestId_, sourceLyricsState_, sourceLyricsError_;
    QByteArray sourceLyricsBytes_;
    quint64 sourceLyricsGeneration_ = 0;
    bool sourceLyricsNeeded_ = false, sourceLyricsAttempted_ = false, sourceLyricsOverflow_ = false;
    QHash<QString, QPointer<QNetworkReply>> coverReads_; // covers being read, by address
    scene::Fade::Level coverShown_;                        // how far the song card's cover has come in
    QRectF coverRect_;                                     // the song card's cover rectangle, from the layer
    double coverCardOpacity_ = 1;                          // the song card's own strength there
    QHash<QString, QImage> queueSprites_;                  // the queue's cards rendered for their passage
    QImage bookSprite_;                                    // the photograph rendered for its fade
    QRectF bookSpriteBounds_;
    // The elements left out of the cached layer when it was last drawn, for
    // the frame to draw (drawQueuePassage), and the number of queue sprites
    // drawn by the last frame.
    std::array<Mover, moverCount> movers_;                 // the moving elements (initMovers)
    int passageSprites_ = 0;
    QString restKey_;                                      // which moving elements were at rest when the layer was drawn
    QHash<QString, qint64> coverRetryAt_;                  // when a cover whose read failed may be read again
    QCache<QString, QImage> artworkCache_{Cover::besidesAhead};  // its limit follows the songs ahead (readCoversAhead)
    QSet<QString> coversAhead_;                                   // the covers of the songs ahead, as listed by the service
    QImage artwork_;
    QString artworkUrl_, artworkError_;
    qint64 playbackRefreshAfter_ = 0;
    bool lyricsMode_ = false;
    QJsonArray queuePreview_;
    // The queue's cards before its last change, when it came, and whether
    // the stage has read a queue yet (QueueStrip's passage).
    QJsonArray queueBefore_;
    double queueChanged_ = longAgo;
    bool queueKnown_ = false;
    QString trackClockKey_;
    double trackClockPosition_ = 0, trackClockStamp_ = 0, trackClockDuration_ = 0;
    bool trackClockKnown_ = false, trackClockPlaying_ = false, trackClockTrusted_ = false;
    DjCursorScope* cursorScope_ = nullptr;
    StageToolTip* toolTip_ = nullptr;   // the window's one tooltip, for every widget in it
    QString originalTitle_, stateFile_, adminTokenFile_, fileError_, qrPath_, bookPath_, lastTrack_, lastRequest_, effectError_;
    QHash<QString, bool> effectBefore_;
    QJsonObject state_, karaokeGeometry_, windowToggle_;
    // The console kept by the previous generation, until the desk takes it.
    QJsonObject resumeConsole_;
    // Writes the handover entry while this generation is installed; the
    // stage's configuration also changes outside runs, as the guest types.
    QTimer keepHandover_;
    QString windowToggleError_;
    QByteArray bytes_;
    QImage qr_, book_;
    QElapsedTimer clock_;
    QTimer frame_, poll_;
    QAction *requestAction_ = nullptr, *fullAction_ = nullptr, *escapeAction_ = nullptr, *spotifyAction_ = nullptr, *returnAction_ = nullptr, *playbackAction_ = nullptr;
    QAction *previousAction_ = nullptr, *nextAction_ = nullptr, *lyricsAction_ = nullptr;
    QRectF requestRect_, qrBounds_, playingBounds_, bookImage_, bookCaption_;
    double playingUnit_ = 1;           // the card's own layout unit, smaller in an act's place
    std::vector<QRectF> covers_;       // where the act covers the stage's panels (Formation::covers), kept while they fade back
    scene::Fade::Level covered_; // how far the act's cover has faded in
    QElapsedTimer coverClock_;
    scene::Fade::Transition coverTransition_;
    qint64 coverFrame_ = 0;
    // The stage's waits (scene::Fade::Wait): the playback controls' wait while
    // Spotify's state is being confirmed, and the lyrics card's wait while its
    // lines or their clock are not there yet.
    ShownWait playbackWait_;
    scene::Fade::Wait lyricsWait_;
    QElapsedTimer waitClock_;
    QElapsedTimer ticked_;   // since the last tick, from a cube frame or the timer
    QElapsedTimer stepped_;  // since the last step of the scene's frame clock
    quint64 ticks_ = 0, frameTicks_ = 0; // every tick, and those on the scene's frame clock
    bool repaintDue_ = false, controlsDue_ = false; // a repaint, and the controls' update, waiting for the next frame
    QString lyricsWaitLabel_, lyricsWaitReason_, lyricsWaitHint_; // the lyrics card's wait texts, kept while the wait fades out
    int lyricsWaitHintLines_ = 1;
    scene::Fade::Level lyricsContent_; // how far the lyrics card's content has come in since it arrived
    scene::Fade::Level lyricsCard_;    // how far the lyrics card has come in as the screen opened
    scene::Fade::Level lyricsLeaving_; // how much of the content shown before a change remains
    QImage lyricsLeavingImage_;        // that content, without the card's panel
    QRectF lyricsLeavingAt_;
    bool lyricsImaging_ = false;       // drawing the card into lyricsLeavingImage_, not onto the screen
    QString lyricsContentKey_;         // the key of that content: the card and the occurrence
    QRectF songCard_;                  // where the act keeps a place for the song card (Formation::songCard)
    QStringList faintControls_;        // the control buttons drawn faint over the act
    static constexpr double faintControlOpacity = .08;
    // Fitted text by name, as last drawn: the overlay's state layer and its
    // time-driven parts are painted at different times, so each keeps its own.
    QMap<QString, QJsonObject> layerText_, animatedText_;
    QMap<QString, QJsonObject>* textPass_ = &layerText_;
    // The panels drawn by each pass (drawPanel) and published by the stage
    // (panelRegions), and the widgets shown over the set (overSet).
    std::vector<party::KeepClear> layerPanels_, animatedPanels_;
    std::vector<party::KeepClear>* panelPass_ = &layerPanels_;
    std::vector<QPointer<QWidget>> overSet_;
    QSet<QString> seenCues_;
    Cue cue_;
    double cueStart_ = 0, lastExternalCue_ = longAgo, nextAside_ = CaptionTime::firstAside;
    int effectIndex_ = 0;
    double nextEffectCheck_ = 0;
    std::size_t aside_ = 0;
    quint64 paints_ = 0;
    double paintMs_ = 0;               // the overlay's paint time, averaged with paintTimingWeight per paint
    static constexpr double paintTimingWeight = .1;
    QRegion animated_;
    QImage layer_;
    scene::Fade::Level bookShown_;   // how far the photograph has faded in
    QElapsedTimer bookClock_;
    bool layerDirty_ = true;
    int progressPixels_ = -1;
    quint64 layerPaints_ = 0;
    bool menuWasVisible_ = true, statusWasVisible_ = true;
};

QPointer<PartyStage> stage;
// QTRA_KEEP lists the fields that agentctl compares before and after a change
// to the host (module_handover.h): from the handover, the composer's identity
// (equal) and draft revision (the same or larger); from the status, the
// controller's problems (equal), its steps (the same or larger) and the kinds
// of region kept clear by each performer (equal).
QTRA_KEEP(R"({"requests": [
    {"request": {"handover": true},
     "fields": {"composerDraft.composerId": "equal", "composerDraft.draftRevision": "rising"}},
    {"request": {"status": true},
     "fields": {"des.problems": "equal", "des.steps": "rising", "keepClear.avoids.*": "equal"}}]})");
// The commands declared last by the DJ agent through a run request; a new
// generation declares them again.
QJsonArray agentCommands;
constexpr const char* descriptorName = "LARICS / LYRICS party stage";
module_handover::Keeper keeper;
// Returns the fields of a run request that bring a new generation up in this
// generation's state (module_handover.h).
QJsonObject handover()
{
    QJsonObject configuration{{QStringLiteral("stateFile"), stage->stateFile_},
        {QStringLiteral("windowToggle"), stage->windowToggle_},
        {QStringLiteral("commandsFile"), stage->commandsFile_},
        {QStringLiteral("panel"), stage->desk_ && stage->desk_->isVisible()},
        {QStringLiteral("fullscreen"), stage->cube_->window()->isFullScreen()},
        {QStringLiteral("lyricsMode"), stage->lyricsMode_}};
    const QString base = stage->property("requestBaseUrl").toString();
    if (!base.isEmpty()) configuration.insert(QStringLiteral("requestBaseUrl"), base);
    // A rule file given by a request; without it, a new generation would make
    // the controller read the file beside the commands file instead. The rules
    // themselves, the file's and the agent's, stay in the controller.
    if (!stage->rulesFile_.isEmpty()) configuration.insert(QStringLiteral("rulesFile"), stage->rulesFile_);
    const QJsonObject draft = stage->composerDraft();
    if (!draft.isEmpty()) configuration.insert(QStringLiteral("composerDraft"), draft);
    if (!agentCommands.isEmpty()) configuration.insert(QStringLiteral("commands"), agentCommands);
    const QJsonObject console = stage->desk_ ? stage->desk_->consoleState() : stage->resumeConsole_;
    if (!console.isEmpty()) configuration.insert(QStringLiteral("console"), console);
    return configuration;
}
void release(const RuntimeAgentHost* host)
{
    if (!host || host->abi_version != RUNTIME_AGENT_ABI) return;
    // The descriptor declares the gui executor, and the host runs and releases
    // the module only there, so the module's widgets are built and deleted on
    // the GUI thread and not inside the cube's paint.
    if (!stage) { drawing.owner = nullptr; host->complete_json(host->invocation_context, "{\"removed\":false}"); return; }
    keeper.writeLast(handover());
    delete stage.data();
    module_handover::markReleased(host, descriptorName);
    drawing.owner = nullptr;
    host->complete_json(host->invocation_context, "{\"removed\":true}");
}
void run(const RuntimeAgentHost* host)
{
    if (!host || host->abi_version != RUNTIME_AGENT_ABI) return;
    QJsonObject request = module_handover::request(host);
    // A status request only reads (module_handover.h): it does not mark the
    // generation installed or write the handover entry.
    if (request.value(QStringLiteral("status")).toBool()) {
        module_handover::complete(host, stage ? stage->status() : QJsonObject{{QStringLiteral("active"), false}}); return;
    }
    keeper.attach(host, descriptorName);
    if (request.value(QStringLiteral("handover")).toBool()) {
        module_handover::complete(host, stage ? handover() : module_handover::handed(host, descriptorName)); return;
    }
    auto* cube = static_cast<CubeWidget*>(host->find_qobject(host->agent_context, "cubeView"));
    if (request.value(QStringLiteral("restore")).toBool()) { release(host); return; }
    // A generation coming up uses the previous generation's handover as
    // defaults under the request's own fields.
    const bool comingUp = !stage;
    if (comingUp) request = module_handover::withHandover(module_handover::handed(host, descriptorName), request);
    const bool composerRpc = request.value(QStringLiteral("getComposerDraft")).toBool() || request.contains(QStringLiteral("setSearchIntent"));
    if (composerRpc && (!stage || stage->composerDraft().isEmpty())) {
        host->fail(host->invocation_context, "Party stage editor is inactive; configure the stage before composer control.");
        return;
    }
    if (!cube) { host->fail(host->invocation_context, "cubeView was not found"); return; }
    if (!stage && cube->findChild<QWidget*>(QStringLiteral("partyStage"), Qt::FindDirectChildrenOnly)) {
        host->fail(host->invocation_context, "Release the previous party stage module first"); return;
    }
    // The caller gives the service's state file, and the stage does not have a
    // default location of its own. A later generation takes the file from the
    // handover.
    if (!stage && text(request, "stateFile").isEmpty()) {
        host->fail(host->invocation_context, "Party stage needs stateFile, the path of the service's published state, to start.");
        return;
    }
    if (!stage) stage = new PartyStage(cube, text(request, "stateFile"),
        text(request, "requestBaseUrl"), request.value(QStringLiteral("console")).toObject());
    else if (request.contains(QStringLiteral("stateFile"))) stage->setStateFile(text(request, "stateFile"));
    if (request.contains(QStringLiteral("state"))) stage->applyState(request.value(QStringLiteral("state")).toObject());
    if (request.contains(QStringLiteral("requestBaseUrl"))) stage->setRequestBaseUrl(text(request, "requestBaseUrl"));
    if (request.contains(QStringLiteral("windowToggle"))) stage->configureWindowToggle(request.value(QStringLiteral("windowToggle")).toObject());
    // An explicit rule file goes first, so a commands file in the same request
    // does not make the engine read the file beside it before this one.
    if (request.contains(QStringLiteral("rulesFile"))) stage->setRulesFile(text(request, "rulesFile"));
    if (request.contains(QStringLiteral("commandsFile"))) stage->setCommandsFile(text(request, "commandsFile"));
    // The agent's overlay: "rules" holds the rules by key, "sets" the sets
    // they expand over, as in the rule file.
    QJsonObject rulesEdit;
    if (request.value(QStringLiteral("rules")).isObject()) {
        QJsonObject document{{QStringLiteral("rules"), request.value(QStringLiteral("rules"))}};
        if (request.value(QStringLiteral("sets")).isObject()) document.insert(QStringLiteral("sets"), request.value(QStringLiteral("sets")));
        rulesEdit = stage->setAgentRules(document);
    }
    QString commandsProblem;
    if (request.value(QStringLiteral("commands")).isArray()) {
        agentCommands = request.value(QStringLiteral("commands")).toArray();
        commandsProblem = stage->setAgentCommands(agentCommands);
    }
    qint64 commandJob = -1;
    if (request.value(QStringLiteral("runCommand")).isString())
        commandJob = stage->runCommandLine(text(request, "runCommand"), text(request, "sender"));
    if (request.contains(QStringLiteral("composerDraft"))) stage->restoreComposerDraft(request.value(QStringLiteral("composerDraft")).toObject());
    if (request.value(QStringLiteral("lyricsMode")).isBool()) stage->setLyricsMode(request.value(QStringLiteral("lyricsMode")).toBool());
    if (request.contains(QStringLiteral("panel"))) stage->showRequests(request.value(QStringLiteral("panel")).toBool());
    if (request.contains(QStringLiteral("fullscreen"))) {
        request.value(QStringLiteral("fullscreen")).toBool() ? cube->window()->showFullScreen() : cube->window()->showNormal();
    }
    module_handover::markInstalled(host, descriptorName);
    if (comingUp) {
        QObject::connect(&stage->keepHandover_, &QTimer::timeout, stage, [] { if (stage) keeper.write(handover()); });
        stage->keepHandover_.start(500);
    }
    keeper.write(handover());
    QJsonObject intentResult;
    if (request.contains(QStringLiteral("setSearchIntent"))) intentResult = stage->setSearchIntent(request.value(QStringLiteral("setSearchIntent")).toObject());
    QJsonObject result = stage->status();
    if (request.value(QStringLiteral("desModel")).toBool()) result.insert(QStringLiteral("desModel"), stage->desModel());
    if (!rulesEdit.isEmpty()) result.insert(QStringLiteral("rulesEdit"), rulesEdit);
    if (!commandsProblem.isEmpty()) result.insert(QStringLiteral("commandsError"), commandsProblem);
    if (commandJob >= 0) result.insert(QStringLiteral("commandJob"), commandJob);
    if (!intentResult.isEmpty()) result.insert(QStringLiteral("searchIntentResult"), intentResult);
    if (request.value(QStringLiteral("getComposerDraft")).toBool()) result.insert(QStringLiteral("composerDraft"), stage->composerDraft());
    host->complete_json(host->invocation_context, QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
}
void selected(const RuntimeAgentHost* host) noexcept
{
    keeper.attach(host, descriptorName);
    module_handover::markInstalled(host, descriptorName);
    if (stage) {
        stage->layerDirty_ = true;
        stage->update();
        stage->cube_->update();
        stage->cube_->window()->update();
    }
}
qtra::drawing::Runtime drawing{nullptr, drawStageFrame, run, release, selected};
using Generation = qtra::drawing::Generation<drawing, drawStageFrame>;
const RuntimeAgentSnippet descriptor{RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), descriptorName,
                                     Generation::run, Generation::release, "gui", &Generation::replacement};
} // namespace
extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init() { return &descriptor; }
