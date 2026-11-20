#pragma once

// Slash commands for the DJ desk's Magic box. Any loaded module registers the
// commands it can carry out; the desk lists, completes and dispatches whatever
// is registered at that moment. Like the scene and formation registries, this
// one is a named child of the host cube, so separately loaded modules share it,
// and a module's commands leave with the QObject that registered them. A name
// registered again replaces the older command: a reloaded module takes over its
// commands without restarting the desk.
#include <QHash>
#include <QObject>
#include <QPointer>
#include <QRegularExpression>
#include <QStringList>

#include <algorithm>
#include <functional>
#include <vector>

namespace party_scene {

// Case-folded, without Croatian diacritics, so /pomoć and /pomoc match.
inline QString foldCommand(QString words)
{
    words = words.toCaseFolded();
    words.replace(QChar(0x0111), QLatin1Char('d'));   // đ has no decomposition
    words = words.normalized(QString::NormalizationForm_D);
    words.removeIf([](QChar c) { return c.category() == QChar::Mark_NonSpacing; });
    return words;
}

struct CommandCall {
    QString word;        // the name or alias as typed, without the slash
    QString arguments;   // everything after the first whitespace, trimmed
    QString sender;      // the desk's name field
};

// Reports once: whether the command did what it says, and a notice for the desk.
using CommandReply = std::function<void(bool ok, const QString& notice)>;

struct Command {
    QString name;          // canonical name without the slash
    QStringList aliases;
    QString usage;         // shown after the name, such as "<tekst>"
    QString help;          // one line
    QString group;         // heading in the command list
    QStringList choices;   // completions for the first argument
    std::function<void(const CommandCall&, CommandReply)> run;
};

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
public:
    // Modules built against a different layout refuse the shared object.
    static constexpr int abi = 1;
    static Commands* acquire(QObject* host)
    {
        if (auto* existing = host->findChild<QObject*>(QStringLiteral("partyCommands"), Qt::FindDirectChildrenOnly))
            return existing->property("partyCommandsAbi").toInt() == abi ? static_cast<Commands*>(existing) : nullptr;
        return new Commands(host);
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
    void removeOwner(QObject* owner)
    {
        // QPointer is already null while its object emits destroyed().
        entries_.erase(std::remove_if(entries_.begin(), entries_.end(), [owner](const Entry& e) {
            return !e.owner || e.owner == owner; }), entries_.end());
        if (watched_.contains(owner)) disconnect(watched_.take(owner));
        ++revision_;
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
    QString ownerOf(const Command* command) const
    {
        for (const auto& entry : entries_)
            if (&entry.command == command && entry.owner) return entry.owner->objectName();
        return {};
    }
    quint64 revision() const { return revision_; }
    // Runs a command line. Unknown commands and commands without a handler
    // report through the reply as well, so a caller always hears back once.
    void run(const QString& text, const QString& sender, const CommandReply& reply) const
    {
        CommandCall call; call.sender = sender;
        if (!parseCommand(text, call)) { reply(false, QStringLiteral("Naredba počinje kosom crtom, na primjer /pomoć.")); return; }
        const Command* command = find(call.word);
        if (!command || !command->run) {
            reply(false, QStringLiteral("Nepoznata naredba /%1. Upiši / za popis.").arg(call.word)); return;
        }
        // Copy the handler: running it may replace this very command.
        const auto handler = command->run;
        handler(call, reply);
    }
private:
    explicit Commands(QObject* host) : QObject(host)
    {
        setObjectName(QStringLiteral("partyCommands")); setProperty("partyCommandsAbi", abi);
    }
    struct Entry { QPointer<QObject> owner; Command command; QStringList names; };
    std::vector<Entry> entries_;
    QHash<QObject*, QMetaObject::Connection> watched_;
    quint64 revision_ = 0;
};

} // namespace party_scene
