// The module that rebinds a set of a running host's functions to code rebuilt
// for it: a change put into a function the compiler inlined
// (tools/inline_patch.py), or a translation unit brought to the tree's version
// in a host built before it (tools/deliver_units.py).
//
// For a change, every function of the set that holds a copy of the target is
// compiled again from the host's own translation unit with the change in the
// target's body, and linked here. For a delivery, the functions that differ
// between the unit as the host was built and the unit as the tree has it are
// compiled from the tree and linked here, with adapters for base functions the
// tree no longer has. This file is the part every such module shares, and the
// table it is compiled with (-include, generated) says what this one holds:
//
//   QTRA_INLINE_TARGET          the function the change is in
//   QTRA_INLINE_MODULE_BASE     where the module was linked to be loaded, which
//                               is near the host, so the rebuilt code reaches
//                               the host's own functions and data at the
//                               addresses the link wrote into it
//   QTRA_INLINE_MEMBERS(X)      X(name, host address, entry, replacement): every
//                               member; entry members are redirected at their
//                               entry, the others are reached only through them
//   QTRA_INLINE_PROBES(X)       X(kind, message): what the change does
//                               (printf, counter, timer); none for a delivery
//   QTRA_INLINE_RANGE_COUNT     how many code ranges the rebuilt functions have
//
// and for a delivery, each optional:
//
//   QTRA_DELIVERY_WORDS(X)      X(caller, spelled, replacement, host address of
//                               the word, host address of the function): data words that
//                               hold the address of a member whose entry cannot
//                               be redirected, bound after the set through
//                               patch_bind_slot ("&name@0x<offset>",
//                               src/agent/got_site.h), all or none with it
//   QTRA_DELIVERY_RETIRED(X)    X(name, host address, size, image): host objects
//                               the tree no longer has; bind refuses unless the
//                               bytes of each in memory equal its initial bytes
//                               as stored in the executable file (image 0: zeros,
//                               for .bss; 1: the file's bytes), which shows that
//                               the host never wrote to it
//   QTRA_DELIVERY_OWN(X)        X(name, symbol, size, blocksRelease): this
//                               module's own objects; taken as they are when the
//                               module is loaded. Release refuses while one that
//                               blocks release differs, because the host's own
//                               code cannot read the state it holds; one that
//                               only functions the tree alone has use (a cache
//                               of something read from the process) does not
//                               block it (tools/deliver_units.py,
//                               own_blocks_release)
//   QTRA_DELIVERY_PRECONDITION  an extern "C" const char* (void) of the
//                               delivery's inputs: null when the host is in the
//                               state the delivery starts from, else why not
//   QTRA_DELIVERY_AT_BIND       an extern "C" const char* (const RuntimeAgentHost*)
//                               of the delivery's inputs, run once after the set
//                               and its words are bound: it does again, for the
//                               tree's version, what a function that ran only at
//                               the host's start did (registers a command,
//                               rebuilds a table); null when done, else why not,
//                               and then the set and its words are unbound again
//                               (undoing its own partial work is the input's)
//   QTRA_DELIVERY_IDENTITY      a JSON text: what each member is in the base
//                               and in the tree, for status
//
// Requests: {"action": "bind" | "unbind" | "status"}. bind refuses unless the
// module sits at QTRA_INLINE_MODULE_BASE and the host's entries are where the
// table says, because the rebuilt code reaches the host through addresses
// fixed at link time; it binds the entry members as one set through
// patch_bind_set. release unbinds.
//
// It follows the module conventions (include/agent/module_handover.h): its
// descriptor declares the gui executor, since it binds through the host's
// patch service on the agent's thread, and the generation whose set is bound writes the installed
// entry "inline patch: <target>/installed", which unbind and release drop. It
// hands nothing over: the change is compiled into each generation, and the
// set is bound by a request, not by configuration a successor would take.

#include "agent/address_text.h"
#include "agent/agent_abi.h"
#include "agent/elf_object.h"
#include "agent/got_site.h"
#include "agent/module_handover.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStringList>

#include <algorithm>
#include <string>
#include <vector>

