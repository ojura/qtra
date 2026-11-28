#pragma once

// A discrete-event controller for the modules of a running application. One
// engine decides which jobs start and which resources are released; the
// modules carry out the jobs and report what happened as events. The engine
// follows the matrix model of Lewis, Bogdan, Gürel and Pastravanu, "Analysis
// of Deadlocks and Circular Waits Using a Matrix Model for Discrete Event
// Systems" (CDC 1997, equations 13 to 19). The controller's design follows the
// book by Bogdan, Lewis, Kovačić and Mireles, "Manufacturing Systems Control
// Design" (Springer, 2006), and the book uses the same model. The paper uses
// + and juxtaposition for the or/and algebra; this header uses ⊕ and ⊗ in
// their place:
//
//     x̄   = F_v ⊗ v̄_c  ⊕  F_r ⊗ r̄_c  ⊕  F_u ⊗ ū  ⊕  F_D ⊗ ū_D      rule base
//     v_s = S_v ⊗ x                                               job start
//     r_s = S_r ⊗ x                                               resource release
//     y   = S_y ⊗ x                                               output
//     m(k+1) = m(k) + (Sᵀ − F)ᵀ x                                 marking
//
// ⊗ is AND and ⊕ is OR, and the overbar is negation, so rule i is set when
// each job in its conditions is complete, each resource in its conditions is
// idle, each input in its conditions is present and, where it competes with
// another rule, the dispatcher has granted it. docs/discrete-events.md states
// which conventions come from those sources and which are this controller's
// own.
//
// The modules are the plant. They declare jobs, resources and inputs: a job
// is work carried out by a module when the controller starts it, a resource
// is shared by the modules' jobs, and an input is an event or a condition
// sensed by a module. The rule base is data. A rule is written as
//
//     serve.A: arrived.A ⊗ counter → serve.A
//
// where each key before the arrow identifies a job that must be complete, a
// resource that must be idle or an input that must be present, and each key
// after the arrow identifies a job to start, a resource to release, an output
// to produce or an input to feed. Each module registers its rules in that
// form, and an overlay (a watched file, or a request through the agent's
// endpoint) adds, replaces and switches off rules while the application runs.
//
// Every part of the controller can be changed while the host runs. The
// modules, the rule file and the agent all reach the engine through one call
// that takes a verb and a JSON object, on a port object: a child of the
// application object (QCoreApplication::instance()) with the object name
// "qtraDes". Code outside the engine does not depend on the engine's memory
// layout, so:
//
//   - modules built at different times, from different versions of this
//     header, share one engine;
//   - a module compiled with a newer engine installs it when it acquires the
//     port (Des::acquire), and the newer engine takes over the older one's
//     whole state: the marking with every part in progress, the rule base, the
//     overlays and the modules' callbacks;
//   - a program on the agent's socket can use the same verbs through the
//     endpoint module, src/agent/modules/des_endpoint.cpp, apart from the
//     dispatching callbacks of setPolicy(); the endpoint refuses the policy
//     verb and says why.
//
// The parts that stay fixed are the two virtual functions of DesEngine, the
// layout of DesHooks, and the meaning of the verbs already defined. A new
// verb, or a new field in a verb's object, is added beside the existing ones.
// The engine runs on the GUI thread, and call() refuses a call from another
// thread.
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QRegularExpression>
#include <QStringList>
#include <QThread>
#include <QTimer>
#include <QVariant>

#include <algorithm>
#include <functional>
#include <limits>
#include <tuple>
#include <type_traits>
#include <vector>

namespace qtra {

// A part moving through the jobs, as a module sees it: a request, a message,
// a show. It keeps its number and data from the input that created it until
// it leaves through an output.
struct DesToken {
    quint64 id = 0;
    QJsonObject data;
    QStringList holds;       // keys of the resources taken on its way and not yet released
    static DesToken from(const QJsonObject& part)
    {
        DesToken token;
        token.id = quint64(part.value(QStringLiteral("id")).toDouble());
        token.data = part.value(QStringLiteral("data")).toObject();
        for (const auto& key : part.value(QStringLiteral("holds")).toArray()) token.holds << key.toString();
        return token;
    }
};

// The controller's answer when an input is posted.
struct DesOffer {
    quint64 token = 0;
    bool accepted = false;   // the event entered its place, or already left it through a rule
    bool started = false;    // a rule took it in the same evaluation
    bool down = false;       // a missing element will not arrive by itself: a resource is out of service, or a condition does not hold
    QStringList lacking;     // labels of the elements still missing for its rule
    bool anyOf = false;      // several rules could take it, and it waits for any one of them; lacking lists the missing elements of each
    QString reason;          // the out-of-service resource's own explanation
    // For each busy resource in lacking, by its label: the labels of the jobs
    // whose parts hold it.
    QHash<QString, QStringList> holders;
};

struct DesJob {
    QString key, label, group;
    std::function<void(const DesToken&)> start;    // v_s: carry the job out, then call complete()
    // Set by a job that can end early. The engine calls it when a condition
    // that held when the job started stops holding and, if the job gives way,
    // when a rule lacks only a resource held by the job.
    std::function<void(const DesToken&)> finish;
    bool givesWay = true;
    QJsonObject attrs;       // attributes given by its owner for a view, such as {"tint": "#f17c75"}; the engine keeps them without reading them
    bool finishOnDrain = false; // set for a perpetual job whose finish callback can return its resources; it is asked to finish while new work is paused for drain
    QStringList completionInputs; // Inputs that may be supplied by the job's completion.
};
struct DesResource { QString key, label, group; int capacity = 1; QJsonObject attrs; };
struct DesInput {
    enum Kind : quint8 {
        Queue,       // an event: it waits in its place, in order, until a rule takes it
        Now,         // an event: refused unless a rule takes it in the same evaluation
        Latest,      // an event: a newer one replaces the one that still waits
        Condition    // set by its module; a rule reads it without consuming it
    };
    QString key, label, group;
    Kind kind = Queue;
    QJsonObject attrs;
    // The kind's text in the verbs' arguments and in the model, under "admit".
    static QString name(Kind kind)
    {
        static const char* const names[] = {"queue", "now", "latest", "condition"};
        return QLatin1String(names[std::clamp(int(kind), 0, 3)]);
    }
    // Returns the kind for its text, or -1 for a text that is not a kind. A
    // number is read as the kind itself, because engine version 1 exported
    // the kind as its number.
    static int kindOf(const QJsonValue& admit)
    {
        if (admit.isDouble()) return std::clamp(admit.toInt(), 0, 3);
        if (admit.isUndefined() || admit.isNull()) return Queue;
        for (int each = Queue; each <= Condition; ++each) if (admit.toString() == name(Kind(each))) return each;
        return -1;
    }
};
struct DesOutput { QString key, label, group; std::function<void(const DesToken&)> produce; QJsonObject attrs; };   // y: a part leaves
// A rule refers to elements by key, and the engine looks up the kind of each
// element.
struct DesRule {
    QString key, label, group;
    QStringList needs;    // its row of F: jobs complete, resources idle, inputs present
    QStringList marks;    // its column of S: jobs to start, resources to release, outputs to produce, inputs to feed
    int priority = 0;     // the dispatcher grants the higher priority first
    // A rule written with a set, such as "carry.{R}", is one of a family.
    // family holds the key as written, and binding the value of each set in
    // this rule.
    QString family;
    QJsonObject binding;
    // Set by the engine: a stamp that orders the rules by when each was last
    // declared or changed. Of the rules that close a circular wait, the most
    // recently changed one is left out.
    quint64 changed = 0;
    QString text() const
    {
        return needs.join(QStringLiteral(" ⊗ ")) + QStringLiteral(" → ") + marks.join(QStringLiteral(", "))
            + (priority ? QStringLiteral(" [%1]").arg(priority) : QString());
    }
    QJsonObject json() const
    {
        return {{QStringLiteral("key"), key}, {QStringLiteral("label"), label}, {QStringLiteral("group"), group},
                {QStringLiteral("needs"), QJsonArray::fromStringList(needs)}, {QStringLiteral("marks"), QJsonArray::fromStringList(marks)},
                {QStringLiteral("priority"), priority}, {QStringLiteral("family"), family}, {QStringLiteral("binding"), binding},
                {QStringLiteral("changed"), qint64(changed)}};
    }
    static DesRule from(const QJsonObject& object)
    {
        DesRule rule;
        rule.key = object.value(QStringLiteral("key")).toString(); rule.label = object.value(QStringLiteral("label")).toString();
        rule.group = object.value(QStringLiteral("group")).toString(); rule.priority = object.value(QStringLiteral("priority")).toInt();
        rule.family = object.value(QStringLiteral("family")).toString(); rule.binding = object.value(QStringLiteral("binding")).toObject();
        rule.changed = quint64(object.value(QStringLiteral("changed")).toDouble());
        for (const auto& name : object.value(QStringLiteral("needs")).toArray()) rule.needs << name.toString();
        for (const auto& name : object.value(QStringLiteral("marks")).toArray()) rule.marks << name.toString();
        return rule;
    }
};
// A rule that could take a place's oldest token, as a dispatching rule sees it.
struct DesChoice { QString rule; QStringList needs, marks; };
// A problem the engine reports. code identifies the kind of problem, names
// holds the keys and other words involved, in the order listed below for each
// code, and text is the engine's own English sentence. A program words the
// problem in its own language from code and names. The codes, each with the
// contents of names:
//
//   notRuleOrSet    [line]                     a line of rule text that is neither a rule nor a set
//   badRuleName     [key]
//   badElementName  [rule, name]
//   noArrow         [rule]                     not written as conditions → consequences
//   noCondition     [rule]
//   notText         [key]                      an overlay entry that is neither text nor null
//   kindTaken       [key] or [key, owner]      the key belongs to an element of another kind, and to another owner when owner is given
//   ownerTaken      [key, owner]               the key belongs to another owner
//   noSuchKind      [kind]                     a declaration of a kind that does not exist
//   noSuchAdmit     [input, admit]             an input's kind that does not exist
//   noEvent         [rule]                     left out: the rule needs only conditions and resources
//   circularWait    [rule, resource, ...]      left out: the circuit, its first resource repeated at the end
//   endlessFeed     [rule, input, ...]         left out: the circuit of inputs, likewise
//   deadEnd         [rule, job, resource, ...] left out: the job's completion is not taken by any rule in force, so its parts would keep the resources
//   unregistered    [rule, element, ...]       a note: the rule waits for unregistered elements
//   fileUnreadable  []
//   fileNotJson     [parser's message]
//   notTaken        [job, count, resource, ...] complete parts that are not taken by any rule in force, and the resources held by them
//   error           []                         the verb itself failed; text is its error
struct DesProblem {
    QString code;
    QStringList names;
    QString text;
    bool isEmpty() const { return code.isEmpty(); }
    QJsonObject json() const
    {
        return {{QStringLiteral("code"), code}, {QStringLiteral("names"), QJsonArray::fromStringList(names)}, {QStringLiteral("text"), text}};
    }
    static DesProblem from(const QJsonValue& value)
    {
        // Engine version 1 wrote a problem as its sentence alone.
        if (value.isString()) return {QStringLiteral("error"), {}, value.toString()};
        const QJsonObject o = value.toObject();
        DesProblem problem; problem.code = o.value(QStringLiteral("code")).toString(); problem.text = o.value(QStringLiteral("text")).toString();
        for (const auto& name : o.value(QStringLiteral("names")).toArray()) problem.names << name.toString();
        return problem;
    }
    static QJsonArray json(const std::vector<DesProblem>& all) { QJsonArray list; for (const auto& each : all) list.append(each.json()); return list; }
    static std::vector<DesProblem> list(const QJsonValue& array)
    {
        std::vector<DesProblem> all;
        for (const auto& value : array.toArray()) all.push_back(from(value));
        return all;
    }
    static QStringList texts(const std::vector<DesProblem>& all) { QStringList list; for (const auto& each : all) list << each.text; return list; }
    bool operator==(const DesProblem& other) const { return code == other.code && names == other.names && text == other.text; }
};
// The result of a change to the overlay. A change with an error is not
// applied, and the overlay in force stays; the notes report rules that are in
// force but left out, or that refer to unregistered elements.
struct DesEdit { bool applied = false; std::vector<DesProblem> errors, notes; };

inline QStringList desStrings(const QJsonValue& array)
{
    QStringList strings;
    for (const auto& value : array.toArray()) strings << value.toString();
    return strings;
}

// The text form of a rule: "conditions → consequences", with ⊗ (or &)
// between conditions, commas between consequences and an optional priority in
// brackets at the end. "->" is read as the arrow.
using DesSets = QHash<QString, QStringList>;
// Returns whether a text is a valid key for a rule or an element: one or more
// letters, digits, "_", ".", "/" or "-".
inline bool desNamed(const QString& name)
{
    static const QRegularExpression valid(QStringLiteral("^[A-Za-z0-9_./-]+$"));
    return valid.match(name).hasMatch();
}
inline DesProblem desBadRuleName(const QString& key) { return {QStringLiteral("badRuleName"), {key}, QStringLiteral("\"%1\" is not a rule name").arg(key)}; }
inline DesProblem desBadElementName(const QString& rule, const QString& name)
{
    return {QStringLiteral("badElementName"), {rule, name}, QStringLiteral("%1: \"%2\" is not an element name").arg(rule, name)};
}
inline DesProblem desNoCondition(const QString& rule) { return {QStringLiteral("noCondition"), {rule}, QStringLiteral("%1 does not have a condition").arg(rule)}; }
// Checks a rule given as data in the same way desParse checks rule text: a
// valid key, valid element keys, and at least one condition. Returns the
// first problem found, or an empty problem.
inline DesProblem desCheck(const DesRule& rule)
{
    if (!desNamed(rule.key)) return desBadRuleName(rule.key);
    for (const QStringList* names : {&rule.needs, &rule.marks})
        for (const QString& name : *names)
            if (!desNamed(name)) return desBadElementName(rule.key, name);
    if (rule.needs.isEmpty()) return desNoCondition(rule.key);
    return {};
}
inline DesProblem desParse(const QString& key, QString body, DesRule& rule)
{
    static const QRegularExpression priority(QStringLiteral("\\[\\s*(-?\\d+)\\s*\\]\\s*$")), between(QStringLiteral("[⊗&,]"));
    rule = DesRule(); rule.key = key.trimmed();
    if (!desNamed(rule.key)) return desBadRuleName(rule.key);
    if (const auto found = priority.match(body); found.hasMatch()) { rule.priority = found.captured(1).toInt(); body.truncate(found.capturedStart()); }
    body.replace(QStringLiteral("->"), QStringLiteral("→"));
    const qsizetype arrow = body.indexOf(QChar(0x2192));
    if (arrow < 0 || body.indexOf(QChar(0x2192), arrow + 1) >= 0)
        return {QStringLiteral("noArrow"), {rule.key}, QStringLiteral("%1: a rule is written as conditions → consequences").arg(rule.key)};
    for (int side = 0; side < 2; ++side) {
        const QString part = side ? body.mid(arrow + 1) : body.left(arrow);
        for (const QString& piece : part.split(between)) {
            const QString word = piece.trimmed();
            if (word.isEmpty()) continue;
            if (!desNamed(word)) return desBadElementName(rule.key, word);
            (side ? rule.marks : rule.needs) << word;
        }
    }
    if (rule.needs.isEmpty()) return desNoCondition(rule.key);
    return {};
}
// "{R}" in a rule is replaced by each value of the set R in turn. Each
// expansion records the value of every set in it (binding).
struct DesExpansion { QString key, body; QJsonObject binding; };
inline QList<DesExpansion> desExpand(const QString& key, const QString& body, const DesSets& sets, const QJsonObject& bound = {})
{
    static const QRegularExpression slot(QStringLiteral("\\{([A-Za-z]\\w*)\\}"));
    const auto found = slot.match(key + QLatin1Char('\n') + body);
    if (!found.hasMatch() || !sets.contains(found.captured(1))) return {{key, body, bound}};
    QList<DesExpansion> all;
    for (const QString& value : sets.value(found.captured(1))) {
        QString eachKey = key, eachBody = body;
        eachKey.replace(found.captured(0), value); eachBody.replace(found.captured(0), value);
        QJsonObject binding = bound; binding.insert(found.captured(1), value);
        all += desExpand(eachKey, eachBody, sets, binding);
    }
    return all;
}
// Parses a block of rules, one "key: rule" to a line. "R = a b c" defines a
// set, and "#" starts a comment. Problems are appended to errors.
inline QList<DesRule> desRules(const QString& text, const QString& group, std::vector<DesProblem>& errors, DesSets sets = {})
{
    static const QRegularExpression set(QStringLiteral("^([A-Za-z]\\w*)\\s*=\\s*(.*)$")), space(QStringLiteral("\\s+"));
    QList<DesRule> rules;
    for (QString line : text.split(QLatin1Char('\n'))) {
        if (const qsizetype comment = line.indexOf(QLatin1Char('#')); comment >= 0) line.truncate(comment);
        line = line.trimmed();
        if (line.isEmpty()) continue;
        const qsizetype colon = line.indexOf(QLatin1Char(':'));
        if (colon < 0) {
            const auto found = set.match(line);
            if (found.hasMatch()) sets.insert(found.captured(1), found.captured(2).split(space, Qt::SkipEmptyParts));
            else errors.push_back({QStringLiteral("notRuleOrSet"), {line}, QStringLiteral("\"%1\" is neither a rule nor a set").arg(line)});
            continue;
        }
        const QString written = line.left(colon).trimmed();
        for (const auto& each : desExpand(written, line.mid(colon + 1), sets)) {
            DesRule rule;
            const DesProblem error = desParse(each.key, each.body, rule);
            if (!error.isEmpty()) { errors.push_back(error); continue; }
            rule.group = group; rule.binding = each.binding;
            if (!each.binding.isEmpty()) rule.family = written;
            rules << rule;
        }
    }
    return rules;
}

// A logical matrix in the or/and algebra.
struct DesMatrix {
    int rows = 0, columns = 0;
    std::vector<quint8> cells;
    DesMatrix() = default;
    DesMatrix(int r, int c) : rows(r), columns(c), cells(std::size_t(r) * std::size_t(c), 0) {}
    quint8& at(int r, int c) { return cells[std::size_t(r) * std::size_t(columns) + std::size_t(c)]; }
    quint8 at(int r, int c) const { return cells[std::size_t(r) * std::size_t(columns) + std::size_t(c)]; }
    // (A ⊗ b)_i = OR_j (a_ij AND b_j)
    std::vector<quint8> orAnd(const std::vector<quint8>& vector) const
    {
        std::vector<quint8> result(std::size_t(rows), 0);
        for (int r = 0; r < rows; ++r)
            for (int c = 0; c < columns && !result[std::size_t(r)]; ++c)
                if (at(r, c) && vector[std::size_t(c)]) result[std::size_t(r)] = 1;
        return result;
    }
    // (A ⊗ B)_ij = OR_k (a_ik AND b_kj)
    DesMatrix orAnd(const DesMatrix& other) const
    {
        DesMatrix result(rows, other.columns);
        for (int r = 0; r < rows; ++r)
            for (int k = 0; k < columns; ++k)
                if (at(r, k)) for (int c = 0; c < other.columns; ++c) if (other.at(k, c)) result.at(r, c) = 1;
        return result;
    }
    // Writes the matrix as rows of 0 and 1, and from() reads that form back.
    // An empty matrix keeps its width.
    QJsonObject json() const
    {
        QJsonArray lines;
        for (int r = 0; r < rows; ++r) {
            QString line; line.reserve(columns);
            for (int c = 0; c < columns; ++c) line += QLatin1Char(at(r, c) ? '1' : '0');
            lines.append(line);
        }
        return {{QStringLiteral("rows"), rows}, {QStringLiteral("columns"), columns}, {QStringLiteral("cells"), lines}};
    }
    static DesMatrix from(const QJsonObject& object)
    {
        DesMatrix matrix(object.value(QStringLiteral("rows")).toInt(), object.value(QStringLiteral("columns")).toInt());
        const QJsonArray lines = object.value(QStringLiteral("cells")).toArray();
        for (int r = 0; r < matrix.rows && r < lines.size(); ++r) {
            const QString line = lines.at(r).toString();
            for (int c = 0; c < matrix.columns && c < line.size(); ++c) matrix.at(r, c) = line.at(c) == QLatin1Char('1');
        }
        return matrix;
    }
};
inline std::vector<quint8> desNot(std::vector<quint8> vector)
{
    for (auto& value : vector) value = !value;
    return vector;
}
inline QString desBits(const std::vector<quint8>& vector)
{
    QString bits; bits.reserve(qsizetype(vector.size()));
    for (const auto value : vector) bits += QLatin1Char(value ? '1' : '0');
    return bits;
}
inline std::vector<quint8> desBits(const QString& bits)
{
    std::vector<quint8> vector(std::size_t(bits.size()));
    for (qsizetype i = 0; i < bits.size(); ++i) vector[std::size_t(i)] = bits.at(i) == QLatin1Char('1');
    return vector;
}

struct DesEvent {
    enum Kind : quint8 { Input, Refused, Fired, Started, Completed, Released, Output, AskedToFinish, Returned, Added, Removed };
    quint64 sequence = 0;
    qint64 at = 0;
    Kind kind = Input;
    QString key, label;
    quint64 token = 0;
    QString detail;          // for a refused event, the elements missing for its rule at that time
    static const char* name(Kind kind)
    {
        static const char* const names[] = {"input", "refused", "fired", "started", "completed", "released", "output",
                                            "askedToFinish", "returned", "added", "removed"};
        return names[kind];
    }
    QJsonObject json() const
    {
        return {{QStringLiteral("sequence"), qint64(sequence)}, {QStringLiteral("at"), at}, {QStringLiteral("kind"), QLatin1String(name(kind))},
                {QStringLiteral("key"), key}, {QStringLiteral("label"), label}, {QStringLiteral("token"), qint64(token)},
                {QStringLiteral("detail"), detail}};
    }
    static DesEvent from(const QJsonObject& object)
    {
        DesEvent event;
        event.detail = object.value(QStringLiteral("detail")).toString();
        event.sequence = quint64(object.value(QStringLiteral("sequence")).toDouble()); event.at = qint64(object.value(QStringLiteral("at")).toDouble());
        event.key = object.value(QStringLiteral("key")).toString(); event.label = object.value(QStringLiteral("label")).toString();
        event.token = quint64(object.value(QStringLiteral("token")).toDouble());
        const QString kind = object.value(QStringLiteral("kind")).toString();
        for (int k = Input; k <= Removed; ++k) if (kind == QLatin1String(name(Kind(k)))) event.kind = Kind(k);
        return event;
    }
};

// The hooks passed to the engine with a call: the owner, a QObject whose
// destruction removes the registration, and the callbacks run by the engine.
// A callback receives a part as a JSON object with at least "id", "data" and
// "holds". This layout is fixed; a later field is added at the end, and size
// records how much of the struct the caller filled in.
struct DesHooks {
    quint32 size = sizeof(DesHooks);
    QPointer<QObject> owner;
    std::function<void(const QJsonObject& part)> start, finish, produce;
    std::function<int(const QJsonObject& part, const QJsonArray& choices)> choose;
    std::function<void(const QJsonObject& notice)> notify;
    // Returns the reason the engine may not evaluate now, or an empty string
    // when it may. A module whose callbacks must not run inside the
    // application's paint registers one with the guard verb. While a guard
    // refuses, the engine records what arrives, refuses events that may not
    // wait, does not call any module callback, and evaluates from the event
    // loop once every guard allows it.
    std::function<QString()> refuse;
};
// The fields of the controller's elements and of their parts are described
// once, in the tables below. model(), marking(), exported(), the takeover
// (adopt()) and DesMirror read and write an element's fields through these
// tables, so a field added to a table is written and read by all of them, and
// a struct without one of the members, such as the mirror's part, leaves that
// field out. The flags say where a field is written and read:
//   DesDeclared  the registration's values: in the model and the export, taken over by adopt(), read into the mirror's model
//   DesComputed  values derived by the engine from the rule base: in the model only, read into the mirror's model
//   DesMarked    the state: in the marking and the export, taken over by adopt(), read into the mirror's marking
enum DesIn : unsigned { DesDeclared = 1, DesComputed = 2, DesMarked = 4 };
template <unsigned In, typename Get>
struct DesField { const char* name; Get get; static constexpr unsigned in = In; };
template <unsigned In, typename Get>
constexpr DesField<In, Get> desField(const char* name, Get get) { return {name, get}; }

// How each type of field is written to JSON and read back.
namespace desjson {
inline QJsonValue put(const QString& v) { return v; }
inline QJsonValue put(bool v) { return v; }
inline QJsonValue put(int v) { return v; }
inline QJsonValue put(quint64 v) { return qint64(v); }
inline QJsonValue put(qint64 v) { return v; }
inline QJsonValue put(const QJsonObject& v) { return v; }
inline QJsonValue put(const QStringList& v) { return QJsonArray::fromStringList(v); }
inline QJsonValue put(const std::vector<int>& v) { QJsonArray all; for (const int i : v) all.append(i); return all; }
inline QJsonValue put(DesInput::Kind v) { return DesInput::name(v); }
inline QJsonValue put(const DesProblem& v) { return v.text; }
template <typename Part> QJsonValue put(const std::vector<Part>& parts);
inline void get(const QJsonValue& j, QString& v) { v = j.toString(); }
inline void get(const QJsonValue& j, bool& v) { v = j.toBool(); }
inline void get(const QJsonValue& j, int& v) { v = j.toInt(); }
inline void get(const QJsonValue& j, quint64& v) { v = quint64(j.toDouble()); }
inline void get(const QJsonValue& j, qint64& v) { v = qint64(j.toDouble()); }
inline void get(const QJsonValue& j, QJsonObject& v) { v = j.toObject(); }
inline void get(const QJsonValue& j, QStringList& v) { v = desStrings(j); }
inline void get(const QJsonValue& j, std::vector<int>& v) { v.clear(); for (const auto& i : j.toArray()) v.push_back(i.toInt()); }
inline void get(const QJsonValue& j, DesInput::Kind& v) { v = DesInput::Kind(std::max(0, DesInput::kindOf(j))); }
template <typename Part> void get(const QJsonValue& j, std::vector<Part>& parts);
} // namespace desjson

// Writes the fields of `element` that are selected by `In` and present in its
// type.
template <unsigned In, typename Element, typename Fields>
void desWrite(const Element& element, const Fields& fields, QJsonObject& out)
{
    std::apply([&](const auto&... field) {
        ([&](const auto& f) {
            using F = std::decay_t<decltype(f)>;
            if constexpr ((F::in & In) != 0 && std::is_invocable_v<decltype(f.get), const Element&>)
                out.insert(QLatin1String(f.name), desjson::put(f.get(element)));
        }(field), ...);
    }, fields);
}
// Reads those fields back; a field missing from the object keeps its value.
template <unsigned In, typename Element, typename Fields>
void desRead(Element& element, const Fields& fields, const QJsonObject& in)
{
    std::apply([&](const auto&... field) {
        ([&](const auto& f) {
            using F = std::decay_t<decltype(f)>;
            if constexpr ((F::in & In) != 0 && std::is_invocable_v<decltype(f.get), Element&>)
                if (const QJsonValue value = in.value(QLatin1String(f.name)); !value.isUndefined()) desjson::get(value, f.get(element));
        }(field), ...);
    }, fields);
}
// Writes one object per element, with the fields selected by `In`.
template <unsigned In, typename Element, typename Fields>
QJsonArray desList(const std::vector<Element>& elements, const Fields& fields)
{
    QJsonArray all;
    for (const auto& element : elements) { QJsonObject object; desWrite<In>(element, fields, object); all.append(object); }
    return all;
}

#define QTRA_DES_FIELD(in, json, member) ::qtra::desField<in>(json, [](auto& e) -> decltype((e.member)) { return e.member; })
constexpr auto desPartFields()
{
    return std::make_tuple(QTRA_DES_FIELD(DesMarked, "id", id), QTRA_DES_FIELD(DesMarked, "data", data),
                           QTRA_DES_FIELD(DesMarked, "since", since), QTRA_DES_FIELD(DesMarked, "turn", turn),
                           QTRA_DES_FIELD(DesMarked, "holds", holds), QTRA_DES_FIELD(DesMarked, "conditions", conditions),
                           QTRA_DES_FIELD(DesMarked, "asked", asked));
}
constexpr auto desJobFields()
{
    return std::make_tuple(QTRA_DES_FIELD(DesDeclared, "key", key), QTRA_DES_FIELD(DesDeclared, "label", label),
                           QTRA_DES_FIELD(DesDeclared, "group", group), QTRA_DES_FIELD(DesDeclared, "givesWay", givesWay),
                           QTRA_DES_FIELD(DesDeclared, "attrs", attrs),
                           QTRA_DES_FIELD(DesDeclared, "finishOnDrain", finishOnDrain),
                           QTRA_DES_FIELD(DesDeclared, "completionInputs", completionInputs),
                           QTRA_DES_FIELD(DesMarked, "active", active), QTRA_DES_FIELD(DesMarked, "done", done),
                           QTRA_DES_FIELD(DesMarked, "started", started), QTRA_DES_FIELD(DesMarked, "completed", completed),
                           QTRA_DES_FIELD(DesMarked, "lastStarted", lastStarted), QTRA_DES_FIELD(DesMarked, "lastCompleted", lastCompleted));
}
constexpr auto desResourceFields()
{
    return std::make_tuple(QTRA_DES_FIELD(DesDeclared, "key", key), QTRA_DES_FIELD(DesDeclared, "label", label),
                           QTRA_DES_FIELD(DesDeclared, "group", group), QTRA_DES_FIELD(DesDeclared, "capacity", capacity),
                           QTRA_DES_FIELD(DesDeclared, "attrs", attrs),
                           QTRA_DES_FIELD(DesMarked, "idle", idle), QTRA_DES_FIELD(DesMarked, "up", up), QTRA_DES_FIELD(DesMarked, "reason", reason),
                           QTRA_DES_FIELD(DesMarked, "taken", taken), QTRA_DES_FIELD(DesMarked, "released", released),
                           QTRA_DES_FIELD(DesMarked, "lastTaken", lastTaken), QTRA_DES_FIELD(DesMarked, "lastReleased", lastReleased));
}
constexpr auto desInputFields()
{
    return std::make_tuple(QTRA_DES_FIELD(DesDeclared, "key", key), QTRA_DES_FIELD(DesDeclared, "label", label),
                           QTRA_DES_FIELD(DesDeclared, "group", group), QTRA_DES_FIELD(DesDeclared, "admit", kind),
                           QTRA_DES_FIELD(DesDeclared, "attrs", attrs),
                           QTRA_DES_FIELD(DesMarked, "on", on), QTRA_DES_FIELD(DesMarked, "waiting", waiting),
                           QTRA_DES_FIELD(DesMarked, "posted", posted), QTRA_DES_FIELD(DesMarked, "refused", refused),
                           QTRA_DES_FIELD(DesMarked, "lastPosted", lastPosted));
}
constexpr auto desOutputFields()
{
    return std::make_tuple(QTRA_DES_FIELD(DesDeclared, "key", key), QTRA_DES_FIELD(DesDeclared, "label", label),
                           QTRA_DES_FIELD(DesDeclared, "group", group), QTRA_DES_FIELD(DesDeclared, "attrs", attrs),
                           QTRA_DES_FIELD(DesMarked, "count", count), QTRA_DES_FIELD(DesMarked, "lastEmitted", lastEmitted));
}
// A rule's own fields (DesRule::json) are its declaration; this table holds
// the fields derived by the engine for the rule, and the rule's counters.
constexpr auto desRuleFields()
{
    return std::make_tuple(QTRA_DES_FIELD(DesComputed, "source", source), QTRA_DES_FIELD(DesComputed, "why", why),
                           QTRA_DES_FIELD(DesComputed, "missing", missing), QTRA_DES_FIELD(DesComputed, "resolved", resolved),
                           QTRA_DES_FIELD(DesComputed, "refused", refused), QTRA_DES_FIELD(DesComputed, "dispatch", dispatch),
                           QTRA_DES_FIELD(DesComputed, "needJobs", needJobs), QTRA_DES_FIELD(DesComputed, "needResources", needResources),
                           QTRA_DES_FIELD(DesComputed, "needInputs", needInputs), QTRA_DES_FIELD(DesComputed, "startJobs", startJobs),
                           QTRA_DES_FIELD(DesComputed, "releaseResources", releaseResources),
                           QTRA_DES_FIELD(DesComputed, "emitOutputs", emitOutputs), QTRA_DES_FIELD(DesComputed, "feedInputs", feedInputs),
                           QTRA_DES_FIELD(DesMarked, "fired", fired), QTRA_DES_FIELD(DesMarked, "lastFired", lastFired));
}
#undef QTRA_DES_FIELD

namespace desjson {
template <typename Part> QJsonValue put(const std::vector<Part>& parts) { return desList<DesMarked>(parts, desPartFields()); }
template <typename Part> void get(const QJsonValue& j, std::vector<Part>& parts)
{
    parts.clear();
    for (const auto& value : j.toArray()) { Part part; desRead<DesMarked>(part, desPartFields(), value.toObject()); parts.push_back(std::move(part)); }
}
} // namespace desjson

// The engine as seen from outside it. Its two functions are the whole binary
// interface between a module and whichever engine is installed.
class DesEngine {
public:
    virtual ~DesEngine() = default;
    // Runs one verb. The result has "error" when the verb failed.
    virtual QJsonObject call(const QString& verb, const QJsonObject& arguments, const DesHooks* hooks) = 0;
    // Copies the callbacks held by this engine into table, by "kind:key", for
    // the engine that replaces it.
    virtual void hooksInto(QHash<QString, DesHooks>& table) const = 0;
};

// The engine defined in this header. A module whose copy of this header
// defines a higher version than the installed engine's replaces the installed
// engine when it acquires the port; see Des::acquire() and install().
class DesMachine final : public QObject, public DesEngine {
public:
    // These are enumerators and not static members. A static constant that is
    // bound to a reference anywhere is emitted as a symbol with vague linkage.
    // With default visibility, GCC marks that symbol STB_GNU_UNIQUE, and the
    // dynamic loader gives every module one copy for the whole process, even
    // though each module is opened on its own, so a module compiled with a
    // newer engine would read the installed engine's number. Modules built
    // through agent_module() or the build oracle keep such a symbol local
    // (hidden visibility and agent_module.map), and the enumerators keep the
    // number right in a module built with default visibility too.
    enum : int { version = 9 };
    // A digest of this header's engine code: the text from the top of this
    // file to the end of DesMachine, except this function's line, with its
    // comments removed and its whitespace collapsed (declarations_digest in
    // tools/module_interface.py), so a comment edit leaves the digest as it is.
    // tests/test_engine_identity.py computes the digest again and fails when it
    // differs from the one stated here; its message asks for a new version
    // together with the new digest. The test does not check the version
    // itself. The port reports a module whose engine has the installed
    // engine's version and a different digest (Des::engineMismatches).
    static const char* codeDigest() { return "fb92db3a80ca238e"; }
    enum : qint64 { never = std::numeric_limits<qint64>::min() / 4 };

