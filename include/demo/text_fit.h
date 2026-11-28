#pragma once

// Every text box drawn by the scene and by the booth's stage follows the one
// rule implemented here. Text takes the largest size, between its design size
// and a minimum, that lets it fit its box in at most a given number of lines.
// Text that does not fit even at the minimum size is cut at a whole word and
// ends with "…"; a single word longer than a line is cut inside the word.
// Text that wraps keeps the size and the line count of its fit. Its lines
// break at the ends of sentences wherever that keeps the size and the line
// count, and otherwise in a slight comb: each line a little longer than the
// next or, when the words come closer to that, a little shorter (an inverse
// comb), so the lines are neither cut to one length nor left with one word on
// the last. The same layout measures the text and draws it, so the drawn text
// matches the measured one, and a Fit records whether the text stayed inside
// its box. Formats can set parts of the text apart, such as a key in bold and
// colour before the description of its action, and the formats are measured
// as well.
//
// The stage overlay, the desk's labels and Magic box rows, the scene's name
// tags, the dance's signs and the board of a discrete-event controller
// (booth/stage/des_board.h) use it. Most of them run on the GUI thread; the
// board also fits text on worker threads, where it paints images.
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

namespace text_fit {

// Converts a box to the [x, y, width, height] array used in the modules'
// status, and back.
inline QJsonArray rectJson(const QRectF& r) { return QJsonArray{r.x(), r.y(), r.width(), r.height()}; }
inline QRectF rectFromJson(const QJsonArray& a)
{
    return a.size() == 4 ? QRectF(a[0].toDouble(), a[1].toDouble(), a[2].toDouble(), a[3].toDouble()) : QRectF();
}

struct Fit {
    QString text;                    // as drawn: the whole text, or cut and ending in "…"; a space
                                     // where a line was made to break is a line separator
    QFont font;                      // at the size chosen
    QRectF box;                      // the box given to fit()
    QRectF bounds;                   // the laid-out lines' extent
    int alignment = Qt::AlignCenter;
    double gap = 0;                  // extra space between lines
    int lines = 0;
    int sentenceBreaks = 0;          // lines that end where a sentence ends
    int comb = 0;                    // the lines' shape: 1 a comb (each line longer than the next),
                                     // -1 an inverse comb, 0 even (one line, or too little room to step)
    bool shortened = false;          // words were cut
    bool fits = true;                // the lines stay inside the box
    QList<QTextLayout::FormatRange> formats;  // over `text`, cut to its length
};

// A width or height beyond the reach of any text: a box this large does not
// limit a fit, and a line laid out without a width limit gets this width.
inline constexpr double unbounded = 1e7;

namespace detail {

// A fitted line may run this many pixels over its box and still fit; two
// raggedness scores this close are equal.
inline constexpr double slack = .5, tiny = 1e-9;

// The target difference in length between a wrapped text's first line and
// its last, as a share of the box width and spread evenly over the lines
// between them. The first line aims to be longer than the last by this much,
// or shorter: a slight comb, so a block of lines does not look cut to equal
// length. The step is smaller when the lines are too full to step by that
// much.
inline constexpr double combSpread = .12;

inline QTextOption option(int alignment)
{
    QTextOption result(Qt::Alignment(alignment) & Qt::AlignHorizontal_Mask);
    result.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    return result;
}

struct Extent { int lines = 0; double width = 0, height = 0; };

// Returns the formats limited to a text's length. A range that runs past a
// cut covers the "…" at the end, so the ellipsis gets the format of the part
// that was cut.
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


// Returns whether a sentence ends at the gap between `before` (the word ending
// there) and `after` (the word starting after it): the word ends in ".", "!",
// "?" or "…", before any closing quotes or brackets, and the next word starts
// with a capital, after any opening quotes or brackets. A full stop after a
// number or a single letter ends an ordinal ("21. studenoga") or an initial,
// not a sentence.
inline bool endsSentence(QStringView before, QStringView after)
{
    const QString closers = QStringLiteral(")]}»\"'”’"), openers = QStringLiteral("([{«\"'„“‘");
    while (!before.isEmpty() && closers.contains(before.back())) before.chop(1);
    while (!after.isEmpty() && openers.contains(after.front())) after = after.mid(1);
    if (before.isEmpty() || after.isEmpty() || !after.front().isUpper()) return false;
    const QChar last = before.back();
    if (last == QLatin1Char('.')) {
        const QStringView stem = before.chopped(1);
        if (stem.isEmpty() || stem.size() == 1) return false;
        return !std::all_of(stem.begin(), stem.end(), [](QChar c) { return c.isDigit(); });
    }
    return QStringLiteral("!?…").contains(last);
}

// Chooses where a text that fits in `lines` lines breaks, keeping that count:
// first as many breaks as possible where a sentence ends, then the lines closest
// to a slight comb (the least sum of squared differences from widths that step
// down by combSpread of the box over all the lines), or to an inverse comb when
// the words come closer to that; a comb when both are as close. Returns the text
// with each chosen space made a line separator, the count of sentence breaks and
// the shape, or an empty text when a layout with that line count is not found.
// Line breaks already in the text stay; a text with an empty line keeps its
// layout.
struct Breaks { QString text; int sentences = 0; int comb = 0; };
inline Breaks rebreak(const QString& text, const QFont& font, double width, const QList<QTextLayout::FormatRange>& formats,
                      int lines)
{
    const auto gapChar = [](QChar c) { return c == QLatin1Char(' ') || c == QChar::LineSeparator; };
    struct Word { qsizetype start, end; };
    QList<Word> words; QList<bool> forced;   // forced[k]: the text breaks after word k
    for (qsizetype i = 0; i < text.size();) {
        if (gapChar(text[i])) {
            if (words.isEmpty()) return {};
            int separators = 0; qsizetype j = i;
            for (; j < text.size() && gapChar(text[j]); ++j) separators += text[j] == QChar::LineSeparator;
            if (separators > 1 || j == text.size()) return {};
            forced.append(separators == 1); i = j;
        } else {
            qsizetype j = i; while (j < text.size() && !gapChar(text[j])) ++j;
            words.append({i, j}); i = j;
        }
    }
    const int count = int(words.size());
    if (count < 2 || lines < 2 || lines > count) return {};

    // The start position of each character, from the text laid out as one line
    // with its formats, so a line's width is the distance from its first word
    // to its last.
    QString flat = text; flat.replace(QChar::LineSeparator, QLatin1Char(' '));
    QTextLayout layout(flat, font);
    QTextOption one; one.setWrapMode(QTextOption::NoWrap); layout.setTextOption(one);
    if (!formats.isEmpty()) layout.setFormats(within(formats, flat.size()));
    layout.beginLayout();
    QTextLine line = layout.createLine();
    if (!line.isValid()) { layout.endLayout(); return {}; }
    line.setLineWidth(unbounded);
    layout.endLayout();
    const auto x = [&](qsizetype position) { return line.cursorToX(int(position)); };

    QList<bool> sentence(count - 1);
    for (int k = 0; k + 1 < count; ++k)
        sentence[k] = endsSentence(QStringView(text).mid(words[k].start, words[k].end - words[k].start),
                                   QStringView(text).mid(words[k + 1].start, words[k + 1].end - words[k + 1].start));

    // The target widths of the lines: their mean, from the text's width without
    // the spaces taken by the breaks, and a step from line to line that spreads
    // combSpread of the box over them, smaller when the first line would not
    // fit.
    const double total = x(words[count - 1].end) - x(words[0].start);
    double inWords = 0;
    for (const Word& word : words) inWords += x(word.end) - x(word.start);
    const double mean = (total - (total - inWords) / (count - 1) * (lines - 1)) / lines;
    const double spread = std::clamp(2 * (width - mean), 0.0, combSpread * width);
    const auto aim = [&](int l, int comb) { return mean + comb * spread * (.5 - double(l - 1) / (lines - 1)); };

    // best[l][k]: the best l lines that end after word k. A cost is the count of
    // sentence breaks, more being better, then the squared distance of each
    // line's width from its aim, less being better.
    struct Cost { int sentences = -1; double ragged = 0; int from = -1; };
    const auto better = [](const Cost& a, const Cost& b) {
        if (b.sentences < 0) return a.sentences >= 0;
        if (a.sentences < 0) return false;
        return a.sentences != b.sentences ? a.sentences > b.sentences : a.ragged < b.ragged - tiny;
    };
    using Table = QList<QList<Cost>>;
    const auto solve = [&](int comb) {
        Table best(lines + 1, QList<Cost>(count));
        for (int l = 1; l <= lines; ++l) {
            for (int k = l - 1; k < count; ++k) {
                if (k + 1 < count && l == lines) continue;      // the last line ends the text
                // This line holds words j..k. It may not run past a line break
                // forced by the text, so every forced break ends a line.
                for (int j = k; j >= l - 1; --j) {
                    if (j < k && forced[j]) break;
                    const double used = x(words[k].end) - x(words[j].start);
                    if (used > width + slack) break;
                    Cost cost;
                    if (l == 1) { if (j != 0) continue; cost.sentences = 0; }
                    else {
                        const Cost& before = best[l - 1][j - 1];
                        if (before.sentences < 0) continue;
                        cost.sentences = before.sentences + (sentence[j - 1] ? 1 : 0);
                        cost.ragged = before.ragged;
                    }
                    const double off = used - aim(l, comb);
                    cost.ragged += off * off; cost.from = j;
                    if (better(cost, best[l][k])) best[l][k] = cost;
                }
            }
        }
        return best;
    };
    int comb = spread > tiny ? 1 : 0;
    Table best = solve(comb);
    if (comb != 0) {
        Table inverse = solve(-1);
        if (better(inverse[lines][count - 1], best[lines][count - 1])) { best = std::move(inverse); comb = -1; }
    }
    const Cost& last = best[lines][count - 1];
    if (last.sentences < 0) return {};
    Breaks result; result.text = text; result.sentences = last.sentences; result.comb = comb;
    for (int l = lines, k = count - 1; l > 1; --l) {
        const int j = best[l][k].from;
        const qsizetype space = words[j - 1].end;               // the gap after word j - 1
        if (!forced[j - 1]) result.text[space] = QChar::LineSeparator;
        k = j - 1;
    }
    return result;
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
    // so recent fits are kept. The key contains every input of the fit. Each
    // thread keeps its own cache, so text can be fitted on a worker thread that
    // paints an image while the GUI thread fits its own text.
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
        return extent.lines <= maxLines && extent.height <= box.height() + detail::slack;
    };

