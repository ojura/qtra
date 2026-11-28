// This module redirects a set of a running host's functions to code rebuilt
// for that host: either a change put into a function inlined by the compiler
// (tools/inline_patch.py), or a translation unit brought to the tree's version
// in a host built before that version (tools/deliver_units.py).
//
// For a change, every function of the set that holds a copy of the target is
// compiled again from the host's own translation unit, with the change in the
// target's body, and linked into this module. For a delivery, the functions
// that differ between the host's version of the unit and the tree's version
// are compiled from the tree and linked into this module, with adapters for
// functions of the host's version that were removed in the tree.
// This file is the code shared by every such module. A generated table, given
// to the compiler with -include, lists the contents of each module:
//
//   QTRA_INLINE_TARGET          the function that contains the change
//   QTRA_INLINE_MODULE_BASE     the load address chosen when the module was
//                               linked, near the host's executable, so that
//                               the rebuilt code reaches the host's own
//                               functions and data at the addresses written
//                               into it by the linker
//   QTRA_INLINE_MEMBERS(X)      X(name, host address, entry, replacement): every
//                               member; entry members are redirected at their
//                               entry, the others are reached only through them
//   QTRA_INLINE_PROBES(X)       X(kind, message): the probes of the change
//                               (printf, counter, timer); empty for a delivery
//   QTRA_INLINE_RANGE_COUNT     the number of code ranges in the rebuilt
//                               functions
//
// and for a delivery, these optional entries:
//
//   QTRA_DELIVERY_WORDS(X)      X(caller, member, dynamic symbol or "",
//                               replacement, object base, word offset,
//                               function address): data words that hold the
//                               address of a member when the patch service
//                               refuses to redirect the member's entry. They
//                               are bound after the set through
//                               patch_bind_slot (src/agent/got_site.h). When
//                               binding a word fails, the module asks the host
//                               to release everything it bound.
//   QTRA_DELIVERY_RETIRED(X)    X(name, host address, size, initial hex): host
//                               objects that were removed in the tree. An
//                               initial hex of nullptr means zero-filled. For
//                               stored bytes, bind checks that the planned
//                               bytes, the bytes in the backing file and the
//                               live bytes are equal.
//   QTRA_DELIVERY_OWN(X)        X(name, symbol, size, blocksRelease): this
//                               module's own objects. Their bytes are recorded
//                               when the module is loaded. Release is refused
//                               while an object marked blocksRelease differs
//                               from its recorded bytes, because the host's own
//                               code does not read the object's state. An
//                               object used only by functions that exist only
//                               in the tree (a cache of something read from the
//                               process) does not block release
//                               (tools/deliver_units.py, own_blocks_release).
//   QTRA_DELIVERY_PRECONDITION  an extern "C" const char* (void) function from
//                               the delivery's inputs. It returns null when the
//                               host is in the delivery's starting state, and
//                               otherwise the reason it is not.
//   QTRA_DELIVERY_AT_BIND       an extern "C" const char* (const RuntimeAgentHost*)
//                               function from the delivery's inputs, run once
//                               after the set and its words are bound. It
//                               repeats, for the tree's version, the work of a
//                               function that ran only when the host started
//                               (such as registering a command or rebuilding
//                               a table).
//                               It returns null when done, and otherwise the
//                               reason; the set and its words are then unbound
//                               again, and the function itself undoes its
//                               partial work.
//   QTRA_DELIVERY_IDENTITY      a JSON text that identifies each member in the
//                               base and in the tree, for status
//
// Requests are {"action": "bind" | "unbind" | "status"}. bind is refused
// unless the module is loaded at QTRA_INLINE_MODULE_BASE and the host's entries
// are at the addresses in the table, because the rebuilt code reaches the host
// through addresses fixed at link time; bind binds the entry members as one set
// through patch_bind_set. The module's release unbinds the set.
//
// The module follows the module conventions (include/agent/module_handover.h).
// Its descriptor declares the gui executor, because it binds through the
// host's patch service on the agent's thread. The generation whose set is
// bound writes the installed entry "inline patch: <target>/installed", and
// unbind and release drop it. The module does not hand state to its next
// generation: the change is compiled into each generation, and the set is
// bound by a request, and not by configuration passed on to a successor.

