// Checks the shared text-fitting rule of include/demo/party_text.h: text shrinks
// to its minimum size before it is cut, a cut ends on a whole word with "…",
// a word longer than a line is cut inside, formatted parts are measured as
// drawn and keep their characters through a cut, wrapped lines break where a
// sentence ends and then in a slight comb or inverse comb at the same size and
// line count, and the drawn
// lines stay inside the box whenever one line at the minimum size is not taller
// than the box.
#include "demo/party_text.h"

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

// Every laid-out line stays inside the box and the block inside its bounds.
void checkInside(const party_text::Fit& fit, const QString& label)
{
    const auto laid = party_text::layout(fit);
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
    const auto plain = party_text::fit(QStringLiteral("SRETAN ROĐENDAN"), font(60), QRectF(0, 0, 900, 200), flags, 2, 14);
    check(plain.font.pixelSize() == 60 && !plain.shortened && plain.fits, "short text keeps its size");
    checkInside(plain, QStringLiteral("short"));

    // A longer text shrinks before it is cut.
    const QString birthday = QStringLiteral("SRETAN ROĐENDAN, STJEPANE, OD CIJELOG LARICS-A I SVIH ROBOTA");
    const auto shrunk = party_text::fit(birthday, font(60), QRectF(0, 0, 900, 200), flags, 2, 14);
    check(shrunk.font.pixelSize() < 60 && shrunk.font.pixelSize() >= 14 && !shrunk.shortened && shrunk.fits, "long text shrinks first",
          QString::number(shrunk.font.pixelSize()));
    check(shrunk.lines <= 2, "at most two lines");
    checkInside(shrunk, QStringLiteral("shrunk"));

    // A text too long for the minimum size is cut at a whole word with "…".
    QString speech;
    for (int i = 0; i < 60; ++i) speech += QStringLiteral("roboti pjevaju refren ");
    const auto cut = party_text::fit(speech, font(40), QRectF(0, 0, 600, 120), flags, 2, 20);
    check(cut.shortened && cut.fits && cut.font.pixelSize() == 20, "too long a text is cut at the minimum size");
    check(cut.text.endsWith(QStringLiteral("…")), "a cut ends in an ellipsis", cut.text);
    const QString kept = cut.text.chopped(1);
    check(speech.startsWith(kept) && (speech.size() == kept.size() || speech.at(kept.size()) == QLatin1Char(' ')),
          "a cut ends on a whole word", kept);
    checkInside(cut, QStringLiteral("cut"));

    // A single word longer than the box is cut inside the word.
    const QString word(400, QLatin1Char('W'));
    const auto inside = party_text::fit(word, font(30), QRectF(0, 0, 300, 40), flags, 1, 18);
    check(inside.shortened && inside.fits && inside.text.endsWith(QStringLiteral("…")) && inside.lines == 1, "a long word is cut inside");
    checkInside(inside, QStringLiteral("word"));

    // Line breaks in the text stay line breaks.
    const auto broken = party_text::fit(QStringLiteral("Prvi red\nDrugi red"), font(20), QRectF(0, 0, 400, 100), flags, 3, 12);
    check(broken.lines == 2 && !broken.shortened, "line breaks are kept", QString::number(broken.lines));
    check(party_text::lines(broken) == QStringLiteral("Prvi red\nDrugi red"), "lines() returns the laid-out lines", party_text::lines(broken));

    // Where a sentence ends: a full stop, "!", "?" or "…" before closing quotes,
    // followed by a capital; not an ordinal, an initial or a comma.
    using party_text::detail::endsSentence;
    check(endsSentence(u"došao.", u"Koreografija:"), "a full stop before a capital ends a sentence");
    check(endsSentence(u"kraj!", u"Sad"), "an exclamation mark ends a sentence");
    check(endsSentence(u"kraj.\u201d", u"\u201eNovi"), "a sentence ends before a closing quote");
    check(!endsSentence(u"21.", u"Studenoga"), "an ordinal does not end a sentence");
    check(!endsSentence(u"J.", u"Oršulić"), "an initial does not end a sentence");
    check(!endsSentence(u"riječ,", u"Dalje"), "a comma does not end a sentence");
    check(!endsSentence(u"došao.", u"koreografija"), "a sentence ends only before a capital");

    // Two sentences that wrap to two lines break between the sentences, at the
    // size and line count the text fits at anyway.
    const QString first = QStringLiteral("Dress code: ono u čemu si došao.");
    const QString second = QStringLiteral("Koreografija: ono što se upravo dogodilo.");
    const QFontMetricsF caption(font(40));
    const double sentenceBox = std::max(caption.horizontalAdvance(first), caption.horizontalAdvance(second)) * 1.15;
    const auto sentences = party_text::fit(first + QLatin1Char(' ') + second, font(40), QRectF(0, 0, sentenceBox, 200), flags, 2, 40);
    check(sentences.lines == 2 && !sentences.shortened && sentences.fits, "two sentences fit in two lines",
          QString::number(sentences.lines));
    check(party_text::lines(sentences) == first + QLatin1Char('\n') + second, "the lines break where the sentence ends",
          party_text::lines(sentences));
    check(sentences.sentenceBreaks == 1, "the fit counts its sentence break", QString::number(sentences.sentenceBreaks));
    checkInside(sentences, QStringLiteral("sentences"));

    // Without a sentence end, wrapped lines come out in a slight comb or inverse
    // comb: their widths step by part of combSpread of the box, and the last
    // line does not hold one word left over from a full first line.
    const auto lineWidths = [](const party_text::Fit& fit) {
        QList<double> widths;
        const auto laid = party_text::layout(fit);
        for (int i = 0; i < laid->lineCount(); ++i) widths << laid->lineAt(i).naturalTextWidth();
        return widths;
    };
    const auto checkComb = [&](const party_text::Fit& fit, const QString& label) {
        const QList<double> widths = lineWidths(fit);
        const QStringList lines = party_text::lines(fit).split(QLatin1Char('\n'));
        check(fit.lines == 2 && widths.size() == 2 && lines.last().contains(QLatin1Char(' ')),
              "wrapped lines keep more than one word on the last", label + QLatin1String(": ") + party_text::lines(fit));
        const double step = widths.size() == 2 ? widths[0] - widths[1] : 0;
        check(fit.comb != 0 && step * fit.comb > party_text::detail::combSpread / 4 * fit.box.width(),
              "wrapped lines step in a comb, not one length",
              label + QLatin1String(": comb ") + QString::number(fit.comb) + QLatin1String(", step ") + QString::number(step));
        check(party_text::record(fit).value(QStringLiteral("lineShape")).toString() != QLatin1String("even"),
              "the record names the lines' shape", label);
        checkInside(fit, label);
    };
    const QString counting = QStringLiteral("jedan dva tri četiri pet šest sedam osam devet deset");
    const QFontMetricsF plainMetrics(font(30));
    const double countingBox = plainMetrics.horizontalAdvance(counting.left(counting.lastIndexOf(QLatin1Char(' ')))) + 2;
    checkComb(party_text::fit(counting, font(30), QRectF(0, 0, countingBox, 200), flags, 2, 30), QStringLiteral("counting"));
    // The caption that wrapped to two lines of one length on the stage.
    const QString refrain = QStringLiteral("Refren je jedino mjesto na kojem se cijela ekipa složi bez zapisnika i sastanka za usuglašavanje.");
    const QFontMetricsF captionMetrics(font(40));
    checkComb(party_text::fit(refrain, font(40), QRectF(0, 0, captionMetrics.horizontalAdvance(refrain) * .58, 200), flags, 2, 40),
              QStringLiteral("refrain"));

    // Formats take part in the measuring: a bold key makes the text wider, and
    // a cut keeps the spacing between groups, so the formats still cover the
    // same characters and the ellipsis belongs to the group that was cut.
    QTextLayout::FormatRange key; key.start = 0; key.length = 8; key.format.setFontWeight(QFont::Bold);
    const QString hint = QStringLiteral("Ctrl+Tab  qtra ↔ Spotify");
    const double regularWidth = party_text::fit(hint, font(24), QRectF(0, 0, 2000, 40), Qt::AlignLeft, 1, 24).bounds.width();
    const auto bold = party_text::fit(hint, font(24), QRectF(0, 0, 2000, 40), Qt::AlignLeft, 1, 24, 0, {key});
    check(bold.bounds.width() > regularWidth, "a bold range widens the measured text",
          QStringLiteral("%1 %2").arg(bold.bounds.width()).arg(regularWidth));
    const auto tight = party_text::fit(hint, font(24), QRectF(0, 0, regularWidth + 1, 40), Qt::AlignLeft, 1, 24, 0, {key});
    check(tight.shortened && tight.fits, "a box that holds the plain text cuts the formatted one", tight.text);
    check(hint.startsWith(tight.text.chopped(1)), "a cut keeps the spacing between groups", tight.text);
    check(!tight.formats.isEmpty() && tight.formats.first().start + tight.formats.first().length <= tight.text.size(),
          "formats are kept within the cut text");
    checkInside(tight, QStringLiteral("formats"));

    // A box lower than one line at the minimum size cannot hold the text.
    const auto tiny = party_text::fit(QStringLiteral("Nema mjesta"), font(30), QRectF(0, 0, 300, 6), flags, 1, 20);
    check(!tiny.fits, "a box lower than one line reports that the text does not fit");

    // Random texts and boxes: the lines stay inside whenever one line at the
    // minimum size fits the box's height.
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
        const auto result = party_text::fit(text, font(design), box, alignment, lines, minimum, random.bounded(2) ? 0 : 4);
        const QString label = QStringLiteral("round %1: %2 in %3x%4").arg(round).arg(text.left(40)).arg(box.width()).arg(box.height());
        // The box has to hold one line at the minimum size, at least as wide as
        // a wide glyph and the ellipsis: lines cannot break inside a glyph.
        const QFontMetricsF least(font(minimum));
        if (least.height() <= box.height() && least.horizontalAdvance(QStringLiteral("W…")) <= box.width()) {
            check(result.fits, "a box that holds one minimum line holds the fit", label);
            checkInside(result, label);
            ++checked;
        }
        check(result.lines <= lines || !result.fits, "never more lines than allowed", label);
        if (!result.shortened) {
            // Whole, apart from spaces made line breaks.
            QString whole = result.text;
            for (qsizetype i = 0; i < whole.size() && i < text.size(); ++i)
                if (whole[i] == QChar::LineSeparator && text[i] == QLatin1Char(' ')) whole[i] = QLatin1Char(' ');
            check(whole == QString(text).replace(QLatin1Char('\n'), QChar::LineSeparator), "an uncut text is whole", label);
        }
    }
    check(checked > 1000, "the random sweep exercised enough boxes", QString::number(checked));

    if (failures) { std::fprintf(stderr, "%d failure(s)\n", failures); return 1; }
    std::printf("party_text: all checks passed (%d random boxes)\n", checked);
    return 0;
}