    // Installs this engine on the port. An engine already installed hands over
    // its state and its callbacks first, then stops and deletes itself.
    static void install(QObject* port)
    {
        auto* previous = static_cast<DesEngine*>(port->property("qtraDesEngine").value<void*>());
        auto* machine = new DesMachine(port);
        if (previous) {
            QHash<QString, DesHooks> hooks;
            previous->hooksInto(hooks);
            machine->adopt(previous->call(QStringLiteral("export"), {}, nullptr), hooks);
            previous->call(QStringLiteral("retire"), {}, nullptr);
        }
        port->setProperty("qtraDesEngine", QVariant::fromValue<void*>(static_cast<DesEngine*>(machine)));
        port->setProperty("qtraDesEngineVersion", version);
        if (previous) machine->request();
    }

    QJsonObject call(const QString& verb, const QJsonObject& a, const DesHooks* given) override
    {
        if (QThread::currentThread() != thread()) return fail(QStringLiteral("The controller runs on the GUI thread."));
        if (retired_) return fail(QStringLiteral("This engine was replaced."));
        // Only the fields covered by the caller's size are read.
        const DesHooks hooks = covered(given);
        for (const auto& each : verbTable()) if (verb == QLatin1String(each.name)) return each.run(*this, a, hooks);
        return fail(QStringLiteral("\"%1\" is not a verb of the controller").arg(verb));
    }
    static QJsonObject fail(const QString& message) { return {{QStringLiteral("error"), message}}; }
    static QString keyOf(const QJsonObject& a) { return a.value(QStringLiteral("key")).toString(); }
    static quint64 tokenOf(const QJsonObject& a) { return quint64(a.value(QStringLiteral("token")).toDouble()); }
    // The verbs. call() runs them from this table, and the version verb lists
    // their names from it.
    struct Verb { const char* name; QJsonObject (*run)(DesMachine& m, const QJsonObject& a, const DesHooks& hooks); };
    static const std::vector<Verb>& verbTable()
    {
        using A = const QJsonObject&;
        using H = const DesHooks&;
        static const std::vector<Verb> table{
            {"post", [](DesMachine& m, A a, H) { return m.post(keyOf(a), a.value(QStringLiteral("data")).toObject()); }},
            {"complete", [](DesMachine& m, A a, H) {
                return QJsonObject{{QStringLiteral("done"), m.complete(keyOf(a), tokenOf(a), a.value(QStringLiteral("outcome")).toObject(), a.value(QStringLiteral("continuation")).toString())}}; }},
            {"drain", [](DesMachine& m, A a, H) { return m.producerDrain(a.value(QStringLiteral("action")).toString(QStringLiteral("status"))); }},
            {"ask", [](DesMachine& m, A a, H) { return m.ask(a.value(QStringLiteral("what")).toString(), keyOf(a)); }},
            {"revision", [](DesMachine& m, A, H) {
                return QJsonObject{{QStringLiteral("structure"), qint64(m.structure_)}, {QStringLiteral("state"), qint64(m.state_)},
                                   {QStringLiteral("attrs"), qint64(m.attrsRevision_)}}; }},
            {"level", [](DesMachine& m, A a, H) { m.setLevel(keyOf(a), a.value(QStringLiteral("on")).toBool()); return QJsonObject(); }},
            {"service", [](DesMachine& m, A a, H) {
                m.setUp(keyOf(a), a.value(QStringLiteral("up")).toBool(), a.value(QStringLiteral("reason")).toString()); return QJsonObject(); }},
            {"withdraw", [](DesMachine& m, A a, H) { return QJsonObject{{QStringLiteral("done"), m.withdraw(keyOf(a), tokenOf(a))}}; }},
            {"batch", [](DesMachine& m, A a, H) {
                if (a.value(QStringLiteral("open")).toBool()) ++m.defer_;
                else if (m.defer_ > 0 && --m.defer_ == 0 && m.pending_) m.settle();
                return QJsonObject(); }},
            {"declare", [](DesMachine& m, A a, H hooks) { return m.declareVerb(a, hooks); }},
            {"rule", [](DesMachine& m, A a, H hooks) { return m.ruleVerb(a, hooks); }},
            {"rules", [](DesMachine& m, A a, H hooks) { return m.rulesVerb(a, hooks); }},
            {"overlay", [](DesMachine& m, A a, H) {
                return json(m.setOverlay(a.value(QStringLiteral("source")).toString(QStringLiteral("agent")), a.value(QStringLiteral("document")).toObject())); }},
            {"ruleFile", [](DesMachine& m, A a, H) {
                m.useRuleFile(a.value(QStringLiteral("path")).toString()); return QJsonObject{{QStringLiteral("problems"), DesProblem::json(m.fileProblems_)}}; }},
            {"policy", [](DesMachine& m, A a, H hooks) {
                if (!hooks.owner || !hooks.choose) return fail(QStringLiteral("A dispatching rule needs an owner and a callback."));
                const QString key = a.value(QStringLiteral("place")).toString();
                const DesProblem problem = ownerConflict(key, hooks.owner, m.policies_.value(key).owner);
                m.note(hooks.owner, QStringLiteral("policy:") + key, problem);
                if (!problem.isEmpty()) return QJsonObject{{QStringLiteral("problem"), problem.json()}};
                m.policies_.insert(key, hooks); m.watch(hooks.owner);
                return QJsonObject(); }},
            {"listen", [](DesMachine& m, A a, H hooks) {
                if (!hooks.owner || !hooks.notify) return fail(QStringLiteral("A listener needs an owner and a callback."));
                m.listeners_.push_back({hooks, a.value(QStringLiteral("events")).toBool()}); m.watch(hooks.owner);
                return QJsonObject(); }},
            {"attrs", [](DesMachine& m, A a, H hooks) { return m.attrsVerb(a, hooks); }},
            {"guard", [](DesMachine& m, A, H hooks) {
                if (!hooks.owner || !hooks.refuse) return fail(QStringLiteral("A guard needs an owner and a callback."));
                m.guards_.push_back(hooks); m.watch(hooks.owner);
                return QJsonObject(); }},
            {"forget", [](DesMachine& m, A, H hooks) { if (hooks.owner) m.removeOwner(hooks.owner); return QJsonObject(); }},
            {"model", [](DesMachine& m, A, H) { return m.model(); }},
            {"marking", [](DesMachine& m, A a, H) { return m.marking(quint64(a.value(QStringLiteral("since")).toDouble())); }},
            {"status", [](DesMachine& m, A, H) { return m.status(); }},
            {"version", [](DesMachine&, A, H) {
                return QJsonObject{{QStringLiteral("engine"), int(version)}, {QStringLiteral("digest"), QString::fromLatin1(codeDigest())},
                                   {QStringLiteral("verbs"), QJsonArray::fromStringList(verbs())}}; }},
            {"export", [](DesMachine& m, A, H) { return m.exported(); }},
            {"retire", [](DesMachine& m, A, H) { m.retire(); return QJsonObject(); }}};
        return table;
    }
    static QStringList verbs()
    {
        QStringList names;
        for (const auto& each : verbTable()) names << QLatin1String(each.name);
        return names;
    }
    QJsonObject declareVerb(const QJsonObject& a, const DesHooks& hooks)
    {
        QObject* owner = hooks.owner.data();
        if (!owner) return fail(QStringLiteral("A registration needs the object it leaves with."));
        const QString key = keyOf(a), kind = a.value(QStringLiteral("kind")).toString(), label = a.value(QStringLiteral("label")).toString(),
                      group = a.value(QStringLiteral("group")).toString();
        DesProblem problem{QStringLiteral("noSuchKind"), {kind}, QStringLiteral("\"%1\" is not a kind of element").arg(kind)};
        if (kind == QLatin1String("job")) problem = addJob(owner, key, label, group, a.value(QStringLiteral("givesWay")).toBool(true), a.value(QStringLiteral("finishOnDrain")).toBool(),
                                                                  desStrings(a.value(QStringLiteral("completionInputs"))), hooks);
        else if (kind == QLatin1String("resource")) problem = addResource(owner, key, label, group, a.value(QStringLiteral("capacity")).toInt(1));
        else if (kind == QLatin1String("input")) {
            const int admit = DesInput::kindOf(a.value(QStringLiteral("admit")));
            problem = admit < 0 ? DesProblem{QStringLiteral("noSuchAdmit"), {key, a.value(QStringLiteral("admit")).toString()},
                                             QStringLiteral("\"%1\" admits events as \"%2\"; the kind must be queue, now, latest or condition")
                                                 .arg(key, a.value(QStringLiteral("admit")).toString())}
                                : addInput(owner, key, label, group, admit);
        }
        else if (kind == QLatin1String("output")) problem = addOutput(owner, key, label, group, hooks);
        // A declaration that failed stays in the problems until its owner is
        // removed or declares the element again.
        note(owner, QStringLiteral("element:") + key, problem);
        if (!problem.isEmpty()) return {{QStringLiteral("error"), problem.text}, {QStringLiteral("problem"), problem.json()}};
        if (QJsonObject* attrs = attrsOf(key)) *attrs = a.value(QStringLiteral("attrs")).toObject();
        return {};
    }
    // Returns the attributes of the element with this key, whatever its kind,
    // and, when owner is given, sets *owner to the element's owner.
    QJsonObject* attrsOf(const QString& key, QObject** owner = nullptr)
    {
        QJsonObject* found = nullptr;
        const auto look = [&](auto& elements) {
            if (const int i = find(elements, key); i >= 0 && !found) {
                found = &elements[std::size_t(i)].attrs;
                if (owner) *owner = elements[std::size_t(i)].owner;
            }
        };
        look(jobs_); look(resources_); look(inputs_); look(outputs_);
        return found;
    }
    // Replaces the attributes given to an element by its owner for a view,
    // such as a size that changes with the window. The attributes' revision
    // changes, so a mirror reads the elements' attributes again
    // (DesMirror::refresh).
    QJsonObject attrsVerb(const QJsonObject& a, const DesHooks& hooks)
    {
        const QString key = keyOf(a);
        QObject* owner = nullptr;
        QJsonObject* current = attrsOf(key, &owner);
        if (!current) return fail(QStringLiteral("\"%1\" is not a registered element").arg(key));
        if (!hooks.owner) return fail(QStringLiteral("An attribute update needs an owner."));
        const DesProblem problem = ownerConflict(key, hooks.owner, owner);
        note(hooks.owner, QStringLiteral("attrs:") + key, problem);
        if (!problem.isEmpty()) return {{QStringLiteral("error"), problem.text}, {QStringLiteral("problem"), problem.json()}};
        const QJsonObject attrs = a.value(QStringLiteral("attrs")).toObject();
        if (attrs == *current) return {};
        *current = attrs;
        // Attributes are not part of the structure: a change raises only their
        // own revision, and the engine does not rebuild anything for them.
        ++attrsRevision_;
        return {};
    }
    QJsonObject ruleVerb(const QJsonObject& a, const DesHooks& hooks)
    {
        QObject* owner = hooks.owner.data();
        if (!owner) return fail(QStringLiteral("A registration needs the object it leaves with."));
        const QString key = keyOf(a);
        const DesRule rule = DesRule::from(a);
        DesProblem problem = desCheck(rule);
        if (problem.isEmpty()) problem = declare(owner, rule);
        note(owner, QStringLiteral("rule:") + key, problem);
        if (!problem.isEmpty()) return {{QStringLiteral("problem"), problem.json()}};
        rebuild();
        const int index = find(rules_, key);
        // A rule that can fire now fires at once, as a rule registered as text
        // does.
        request();
        if (index >= 0 && rules_[std::size_t(index)].refused) return {{QStringLiteral("problem"), rules_[std::size_t(index)].why.json()}};
        return {};
    }
    QJsonObject rulesVerb(const QJsonObject& a, const DesHooks& hooks)
    {
        QObject* owner = hooks.owner.data();
        if (!owner) return fail(QStringLiteral("A registration needs the object it leaves with."));
        std::vector<DesProblem> problems;
        QStringList keys;
        const QString group = a.value(QStringLiteral("group")).toString();
        for (auto& rule : desRules(a.value(QStringLiteral("text")).toString(), group, problems)) {
            const QString key = rule.key;
            const DesProblem problem = declare(owner, std::move(rule));
            if (problem.isEmpty()) keys << key;
            else problems.push_back(problem);
        }
        // The problems found in the text stay in the problems list until the
        // owner is removed or registers the same group's text again.
        note(owner, QStringLiteral("text:") + group, problems);
        rebuild();
        for (const auto& each : std::as_const(keys))
            if (const int index = find(rules_, each); index >= 0 && rules_[std::size_t(index)].refused) problems.push_back(rules_[std::size_t(index)].why);
        request();
        return {{QStringLiteral("problems"), DesProblem::json(problems)}};
    }
    // Copies the hooks filled in by the caller: a caller built from an older
    // header passes a smaller DesHooks, and the fields after its size stay
    // empty.
    static DesHooks covered(const DesHooks* given)
    {
        DesHooks hooks;
        if (!given) return hooks;
        const DesHooks layout;
        const auto within = [&](const auto& field) {
            return std::size_t(reinterpret_cast<const char*>(&field) - reinterpret_cast<const char*>(&layout)) + sizeof(field) <= given->size;
        };
        if (within(layout.owner)) hooks.owner = given->owner;
        if (within(layout.start)) hooks.start = given->start;
        if (within(layout.finish)) hooks.finish = given->finish;
        if (within(layout.produce)) hooks.produce = given->produce;
        if (within(layout.choose)) hooks.choose = given->choose;
        if (within(layout.notify)) hooks.notify = given->notify;
        if (within(layout.refuse)) hooks.refuse = given->refuse;
        return hooks;
    }
    void hooksInto(QHash<QString, DesHooks>& table) const override
    {
        const auto ownerOnly = [](QObject* owner) { DesHooks hooks; hooks.owner = owner; return hooks; };
        for (const auto& job : jobs_) table.insert(QStringLiteral("job:") + job.key, job.hooks);
        for (const auto& resource : resources_) table.insert(QStringLiteral("resource:") + resource.key, ownerOnly(resource.owner));
        for (const auto& input : inputs_) table.insert(QStringLiteral("input:") + input.key, ownerOnly(input.owner));
        for (const auto& output : outputs_) table.insert(QStringLiteral("output:") + output.key, output.hooks);
        for (const auto& declared : declared_) table.insert(QStringLiteral("rule:") + declared.rule.key, ownerOnly(declared.owner));
        for (auto policy = policies_.begin(); policy != policies_.end(); ++policy) table.insert(QStringLiteral("policy:") + policy.key(), policy.value());
        for (std::size_t i = 0; i < listeners_.size(); ++i)
            table.insert(QStringLiteral("listen:%1:%2").arg(listeners_[i].events ? 1 : 0).arg(i), listeners_[i].hooks);
        // A note's key is its index in the exported list.
        for (std::size_t i = 0; i < notes_.size(); ++i) table.insert(QStringLiteral("note:%1").arg(i), ownerOnly(notes_[i].owner));
        for (std::size_t i = 0; i < guards_.size(); ++i) table.insert(QStringLiteral("guard:%1").arg(i), guards_[i]);
    }

private:
    // A token as kept by the engine.
    struct Part {
        quint64 id = 0;
        QJsonObject data;
        qint64 since = 0;        // engine clock, in ms, when it entered its place
        quint64 turn = 0;        // arrival number at its place; the dispatcher serves the lower first
        QStringList holds;       // keys of the resources taken on its way and not yet released
        QStringList conditions;  // keys of the condition inputs read by its rules on its way
        bool asked = false;      // its job was already asked to finish
        // Written and read through desPartFields(), as every part is.
        QJsonObject json() const { QJsonObject object; desWrite<DesMarked>(*this, desPartFields(), object); return object; }
        static Part from(const QJsonObject& object) { Part part; desRead<DesMarked>(part, desPartFields(), object); return part; }
    };
    static std::vector<Part> parts(const QJsonValue& array) { std::vector<Part> all; desjson::get(array, all); return all; }