#include "agent/address_text.h"
#include "agent/address_word_selector.h"
#include "agent/agent_abi.h"
#include "agent/elf_object.h"
#include "agent/module_handover.h"
#include "agent/page_protection.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStringList>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include <sys/mman.h>
#include <unistd.h>

extern "C" {
// The ELF header of this module. The linker puts it at the start of the
// module's image, so its address is the module's load address.
extern char __ehdr_start[] __attribute__((visibility("hidden")));

// One entry per run of rebuilt code: where it starts and ends, and the name of
// the host function compiled into the run. The rebuilt translation units put
// the entries in this section, and the linker defines __start_qtra_ranges and
// __stop_qtra_ranges at its bounds.
struct QtraRange {
    const char* start;
    const char* end;
    const char* name;
};
extern const QtraRange __start_qtra_ranges[] __attribute__((visibility("hidden")));
extern const QtraRange __stop_qtra_ranges[] __attribute__((visibility("hidden")));
}

#define QTRA_DECLARE_MEMBER(name, host, entry, symbol) \
    extern "C" char symbol[] __attribute__((visibility("hidden")));
QTRA_INLINE_MEMBERS(QTRA_DECLARE_MEMBER)
#undef QTRA_DECLARE_MEMBER

namespace {

struct Member {
    const char* name;
    std::uintptr_t host;
    bool entry;
    void* replacement;
};

#define QTRA_MEMBER(name, host, entry, symbol) Member{name, host, entry, symbol},
const Member members[] = {QTRA_INLINE_MEMBERS(QTRA_MEMBER)};
#undef QTRA_MEMBER
constexpr std::size_t memberCount = sizeof members / sizeof members[0];

struct Probe {
    const char* kind;
    const char* message;
};

#ifndef QTRA_INLINE_PROBES
#define QTRA_INLINE_PROBES(X)
#endif
#define QTRA_PROBE(kind, message) Probe{kind, message},
// The last element ends the table, so the table has an element even for a
// delivery without probes.
const Probe probes[] = {QTRA_INLINE_PROBES(QTRA_PROBE) Probe{nullptr, nullptr}};
#undef QTRA_PROBE
constexpr std::size_t probeCount = sizeof probes / sizeof probes[0] - 1;

// The probes' counts, kept per probe and per run of rebuilt code that reached
// the probe; the last slot counts calls from outside every run.
constexpr std::size_t slotCount = QTRA_INLINE_RANGE_COUNT + 1;
std::atomic<unsigned long long> hits[probeCount + 1][slotCount];
std::atomic<unsigned long long> totalNs[probeCount + 1];
std::atomic<unsigned long long> maxNs[probeCount + 1];

// The delivery's tables (above), each ended by an empty element.
#ifndef QTRA_DELIVERY_WORDS
#define QTRA_DELIVERY_WORDS(X)
#endif
#ifndef QTRA_DELIVERY_RETIRED
#define QTRA_DELIVERY_RETIRED(X)
#endif
#ifndef QTRA_DELIVERY_OWN
#define QTRA_DELIVERY_OWN(X)
#endif
#ifndef QTRA_DELIVERY_IDENTITY
#define QTRA_DELIVERY_IDENTITY "{}"
#endif

#define QTRA_DECLARE_WORD(caller, member, dynamic, symbol, base, offset, function) \
    extern "C" char symbol[] __attribute__((visibility("hidden")));
QTRA_DELIVERY_WORDS(QTRA_DECLARE_WORD)
#undef QTRA_DECLARE_WORD
#define QTRA_DECLARE_OWN(name, symbol, size, blocks) \
    extern "C" char symbol[] __attribute__((visibility("hidden")));
QTRA_DELIVERY_OWN(QTRA_DECLARE_OWN)
#undef QTRA_DECLARE_OWN
#ifdef QTRA_DELIVERY_AT_BIND
extern "C" const char* QTRA_DELIVERY_AT_BIND(const RuntimeAgentHost* host) __attribute__((visibility("hidden")));
#endif
bool atBindRan = false;
#ifdef QTRA_DELIVERY_PRECONDITION
extern "C" const char* QTRA_DELIVERY_PRECONDITION() __attribute__((visibility("hidden")));
#endif

struct Word {
    const char* caller;
    const char* member;
    const char* dynamic;
    void* replacement;
    std::uintptr_t base;
    std::uintptr_t offset;
    std::uintptr_t function;

