// This test checks the shared text-fitting rule of include/demo/text_fit.h:
// text shrinks, down to its minimum size, before it is cut; a cut ends on a
// whole word with "…"; a word longer than a line is cut inside the word;
// formatted parts are measured as drawn and keep their characters through a
// cut; wrapped lines break where a sentence ends, and then in a slight comb or
// inverse comb, at the same size and line count; and the drawn lines stay
// inside the box whenever the box is at least as high as one line at the
// minimum size and at least as wide as a wide glyph with the ellipsis.
#include "demo/text_fit.h"

#include <QGuiApplication>
#include <QRandomGenerator>

#include <array>
#include <cstdio>

namespace {
int failures = 0;
void check(bool condition, const char* what, const QString& detail = {})
{
    if (condition) return;
    ++failures;
    std::fprintf(stderr, "FAIL: %s %s\n", what, qPrintable(detail));
}
QFont font(int pixels) { QFont result(QStringLiteral("DejaVu Sans")); result.setPixelSize(pixels); return result; }

// checkInside() checks that the layout and the fit agree on the line count,
// that every laid-out line stays inside the box, and that the box contains the
// fit's bounds.
void checkInside(const text_fit::Fit& fit, const QString& label)
{
    const auto laid = text_fit::layout(fit);
    check(laid->lineCount() == fit.lines, "layout and fit agree on the line count", label);
    for (int i = 0; i < laid->lineCount(); ++i) {
        const QTextLine line = laid->lineAt(i);
        check(line.naturalTextWidth() <= fit.box.width() + .5, "line wider than its box", label);
        check(line.y() >= fit.box.top() - .5 && line.y() + line.height() <= fit.box.bottom() + .5, "line outside its box", label);
    }
    check(fit.box.adjusted(-.5, -.5, .5, .5).contains(fit.bounds), "bounds outside the box", label);
}
} // namespace