    // The fields of each kind are written and read through its table
    // (desJobFields() and the others above); a member added here must be
    // added to the table as well.
    struct Job {
        QString key, label, group;
        QJsonObject attrs;                    // attributes given by the owner for a view
        QPointer<QObject> owner;
        DesHooks hooks;
        bool givesWay = true, finishOnDrain = false;
        QStringList completionInputs;
        std::vector<Part> active, done;       // in progress, and complete but not yet consumed by a rule
        quint64 started = 0, completed = 0;
        qint64 lastStarted = never, lastCompleted = never;
    };
    struct Resource {
        QString key, label, group;
        QJsonObject attrs;
        QPointer<QObject> owner;
        int capacity = 1, idle = 1;
        bool up = true;                       // out of service while false: r_c is 0 even when the resource is idle
        QString reason;
        quint64 taken = 0, released = 0;
        qint64 lastTaken = never, lastReleased = never;
    };
    struct Input {
        QString key, label, group;
        QJsonObject attrs;
        QPointer<QObject> owner;
        DesInput::Kind kind = DesInput::Queue;
        std::vector<Part> waiting;
        bool on = false;
        quint64 posted = 0, refused = 0;
        qint64 lastPosted = never;
        bool condition() const { return kind == DesInput::Condition; }
    };
    struct Output {
        QString key, label, group;
        QJsonObject attrs;
        QPointer<QObject> owner;
        DesHooks hooks;
        quint64 count = 0;
        qint64 lastEmitted = never;
    };
    struct Rule : DesRule {
        QString source;          // empty for a module's rule, otherwise the source of the overlay that contains the rule
        std::vector<int> needJobs, needResources, needInputs, startJobs, releaseResources, emitOutputs, feedInputs;
        QStringList missing;     // keys of unregistered elements
        bool resolved = false;   // every job, resource and input in its conditions is registered
        bool refused = false;    // left out of the matrices; why holds the reason
        DesProblem why;
        int dispatch = -1;       // its component of u_D, or -1 when it does not compete with another rule
        quint64 fired = 0;
        qint64 lastFired = never;
    };
    struct Declared { QPointer<QObject> owner; DesRule rule; };
    // A registration's problem: rule text that does not parse, a rule that
    // fails desCheck, a declaration that failed. about identifies the
    // registration ("text:<group>", "rule:<key>", "element:<key>",
    // "attrs:<key>", "policy:<place>").
    struct Note { QPointer<QObject> owner; QString about; DesProblem problem; };
    struct Overlay { QString source; std::vector<DesRule> rules; QStringList off; };
    struct Listener { DesHooks hooks; bool events = false; };

    explicit DesMachine(QObject* port) : QObject(port) { setObjectName(QStringLiteral("qtraDesEngine")); clock_.start(); }
    qint64 now() const { return origin_ + clock_.elapsed(); }
    template <typename Element>
    static int find(const std::vector<Element>& elements, const QString& key)
    {
        for (std::size_t i = 0; i < elements.size(); ++i) if (elements[i].key == key) return int(i);
        return -1;
    }
    void watch(QObject* owner)
    {
        if (owner && !watched_.contains(owner))
            watched_.insert(owner, connect(owner, &QObject::destroyed, this, [this, owner] { removeOwner(owner); }));
    }
    void log(DesEvent::Kind kind, const QString& key, const QString& label, quint64 token, const QString& detail = {})
    {
        if (events_.size() >= 128) events_.erase(events_.begin(), events_.begin() + 32);
        events_.push_back({++sequence_, now(), kind, key, label.isEmpty() ? key : label, token, detail});
        // Listeners that asked for the events receive each one as it happens.
        if (listeners_.empty()) return;
        QJsonObject notice = events_.back().json();
        notice.insert(QStringLiteral("notice"), QStringLiteral("event"));
        const auto listeners = listeners_;
        for (const auto& listener : listeners) if (listener.events && listener.hooks.owner && listener.hooks.notify) listener.hooks.notify(notice);
    }
    void request()
    {
        ++state_;
        if (defer_) { pending_ = true; return; }
        settle();
    }

    // The owner object identifies the client; its name is only for diagnostics.
    static DesProblem ownerConflict(const QString& key, QObject* incoming, QObject* current)
    {
        if (!current || current == incoming) return {};
        const QString name = current->objectName().isEmpty() ? QString::fromLatin1(current->metaObject()->className()) : current->objectName();
        return {QStringLiteral("ownerTaken"), {key, name}, QStringLiteral("\"%1\" belongs to %2").arg(key, name)};
    }
    DesProblem taken(QObject* owner, const QString& key, int kind)
    {
        const auto check = [&](auto& elements, int existingKind) -> DesProblem {
            const int i = find(elements, key);
            if (i < 0) return {};
            const DesProblem conflict = ownerConflict(key, owner, elements[std::size_t(i)].owner);
            if (kind == existingKind) return conflict;
            QString text = QStringLiteral("\"%1\" already identifies an element of another kind; the second registration was not made").arg(key);
            if (!conflict.isEmpty()) text += QStringLiteral(". ") + conflict.text;
            return {QStringLiteral("kindTaken"), conflict.isEmpty() ? QStringList{key} : conflict.names, text};
        };
        for (const auto& problem : {check(jobs_, 0), check(resources_, 1), check(inputs_, 2), check(outputs_, 3)})
            if (!problem.isEmpty()) return problem;
        return {};
    }
    void note(QObject* owner, const QString& about, const DesProblem& problem)
    {
        note(owner, about, problem.isEmpty() ? std::vector<DesProblem>() : std::vector<DesProblem>{problem});
    }
    // Records the problems found in one of an owner's registrations, replacing
    // the problems recorded for the same registration before; an empty list
    // clears them. The notes are removed with their owner.
    void note(QObject* owner, const QString& about, const std::vector<DesProblem>& problems)
    {
        const auto same = [&](const Note& n) { return n.owner == owner && n.about == about; };
        const bool had = std::any_of(notes_.begin(), notes_.end(), same);
        if (!had && problems.empty()) return;
        notes_.erase(std::remove_if(notes_.begin(), notes_.end(), same), notes_.end());
        for (const auto& problem : problems) notes_.push_back({owner, about, problem});
        watch(owner);
        ++structure_;
    }
    template <typename Element>
    Element& put(std::vector<Element>& elements, Element element)
    {
        watch(element.owner);
        dirty_ = true; ++structure_;
        log(DesEvent::Added, element.key, element.label, 0);
        const int existing = find(elements, element.key);
        if (existing >= 0) { elements[std::size_t(existing)] = std::move(element); return elements[std::size_t(existing)]; }
        elements.push_back(std::move(element)); return elements.back();
    }
    DesProblem addJob(QObject* owner, const QString& key, const QString& label, const QString& group, bool givesWay,
                      bool finishOnDrain, const QStringList& completionInputs, const DesHooks& hooks)
    {
        if (const DesProblem problem = taken(owner, key, 0); !problem.isEmpty()) return problem;
        // A replaced job's parts are removed with it, because the new module
        // did not start them, and the resources held by them return to idle.
        if (const int existing = find(jobs_, key); existing >= 0)
            for (const auto* tokens : {&jobs_[std::size_t(existing)].active, &jobs_[std::size_t(existing)].done})
                for (const auto& token : *tokens) giveBack(token);
        Job job; job.key = key; job.label = label; job.group = group; job.owner = owner; job.hooks = hooks; job.givesWay = givesWay; job.finishOnDrain = finishOnDrain;
        job.completionInputs = completionInputs;
        put(jobs_, std::move(job));
        return {};
    }
    DesProblem addResource(QObject* owner, const QString& key, const QString& label, const QString& group, int capacity)
    {
        if (const DesProblem problem = taken(owner, key, 1); !problem.isEmpty()) return problem;
        // A resource's marking belongs to the controller and not to its module:
        // a resource that is registered again keeps the units held by other
        // modules' parts.
        Resource resource; resource.key = key; resource.label = label; resource.group = group; resource.owner = owner;
        resource.capacity = std::max(1, capacity);
        if (const int existing = find(resources_, key); existing >= 0) {
            const Resource& before = resources_[std::size_t(existing)];
            resource.up = before.up; resource.reason = before.reason; resource.taken = before.taken; resource.released = before.released;
            resource.lastTaken = before.lastTaken; resource.lastReleased = before.lastReleased;
        }
        resource.idle = std::max(0, resource.capacity - holdersOf(key));
        put(resources_, std::move(resource));
        return {};
    }
    DesProblem addInput(QObject* owner, const QString& key, const QString& label, const QString& group, int kind)
    {
        if (const DesProblem problem = taken(owner, key, 2); !problem.isEmpty()) return problem;
        Input input; input.key = key; input.label = label; input.group = group; input.owner = owner; input.kind = DesInput::Kind(kind);
        put(inputs_, std::move(input));
        return {};
    }
    DesProblem addOutput(QObject* owner, const QString& key, const QString& label, const QString& group, const DesHooks& hooks)
    {
        if (const DesProblem problem = taken(owner, key, 3); !problem.isEmpty()) return problem;
        Output output; output.key = key; output.label = label; output.group = group; output.owner = owner; output.hooks = hooks;
        if (const int existing = find(outputs_, key); existing >= 0) { output.count = outputs_[std::size_t(existing)].count; output.lastEmitted = outputs_[std::size_t(existing)].lastEmitted; }
        put(outputs_, std::move(output));
        return {};
    }
    // Returns a rule's change stamp: the stamp recorded when its key last had
    // the same text, or a new stamp. A module generation that declares its
    // rules again unchanged keeps their order.
    quint64 stamp(const DesRule& rule)
    {
        const QString text = rule.text();
        auto known = stamps_.find(rule.key);
        if (known != stamps_.end() && known->first == text) return known->second;
        stamps_.insert(rule.key, {text, ++changes_});
        return changes_;
    }
    DesProblem declare(QObject* owner, DesRule rule)
    {
        const auto existing = std::find_if(declared_.begin(), declared_.end(), [&](const Declared& d) { return d.rule.key == rule.key; });
        if (existing != declared_.end())
            if (const DesProblem problem = ownerConflict(rule.key, owner, existing->owner); !problem.isEmpty()) return problem;
        rule.changed = stamp(rule);
        watch(owner);
        if (existing != declared_.end()) { existing->owner = owner; existing->rule = std::move(rule); }
        else declared_.push_back({owner, std::move(rule)});
        dirty_ = true; ++structure_;
        return {};
    }
    int holdersOf(const QString& resource) const
    {
        int held = 0;
        for (const auto& job : jobs_) for (const auto* tokens : {&job.active, &job.done}) for (const auto& token : *tokens)
            held += int(token.holds.count(resource));
        return held;
    }
    // Removes an owner's elements, and the elements whose owner is already
    // destroyed. The parts in their jobs and inputs are removed with them, and
    // the resources held by those parts return to idle, because the module
    // that would have completed their jobs is gone. The owner's rules,
    // dispatching rules, listeners, guards and notes are removed as well; the
    // overlay's rules stay and wait until their elements are registered again.
    void removeOwner(QObject* owner)
    {
        for (auto& job : jobs_) {
            if (job.owner && job.owner != owner) continue;
            for (const auto* tokens : {&job.active, &job.done}) for (const auto& token : *tokens) giveBack(token);
        }
        const auto gone = [owner](const auto& element) { return !element.owner || element.owner == owner; };
        QStringList resourcesGone;
        for (const auto& resource : resources_) if (gone(resource)) resourcesGone << resource.key;
        const auto erase = [&](auto& elements) {
            for (const auto& element : elements) if (gone(element)) log(DesEvent::Removed, element.key, element.label, 0);
            elements.erase(std::remove_if(elements.begin(), elements.end(), gone), elements.end());
        };
        erase(jobs_); erase(resources_); erase(inputs_); erase(outputs_);
        declared_.erase(std::remove_if(declared_.begin(), declared_.end(), gone), declared_.end());
        notes_.erase(std::remove_if(notes_.begin(), notes_.end(), gone), notes_.end());
        for (auto& job : jobs_) for (auto* tokens : {&job.active, &job.done}) for (auto& token : *tokens)
            for (const auto& key : std::as_const(resourcesGone)) token.holds.removeAll(key);
        for (auto policy = policies_.begin(); policy != policies_.end();)
            policy = !policy->owner || policy->owner == owner ? policies_.erase(policy) : std::next(policy);
        listeners_.erase(std::remove_if(listeners_.begin(), listeners_.end(),
            [owner](const Listener& listener) { return !listener.hooks.owner || listener.hooks.owner == owner; }), listeners_.end());
        guards_.erase(std::remove_if(guards_.begin(), guards_.end(),
            [owner](const DesHooks& guard) { return !guard.owner || guard.owner == owner; }), guards_.end());
        if (watched_.contains(owner)) disconnect(watched_.take(owner));
        dirty_ = true; ++structure_;
        // The owner may be inside its destructor, so the rules are evaluated
        // from the event loop after it has gone.
        QTimer::singleShot(0, this, [this] { if (!retired_) settle(); });
    }