    std::uintptr_t address() const { return base + offset; }
    std::string selector() const { return runtime_agent::addressWordSelector(function, offset, dynamic); }
};
#define QTRA_WORD(caller, member, dynamic, symbol, base, offset, function) \
    Word{caller, member, dynamic, symbol, base, offset, function},
const Word words[] = {QTRA_DELIVERY_WORDS(QTRA_WORD) Word{nullptr, nullptr, nullptr, nullptr, 0, 0, 0}};
#undef QTRA_WORD
constexpr std::size_t wordCount = sizeof words / sizeof words[0] - 1;
RuntimeAgentPatchBinding wordBound[wordCount + 1]{};


struct Retired {
    const char* name;
    std::uintptr_t host;
    std::size_t size;
    const char* initialHex;
};
#define QTRA_RETIRED(name, host, size, initialHex) Retired{name, host, size, initialHex},
constexpr Retired retired[] = {QTRA_DELIVERY_RETIRED(QTRA_RETIRED) Retired{nullptr, 0, 0, nullptr}};
#undef QTRA_RETIRED
constexpr std::size_t retiredCount = sizeof retired / sizeof retired[0] - 1;

struct Own {
    const char* name;
    const char* at;
    std::size_t size;
    bool blocksRelease;
};
#define QTRA_OWN(name, symbol, size, blocks) Own{name, symbol, size, blocks},
const Own owned[] = {QTRA_DELIVERY_OWN(QTRA_OWN) Own{nullptr, nullptr, 0, false}};
#undef QTRA_OWN
constexpr std::size_t ownCount = sizeof owned / sizeof owned[0] - 1;

// Each own object as it was when the loader finished with this module, before
// any of its code ran. These are the object's bytes before any function of the
// set stored state in it; the host's code does not read such state.
struct OwnImage {
    OwnImage()
    {
        for (std::size_t index = 0; index < ownCount; ++index) {
            bytes[index] = QByteArray(owned[index].at, static_cast<qsizetype>(owned[index].size));
        }
    }
    QByteArray bytes[ownCount + 1];
};
const OwnImage& ownImage()
{
    static const OwnImage taken;
    return taken;
}
// Recorded when the module is loaded.
[[maybe_unused]] const OwnImage& ownImageAtLoad = ownImage();

// Lists the names of the own objects whose bytes now differ from their
// recorded image: all of them, or only those that block release.
QStringList ownChanged(const bool blockingOnly = false)
{
    QStringList changed;
    for (std::size_t index = 0; index < ownCount; ++index) {
        if (blockingOnly && !owned[index].blocksRelease) {
            continue;
        }
        if (QByteArray(owned[index].at, static_cast<qsizetype>(owned[index].size)) != ownImage().bytes[index]) {
            changed.append(QString::fromLatin1(owned[index].name));
        }
    }
    return changed;
}

// An empty reason means the object's bytes equal its verified initial bytes.
QString retiredProblem(const Retired& object)
{
    const auto* bytes = reinterpret_cast<const unsigned char*>(object.host);
    if (object.initialHex == nullptr) {
        return std::all_of(bytes, bytes + object.size, [](unsigned char byte) { return byte == 0; })
            ? QString{} : QStringLiteral("live bytes differ from their zero-filled image");
    }
    // A build for an inline change has an empty retired table and does not
    // link the file reader.
    if constexpr (retiredCount != 0) {
        std::vector<unsigned char> file;
        std::string why;
        if (!runtime_agent::fileBytesAt(object.host, object.size, file, why)) {
            return QStringLiteral("initial file image could not be verified: ") + QString::fromStdString(why);
        }
        const QByteArray plannedHex(object.initialHex);
        const QByteArray expected = QByteArray::fromHex(plannedHex);
        if (static_cast<std::size_t>(expected.size()) != object.size || expected.toHex() != plannedHex) {
            return QStringLiteral("the planned initial image is missing or invalid");
        }
        if (std::memcmp(expected.constData(), file.data(), object.size) != 0) {
            return QStringLiteral("backing file bytes differ from the planned initial image");
        }
        if (std::memcmp(bytes, file.data(), object.size) != 0) {
            return QStringLiteral("live bytes differ from the initial file image");
        }
        return {};
    }
    return QStringLiteral("the build does not have a retired table");
}

RuntimeAgentPatchBinding bound[memberCount]{};
std::uint64_t boundIds[memberCount]{};
std::uint32_t boundCount = 0;

std::size_t slotOf(const void* site) noexcept
{
    const auto* at = static_cast<const char*>(site);
    std::size_t index = 0;
    for (const QtraRange* range = __start_qtra_ranges; range != __stop_qtra_ranges;
         ++range, ++index) {
        if (at > range->start && at <= range->end) {
            return index;
        }
    }
    return slotCount - 1;
}

const char* nameOf(const std::size_t slot) noexcept
{
    return slot < static_cast<std::size_t>(__stop_qtra_ranges - __start_qtra_ranges)
        ? __start_qtra_ranges[slot].name
        : "code outside the rebuilt functions";
}

bool foreign(const unsigned probe) noexcept
{
    return probe >= probeCount;
}

void say(const char* text, std::size_t length) noexcept
{
    while (length > 0) {
        const ssize_t written = ::write(STDERR_FILENO, text, length);
        if (written <= 0) {
            return;
        }
        text += written;
        length -= static_cast<std::size_t>(written);
    }
}

bool placed(const RuntimeAgentHost* host, QString& error);

// statusOf reports each check that bind makes before it writes, so that a
// procedure can read the checks before it asks for the bind: whether the
// module is at its link-time address and the entry members are at the host
// addresses in the table (placed), whether each retired object's bytes equal
// its initial bytes (equalsInitialBytes), whether the host has the checked
// mixed release that a delivery with words needs (mixedReleaseSupported), and
// the delivery's precondition.
bool mixedReleaseSupported(const RuntimeAgentHost* host)
{
    return host->struct_size >= offsetof(RuntimeAgentHost, patch_unbind_set_report)
                               + sizeof(host->patch_unbind_set_report)
        && host->patch_unbind_set_report != nullptr;
}

constexpr const char* mixedReleaseRequired =
    "this delivery binds address words and needs a host with checked mixed release";

bool hasBindings()
{
    return boundCount != 0 || std::any_of(wordBound, wordBound + wordCount,
                                         [](const auto& binding) { return binding.id != 0; });
}

QJsonObject statusOf(const RuntimeAgentHost* host)
{
    QJsonArray probeStates;
    for (std::size_t probe = 0; probe < probeCount; ++probe) {
        QJsonObject byFunction;
        unsigned long long calls = 0;
        for (std::size_t slot = 0; slot < slotCount; ++slot) {
            const unsigned long long count = hits[probe][slot].load();
            if (count == 0) {
                continue;
            }
            calls += count;
            const QString name = QString::fromLatin1(nameOf(slot));
            byFunction.insert(name, static_cast<qint64>(
                                        byFunction.value(name).toInteger() + count));
        }
        QJsonObject state{
            {QStringLiteral("kind"), QString::fromLatin1(probes[probe].kind)},
            {QStringLiteral("message"), QString::fromUtf8(probes[probe].message)},
            {QStringLiteral("calls"), static_cast<qint64>(calls)},
            {QStringLiteral("byFunction"), byFunction},
        };
        if (std::strcmp(probes[probe].kind, "timer") == 0) {
            state.insert(QStringLiteral("totalNs"), static_cast<qint64>(totalNs[probe].load()));
            state.insert(QStringLiteral("maxNs"), static_cast<qint64>(maxNs[probe].load()));
        }
        probeStates.append(state);
    }
    QJsonArray ids;
    for (std::uint32_t index = 0; index < boundCount; ++index) {
        ids.append(QString::number(boundIds[index]));
    }
    QJsonArray memberStates;
    for (const Member& member : members) {
        memberStates.append(QJsonObject{
            {QStringLiteral("name"), QString::fromLatin1(member.name)},
            {QStringLiteral("role"), member.entry ? QStringLiteral("entry")
                                                  : QStringLiteral("rebuilt")},
            {QStringLiteral("host"), runtime_agent::hexText(member.host)},
            {QStringLiteral("replacement"),
             runtime_agent::addressText(member.replacement)},
        });
    }
    QJsonArray wordStates;
    for (std::size_t index = 0; index < wordCount; ++index) {
        const Word& word = words[index];
        // The word's current value and its page's protection, read here in
        // the process. A procedure checks them before the bind and after it.
        auto** const at = reinterpret_cast<void**>(word.address());
        void* const holds = std::atomic_ref<void*>(*at)
                                .load(std::memory_order_acquire);
        int protection = 0;
        std::string why;
        const bool read = runtime_agent::pageProtectionOf(at, protection, why);
        wordStates.append(QJsonObject{
            {QStringLiteral("caller"), QString::fromLatin1(word.caller)},
            {QStringLiteral("member"), QString::fromLatin1(word.member)},
            {QStringLiteral("word"), QString::fromStdString(word.selector())},
            {QStringLiteral("at"), runtime_agent::hexText(word.address())},
            {QStringLiteral("holds"), runtime_agent::addressText(holds)},
            {QStringLiteral("holdsTheFunction"), reinterpret_cast<std::uintptr_t>(holds) == word.function},
            {QStringLiteral("holdsTheReplacement"), holds == word.replacement},
            {QStringLiteral("pageProtection"),
             read ? QJsonValue(QStringLiteral("%1%2%3")
                                   .arg((protection & PROT_READ) != 0 ? QLatin1Char('r') : QLatin1Char('-'))
                                   .arg((protection & PROT_WRITE) != 0 ? QLatin1Char('w') : QLatin1Char('-'))
                                   .arg((protection & PROT_EXEC) != 0 ? QLatin1Char('x') : QLatin1Char('-')))
                  : QJsonValue(QString::fromStdString(why))},
            {QStringLiteral("replacement"), runtime_agent::addressText(word.replacement)},
            {QStringLiteral("bindingId"), wordBound[index].id != 0 ? QJsonValue(QString::number(wordBound[index].id))
                                                             : QJsonValue()},
        });
    }
    QJsonArray retiredStates;
    for (std::size_t index = 0; index < retiredCount; ++index) {
        const QString name = QString::fromLatin1(retired[index].name);
        const QString problem = retiredProblem(retired[index]);
        retiredStates.append(QJsonObject{
            {QStringLiteral("name"), name},
            {QStringLiteral("host"), runtime_agent::hexText(retired[index].host)},
            {QStringLiteral("size"), static_cast<qint64>(retired[index].size)},
            {QStringLiteral("equalsInitialBytes"), problem.isEmpty()},
            {QStringLiteral("imageProblem"), problem.isEmpty() ? QJsonValue() : QJsonValue(problem)},
        });
    }
    QString placement;
    const bool isPlaced = placed(host, placement);
    QJsonObject status{
        {QStringLiteral("target"), QStringLiteral(QTRA_INLINE_TARGET)},
        {QStringLiteral("bound"), hasBindings()},
        {QStringLiteral("mixedReleaseSupported"), mixedReleaseSupported(host)},
        {QStringLiteral("bindingIds"), ids},
        {QStringLiteral("members"), memberStates},
        {QStringLiteral("probes"), probeStates},
        {QStringLiteral("words"), wordStates},
        {QStringLiteral("retired"), retiredStates},
        {QStringLiteral("ownChanged"), QJsonArray::fromStringList(ownChanged())},
        {QStringLiteral("ownChangedBlockingRelease"), QJsonArray::fromStringList(ownChanged(true))},
        {QStringLiteral("identity"), QJsonDocument::fromJson(QByteArray(QTRA_DELIVERY_IDENTITY)).object()},
        {QStringLiteral("placed"), isPlaced},
        {QStringLiteral("atBindRan"), atBindRan},
        {QStringLiteral("placement"), isPlaced ? QJsonValue() : QJsonValue(placement)},
    };
#ifdef QTRA_DELIVERY_PRECONDITION
    // Null when the host is in the delivery's starting state.
    const char* why = QTRA_DELIVERY_PRECONDITION();
    status.insert(QStringLiteral("precondition"), why != nullptr ? QJsonValue(QString::fromUtf8(why)) : QJsonValue());
#endif
    return status;
}

void finish(const RuntimeAgentHost* host, const QJsonObject& result)
{
    host->complete_json(host->invocation_context,
                        QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
}

// Checks that the code linked into this module reaches the host at the
// expected addresses: the module is at its link-time address, and the host's
// entries are at the addresses written into the module.
bool placed(const RuntimeAgentHost* host, QString& error)
{
    const auto base = reinterpret_cast<std::uintptr_t>(__ehdr_start);
    if (base != QTRA_INLINE_MODULE_BASE) {
        error = QStringLiteral("the module was loaded at 0x%1 and was linked for 0x%2, so the "
                               "rebuilt code would reach the wrong addresses. The address was "
                               "taken by something else; rebuilding the patch picks another")
                    .arg(base, 0, 16)
                    .arg(static_cast<quintptr>(QTRA_INLINE_MODULE_BASE), 0, 16);
        return false;
    }
    for (const Member& member : members) {
        if (!member.entry) {
            continue;
        }
        void* found = host->find_symbol(host->agent_context, member.name);
        if (reinterpret_cast<std::uintptr_t>(found) != member.host) {
            error = QStringLiteral("%1 is at 0x%2 in this process and the module was built for "
                                   "it at 0x%3: it was built for another process")
                        .arg(QString::fromLatin1(member.name))
                        .arg(reinterpret_cast<quintptr>(found), 0, 16)
                        .arg(member.host, 0, 16);
            return false;
        }
    }
    return true;
}

struct ReleaseResult {
    std::int32_t code = RUNTIME_AGENT_PATCH_OK;
    QString error;
};

ReleaseResult unbindSet(const RuntimeAgentHost* host);

void reportRollback(QJsonObject& result, const ReleaseResult& rollback)
{
    if (rollback.code != RUNTIME_AGENT_PATCH_OK) {
        result.insert(QStringLiteral("rollbackCode"), rollback.code);
        result.insert(QStringLiteral("rollbackError"), rollback.error);
    }
}

void bindSet(const RuntimeAgentHost* host)
{
    if (hasBindings()) {
        host->fail(host->invocation_context, "the set is already bound");
        return;
    }
    if (wordCount != 0 && !mixedReleaseSupported(host)) {
        host->fail(host->invocation_context, mixedReleaseRequired);
        return;
    }
    QString error;
    if (!placed(host, error)) {
        host->fail(host->invocation_context, error.toUtf8().constData());
        return;
    }
#ifdef QTRA_DELIVERY_PRECONDITION
    // Check the delivery's starting state with the delivery's own
    // precondition.
    if (const char* why = QTRA_DELIVERY_PRECONDITION(); why != nullptr) {
        host->fail(host->invocation_context,
                   (std::string("the host is not in the state this delivery starts from: ") + why).c_str());
        return;
    }
#endif
    for (std::size_t i = 0; i < retiredCount; ++i) {
        if (const QString problem = retiredProblem(retired[i]); !problem.isEmpty()) {
            host->fail(host->invocation_context,
                       (QString::fromLatin1(retired[i].name) + QStringLiteral(": ") + problem).toUtf8().constData());
            return;
        }
    }
    RuntimeAgentPatchRequest requests[memberCount]{};
    const Member* entries[memberCount]{};
    std::uint32_t count = 0;
    for (const Member& member : members) {
        if (member.entry) {
            entries[count] = &member;
            requests[count++] = RuntimeAgentPatchRequest{reinterpret_cast<void*>(member.host),
                                                         member.replacement};
        }
    }
    // The set as a whole holds every copy of the target recorded by the build.
    // Each member's record of being inlined elsewhere is covered by the other
    // members of the set, and the per-target check does not see them, so the
    // set is bound with RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE.
    std::uint32_t failed = 0;
    const std::int32_t code = host->patch_bind_set(host->agent_context, requests, count,
                                                   RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE, bound, &failed);
    QJsonObject result = statusOf(host);
    result.insert(QStringLiteral("code"), code);
    if (code != RUNTIME_AGENT_PATCH_OK) {
        result.insert(QStringLiteral("failedIndex"), static_cast<int>(failed));
        result.insert(QStringLiteral("failedMember"),
                      QString::fromLatin1(failed < count ? entries[failed]->name : "?"));
        finish(host, result);
        return;
    }
    for (std::uint32_t index = 0; index < count; ++index) {
        boundIds[index] = bound[index].id;
    }
    boundCount = count;
    // Then bind each word. When one is refused, release everything bound so
    // far in one request.
    for (std::size_t index = 0; index < wordCount; ++index) {
        const Word& word = words[index];
        RuntimeAgentPatchBinding binding{};
        const std::string selector = word.selector();
        const std::int32_t wordCode = host->patch_bind_slot(host->agent_context, word.caller, selector.c_str(),
                                                            word.replacement, &binding);
        if (wordCode == RUNTIME_AGENT_PATCH_OK) {
            wordBound[index] = binding;
            continue;
        }
        const ReleaseResult rollback = unbindSet(host);
        QJsonObject refused = statusOf(host);
        refused.insert(QStringLiteral("code"), wordCode);
        refused.insert(QStringLiteral("failedWord"), QString::fromStdString(selector));
        reportRollback(refused, rollback);
        finish(host, refused);
        return;
    }
#ifdef QTRA_DELIVERY_AT_BIND
    if (!atBindRan) {
        if (const char* why = QTRA_DELIVERY_AT_BIND(host); why != nullptr) {
            const ReleaseResult rollback = unbindSet(host);
            QJsonObject refused = statusOf(host);
            reportRollback(refused, rollback);
            refused.insert(QStringLiteral("atBindFailed"), QString::fromUtf8(why));
            finish(host, refused);
            return;
        }
        atBindRan = true;
    }
#endif
    finish(host, statusOf(host));
}

ReleaseResult unbindSet(const RuntimeAgentHost* host)
{
    ReleaseResult result;
    if (!hasBindings()) {
        return result;
    }
    if (!mixedReleaseSupported(host)) {
        if (wordCount != 0) {
            return {RUNTIME_AGENT_PATCH_UNBIND_REFUSED, QString::fromLatin1(mixedReleaseRequired)};
        }
        // A host without patch_unbind_set_report checks a whole set of entries
        // before it releases any of them, but its patch_unbind_set does not
        // give that guarantee for a set that contains words.
        result.code = host->patch_unbind_set(host->agent_context, boundIds, boundCount);
        if (result.code == RUNTIME_AGENT_PATCH_OK) {
            boundCount = 0;
        } else {
            result.error = QStringLiteral("the host refused the entry-only release; see patch.unbindRefused");
        }
        return result;
    }
    std::uint64_t ids[memberCount + wordCount + 1]{};
    auto* end = ids;
    for (std::size_t index = 0; index < memberCount && index < boundCount; ++index) {
        *end++ = boundIds[index];
    }
    for (std::size_t index = 0; index < wordCount; ++index) {
        if (wordBound[index].id != 0) {
            *end++ = wordBound[index].id;
        }
    }
    result.code = host->patch_unbind_set_report(
        host->agent_context, ids, static_cast<std::uint32_t>(end - ids),
        [](void* context, const char* error, const std::uint64_t* released, std::uint32_t count) {
            static_cast<ReleaseResult*>(context)->error = QString::fromUtf8(error);
            for (std::uint32_t index = 0; index < count; ++index) {
                const auto id = released[index];
                boundCount = static_cast<std::uint32_t>(std::remove(boundIds, boundIds + boundCount, id) - boundIds);
                for (std::size_t word = 0; word < wordCount; ++word) {
                    if (wordBound[word].id == id) {
                        wordBound[word] = {};
                    }
                }
            }
        }, &result);
    return result;
}

extern const RuntimeAgentSnippet descriptor;

// Builds the refusal that keeps the set bound: unbinding would make the
// host's own code run again beside state that only this module's code reads.
QByteArray refusalToRelease(const QStringList& changed)
{
    return ("the set stays bound: this module's own objects " + changed.join(QStringLiteral(", "))
            + " hold state made by its code, and the host's own code does not read that state; unbinding would "
              "leave the host's code running beside that state, so a later call of it would act "
              "without it")
        .toUtf8();
}

void run(const RuntimeAgentHost* host)
{
    const QJsonObject request =
        QJsonDocument::fromJson(QByteArray(host->request_json(host->invocation_context)))
            .object();
    const QString action = request.value(QStringLiteral("action")).toString();
    if (action == QStringLiteral("bind")) {
        bindSet(host);
        if (hasBindings()) {
            module_handover::markInstalled(host, descriptor.name_utf8);
        }
        return;
    }
    if (action == QStringLiteral("unbind")) {
        if (const QStringList changed = ownChanged(true); !changed.isEmpty() && hasBindings()) {
            host->fail(host->invocation_context, refusalToRelease(changed).constData());
            return;
        }
        const ReleaseResult unbound = unbindSet(host);
        if (!hasBindings()) {
            module_handover::markReleased(host, descriptor.name_utf8);
        }
        QJsonObject result = statusOf(host);
        result.insert(QStringLiteral("code"), unbound.code);
        if (!unbound.error.isEmpty()) {
            result.insert(QStringLiteral("error"), unbound.error);
        }
        finish(host, result);
        return;
    }
    finish(host, statusOf(host));
}

void release(const RuntimeAgentHost* host)
{
    if (const QStringList changed = ownChanged(true); !changed.isEmpty() && hasBindings()) {
        host->fail(host->invocation_context, refusalToRelease(changed).constData());
        return;
    }
    const ReleaseResult unbound = unbindSet(host);
    if (!hasBindings()) {
        module_handover::markReleased(host, descriptor.name_utf8);
    }
    if (unbound.code != RUNTIME_AGENT_PATCH_OK) {
        host->fail(host->invocation_context, unbound.error.toUtf8().constData());
        return;
    }
    finish(host, statusOf(host));
}

const RuntimeAgentSnippet descriptor{
    RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), "inline patch: " QTRA_INLINE_TARGET, &run,
    &release, "gui",
};

} // namespace