int main(int argc, char** argv)
{
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) qputenv("QT_QPA_PLATFORM", "offscreen");
    QGuiApplication application(argc, argv);
    const int flags = Qt::AlignCenter;

    // A short text keeps its design size and every word.
    const auto plain = text_fit::fit(QStringLiteral("SRETAN ROĐENDAN"), font(60), QRectF(0, 0, 900, 200), flags, 2, 14);
    check(plain.font.pixelSize() == 60 && !plain.shortened && plain.fits, "short text keeps its size");
    checkInside(plain, QStringLiteral("short"));

    // A longer text shrinks before it is cut.
    const QString birthday = QStringLiteral("SRETAN ROĐENDAN, STJEPANE, OD CIJELOG LARICS-A I SVIH ROBOTA");
    const auto shrunk = text_fit::fit(birthday, font(60), QRectF(0, 0, 900, 200), flags, 2, 14);
    check(shrunk.font.pixelSize() < 60 && shrunk.font.pixelSize() >= 14 && !shrunk.shortened && shrunk.fits, "long text shrinks first",
          QString::number(shrunk.font.pixelSize()));
    check(shrunk.lines <= 2, "at most two lines");
    checkInside(shrunk, QStringLiteral("shrunk"));

    // A text too long for the minimum size is cut at a whole word with "…".
    QString speech;
    for (int i = 0; i < 60; ++i) speech += QStringLiteral("roboti pjevaju refren ");
    const auto cut = text_fit::fit(speech, font(40), QRectF(0, 0, 600, 120), flags, 2, 20);
    check(cut.shortened && cut.fits && cut.font.pixelSize() == 20, "too long a text is cut at the minimum size");
    check(cut.text.endsWith(QStringLiteral("…")), "a cut ends in an ellipsis", cut.text);
    const QString kept = cut.text.chopped(1);
    check(speech.startsWith(kept) && (speech.size() == kept.size() || speech.at(kept.size()) == QLatin1Char(' ')),
          "a cut ends on a whole word", kept);
    checkInside(cut, QStringLiteral("cut"));

    // A single word longer than the box is cut inside the word.
    const QString word(400, QLatin1Char('W'));
    const auto inside = text_fit::fit(word, font(30), QRectF(0, 0, 300, 40), flags, 1, 18);
    check(inside.shortened && inside.fits && inside.text.endsWith(QStringLiteral("…")) && inside.lines == 1, "a long word is cut inside");
    checkInside(inside, QStringLiteral("word"));

    // Line breaks in the text stay line breaks.
    const auto broken = text_fit::fit(QStringLiteral("Prvi red\nDrugi red"), font(20), QRectF(0, 0, 400, 100), flags, 3, 12);
    check(broken.lines == 2 && !broken.shortened, "line breaks are kept", QString::number(broken.lines));
    check(text_fit::lines(broken) == QStringLiteral("Prvi red\nDrugi red"), "lines() returns the laid-out lines", text_fit::lines(broken));

    // endsSentence() tells whether a sentence ends between two words: the
    // first word ends in a full stop, "!", "?" or "…", before any closing
    // quotes, and the next word starts with a capital. A full stop after an
    // ordinal or an initial does not end a sentence, and a comma does not
    // either.
    using text_fit::detail::endsSentence;
    check(endsSentence(u"došao.", u"Koreografija:"), "a full stop before a capital ends a sentence");
    check(endsSentence(u"kraj!", u"Sad"), "an exclamation mark ends a sentence");
    check(endsSentence(u"kraj.\u201d", u"\u201eNovi"), "a sentence ends before a closing quote");
    check(!endsSentence(u"21.", u"Studenoga"), "an ordinal does not end a sentence");
    check(!endsSentence(u"J.", u"Oršulić"), "an initial does not end a sentence");
    check(!endsSentence(u"riječ,", u"Dalje"), "a comma does not end a sentence");
    check(!endsSentence(u"došao.", u"koreografija"), "a sentence ends only before a capital");

    // Two sentences that wrap to two lines break between the sentences, and
    // the size and line count stay as the fit chose them.
    const QString first = QStringLiteral("Dress code: ono u čemu si došao.");
    const QString second = QStringLiteral("Koreografija: ono što se upravo dogodilo.");
    const QFontMetricsF caption(font(40));
    const double sentenceBox = std::max(caption.horizontalAdvance(first), caption.horizontalAdvance(second)) * 1.15;
    const auto sentences = text_fit::fit(first + QLatin1Char(' ') + second, font(40), QRectF(0, 0, sentenceBox, 200), flags, 2, 40);
    check(sentences.lines == 2 && !sentences.shortened && sentences.fits, "two sentences fit in two lines",
          QString::number(sentences.lines));
    check(text_fit::lines(sentences) == first + QLatin1Char('\n') + second, "the lines break where the sentence ends",
          text_fit::lines(sentences));
    check(sentences.sentenceBreaks == 1, "the fit counts its sentence break", QString::number(sentences.sentenceBreaks));
    checkInside(sentences, QStringLiteral("sentences"));

    // Without a sentence end, wrapped lines come out in a slight comb or
    // inverse comb: the widths of the two lines differ by more than a quarter
    // of combSpread times the box width, and the last line holds more than one
    // word, so a full first line does not leave a single word over.
    const auto lineWidths = [](const text_fit::Fit& fit) {
        QList<double> widths;
        const auto laid = text_fit::layout(fit);
        for (int i = 0; i < laid->lineCount(); ++i) widths << laid->lineAt(i).naturalTextWidth();
        return widths;
    };
    const auto checkComb = [&](const text_fit::Fit& fit, const QString& label) {
        const QList<double> widths = lineWidths(fit);
        const QStringList lines = text_fit::lines(fit).split(QLatin1Char('\n'));
        check(fit.lines == 2 && widths.size() == 2 && lines.last().contains(QLatin1Char(' ')),
              "wrapped lines keep more than one word on the last", label + QLatin1String(": ") + text_fit::lines(fit));
        const double step = widths.size() == 2 ? widths[0] - widths[1] : 0;
        check(fit.comb != 0 && step * fit.comb > text_fit::detail::combSpread / 4 * fit.box.width(),
              "wrapped lines step in a comb, not one length",
              label + QLatin1String(": comb ") + QString::number(fit.comb) + QLatin1String(", step ") + QString::number(step));
        check(text_fit::record(fit).value(QStringLiteral("lineShape")).toString() != QLatin1String("even"),
              "the record names the lines' shape", label);
        checkInside(fit, label);
    };
    const QString counting = QStringLiteral("jedan dva tri četiri pet šest sedam osam devet deset");
    const QFontMetricsF plainMetrics(font(30));
    const double countingBox = plainMetrics.horizontalAdvance(counting.left(counting.lastIndexOf(QLatin1Char(' ')))) + 2;
    checkComb(text_fit::fit(counting, font(30), QRectF(0, 0, countingBox, 200), flags, 2, 30), QStringLiteral("counting"));
    // Without the comb, this caption from the stage wraps to two lines of the
    // same length.
    const QString refrain = QStringLiteral("Refren je jedino mjesto na kojem se cijela ekipa složi bez zapisnika i sastanka za usuglašavanje.");
    const QFontMetricsF captionMetrics(font(40));
    checkComb(text_fit::fit(refrain, font(40), QRectF(0, 0, captionMetrics.horizontalAdvance(refrain) * .58, 200), flags, 2, 40),
              QStringLiteral("refrain"));

    // Formats take part in the measuring: a bold key makes the text wider. A
    // cut keeps the spacing between groups, so the formats still cover the
    // same characters, and the ellipsis belongs to the group that was cut.
    QTextLayout::FormatRange key; key.start = 0; key.length = 8; key.format.setFontWeight(QFont::Bold);
    const QString hint = QStringLiteral("Ctrl+Tab  qtra ↔ Spotify");
    const double regularWidth = text_fit::fit(hint, font(24), QRectF(0, 0, 2000, 40), Qt::AlignLeft, 1, 24).bounds.width();
    const auto bold = text_fit::fit(hint, font(24), QRectF(0, 0, 2000, 40), Qt::AlignLeft, 1, 24, 0, {key});
    check(bold.bounds.width() > regularWidth, "a bold range widens the measured text",
          QStringLiteral("%1 %2").arg(bold.bounds.width()).arg(regularWidth));
    const auto tight = text_fit::fit(hint, font(24), QRectF(0, 0, regularWidth + 1, 40), Qt::AlignLeft, 1, 24, 0, {key});
    check(tight.shortened && tight.fits, "a box that holds the plain text cuts the formatted one", tight.text);
    check(hint.startsWith(tight.text.chopped(1)), "a cut keeps the spacing between groups", tight.text);
    check(!tight.formats.isEmpty() && tight.formats.first().start + tight.formats.first().length <= tight.text.size(),
          "formats are kept within the cut text");
    checkInside(tight, QStringLiteral("formats"));

    // A box lower than one line at the minimum size does not hold the text,
    // and the fit reports that.
    const auto tiny = text_fit::fit(QStringLiteral("Nema mjesta"), font(30), QRectF(0, 0, 300, 6), flags, 1, 20);
    check(!tiny.fits, "a box lower than one line reports that the text does not fit");

    // With random texts and boxes, the lines stay inside the box whenever the
    // box holds one line at the minimum size (the comment before the check
    // gives the exact condition).
    QRandomGenerator random(20261120);
    const QStringList vocabulary{QStringLiteral("robot"), QStringLiteral("refren"), QStringLiteral("Ž"), QStringLiteral("LARICS"),
        QStringLiteral("dobrodošli,"), QStringLiteral("ples"), QStringLiteral("Navines"), QStringLiteral("—"),
        QStringLiteral("pjesmaKojaNemaKrajaNiRazmakaNigdjeUOvojRijeci"), QStringLiteral("1"), QStringLiteral("?!")};
    int checked = 0;
    for (int round = 0; round < 1500; ++round) {
        QString text;
        const int count = random.bounded(1, 60);
        for (int i = 0; i < count; ++i) text += (i ? QStringLiteral(" ") : QString()) + vocabulary[random.bounded(int(vocabulary.size()))];
        const QRectF box(random.bounded(200), random.bounded(200), 20 + random.bounded(900), 8 + random.bounded(260));
        const int design = 12 + random.bounded(60), minimum = std::max(8, design - random.bounded(40));
        const int alignment = std::array<int, 3>{Qt::AlignCenter, Qt::AlignLeft | Qt::AlignVCenter, Qt::AlignRight | Qt::AlignTop}[random.bounded(3)];
        const int lines = 1 + random.bounded(4);
        const auto result = text_fit::fit(text, font(design), box, alignment, lines, minimum, random.bounded(2) ? 0 : 4);
        const QString label = QStringLiteral("round %1: %2 in %3x%4").arg(round).arg(text.left(40)).arg(box.width()).arg(box.height());
        // The box has to hold one line at the minimum size and be at least as
        // wide as a wide glyph with the ellipsis, because a line cannot break
        // inside a glyph.
        const QFontMetricsF least(font(minimum));
        if (least.height() <= box.height() && least.horizontalAdvance(QStringLiteral("W…")) <= box.width()) {
            check(result.fits, "a box that holds one minimum line holds the fit", label);
            checkInside(result, label);
            ++checked;
        }
        check(result.lines <= lines || !result.fits, "never more lines than allowed", label);
        if (!result.shortened) {
            // The text is whole, apart from spaces that became line
            // separators.
            QString whole = result.text;
            for (qsizetype i = 0; i < whole.size() && i < text.size(); ++i)
                if (whole[i] == QChar::LineSeparator && text[i] == QLatin1Char(' ')) whole[i] = QLatin1Char(' ');
            check(whole == QString(text).replace(QLatin1Char('\n'), QChar::LineSeparator), "an uncut text is whole", label);
        }
    }
    check(checked > 1000, "the random sweep exercised enough boxes", QString::number(checked));

    if (failures) { std::fprintf(stderr, "%d failure(s)\n", failures); return 1; }
    std::printf("text_fit: all checks passed (%d random boxes)\n", checked);
    return 0;
}