    // Sets the overlay of one source, such as a file: rules that replace the
    // modules' rules of the same key, rules of its own, and rules switched
    // off. The document is {"sets": {"R": ["a", "b"]}, "rules": {"key": "text"
    // or null}}. It is applied whole or not at all, and it stays in force
    // while modules come and go. An empty document removes the source's
    // overlay.
    DesEdit setOverlay(const QString& source, const QJsonObject& document)
    {
        DesEdit edit;
        Overlay next; next.source = source;
        DesSets sets;
        const QJsonObject declaredSets = document.value(QStringLiteral("sets")).toObject();
        for (auto set = declaredSets.begin(); set != declaredSets.end(); ++set) sets.insert(set.key(), desStrings(set.value()));
        const QJsonObject rules = document.value(QStringLiteral("rules")).toObject();
        for (auto entry = rules.begin(); entry != rules.end(); ++entry) {
            if (!entry.value().isNull() && !entry.value().isString()) {
                edit.errors.push_back({QStringLiteral("notText"), {entry.key()}, QStringLiteral("%1: a rule is text, or null to switch it off").arg(entry.key())});
                continue;
            }
            for (const auto& each : desExpand(entry.key(), entry.value().toString(), sets)) {
                if (entry.value().isNull()) { next.off << each.key; continue; }
                DesRule rule;
                const DesProblem error = desParse(each.key, each.body, rule);
                if (!error.isEmpty()) { edit.errors.push_back(error); continue; }
                rule.binding = each.binding;
                if (!each.binding.isEmpty()) rule.family = entry.key();
                next.rules.push_back(std::move(rule));
            }
        }
        if (!edit.errors.empty()) return edit;
        for (auto& rule : next.rules) rule.changed = stamp(rule);
        if (dirty_) rebuild();
        QStringList outBefore;
        for (const auto& rule : rules_) if (rule.refused) outBefore << rule.key;
        const auto existing = std::find_if(overlays_.begin(), overlays_.end(), [&](const Overlay& overlay) { return overlay.source == source; });
        if (next.rules.empty() && next.off.isEmpty()) { if (existing != overlays_.end()) overlays_.erase(existing); }
        else if (existing != overlays_.end()) *existing = std::move(next);
        else overlays_.push_back(std::move(next));
        dirty_ = true; ++structure_;
        rebuild();
        // The notes report the source's own rules that are left out or wait
        // for elements, and every other rule left out by this edit, such as a
        // module's rule whose parts could not leave their job after the edit.
        for (const auto& rule : rules_) {
            if (rule.refused && (rule.source == source || !outBefore.contains(rule.key))) edit.notes.push_back(rule.why);
            else if (rule.source == source && !rule.missing.isEmpty())
                edit.notes.push_back({QStringLiteral("unregistered"), QStringList{rule.key} + rule.missing,
                                      QStringLiteral("%1 refers to unregistered elements: %2").arg(rule.key, rule.missing.join(QStringLiteral(", ")))});
        }
        edit.applied = true;
        request();
        return edit;
    }
    static QJsonObject json(const DesEdit& edit)
    {
        return {{QStringLiteral("applied"), edit.applied}, {QStringLiteral("errors"), DesProblem::json(edit.errors)},
                {QStringLiteral("notes"), DesProblem::json(edit.notes)}};
    }
    // Reads the overlay from a file, and again whenever the file changes. The
    // engine keeps watching while modules are reloaded.
    void useRuleFile(const QString& path)
    {
        if (!watcher_) {
            watcher_ = new QFileSystemWatcher(this);
            reload_ = new QTimer(this); reload_->setSingleShot(true); reload_->setInterval(150);
            connect(watcher_, &QFileSystemWatcher::fileChanged, this, [this] { reload_->start(); });
            connect(watcher_, &QFileSystemWatcher::directoryChanged, this, [this] { reload_->start(); });
            connect(reload_, &QTimer::timeout, this, [this] { readRuleFile(); });
        }
        if (path != ruleFile_) {
            if (!watcher_->files().isEmpty()) watcher_->removePaths(watcher_->files());
            if (!watcher_->directories().isEmpty()) watcher_->removePaths(watcher_->directories());
            ruleFile_ = path;
        }
        readRuleFile();
    }
    void readRuleFile()
    {
        if (ruleFile_.isEmpty() || retired_) return;
        // Editors often replace the file, so its directory is watched as well.
        const QFileInfo info(ruleFile_);
        if (!watcher_->directories().contains(info.absolutePath())) watcher_->addPath(info.absolutePath());
        if (info.exists() && !watcher_->files().contains(info.absoluteFilePath())) watcher_->addPath(info.absoluteFilePath());
        DesEdit edit;
        QFile file(ruleFile_);
        QByteArray content;
        if (!info.exists()) edit = setOverlay(QStringLiteral("file"), {});
        else if (!file.open(QIODevice::ReadOnly)) edit.errors.push_back({QStringLiteral("fileUnreadable"), {}, QStringLiteral("The rule file cannot be read.")});
        else {
            QJsonParseError parse;
            content = file.read(1024 * 1024);
            const auto document = QJsonDocument::fromJson(content, &parse);
            if (parse.error != QJsonParseError::NoError || !document.isObject())
                edit.errors.push_back({QStringLiteral("fileNotJson"), {parse.errorString()}, QStringLiteral("The rule file is not a JSON object: ") + parse.errorString()});
            else edit = setOverlay(QStringLiteral("file"), document.object());
        }
        // The watcher can report one save more than once, so the listeners are
        // told about a reading only when the content or its outcome differs
        // from the last reading.
        std::vector<DesProblem> problems = edit.errors;
        problems.insert(problems.end(), edit.notes.begin(), edit.notes.end());
        if (content == fileContent_ && info.exists() == fileExisted_ && problems == fileProblems_ && edit.applied == fileApplied_) return;
        fileContent_ = content; fileExisted_ = info.exists();
        fileProblems_ = problems; fileApplied_ = edit.applied;
        QJsonObject notice = json(edit);
        notice.insert(QStringLiteral("notice"), QStringLiteral("ruleFile"));
        const auto listeners = listeners_;
        for (const auto& listener : listeners) if (listener.hooks.owner && listener.hooks.notify) listener.hooks.notify(notice);
    }

    QJsonObject producerDrain(const QString& action)
    {
        if (action != QLatin1String("status")) {
            if (action != QLatin1String("pause") && action != QLatin1String("resume"))
                return fail(QStringLiteral("Use pause, resume or status."));
            const bool pause = action == QLatin1String("pause");
            if (pause != producersPaused_) {
                producersPaused_ = pause;
                if (pause) drainRejected_ = 0;
                request();
            }
        }
        int active = 0, completed = 0, waiting = 0, held = 0;
        for (const auto& job : jobs_) { active += int(job.active.size()); completed += int(job.done.size()); }
        for (const auto& input : inputs_) waiting += int(input.waiting.size());
        for (const auto& resource : resources_) held += resource.capacity - resource.idle;
        return {{QStringLiteral("paused"), producersPaused_},
                {QStringLiteral("drained"), producersPaused_ && !active && !completed && !waiting && !held
                                                && !guarded_ && !pending_ && !depth_ && !defer_},
                {QStringLiteral("active"), active}, {QStringLiteral("completed"), completed},
                {QStringLiteral("waiting"), waiting}, {QStringLiteral("held"), held},
                {QStringLiteral("rejected"), qint64(drainRejected_)}};
    }

    // Events from the modules.
    //
    // post() puts an input event in its place: a command, a cue from a
    // service, a request. The answer says whether a rule took it at once,
    // whether it waits, and which elements are missing. An event waits for
    // every missing element of its rule, a condition included. It is refused
    // when its input is not registered or is a condition, while new work is
    // paused for drain (the drain verb), and, for an input of the kind Now,
    // when a guard refuses evaluation or when it is not taken by a rule in
    // the same evaluation.
    QJsonObject post(const QString& key, const QJsonObject& data)
    {
        const auto answer = [](quint64 token, bool accepted, bool started, const Lack& lack) {
            return QJsonObject{{QStringLiteral("token"), qint64(token)}, {QStringLiteral("accepted"), accepted}, {QStringLiteral("started"), started},
                {QStringLiteral("down"), lack.down}, {QStringLiteral("lacking"), QJsonArray::fromStringList(lack.labels)},
                {QStringLiteral("anyOf"), lack.anyOf}, {QStringLiteral("reason"), lack.reason}, {QStringLiteral("holders"), lack.holdersJson()}};
        };
        if (dirty_) rebuild();
        const int index = find(inputs_, key);
        if (index < 0 || inputs_[std::size_t(index)].condition()) { Lack lack; lack.labels << key; lack.down = true; return answer(0, false, false, lack); }
        if (producersPaused_) {
            auto& input = inputs_[std::size_t(index)];
            Lack lack; lack.down = true; lack.reason = QStringLiteral("New controller work is paused for drain.");
            ++input.posted; ++input.refused; input.lastPosted = now(); ++drainRejected_; ++state_;
            log(DesEvent::Refused, input.key, input.label, 0, lack.reason);
            return answer(0, false, false, lack);
        }
        // While a guard refuses, the engine does not evaluate: an event that
        // may not wait is refused with the guard's reason, because it must not
        // fire later.
        if (const QString reason = guardReason(); !reason.isEmpty() && inputs_[std::size_t(index)].kind == DesInput::Now) {
            auto& input = inputs_[std::size_t(index)];
            ++input.posted; ++input.refused; input.lastPosted = now();
            log(DesEvent::Refused, input.key, input.label, 0, reason);
            Lack lack; lack.reason = reason; lack.down = true;
            ++state_;
            return answer(0, false, false, lack);
        }
        const quint64 token = enqueue(index, data);
        ++state_;
        // Inside a batch the event is evaluated when the batch closes; its
        // outcome is then in the event log, not in this answer.
        if (defer_) { pending_ = true; return answer(token, true, false, {}); }
        refused_.clear();
        settle();
        const int after = find(inputs_, key);
        if (after < 0) return answer(token, false, false, {});
        const auto& input = inputs_[std::size_t(after)];
        const bool waits = std::any_of(input.waiting.begin(), input.waiting.end(), [&](const Part& t) { return t.id == token; });
        if (waits) {
            Lack lack = lackOf(after);
            // When the event waits for a guard, the guard's last reason says
            // why it has not started.
            if (guarded_ && lack.reason.isEmpty()) lack.reason = lastGuard_;
            return answer(token, true, false, lack);
        }
        if (std::find(refused_.begin(), refused_.end(), token) != refused_.end()) return answer(token, false, false, lackOf(after));
        return answer(token, true, true, {});
    }
    // Refuses each event of a Now input that was not taken by a rule in the
    // evaluation.
    void refuseLeftovers()
    {
        for (std::size_t i = 0; i < inputs_.size(); ++i) {
            auto& input = inputs_[i];
            if (input.kind != DesInput::Now || input.waiting.empty()) continue;
            const QString lacked = lackOf(int(i)).labels.join(QStringLiteral(", "));
            for (const auto& token : input.waiting) {
                ++input.refused; refused_.push_back(token.id);
                log(DesEvent::Refused, input.key, input.label, token.id, lacked);
            }
            input.waiting.clear(); ++state_;
        }
    }
    // The labels of the jobs whose parts hold a resource.
    QStringList holderLabels(const QString& resource) const
    {
        QStringList labels;
        for (const auto& job : jobs_) {
            const QString label = job.label.isEmpty() ? job.key : job.label;
            for (const auto* tokens : {&job.active, &job.done}) for (const auto& token : *tokens)
                if (token.holds.contains(resource) && !labels.contains(label)) labels << label;
        }
        return labels;
    }
    // Puts an event in its input place; returns its token.
    quint64 enqueue(int index, const QJsonObject& data)
    {
        auto& input = inputs_[std::size_t(index)];
        Part token; token.id = ++tokens_; token.data = data; token.since = now(); token.turn = ++turns_;
        ++input.posted; input.lastPosted = token.since;
        // The newest event of a Latest input takes the waiting one's turn.
        if (input.kind == DesInput::Latest && !input.waiting.empty()) { token.turn = input.waiting.front().turn; input.waiting.assign(1, token); }
        else input.waiting.push_back(token);
        log(DesEvent::Input, inputs_[std::size_t(index)].key, inputs_[std::size_t(index)].label, token.id);
        return token.id;
    }
    // Takes a waiting event back, for example a cue that expired while it waited.
    bool withdraw(const QString& key, quint64 token)
    {
        const int index = find(inputs_, key);
        if (index < 0) return false;
        auto& waiting = inputs_[std::size_t(index)].waiting;
        const auto found = std::find_if(waiting.begin(), waiting.end(), [&](const Part& t) { return t.id == token; });
        if (found == waiting.end()) return false;
        waiting.erase(found); ++state_; return true;
    }
    // Sets a condition input, such as "the room is open".
    void setLevel(const QString& key, bool on)
    {
        const int index = find(inputs_, key);
        if (index < 0 || !inputs_[std::size_t(index)].condition() || inputs_[std::size_t(index)].on == on) return;
        inputs_[std::size_t(index)].on = on; inputs_[std::size_t(index)].lastPosted = now();
        if (!on) {
            // The jobs that started under the condition are asked to finish;
            // each job ends, reports its completion, and its rule releases the
            // resources held by the job. The evaluation calls their finish
            // callbacks, so a guard holds those calls back too.
            for (auto& job : jobs_) {
                if (!job.hooks.finish) continue;
                for (auto& token : job.active) {
                    if (token.asked || !token.conditions.contains(key)) continue;
                    token.asked = true;
                    log(DesEvent::AskedToFinish, job.key, job.label, token.id);
                    asks_.push_back({job.key, token});
                }
            }
        }
        request();
    }
    // Sets whether a resource is in service; a resource such as a device is
    // out of service while it is disconnected or its state is stale. The
    // reason is shown to whoever asks.
    void setUp(const QString& key, bool up, const QString& reason)
    {
        const int index = find(resources_, key);
        if (index < 0) return;
        auto& resource = resources_[std::size_t(index)];
        resource.reason = up ? QString() : reason;
        if (resource.up == up) return;
        resource.up = up;
        request();
    }
    // Records a job's completion. The outcome is added to the part's data, and
    // later jobs and outputs read it there.
    bool complete(const QString& key, quint64 token, const QJsonObject& outcome, const QString& continuation)
    {
        const int index = find(jobs_, key);
        if (index < 0) return false;
        auto& job = jobs_[std::size_t(index)];
        const auto found = std::find_if(job.active.begin(), job.active.end(), [&](const Part& t) { return t.id == token; });
        if (found == job.active.end()) return false;
        // A completion can supply an input that is needed to settle the same
        // job. The active token is checked before the input is admitted, so a
        // retry with a completed token produces neither another input nor a
        // completion.
        if (!continuation.isEmpty()) {
            if (!job.completionInputs.contains(continuation)) return false;
            const int input = find(inputs_, continuation);
            if (input < 0 || inputs_[std::size_t(input)].condition()) return false;
            enqueue(input, {});
        }
        Part part = *found; job.active.erase(found);
        for (auto it = outcome.begin(); it != outcome.end(); ++it) part.data.insert(it.key(), it.value());
        part.since = now(); part.turn = ++turns_; part.asked = false;
        ++job.completed; job.lastCompleted = part.since;
        log(DesEvent::Completed, job.key, job.label, part.id);
        job.done.push_back(std::move(part));
        request();
        return true;
    }
    QJsonObject ask(const QString& what, const QString& key)
    {
        if (dirty_) rebuild();
        const auto value = [](const QJsonValue& v) { return QJsonObject{{QStringLiteral("value"), v}}; };
        if (what == QLatin1String("has"))
            return value(find(jobs_, key) >= 0 || find(resources_, key) >= 0 || find(inputs_, key) >= 0 || find(outputs_, key) >= 0);
        if (what == QLatin1String("idle")) { const int i = find(resources_, key); return value(i >= 0 && resources_[std::size_t(i)].up && resources_[std::size_t(i)].idle > 0); }
        if (what == QLatin1String("held")) { const int i = find(resources_, key); return value(i >= 0 && resources_[std::size_t(i)].idle < resources_[std::size_t(i)].capacity); }
        if (what == QLatin1String("active")) { const int i = find(jobs_, key); return value(i < 0 ? 0 : int(jobs_[std::size_t(i)].active.size())); }
        if (what == QLatin1String("waiting")) { const int i = find(inputs_, key); return value(i < 0 ? 0 : int(inputs_[std::size_t(i)].waiting.size())); }
        if (what == QLatin1String("refusal")) {
            // The reason the engine may not evaluate now, from the first guard
            // that refuses.
            return value(guardReason());
        }
        if (what == QLatin1String("lacking")) {
            // The elements missing for an event on this input if it were posted
            // now, and whether the event would be refused: it is refused for an
            // unregistered input, a condition, an event that may not wait and
            // lacks an element, and while new work is paused for drain.
            const int i = find(inputs_, key);
            Lack lack;
            if (i < 0 || inputs_[std::size_t(i)].condition()) { lack.labels << key; lack.down = true; } else lack = lackOf(i);
            if (producersPaused_) { lack.down = true; lack.reason = QStringLiteral("New controller work is paused for drain."); }
            const bool refused = producersPaused_ || i < 0 || inputs_[std::size_t(i)].condition() || (inputs_[std::size_t(i)].kind == DesInput::Now && !lack.labels.isEmpty());
            return {{QStringLiteral("labels"), QJsonArray::fromStringList(lack.labels)}, {QStringLiteral("down"), lack.down},
                    {QStringLiteral("anyOf"), lack.anyOf}, {QStringLiteral("reason"), lack.reason}, {QStringLiteral("holders"), lack.holdersJson()},
                    {QStringLiteral("refused"), refused}};
        }
        return {{QStringLiteral("error"), QStringLiteral("\"%1\" is not a question the controller answers").arg(what)}};
    }

    // v_c, r_c and u as read by the rule base now.
    std::vector<quint8> vc() const
    {
        std::vector<quint8> v(jobs_.size());
        for (std::size_t j = 0; j < jobs_.size(); ++j) v[j] = !jobs_[j].done.empty();
        return v;
    }
    std::vector<quint8> rc() const
    {
        std::vector<quint8> r(resources_.size());
        for (std::size_t j = 0; j < resources_.size(); ++j) r[j] = resources_[j].up && resources_[j].idle > 0;
        return r;
    }
    std::vector<quint8> u() const
    {
        std::vector<quint8> v(inputs_.size());
        for (std::size_t j = 0; j < inputs_.size(); ++j) v[j] = inputs_[j].condition() ? inputs_[j].on : !inputs_[j].waiting.empty();
        return v;
    }
    // The current problems: the registrations that failed, the rule file's
    // errors, the rules left out of the matrices, and complete parts that are
    // not taken by any rule in force and so keep their resources.
    std::vector<DesProblem> problems() const
    {
        std::vector<DesProblem> all;
        for (const auto& note : notes_) if (std::find(all.begin(), all.end(), note.problem) == all.end()) all.push_back(note.problem);
        all.insert(all.end(), fileProblems_.begin(), fileProblems_.end());
        for (const auto& rule : rules_) if (rule.refused) all.push_back(rule.why);
        for (std::size_t j = 0; j < jobs_.size(); ++j) {
            const auto& job = jobs_[j];
            if (job.done.empty()) continue;
            const bool taken = std::any_of(rules_.begin(), rules_.end(), [&](const Rule& rule) {
                return rule.resolved && std::find(rule.needJobs.begin(), rule.needJobs.end(), int(j)) != rule.needJobs.end();
            });
            if (taken) continue;
            QStringList held;
            for (const auto& token : job.done) for (const auto& key : token.holds) if (!held.contains(key)) held << key;
            all.push_back({QStringLiteral("notTaken"), QStringList{job.key, QString::number(job.done.size())} + held,
                           QStringLiteral("%1 has %2 complete part(s) not taken by any rule in force%3").arg(job.key).arg(job.done.size())
                               .arg(held.isEmpty() ? QString() : QStringLiteral("; they hold ") + held.join(QStringLiteral(", ")))});
        }
        return all;
    }