// The functions called by the change in the target's body. Rebuilt code calls
// them on any thread, so they only count and write to stderr.
extern "C" {

__attribute__((visibility("hidden"))) void __qtra_probe_printf(unsigned probe,
                                                                const char* format, ...) noexcept
{
    if (foreign(probe)) {
        return;
    }
    const std::size_t slot = slotOf(__builtin_return_address(0));
    hits[probe][slot].fetch_add(1, std::memory_order_relaxed);
    char line[512];
    int length = std::snprintf(line, sizeof line, "[inline patch] ");
    va_list arguments;
    va_start(arguments, format);
    length += std::vsnprintf(line + length, sizeof line - static_cast<std::size_t>(length),
                             format, arguments);
    va_end(arguments);
    if (length > static_cast<int>(sizeof line) - 2) {
        length = static_cast<int>(sizeof line) - 2;
    }
    length += std::snprintf(line + length, sizeof line - static_cast<std::size_t>(length),
                            " (in %s)\n", nameOf(slot));
    say(line, static_cast<std::size_t>(length < static_cast<int>(sizeof line)
                                           ? length : static_cast<int>(sizeof line) - 1));
}

__attribute__((visibility("hidden"))) void __qtra_probe_count(unsigned probe) noexcept
{
    if (foreign(probe)) {
        return;
    }
    hits[probe][slotOf(__builtin_return_address(0))].fetch_add(1, std::memory_order_relaxed);
}

__attribute__((visibility("hidden"))) unsigned long long __qtra_probe_now() noexcept
{
    timespec now{};
    ::clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<unsigned long long>(now.tv_sec) * 1000000000ULL
        + static_cast<unsigned long long>(now.tv_nsec);
}

__attribute__((visibility("hidden"))) void __qtra_probe_leave(unsigned probe,
                                                               unsigned long long started) noexcept
{
    if (foreign(probe)) {
        return;
    }
    const unsigned long long elapsed = __qtra_probe_now() - started;
    hits[probe][slotOf(__builtin_return_address(0))].fetch_add(1, std::memory_order_relaxed);
    totalNs[probe].fetch_add(elapsed, std::memory_order_relaxed);
    unsigned long long seen = maxNs[probe].load(std::memory_order_relaxed);
    while (elapsed > seen
           && !maxNs[probe].compare_exchange_weak(seen, elapsed, std::memory_order_relaxed)) {
    }
}

RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init()
{
    return &descriptor;
}

} // extern "C"
