#pragma once

// Slash commands for the DJ desk's Magic box. Any loaded module registers the
// commands it can carry out; the desk lists, completes and dispatches whatever
// is registered at that moment. Like the scene and formation registries, this
// one is a named child of the host cube, so separately loaded modules share it,
// and a module's commands leave with the QObject that registered them. A name
// registered again replaces the older command: a reloaded module takes over its
// commands without restarting the desk. Modules of one registry layout share
// one object (registries.h); the commands registered in an object of
// another layout are not listed or run here.
//
// One console at a time watches every run, whoever starts it: the desk, the
// countdown, a declared command's steps or the DJ agent. It hears the line, the
// run's nesting, any output lines and the single outcome.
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

// Case-folded, without Croatian diacritics, so /pomoć and /pomoc match.
inline QString foldCommand(QString words)
{
    words = words.toCaseFolded();
    words.replace(QChar(0x0111), QLatin1Char('d'));   // đ has no decomposition
    words = words.normalized(QString::NormalizationForm_D);
    words.removeIf([](QChar c) { return c.category() == QChar::Mark_NonSpacing; });
    return words;
}

// The kind of a console output line. Missing names a resource the run needs
// and did not have (Spotify, speech, a playing song); the console shows it with
// ⊗, the AND of the matrix-based discrete-event control the LARICS lab wrote on.
enum class Output : quint8 { Info, Progress, Warning, Error, Missing };
using CommandPrint = std::function<void(Output kind, const QString& line)>;

struct CommandCall {
    QString word;        // the name or alias as typed, without the slash
    QString arguments;   // everything after the first whitespace, trimmed
    QString sender;      // the desk's name field, or who else started the run
    quint64 job = 0;     // the console's number for this run; 0 without a console
    int depth = 0;       // 0 for a run started from outside, one more per command run by a command
    CommandPrint print;  // writes the run's console output; empty without a console
    // Output may be written any number of times, before or after the reply.
    void say(const QString& line, Output kind = Output::Info) const { if (print) print(kind, line); }
};

// Reports once: whether the command did what it says, and a notice for the desk.
using CommandReply = std::function<void(bool ok, const QString& notice)>;

// Watches every run. started() numbers the run; parent is the number of the
// run that started it, or 0.
struct CommandConsole {
    std::function<quint64(const CommandCall& call, const QString& line, quint64 parent)> started;
    std::function<void(quint64 job, Output kind, const QString& line)> output;
    std::function<void(quint64 job, bool ok, const QString& notice)> finished;
};

// One argument text the Magic box offers for a command, and what it does.
// Without its own help, the box shows the command's.
struct Completion {
    QString text;
    QString help;
};

// A whole number in a range, such as a share in percent, as a command's
// argument. A range has no list of choices to offer, so the Magic box gets a
// step either way from the value now and the range's two ends, and the
// argument is the number itself or a step from the value now: "+", "-", "+7",
// "-7". The ranges start at 0 or above, so a leading minus is a step.
struct NumberRange {
    int smallest, largest, step;
    // The value an argument asks for; a step stops at the range's end. Empty
    // when the argument is not a number or a step, or the number lies outside
    // the range.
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
    // What each offer does, as the start of its help: "Veći roboti" gives
    // "Veći roboti: 30 %".
    struct Words { QString larger, smaller, largest, smallest; };
    // What the Magic box offers from the value now: a step up and a step down,
    // each with the value it gives, then the range's two ends. `shown` writes a
    // value as the command's `now` does. An offer that would leave the value as
    // it is, is left out.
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
    QString name;          // canonical name without the slash
    QStringList aliases;
    QString usage;         // shown after the name, such as "<tekst>"
    QString help;          // one line
    QString group;         // heading in the command list
    QStringList choices;   // completions for the first argument
    std::function<void(const CommandCall&, CommandReply)> run;
    // Discrete-event view for the Magic box: what the command would change from
    // the current state, and why it cannot happen in this state.
    std::function<QString()> now;       // current value, or the transition it causes ("svira → stoji")
    // The missing resource while the command cannot take effect with this
    // argument: one of its choices, what was typed after its name, or empty
    // for the command alone. A choice that does not need the resource, such
    // as /slika uključi while only showing a photograph is blocked, is empty.
    std::function<QString(const QString& argument)> blocked;
    QString blockedWith(const QString& argument = {}) const { return blocked ? blocked(argument) : QString(); }
    // The whole argument texts the Magic box offers for what was typed after
    // the name, each with what it does, such as "govor=" and then
    // "govor=uključeno" for /postavi; without it, the choices.
    std::function<QList<Completion>(const QString& arguments)> complete;
    // The range of a command whose argument is a number (/energija,
    // /veličina): the stage's status lists it with the value now, so the range
    // can be read without typing the command into the Magic box.
    std::optional<NumberRange> range;
    QList<Completion> completions(const QString& arguments) const
    {
        if (complete) return complete(arguments);
        QList<Completion> offers;
        for (const auto& choice : choices) offers.push_back({choice, {}});
        return offers;
    }
};