    // The structure: the elements, the rule base in force and the matrices.
    QJsonObject model()
    {
        if (dirty_) rebuild();
        QJsonArray jobs = desList<DesDeclared>(jobs_, desJobFields()), rules, overlays, waitArcs;
        const QJsonArray resources = desList<DesDeclared>(resources_, desResourceFields()), inputs = desList<DesDeclared>(inputs_, desInputFields()),
                         outputs = desList<DesDeclared>(outputs_, desOutputFields());
        // A job ends early when its module gave it a finish callback
        // (endsEarly). In the model, givesWay is true when the job gives way:
        // it has the callback, and its registration declared givesWay. The
        // export includes the registration's own value.
        for (std::size_t j = 0; j < jobs_.size(); ++j) {
            QJsonObject job = jobs.at(qsizetype(j)).toObject();
            job.insert(QStringLiteral("endsEarly"), bool(jobs_[j].hooks.finish));
            job.insert(QStringLiteral("givesWay"), bool(jobs_[j].hooks.finish) && jobs_[j].givesWay);
            jobs.replace(qsizetype(j), job);
        }
        for (const auto& rule : rules_) {
            QJsonObject object = rule.json();
            object.insert(QStringLiteral("text"), rule.text());
            desWrite<DesComputed>(rule, desRuleFields(), object);
            rules.append(object);
        }
        for (const auto& overlay : overlays_) {
            QJsonArray own;
            for (const auto& rule : overlay.rules) own.append(rule.json());
            overlays.append(QJsonObject{{QStringLiteral("source"), overlay.source}, {QStringLiteral("rules"), own},
                                        {QStringLiteral("off"), QJsonArray::fromStringList(overlay.off)}});
        }
        for (int a = 0; a < waits_.rows; ++a) for (int b = 0; b < waits_.columns; ++b)
            if (waits_.at(a, b)) waitArcs.append(QJsonArray{resources_[std::size_t(a)].key, resources_[std::size_t(b)].key});
        return {{QStringLiteral("engine"), version}, {QStringLiteral("structure"), qint64(structure_)}, {QStringLiteral("attrs"), qint64(attrsRevision_)},
                {QStringLiteral("jobs"), jobs}, {QStringLiteral("resources"), resources}, {QStringLiteral("inputs"), inputs},
                {QStringLiteral("outputs"), outputs}, {QStringLiteral("rules"), rules},
                {QStringLiteral("matrices"), QJsonObject{{QStringLiteral("Fv"), fv_.json()}, {QStringLiteral("Fr"), fr_.json()},
                    {QStringLiteral("Fu"), fu_.json()}, {QStringLiteral("FD"), fd_.json()}, {QStringLiteral("Sv"), sv_.json()},
                    {QStringLiteral("Sr"), sr_.json()}, {QStringLiteral("Sy"), sy_.json()}, {QStringLiteral("Su"), su_.json()},
                    {QStringLiteral("Gw"), sr_.orAnd(fr_).json()}}},
                {QStringLiteral("waits"), waitArcs}, {QStringLiteral("circularWaits"), circular_},
                {QStringLiteral("problems"), DesProblem::json(problems())},
                {QStringLiteral("overlays"), overlays}, {QStringLiteral("ruleFile"), ruleFile_}, {QStringLiteral("guards"), guardList()}};
    }
    // The current hold on evaluation: since when (engine time, and for how
    // long), by whose guard and why; null while evaluation is not held.
    QJsonValue held() const
    {
        if (!guarded_) return QJsonValue();
        return QJsonObject{{QStringLiteral("since"), heldSince_}, {QStringLiteral("forMs"), now() - heldSince_},
                           {QStringLiteral("by"), heldBy_}, {QStringLiteral("reason"), lastGuard_}};
    }
    // The last refusal given by a guard and its time, or null when a guard has
    // not refused yet.
    QJsonValue lastRefusal() const
    {
        if (lastRefusalAt_ == never) return QJsonValue();
        return QJsonObject{{QStringLiteral("reason"), lastGuard_}, {QStringLiteral("at"), lastRefusalAt_}};
    }
    // The registered guards in asking order, each with its owner's object name
    // (or the owner's class name when its object name is empty) and its
    // current answer.
    QJsonArray guardList() const
    {
        QJsonArray all;
        for (const auto& guard : guards_) {
            if (!guard.owner) continue;
            const QString name = guard.owner->objectName();
            all.append(QJsonObject{{QStringLiteral("owner"), name.isEmpty() ? QString::fromLatin1(guard.owner->metaObject()->className()) : name},
                                   {QStringLiteral("refuses"), guard.refuse ? guard.refuse() : QString()}});
        }
        return all;
    }
    // The state: each place's tokens and counters, in the order of the model's
    // elements, the last step's vectors, and the events after `since`.
    QJsonObject marking(quint64 since)
    {
        if (dirty_) rebuild();
        const QJsonArray jobs = desList<DesMarked>(jobs_, desJobFields()), resources = desList<DesMarked>(resources_, desResourceFields()),
                         inputs = desList<DesMarked>(inputs_, desInputFields()), outputs = desList<DesMarked>(outputs_, desOutputFields()),
                         rules = desList<DesMarked>(rules_, desRuleFields());
        QJsonArray events;
        for (const auto& event : events_) if (event.sequence > since) events.append(event.json());
        return {{QStringLiteral("state"), qint64(state_)}, {QStringLiteral("structure"), qint64(structure_)}, {QStringLiteral("now"), now()},
                {QStringLiteral("steps"), qint64(steps_)}, {QStringLiteral("tokens"), qint64(tokens_)},
                {QStringLiteral("marking"), QJsonObject{{QStringLiteral("jobs"), jobs}, {QStringLiteral("resources"), resources},
                    {QStringLiteral("inputs"), inputs}, {QStringLiteral("outputs"), outputs}, {QStringLiteral("rules"), rules}}},
                {QStringLiteral("vectors"), QJsonObject{{QStringLiteral("vc"), desBits(vc())}, {QStringLiteral("rc"), desBits(rc())},
                    {QStringLiteral("u"), desBits(u())}, {QStringLiteral("uD"), desBits(lastUd_)}, {QStringLiteral("x"), desBits(lastX_)},
                    {QStringLiteral("vs"), desBits(lastVs_)}, {QStringLiteral("rs"), desBits(lastRs_)}, {QStringLiteral("y"), desBits(lastY_)},
                    {QStringLiteral("fed"), desBits(lastFed_)}, {QStringLiteral("firedAt"), lastFiredAt_}}},
                {QStringLiteral("events"), events},
                // Some problems depend on the marking, such as complete parts
                // that are not taken by any rule.
                {QStringLiteral("problems"), DesProblem::json(problems())},
                {QStringLiteral("depthLimited"), qint64(depthLimited_)},
                // How many times a guard has held evaluation back (deferred), a
                // guard's current answer (guardReason), since when and by whose
                // guard evaluation is held (held), and the last refusal with its
                // time (lastRefusal).
                {QStringLiteral("deferred"), qint64(deferred_)}, {QStringLiteral("guardReason"), guardReason()},
                {QStringLiteral("held"), held()}, {QStringLiteral("lastRefusal"), lastRefusal()},
                {QStringLiteral("returnedResources"), qint64(returned_)}, {QStringLiteral("strayReleases"), qint64(stray_)}};
    }
    // The view for people and agents: each element's declaration and its state
    // in one object, each resource with the labels of the jobs whose parts hold
    // it, and the engine's counters, vectors and event log beside the matrices.
    // model() and marking() list the elements in the same order, so the state
    // at index i belongs to the declaration at index i.
    QJsonObject status()
    {
        QJsonObject all = model();
        const QJsonObject state = marking(0), places = state.value(QStringLiteral("marking")).toObject();
        for (const char* kind : {"jobs", "resources", "inputs", "outputs", "rules"}) {
            QJsonArray elements = all.value(QLatin1String(kind)).toArray();
            const QJsonArray marked = places.value(QLatin1String(kind)).toArray();
            for (qsizetype i = 0; i < elements.size() && i < marked.size(); ++i) {
                QJsonObject element = elements.at(i).toObject();
                const QJsonObject fields = marked.at(i).toObject();
                for (auto field = fields.begin(); field != fields.end(); ++field) element.insert(field.key(), field.value());
                elements.replace(i, element);
            }
            all.insert(QLatin1String(kind), elements);
        }
        QJsonArray resources = all.value(QStringLiteral("resources")).toArray();
        for (std::size_t r = 0; r < resources_.size() && qsizetype(r) < resources.size(); ++r) {
            QJsonObject resource = resources.at(qsizetype(r)).toObject();
            resource.insert(QStringLiteral("holders"), QJsonArray::fromStringList(holderLabels(resources_[r].key)));
            resources.replace(qsizetype(r), resource);
        }
        all.insert(QStringLiteral("resources"), resources);
        for (const char* field : {"state", "now", "steps", "tokens", "vectors", "events", "depthLimited", "deferred", "guardReason", "held", "lastRefusal", "returnedResources", "strayReleases"})
            all.insert(QLatin1String(field), state.value(QLatin1String(field)));
        QJsonArray refused;
        for (const auto& rule : rules_) if (rule.refused) refused.append(rule.why.text);
        all.insert(QStringLiteral("refusedRules"), refused);
        return all;
    }

    // Exports the whole state for the engine that replaces this one; the
    // callbacks are passed separately, through hooksInto().
    QJsonObject exported()
    {
        if (dirty_) rebuild();
        constexpr unsigned all = DesDeclared | DesMarked;
        const QJsonArray jobs = desList<all>(jobs_, desJobFields()), resources = desList<all>(resources_, desResourceFields()),
                         inputs = desList<all>(inputs_, desInputFields()), outputs = desList<all>(outputs_, desOutputFields());
        QJsonArray declared, overlays, events, stats;
        for (const auto& each : declared_) declared.append(each.rule.json());
        for (const auto& overlay : overlays_) {
            QJsonArray own;
            for (const auto& rule : overlay.rules) own.append(rule.json());
            overlays.append(QJsonObject{{QStringLiteral("source"), overlay.source}, {QStringLiteral("rules"), own},
                                        {QStringLiteral("off"), QJsonArray::fromStringList(overlay.off)}});
        }
        for (const auto& rule : rules_) {
            QJsonObject stat{{QStringLiteral("key"), rule.key}};
            desWrite<DesMarked>(rule, desRuleFields(), stat);
            stats.append(stat);
        }
        for (const auto& event : events_) events.append(event.json());
        // The notes, in the order used by hooksInto() to number their owners.
        // Engine version 1 reads only "clashes" and keeps them permanently.
        QJsonArray notes; QStringList clashes;
        for (const auto& each : notes_) {
            notes.append(QJsonObject{{QStringLiteral("about"), each.about}, {QStringLiteral("problem"), each.problem.json()}});
            clashes << each.problem.text;
        }
        QJsonArray asks;
        for (const auto& ask : asks_) asks.append(QJsonObject{{QStringLiteral("job"), ask.job}, {QStringLiteral("part"), ask.token.json()}});
        return {{QStringLiteral("engine"), version}, {QStringLiteral("now"), now()},
                {QStringLiteral("producersPaused"), producersPaused_}, {QStringLiteral("drainRejected"), qint64(drainRejected_)},
                {QStringLiteral("notes"), notes}, {QStringLiteral("asks"), asks},
                {QStringLiteral("jobs"), jobs}, {QStringLiteral("resources"), resources}, {QStringLiteral("inputs"), inputs},
                {QStringLiteral("outputs"), outputs}, {QStringLiteral("declared"), declared}, {QStringLiteral("overlays"), overlays},
                {QStringLiteral("ruleStats"), stats}, {QStringLiteral("events"), events},
                {QStringLiteral("ruleFile"), ruleFile_}, {QStringLiteral("clashes"), QJsonArray::fromStringList(clashes)},
                {QStringLiteral("counters"), QJsonObject{{QStringLiteral("tokens"), qint64(tokens_)}, {QStringLiteral("turns"), qint64(turns_)},
                    {QStringLiteral("sequence"), qint64(sequence_)}, {QStringLiteral("structure"), qint64(structure_)}, {QStringLiteral("state"), qint64(state_)},
                    {QStringLiteral("steps"), qint64(steps_)}, {QStringLiteral("returned"), qint64(returned_)}, {QStringLiteral("stray"), qint64(stray_)},
                    {QStringLiteral("depthLimited"), qint64(depthLimited_)}, {QStringLiteral("changes"), qint64(changes_)},
                    {QStringLiteral("deferred"), qint64(deferred_)}, {QStringLiteral("attrs"), qint64(attrsRevision_)}}},
                {QStringLiteral("guardReason"), lastGuard_}, {QStringLiteral("lastRefusal"), lastRefusal()}};
    }
    // Takes over an older engine's state. An element whose owner has been
    // destroyed in the meantime is not taken over, and the resources held by
    // its parts return to idle.
    void adopt(const QJsonObject& state, const QHash<QString, DesHooks>& hooks)
    {
        const auto number = [](const QJsonValue& value) { return quint64(value.toDouble()); };
        const auto hooksOf = [&](const char* kind, const QString& key) { return hooks.value(QLatin1String(kind) + QLatin1Char(':') + key); };
        origin_ = qint64(state.value(QStringLiteral("now")).toDouble());
        producersPaused_ = state.value(QStringLiteral("producersPaused")).toBool();
        drainRejected_ = number(state.value(QStringLiteral("drainRejected")));
        const QJsonObject counters = state.value(QStringLiteral("counters")).toObject();
        tokens_ = number(counters.value(QStringLiteral("tokens"))); turns_ = number(counters.value(QStringLiteral("turns")));
        sequence_ = number(counters.value(QStringLiteral("sequence"))); structure_ = number(counters.value(QStringLiteral("structure"))) + 1;
        state_ = number(counters.value(QStringLiteral("state"))) + 1; steps_ = number(counters.value(QStringLiteral("steps")));
        returned_ = number(counters.value(QStringLiteral("returned"))); stray_ = number(counters.value(QStringLiteral("stray")));
        depthLimited_ = number(counters.value(QStringLiteral("depthLimited"))); changes_ = number(counters.value(QStringLiteral("changes")));
        deferred_ = number(counters.value(QStringLiteral("deferred"))); lastGuard_ = state.value(QStringLiteral("guardReason")).toString();
        if (const QJsonObject refusal = state.value(QStringLiteral("lastRefusal")).toObject(); !refusal.isEmpty()) {
            lastGuard_ = refusal.value(QStringLiteral("reason")).toString();
            // This engine's clock continues the older engine's clock through
            // origin_, so the older engine's times stay valid.
            if (refusal.value(QStringLiteral("at")).isDouble()) lastRefusalAt_ = qint64(refusal.value(QStringLiteral("at")).toDouble());
        }
        attrsRevision_ = number(counters.value(QStringLiteral("attrs")));
        for (const auto& value : state.value(QStringLiteral("asks")).toArray())
            asks_.push_back({value.toObject().value(QStringLiteral("job")).toString(), Part::from(value.toObject().value(QStringLiteral("part")).toObject())});
        for (const auto& value : state.value(QStringLiteral("events")).toArray()) events_.push_back(DesEvent::from(value.toObject()));
        // Every element's declaration and state are read through its table.
        // Engine version 3 and older exported the attributes in one map by
        // key, and attrsFrom reads that map.
        constexpr unsigned all = DesDeclared | DesMarked;
        const QJsonObject oldAttrs = state.value(QStringLiteral("attrs")).toObject();
        const auto attrsFrom = [&](auto& element) { if (element.attrs.isEmpty()) element.attrs = oldAttrs.value(element.key).toObject(); };
        for (const auto& value : state.value(QStringLiteral("resources")).toArray()) {
            const QJsonObject o = value.toObject();
            Resource resource; desRead<all>(resource, desResourceFields(), o);
            resource.owner = hooksOf("resource", resource.key).owner;
            if (!resource.owner) continue;
            resource.capacity = std::max(1, resource.capacity);
            if (!o.contains(QStringLiteral("idle"))) resource.idle = resource.capacity;
            attrsFrom(resource); watch(resource.owner); resources_.push_back(std::move(resource));
        }
        for (const auto& value : state.value(QStringLiteral("jobs")).toArray()) {
            Job job; desRead<all>(job, desJobFields(), value.toObject());
            job.hooks = hooksOf("job", job.key); job.owner = job.hooks.owner;
            if (!job.owner) { for (const auto* tokens : {&job.active, &job.done}) for (const auto& token : *tokens) giveBack(token); continue; }
            attrsFrom(job); watch(job.owner); jobs_.push_back(std::move(job));
        }
        for (const auto& value : state.value(QStringLiteral("inputs")).toArray()) {
            Input input; desRead<all>(input, desInputFields(), value.toObject());
            input.owner = hooksOf("input", input.key).owner;
            if (!input.owner) continue;
            attrsFrom(input); watch(input.owner); inputs_.push_back(std::move(input));
        }
        for (const auto& value : state.value(QStringLiteral("outputs")).toArray()) {
            Output output; desRead<all>(output, desOutputFields(), value.toObject());
            output.hooks = hooksOf("output", output.key); output.owner = output.hooks.owner;
            if (!output.owner) continue;
            attrsFrom(output); watch(output.owner); outputs_.push_back(std::move(output));
        }
        for (const auto& value : state.value(QStringLiteral("declared")).toArray()) {
            DesRule rule = DesRule::from(value.toObject());
            QObject* owner = hooksOf("rule", rule.key).owner;
            if (owner) { watch(owner); declared_.push_back({owner, std::move(rule)}); }
        }
        for (const auto& value : state.value(QStringLiteral("overlays")).toArray()) {
            const QJsonObject o = value.toObject();
            Overlay overlay; overlay.source = o.value(QStringLiteral("source")).toString(); overlay.off = desStrings(o.value(QStringLiteral("off")));
            for (const auto& rule : o.value(QStringLiteral("rules")).toArray()) overlay.rules.push_back(DesRule::from(rule.toObject()));
            overlays_.push_back(std::move(overlay));
        }
        const auto remember = [this](const DesRule& rule) {
            if (rule.changed >= stamps_.value(rule.key).second) stamps_.insert(rule.key, {rule.text(), rule.changed});
        };
        for (const auto& each : declared_) remember(each.rule);
        for (const auto& overlay : overlays_) for (const auto& rule : overlay.rules) remember(rule);
        for (auto hook = hooks.begin(); hook != hooks.end(); ++hook) {
            if (!hook->owner) continue;
            if (hook.key().startsWith(QLatin1String("policy:"))) { policies_.insert(hook.key().mid(7), hook.value()); watch(hook->owner); }
            else if (hook.key().startsWith(QLatin1String("listen:"))) { listeners_.push_back({hook.value(), hook.key().at(7) == QLatin1Char('1')}); watch(hook->owner); }
            else if (hook.key().startsWith(QLatin1String("guard:")) && hook->refuse) { guards_.push_back(hook.value()); watch(hook->owner); }
        }
        // Engine version 1 exports its clashes without owners; they are kept
        // until the next owner is removed, as other elements without an owner
        // are.
        if (state.contains(QStringLiteral("notes"))) {
            const QJsonArray notes = state.value(QStringLiteral("notes")).toArray();
            for (qsizetype i = 0; i < notes.size(); ++i) {
                const QJsonObject o = notes.at(i).toObject();
                QObject* owner = hooksOf("note", QString::number(i)).owner;
                if (owner) { watch(owner); notes_.push_back({owner, o.value(QStringLiteral("about")).toString(), DesProblem::from(o.value(QStringLiteral("problem")))}); }
            }
        } else {
            for (const auto& text : desStrings(state.value(QStringLiteral("clashes")))) notes_.push_back({nullptr, QStringLiteral("clash"), {QStringLiteral("kindTaken"), {}, text}});
        }
        dirty_ = true;
        rebuild();
        for (const auto& value : state.value(QStringLiteral("ruleStats")).toArray()) {
            const QJsonObject o = value.toObject();
            if (const int index = find(rules_, o.value(QStringLiteral("key")).toString()); index >= 0) desRead<DesMarked>(rules_[std::size_t(index)], desRuleFields(), o);
        }
        if (const QString file = state.value(QStringLiteral("ruleFile")).toString(); !file.isEmpty()) useRuleFile(file);
    }
    // Stops this engine and deletes it later. The port already points at the
    // engine that replaced it.
    void retire()
    {
        retired_ = true;
        if (watcher_) { watcher_->deleteLater(); watcher_ = nullptr; }
        if (reload_) reload_->stop();
        for (auto connection = watched_.begin(); connection != watched_.end(); ++connection) disconnect(connection.value());
        watched_.clear();
        deleteLater();
    }

