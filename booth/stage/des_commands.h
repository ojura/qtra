#pragma once

// A Magic box command whose run is an event on one input of the party's
// discrete-event controller. A module states each such command's input once,
// in a DesCommand, and everything else about the pair comes from that binding
// and from the controller's answer:
//
//   - the input's label in the controller's model is the command line, such as
//     "/dostava" or "/robot VIV";
//   - the command's blocked hook names what its input lacks when the run would
//     do nothing now: the event would be refused, or what it lacks will not
//     come by itself (a condition that does not hold, a resource out of
//     service). Arguments that do not post to the input, such as /slika's
//     switch, are never blocked by it;
//   - a run whose event waits writes "čeka: …" on its console, with " ili "
//     between alternatives when any one of several rules would take it;
//   - a run whose event is refused writes a Missing line for each element it
//     lacked, and its reply says why, from the controller's answer.
#include "agent/discrete_events.h"
#include "agent/module_handover.h"
#include "agent/painting.h"
#include "commands.h"

#include <cstring>

#include <QPointer>
#include <QWidget>

namespace party_scene {

// The guard the stage and the dance register with the controller, and the
// check their run and release make: inside a widget's drawing
// (qtra::drawingWidget()), such as the cube's paintGL() that the render
// executor runs in, their callbacks would build or delete widgets in the middle
// of Qt's repaint. The function reads Qt's own marks of a drawing in progress,
// so it names the cube inside every paintGL(), a paint event's or a frame the
// cube forces through grabFramebuffer(), and stops naming it when paintGL()
// returns. `whose` starts the reason, as in "the stage's".
inline std::function<QString()> drawingGuard(const QString& whose, QPointer<QWidget> cube)
{
    return [whose, cube] {
        const QWidget* drawing = qtra::drawingWidget();
        if (!drawing) return QString();
        return drawing == cube.data() ? QStringLiteral("%1 callbacks would run inside the cube's paint (the render executor)").arg(whose)
                                      : QStringLiteral("%1 callbacks would run inside the drawing of %2").arg(whose, drawing->objectName());
    };
}

// Whether a run or release of the stage or the dance would happen inside a
// drawing, where it must not build or delete widgets: the host's own answer
// when it names the invocation's executor (invocation_executor, through
// module_handover::invocationExecutor), where "render" is the cube's paint;
// and for a host built before that field, whether a widget is drawing now
// (qtra::drawingWidget, Qt's own mark of a paint). One rule for both modules'
// four entry points.
inline bool invocationInsideDrawing(const RuntimeAgentHost* host)
{
    if (const char* executor = module_handover::invocationExecutor(host)) {
        return std::strcmp(executor, "render") == 0;
    }
    return qtra::drawingWidget() != nullptr;
}

class DesCommand {
public:
    DesCommand() = default;
    // The command /name, posting to input. A command that posts to one input
    // per argument, such as /robot with one input per robot, gives the
    // argument too.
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

    // Whether a run would do nothing now, by the controller's answer for the
    // input: the event would be refused, or what it lacks will not come by
    // itself.
    static bool blocks(const qtra::DesOffer& offer) { return !offer.accepted || offer.down; }
    // The blocked hook for the command registry. `free` lists the arguments
    // whose run does not post to the input, in any of their spellings; the
    // input does not block them. Every other argument, and the command alone,
    // is blocked while the input is.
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

    // Posts the run's event and writes on the run's console what came of it.
    // The caller replies; refusal() says why a refused event was refused.
    qtra::DesOffer post(qtra::Des* des, const CommandCall& call, const QJsonObject& data = {}) const
    {
        if (!des) { qtra::DesOffer none; none.lacking << QStringLiteral("upravljač"); none.down = true; missing(call, none); return none; }
        const qtra::DesOffer offer = des->post(input_, data);
        if (!offer.accepted) missing(call, offer);
        else if (!offer.started) waits(call, offer);
        return offer;
    }

    // What an answer lacks, with " ili " between alternatives.
    static QString joined(const qtra::DesOffer& offer)
    {
        return offer.lacking.join(offer.anyOf ? QStringLiteral(" ili ") : QStringLiteral(", "));
    }
    // A Missing line for each element the answer lacks.
    static void missing(const CommandCall& call, const qtra::DesOffer& offer)
    {
        for (const auto& label : offer.lacking) call.say(label, Output::Missing);
    }
    // The line of a run whose event waits. An event that lacks nothing waits
    // behind older events of its input.
    static void waits(const CommandCall& call, const qtra::DesOffer& offer)
    {
        call.say(QStringLiteral("čeka: ") + (offer.lacking.isEmpty() ? QStringLiteral("svoj red") : joined(offer)), Output::Progress);
    }
    // Why the answer refuses, as a clause without a final full stop: the
    // out-of-service resource's own explanation, what is missing, and which
    // jobs hold the busy resources, such as "Spotify je u upotrebi
    // (sljedeća pjesma)".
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
    // The refusal as a reply of its own: a sentence.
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

} // namespace party_scene