#include <atomic>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>

#include <sys/mman.h>
#include <unistd.h>

extern "C" {
// The ELF header of this module, which the linker puts at the address the
// module was linked for.
extern char __ehdr_start[] __attribute__((visibility("hidden")));

// One entry per run of rebuilt code: where it starts and ends, and the host
// function it was compiled from. The rebuilt translation units put them in this
// section, and the linker names its bounds.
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
// The last element ends the table, so a delivery with no probe has one.
const Probe probes[] = {QTRA_INLINE_PROBES(QTRA_PROBE) Probe{nullptr, nullptr}};
#undef QTRA_PROBE
constexpr std::size_t probeCount = sizeof probes / sizeof probes[0] - 1;

// Counted per probe and per run of rebuilt code the probe was reached from,
// the last slot for a call site outside every run.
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

#define QTRA_DECLARE_WORD(caller, spelled, symbol, word, function) \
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
    const char* spelled;
    void* replacement;
    std::uintptr_t at;
    std::uintptr_t function;
};
#define QTRA_WORD(caller, spelled, symbol, word, function) Word{caller, spelled, symbol, word, function},
const Word words[] = {QTRA_DELIVERY_WORDS(QTRA_WORD) Word{nullptr, nullptr, nullptr, 0, 0}};
#undef QTRA_WORD
constexpr std::size_t wordCount = sizeof words / sizeof words[0] - 1;
RuntimeAgentPatchBinding wordBound[wordCount + 1]{};
std::size_t wordsBound = 0;

struct Retired {
    const char* name;
    std::uintptr_t host;
    std::size_t size;
    int image;
};
#define QTRA_RETIRED(name, host, size, image) Retired{name, host, size, image},
const Retired retired[] = {QTRA_DELIVERY_RETIRED(QTRA_RETIRED) Retired{nullptr, 0, 0, 0}};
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
// anything in it ran: what it holds while nothing of the set has stored
// state the host's code cannot read.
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
// Taken when the module is loaded.
[[maybe_unused]] const OwnImage& ownImageAtLoad = ownImage();

// The own objects that differ from their image now, by name: every one, or
// only those that block release.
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