    void giveBack(const Part& token)
    {
        for (const auto& key : token.holds) {
            const int index = find(resources_, key);
            if (index < 0) continue;
            auto& resource = resources_[std::size_t(index)];
            if (resource.idle < resource.capacity) ++resource.idle;
            ++returned_; log(DesEvent::Returned, resource.key, resource.label, token.id);
        }
    }

    // Builds the rule base in force and the matrices from the declarations, and
    // the wait relation among the resources from the resources still held in
    // each job. While that relation has a circuit, or events could feed one
    // another without end, the most recently changed rule on the circuit is
    // left out and the matrices are built again; after that, a rule that would
    // bring parts holding resources into a job whose completion is not taken
    // by any rule in force is left out in the same way.
    void rebuild()
    {
        dirty_ = false;
        // The rule base in force: the modules' rules, then each overlay in
        // turn; an overlay replaces rules by key, adds its own and switches
        // rules off.
        QHash<QString, QPair<quint64, qint64>> counts;
        for (const auto& rule : rules_) counts.insert(rule.key, {rule.fired, rule.lastFired});
        std::vector<Rule> next;
        const auto place = [&next](const DesRule& declared, const QString& source) {
            Rule rule; static_cast<DesRule&>(rule) = declared; rule.source = source;
            const auto same = std::find_if(next.begin(), next.end(), [&](const Rule& other) { return other.key == rule.key; });
            if (same == next.end()) { next.push_back(std::move(rule)); return; }
            if (rule.group.isEmpty()) rule.group = same->group;
            if (rule.label.isEmpty()) rule.label = same->label;
            *same = std::move(rule);
        };
        for (const auto& declared : declared_) if (declared.owner) place(declared.rule, QString());
        for (const auto& overlay : overlays_) {
            for (const auto& key : overlay.off)
                next.erase(std::remove_if(next.begin(), next.end(), [&](const Rule& rule) { return rule.key == key; }), next.end());
            for (const auto& rule : overlay.rules) place(rule, overlay.source);
        }
        for (auto& rule : next)
            if (const auto found = counts.constFind(rule.key); found != counts.constEnd()) { rule.fired = found->first; rule.lastFired = found->second; }
        rules_ = std::move(next);

        for (auto& rule : rules_) {
            // A rule that needs an unregistered element does not fire, because
            // resolved stays false. Consequences that refer to elements of a
            // module that is not loaded are left out.
            bool all = true;
            for (const auto& name : rule.needs) {
                if (const int job = find(jobs_, name); job >= 0) rule.needJobs.push_back(job);
                else if (const int resource = find(resources_, name); resource >= 0) rule.needResources.push_back(resource);
                else if (const int input = find(inputs_, name); input >= 0) rule.needInputs.push_back(input);
                else { all = false; rule.missing << name; }
            }
            for (const auto& name : rule.marks) {
                if (const int job = find(jobs_, name); job >= 0) rule.startJobs.push_back(job);
                else if (const int resource = find(resources_, name); resource >= 0) rule.releaseResources.push_back(resource);
                else if (const int output = find(outputs_, name); output >= 0) rule.emitOutputs.push_back(output);
                else if (const int input = find(inputs_, name); input >= 0 && !inputs_[std::size_t(input)].condition()) rule.feedInputs.push_back(input);
                else rule.missing << name;
            }
            rule.resolved = all;
            // A rule fires only after something happens: a job completes or an
            // event arrives. A rule that needs only conditions and idle
            // resources would fire again in every evaluation, so it is left out
            // (noEvent).
            bool event = !rule.needJobs.empty();
            for (int input : rule.needInputs) event = event || !inputs_[std::size_t(input)].condition();
            if (rule.resolved && !event)
                leaveOut(rule, {QStringLiteral("noEvent"), {rule.key},
                                QStringLiteral("%1 is left out: it needs a job's completion or an event, not only conditions and resources").arg(rule.key)});
        }
        circular_ = {};
        for (std::size_t attempt = 0; attempt <= rules_.size(); ++attempt) {
            DesProblem why;
            const int closing = build(why);
            if (closing < 0) break;
            // build() leaves the rule's own key for this loop to fill in.
            why.text = why.text.arg(rules_[std::size_t(closing)].key); why.names.prepend(rules_[std::size_t(closing)].key);
            leaveOut(rules_[std::size_t(closing)], why);
        }
    }
    static void leaveOut(Rule& rule, const DesProblem& why)
    {
        rule.refused = true; rule.resolved = false; rule.why = why;
        for (auto* indices : {&rule.needJobs, &rule.needResources, &rule.needInputs, &rule.startJobs, &rule.releaseResources, &rule.emitOutputs, &rule.feedInputs})
            indices->clear();
    }
    // One pass of rebuild(). Returns the rule to leave out, or -1.
    int build(DesProblem& why)
    {
        const int nJobs = int(jobs_.size()), nResources = int(resources_.size()), nInputs = int(inputs_.size()),
                  nOutputs = int(outputs_.size()), nRules = int(rules_.size());
        // Rules that take tokens from the same place are in conflict; each gets
        // a component of the dispatching input u_D.
        std::vector<int> jobReaders(std::size_t(nJobs), 0), resourceReaders(std::size_t(nResources), 0), inputReaders(std::size_t(nInputs), 0);
        for (auto& rule : rules_) {
            rule.dispatch = -1;
            if (!rule.resolved) continue;
            for (int j : rule.needJobs) ++jobReaders[std::size_t(j)];
            for (int j : rule.needResources) ++resourceReaders[std::size_t(j)];
            for (int j : rule.needInputs) if (!inputs_[std::size_t(j)].condition()) ++inputReaders[std::size_t(j)];
        }
        int dispatched = 0;
        for (auto& rule : rules_) {
            if (!rule.resolved) continue;
            bool shared = false;
            for (int j : rule.needJobs) shared = shared || jobReaders[std::size_t(j)] > 1;
            for (int j : rule.needResources) shared = shared || resourceReaders[std::size_t(j)] > 1;
            for (int j : rule.needInputs) shared = shared || inputReaders[std::size_t(j)] > 1;
            if (shared) rule.dispatch = dispatched++;
        }
        fv_ = DesMatrix(nRules, nJobs); fr_ = DesMatrix(nRules, nResources); fu_ = DesMatrix(nRules, nInputs); fd_ = DesMatrix(nRules, dispatched);
        sv_ = DesMatrix(nJobs, nRules); sr_ = DesMatrix(nResources, nRules); sy_ = DesMatrix(nOutputs, nRules); su_ = DesMatrix(nInputs, nRules);
        for (int i = 0; i < nRules; ++i) {
            const auto& rule = rules_[std::size_t(i)];
            for (int j : rule.needJobs) fv_.at(i, j) = 1;
            for (int j : rule.needResources) fr_.at(i, j) = 1;
            for (int j : rule.needInputs) fu_.at(i, j) = 1;
            if (rule.dispatch >= 0) fd_.at(i, rule.dispatch) = 1;
            for (int j : rule.startJobs) sv_.at(j, i) = 1;
            for (int j : rule.releaseResources) sr_.at(j, i) = 1;
            for (int j : rule.emitOutputs) sy_.at(j, i) = 1;
            for (int j : rule.feedInputs) su_.at(j, i) = 1;
        }
        lastX_.assign(std::size_t(nRules), 0); lastUd_.assign(std::size_t(dispatched), 0);
        lastVs_.assign(std::size_t(nJobs), 0); lastRs_.assign(std::size_t(nResources), 0); lastY_.assign(std::size_t(nOutputs), 0);
        lastFed_.assign(std::size_t(nInputs), 0);
        // holding records, for each job, the resources still held by a part in
        // that job. A rule passes on the resources held in its precursor jobs,
        // adds the resources taken by the rule and drops the resources released
        // by it; the first job started by the rule receives the result.
        DesMatrix holding(nJobs, nResources);
        for (int pass = 0; pass <= nJobs; ++pass) {
            bool changed = false;
            for (const auto& rule : rules_) {
                if (!rule.resolved || rule.startJobs.empty()) continue;
                std::vector<quint8> carried(std::size_t(nResources), 0);
                for (int j : rule.needJobs) for (int r = 0; r < nResources; ++r) if (holding.at(j, r)) carried[std::size_t(r)] = 1;
                for (int r : rule.needResources) carried[std::size_t(r)] = 1;
                for (int r : rule.releaseResources) carried[std::size_t(r)] = 0;
                const int first = rule.startJobs.front();
                for (int r = 0; r < nResources; ++r)
                    if (carried[std::size_t(r)] && !holding.at(first, r)) { holding.at(first, r) = 1; changed = true; }
            }
            if (!changed) break;
        }
        // Resource a waits for resource b when a rule needs b idle together with
        // the completion of a job that still holds a. newest(a, b) is the most
        // recently changed rule that makes a wait for b.
        waits_ = DesMatrix(nResources, nResources);
        std::vector<int> newest(std::size_t(nResources) * std::size_t(nResources), -1);
        for (int i = 0; i < nRules; ++i) {
            const auto& rule = rules_[std::size_t(i)];
            if (!rule.resolved) continue;
            for (int j : rule.needJobs) for (int a = 0; a < nResources; ++a) if (holding.at(j, a))
                for (int b : rule.needResources) if (a != b) {
                    waits_.at(a, b) = 1;
                    int& arc = newest[std::size_t(a) * std::size_t(nResources) + std::size_t(b)];
                    arc = newer(arc, i);
                }
        }
        // A circular wait is a circuit in that relation.
        QStringList names;
        int closing = circuit(waits_, newest, [&](int a) { return resources_[std::size_t(a)].key; }, names);
        if (closing >= 0) {
            circular_.append(names.join(QStringLiteral(" → ")));
            why = {QStringLiteral("circularWait"), names,
                   QStringLiteral("%1 is left out: it would close a circular wait among the resources (") + names.join(QStringLiteral(" → ")) + QLatin1Char(')')};
            return closing;
        }
        // An event feeds another when a rule that does not need a job's
        // completion reads the first and feeds the second; a circuit of those
        // would fire without anything happening in between.
        DesMatrix feeds(nInputs, nInputs);
        std::vector<int> feeder(std::size_t(nInputs) * std::size_t(nInputs), -1);
        for (int i = 0; i < nRules; ++i) {
            const auto& rule = rules_[std::size_t(i)];
            if (!rule.resolved || !rule.needJobs.empty()) continue;
            for (int a : rule.needInputs) if (!inputs_[std::size_t(a)].condition())
                for (int b : rule.feedInputs) {
                    feeds.at(a, b) = 1;
                    int& arc = feeder[std::size_t(a) * std::size_t(nInputs) + std::size_t(b)];
                    arc = newer(arc, i);
                }
        }
        closing = circuit(feeds, feeder, [&](int a) { return inputs_[std::size_t(a)].key; }, names);
        if (closing >= 0) {
            why = {QStringLiteral("endlessFeed"), names,
                   QStringLiteral("%1 is left out: its events would feed one another without end (") + names.join(QStringLiteral(" → ")) + QLatin1Char(')')};
            return closing;
        }
        // A rule that brings a part holding resources into a job whose
        // completion is not taken by any rule in force would leave those
        // resources held permanently, and every rule that needs them would wait
        // permanently. This happens when the rule that took such parts was left
        // out above, switched off by an overlay, or removed with its module.
        // Such a rule is left out too, so its events wait instead of taking
        // resources.
        int deadEnd = -1;
        for (int i = 0; i < nRules; ++i) {
            const auto& rule = rules_[std::size_t(i)];
            if (!rule.resolved || rule.startJobs.empty() || jobReaders[std::size_t(rule.startJobs.front())] > 0) continue;
            bool held = false;
            for (int r = 0; r < nResources; ++r) held = held || holding.at(rule.startJobs.front(), r);
            if (held) deadEnd = newer(deadEnd, i);
        }
        if (deadEnd < 0) return -1;
        const int first = rules_[std::size_t(deadEnd)].startJobs.front();
        QStringList held;
        for (int r = 0; r < nResources; ++r) if (holding.at(first, r)) held << resources_[std::size_t(r)].key;
        why = {QStringLiteral("deadEnd"), QStringList{jobs_[std::size_t(first)].key} + held,
               QStringLiteral("%1 is left out: the completion of ") + jobs_[std::size_t(first)].key
                   + QStringLiteral(" is not taken by any rule in force, and its parts would keep ") + held.join(QStringLiteral(", "))};
        return deadEnd;
    }
    // Returns the more recently changed of two rules, given as indices. An
    // index of -1 is ignored, and two such indices give -1.
    int newer(int a, int b) const
    {
        if (a < 0 || b < 0) return std::max(a, b);
        const auto& ra = rules_[std::size_t(a)]; const auto& rb = rules_[std::size_t(b)];
        return ra.changed != rb.changed ? (ra.changed > rb.changed ? a : b) : std::max(a, b);
    }
    // Finds a circuit of a relation. Returns the most recently changed rule
    // among the circuit's arcs, or -1 when there is no circuit, and fills
    // names with the elements' keys along the circuit.
    template <typename Name>
    int circuit(const DesMatrix& relation, const std::vector<int>& ruleOf, const Name& name, QStringList& names) const
    {
        const int n = relation.rows;
        std::vector<int> colour(std::size_t(n), 0), path;
        int closing = -1;
        names.clear();
        std::function<bool(int)> visit = [&](int a) {
            colour[std::size_t(a)] = 1; path.push_back(a);
            for (int b = 0; b < n; ++b) {
                if (!relation.at(a, b)) continue;
                if (colour[std::size_t(b)] == 1) {
                    auto at = std::find(path.begin(), path.end(), b);
                    for (; at != path.end(); ++at) {
                        const int next = std::next(at) == path.end() ? b : *std::next(at);
                        names << name(*at);
                        closing = newer(closing, ruleOf[std::size_t(*at) * std::size_t(n) + std::size_t(next)]);
                    }
                    names << name(b);
                    return true;
                }
                if (colour[std::size_t(b)] == 0 && visit(b)) return true;
            }
            colour[std::size_t(a)] = 2; path.pop_back();
            return false;
        };
        for (int a = 0; a < n; ++a) if (colour[std::size_t(a)] == 0 && visit(a)) break;
        return closing;
    }

    // The elements missing for the best-placed rule that reads an input.
    struct Lack {
        QStringList labels; QString reason; bool down = false, anyOf = false;
        QHash<QString, QStringList> holders;   // busy resources by label, with the labels of the jobs holding them
        QJsonObject holdersJson() const
        {
            QJsonObject all;
            for (auto each = holders.begin(); each != holders.end(); ++each) all.insert(each.key(), QJsonArray::fromStringList(each.value()));
            return all;
        }
    };
    Lack lackOf(int input) const
    {
        Lack best; bool any = false;
        std::vector<Lack> all;
        for (const auto& rule : rules_) {
            if (!rule.resolved || std::find(rule.needInputs.begin(), rule.needInputs.end(), input) == rule.needInputs.end()) continue;
            Lack lack;
            for (int j : rule.needResources) {
                const auto& resource = resources_[std::size_t(j)];
                if (!resource.up) { lack.labels << resource.label; lack.down = true; if (lack.reason.isEmpty()) lack.reason = resource.reason; }
                else if (resource.idle <= 0) { lack.labels << resource.label; lack.holders.insert(resource.label, holderLabels(resource.key)); }
            }
            for (int j : rule.needInputs) {
                const auto& other = inputs_[std::size_t(j)];
                if (other.condition() && !other.on) { lack.labels << other.label; lack.down = true; }
            }
            for (int j : rule.needJobs) if (jobs_[std::size_t(j)].done.empty()) lack.labels << jobs_[std::size_t(j)].label;
            // Prefer a rule that can fire, then one that only has to wait.
            if (!any || rank(lack) < rank(best)) best = lack;
            any = true; all.push_back(std::move(lack));
        }
        if (!any) { best.labels << inputs_[std::size_t(input)].label; best.down = true; return best; }
        // When several rules are equally far from firing and each lacks
        // different elements, the event waits for any one of them.
        QStringList each;
        int equal = 0;
        QHash<QString, QStringList> holders;
        for (const auto& lack : all) {
            if (rank(lack) != rank(best)) continue;
            ++equal;
            for (const auto& label : lack.labels) if (!each.contains(label)) each << label;
            for (auto held = lack.holders.begin(); held != lack.holders.end(); ++held) holders.insert(held.key(), held.value());
        }
        if (equal > 1 && each != best.labels) { best.labels = each; best.anyOf = true; best.holders = holders; }
        return best;
    }
    static int rank(const Lack& lack) { return lack.labels.isEmpty() ? 0 : lack.down ? 2 : 1; }

