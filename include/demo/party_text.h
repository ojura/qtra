#pragma once

// One rule for every text box on the party stage. Text takes the largest size,
// from its design size down to a minimum, at which it fits its box in at most a
// given number of lines. Text that does not fit even at the minimum size is cut
// at a whole word and ends with "…"; a single word longer than a line is cut
// inside the word. The same layout measures the text and draws it, so what is
// drawn is what was measured, and a Fit says whether it stayed inside its box.
// Formats can set parts of the text apart, such as a key in bold and colour
// before what it does; they take part in the measuring as well.
//
// Used by the stage overlay, the desk's labels and Magic box rows, the scene's
// name tags and the dance's signs. All of them run on the GUI thread.
#include <QFont>
#include <QFontMetricsF>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QPainter>
#include <QRectF>
#include <QString>
#include <QStringList>
#include <QTextLayout>
#include <QTextOption>

#include <algorithm>
#include <cmath>
#include <memory>

namespace party_text {

struct Fit {
    QString text;                    // as drawn: the whole text, or cut and ending in "…"
    QFont font;                      // at the size chosen
    QRectF box;                      // the box the text was fitted to
    QRectF bounds;                   // the laid-out lines' extent
    int alignment = Qt::AlignCenter;
    double gap = 0;                  // extra space between lines
    int lines = 0;
    bool shortened = false;          // words were cut
    bool fits = true;                // the lines stay inside the box
    QList<QTextLayout::FormatRange> formats;  // over `text`, cut to its length
};

namespace detail {

inline QTextOption option(int alignment)
{
    QTextOption result(Qt::Alignment(alignment) & Qt::AlignHorizontal_Mask);
    result.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    return result;
}

struct Extent { int lines = 0; double width = 0, height = 0; };

// Formats limited to a text's length. A range that runs past a cut covers the
// "…" that ends it, so the ellipsis belongs to the part that was cut.
inline QList<QTextLayout::FormatRange> within(const QList<QTextLayout::FormatRange>& formats, qsizetype length)
{
    QList<QTextLayout::FormatRange> result;
    for (auto range : formats) {
        if (range.start >= length || range.length <= 0) continue;
        range.length = int(std::min<qsizetype>(range.length, length - range.start));
        result.append(range);
    }
    return result;
}

// Lays the text out in lines as wide as the box. Line breaks in the text stay.
inline Extent measure(const QString& text, const QFont& font, double width, int alignment, double gap,
                      const QList<QTextLayout::FormatRange>& formats = {})
{
    QTextLayout layout(text, font);
    layout.setTextOption(option(alignment));
    if (!formats.isEmpty()) layout.setFormats(within(formats, text.size()));
    layout.beginLayout();
    Extent extent; double y = 0;
    for (QTextLine line = layout.createLine(); line.isValid(); line = layout.createLine()) {
        line.setLineWidth(width); line.setPosition(QPointF(0, y));
        y += line.height() + gap; extent.width = std::max(extent.width, line.naturalTextWidth()); ++extent.lines;
    }
    layout.endLayout();
    extent.height = std::max(0.0, y - gap);
    return extent;
}

inline QFont sized(const QFont& base, int pixels) { QFont font(base); font.setPixelSize(pixels); return font; }

// A cut ends on a word, without the spaces and the joining punctuation before it.
inline QString ended(QString text)
{
    while (!text.isEmpty() && (text.back().isSpace() || QStringLiteral(",;:-–").contains(text.back()))) text.chop(1);
    return text + QStringLiteral("…");
}

} // namespace detail

// Fits text into a box. `alignment` places the lines in the box (horizontal and
// vertical flags); `maxLines` and `minimumPixels` bound the wrapping and the
// shrinking; `gap` adds space between lines; `formats` apply to ranges of the
// text, measured and drawn alike.
inline Fit fit(const QString& source, const QFont& base, const QRectF& box, int alignment, int maxLines, double minimumPixels,
               double gap = 0, const QList<QTextLayout::FormatRange>& formats = {})
{
    // Measuring costs a few layouts, and the overlay repaints the same boxes,
    // so recent fits are kept. The key holds everything a fit depends on. Each
    // thread keeps its own, so text can be fitted on a worker thread that
    // paints an image while the GUI thread fits its own.
    static thread_local QHash<QString, Fit> recent;
    QString key = source + QChar(0) + base.toString() + QStringLiteral("|%1|%2|%3|%4|%5|%6|%7|%8|%9")
        .arg(base.pixelSize()).arg(box.x()).arg(box.y()).arg(box.width()).arg(box.height())
        .arg(alignment).arg(maxLines).arg(minimumPixels).arg(gap);
    for (const auto& range : formats) {
        key += QStringLiteral("|%1+%2:%3:%4:%5").arg(range.start).arg(range.length).arg(range.format.fontWeight())
            .arg(range.format.fontItalic()).arg(range.format.foreground().color().rgba());
    }
    if (const auto found = recent.constFind(key); found != recent.constEnd()) return *found;

    Fit result; result.box = box; result.alignment = alignment; result.gap = gap;
    QString text = source; text.replace(QLatin1Char('\n'), QChar::LineSeparator);
    const double width = std::max(1.0, box.width());
    maxLines = std::max(1, maxLines);
    const int top = std::max(1, base.pixelSize() > 0 ? base.pixelSize() : qRound(QFontMetricsF(base).height()));
    const int bottom = std::clamp(int(std::ceil(minimumPixels)), 1, top);
    const auto fitsAt = [&](int pixels, const QString& candidate) {
        const auto extent = detail::measure(candidate, detail::sized(base, pixels), width, alignment, gap, formats);
        return extent.lines <= maxLines && extent.height <= box.height() + .5;
    };

    // The largest size that fits. Fitting is monotonic in the size, so the
    // search halves the range between the minimum and the design size.
    int best = -1;
    if (fitsAt(top, text)) best = top;
    else for (int low = bottom, high = top - 1; low <= high;) {
        const int middle = (low + high) / 2;
        if (fitsAt(middle, text)) { best = middle; low = middle + 1; } else high = middle - 1;
    }
    if (best > 0) {
        result.font = detail::sized(base, best); result.text = text;
    } else {
        // At the minimum size, keep the most whole words that still fit, then
        // end with "…". Words are separated by spaces; line breaks stay inside.
        // A cut keeps the text before it as it was, spacing included, so
        // formats still cover the same characters.
        result.font = detail::sized(base, bottom); result.shortened = true;
        QList<qsizetype> ends;      // where each word ends
        for (qsizetype i = 0; i < text.size(); ++i)
            if (text[i] != QLatin1Char(' ') && (i + 1 == text.size() || text[i + 1] == QLatin1Char(' '))) ends.append(i + 1);
        const auto prefix = [&](int count) { return detail::ended(text.left(ends[count - 1])); };
        int kept = 0;
        for (int low = 1, high = int(ends.size()) - 1; low <= high;) {
            const int middle = (low + high) / 2;
            if (fitsAt(bottom, prefix(middle))) { kept = middle; low = middle + 1; } else high = middle - 1;
        }
        if (kept > 0) result.text = prefix(kept);
        else {
            // Not even the first word fits: cut inside it.
            int characters = 0;
            for (int low = 1, high = int(text.size()) - 1; low <= high;) {
                const int middle = (low + high) / 2;
                if (fitsAt(bottom, detail::ended(text.left(middle)))) { characters = middle; low = middle + 1; } else high = middle - 1;
            }
            result.text = characters > 0 ? detail::ended(text.left(characters)) : QStringLiteral("…");
        }
    }

    result.formats = detail::within(formats, result.text.size());
    const auto extent = detail::measure(result.text, result.font, width, alignment, gap, result.formats);
    result.lines = extent.lines;
    const double y = (alignment & Qt::AlignBottom) ? box.bottom() - extent.height
        : (alignment & Qt::AlignVCenter) ? box.center().y() - extent.height / 2 : box.top();
    const double x = (alignment & Qt::AlignHCenter) ? box.center().x() - extent.width / 2
        : (alignment & Qt::AlignRight) ? box.right() - extent.width : box.left();
    result.bounds = QRectF(x, y, extent.width, extent.height);
    result.fits = extent.lines <= maxLines && extent.height <= box.height() + .5 && extent.width <= box.width() + .5;
    if (recent.size() > 512) recent.clear();
    recent.insert(key, result);
    return result;
}

// The fitted text laid out at its place in the box, for drawing it or asking
// where a character is. Drawing uses the painter's pen where the formats set no
// colour. `formats` replace the fit's own, for colours that change while the
// text stays, such as sung syllables.
inline std::unique_ptr<QTextLayout> layout(const Fit& fit, const QList<QTextLayout::FormatRange>& formats = {})
{
    auto result = std::make_unique<QTextLayout>(fit.text, fit.font);
    result->setTextOption(detail::option(fit.alignment));
    if (!formats.isEmpty()) result->setFormats(detail::within(formats, fit.text.size()));
    else if (!fit.formats.isEmpty()) result->setFormats(fit.formats);
    result->beginLayout();
    double y = fit.bounds.top();
    for (QTextLine line = result->createLine(); line.isValid(); line = result->createLine()) {
        line.setLineWidth(std::max(1.0, fit.box.width())); line.setPosition(QPointF(fit.box.left(), y));
        y += line.height() + fit.gap;
    }
    result->endLayout();
    return result;
}

inline void draw(QPainter& painter, const Fit& fit) { layout(fit)->draw(&painter, QPointF()); }

// The fitted lines joined by line breaks, for a widget that wraps text itself.
inline QString lines(const Fit& fit)
{
    QStringList result;
    const auto laid = layout(fit);
    for (int i = 0; i < laid->lineCount(); ++i) {
        const QTextLine line = laid->lineAt(i);
        result << fit.text.mid(line.textStart(), line.textLength()).trimmed();
    }
    return result.join(QLatin1Char('\n'));
}

// How a fit came out, for a module's status: the box, the lines' extent, the
// size chosen, the line count, whether words were cut and whether it fits.
inline QJsonObject record(const Fit& fit)
{
    const auto rect = [](const QRectF& r) { return QJsonArray{r.x(), r.y(), r.width(), r.height()}; };
    return {{QStringLiteral("box"), rect(fit.box)}, {QStringLiteral("bounds"), rect(fit.bounds)},
            {QStringLiteral("pixels"), fit.font.pixelSize()}, {QStringLiteral("lines"), fit.lines},
            {QStringLiteral("shortened"), fit.shortened}, {QStringLiteral("fits"), fit.fits}};
}

} // namespace party_text
