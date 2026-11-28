// The index of shared objects (include/agent/shared_object.h) stays correct
// after a module's teardown cuts any of its connections. A join ends when its
// keeper is destroyed, and an entry ends when its object is destroyed, also
// after a wildcard disconnect() on the keeper or on the object cuts the
// connections to their destroyed() signal. A keeper that is a widget-like
// owner deletes its children before it emits destroyed(), and it ends its join
// as well. An entry deleted first also removes its guard from its object.
//
// This executable does not have a record step, so its joins are at an identity
// that was never written ("unrecorded:"). The join warns about that, and the
// index treats such joins like any other.
#include "agent/shared_object.h"

#include <QCoreApplication>
#include <QObject>

#include <cstdio>

namespace {

class Thing final : public QObject {
    QTRA_SHARED_OBJECT("selftestThing");
public:
    explicit Thing(QObject* host) : QObject(host) {}
    static Thing* acquire(QObject* host, QObject* keeper)
    {
        return qtra::join<Thing>(host, keeper, [host](const QList<QObject*>&) { return new Thing(host); });
    }
};

// An owner that deletes its children in its own destructor, before ~QObject
// emits destroyed(), as ~QWidget does.
class ChildrenFirst final : public QObject {
public:
    ~ChildrenFirst() override
    {
        const QObjectList children = this->children();
        qDeleteAll(children);
    }
};

int failures = 0;

void expect(bool condition, const char* what)
{
    std::printf("%s: %s\n", condition ? "ok" : "FAILED", what);
    if (!condition) ++failures;
}

int joinsOf(const QString& object)
{
    int count = 0;
    for (const qtra::Join& join : qtra::joins()) count += join.object == object;
    return count;
}

int entries()
{
    QObject* index = qtra::sharedIndex(false);
    return index ? int(index->children().size()) : 0;
}

int guards(QObject* owner)
{
    return int(owner->findChildren<QObject*>(QString::fromLatin1(qtra::detail::joinGuardName),
                                             Qt::FindDirectChildrenOnly).size());
}

} // namespace

int main(int argc, char** argv)
{
    QCoreApplication application(argc, argv);
    const QString name = QStringLiteral("selftestThing");
    auto* host = new QObject;

    auto* first = new QObject;
    auto* second = new QObject;
    Thing* thing = Thing::acquire(host, first);
    expect(Thing::acquire(host, second) == thing, "a second join finds the same object");
    expect(joinsOf(name) == 2 && entries() == 1, "the index holds one entry with two joins");
    expect(!qtra::joins().isEmpty() && qtra::joins().first().path == qtra::joiningModulePath<Thing>(),
           "a join records the joining file");

    first->disconnect();
    delete first;
    expect(joinsOf(name) == 1, "a keeper's wildcard disconnect() before its destruction still ends its join");

    auto* widgetLike = new ChildrenFirst;
    Thing::acquire(host, widgetLike);
    expect(joinsOf(name) == 2, "an owner that deletes its children first joins");
    delete widgetLike;
    expect(joinsOf(name) == 1, "an owner that deletes its children before destroyed() ends its join once");

    thing->disconnect();
    delete thing;
    expect(entries() == 0 && joinsOf(name) == 0,
           "an object's wildcard disconnect() before its destruction still ends its entry and its joins");
    expect(guards(second) == 0, "the guard a deleted join left on its keeper goes with the join");

    auto* third = new QObject;
    Thing* again = Thing::acquire(host, third);
    expect(again != nullptr && entries() == 1 && joinsOf(name) == 1, "a later join makes the object and its entry again");
    delete third;
    expect(joinsOf(name) == 0 && entries() == 1, "a keeper destroyed normally ends its join and leaves the entry");
    delete host;
    expect(entries() == 0, "the object's destruction with its host ends the entry");
    delete second;

    std::printf("%s\n", failures ? "shared object selftest FAILED" : "shared object selftest passed");
    return failures ? 1 : 0;
}
