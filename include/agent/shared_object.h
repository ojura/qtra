#pragma once

// This header lets several modules of one application share an object, and it
// gives each module's compiled copy of the object's class an identity.
//
// One module creates such an object, typically a registry, as a named child of
// an object kept by the host, and the other modules find it by that name.
// Every module compiles the object's class from the header that defines it, so
// the object has the layout and the inline code of the module that created
// it, and a module may use only an object created from the same code as its
// own.
//
// A shared class declares itself with QTRA_SHARED_OBJECT in its own body.
// Member functions see the whole class body, so the macro may appear anywhere
// in it:
//     class Registry final : public QObject {
//         QTRA_SHARED_OBJECT("exampleRegistry");
//         ...
// A module obtains the object through qtra::join<Class>(host, keeper, create);
// for a class without the macro, join fails to compile with a static_assert
// that says so. `keeper` is an object of the joining module that lives exactly
// as long as the module's join, such as the module's main object. Only the
// caller has such an object, and ending the join anywhere else would build the
// lifetime of every joining module into the shared classes themselves.
//
// Where join is compiled into a module, the compiler emits a join record into
// the module: a data object, qtra::detail::JoinRecordOf<Class>::record, that
// holds the object's name, the path of the defining header and a placeholder
// for the identity. After the link, the step that writes the module's
// interface record (tools/module_interface.py, write_record) finds each join
// record by its symbol and computes the identity; the step works the same way
// for a CMake build and for the build oracle. The identity is a digest of the
// defining header and of the project headers included by it, as this
// module's compilation saw them after its preprocessor applied every define
// that reaches them, together with the options that decide type layout. The
// step writes the identity into the placeholder and lists the object with its
// identity under "shares" in the interface record. The record is constinit,
// so all of its bytes, the magic and the placeholder included, are in the
// file, and the written identity is not overwritten when the module is
// loaded. A module that includes the header but does not call join does not
// contain a join record, and a module that calls join always contains one,
// because join reads the record. A test build that needs a second identity
// from the same code, to run two builds of a shared class side by side, puts
// -DQTRA_SHARED_IDENTITY_VARIANT=<name> on its compile command. The record
// step adds that name to every identity it computes for that build, so the
// identity in the module and the identity in its interface record stay equal.
//
// At run time, join reads the module's identity from the module's own record.
// A module whose record was never written does not share the object: its
// placeholder is not an identity, so the module gets an object of its own,
// and a warning says why. join then finds the host's child with that name and
// identity, or has `create` make one. `create` receives the children with that
// name and another identity, so a class that can take one of them over can do
// so. Finally join records the join in the core's index of shared objects, the
// application object's child "qtraSharedObjects". The index holds one entry
// per shared object,
//     qtraShared <identity> <object name>
// and the entry is deleted when the object is destroyed. Under each entry it
// holds one child per join,
//     qtraJoiner <path of the joining module's file>
// and that child is deleted when its keeper is destroyed, whatever the
// teardown of the keeper or of the object disconnects (detail::endWith).
// Readers start from the index, so a reading visits only the shared objects
// and their joins. The host's module.list reports each module's shares and
// whether an object is split (one name, two identities, each with joiners).
// agentctl reads the index with object.tree to plan a change that replaces
// every joiner of an object in the same step, and rebuilds the joiners whose
// source did not change from the sources recorded in their interface records.
// A keeper that outlives its module's release leaves its join behind, and
// agentctl and the host report such a join as a fault of that module. A
// change to a shared class takes one joint reload, planned and run by the
// tools, so a shared class can be changed as freely as any other code.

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

// A class that has QTRA_SHARED_OBJECT in its body.
template <typename Class>
concept SharedClass = requires {
    { Class::qtraSharedName } -> std::convertible_to<const char*>;
    { Class::qtraSharedHeader } -> std::convertible_to<const char*>;
};

// The name of the property that holds the identity of a shared class's object.
inline constexpr const char* sharedIdentityProperty = "qtraSharedIdentity";
// The object name of the index of shared objects and joins (a child of the
// application object), and the prefixes of the object names of its entries
// and of their joins.
inline constexpr const char* sharedIndexName = "qtraSharedObjects";
inline constexpr const char* sharedEntryPrefix = "qtraShared ";
inline constexpr const char* joinerPrefix = "qtraJoiner ";

// One join, as recorded in the index.
struct Join {
    QString object;
    QString identity;
    QString path;
};

// Returns the index, created on first use as a plain QObject, so that its code
// is Qt's and not that of the module that created it. Returns null when
// QCoreApplication::instance() is null.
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