    // Evaluates the rule base round by round, for as long as each round fires
    // a rule or asks a job to finish, and for at most 512 rounds. A module may
    // post an event or report a completion from inside a job's start; that
    // event is evaluated at once, in a nested call, because by then the whole
    // step is in the marking. Beyond a nesting depth of 24, the evaluation is
    // deferred to the event loop and counted in depthLimited.
    void settle()
    {
        pending_ = false;
        if (retired_) return;
        QString by;
        if (const QString reason = guardReason(&by); !reason.isEmpty()) { deferFor(reason, by); return; }
        guarded_ = false; heldSince_ = never; heldBy_.clear();
        if (depth_ >= 24) { ++depthLimited_; QTimer::singleShot(0, this, [this] { settle(); }); return; }
        ++depth_;
        for (int rounds = 0; rounds < 512; ++rounds) {
            if (producersPaused_) {
                for (auto& job : jobs_) {
                    if (!job.finishOnDrain || !job.hooks.finish) continue;
                    for (auto& token : job.active) {
                        if (token.asked) continue;
                        token.asked = true;
                        log(DesEvent::AskedToFinish, job.key, job.label, token.id);
                        asks_.push_back({job.key, token});
                    }
                }
            }
            askRecorded();
            if (dirty_) rebuild();
            const int nRules = int(rules_.size());
            // x̄ = F_v ⊗ v̄_c ⊕ F_r ⊗ r̄_c ⊕ F_u ⊗ ū, before the dispatching term.
            const auto blockedByJobs = fv_.orAnd(desNot(vc())), blockedByResources = fr_.orAnd(desNot(rc())),
                       blockedByInputs = fu_.orAnd(desNot(u()));
            std::vector<quint8> ready(std::size_t(nRules), 0);
            for (int i = 0; i < nRules; ++i) {
                const auto& rule = rules_[std::size_t(i)];
                // While new work is paused for drain, a rule is ready only
                // when it consumes an event or a completed job, because only
                // such a rule settles earlier work; conditions alone do not
                // start a rule during drain.
                const bool hasWork = !producersPaused_ || !rule.needJobs.empty()
                    || std::any_of(rule.needInputs.begin(), rule.needInputs.end(),
                                   [&](int input) { return !inputs_[std::size_t(input)].condition(); });
                ready[std::size_t(i)] = hasWork && rule.resolved && !blockedByJobs[std::size_t(i)]
                    && !blockedByResources[std::size_t(i)] && !blockedByInputs[std::size_t(i)];
            }
            const auto grants = dispatch(ready);
            // ... ⊕ F_D ⊗ ū_D: a rule in a conflict fires only with its grant.
            std::vector<quint8> ud(std::size_t(fd_.columns), 0), granted(std::size_t(nRules), 0);
            for (const auto& grant : grants) {
                granted[std::size_t(grant.rule)] = 1;
                if (rules_[std::size_t(grant.rule)].dispatch >= 0) ud[std::size_t(rules_[std::size_t(grant.rule)].dispatch)] = 1;
            }
            const auto ungranted = fd_.orAnd(desNot(ud));
            std::vector<quint8> x(std::size_t(nRules), 0);
            bool any = false;
            for (int i = 0; i < nRules; ++i) {
                x[std::size_t(i)] = ready[std::size_t(i)] && !ungranted[std::size_t(i)] && granted[std::size_t(i)];
                any = any || x[std::size_t(i)];
            }
            if (any) fire(x, ud, grants);
            else if (!askToFinish(blockedByJobs, blockedByResources, blockedByInputs)) break;
        }
        if (--depth_ == 0) refuseLeftovers();
        ++state_;
    }
    // Returns the reason given by the first guard that refuses evaluation now,
    // or an empty string. by receives the object name of that guard's owner,
    // or the owner's class name when its object name is empty.
    QString guardReason(QString* by = nullptr) const
    {
        for (const auto& guard : guards_)
            if (guard.owner && guard.refuse) if (const QString reason = guard.refuse(); !reason.isEmpty()) {
                if (by) *by = guard.owner->objectName().isEmpty() ? QString::fromLatin1(guard.owner->metaObject()->className()) : guard.owner->objectName();
                return reason;
            }
        return {};
    }
    // An evaluation held back by a guard is tried again from the event loop
    // every 10 ms and runs as soon as the guard allows it. deferred_ counts
    // the times evaluation became held.
    void deferFor(const QString& reason, const QString& by)
    {
        if (!guarded_) { ++deferred_; heldSince_ = now(); }
        guarded_ = true; lastGuard_ = reason; heldBy_ = by; lastRefusalAt_ = now(); pending_ = true;
        if (!retry_) {
            retry_ = new QTimer(this); retry_->setSingleShot(true); retry_->setInterval(10);
            connect(retry_, &QTimer::timeout, this, [this] { if (!retired_ && guarded_ && defer_ == 0) settle(); });
        }
        if (!retry_->isActive()) retry_->start();
    }
    // Calls the finish callbacks of the jobs that were asked to finish since
    // the last evaluation. Their completions are evaluated with the rest.
    void askRecorded()
    {
        if (asks_.empty()) return;
        const auto asks = std::exchange(asks_, {});
        ++defer_;
        for (const auto& ask : asks) {
            const int found = find(jobs_, ask.job);
            if (found < 0) continue;
            const auto finish = jobs_[std::size_t(found)].hooks.finish;
            if (finish) finish(ask.token.json());
        }
        --defer_; pending_ = false;
    }
    struct Grant { int rule = -1; std::vector<quint64> jobTokens, inputTokens; };
    // The dispatcher. It walks the ready rules by priority and by how long
    // their parts have waited, and grants a rule when enough tokens and idle
    // resources remain for it after the rules granted before it, so the rules
    // that fire together do not take the same token.
    std::vector<Grant> dispatch(const std::vector<quint8>& ready)
    {
        const int nRules = int(rules_.size());
        std::vector<int> order;
        std::vector<quint64> age(std::size_t(nRules), std::numeric_limits<quint64>::max());
        for (int i = 0; i < nRules; ++i) {
            if (!ready[std::size_t(i)]) continue;
            order.push_back(i);
            const auto& rule = rules_[std::size_t(i)];
            for (int j : rule.needJobs) age[std::size_t(i)] = std::min(age[std::size_t(i)], jobs_[std::size_t(j)].done.front().turn);
            for (int j : rule.needInputs) if (!inputs_[std::size_t(j)].condition())
                age[std::size_t(i)] = std::min(age[std::size_t(i)], inputs_[std::size_t(j)].waiting.front().turn);
        }
        std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
            if (rules_[std::size_t(a)].priority != rules_[std::size_t(b)].priority) return rules_[std::size_t(a)].priority > rules_[std::size_t(b)].priority;
            return age[std::size_t(a)] < age[std::size_t(b)];
        });
        // For a place with a dispatching rule of its own, the rule's callback
        // chooses the rule that takes the place's oldest token. The callback
        // receives each candidate rule with its needs and marks.
        QHash<QString, int> chosen;
        for (auto policy = policies_.begin(); policy != policies_.end(); ++policy) {
            if (!policy->owner || !policy->choose) continue;
            const int job = find(jobs_, policy.key()), input = find(inputs_, policy.key());
            const Part* head = job >= 0 && !jobs_[std::size_t(job)].done.empty() ? &jobs_[std::size_t(job)].done.front()
                : input >= 0 && !inputs_[std::size_t(input)].waiting.empty() ? &inputs_[std::size_t(input)].waiting.front() : nullptr;
            if (!head) continue;
            QJsonArray choices; std::vector<int> candidates;
            for (int i : order) {
                const auto& rule = rules_[std::size_t(i)];
                const auto& needs = job >= 0 ? rule.needJobs : rule.needInputs;
                if (std::find(needs.begin(), needs.end(), job >= 0 ? job : input) == needs.end()) continue;
                choices.append(QJsonObject{{QStringLiteral("rule"), rule.key}, {QStringLiteral("needs"), QJsonArray::fromStringList(rule.needs)},
                                           {QStringLiteral("marks"), QJsonArray::fromStringList(rule.marks)}});
                candidates.push_back(i);
            }
            if (candidates.size() < 2) continue;
            const int pick = policy->choose(head->json(), choices);
            if (pick >= 0 && pick < int(candidates.size())) chosen.insert(policy.key(), candidates[std::size_t(pick)]);
        }
        std::vector<int> idle(resources_.size());
        for (std::size_t j = 0; j < resources_.size(); ++j) idle[j] = resources_[j].up ? resources_[j].idle : 0;
        std::vector<std::size_t> jobTaken(jobs_.size(), 0), inputTaken(inputs_.size(), 0);
        std::vector<Grant> grants;
        for (int i : order) {
            const auto& rule = rules_[std::size_t(i)];
            bool fits = true;
            for (int j : rule.needJobs) {
                fits = fits && jobTaken[std::size_t(j)] < jobs_[std::size_t(j)].done.size();
                const auto pick = chosen.constFind(jobs_[std::size_t(j)].key);
                fits = fits && (pick == chosen.constEnd() || (jobTaken[std::size_t(j)] == 0 && *pick == i));
            }
            for (int j : rule.needInputs) {
                if (inputs_[std::size_t(j)].condition()) continue;
                fits = fits && inputTaken[std::size_t(j)] < inputs_[std::size_t(j)].waiting.size();
                const auto pick = chosen.constFind(inputs_[std::size_t(j)].key);
                fits = fits && (pick == chosen.constEnd() || (inputTaken[std::size_t(j)] == 0 && *pick == i));
            }
            for (int j : rule.needResources) fits = fits && idle[std::size_t(j)] > 0;
            if (!fits) continue;
            Grant grant; grant.rule = i;
            for (int j : rule.needJobs) grant.jobTokens.push_back(jobs_[std::size_t(j)].done[jobTaken[std::size_t(j)]++].id);
            for (int j : rule.needInputs)
                grant.inputTokens.push_back(inputs_[std::size_t(j)].condition() ? 0 : inputs_[std::size_t(j)].waiting[inputTaken[std::size_t(j)]++].id);
            for (int j : rule.needResources) --idle[std::size_t(j)];
            grants.push_back(std::move(grant));
        }
        return grants;
    }
    // Fires the granted rules together: m(k+1) = m(k) + (Sᵀ − F)ᵀ x. Tokens
    // leave the places read by the rules, jobs start (v_s = S_v ⊗ x),
    // resources return to idle (r_s = S_r ⊗ x), outputs are produced
    // (y = S_y ⊗ x) and events are fed to the inputs listed in the rules'
    // consequences.
    void fire(const std::vector<quint8>& x, const std::vector<quint8>& ud, const std::vector<Grant>& grants)
    {
        const qint64 stamp = now();
        ++steps_; lastX_ = x; lastUd_ = ud; lastFiredAt_ = stamp;
        lastVs_ = sv_.orAnd(x); lastRs_ = sr_.orAnd(x); lastY_ = sy_.orAnd(x); lastFed_ = su_.orAnd(x);
        struct Start { QString job; Part token; };
        std::vector<Start> starts; std::vector<std::pair<QString, Part>> emits;
        const auto take = [](std::vector<Part>& tokens, quint64 id) {
            const auto found = std::find_if(tokens.begin(), tokens.end(), [&](const Part& t) { return t.id == id; });
            Part token = *found; tokens.erase(found); return token;
        };
        for (const auto& grant : grants) {
            auto& rule = rules_[std::size_t(grant.rule)];
            if (!x[std::size_t(grant.rule)]) continue;
            ++rule.fired; rule.lastFired = stamp;
            log(DesEvent::Fired, rule.key, rule.label, 0);
            // The part keeps the number of the first token consumed by the rule,
            // a job's token before an input's, and the data of the other tokens
            // is added to it.
            Part part; bool first = true;
            const auto merge = [&](Part token) {
                if (first) { part.id = token.id; part.data = token.data; first = false; }
                else for (auto it = token.data.begin(); it != token.data.end(); ++it) part.data.insert(it.key(), it.value());
                for (const auto& key : std::as_const(token.holds)) if (!part.holds.contains(key)) part.holds << key;
                for (const auto& key : std::as_const(token.conditions)) if (!part.conditions.contains(key)) part.conditions << key;
            };
            for (std::size_t n = 0; n < rule.needJobs.size(); ++n) merge(take(jobs_[std::size_t(rule.needJobs[n])].done, grant.jobTokens[n]));
            for (std::size_t n = 0; n < rule.needInputs.size(); ++n)
                if (grant.inputTokens[n]) merge(take(inputs_[std::size_t(rule.needInputs[n])].waiting, grant.inputTokens[n]));
            if (first) part.id = ++tokens_;
            for (int j : rule.needInputs)
                if (inputs_[std::size_t(j)].condition() && !part.conditions.contains(inputs_[std::size_t(j)].key)) part.conditions << inputs_[std::size_t(j)].key;
            for (int j : rule.needResources) {
                auto& resource = resources_[std::size_t(j)];
                --resource.idle; ++resource.taken; resource.lastTaken = stamp;
                if (!part.holds.contains(resource.key)) part.holds << resource.key;
            }
            for (int j : rule.releaseResources) {
                auto& resource = resources_[std::size_t(j)];
                if (!part.holds.removeOne(resource.key)) { ++stray_; continue; }
                if (resource.idle < resource.capacity) ++resource.idle;
                ++resource.released; resource.lastReleased = stamp;
                log(DesEvent::Released, resource.key, resource.label, part.id);
            }
            part.since = stamp; part.turn = ++turns_; part.asked = false;
            bool carrier = true;
            for (int j : rule.startJobs) {
                auto& job = jobs_[std::size_t(j)];
                Part token = part;
                if (!carrier) token.holds.clear();
                carrier = false;
                ++job.started; job.lastStarted = stamp;
                log(DesEvent::Started, job.key, job.label, token.id);
                job.active.push_back(token);
                starts.push_back({job.key, std::move(token)});
            }
            // A rule that ends a part's path returns the resources still held by
            // the part.
            if (rule.startJobs.empty()) giveBack(part);
            for (int j : rule.emitOutputs) {
                auto& output = outputs_[std::size_t(j)];
                ++output.count; output.lastEmitted = stamp;
                log(DesEvent::Output, output.key, output.label, part.id);
                emits.push_back({output.key, part});
            }
            // Each event fed by the rule starts a part of its own. Its data
            // holds the rule's key (cause) and the number of the part it came
            // from (part), and does not include their data.
            for (int j : rule.feedInputs)
                enqueue(j, {{QStringLiteral("cause"), rule.key}, {QStringLiteral("part"), qint64(part.id)}});
        }
        // The modules' callbacks run once the whole step is in the marking.
        for (const auto& start : starts) {
            const int index = find(jobs_, start.job);
            if (index < 0) continue;
            const auto run = jobs_[std::size_t(index)].hooks.start;
            if (run) run(start.token.json());
        }
        for (const auto& [key, token] : emits) {
            const int index = find(outputs_, key);
            if (index < 0) continue;
            const auto produce = outputs_[std::size_t(index)].hooks.produce;
            if (produce) produce(token.json());
        }
    }
    // When a rule lacks only resources that are busy, the jobs that hold them
    // and declared that they give way are asked to finish. The controller does
    // not take a resource away: the job ends, reports its completion, and its
    // rule releases the resource.
    bool askToFinish(const std::vector<quint8>& blockedByJobs, const std::vector<quint8>& blockedByResources,
                     const std::vector<quint8>& blockedByInputs)
    {
        std::vector<Ask> asks;
        for (std::size_t i = 0; i < rules_.size(); ++i) {
            const auto& rule = rules_[i];
            if (!rule.resolved || blockedByJobs[i] || blockedByInputs[i] || !blockedByResources[i]) continue;
            bool onlyBusy = true;
            for (int j : rule.needResources) onlyBusy = onlyBusy && resources_[std::size_t(j)].up;
            if (!onlyBusy) continue;
            for (int j : rule.needResources) {
                const auto& resource = resources_[std::size_t(j)];
                if (resource.idle > 0) continue;
                for (auto& job : jobs_) {
                    if (!job.hooks.finish || !job.givesWay) continue;
                    for (auto& token : job.active) {
                        if (token.asked || !token.holds.contains(resource.key)) continue;
                        token.asked = true;
                        log(DesEvent::AskedToFinish, job.key, job.label, token.id);
                        asks.push_back({job.key, token});
                    }
                }
            }
        }
        for (const auto& ask : asks) {
            const int index = find(jobs_, ask.job);
            if (index < 0) continue;
            const auto finish = jobs_[std::size_t(index)].hooks.finish;
            if (finish) finish(ask.token.json());
        }
        return !asks.empty();
    }

    std::vector<Job> jobs_;
    std::vector<Resource> resources_;
    std::vector<Input> inputs_;
    std::vector<Output> outputs_;
    std::vector<Declared> declared_;      // the modules' rules
    std::vector<Overlay> overlays_;       // in the order they apply
    std::vector<Rule> rules_;             // the rule base in force
    QHash<QString, DesHooks> policies_;
    QHash<QString, QPair<QString, quint64>> stamps_;   // by rule key: the rule's latest text, and that text's change stamp
    quint64 changes_ = 0;
    std::vector<Listener> listeners_;
    std::vector<DesHooks> guards_;        // callbacks that return the reason the engine may not evaluate now
    struct Ask { QString job; Part token; };
    std::vector<Ask> asks_;               // jobs asked to finish; the next evaluation calls their finish callbacks
    QTimer* retry_ = nullptr;             // runs an evaluation held back by a guard
    QString lastGuard_;                   // the last reason given by a guard
    qint64 lastRefusalAt_ = never;        // when that reason was given, on this engine's clock
    bool producersPaused_ = false;
    quint64 drainRejected_ = 0;
    bool guarded_ = false;                // an evaluation waits for a guard
    qint64 heldSince_ = never;            // since when, while guarded_
    QString heldBy_;                      // the owner of the guard that holds it
    quint64 deferred_ = 0;
    QHash<QObject*, QMetaObject::Connection> watched_;
    DesMatrix fv_, fr_, fu_, fd_, sv_, sr_, sy_, su_, waits_;
    std::vector<quint8> lastX_, lastUd_, lastVs_, lastRs_, lastY_, lastFed_;
    std::vector<DesEvent> events_;
    QJsonArray circular_;
    std::vector<Note> notes_;             // the problems found in the modules' registrations
    std::vector<DesProblem> fileProblems_;
    QString ruleFile_;
    QByteArray fileContent_;              // the rule file's content at its last reading
    bool fileExisted_ = false;
    QFileSystemWatcher* watcher_ = nullptr;
    QTimer* reload_ = nullptr;
    QElapsedTimer clock_;
    qint64 origin_ = 0, lastFiredAt_ = never;
    quint64 tokens_ = 0, turns_ = 0, sequence_ = 0, structure_ = 0, state_ = 0, steps_ = 0, returned_ = 0, stray_ = 0, depthLimited_ = 0;
    quint64 attrsRevision_ = 0;   // raised by each change of an element's attributes, apart from the structure
    std::vector<quint64> refused_;        // the events refused by the last evaluation
    int defer_ = 0, depth_ = 0;
    bool dirty_ = true, pending_ = false, retired_ = false, fileApplied_ = true;
};

// The port is the object held by the modules. It adds only functions and a
// static constant to QObject, so its layout is QObject's, and every module
// sees the same object, whichever version of this header was used to build
// the module: a child of the application object with the object name
// "qtraDes", and a property of the port holds the engine.
class Des final : public QObject {
public:
    enum : qint64 { never = DesMachine::never };
    // Returns the controller's port. The first caller creates the port and
    // installs the engine defined in its copy of this header; a later caller
    // whose copy defines a newer engine replaces the installed one, and the
    // new engine takes over the state. The port is a child of the application
    // object, so every module and the agent's endpoint find the same port; a
    // test passes an object of its own as the host.
    static Des* acquire(QObject* host = QCoreApplication::instance())
    {
        Des* port = find(host);
        if (!port) port = new Des(host);
        const int installed = port->property("qtraDesEngineVersion").toInt();
        if (installed < DesMachine::version) {
            DesMachine::install(port);
        } else if (installed == DesMachine::version
                   && port->engineDigest() != QLatin1String(DesMachine::codeDigest())) {
            // The version is the same and the code differs, so this module
            // runs against the installed engine and not against its own. The
            // mismatch is recorded in a property of the port, and
            // engineMismatches() reads it from there.
            QStringList mismatches = port->property("qtraDesEngineMismatches").toStringList();
            const QString text = QStringLiteral("a module contains engine %1 with digest %2, the installed engine %1 has digest %3, "
                                                "and the module runs against the installed one; a changed engine needs a new version")
                                     .arg(installed).arg(QLatin1String(DesMachine::codeDigest()), port->engineDigest());
            if (!mismatches.contains(text)) port->setProperty("qtraDesEngineMismatches", mismatches << text);
        }
        return port;
    }
    // Returns the port when a module has created it, or null. Unlike acquire,
    // it neither creates a port nor installs an engine, so a caller that only
    // reads uses it.
    static Des* find(QObject* host = QCoreApplication::instance())
    {
        return host ? static_cast<Des*>(host->findChild<QObject*>(QString::fromLatin1(portName), Qt::FindDirectChildrenOnly)) : nullptr;
    }
    // Sends one verb to the engine that is installed now.
    QJsonObject call(const QString& verb, const QJsonObject& arguments = {}, const DesHooks* hooks = nullptr)
    {
        auto* engine = static_cast<DesEngine*>(property("qtraDesEngine").value<void*>());
        return engine ? engine->call(verb, arguments, hooks) : QJsonObject{{QStringLiteral("error"), QStringLiteral("The controller does not have an engine.")}};
    }
    int engineVersion() const { return property("qtraDesEngineVersion").toInt(); }
    // Asks the installed engine for its code digest. The result is empty for
    // engine version 4 or older, because those versions do not report a
    // digest in their version reply.
    QString engineDigest() { return call(QStringLiteral("version")).value(QStringLiteral("digest")).toString(); }
    // The mismatches recorded by acquire(): one text for each module that was
    // built with the installed engine's version and a different digest.
    QStringList engineMismatches() const { return property("qtraDesEngineMismatches").toStringList(); }