// A setting a module owns, which /postavi lists and sets by its key: its
// values, its value now, and the one function that sets it. Commands that
// change the same thing, such as /govor uključi, call that function too.
struct Setting {
    QString key;
    QStringList aliases;
    QStringList values;
    QString help;
    std::function<QString()> now;
    std::function<void(const QString& value, CommandReply)> set;
};
// The two values of a switch, and the words that mean them.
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
    // The commands registry is one object the party's modules share
    // (include/agent/shared_object.h).
    QTRA_SHARED_OBJECT("partyCommands");
public:
    // A declared command may run commands, which may run commands; a loop ends here.
    static constexpr int maxDepth = 6;
    // The host's registry made from this module's code, created when there is
    // none; `keeper` is the joining module's object that lives as long as its
    // join (qtra::join). The registry deletes itself when its last command owner
    // and its console owner have left. Only those two removals delete it, so a
    // module that has acquired it keeps it until its own first registration.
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
    // Every live setting, by key.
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
        // QPointer is already null while its object emits destroyed().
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
    // Every live command, grouped and sorted by name.
    std::vector<const Command*> list() const
    {
        std::vector<const Command*> result;
        for (const auto& entry : entries_) if (entry.owner) result.push_back(&entry.command);
        std::stable_sort(result.begin(), result.end(), [](const Command* a, const Command* b) {
            return a->group == b->group ? foldCommand(a->name) < foldCommand(b->name) : a->group < b->group;
        });
        return result;
    }
    // The names a command still answers to (another registration may have taken some).
    QStringList namesOf(const Command* command) const
    {
        for (const auto& entry : entries_) if (&entry.command == command) return entry.names;
        return {};
    }
    // A word a guest can type: the command it runs, and whether it is one of
    // the command's aliases rather than its name.
    struct Word { QString word; const Command* command; bool alias; };
    // Every word of every live command, in list() order: each command's name
    // and then its aliases, spelled as registered, once for each folded form,
    // and only the ones a newer registration has not taken. The command list
    // for "/", completion, /moduli and /pomoć all read this, so they list the
    // same words.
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
    // One console watches the runs; a newer one replaces it, and it leaves with
    // its owner.
    void setConsole(QObject* owner, CommandConsole console)
    {
        if (consoleWatch_) disconnect(consoleWatch_);
        consoleOwner_ = owner; console_ = std::move(console);
        consoleWatch_ = connect(owner, &QObject::destroyed, this, [this, owner] { clearConsole(owner); });
    }
    // QPointer is already null while its object emits destroyed().
    void clearConsole(QObject* owner)
    {
        if (consoleOwner_ && consoleOwner_ != owner) return;
        if (consoleWatch_) disconnect(consoleWatch_);
        consoleOwner_.clear(); console_ = {};
        deleteIfUnowned();
    }
    bool hasConsole() const { return consoleOwner_ && console_.started; }
    // Runs a command line. Unknown commands, commands without a handler and
    // runs nested too deeply report through the reply as well, so a caller
    // always hears back once; a second reply from a handler is ignored. A
    // command that runs another passes its own call as the parent.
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
        // Copy the handler: running it may replace this very command.
        const auto handler = command->run;
        handler(call, finish);
    }
private:
    explicit Commands(QObject* host) : QObject(host) {}
    // Run by removeOwner and clearConsole. Callers hold the registry in a
    // QPointer, which becomes null when this deletes it.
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