// Every join held by the index.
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
        // The identity does not contain a space. The object's name may contain
        // any text, so it comes last.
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

// The join record, as read by the record writer: "qtrajoin", the record's
// size in bytes, the lengths of the name and the header, the identity (16 hex
// digits, unwrittenIdentity until the writer runs), then the name and the
// header, each ending in a NUL. The lengths are those of this class's own
// strings, so each text field has exactly the size of its string.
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
    // constinit, so the record is in the file as make() builds it. It is
    // writable and read through volatile, so the compiler does not fold the
    // placeholder's initial value into the code that reads the identity: the
    // record writer changes the identity in the file after the link. Its
    // visibility is hidden, so each module reads its own record and not
    // another module's, whatever the module exports.
    [[gnu::visibility("hidden")]] static inline constinit Record record = make();
};

} // namespace detail

namespace detail {

// The object name of the guard created by endWith.
inline constexpr const char* joinGuardName = "qtraJoinGuard";

// Deletes `ended`, an entry or a join of the index, at the moment when
// `owner` (the entry's shared object or the join's keeper) is destroyed, and
// not at the next pass of the event loop, so a reader does not see an entry
// or a join whose object is gone. Either of two events deletes `ended`,
// whichever comes first, and the other event's connection is removed together
// with `ended`: owner's destroyed() signal, and the destruction of a guard, a
// plain child QObject of owner that is deleted with owner's other children. A
// disconnect() on owner, such as a wildcard disconnect in a destructor, cuts
// the connection to owner's destroyed() signal and leaves the guard, so the
// index stays correct whatever the module's teardown disconnects. The guard is
// created only in owner's thread, where a child of owner may be created, and
// it is deleted together with `ended` when `ended` is deleted first, as a join
// is deleted with its entry. Each side deletes the other through a QPointer,
// and a QPointer is null while its object is being destroyed, so neither
// object is deleted twice, whichever destruction comes first. The connections
// run this module's code, and that code stays mapped because the host does not
// unload a module that it adopted.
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

// The path of this module's file, as reported by the host's module.list.
template <typename Class>
QString joiningModulePath()
{
    Dl_info info{};
    if (dladdr(static_cast<const void*>(&detail::JoinRecordOf<Class>::record), &info) == 0 || !info.dli_fname)
        return QString();
    return QString::fromLocal8Bit(info.dli_fname);
}

// The prefix of the identity given to a module whose join record does not
// hold an identity. Status reports such a join as a module built without the
// record step, and not as a split between two builds.
inline constexpr const char* unrecordedPrefix = "unrecorded:";

// Returns this module's identity for `Class`, read from its join record. A
// record not reached by the record writer still holds the placeholder, and the
// placeholder is not an identity. The module then gets an identity that
// differs from every other module's (the address of its own record), so it
// does not share the object with another module, and a warning gives the
// module's path and says that the build skipped the record step.
template <typename Class>
QString joinIdentity()
{
    const volatile char* digits = detail::JoinRecordOf<Class>::record.identity;
    char copy[detail::identityLength];
    for (std::size_t i = 0; i < detail::identityLength; ++i) copy[i] = digits[i];
    if (copy[0] == detail::unwrittenIdentity) {
        qWarning("%s joins %s, but its join record does not hold an identity: it was built without the step that "
                 "writes the interface record (tools/module_interface.py write_record), so it does not share the object with another module",
                 qPrintable(joiningModulePath<Class>()), Class::qtraSharedName);
        return QString::fromLatin1(unrecordedPrefix)
               + QString::number(quintptr(&detail::JoinRecordOf<Class>::record), 16);
    }
    return QString::fromLatin1(copy, int(detail::identityLength));
}

// Returns the child of `host` that has `Class`'s object name and was created
// from this module's code, and has `create` create it when `host` does not
// have one. `create` receives the children with that name that were created
// from other code: a class that can take one of them over adopts it, and any
// other class leaves them alone, so the modules built from that other code
// keep using them. The join is recorded in the index for as long as `keeper`
// lives.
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

// Returns the child of `host` with `Class`'s object name and this module's
// identity, without joining. It is for code that reads the object but does not
// keep it.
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

// Goes in a shared class's body, with the object name of the class's object.
// The path of the defining header is __FILE__, as this compilation found the
// header.
#define QTRA_SHARED_OBJECT(objectName)                                           \
public:                                                                          \
    static constexpr const char* qtraSharedName = objectName;                    \
    static constexpr const char* qtraSharedHeader = __FILE__