    // Find the largest size that fits. Fitting is monotonic in the size, so a
    // binary search halves the range between the minimum and the design size.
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
            // When even the first word does not fit, cut inside it.
            int characters = 0;
            for (int low = 1, high = int(text.size()) - 1; low <= high;) {
                const int middle = (low + high) / 2;
                if (fitsAt(bottom, detail::ended(text.left(middle)))) { characters = middle; low = middle + 1; } else high = middle - 1;
            }
            result.text = characters > 0 ? detail::ended(text.left(characters)) : QStringLiteral("…");
        }
    }

    result.formats = detail::within(formats, result.text.size());
    auto extent = detail::measure(result.text, result.font, width, alignment, gap, result.formats);
    if (!result.shortened && extent.lines > 1) {
        // Same size, same line count: break where sentences end, then in a slight comb.
        // The chosen breaks are kept only if the text laid out with them has as
        // many lines and stays inside the box.
        const auto breaks = detail::rebreak(result.text, result.font, width, result.formats, extent.lines);
        if (breaks.text == result.text) {   // only the text's own breaks
            result.sentenceBreaks = breaks.sentences; result.comb = breaks.comb;
        }
        else if (!breaks.text.isEmpty()) {
            const auto rebroken = detail::measure(breaks.text, result.font, width, alignment, gap, result.formats);
            if (rebroken.lines == extent.lines && rebroken.height <= box.height() + detail::slack && rebroken.width <= width + detail::slack) {
                result.text = breaks.text; result.sentenceBreaks = breaks.sentences; result.comb = breaks.comb;
                extent = rebroken;
            }
        }
    }
    result.lines = extent.lines;
    const double y = (alignment & Qt::AlignBottom) ? box.bottom() - extent.height
        : (alignment & Qt::AlignVCenter) ? box.center().y() - extent.height / 2 : box.top();
    const double x = (alignment & Qt::AlignHCenter) ? box.center().x() - extent.width / 2
        : (alignment & Qt::AlignRight) ? box.right() - extent.width : box.left();
    result.bounds = QRectF(x, y, extent.width, extent.height);
    result.fits = extent.lines <= maxLines && extent.height <= box.height() + detail::slack && extent.width <= box.width() + detail::slack;
    constexpr int recentSize = 512;   // the number of fits kept; a full cache is emptied and fills again
    if (recent.size() > recentSize) recent.clear();
    recent.insert(key, result);
    return result;
}

