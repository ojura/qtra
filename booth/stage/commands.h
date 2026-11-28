#pragma once

// This header holds the registry of slash commands for the DJ desk's Magic
// box. Any loaded module can register commands, and the desk lists, completes
// and dispatches the commands registered at that moment. Like the scene and
// formation registries, this registry is a child of the host cube with an
// object name, so separately loaded modules find and share it. A module's
// commands are removed when the QObject that registered them is destroyed.
// When a name is registered again, the new command replaces the older one, so
// a reloaded module takes over its commands without a restart of the desk.
// Modules compiled from the same code of this header share one registry object
// (registries.h); commands registered in an object of another identity are not
// listed or run here.
//
// At most one console at a time receives the events of every run, whoever
// starts the run: the desk, the countdown, the steps of a declared command or
// the DJ agent. When a run starts, the console receives the command line, the
// run's depth and the number of its parent run; then it receives each output
// line and the run's one outcome.
#include "demo/registries.h"

#include <QHash>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QRegularExpression>
#include <QStringList>
#include <QVariant>

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace party {

// Returns the words case-folded and without Croatian diacritics, so /pomoć and
// /pomoc match.
inline QString foldCommand(QString words)
{
    words = words.toCaseFolded();
    words.replace(QChar(0x0111), QLatin1Char('d'));   // NFD does not decompose đ
    words = words.normalized(QString::NormalizationForm_D);
    words.removeIf([](QChar c) { return c.category() == QChar::Mark_NonSpacing; });
    return words;
}

// The kind of a console output line. A Missing line reports that the run
// needed a resource and did not have it (Spotify, speech, a playing song). The
// console marks such a line with ⊗, the AND operator of matrix-based
// discrete-event control; the LARICS lab has published work on that method.
enum class Output : quint8 { Info, Progress, Warning, Error, Missing };
using CommandPrint = std::function<void(Output kind, const QString& line)>;

struct CommandCall {
    QString word;        // the name or alias as typed, without the slash
    QString arguments;   // everything after the first whitespace, trimmed
    QString sender;      // the text in the desk's name field, or the name of whoever else started the run
    quint64 job = 0;     // the console's number for this run; 0 without a console
    int depth = 0;       // 0 for a run started from outside a command; each command run by a command adds one
    CommandPrint print;  // writes the run's console output; empty without a console
    // Output may be written any number of times, before or after the reply.
    void say(const QString& line, Output kind = Output::Info) const { if (print) print(kind, line); }
};

// Called once per run: ok is true when the command succeeded, and notice is
// the text for the desk.
using CommandReply = std::function<void(bool ok, const QString& notice)>;

// The console's callbacks, called for every run. started() returns the run's
// number; its parent argument is the number of the run that started this one,
// or 0.
struct CommandConsole {
    std::function<quint64(const CommandCall& call, const QString& line, quint64 parent)> started;
    std::function<void(quint64 job, Output kind, const QString& line)> output;
    std::function<void(quint64 job, bool ok, const QString& notice)> finished;
};

// An argument text offered by the Magic box for a command, with a help text
// that describes its effect. When help is empty, the box shows the command's
// help.
struct Completion {
    QString text;
    QString help;
};

// A command argument that is a whole number in a range, such as a share in
// percent. A range does not have a list of choices, so the Magic box offers a
// step up and a step down from the current value and the two ends of the
// range. The argument is the number itself or a step from the current value:
// "+", "-", "+7", "-7". Every range starts at 0 or above, so a leading minus
// is always a step.
struct NumberRange {
    int smallest, largest, step;
    // Returns the value requested by the argument; a step stops at the end of
    // the range. Returns std::nullopt when the argument is neither a number
    // nor a step, or when the number lies outside the range.
    std::optional<int> value(QString argument, int now) const
    {
        argument.remove(QLatin1Char('%'));
        argument.replace(QChar(0x2212), QLatin1Char('-'));   // the typographic minus
        argument = argument.simplified();
        const bool up = argument.startsWith(QLatin1Char('+')), down = argument.startsWith(QLatin1Char('-'));
        bool ok = true;
        if (up || down) {
            const QString amount = argument.mid(1).trimmed();
            const qint64 by = amount.isEmpty() ? step : amount.toInt(&ok);
            if (!ok || by < 0) return std::nullopt;
            return int(std::clamp<qint64>(now + (up ? by : -by), smallest, largest));
        }
        const int number = argument.toInt(&ok);
        if (!ok || number < smallest || number > largest) return std::nullopt;
        return number;
    }
    // The start of each offer's help text, one for each kind of offer: "Veći
    // roboti" gives "Veći roboti: 30 %".
    struct Words { QString larger, smaller, largest, smallest; };
    // Returns the offers for the Magic box from the current value: a step up
    // and a step down, each with its resulting value, then the two ends of the
    // range. `shown` formats a value the same way as the command's `now`. An
    // offer that would leave the value unchanged is left out.
    QList<Completion> completions(int now, const std::function<QString(int)>& shown, const Words& words) const
    {
        QList<Completion> offers;
        const auto offer = [&](const QString& text, const QString& what, int value) {
            if (value != now) offers.push_back({text, QStringLiteral("%1: %2").arg(what, shown(value))});
        };
        offer(QStringLiteral("+%1").arg(step), words.larger, std::min(now + step, largest));
        offer(QStringLiteral("-%1").arg(step), words.smaller, std::max(now - step, smallest));
        offer(QString::number(largest), words.largest, largest);
        offer(QString::number(smallest), words.smallest, smallest);
        return offers;
    }
};

struct Command {
    QString name;          // the main name, without the slash
    QStringList aliases;
    QString usage;         // shown after the name, such as "<tekst>"
    QString help;          // one line
    QString group;         // heading in the command list
    QStringList choices;   // completions for the first argument
    std::function<void(const CommandCall&, CommandReply)> run;
    // These two functions give the Magic box a discrete-event view of the
    // command: the transition caused by the command in the current state, and
    // the missing resource that blocks the command in this state.
    std::function<QString()> now;       // the current value, or the transition caused by the command ("svira → stoji")
    // Returns the missing resource while the command cannot take effect with
    // this argument, and an empty string otherwise. The argument is one of the
    // command's choices, the text typed after its name, or empty for the
    // command alone. A choice that does not need the missing resource gets an
    // empty string, such as /slika uključi while only showing a photograph is
    // blocked.
    std::function<QString(const QString& argument)> blocked;
    QString blockedWith(const QString& argument = {}) const { return blocked ? blocked(argument) : QString(); }
    // Returns the complete argument texts offered by the Magic box for the
    // text typed after the name, each with its help, such as "govor=" and then
    // "govor=uključeno" for /postavi. When this function is not set, the box
    // offers the choices.
    std::function<QList<Completion>(const QString& arguments)> complete;
    // The range of a command whose argument is a number (/energija,
    // /veličina). The stage's status lists the range with the current value,
    // so the range can be read without typing the command into the Magic box.
    std::optional<NumberRange> range;
    QList<Completion> completions(const QString& arguments) const
    {
        if (complete) return complete(arguments);
        QList<Completion> offers;
        for (const auto& choice : choices) offers.push_back({choice, {}});
        return offers;
    }
};

// A setting registered by a module, with its values, its current value and the
// one function that sets it. /postavi lists the settings and sets one by its
// key. Commands that change the same thing, such as /govor uključi, call that
// function too.
struct Setting {
    QString key;
    QStringList aliases;
    QStringList values;
    QString help;
    std::function<QString()> now;
    std::function<void(const QString& value, CommandReply)> set;
};
// switchWord writes the value of a switch as a word, and switchValue reads a
// word that means on or off.
inline QString switchWord(bool on) { return on ? QStringLiteral("uključeno") : QStringLiteral("isključeno"); }
inline std::optional<bool> switchValue(const QString& word)
{
    static const QStringList on{QStringLiteral("ukljuceno"), QStringLiteral("ukljuci"), QStringLiteral("da"), QStringLiteral("on"),
                                QStringLiteral("true"), QStringLiteral("1")};
    static const QStringList off{QStringLiteral("iskljuceno"), QStringLiteral("iskljuci"), QStringLiteral("ne"), QStringLiteral("off"),
                                 QStringLiteral("false"), QStringLiteral("0")};
    const QString folded = foldCommand(word.trimmed());
    if (on.contains(folded)) return true;
    if (off.contains(folded)) return false;
    return std::nullopt;
}

// Splits "/name arguments" into its word and arguments. Returns false when the
// text is not a command; "//text" is ordinary text that starts with a slash.
inline bool parseCommand(const QString& text, CommandCall& call)
{
    const QString trimmed = text.trimmed();
    if (!trimmed.startsWith(QLatin1Char('/')) || trimmed.startsWith(QStringLiteral("//"))) return false;
    static const QRegularExpression space(QStringLiteral("\\s"));
    const QString body = trimmed.mid(1);
    const qsizetype split = body.indexOf(space);
    call.word = split < 0 ? body : body.left(split);
    call.arguments = split < 0 ? QString() : body.mid(split + 1).trimmed();
    return true;
}

class Commands final : public QObject {
    // The party's modules share one object of this registry
    // (include/agent/shared_object.h).
    QTRA_SHARED_OBJECT("partyCommands");
public:
    // A declared command may run commands that run commands in turn. A run
    // nested deeper than this is refused, so a loop of commands ends.
    static constexpr int maxDepth = 6;
    // Returns the host's registry built from this module's code, and creates
    // the registry when the host does not have one. `keeper` is the joining
    // module's object that lives as long as the module's join (qtra::join).
    // The registry deletes itself once the owners of all its commands and
    // settings and the owner of its console have been destroyed. Only the
    // destruction of a registered owner deletes the registry (removeOwner,
    // clearConsole), so a newly created registry stays until its first
    // registered owner is destroyed.
    static Commands* acquire(QObject* host, QObject* keeper)
    {
        return qtra::join<Commands>(host, keeper, [host](const QList<QObject*>&) { return new Commands(host); });
    }
    void add(QObject* owner, Command command)
    {
        QStringList names{foldCommand(command.name)};
        for (const auto& alias : std::as_const(command.aliases)) names << foldCommand(alias);
        // A newer registration takes over every name it uses.
        for (auto& entry : entries_) {
            entry.names.removeIf([&](const QString& name) { return names.contains(name); });
        }
        entries_.erase(std::remove_if(entries_.begin(), entries_.end(), [](const Entry& e) { return e.names.isEmpty(); }), entries_.end());
        if (!watched_.contains(owner))
            watched_.insert(owner, connect(owner, &QObject::destroyed, this, [this, owner] { removeOwner(owner); }));
        entries_.push_back({owner, std::move(command), names});
        ++revision_;
    }
    // A newer registration of a key takes it over, as for command names.
    void addSetting(QObject* owner, Setting setting)
    {
        const QString key = foldCommand(setting.key);
        settings_.erase(std::remove_if(settings_.begin(), settings_.end(), [&](const SettingEntry& e) {
            return !e.owner || foldCommand(e.setting.key) == key; }), settings_.end());
        if (!watched_.contains(owner))
            watched_.insert(owner, connect(owner, &QObject::destroyed, this, [this, owner] { removeOwner(owner); }));
        settings_.push_back({owner, std::move(setting)});
        ++revision_;
    }
    // Returns every setting whose owner still exists, sorted by key.
    std::vector<const Setting*> settings() const
    {
        std::vector<const Setting*> result;
        for (const auto& entry : settings_) if (entry.owner) result.push_back(&entry.setting);
        std::stable_sort(result.begin(), result.end(), [](const Setting* a, const Setting* b) { return foldCommand(a->key) < foldCommand(b->key); });
        return result;
    }
    const Setting* findSetting(const QString& word) const
    {
        const QString folded = foldCommand(word.trimmed());
        for (const auto* setting : settings()) {
            if (foldCommand(setting->key) == folded) return setting;
            for (const auto& alias : setting->aliases) if (foldCommand(alias) == folded) return setting;
        }
        return nullptr;
    }
    void removeOwner(QObject* owner)
    {
        // An owner's QPointer is already null while the owner emits
        // destroyed(), so entries with a null owner are removed as well.
        settings_.erase(std::remove_if(settings_.begin(), settings_.end(), [owner](const SettingEntry& e) {
            return !e.owner || e.owner == owner; }), settings_.end());
        entries_.erase(std::remove_if(entries_.begin(), entries_.end(), [owner](const Entry& e) {
            return !e.owner || e.owner == owner; }), entries_.end());
        if (watched_.contains(owner)) disconnect(watched_.take(owner));
        ++revision_;
        deleteIfUnowned();
    }
    const Command* find(const QString& word) const
    {
        const QString folded = foldCommand(word);
        for (auto entry = entries_.rbegin(); entry != entries_.rend(); ++entry)
            if (entry->owner && entry->names.contains(folded)) return &entry->command;
        return nullptr;
    }
    // Returns every command whose owner still exists, sorted by group and then
    // by name.
    std::vector<const Command*> list() const
    {
        std::vector<const Command*> result;
        for (const auto& entry : entries_) if (entry.owner) result.push_back(&entry.command);
        std::stable_sort(result.begin(), result.end(), [](const Command* a, const Command* b) {
            return a->group == b->group ? foldCommand(a->name) < foldCommand(b->name) : a->group < b->group;
        });
        return result;
    }
    // Returns the folded names that still belong to the command; a newer
    // registration may have taken some of them.
    QStringList namesOf(const Command* command) const
    {
        for (const auto& entry : entries_) if (&entry.command == command) return entry.names;
        return {};
    }
    // A command word as a guest types it: its spelling, the command run by it,
    // and whether it is one of the command's aliases or the command's main
    // name.
    struct Word { QString word; const Command* command; bool alias; };
    // Returns every word of every live command, in list() order: each
    // command's name and then its aliases, spelled as registered, once for
    // each folded form, and without the words taken by a newer registration.
    // The command list shown for "/", completion, /moduli and /pomoć all read
    // this list, so they show the same words.
    std::vector<Word> words() const
    {
        std::vector<Word> result;
        for (const auto* command : list()) for (auto& word : wordsOf(command)) result.push_back(std::move(word));
        return result;
    }
    std::vector<Word> wordsOf(const Command* command) const
    {
        std::vector<Word> result;
        const QStringList owned = namesOf(command);
        QStringList seen;
        QStringList spellings{command->name};
        spellings << command->aliases;
        for (const auto& spelling : std::as_const(spellings)) {
            const QString folded = foldCommand(spelling);
            if (!owned.contains(folded) || seen.contains(folded)) continue;
            seen << folded;
            result.push_back({spelling, command, foldCommand(command->name) != folded});
        }
        return result;
    }
    QString ownerOf(const Command* command) const
    {
        for (const auto& entry : entries_)
            if (&entry.command == command && entry.owner) return entry.owner->objectName();
        return {};
    }
    quint64 revision() const { return revision_; }
    // Sets the one console that receives the events of every run. A newer
    // console replaces it, and the console is removed when its owner is
    // destroyed.
    void setConsole(QObject* owner, CommandConsole console)
    {
        if (consoleWatch_) disconnect(consoleWatch_);
        consoleOwner_ = owner; console_ = std::move(console);
        consoleWatch_ = connect(owner, &QObject::destroyed, this, [this, owner] { clearConsole(owner); });
    }
    // The console owner's QPointer is already null while the owner emits
    // destroyed(), so a null owner clears the console as well.
    void clearConsole(QObject* owner)
    {
        if (consoleOwner_ && consoleOwner_ != owner) return;
        if (consoleWatch_) disconnect(consoleWatch_);
        consoleOwner_.clear(); console_ = {};
        deleteIfUnowned();
    }
    bool hasConsole() const { return consoleOwner_ && console_.started; }
    // Runs a command line. Text that is not a command, an unknown command, a
    // command without a handler and a run nested too deeply are reported
    // through the reply as well, so the reply is called exactly once; a second
    // reply from a handler is ignored. A command that runs another command
    // passes its own call as the parent.
    void run(const QString& text, const QString& sender, const CommandReply& reply, const CommandCall* parent = nullptr) const
    {
        CommandCall call; call.sender = sender; call.depth = parent ? parent->depth + 1 : 0;
        const bool parsed = parseCommand(text, call);
        const QPointer<QObject> owner = consoleOwner_;
        const CommandConsole console = owner ? console_ : CommandConsole{};
        if (console.started) call.job = console.started(call, text.trimmed(), parent ? parent->job : 0);
        const quint64 job = call.job;
        if (console.output)
            call.print = [owner, output = console.output, job](Output kind, const QString& line) { if (owner) output(job, kind, line); };
        const auto replied = std::make_shared<bool>(false);
        const CommandReply finish = [owner, finished = console.finished, job, reply, replied](bool ok, const QString& notice) {
            if (*replied) return;
            *replied = true;
            if (owner && finished) finished(job, ok, notice);
            if (reply) reply(ok, notice);
        };
        if (!parsed) { finish(false, QStringLiteral("Naredba počinje kosom crtom, na primjer /pomoć.")); return; }
        if (call.depth > maxDepth) {
            finish(false, QStringLiteral("/%1 nije pokrenuta: naredbe se pokreću jedna iz druge dublje od %2 razina.").arg(call.word).arg(maxDepth));
            return;
        }
        const Command* command = find(call.word);
        if (!command || !command->run) {
            finish(false, QStringLiteral("Nepoznata naredba /%1. Upiši / za popis.").arg(call.word)); return;
        }
        // Copy the handler, because running it may replace this command and
        // destroy the original.
        const auto handler = command->run;
        handler(call, finish);
    }
private:
    explicit Commands(QObject* host) : QObject(host) {}
    // removeOwner and clearConsole call this. Callers hold the registry in a
    // QPointer, and the QPointer becomes null when this function deletes the
    // registry.
    void deleteIfUnowned()
    {
        // An owner of a command, a setting or the console keeps the registry.
        if (consoleOwner_ || std::any_of(entries_.begin(), entries_.end(), [](const Entry& e) { return bool(e.owner); })
            || std::any_of(settings_.begin(), settings_.end(), [](const SettingEntry& e) { return bool(e.owner); })) return;
        delete this;
    }
    struct Entry { QPointer<QObject> owner; Command command; QStringList names; };
    std::vector<Entry> entries_;
    struct SettingEntry { QPointer<QObject> owner; Setting setting; };
    std::vector<SettingEntry> settings_;
    QHash<QObject*, QMetaObject::Connection> watched_;
    quint64 revision_ = 0;
    QPointer<QObject> consoleOwner_;
    CommandConsole console_;
    QMetaObject::Connection consoleWatch_;
};

} // namespace party