// The retired host objects whose bytes in memory differ from their initial
// bytes as stored in the executable file.
QStringList retiredWritten(const RuntimeAgentHost* host)
{
    QStringList written;
    for (std::size_t index = 0; index < retiredCount; ++index) {
        const Retired& object = retired[index];
        const auto* bytes = reinterpret_cast<const unsigned char*>(object.host);
        bool same = true;
        if (object.image == 0) {
            for (std::size_t at = 0; at < object.size && same; ++at) {
                same = bytes[at] == 0;
            }
        } else {
#ifdef QTRA_DELIVERY_FILE_IMAGES
            // The words stored at that address in the executable file
            // (src/agent/elf_object.cpp, compiled into this module for it).
            std::vector<std::uintptr_t> addresses;
            for (std::size_t at = 0; at < object.size; at += sizeof(std::uint64_t)) {
                addresses.push_back(object.host + at);
            }
            std::vector<std::uint64_t> file;
            std::string why;
            same = runtime_agent::fileWordsAt(reinterpret_cast<const void*>(object.host), addresses, file, why);
            for (std::size_t word = 0; same && word < file.size(); ++word) {
                const std::size_t length = std::min<std::size_t>(sizeof(std::uint64_t),
                                                                 object.size - word * sizeof(std::uint64_t));
                same = std::memcmp(bytes + word * sizeof(std::uint64_t), &file[word], length) == 0;
            }
#else
            // Without the file reader compiled in, the module does not read
            // the file's bytes, so it counts the object as written.
            same = false;
#endif
        }
        if (!same) {
            written.append(QString::fromLatin1(object.name));
        }
    }
    (void)host;
    return written;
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

// The status reports each check that bind makes before it writes, so that a
// procedure can read them before it asks for the bind: whether the module is
// loaded at the address it was linked for and the entry members are at the
// host addresses in the table (placed), whether each retired object's bytes
// equal its initial bytes (equalsInitialBytes), and the delivery's
// precondition.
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
        // What the word holds now and the protection of its page, read here
        // in the process: what a procedure checks before the bind and after.
        void* const holds = std::atomic_ref<void*>(*reinterpret_cast<void**>(words[index].at))
                                .load(std::memory_order_acquire);
        int protection = 0;
        std::string why;
        const bool read = runtime_agent::pageProtectionOf(reinterpret_cast<void*>(words[index].at), protection, why);
        wordStates.append(QJsonObject{
            {QStringLiteral("caller"), QString::fromLatin1(words[index].caller)},
            {QStringLiteral("word"), QString::fromLatin1(words[index].spelled)},
            {QStringLiteral("at"), runtime_agent::hexText(words[index].at)},
            {QStringLiteral("holds"), runtime_agent::addressText(holds)},
            {QStringLiteral("holdsTheFunction"), reinterpret_cast<std::uintptr_t>(holds) == words[index].function},
            {QStringLiteral("holdsTheReplacement"), holds == words[index].replacement},
            {QStringLiteral("pageProtection"),
             read ? QJsonValue(QStringLiteral("%1%2%3")
                                   .arg((protection & PROT_READ) != 0 ? QLatin1Char('r') : QLatin1Char('-'))
                                   .arg((protection & PROT_WRITE) != 0 ? QLatin1Char('w') : QLatin1Char('-'))
                                   .arg((protection & PROT_EXEC) != 0 ? QLatin1Char('x') : QLatin1Char('-')))
                  : QJsonValue(QString::fromStdString(why))},
            {QStringLiteral("replacement"), runtime_agent::addressText(words[index].replacement)},
            {QStringLiteral("bindingId"), index < wordsBound ? QJsonValue(QString::number(wordBound[index].id))
                                                             : QJsonValue()},
        });
    }
    QJsonArray retiredStates;
    const QStringList written = retiredWritten(host);
    for (std::size_t index = 0; index < retiredCount; ++index) {
        const QString name = QString::fromLatin1(retired[index].name);
        retiredStates.append(QJsonObject{
            {QStringLiteral("name"), name},
            {QStringLiteral("host"), runtime_agent::hexText(retired[index].host)},
            {QStringLiteral("size"), static_cast<qint64>(retired[index].size)},
            {QStringLiteral("equalsInitialBytes"), !written.contains(name)},
        });
    }
    QString placement;
    const bool isPlaced = placed(host, placement);
    QJsonObject status{
        {QStringLiteral("target"), QStringLiteral(QTRA_INLINE_TARGET)},
        {QStringLiteral("bound"), boundCount > 0},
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
    // Null when the host is in the state the delivery starts from.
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

// Whether the code linked into this module reaches the host where it expects
// to: the module at the address it was linked for, and the host's entries at
// the addresses written into it.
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

std::int32_t unbindSet(const RuntimeAgentHost* host);

void bindSet(const RuntimeAgentHost* host)
{
    if (boundCount > 0) {
        host->fail(host->invocation_context, "the set is already bound");
        return;
    }
    QString error;
    if (!placed(host, error)) {
        host->fail(host->invocation_context, error.toUtf8().constData());
        return;
    }
#ifdef QTRA_DELIVERY_PRECONDITION
    // The state the delivery starts from, by its own inputs.
    if (const char* why = QTRA_DELIVERY_PRECONDITION(); why != nullptr) {
        host->fail(host->invocation_context,
                   (std::string("the host is not in the state this delivery starts from: ") + why).c_str());
        return;
    }
#endif
    if (const QStringList written = retiredWritten(host); !written.isEmpty()) {
        host->fail(host->invocation_context,
                   ("the bytes of host objects that the tree no longer has differ from their initial "
                    "bytes in the executable file, so host code wrote to them, and the delivered code "
                    "would not read that state: "
                    + written.join(QStringLiteral(", ")))
                       .toUtf8()
                       .constData());
        return;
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
    // The set as a whole holds every copy of the target the build recorded, so
    // each member's own record of being inlined elsewhere is answered by the
    // other members, which the per-target check does not see.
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
    // Then each word, and on a refusal every word bound so far and the set,
    // so the set and its words are bound together or not at all.
    for (wordsBound = 0; wordsBound < wordCount; ++wordsBound) {
        const Word& word = words[wordsBound];
        const std::int32_t wordCode = host->patch_bind_slot(host->agent_context, word.caller, word.spelled,
                                                            word.replacement, &wordBound[wordsBound]);
        if (wordCode == RUNTIME_AGENT_PATCH_OK) {
            continue;
        }
        const std::size_t failedWord = wordsBound;
        while (wordsBound > 0) {
            (void)host->patch_unbind(host->agent_context, wordBound[--wordsBound].id);
        }
        (void)unbindSet(host);
        QJsonObject refused = statusOf(host);
        refused.insert(QStringLiteral("code"), wordCode);
        refused.insert(QStringLiteral("failedWord"), QString::fromLatin1(words[failedWord].spelled));
        finish(host, refused);
        return;
    }
#ifdef QTRA_DELIVERY_AT_BIND
    if (!atBindRan) {
        if (const char* why = QTRA_DELIVERY_AT_BIND(host); why != nullptr) {
            (void)unbindSet(host);
            QJsonObject refused = statusOf(host);
            refused.insert(QStringLiteral("atBindFailed"), QString::fromUtf8(why));
            finish(host, refused);
            return;
        }
        atBindRan = true;
    }
#endif
    finish(host, statusOf(host));
}

std::int32_t unbindSet(const RuntimeAgentHost* host)
{
    // The words first, which reach members of the set.
    while (wordsBound > 0) {
        const std::int32_t code = host->patch_unbind(host->agent_context, wordBound[wordsBound - 1].id);
        if (code != RUNTIME_AGENT_PATCH_OK) {
            return code;
        }
        --wordsBound;
    }
    if (boundCount == 0) {
        return RUNTIME_AGENT_PATCH_OK;
    }
    const std::int32_t code = host->patch_unbind_set(host->agent_context, boundIds, boundCount);
    if (code == RUNTIME_AGENT_PATCH_OK) {
        boundCount = 0;
    }
    return code;
}

extern const RuntimeAgentSnippet descriptor;

// Why the set stays bound: the host's own code would run again against state
// that only this module's code reads.
QByteArray refusalToRelease(const QStringList& changed)
{
    return ("the set stays bound: this module's own objects " + changed.join(QStringLiteral(", "))
            + " hold state its code made, which the host's own code does not read; unbinding would "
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
        if (boundCount > 0) {
            module_handover::markInstalled(host, descriptor.name_utf8);
        }
        return;
    }
    if (action == QStringLiteral("unbind")) {
        if (const QStringList changed = ownChanged(true); !changed.isEmpty() && boundCount > 0) {
            host->fail(host->invocation_context, refusalToRelease(changed).constData());
            return;
        }
        const std::int32_t code = unbindSet(host);
        if (boundCount == 0) {
            module_handover::markReleased(host, descriptor.name_utf8);
        }
        QJsonObject result = statusOf(host);
        result.insert(QStringLiteral("code"), code);
        finish(host, result);
        return;
    }
    finish(host, statusOf(host));
}

void release(const RuntimeAgentHost* host)
{
    if (const QStringList changed = ownChanged(true); !changed.isEmpty() && boundCount > 0) {
        host->fail(host->invocation_context, refusalToRelease(changed).constData());
        return;
    }
    const std::int32_t code = unbindSet(host);
    if (code != RUNTIME_AGENT_PATCH_OK) {
        host->fail(host->invocation_context, "releasing the set's bindings was refused");
        return;
    }
    module_handover::markReleased(host, descriptor.name_utf8);
    finish(host, statusOf(host));
}

const RuntimeAgentSnippet descriptor{
    RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), "inline patch: " QTRA_INLINE_TARGET, &run,
    &release, "gui",
};

} // namespace

// What the change in the target's body calls. Called from rebuilt code on any
// thread, so they only count and write.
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
