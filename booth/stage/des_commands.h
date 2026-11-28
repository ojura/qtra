#pragma once

// DesCommand describes a Magic box command whose run posts an event to one
// input of the party's discrete-event controller. A module declares the input
// of each such command once, in a DesCommand, and everything else about the
// command and its input follows from that declaration and from the
// controller's answer:
//
//   - the input's label in the controller's model is the command line, such as
//     "/dostava" or "/robot VIV";
//   - the command's blocked hook returns the labels of the missing elements
//     when a run now would be refused, or would wait for elements that will
//     not become available on their own (a condition that does not hold, a
//     resource out of service). The input does not block arguments whose run
//     does not post to it, such as the on and off switch of /slika;
//   - a run whose event waits writes "čeka: …" to its console, with " ili "
//     between the alternatives when any one of several rules could take the
//     event;
//   - a run whose event is refused writes a Missing line for each missing
//     element, and its reply gives the reason from the controller's answer.
#include "agent/discrete_events.h"
#include "agent/painting.h"
#include "commands.h"

#include <QPointer>
#include <QWidget>

namespace party {

// The stage and the dance register this guard with the controller. Inside a
// widget's drawing (qtra::drawingWidget()), such as the cube's paintGL(),
// where the render executor runs, their callbacks would build or delete
// widgets in the middle of Qt's repaint, so the guard returns a reason there
// and the controller holds their callbacks back. The guard reads Qt's own
// record of a drawing in progress, so its reason refers to the cube inside
// every paintGL(), whether a paint event or a frame forced through
// grabFramebuffer() called it, and stops referring to the cube once paintGL()
// returns. `whose` begins the reason, as in "the stage's callbacks would run
// inside the cube's paint".
inline std::function<QString()> drawingGuard(const QString& whose, QPointer<QWidget> cube)
{
    return [whose, cube] {
        const QWidget* drawing = qtra::drawingWidget();
        if (!drawing) return QString();
        return drawing == cube.data() ? QStringLiteral("%1 callbacks would run inside the cube's paint (the render executor)").arg(whose)
                                      : QStringLiteral("%1 callbacks would run inside the drawing of %2").arg(whose, drawing->objectName());
    };
}

class DesCommand {
public:
    DesCommand() = default;
    // Describes the command /name, whose runs post to `input`. A command that
    // posts to a different input for each argument, such as /robot with one
    // input per robot, passes the argument too.
    DesCommand(QString name, QString input, QString argument = {})
        : name_(std::move(name)), input_(std::move(input)), argument_(std::move(argument)) {}

    const QString& name() const { return name_; }
    const QString& input() const { return input_; }
    // The command as it is typed: "/dostava", "/robot VIV".
    QString line() const { return QLatin1Char('/') + name_ + (argument_.isEmpty() ? QString() : QLatin1Char(' ') + argument_); }

    // Declares the input, labelled with the command line.
    void declare(qtra::Des* des, QObject* owner, const QString& group, qtra::DesInput::Kind kind, const QJsonObject& attrs = {}) const
    {
        if (des) des->addInput(owner, {input_, line(), group, kind, attrs});
    }

    // Returns true when a run now would be refused, or would wait for elements
    // that will not become available on their own, according to the
    // controller's answer for the input.
    static bool blocks(const qtra::DesOffer& offer) { return !offer.accepted || offer.down; }
    // Returns the blocked hook for the command registry. `free` lists the
    // arguments whose run does not post to the input, in all of their
    // spellings, and the input does not block them. Every other argument, and
    // the command without an argument, is blocked while the input is blocked.
    std::function<QString(const QString&)> blockedHook(qtra::Des* des, const QStringList& free = {}) const
    {
        QStringList folded;
        for (const auto& word : free) folded << foldCommand(word);
        return [des = QPointer<qtra::Des>(des), input = input_, folded](const QString& argument) {
            if (folded.contains(foldCommand(argument.simplified().section(QLatin1Char(' '), 0, 0)))) return QString();
            if (!des) return QStringLiteral("upravljač");
            const qtra::DesOffer offer = des->lack(input);
            return blocks(offer) ? joined(offer) : QString();
        };
    }

    // Posts the run's event and writes the outcome to the run's console. The
    // caller replies, and refusal() gives the reason for a refused event.
    qtra::DesOffer post(qtra::Des* des, const CommandCall& call, const QJsonObject& data = {}) const
    {
        if (!des) { qtra::DesOffer none; none.lacking << QStringLiteral("upravljač"); none.down = true; missing(call, none); return none; }
        const qtra::DesOffer offer = des->post(input_, data);
        if (!offer.accepted) missing(call, offer);
        else if (!offer.started) waits(call, offer);
        return offer;
    }

    // Returns the answer's missing elements as one text, with " ili " between
    // alternatives.
    static QString joined(const qtra::DesOffer& offer)
    {
        return offer.lacking.join(offer.anyOf ? QStringLiteral(" ili ") : QStringLiteral(", "));
    }
    // Writes a Missing line for each element that the answer lists as lacking.
    static void missing(const CommandCall& call, const qtra::DesOffer& offer)
    {
        for (const auto& label : offer.lacking) call.say(label, Output::Missing);
    }
    // Writes the console line of a run whose event waits. When the answer's
    // list of missing elements is empty, the event waits behind older events
    // of its input, and the line says "svoj red".
    static void waits(const CommandCall& call, const qtra::DesOffer& offer)
    {
        call.say(QStringLiteral("čeka: ") + (offer.lacking.isEmpty() ? QStringLiteral("svoj red") : joined(offer)), Output::Progress);
    }
    // Returns the reason for a refusal as a clause without a final full stop:
    // the out-of-service resource's own explanation or, without one, the
    // missing elements, followed by the jobs that hold each busy resource,
    // such as "Spotify je u upotrebi (sljedeća pjesma)".
    static QString refusal(const qtra::DesOffer& offer)
    {
        QStringList clauses;
        QString reason = offer.reason.trimmed();
        while (reason.endsWith(QLatin1Char('.'))) reason.chop(1);
        QStringList missing;
        for (const auto& label : offer.lacking) if (!offer.holders.contains(label)) missing << label;
        if (!reason.isEmpty()) clauses << reason;
        else if (!missing.isEmpty()) clauses << QStringLiteral("nedostaje ") + missing.join(offer.anyOf ? QStringLiteral(" ili ") : QStringLiteral(", "));
        for (const auto& label : offer.lacking) {
            if (!offer.holders.contains(label)) continue;
            const QStringList holders = offer.holders.value(label);
            clauses << label + QStringLiteral(" je u upotrebi") + (holders.isEmpty() ? QString() : QStringLiteral(" (") + holders.join(QStringLiteral(", ")) + QLatin1Char(')'));
        }
        return clauses.join(QStringLiteral("; "));
    }
    // Returns the refusal as a sentence, for a reply of its own.
    static QString refusalSentence(const qtra::DesOffer& offer)
    {
        QString words = refusal(offer);
        if (words.isEmpty()) return QStringLiteral("Upravljač ovo trenutno ne prihvaća.");
        words[0] = words[0].toUpper();
        return words + QLatin1Char('.');
    }

private:
    QString name_, input_, argument_;
};

} // namespace party