    // Registration. Everything registered by a module is removed when its
    // owner object is destroyed or passed to removeOwner().
    void addJob(QObject* owner, DesJob job)
    {
        DesHooks hooks; hooks.owner = owner;
        if (job.start) hooks.start = [run = std::move(job.start)](const QJsonObject& part) { run(DesToken::from(part)); };
        if (job.finish) hooks.finish = [run = std::move(job.finish)](const QJsonObject& part) { run(DesToken::from(part)); };
        call(QStringLiteral("declare"), {{QStringLiteral("kind"), QStringLiteral("job")}, {QStringLiteral("key"), job.key}, {QStringLiteral("label"), job.label},
                                         {QStringLiteral("group"), job.group}, {QStringLiteral("givesWay"), job.givesWay},
                                         {QStringLiteral("finishOnDrain"), job.finishOnDrain},
                                         {QStringLiteral("completionInputs"), QJsonArray::fromStringList(job.completionInputs)},
                                         {QStringLiteral("attrs"), job.attrs}}, &hooks);
    }
    void addResource(QObject* owner, const DesResource& resource)
    {
        DesHooks hooks; hooks.owner = owner;
        call(QStringLiteral("declare"), {{QStringLiteral("kind"), QStringLiteral("resource")}, {QStringLiteral("key"), resource.key},
            {QStringLiteral("label"), resource.label}, {QStringLiteral("group"), resource.group}, {QStringLiteral("capacity"), resource.capacity},
            {QStringLiteral("attrs"), resource.attrs}}, &hooks);
    }
    void addInput(QObject* owner, const DesInput& input)
    {
        DesHooks hooks; hooks.owner = owner;
        call(QStringLiteral("declare"), {{QStringLiteral("kind"), QStringLiteral("input")}, {QStringLiteral("key"), input.key},
            {QStringLiteral("label"), input.label}, {QStringLiteral("group"), input.group}, {QStringLiteral("admit"), DesInput::name(input.kind)},
            {QStringLiteral("attrs"), input.attrs}}, &hooks);
    }
    void addOutput(QObject* owner, DesOutput output)
    {
        DesHooks hooks; hooks.owner = owner;
        if (output.produce) hooks.produce = [run = std::move(output.produce)](const QJsonObject& part) { run(DesToken::from(part)); };
        call(QStringLiteral("declare"), {{QStringLiteral("kind"), QStringLiteral("output")}, {QStringLiteral("key"), output.key},
            {QStringLiteral("label"), output.label}, {QStringLiteral("group"), output.group}, {QStringLiteral("attrs"), output.attrs}}, &hooks);
    }
    // Registers one rule of a module. Returns the reason the rule was left
    // out, or an empty string.
    QString addRule(QObject* owner, const DesRule& rule)
    {
        DesHooks hooks; hooks.owner = owner;
        return DesProblem::from(call(QStringLiteral("rule"), rule.json(), &hooks).value(QStringLiteral("problem"))).text;
    }
    // Registers a module's rules as text, one "key: conditions → consequences"
    // to a line. Returns the problems found in the text and the rules that
    // were left out.
    QStringList addRules(QObject* owner, const QString& text, const QString& group = {})
    {
        DesHooks hooks; hooks.owner = owner;
        return DesProblem::texts(DesProblem::list(call(QStringLiteral("rules"), {{QStringLiteral("text"), text}, {QStringLiteral("group"), group}}, &hooks)
                                                      .value(QStringLiteral("problems"))));
    }
    void removeOwner(QObject* owner)
    {
        DesHooks hooks; hooks.owner = owner;
        call(QStringLiteral("forget"), {}, &hooks);
    }
    // Sets the overlay of one source; see DesMachine::setOverlay.
    DesEdit setOverlay(const QString& source, const QJsonObject& document)
    {
        const QJsonObject result = call(QStringLiteral("overlay"), {{QStringLiteral("source"), source}, {QStringLiteral("document"), document}});
        DesEdit edit; edit.applied = result.value(QStringLiteral("applied")).toBool();
        edit.errors = DesProblem::list(result.value(QStringLiteral("errors"))); edit.notes = DesProblem::list(result.value(QStringLiteral("notes")));
        if (result.contains(QStringLiteral("error"))) edit.errors.push_back({QStringLiteral("error"), {}, result.value(QStringLiteral("error")).toString()});
        return edit;
    }
    // Sets the file that holds the engine's overlay. The engine reads the file
    // again whenever it changes.
    void useRuleFile(const QString& path) { call(QStringLiteral("ruleFile"), {{QStringLiteral("path"), path}}); }
    // Calls listener with the result of each reading of the rule file.
    void onRuleFile(QObject* owner, std::function<void(const DesEdit&)> listener)
    {
        DesHooks hooks; hooks.owner = owner;
        hooks.notify = [listener = std::move(listener)](const QJsonObject& notice) {
            if (notice.value(QStringLiteral("notice")).toString() != QLatin1String("ruleFile")) return;
            DesEdit edit; edit.applied = notice.value(QStringLiteral("applied")).toBool();
            edit.errors = DesProblem::list(notice.value(QStringLiteral("errors"))); edit.notes = DesProblem::list(notice.value(QStringLiteral("notes")));
            listener(edit);
        };
        call(QStringLiteral("listen"), {}, &hooks);
    }
    // A dispatching rule for one place: when several rules could take the
    // place's oldest token, the callback returns the index of the rule that
    // takes it, or -1 to leave the order as it is. The callback receives each
    // candidate rule with its needs and marks, so it can choose by element
    // ("the rule that needs worker.A"), and the choice does not depend on the
    // rules' keys. Without a callback, the rule with the higher
    // priority wins, and among rules of equal priority the one whose parts
    // have waited longest.
    using Policy = std::function<int(const DesToken& token, const std::vector<DesChoice>& choices)>;
    // Replaces the attributes given to an element by its owner for a view.
    void setAttrs(QObject* owner, const QString& key, const QJsonObject& attrs)
    {
        DesHooks hooks; hooks.owner = owner;
        call(QStringLiteral("attrs"), {{QStringLiteral("key"), key}, {QStringLiteral("attrs"), attrs}}, &hooks);
    }
    // Registers a guard: a callback that returns the reason the engine may not
    // evaluate now, or an empty string; see DesHooks::refuse.
    void guard(QObject* owner, std::function<QString()> refuse)
    {
        DesHooks hooks; hooks.owner = owner; hooks.refuse = std::move(refuse);
        call(QStringLiteral("guard"), {}, &hooks);
    }
    // Returns the reason the engine may not evaluate now, or an empty string.
    QString refusal() { return ask("refusal", {}).toString(); }
    void setPolicy(QObject* owner, const QString& place, Policy policy)
    {
        DesHooks hooks; hooks.owner = owner;
        hooks.choose = [policy = std::move(policy)](const QJsonObject& part, const QJsonArray& choices) {
            std::vector<DesChoice> all;
            for (const auto& value : choices) {
                const QJsonObject choice = value.toObject();
                all.push_back({choice.value(QStringLiteral("rule")).toString(), desStrings(choice.value(QStringLiteral("needs"))), desStrings(choice.value(QStringLiteral("marks")))});
            }
            return policy(DesToken::from(part), all);
        };
        call(QStringLiteral("policy"), {{QStringLiteral("place"), place}}, &hooks);
    }

    QJsonObject producerDrain(const QString& action = QStringLiteral("status"))
    { return call(QStringLiteral("drain"), {{QStringLiteral("action"), action}}); }

    // Events from the modules.
    DesOffer post(const QString& key, const QJsonObject& data = {})
    {
        const QJsonObject answer = call(QStringLiteral("post"), {{QStringLiteral("key"), key}, {QStringLiteral("data"), data}});
        DesOffer offer = offerOf(answer, QStringLiteral("lacking"));
        offer.token = quint64(answer.value(QStringLiteral("token")).toDouble()); offer.accepted = answer.value(QStringLiteral("accepted")).toBool();
        offer.started = answer.value(QStringLiteral("started")).toBool();
        return offer;
    }
    // Returns post()'s answer for this input as if an event were posted now,
    // without posting it: accepted is false when the event would be refused,
    // and started is true when the event would be accepted and lacking is
    // empty.
    DesOffer lack(const QString& input)
    {
        const QJsonObject answer = call(QStringLiteral("ask"), {{QStringLiteral("what"), QStringLiteral("lacking")}, {QStringLiteral("key"), input}});
        DesOffer offer = offerOf(answer, QStringLiteral("labels"));
        offer.accepted = !answer.value(QStringLiteral("refused")).toBool() && !answer.contains(QStringLiteral("error"));
        offer.started = offer.accepted && offer.lacking.isEmpty();
        return offer;
    }
    bool withdraw(const QString& key, quint64 token)
    {
        return call(QStringLiteral("withdraw"), {{QStringLiteral("key"), key}, {QStringLiteral("token"), qint64(token)}}).value(QStringLiteral("done")).toBool();
    }
    void setLevel(const QString& key, bool on) { call(QStringLiteral("level"), {{QStringLiteral("key"), key}, {QStringLiteral("on"), on}}); }
    void setUp(const QString& key, bool up, const QString& reason = {})
    {
        call(QStringLiteral("service"), {{QStringLiteral("key"), key}, {QStringLiteral("up"), up}, {QStringLiteral("reason"), reason}});
    }
    bool complete(const QString& key, quint64 token, const QJsonObject& outcome = {}, const QString& continuation = {})
    {
        return call(QStringLiteral("complete"), {{QStringLiteral("key"), key}, {QStringLiteral("token"), qint64(token)}, {QStringLiteral("outcome"), outcome},
                                                   {QStringLiteral("continuation"), continuation}})
            .value(QStringLiteral("done")).toBool();
    }
    // Opens a batch for the lifetime of the object, so several events that
    // belong to one moment, such as a job's completion and the input that
    // tells how it ended, are evaluated together when the batch closes.
    class Together {
    public:
        explicit Together(Des* des) : des_(des) { if (des_) des_->call(QStringLiteral("batch"), {{QStringLiteral("open"), true}}); }
        ~Together() { if (des_) des_->call(QStringLiteral("batch"), {{QStringLiteral("open"), false}}); }
        Together(const Together&) = delete;
        Together& operator=(const Together&) = delete;
    private:
        QPointer<Des> des_;
    };

    // Queries.
    QJsonValue ask(const char* what, const QString& key)
    {
        return call(QStringLiteral("ask"), {{QStringLiteral("what"), QLatin1String(what)}, {QStringLiteral("key"), key}}).value(QStringLiteral("value"));
    }
    bool has(const QString& key) { return ask("has", key).toBool(); }
    bool idle(const QString& resource) { return ask("idle", resource).toBool(); }
    bool held(const QString& resource) { return ask("held", resource).toBool(); }
    int active(const QString& job) { return ask("active", job).toInt(); }
    int waiting(const QString& input) { return ask("waiting", input).toInt(); }
    // Returns the labels of the elements missing for an event on this input,
    // if the event were posted now: out-of-service resources and unmet
    // conditions, or busy resources. The list is empty when a rule would take
    // the event at once.
    QStringList lacking(const QString& input, bool* down = nullptr, QString* reason = nullptr)
    {
        const QJsonObject answer = call(QStringLiteral("ask"), {{QStringLiteral("what"), QStringLiteral("lacking")}, {QStringLiteral("key"), input}});
        if (down) *down = answer.value(QStringLiteral("down")).toBool();
        if (reason) *reason = answer.value(QStringLiteral("reason")).toString();
        return desStrings(answer.value(QStringLiteral("labels")));
    }
    // The current problems as the engine's English sentences (problems()), and
    // with their codes (problemList()).
    QStringList problems() { return DesProblem::texts(problemList()); }
    std::vector<DesProblem> problemList() { return DesProblem::list(call(QStringLiteral("model")).value(QStringLiteral("problems"))); }
    // Returns each element's declaration with its state, and the engine's
    // counters and event log, for people and for the agent to read.
    QJsonObject status() { return call(QStringLiteral("status")); }

private:
    // The port's object name. The code in every module's copy of this header
    // finds the port by this name.
    static constexpr const char* portName = "qtraDes";
    explicit Des(QObject* host) : QObject(host) { setObjectName(QString::fromLatin1(portName)); }
    // Reads the missing elements from an answer of post or of ask("lacking").
    static DesOffer offerOf(const QJsonObject& answer, const QString& labels)
    {
        DesOffer offer;
        offer.down = answer.value(QStringLiteral("down")).toBool(); offer.lacking = desStrings(answer.value(labels));
        offer.reason = answer.value(QStringLiteral("reason")).toString(); offer.anyOf = answer.value(QStringLiteral("anyOf")).toBool();
        const QJsonObject holders = answer.value(QStringLiteral("holders")).toObject();
        for (auto each = holders.begin(); each != holders.end(); ++each) offer.holders.insert(each.key(), desStrings(each.value()));
        if (answer.contains(QStringLiteral("error"))) offer.lacking << answer.value(QStringLiteral("error")).toString();
        return offer;
    }
};

// A reader's copy of the controller: the model and the marking in plain
// vectors, read again only when the engine's revision numbers show a change.
// A view that draws the controller every frame reads it from this copy.
class DesMirror {
public:
    enum : qint64 { never = DesMachine::never };
    struct Part { quint64 id = 0; QStringList holds; };
    // The engine's field tables fill these structs, so the members have the
    // same names as the engine's fields. endsEarly is true when the job's
    // module gave it a finish callback, and givesWay is true when the job
    // gives way; giving way also requires that callback.
    struct Job {
        QString key, label, group;
        QJsonObject attrs;
        bool givesWay = true, endsEarly = false;
        std::vector<Part> active, done;
        quint64 started = 0, completed = 0;
        qint64 lastStarted = never, lastCompleted = never;
    };
    struct Resource {
        QString key, label, group, reason;
        QJsonObject attrs;
        int capacity = 1, idle = 1;
        bool up = true;
        quint64 taken = 0, released = 0;
        qint64 lastTaken = never, lastReleased = never;
    };
    struct Input {
        QString key, label, group;
        QJsonObject attrs;
        DesInput::Kind kind = DesInput::Queue;
        bool on = false;
        std::vector<Part> waiting;
        quint64 posted = 0, refused = 0;
        qint64 lastPosted = never;
        bool condition() const { return kind == DesInput::Condition; }
    };
    struct Output { QString key, label, group; QJsonObject attrs; quint64 count = 0; qint64 lastEmitted = never; };
    struct Rule : DesRule {
        QString source, why;   // why holds the engine's English sentence
        QStringList missing;
        std::vector<int> needJobs, needResources, needInputs, startJobs, releaseResources, emitOutputs, feedInputs;
        bool resolved = false, refused = false;
        int dispatch = -1;
        quint64 fired = 0;
        qint64 lastFired = never;
    };

    // Reads the changes since the last call, and returns whether there were
    // any.
    bool refresh(Des* des)
    {
        des_ = des;
        if (!des) return false;
        const QJsonObject revision = des->call(QStringLiteral("revision"));
        const quint64 structure = number(revision.value(QStringLiteral("structure"))), state = number(revision.value(QStringLiteral("state"))),
                      attrs = number(revision.value(QStringLiteral("attrs")));
        if (loaded_ && structure == structure_ && state == state_ && attrs == attrsRevision_) return false;
        // When only the attributes changed, the elements' attrs are updated in
        // place, and the structure revision stays as it is.
        const bool reread = !loaded_ || structure != structure_;
        if (reread) readModel(des->call(QStringLiteral("model")));
        else if (attrs != attrsRevision_) readAttrs(des->call(QStringLiteral("model")));
        if (reread || state != state_)
            readMarking(des->call(QStringLiteral("marking"), {{QStringLiteral("since"), qint64(events_.empty() ? 0 : events_.back().sequence)}}));
        loaded_ = true;
        return true;
    }
    const std::vector<Job>& jobs() const { return jobs_; }
    const std::vector<Resource>& resources() const { return resources_; }
    const std::vector<Input>& inputs() const { return inputs_; }
    const std::vector<Output>& outputs() const { return outputs_; }
    const std::vector<Rule>& rules() const { return rules_; }
    const DesMatrix& fv() const { return fv_; }
    const DesMatrix& fr() const { return fr_; }
    const DesMatrix& fu() const { return fu_; }
    const DesMatrix& fd() const { return fd_; }
    const DesMatrix& sv() const { return sv_; }
    const DesMatrix& sr() const { return sr_; }
    const DesMatrix& sy() const { return sy_; }
    const DesMatrix& su() const { return su_; }
    const std::vector<quint8>& vc() const { return vc_; }
    const std::vector<quint8>& rc() const { return rc_; }
    const std::vector<quint8>& u() const { return u_; }
    const std::vector<quint8>& lastX() const { return lastX_; }
    const std::vector<quint8>& lastUd() const { return lastUd_; }
    const std::vector<quint8>& lastVs() const { return lastVs_; }
    const std::vector<quint8>& lastRs() const { return lastRs_; }
    const std::vector<quint8>& lastY() const { return lastY_; }
    const std::vector<quint8>& lastFed() const { return lastFed_; }
    const std::vector<DesEvent>& events() const { return events_; }
    const std::vector<DesProblem>& problems() const { return problems_; }
    quint64 structure() const { return structure_; }
    quint64 state() const { return state_; }
    quint64 attrsRevision() const { return attrsRevision_; }
    quint64 steps() const { return steps_; }
    qint64 lastFiredAt() const { return lastFiredAt_; }
    // The engine's clock now, computed from its reading at the last refresh
    // and the time elapsed since then.
    qint64 now() const { return engineNow_ + since_.elapsed(); }
    QStringList lacking(const QString& input) const { return des_ ? des_->lacking(input) : QStringList(); }

private:
    static quint64 number(const QJsonValue& value) { return quint64(value.toDouble()); }
    static qint64 stamp(const QJsonValue& value) { return qint64(value.toDouble(double(never))); }
    void readModel(const QJsonObject& model)
    {
        jobs_.clear(); resources_.clear(); inputs_.clear(); outputs_.clear(); rules_.clear(); events_.clear();
        // The declarations are read through the engine's field tables; the
        // model has the same fields as the mirror's structs.
        constexpr unsigned declared = DesDeclared | DesComputed;
        const auto read = [&](const char* kind, auto& elements, const auto& fields) {
            for (const auto& value : model.value(QLatin1String(kind)).toArray()) {
                typename std::decay_t<decltype(elements)>::value_type element;
                desRead<declared>(element, fields, value.toObject());
                elements.push_back(std::move(element));
            }
        };
        read("jobs", jobs_, desJobFields()); read("resources", resources_, desResourceFields());
        read("inputs", inputs_, desInputFields()); read("outputs", outputs_, desOutputFields());
        const QJsonArray jobs = model.value(QStringLiteral("jobs")).toArray();
        for (std::size_t j = 0; j < jobs_.size() && qsizetype(j) < jobs.size(); ++j)
            jobs_[j].endsEarly = jobs.at(qsizetype(j)).toObject().value(QStringLiteral("endsEarly")).toBool();
        for (const auto& value : model.value(QStringLiteral("rules")).toArray()) {
            const QJsonObject o = value.toObject();
            Rule rule; static_cast<DesRule&>(rule) = DesRule::from(o);
            desRead<DesComputed>(rule, desRuleFields(), o);
            rules_.push_back(std::move(rule));
        }
        const QJsonObject matrices = model.value(QStringLiteral("matrices")).toObject();
        const auto matrix = [&](const char* name) { return DesMatrix::from(matrices.value(QLatin1String(name)).toObject()); };
        fv_ = matrix("Fv"); fr_ = matrix("Fr"); fu_ = matrix("Fu"); fd_ = matrix("FD"); sv_ = matrix("Sv"); sr_ = matrix("Sr"); sy_ = matrix("Sy"); su_ = matrix("Su");
        problems_ = DesProblem::list(model.value(QStringLiteral("problems")));
        structure_ = number(model.value(QStringLiteral("structure")));
        attrsRevision_ = number(model.value(QStringLiteral("attrs")));
    }
    // Reads the elements' attributes from a model of the same structure,
    // whose elements are in the same order as when readModel() read them.
    void readAttrs(const QJsonObject& model)
    {
        const auto take = [&](const char* kind, auto& elements) {
            const QJsonArray all = model.value(QLatin1String(kind)).toArray();
            for (std::size_t i = 0; i < elements.size() && qsizetype(i) < all.size(); ++i)
                elements[i].attrs = all.at(qsizetype(i)).toObject().value(QStringLiteral("attrs")).toObject();
        };
        take("jobs", jobs_); take("resources", resources_); take("inputs", inputs_); take("outputs", outputs_);
        attrsRevision_ = number(model.value(QStringLiteral("attrs")));
    }
    void readMarking(const QJsonObject& state)
    {
        const QJsonObject marking = state.value(QStringLiteral("marking")).toObject();
        const QJsonArray jobs = marking.value(QStringLiteral("jobs")).toArray(), resources = marking.value(QStringLiteral("resources")).toArray(),
                         inputs = marking.value(QStringLiteral("inputs")).toArray(), outputs = marking.value(QStringLiteral("outputs")).toArray(),
                         rules = marking.value(QStringLiteral("rules")).toArray();
        // The state is read through the same tables, element by element, in the
        // model's order.
        const auto read = [](auto& elements, const QJsonArray& marked, const auto& fields) {
            for (std::size_t i = 0; i < elements.size() && qsizetype(i) < marked.size(); ++i) desRead<DesMarked>(elements[i], fields, marked.at(qsizetype(i)).toObject());
        };
        read(jobs_, jobs, desJobFields()); read(resources_, resources, desResourceFields()); read(inputs_, inputs, desInputFields());
        read(outputs_, outputs, desOutputFields()); read(rules_, rules, desRuleFields());
        const QJsonObject vectors = state.value(QStringLiteral("vectors")).toObject();
        const auto bits = [&](const char* name) { return desBits(vectors.value(QLatin1String(name)).toString()); };
        vc_ = bits("vc"); rc_ = bits("rc"); u_ = bits("u"); lastX_ = bits("x"); lastUd_ = bits("uD"); lastVs_ = bits("vs"); lastRs_ = bits("rs");
        lastY_ = bits("y"); lastFed_ = bits("fed");
        lastFiredAt_ = stamp(vectors.value(QStringLiteral("firedAt")));
        for (const auto& value : state.value(QStringLiteral("events")).toArray()) events_.push_back(DesEvent::from(value.toObject()));
        if (events_.size() > 160) events_.erase(events_.begin(), events_.end() - 128);
        state_ = number(state.value(QStringLiteral("state"))); steps_ = number(state.value(QStringLiteral("steps")));
        // An engine older than this header reports the problems only with the model.
        if (state.contains(QStringLiteral("problems"))) problems_ = DesProblem::list(state.value(QStringLiteral("problems")));
        engineNow_ = qint64(state.value(QStringLiteral("now")).toDouble()); since_.restart();
    }

    QPointer<Des> des_;
    std::vector<Job> jobs_;
    std::vector<Resource> resources_;
    std::vector<Input> inputs_;
    std::vector<Output> outputs_;
    std::vector<Rule> rules_;
    DesMatrix fv_, fr_, fu_, fd_, sv_, sr_, sy_, su_;
    std::vector<quint8> vc_, rc_, u_, lastX_, lastUd_, lastVs_, lastRs_, lastY_, lastFed_;
    std::vector<DesEvent> events_;
    std::vector<DesProblem> problems_;
    QElapsedTimer since_;
    qint64 engineNow_ = 0, lastFiredAt_ = never;
    quint64 structure_ = 0, state_ = 0, steps_ = 0, attrsRevision_ = 0;
    bool loaded_ = false;
};

} // namespace qtra
