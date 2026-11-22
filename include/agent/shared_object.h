#pragma once

// Objects that several modules of one application share, and the identity of
// the code each module compiled them from.
//
// One module creates such an object, typically a registry, as a named child of
// an object the host keeps, and the others find it by name. Every module
// compiles the object's class in from the header that defines it, so the
// object has the layout and the inline code of the module that made it, and a
// module may use only an object made from the same code as its own.
//
// The class states it in its own body, which every member function sees whole,
// so no order of declarations can be wrong:
//     class Registry final : public QObject {
//         QTRA_SHARED_OBJECT("exampleRegistry");
//         ...
// and its acquire goes through qtra::join<Class>(host, keeper, create); a class
// without the statement fails in join with a static_assert saying so.
// `keeper` is an object of the joining module that lives exactly as long as its
// join, such as the module's main object: only the caller holds one, and ending
// the join anywhere else would put each joiner's lifetime into the shared
// classes themselves.
// Where join is compiled into a module, the compiler emits a join record into
// the module: a data object, qtra::detail::JoinRecordOf<Class>::record, which
// holds the object's name, the defining header's path and a placeholder for the
// identity. The step that writes the module's interface record, after the link
// and the same for a CMake build and the build oracle
// (tools/module_interface.py, write_record), finds each record by its symbol,
// computes the identity, the digest of what this module's compilation saw of
// the defining header and of the project headers it includes, after its
// preprocessor applied every define that reaches them, together with the
// options that decide type layout, writes it into the placeholder and lists the
// object with its identity under "shares" in the interface record. The record
// is constinit, so its bytes, magic and placeholder included, are in the file
// and nothing overwrites a written identity at load time. A module that
// includes the header without joining compiles no join and records none, and
// no module can join without the record. A test build that needs a second
// identity from the same code, to run two builds of a shared class side by
// side, puts -DQTRA_SHARED_IDENTITY_VARIANT=<name> on its compile command; the
// record step adds the name to every identity it computes for that build, so
// the identity in the module and the one in its interface record stay one.
//
// At run time join reads the module's identity from its own record (a module
// whose record was never written shares nothing: its placeholder is not an
// identity, so it gets an object of its own, and a warning says why), finds the
// host's child of that name and identity, or has `create` make one (and hands
// it the children of that name and another identity, for a class that can take
// one over), and records the join in one index the core owns: the application
// object's child "qtraSharedObjects", which holds an entry per shared object,
//     qtraShared <identity> <object name>
// deleted as that object is destroyed, and under each entry a child per join,
//     qtraJoiner <path of the joining module's file>
// deleted as its keeper is destroyed, whatever the keeper's or the object's own
// teardown disconnects (detail::endWith). Readers start from the index, so the
// cost is the number of shared objects and joins: the host's module.list
// reports each module's shares and whether an object is split (one name, two
// identities, each with joiners), and agentctl reads the index with
// object.tree to plan a change in which every joiner of an object changes in
// the same step, rebuilding the ones that stay from their interface record's
// sources. A keeper that outlives its module's release leaves its join behind;
// agentctl and the host report such a join as a fault of that module. A change to a shared class costs one joint reload,
// which the tools plan and run, and never a design that avoids the change.

#include <QCoreApplication>
#include <QList>
#include <QStringList>
#include <QThread>
#include <QtGlobal>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QVariant>

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <dlfcn.h>
#include <utility>