// Returns the fitted text laid out at its place in the box, for drawing it or
// for finding the position of a character. Drawing uses the painter's pen
// where the formats do not set a colour. `formats` replace the fit's own
// formats, for colours that change while the text stays the same, such as sung
// syllables.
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

// Returns the fitted lines joined by line breaks, for a widget that wraps text
// itself.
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

// Returns the result of a fit for a module's status: the box, the lines'
// extent, the size chosen, the line count, the number of lines that end where
// a sentence ends, the lines' shape ("comb", "inverse comb" or "even"),
// whether words were cut and whether the text fits.
inline QJsonObject record(const Fit& fit)
{
    return {{QStringLiteral("box"), rectJson(fit.box)}, {QStringLiteral("bounds"), rectJson(fit.bounds)},
            {QStringLiteral("pixels"), fit.font.pixelSize()}, {QStringLiteral("lines"), fit.lines},
            {QStringLiteral("sentenceBreaks"), fit.sentenceBreaks},
            {QStringLiteral("lineShape"), fit.comb > 0 ? QStringLiteral("comb")
                                          : fit.comb < 0 ? QStringLiteral("inverse comb") : QStringLiteral("even")},
            {QStringLiteral("shortened"), fit.shortened}, {QStringLiteral("fits"), fit.fits}};
}

} // namespace text_fit