namespace qtra {

// A class that states QTRA_SHARED_OBJECT in its body.
template <typename Class>
concept SharedClass = requires {
    { Class::qtraSharedName } -> std::convertible_to<const char*>;
    { Class::qtraSharedHeader } -> std::convertible_to<const char*>;
};

// The property an object of a shared class carries its identity in.
inline constexpr const char* sharedIdentityProperty = "qtraSharedIdentity";
// The index of shared objects and joins, a child of the application object,
// and the name prefixes of its entries and of their joins.
inline constexpr const char* sharedIndexName = "qtraSharedObjects";
inline constexpr const char* sharedEntryPrefix = "qtraShared ";
inline constexpr const char* joinerPrefix = "qtraJoiner ";

// One join, as the index records it.
struct Join {
    QString object;
    QString identity;
    QString path;
};

// The index, created on first use as a plain QObject, so it holds no code of
// the module that made it. Null without an application object.
inline QObject* sharedIndex(bool create)
{
    QObject* application = QCoreApplication::instance();
    if (application == nullptr) return nullptr;
    const QString name = QString::fromLatin1(sharedIndexName);
    if (auto* found = application->findChild<QObject*>(name, Qt::FindDirectChildrenOnly)) return found;
    if (!create) return nullptr;
    auto* index = new QObject(application);
    index->setObjectName(name);
    return index;
}

// Every join the index holds.
inline QList<Join> joins()
{
    QList<Join> found;
    QObject* index = sharedIndex(false);
    if (index == nullptr) return found;
    const QString entryPrefix = QString::fromLatin1(sharedEntryPrefix);
    const QString prefix = QString::fromLatin1(joinerPrefix);
    for (QObject* entry : index->children()) {
        const QString name = entry->objectName();
        if (!name.startsWith(entryPrefix)) continue;
        // The identity has no space; the object's name, the free text, is last.
        const QString fields = name.mid(entryPrefix.size());
        const qsizetype space = fields.indexOf(QLatin1Char(' '));
        if (space <= 0) continue;
        for (QObject* joiner : entry->children())
            if (joiner->objectName().startsWith(prefix))
                found.append(Join{fields.mid(space + 1), fields.left(space), joiner->objectName().mid(prefix.size())});
    }
    return found;
}

namespace detail {

constexpr std::size_t length(const char* text)
{
    std::size_t count = 0;
    while (text[count]) ++count;
    return count;
}

inline constexpr std::size_t identityLength = 16;
inline constexpr char unwrittenIdentity = '?';

// The join record, as the record writer reads it: "qtrajoin", the record's
// size in bytes, the lengths of the name and the header, the identity (16 hex
// digits, unwrittenIdentity until the writer runs), then the name and the
// header, each ending in a NUL. The lengths are those of this class's own
// strings, so the record has no fixed-size text field.
template <std::size_t NameLength, std::size_t HeaderLength>
struct JoinRecord {
    char magic[8];
    std::uint32_t size;
    std::uint32_t nameLength;
    std::uint32_t headerLength;
    char identity[identityLength];
    char name[NameLength + 1];
    char header[HeaderLength + 1];
};

template <typename Class>
struct JoinRecordOf {
    static constexpr const char* name = Class::qtraSharedName;
    static constexpr const char* header = Class::qtraSharedHeader;
    using Record = JoinRecord<length(name), length(header)>;
    static constexpr Record make()
    {
        Record made{};
        const char magic[] = "qtrajoin";
        for (std::size_t i = 0; i < 8; ++i) made.magic[i] = magic[i];
        made.size = sizeof(Record);
        made.nameLength = length(name);
        made.headerLength = length(header);
        for (char& digit : made.identity) digit = unwrittenIdentity;
        for (std::size_t i = 0; i < length(name); ++i) made.name[i] = name[i];
        for (std::size_t i = 0; i < length(header); ++i) made.header[i] = header[i];
        return made;
    }
    // constinit, so the record is in the file as made here; writable and read
    // through volatile, so the compiler cannot fold the placeholder's initial
    // value into the code that reads the identity, which the record writer
    // changes in the file after the link. Hidden, so each module reads its own
    // record and never another module's, whatever the module exports.
    [[gnu::visibility("hidden")]] static inline constinit Record record = make();
};

} // namespace detail

namespace detail {

// The name of the guard endWith gives an object.
inline constexpr const char* joinGuardName = "qtraJoinGuard";

// Deletes `ended`, an entry or a join of the index, the moment `owner`, its
// shared object or its keeper, is destroyed, not at the next pass of the event
// loop, so a reader never sees one whose object is gone. Two things end it,
// and the first to run wins, since the other's connection goes with `ended`:
// owner's destroyed() signal, and the destruction of a guard, a plain child
// QObject of owner, which owner's destruction deletes with its other children.
// A disconnect() on owner, such as a wildcard one in a destructor, cuts the
// connection to its destroyed() signal and leaves the guard, so the index
// stays right whatever the module's teardown disconnects. The guard is made
// only in owner's thread, where a child may be created, and goes with `ended`
// when that is deleted first, as a join is with its entry. Each side deletes
// the other through a QPointer, which is null while its object is being
// destroyed, so neither is deleted twice whichever destruction comes first.
// The connections run this module's code, which stays mapped: the host never
// unloads a module it adopted.
inline void endWith(QObject* owner, QObject* ended)
{
    QObject::connect(owner, &QObject::destroyed, ended, [ended] { delete ended; });
    if (owner->thread() != QThread::currentThread()) return;
    auto* guard = new QObject(owner);
    guard->setObjectName(QString::fromLatin1(joinGuardName));
    QObject::connect(guard, &QObject::destroyed, ended, [ended = QPointer<QObject>(ended)] { delete ended.data(); });
    QObject::connect(ended, &QObject::destroyed, guard, [guard = QPointer<QObject>(guard)] { delete guard.data(); });
}

} // namespace detail

// The file this module was loaded from, as the host's module.list names it.
template <typename Class>
QString joiningModulePath()
{
    Dl_info info{};
    if (dladdr(static_cast<const void*>(&detail::JoinRecordOf<Class>::record), &info) == 0 || !info.dli_fname)
        return QString();
    return QString::fromLocal8Bit(info.dli_fname);
}

// The prefix of the identity a module gets when its join record holds no
// identity; status reports such a join as a module built without the record
// step, not as a split between two builds.
inline constexpr const char* unrecordedPrefix = "unrecorded:";

// This module's identity for `Class`, read from its join record. A record the
// record writer never reached holds the placeholder, which is not an identity:
// the module then gets an identity no other module has (the address of its own
// record), so it shares nothing, and a warning names the module and says the
// build skipped the record step.
template <typename Class>
QString joinIdentity()
{
    const volatile char* digits = detail::JoinRecordOf<Class>::record.identity;
    char copy[detail::identityLength];
    for (std::size_t i = 0; i < detail::identityLength; ++i) copy[i] = digits[i];
    if (copy[0] == detail::unwrittenIdentity) {
        qWarning("%s joins %s, but its join record holds no identity: it was built without the step that "
                 "writes the interface record (tools/module_interface.py write_record), so it shares nothing",
                 qPrintable(joiningModulePath<Class>()), Class::qtraSharedName);
        return QString::fromLatin1(unrecordedPrefix)
               + QString::number(quintptr(&detail::JoinRecordOf<Class>::record), 16);
    }
    return QString::fromLatin1(copy, int(detail::identityLength));
}

// The child of `host` named for `Class` that was made from this module's code,
// made by `create` when there is none; `create` receives the children of that
// name made from other code, which a class that can take one over adopts and
// any other leaves alone, so the modules built from that code keep using it.
// The join is recorded on the object for as long as `keeper` lives.
template <typename Class, typename Create>
Class* join(QObject* host, QObject* keeper, Create&& create)
{
    static_assert(SharedClass<Class>, "a class reached through qtra::join states QTRA_SHARED_OBJECT(\"name\") "
                                      "in its body");
    const QString name = QString::fromLatin1(Class::qtraSharedName);
    const QString identity = joinIdentity<Class>();
    Class* mine = nullptr;
    QList<QObject*> others;
    for (QObject* child : host->children()) {
        if (child->objectName() != name) continue;
        if (child->property(sharedIdentityProperty).toString() == identity)
            mine = static_cast<Class*>(child);
        else
            others.append(child);
    }
    QObject* index = sharedIndex(true);
    const QString entryName = QString::fromLatin1(sharedEntryPrefix) + identity + QLatin1Char(' ') + name;
    QObject* entry = index ? index->findChild<QObject*>(entryName, Qt::FindDirectChildrenOnly) : nullptr;
    if (mine == nullptr) {
        mine = std::forward<Create>(create)(others);
        mine->setObjectName(name);
        mine->setProperty(sharedIdentityProperty, identity);
    }
    if (index != nullptr && entry == nullptr) {
        entry = new QObject(index);
        entry->setObjectName(entryName);
        detail::endWith(mine, entry);
    }
    if (entry != nullptr && keeper != nullptr) {
        auto* joiner = new QObject(entry);
        joiner->setObjectName(QString::fromLatin1(joinerPrefix) + joiningModulePath<Class>());
        detail::endWith(keeper, joiner);
    }
    return mine;
}

// The objects of `Class`'s name and this module's identity under `host`, without
// joining: for code that reads an object it does not keep.
template <typename Class>
Class* findShared(QObject* host)
{
    static_assert(SharedClass<Class>, "a shared class states QTRA_SHARED_OBJECT(\"name\") in its body");
    const QString name = QString::fromLatin1(Class::qtraSharedName);
    const QString identity = joinIdentity<Class>();
    for (QObject* child : host->children())
        if (child->objectName() == name && child->property(sharedIdentityProperty).toString() == identity)
            return static_cast<Class*>(child);
    return nullptr;
}

} // namespace qtra

// In a shared class's body: its object's name. The defining header's path is
// __FILE__ as this compilation found it.
#define QTRA_SHARED_OBJECT(objectName)                                           \
public:                                                                          \
    static constexpr const char* qtraSharedName = objectName;                    \
    static constexpr const char* qtraSharedHeader = __FILE__
