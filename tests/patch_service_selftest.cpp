// This test binds replacements for functions while other threads call them,
// through the core's PatchService. A module's patch_bind goes through the same
// service.
//
// The targets are written in assembly so their opening instructions are known
// exactly: drained_target and drained_partner open with a three-byte
// instruction, and one_byte_first opens with push %rbx. Worker threads call
// drained_target in a loop for the whole test, and half of them block every
// signal, as Mesa's worker threads do, so a stop that has to run a signal
// handler in each thread does not stop them.
//
// local_target, local_target.constprop.0, local_target.cold, local_sizeless
// and local_twin have local binding: they are in the executable's .symtab and
// not in its dynamic symbol table, and PatchService finds such a function in
// the .symtab. local_target.constprop.0 is used in place of a copy of
// local_target made by the compiler, and local_target.cold in place of a
// fragment that the compiler moved out of line. local_sizeless is a function
// without a recorded size, and local_twin has a namesake in
// patch_service_selftest_twin.cpp.

#include "agent/agent_abi.h"
#include "agent/elf_object.h"
#include "agent/build_id.h"
#include "agent/patch_area.h"
#include "agent/function_json.h"
#include "agent/got_registry.h"
#include "agent/patch_service.h"
#include "agent/trap_gateway.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>

#include <QByteArray>
#include <QJsonDocument>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstring>
#include <csignal>
#include <cstdio>
#include <thread>
#include <vector>

#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

asm(R"(
    .text
    .globl drained_target
    .type drained_target, @function
    .p2align 4
drained_target:
    movq %rdi, %rax
    addq $1, %rax
    imulq $3, %rax, %rax
    subq $2, %rax
    ret
    .size drained_target, .-drained_target

    .globl drained_partner
    .type drained_partner, @function
    .p2align 4
drained_partner:
    movq %rdi, %rax
    addq $7, %rax
    imulq $5, %rax, %rax
    subq $3, %rax
    ret
    .size drained_partner, .-drained_partner

    .globl one_byte_first
    .type one_byte_first, @function
    .p2align 4
one_byte_first:
    pushq %rbx
    movq %rdi, %rbx
    leaq 5(%rbx), %rax
    popq %rbx
    ret
    .size one_byte_first, .-one_byte_first

    .type local_target, @function
    .p2align 4
local_target:
    movq %rdi, %rax
    addq $11, %rax
    imulq $2, %rax, %rax
    subq $1, %rax
    ret
    .size local_target, .-local_target

    .type local_target.constprop.0, @function
    .p2align 4
local_target.constprop.0:
    movq $21, %rax
    nop
    nop
    nop
    ret
    .size local_target.constprop.0, .-local_target.constprop.0

    .type local_target.cold, @function
    .p2align 4
local_target.cold:
    ud2
    ud2
    ud2
    ud2
    .size local_target.cold, .-local_target.cold

    .type local_sizeless, @function
    .p2align 4
local_sizeless:
    movq %rdi, %rax
    addq $1, %rax
    ret

    .globl branch_first
    .type branch_first, @function
    .p2align 4
branch_first:
    testq %rdi, %rdi
    js 1f
    movq %rdi, %rax
    addq $9, %rax
    ret
1:
    movq $-1, %rax
    ret
    .size branch_first, .-branch_first

    .globl trap_loop_head
    .type trap_loop_head, @function
    .p2align 4
trap_loop_head:
0:
    pushq %rbx
    popq %rbx
    subq $1, %rdi
    jg 0b
    movq %rdi, %rax
    ret
    .size trap_loop_head, .-trap_loop_head

    .globl trap_indirect
    .type trap_indirect, @function
    .p2align 4
trap_indirect:
    pushq %rbx
    leaq 1f(%rip), %rax
    jmp *%rax
1:
    leaq 3(%rdi), %rax
    popq %rbx
    ret
    .size trap_indirect, .-trap_indirect

    .type local_twin, @function
    .p2align 4
local_twin:
    movq %rdi, %rax
    addq $100, %rax
    nop
    nop
    ret
    .size local_twin, .-local_twin

    # trap_many_count functions that return their argument, each opening with
    # a one-byte push, and the table of their addresses. The 1100 functions
    # need far more trap gateway sites than the 64 in one block of the site
    # table, so binding them makes the table link many blocks.
    .set trap_many_count, 1100
    .macro trap_many_function
    .type trap_many_\@, @function
    .p2align 4
trap_many_\@:
    pushq %rbx
    popq %rbx
    movq %rdi, %rax
    ret
    .size trap_many_\@, .-trap_many_\@
    .pushsection .data.rel.ro.trap_many, "aw"
    .quad trap_many_\@
    .popsection
    .endm

    .pushsection .data.rel.ro.trap_many, "aw"
    .p2align 3
    .globl trap_many_table
trap_many_table:
    .popsection
    .rept trap_many_count
    trap_many_function
    .endr
)");

extern "C" long drained_target(long x);   // 3x + 1
extern "C" long drained_partner(long x);  // 5x + 32
extern "C" long one_byte_first(long x);   // x + 5
extern "C" long local_target(long x);     // 2x + 21, local binding
extern "C" long local_twin(long x);       // x + 100, local binding
extern "C" long branch_first(long x);     // x + 9, or -1 for a negative x; a short js among its opening instructions
extern "C" long prepared_opening_call(long);
extern "C" long raw_opening_call(long);
extern "C" long twin_in_second(long x);   // x + 200, from local_twin's namesake in patch_service_selftest_twin.cpp
extern "C" long trap_loop_head(long x);   // a loop whose head is its first instruction
extern "C" long trap_indirect(long x);    // x + 3, through an indirect jump in its body
constexpr std::size_t trapManyCount = 1100;
extern "C" long (*const trap_many_table[trapManyCount])(long);  // each returns x

namespace {

int failures = 0;

void check(const bool condition, const QString& what)
{
    std::printf("  %s %s\n", condition ? "ok  " : "FAIL", qPrintable(what));
    failures += condition ? 0 : 1;
}

using Function = long (*)(long);
struct ReleaseFault {
    void* denyWritable = nullptr;
    void* denyRestore = nullptr;
    void* denyReopen = nullptr;
    void** watched = nullptr;
    void* expected = nullptr;
    bool persistent = false;
    bool restoreFailed = false;
    bool observedWrite = false;
    int permissionCalls = 0;
} releaseFault;

int releaseProtect(void* address, std::size_t length, int protection)
{
    ++releaseFault.permissionCalls;
    const bool writable = (protection & PROT_WRITE) != 0;
    if ((writable && (address == releaseFault.denyWritable
                     || (releaseFault.restoreFailed && address == releaseFault.denyReopen)))
        || (!writable && address == releaseFault.denyRestore
            && (!releaseFault.restoreFailed || releaseFault.persistent))) {
        if (!writable) {
            releaseFault.restoreFailed = true;
            releaseFault.observedWrite |= *releaseFault.watched == releaseFault.expected;
        }
        errno = EACCES;
        return -1;
    }
    return ::mprotect(address, length, protection);
}

std::atomic<Function> targetOriginal{nullptr};
std::atomic<Function> partnerOriginal{nullptr};
std::atomic<Function> oneByteOriginal{nullptr};
std::atomic<Function> localOriginal{nullptr};
std::atomic<long> localCalls{0};

constexpr long shift = 1000000;

long targetReplacement(const long x)
{
    return targetOriginal.load(std::memory_order_acquire)(x) + shift;
}

long partnerReplacement(const long x)
{
    return partnerOriginal.load(std::memory_order_acquire)(x) + shift;
}

long oneByteReplacement(const long x)
{
    return oneByteOriginal.load(std::memory_order_acquire)(x) + shift;
}

std::atomic<Function> indirectOriginal{nullptr};
long indirectReplacement(const long x)
{
    return indirectOriginal.load(std::memory_order_acquire)(x) + shift;
}

std::atomic<Function> manyOriginal[2]{};
long manyReplacement0(const long x)
{
    return manyOriginal[0].load(std::memory_order_acquire)(x) + shift;
}
long manyReplacement1(const long x)
{
    return manyOriginal[1].load(std::memory_order_acquire)(x) + shift;
}

void otherTrapHandler(int, siginfo_t*, void*) {}

// Returns the listed trap entry whose selected binding has this id, or an empty
// object.
QJsonObject trapListing(runtime_agent::PatchService& service, const std::uint64_t id)
{
    for (const QJsonValue& item : service.entries()) {
        if (item.toObject().value(QStringLiteral("kind")) == QStringLiteral("trap")
            && item.toObject().value(QStringLiteral("selectedBinding")).toString() == QString::number(id)) {
            return item.toObject();
        }
    }
    return {};
}

// A replacement for the malloc slot of QtCore's global offset table, bound
// through PatchService::bindSlot. It counts its calls and calls the original.
using Allocator = void* (*)(std::size_t);
std::atomic<Allocator> slotOriginal{nullptr};
std::atomic<long> slotCalls{0};
void* slotMalloc(const std::size_t size)
{
    slotCalls.fetch_add(1);
    return slotOriginal.load(std::memory_order_acquire)(size);
}

// A replacement for a second binding on the same slot. It calls the original
// from its own binding and not its previous, so it still reaches malloc after
// the binding below it is released.
std::atomic<Allocator> upperOriginal{nullptr};
std::atomic<long> upperCalls{0};
void* slotMallocUpper(const std::size_t size)
{
    upperCalls.fetch_add(1);
    return upperOriginal.load(std::memory_order_acquire)(size);
}

// Counts its calls and continues into the original.
long localReplacement(const long x)
{
    localCalls.fetch_add(1);
    return localOriginal.load(std::memory_order_acquire)(x);
}

struct Worker {
    std::atomic<long> original{0};
    std::atomic<long> replaced{0};
    std::atomic<long> wrong{0};
    // The thread's id, and whether the thread blocks every signal, SIGTRAP
    // among them.
    std::atomic<long> tid{0};
    bool blocksSignals = false;
};

std::atomic<bool> stopping{false};

void work(Worker& worker, const bool blockSignals)
{
    if (blockSignals) {
        sigset_t all;
        sigfillset(&all);
        pthread_sigmask(SIG_BLOCK, &all, nullptr);
    }
    worker.tid.store(static_cast<long>(::gettid()));
    long i = 0;
    while (!stopping.load(std::memory_order_relaxed)) {
        const long x = i++ & 0xFFFF;
        const long result = drained_target(x);
        if (result == 3 * x + 1) {
            worker.original.fetch_add(1, std::memory_order_relaxed);
        } else if (result == 3 * x + 1 + shift) {
            worker.replaced.fetch_add(1, std::memory_order_relaxed);
        } else {
            worker.wrong.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

// Waits until every worker has made `more` further calls of the kind counted
// by `counter`, and returns false when that takes longer than ten seconds.
bool waitFor(std::vector<Worker>& workers, std::atomic<long> Worker::*counter, const long more)
{
    std::vector<long> start;
    for (Worker& worker : workers) {
        start.push_back((worker.*counter).load());
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
    for (;;) {
        bool all = true;
        for (std::size_t index = 0; index < workers.size(); ++index) {
            all = all && (workers[index].*counter).load() - start[index] >= more;
        }
        if (all) {
            return true;
        }
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
}

QJsonObject entryFor(const void* function)
{
    const QString symbol = runtime_agent::PatchService::symbolAt(function);
    for (const QJsonValue& value : runtime_agent::PatchService::instance().entries()) {
        if (value.toObject().value(QStringLiteral("symbol")).toString() == symbol) {
            return value.toObject();
        }
    }
    return {};
}

// Only this test calls the two fixture functions, and it calls them on the
// thread that binds them. The coverage manifest written by this function
// records that claim about their callers with the strength "declared"
// (callerExecutionDomain).
void testOpeningCall(runtime_agent::PatchService& service)
{
    const QString build = runtime_agent::hostBuildId();
    const QString path = runtime_agent::coverageManifestPath(build);
    const QJsonObject report{{"coverage", "complete"}, {"callerExecutionDomain", QJsonObject{
        {"strength", "declared"}, {"authorizesRequestBoundary", true}}}};
    const QJsonObject document{{"buildId", build}, {"targets", QJsonObject{
        {"prepared_opening_call", report}, {"raw_opening_call", report}}}};
    QFile manifest(path);
    const bool wrote = !build.isEmpty() && QDir().mkpath(QFileInfo(path).absolutePath())
        && manifest.open(QIODevice::WriteOnly | QIODevice::NewOnly)
        && manifest.write(QJsonDocument(document).toJson()) > 0;
    check(wrote, QStringLiteral("wrote coverage evidence for the two fixture entries"));
    manifest.close();
    if (!wrote) return;

    auto* const prepared = reinterpret_cast<void*>(&prepared_opening_call);
    auto* const raw = reinterpret_cast<void*>(&raw_opening_call);
    runtime_agent::PatchSite site;
    std::string why;
    const bool resolved = runtime_agent::resolvePatchSite(prepared, runtime_agent::patchAreaBytes, site, why);
    check(resolved, QStringLiteral("the compiler reserved a patch area: %1").arg(QString::fromStdString(why)));
    if (resolved) {
        const auto* const body = static_cast<const char*>(site.patchAddress) + site.availableBytes;
        const QByteArray before(body, 10);
        check(static_cast<unsigned char>(before[0]) == 0xE8 && prepared_opening_call(3) == 10,
              QStringLiteral("the body begins with CALL after the reserved area"));
        std::vector<runtime_agent::PatchBinding> out;
        std::size_t failed = 0;
        QString error;
        const auto code = service.bind({{prepared, reinterpret_cast<void*>(&targetReplacement)}}, 42,
            false, out, failed, error, [](const auto& bound) {
                targetOriginal.store(reinterpret_cast<Function>(bound[0].original));
            });
        check(code == RUNTIME_AGENT_PATCH_OK, QStringLiteral("bind with complete coverage: %1").arg(error));
        if (code == RUNTIME_AGENT_PATCH_OK) {
            check(prepared_opening_call(3) == 10 + shift && QByteArray(body, 10) == before,
                  QStringLiteral("the replacement calls the original and leaves CALL and its return site untouched"));
            check(service.unbind({out[0].id}, 42, error) == RUNTIME_AGENT_PATCH_OK && prepared_opening_call(3) == 10,
                  QStringLiteral("release selects the original again"));
        }
        const auto rawCode = service.bind({{raw, reinterpret_cast<void*>(&targetReplacement)}}, 42, false, out, failed, error);
        check(rawCode == RUNTIME_AGENT_PATCH_BIND_TARGET_UNPATCHABLE && error.contains(QStringLiteral("return address"))
              && entryFor(raw).isEmpty() && raw_opening_call(3) == 10,
              QStringLiteral("unprepared opening CALL is refused without a write: %1").arg(error));
    }
    check(manifest.remove(), QStringLiteral("removed the fixture coverage manifest"));
}

extern "C" std::atomic<int> qtra_selection_test_phase;
extern "C" std::atomic<int> qtra_selection_test_arrived;

using Tags = std::pair<long, long>;

long oldSelection(long) { return 101; }
long newSelection(long) { return 202; }

Function readSecond = drained_partner;

Tags readSelectionOnWorker()
{
    Tags tags;
    std::thread([&] { tags = {drained_target(1), readSecond(1)}; }).join();
    return tags;
}

int selectionSteps = 0;
Tags pausedSelection;
Tags committedSelection;
std::thread delayedReader;
long delayedResult;
int delayedPhase = 0;

void checkSelection(const Tags observed, const Tags expected, const QString& when)
{
    check(observed == expected, QStringLiteral("%1: expected (%2, %3), read (%4, %5)")
        .arg(when).arg(expected.first).arg(expected.second).arg(observed.first).arg(observed.second));
}

void testSetVisibility(runtime_agent::PatchService& service, void* first, void* second)
{
    std::printf("which generations calls see around publication of one set\n");
    std::vector<runtime_agent::PatchBinding> oldBindings;
    std::vector<runtime_agent::PatchBinding> newBindings;
    std::size_t failed = 0;
    QString error;
    const auto bind = [&](const Function replacement, auto& bindings) {
        return service.bind({{first, reinterpret_cast<void*>(replacement)},
                             {second, reinterpret_cast<void*>(replacement)}},
                            42, true, bindings, failed, error);
    };
    auto code = bind(&oldSelection, oldBindings);
    check(code == RUNTIME_AGENT_PATCH_OK, QStringLiteral("select old generation: %1").arg(error));
    if (code != RUNTIME_AGENT_PATCH_OK) {
        return;
    }
    checkSelection(readSelectionOnWorker(), {101, 101}, QStringLiteral("before bind"));
    // With selectionSteps at 1, the publication calls
    // observeSelectionStepForTest after it stages the first function of the
    // set and again after it commits the epoch. Each time, the hook calls both
    // functions on a worker thread and waits for that thread to finish, so
    // both calls see the publication at the same step.
    selectionSteps = 1;
    code = bind(&newSelection, newBindings);
    selectionSteps = 0;
    checkSelection(committedSelection, {202, 202}, QStringLiteral("bind paused after publication, before direct slots resume"));
    check(code == RUNTIME_AGENT_PATCH_OK, QStringLiteral("bind new generation: %1").arg(error));
    if (code != RUNTIME_AGENT_PATCH_OK) {
        return;
    }
    checkSelection(pausedSelection, {101, 101}, QStringLiteral("bind paused before publication"));
    checkSelection(readSelectionOnWorker(), {202, 202}, QStringLiteral("after bind"));
    code = service.unbind({newBindings[0].id, 999999}, 42, error);
    check(code == RUNTIME_AGENT_PATCH_UNBIND_NOT_LIVE, QStringLiteral("unknown release member refused"));
    checkSelection(readSelectionOnWorker(), {202, 202}, QStringLiteral("after refused release"));
    selectionSteps = 1;
    code = service.unbind({newBindings[0].id, newBindings[1].id}, 42, error);
    selectionSteps = 0;
    checkSelection(committedSelection, {101, 101}, QStringLiteral("release paused after publication, before direct slots resume"));
    check(code == RUNTIME_AGENT_PATCH_OK, QStringLiteral("release new generation: %1").arg(error));
    checkSelection(pausedSelection, {202, 202}, QStringLiteral("release paused before publication"));
    checkSelection(readSelectionOnWorker(), {101, 101}, QStringLiteral("after release"));
    for (const int phase : {1, 2}) {
        qtra_selection_test_arrived.store(0);
        delayedPhase = phase;
        const auto bindNew = bind(&newSelection, newBindings);
        delayedPhase = 0;
        const bool reached = qtra_selection_test_arrived.load() == phase;
        // The stopped reader has read the site's version. The release and the
        // bind below are two more publications, so the bind writes the bank of
        // that version again.
        std::vector<std::uint64_t> ids;
        if (bindNew == RUNTIME_AGENT_PATCH_OK) ids = {newBindings[0].id, newBindings[1].id};
        if (phase == 2) {
            // In phase 2 the stopped reader has already chosen the old
            // generation's replacement. Release the old generation too.
            ids.insert(ids.end(), {oldBindings[0].id, oldBindings[1].id});
            oldBindings.clear();
        }
        const auto released = bindNew == RUNTIME_AGENT_PATCH_OK
            ? service.unbind(ids, 42, error) : RUNTIME_AGENT_PATCH_UNBIND_REFUSED;
        const auto rebound = bind(&newSelection, newBindings);
        qtra_selection_test_phase.store(0);
        if (delayedReader.joinable()) delayedReader.join();
        check(reached && released == RUNTIME_AGENT_PATCH_OK && rebound == RUNTIME_AGENT_PATCH_OK
              && delayedResult == (phase == 1 ? 202 : 101),
              QStringLiteral("delayed selector %1: a stale bank is retried or an already selected destination stays callable")
                  .arg(phase));
        if (rebound == RUNTIME_AGENT_PATCH_OK)
            check(service.unbind({newBindings[0].id, newBindings[1].id}, 42, error) == RUNTIME_AGENT_PATCH_OK,
                  QStringLiteral("release delayed reader's replacement: %1").arg(error));
    }
    checkSelection(readSelectionOnWorker(), {4, 37}, QStringLiteral("after releasing both generations"));
}

void testMixedGatewayPublication(runtime_agent::PatchService& service, void* first)
{
    auto* const trapped = reinterpret_cast<void*>(trap_many_table[4]);
    std::vector<runtime_agent::PatchBinding> entry;
    runtime_agent::PatchBinding trap;
    std::size_t failed = 0;
    QString error;
    const bool bound = service.bind({{first, reinterpret_cast<void*>(&newSelection)}}, 42, true,
                                    entry, failed, error) == RUNTIME_AGENT_PATCH_OK
        && service.bindTrap(trapped, reinterpret_cast<void*>(&oldSelection), 42,
                            RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE, trap, error) == RUNTIME_AGENT_PATCH_OK;
    check(bound, QStringLiteral("bind an entry and a trap for mixed publication: %1").arg(error));
    if (!bound) return;
    readSecond = trap_many_table[4];
    selectionSteps = 1;
    std::vector<std::uint64_t> released;
    const auto code = service.release({entry[0].id, trap.id}, false, released, error, true);
    selectionSteps = 0;
    readSecond = drained_partner;
    check(code == RUNTIME_AGENT_PATCH_OK && released.size() == 2,
          QStringLiteral("atomically release the mixed gateway set: %1").arg(error));
    checkSelection(pausedSelection, {202, 101}, QStringLiteral("entry and trap before publication"));
    checkSelection(committedSelection, {4, 1}, QStringLiteral("entry and trap after publication"));
}

} // namespace

namespace runtime_agent {
void observeSelectionStepForTest(bool committed)
{
    if (selectionSteps == 1 && !committed) {
        selectionSteps = 2;
        pausedSelection = readSelectionOnWorker();
    } else if (selectionSteps == 2 && committed) {
        selectionSteps = 0;
        committedSelection = readSelectionOnWorker();
    }
    if (delayedPhase && !committed && !delayedReader.joinable()) {
        qtra_selection_test_phase.store(delayedPhase);
        delayedReader = std::thread([] { delayedResult = drained_target(1); });
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        while (qtra_selection_test_arrived.load() != delayedPhase && std::chrono::steady_clock::now() < end)
            std::this_thread::yield();
    }
}
} // namespace runtime_agent

int main(int argc, char** argv)
{
    QCoreApplication application(argc, argv);
    runtime_agent::PatchService& service = runtime_agent::PatchService::instance();
    auto* const target = reinterpret_cast<void*>(&drained_target);
    auto* const partner = reinterpret_cast<void*>(&drained_partner);
    auto* const oneByte = reinterpret_cast<void*>(&one_byte_first);

    testOpeningCall(service);

    std::printf("a function whose first instruction is one byte is refused, and why\n");
    {
        std::vector<runtime_agent::PatchBinding> out;
        std::size_t failed = 0;
        QString error;
        const std::int32_t code = service.bind(
            {{oneByte, reinterpret_cast<void*>(&oneByteReplacement)}}, 7, true, out, failed,
            error);
        check(code == RUNTIME_AGENT_PATCH_BIND_REFUSED, QStringLiteral("refused: %1").arg(code));
        check(error.contains(QStringLiteral("one byte long")), error);
        check(entryFor(oneByte).isEmpty(), QStringLiteral("and its entry was not written"));
    }

    std::printf("a replacement bound and released while six threads call the target\n");
    std::vector<Worker> workers(6);
    std::vector<std::thread> threads;
    for (std::size_t index = 0; index < workers.size(); ++index) {
        workers[index].blocksSignals = index % 2 == 0;
        threads.emplace_back(work, std::ref(workers[index]), workers[index].blocksSignals);
    }
    check(waitFor(workers, &Worker::original, 1000),
          QStringLiteral("every worker runs the original first"));

    std::vector<runtime_agent::PatchBinding> bound;
    {
        std::size_t failed = 0;
        QString error;
        const std::int32_t code = service.bind(
            {{target, reinterpret_cast<void*>(&targetReplacement)}}, 7, true, bound, failed, error,
            [](const std::vector<runtime_agent::PatchBinding>& prepared) {
                targetOriginal.store(reinterpret_cast<Function>(prepared[0].original),
                                     std::memory_order_release);
            });
        check(code == RUNTIME_AGENT_PATCH_OK, QStringLiteral("bound: %1 %2").arg(code).arg(error));
        const QJsonObject entry = entryFor(target);
        const QJsonObject admitted = entry.value(QStringLiteral("installedUnder")).toObject();
        check(admitted.value(QStringLiteral("provider")).toString()
                  == QStringLiteral("spin-and-drain")
                  && admitted.value(QStringLiteral("basis")).toString()
                         == QStringLiteral("drained"),
              QStringLiteral("the entry was written by spin-and-drain, without a claim about "
                             "callers: %1")
                  .arg(admitted.value(QStringLiteral("provider")).toString()));
        check(entry.value(QStringLiteral("threadsAtInstall")).toInt() >= 7,
              QStringLiteral("with %1 threads in the process")
                  .arg(entry.value(QStringLiteral("threadsAtInstall")).toInt()));
        // The entry's write record gives the thread cleared last by the drain
        // and the rule that cleared it, so when arriving threads are held for
        // a long time, the record identifies the thread that took up that time.
        const QJsonObject cleared = entry.value(QStringLiteral("write"))
                                        .toObject()
                                        .value(QStringLiteral("lastCleared"))
                                        .toObject();
        const QString rule = cleared.value(QStringLiteral("rule")).toString();
        check(cleared.value(QStringLiteral("tid")).toInt() > 0
                  && (rule == QStringLiteral("outside") || rule == QStringLiteral("ran")
                      || rule == QStringLiteral("exited"))
                  && cleared.value(QStringLiteral("sweeps")).toInteger() >= 1
                  && cleared.value(QStringLiteral("atMicroseconds")).toInteger()
                         <= entry.value(QStringLiteral("write"))
                                .toObject()
                                .value(QStringLiteral("drainedMicroseconds"))
                                .toInteger(),
              QStringLiteral("the write reports the thread awaited last: %1")
                  .arg(QString::fromUtf8(QJsonDocument(cleared).toJson(QJsonDocument::Compact))));
    }
    check(waitFor(workers, &Worker::replaced, 1000),
          QStringLiteral("every worker then runs the replacement, and the replacement calls the original"));
    {
        QString error;
        check(service.unbind({bound.front().id}, 7, error) == RUNTIME_AGENT_PATCH_OK,
              QStringLiteral("released: %1").arg(error));
        check(entryFor(target).value(QStringLiteral("state")).toString()
                  == QStringLiteral("original"),
              QStringLiteral("and the entry selects the original again"));
    }
    check(waitFor(workers, &Worker::original, 1000),
          QStringLiteral("every worker runs the original again"));

    std::printf("a set is bound whole or not at all\n");
    {
        std::vector<runtime_agent::PatchBinding> out;
        std::size_t failed = 0;
        QString error;
        const std::int32_t code = service.bind(
            {{target, reinterpret_cast<void*>(&targetReplacement)},
             {oneByte, reinterpret_cast<void*>(&oneByteReplacement)}},
            7, true, out, failed, error);
        check(code == RUNTIME_AGENT_PATCH_BIND_REFUSED && failed == 1,
              QStringLiteral("the set is refused at its second member: %1 %2").arg(code).arg(failed));
        check(entryFor(target).value(QStringLiteral("state")).toString()
                  == QStringLiteral("original"),
              QStringLiteral("and its first member is not selected"));
        check(waitFor(workers, &Worker::original, 1000),
              QStringLiteral("so the workers keep running the original"));
    }
    std::vector<runtime_agent::PatchBinding> pair;
    {
        std::size_t failed = 0;
        QString error;
        const std::int32_t code = service.bind(
            {{target, reinterpret_cast<void*>(&targetReplacement)},
             {partner, reinterpret_cast<void*>(&partnerReplacement)}},
            9, true, pair, failed, error,
            [](const std::vector<runtime_agent::PatchBinding>& prepared) {
                targetOriginal.store(reinterpret_cast<Function>(prepared[0].original));
                partnerOriginal.store(reinterpret_cast<Function>(prepared[1].original));
            });
        check(code == RUNTIME_AGENT_PATCH_OK, QStringLiteral("a set of two is bound: %1").arg(error));
        check(drained_partner(1) == 37 + shift && drained_target(1) == 4 + shift,
              QStringLiteral("and both members are selected"));
        check(waitFor(workers, &Worker::replaced, 1000),
              QStringLiteral("and the workers reach the replacement"));
    }
    {
        QString error;
        std::int32_t code = service.unbind({pair[0].id, 999999}, 9, error);
        check(code == RUNTIME_AGENT_PATCH_UNBIND_NOT_LIVE,
              QStringLiteral("releasing a set with an unknown member is refused: %1").arg(error));
        check(drained_target(1) == 4 + shift,
              QStringLiteral("and keeps every binding in it"));
        code = service.unbind({pair[0].id, pair[1].id}, 8, error);
        check(code == RUNTIME_AGENT_PATCH_UNBIND_WRONG_OWNER,
              QStringLiteral("so is releasing another module's set: %1").arg(error));
        error.clear();
        code = service.unbind({pair[0].id, pair[1].id}, 9, error);
        check(code == RUNTIME_AGENT_PATCH_OK,
              QStringLiteral("its owner releases it%1").arg(error.isEmpty() ? QString()
                                                                         : ": " + error));
        check(drained_partner(1) == 37 && drained_target(1) == 4,
              QStringLiteral("and both run as before"));
    }

    std::printf("a static function, known only to the .symtab, is bound, counted and released\n");
    {
        auto* const local = reinterpret_cast<void*>(&local_target);
        runtime_agent::FunctionSymbol found;
        std::string why;
        runtime_agent::FunctionQuery query;
        query.name = "local_target";
        check(runtime_agent::resolveFunction(query, found, why) && found.entry == local
                  && found.table == ".symtab",
              QStringLiteral("resolved by name from the .symtab: %1").arg(QString::fromStdString(why)));
        check(std::find(found.clones.begin(), found.clones.end(), "local_target.constprop.0")
                  != found.clones.end()
                  && std::find(found.clones.begin(), found.clones.end(), "local_target.cold")
                         == found.clones.end(),
              QStringLiteral("its copy is listed as a clone and its cold part is not (%1 clones)")
                  .arg(found.clones.size()));
        check(service.coverageFor(local).reason.contains(QStringLiteral("local_target.constprop.0")),
              QStringLiteral("and the coverage decision refers to the copy: %1")
                  .arg(service.coverageFor(local).reason));
        unsigned char before[16];
        std::memcpy(before, local, sizeof before);
        std::vector<runtime_agent::PatchBinding> out;
        std::size_t failed = 0;
        QString error;
        const std::int32_t code = service.bind(
            {{local, reinterpret_cast<void*>(&localReplacement)}}, 11, true, out, failed, error,
            [](const std::vector<runtime_agent::PatchBinding>& prepared) {
                localOriginal.store(reinterpret_cast<Function>(prepared[0].original));
            });
        check(code == RUNTIME_AGENT_PATCH_OK, QStringLiteral("bound: %1 %2").arg(code).arg(error));
        const QJsonObject entry = entryFor(local);
        check(entry.value(QStringLiteral("symbol")).toString() == QStringLiteral("local_target")
                  && entry.value(QStringLiteral("symbolTable")).toString() == QStringLiteral(".symtab")
                  && !entry.value(QStringLiteral("symbolsReadBy")).toString().isEmpty()
                  && entry.value(QStringLiteral("clones")).toArray().contains(
                      QStringLiteral("local_target.constprop.0")),
              QStringLiteral("its entry is listed with its .symtab name, how its file was read and "
                             "its clone: %1")
                  .arg(QString::fromUtf8(QJsonDocument(entry).toJson(QJsonDocument::Compact))));
        check(local_target(1) == 23 && local_target(2) == 25 && localCalls.load() == 2,
              QStringLiteral("each call passes through the replacement and answers as before (%1 calls)")
                  .arg(localCalls.load()));
        std::vector<std::uint64_t> released;
        error.clear();
        check(service.release({out.front().id}, true, released, error) == RUNTIME_AGENT_PATCH_OK
                  && error.isEmpty(),
              QStringLiteral("released with removeGateways: %1").arg(error));
        check(std::memcmp(before, local, sizeof before) == 0 && entryFor(local).isEmpty(),
              QStringLiteral("and its own bytes are back"));
        check(local_target(1) == 23 && localCalls.load() == 2,
              QStringLiteral("so a call no longer passes through the replacement"));
    }

    std::printf("a direct jump in the opening bytes is re-encoded in the copy\n");
    {
        auto* const target = reinterpret_cast<void*>(&branch_first);
        unsigned char before[16];
        std::memcpy(before, target, sizeof before);
        runtime_agent::ProloguePlan plan;
        std::string why;
        check(runtime_agent::planPrologueRelocation(target, plan, why) && plan.rewroteBranches,
              QStringLiteral("the planner takes the short js and marks it rewritten: %1")
                  .arg(QString::fromStdString(why)));
        localCalls.store(0);
        std::vector<runtime_agent::PatchBinding> out;
        std::size_t failed = 0;
        QString error;
        const std::int32_t code = service.bind(
            {{target, reinterpret_cast<void*>(&localReplacement)}}, 11, true, out, failed, error,
            [](const std::vector<runtime_agent::PatchBinding>& prepared) {
                localOriginal.store(reinterpret_cast<Function>(prepared[0].original));
            });
        check(code == RUNTIME_AGENT_PATCH_OK, QStringLiteral("bound: %1 %2").arg(code).arg(error));
        check(branch_first(5) == 14 && branch_first(-3) == -1 && localCalls.load() == 2,
              QStringLiteral("both ways of the branch answer as before through the copy (%1 calls)")
                  .arg(localCalls.load()));
        std::vector<std::uint64_t> released;
        error.clear();
        check(service.release({out.front().id}, true, released, error) == RUNTIME_AGENT_PATCH_OK
                  && std::memcmp(before, target, sizeof before) == 0,
              QStringLiteral("released, and its own bytes are back: %1").arg(error));
    }

    std::printf("a function the jump redirect refuses is redirected by a trap gateway\n");
    {
        auto* const target = reinterpret_cast<void*>(&one_byte_first);
        unsigned char before[16];
        std::memcpy(before, target, sizeof before);
        runtime_agent::PatchBinding bound;
        QString error;
        // Three of the workers block every signal, as Mesa's threads do. So
        // without the caller's statement that only the binding thread enters
        // the function (RUNTIME_AGENT_PATCH_ENTERED_ONLY_ON_BINDING_THREAD),
        // the bind refuses to write the INT3.
        std::int32_t code = service.bindTrap(
            target, reinterpret_cast<void*>(&oneByteReplacement), 17,
            RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE, bound, error);
        bool everyBlockerNamed = true;
        for (const Worker& worker : workers) {
            if (worker.blocksSignals) {
                everyBlockerNamed = everyBlockerNamed
                    && error.contains(QStringLiteral("%1 (").arg(worker.tid.load()));
            }
        }
        check(code == RUNTIME_AGENT_PATCH_BIND_TARGET_UNPATCHABLE
                  && std::memcmp(before, target, sizeof before) == 0
                  && error.contains(QStringLiteral("block SIGTRAP")) && everyBlockerNamed
                  && error.contains(QStringLiteral("RUNTIME_AGENT_PATCH_ENTERED_ONLY_ON_BINDING_THREAD")),
              QStringLiteral("refused while threads block SIGTRAP, with each blocking thread and the "
                             "remedy in the refusal, and the entry unwritten: %1")
                  .arg(error));
        error.clear();
        const std::uint64_t trapsBefore = runtime_agent::trapGatewayTotals().trapsTaken;
        code = service.bindTrap(
            target, reinterpret_cast<void*>(&oneByteReplacement), 17,
            RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE | RUNTIME_AGENT_PATCH_ENTERED_ONLY_ON_BINDING_THREAD,
            bound, error, [](const runtime_agent::PatchBinding& prepared) {
                oneByteOriginal.store(reinterpret_cast<Function>(prepared.original));
            });
        check(code == RUNTIME_AGENT_PATCH_OK && static_cast<unsigned char*>(target)[0] == 0xCC,
              QStringLiteral("bound by one INT3 over its one-byte first instruction, on the "
                             "statement that only this thread enters it: %1")
                  .arg(error));
        check(one_byte_first(2) == 7 + shift && runtime_agent::trapGatewayTotals().trapsTaken > trapsBefore,
              QStringLiteral("a call traps, runs the replacement, and the replacement reaches the "
                             "original through the moved push"));
        bool listed = false;
        QJsonObject installedOn;
        for (const QJsonValue& item : service.entries()) {
            if (item.toObject().value(QStringLiteral("kind")) == QStringLiteral("trap")
                && item.toObject().value(QStringLiteral("selectedBinding")).toString()
                       == QString::number(bound.id)) {
                listed = true;
                installedOn = item.toObject().value(QStringLiteral("installedOn")).toObject();
            }
        }
        check(listed, QStringLiteral("the trap is listed with its binding"));
        int blockersListed = 0;
        for (const QJsonValue& thread : installedOn.value(QStringLiteral("threadsBlockingSigtrap")).toArray()) {
            for (const Worker& worker : workers) {
                blockersListed += worker.blocksSignals
                        && thread.toObject().value(QStringLiteral("tid")).toInteger() == worker.tid.load()
                    ? 1 : 0;
            }
        }
        check(installedOn.value(QStringLiteral("basis")).toString() == QStringLiteral("the caller's statement")
                  && blockersListed == 3,
              QStringLiteral("the listing says the INT3 was written on the caller's statement, and "
                             "lists the three threads that blocked SIGTRAP at that time"));
        std::vector<std::uint64_t> released;
        error.clear();
        check(service.release({bound.id}, true, released, error) == RUNTIME_AGENT_PATCH_OK
                  && std::memcmp(before, target, sizeof before) == 0 && one_byte_first(2) == 7,
              QStringLiteral("released with its byte put back, and the function answers as before: %1")
                  .arg(error));
    }

    std::printf("a trap gateway refuses a loop back to the first instruction, and an indirect "
                "jump unless the caller accepts it\n");
    {
        const std::uint32_t flags =
            RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE | RUNTIME_AGENT_PATCH_ENTERED_ONLY_ON_BINDING_THREAD;
        auto* const loop = reinterpret_cast<void*>(&trap_loop_head);
        unsigned char loopBefore[16];
        std::memcpy(loopBefore, loop, sizeof loopBefore);
        runtime_agent::PatchBinding bound;
        QString error;
        std::int32_t code = service.bindTrap(loop, reinterpret_cast<void*>(&indirectReplacement), 17,
                                             flags, bound, error);
        check(code == RUNTIME_AGENT_PATCH_BIND_TARGET_UNPATCHABLE
                  && error.contains(QStringLiteral("jumps back to the first instruction"))
                  && std::memcmp(loopBefore, loop, sizeof loopBefore) == 0,
              QStringLiteral("a function whose loop returns to its first instruction is refused, "
                             "and the entry is not written: %1")
                  .arg(error));

        auto* const target = reinterpret_cast<void*>(&trap_indirect);
        unsigned char before[16];
        std::memcpy(before, target, sizeof before);
        error.clear();
        code = service.bindTrap(target, reinterpret_cast<void*>(&indirectReplacement), 17, flags,
                                bound, error);
        check(code == RUNTIME_AGENT_PATCH_BIND_TARGET_UNPATCHABLE
                  && error.contains(QStringLiteral("RUNTIME_AGENT_PATCH_ACCEPT_INDIRECT_JUMPS"))
                  && std::memcmp(before, target, sizeof before) == 0,
              QStringLiteral("a body with an indirect jump is refused without the caller's "
                             "acceptance, and the refusal mentions the jump: %1")
                  .arg(error));
        error.clear();
        code = service.bindTrap(target, reinterpret_cast<void*>(&indirectReplacement), 17,
                                flags | RUNTIME_AGENT_PATCH_ACCEPT_INDIRECT_JUMPS, bound, error,
                                [](const runtime_agent::PatchBinding& prepared) {
                                    indirectOriginal.store(reinterpret_cast<Function>(prepared.original));
                                });
        check(code == RUNTIME_AGENT_PATCH_OK && trap_indirect(2) == 5 + shift,
              QStringLiteral("and bound with it, running the replacement: %1").arg(error));
        qint64 accepted = -1;
        for (const QJsonValue& item : service.entries()) {
            if (item.toObject().value(QStringLiteral("selectedBinding")).toString()
                == QString::number(bound.id)) {
                accepted = item.toObject()
                               .value(QStringLiteral("installedOn"))
                               .toObject()
                               .value(QStringLiteral("indirectJumpsAccepted"))
                               .toInteger(-1);
            }
        }
        check(accepted == 1, QStringLiteral("the listing shows the one indirect jump accepted (%1)")
                                 .arg(accepted));
        std::vector<std::uint64_t> released;
        error.clear();
        check(service.release({bound.id}, true, released, error) == RUNTIME_AGENT_PATCH_OK
                  && std::memcmp(before, target, sizeof before) == 0 && trap_indirect(2) == 5,
              QStringLiteral("released with its byte put back: %1").arg(error));
    }

    std::printf("each trap site counts its own traps, and the listing reports SIGTRAP's action\n");
    {
        const std::uint32_t flags =
            RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE | RUNTIME_AGENT_PATCH_ENTERED_ONLY_ON_BINDING_THREAD;
        const runtime_agent::TrapGatewayTotals before = runtime_agent::trapGatewayTotals();
        runtime_agent::PatchBinding bound[2];
        QString error;
        const std::int32_t first = service.bindTrap(
            reinterpret_cast<void*>(trap_many_table[0]), reinterpret_cast<void*>(&manyReplacement0), 17,
            flags, bound[0], error, [](const runtime_agent::PatchBinding& prepared) {
                manyOriginal[0].store(reinterpret_cast<Function>(prepared.original));
            });
        const std::int32_t second = service.bindTrap(
            reinterpret_cast<void*>(trap_many_table[1]), reinterpret_cast<void*>(&manyReplacement1), 17,
            flags, bound[1], error, [](const runtime_agent::PatchBinding& prepared) {
                manyOriginal[1].store(reinterpret_cast<Function>(prepared.original));
            });
        check(first == RUNTIME_AGENT_PATCH_OK && second == RUNTIME_AGENT_PATCH_OK,
              QStringLiteral("two functions bound by trap gateways: %1").arg(error));
        const bool answered = trap_many_table[0](1) == 1 + shift && trap_many_table[0](2) == 2 + shift
            && trap_many_table[0](3) == 3 + shift && trap_many_table[1](4) == 4 + shift;
        const QJsonObject thrice = trapListing(service, bound[0].id);
        const QJsonObject once = trapListing(service, bound[1].id);
        const runtime_agent::TrapGatewayTotals after = runtime_agent::trapGatewayTotals();
        check(answered && thrice.value(QStringLiteral("trapsTaken")).toInteger() == 3
                  && once.value(QStringLiteral("trapsTaken")).toInteger() == 1
                  && after.trapsTaken == before.trapsTaken + 4 && after.sites == before.sites + 2,
              QStringLiteral("three calls of one and one of the other are listed as 3 and 1 traps, "
                             "and the process total, the sum of the sites, rose by 4 (%1 and %2, "
                             "total %3 from %4)")
                  .arg(thrice.value(QStringLiteral("trapsTaken")).toInteger())
                  .arg(once.value(QStringLiteral("trapsTaken")).toInteger())
                  .arg(after.trapsTaken)
                  .arg(before.trapsTaken));
        check(runtime_agent::sigtrapAction() == "gateways" && after.handlerInstalled
                  && thrice.value(QStringLiteral("sigtrapAction")).toString() == QStringLiteral("gateways")
                  && !thrice.contains(QStringLiteral("callOutcome")),
              QStringLiteral("SIGTRAP's action is the gateways' handler, and the entry says so"));

        // Another handler takes SIGTRAP over. The test does not call a trapped
        // function until the gateways' handler is back.
        struct sigaction other {};
        other.sa_sigaction = &otherTrapHandler;
        other.sa_flags = SA_SIGINFO;
        sigemptyset(&other.sa_mask);
        struct sigaction kept {};
        const bool displaced = ::sigaction(SIGTRAP, &other, &kept) == 0;
        const QJsonObject seen = trapListing(service, bound[0].id);
        const runtime_agent::TrapGatewayTotals displacedTotals = runtime_agent::trapGatewayTotals();
        const bool restored = ::sigaction(SIGTRAP, &kept, nullptr) == 0;
        check(displaced && restored && seen.value(QStringLiteral("sigtrapAction")).toString() == QStringLiteral("other")
                  && seen.value(QStringLiteral("callOutcome")).toString().contains(QStringLiteral("another SIGTRAP handler"))
                  && displacedTotals.sigtrapAction == "other",
              QStringLiteral("a handler installed over the gateways' is reported, with the outcome of a "
                             "call at that point: %1")
                  .arg(seen.value(QStringLiteral("callOutcome")).toString()));
        check(runtime_agent::sigtrapAction() == "gateways",
              QStringLiteral("and the gateways' handler is the action again once it is put back"));

        std::vector<std::uint64_t> released;
        error.clear();
        check(service.release({bound[0].id, bound[1].id}, true, released, error) == RUNTIME_AGENT_PATCH_OK
                  && trap_many_table[0](5) == 5 && trap_many_table[1](6) == 6,
              QStringLiteral("both released with their bytes back: %1").arg(error));
    }

    std::printf("an operator's release by entry reaches a trap entry\n");
    {
        const std::uint32_t flags =
            RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE | RUNTIME_AGENT_PATCH_ENTERED_ONLY_ON_BINDING_THREAD;
        auto* const target = reinterpret_cast<void*>(trap_many_table[2]);
        unsigned char before[4];
        std::memcpy(before, target, sizeof before);
        runtime_agent::PatchBinding lower;
        runtime_agent::PatchBinding upper;
        QString error;
        const bool stacked =
            service.bindTrap(target, reinterpret_cast<void*>(&manyReplacement0), 17, flags, lower, error,
                             [](const runtime_agent::PatchBinding& prepared) {
                                 manyOriginal[0].store(reinterpret_cast<Function>(prepared.original));
                             }) == RUNTIME_AGENT_PATCH_OK
            && service.bindTrap(target, reinterpret_cast<void*>(&manyReplacement1), 18, flags, upper, error,
                                [](const runtime_agent::PatchBinding& prepared) {
                                    manyOriginal[1].store(reinterpret_cast<Function>(prepared.previous));
                                }) == RUNTIME_AGENT_PATCH_OK;
        // The upper replacement calls the lower one through its previous. Its
        // original is the function's own code, as it is for a jump binding.
        check(stacked && trap_many_table[2](1) == 1 + 2 * shift
                  && upper.original == lower.original && upper.previous != upper.original,
              QStringLiteral("two bindings stacked on one trap entry: %1").arg(error));
        std::vector<std::uint64_t> released;
        error.clear();
        const std::int32_t both = service.releaseEntry(target, true, released, error);
        check(both == RUNTIME_AGENT_PATCH_OK && released == std::vector<std::uint64_t>{upper.id, lower.id}
                  && std::memcmp(before, target, sizeof before) == 0 && trap_many_table[2](1) == 1,
              QStringLiteral("released by entry, newest first, with the byte back: %1").arg(error));

        error.clear();
        const bool once = service.bindTrap(target, reinterpret_cast<void*>(&manyReplacement0), 17, flags,
                                           lower, error, [](const runtime_agent::PatchBinding& prepared) {
                                               manyOriginal[0].store(
                                                   reinterpret_cast<Function>(prepared.original));
                                           }) == RUNTIME_AGENT_PATCH_OK
            && service.release({lower.id}, false, released, error) == RUNTIME_AGENT_PATCH_OK;
        check(once && static_cast<unsigned char*>(target)[0] == 0xCC && trap_many_table[2](1) == 1,
              QStringLiteral("a binding released without removeGateways leaves the byte trapping "
                             "into the original: %1")
                  .arg(error));
        error.clear();
        const std::int32_t kept = service.releaseEntry(target, false, released, error);
        check(kept == RUNTIME_AGENT_PATCH_UNBIND_NOT_LIVE && static_cast<unsigned char*>(target)[0] == 0xCC,
              QStringLiteral("by entry without removeGateways, the entry is left without a binding and the byte stays: %1")
                  .arg(error));
        error.clear();
        const std::int32_t removed = service.releaseEntry(target, true, released, error);
        check(removed == RUNTIME_AGENT_PATCH_OK && released.empty()
                  && std::memcmp(before, target, sizeof before) == 0,
              QStringLiteral("and with removeGateways the byte goes back: %1").arg(error));
    }

    std::printf("a release of a mixed set is all or none, and trap bindings go in any order\n");
    {
        const std::uint32_t flags =
            RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE | RUNTIME_AGENT_PATCH_ENTERED_ONLY_ON_BINDING_THREAD;
        auto* const jumped = reinterpret_cast<void*>(&branch_first);
        auto* const trapped = reinterpret_cast<void*>(trap_many_table[3]);
        unsigned char jumpedBefore[16];
        unsigned char trappedBefore[4];
        std::memcpy(jumpedBefore, jumped, sizeof jumpedBefore);
        std::memcpy(trappedBefore, trapped, sizeof trappedBefore);
        std::vector<runtime_agent::PatchBinding> entry;
        std::size_t failed = 0;
        runtime_agent::PatchBinding lower;
        runtime_agent::PatchBinding middle;
        runtime_agent::PatchBinding upper;
        QString error;
        localCalls.store(0);
        const bool made =
            service.bind({{jumped, reinterpret_cast<void*>(&localReplacement)}}, 17, true, entry, failed, error,
                         [](const std::vector<runtime_agent::PatchBinding>& prepared) {
                             localOriginal.store(reinterpret_cast<Function>(prepared[0].original));
                         }) == RUNTIME_AGENT_PATCH_OK
            && service.bindTrap(trapped, reinterpret_cast<void*>(&manyReplacement0), 17, flags, lower, error,
                                [](const runtime_agent::PatchBinding& prepared) {
                                    manyOriginal[0].store(reinterpret_cast<Function>(prepared.original));
                                }) == RUNTIME_AGENT_PATCH_OK
            // Module 19's binding goes between the two trap bindings of
            // module 17.
            && service.bindTrap(trapped, reinterpret_cast<void*>(&manyReplacement1), 19, flags, middle, error,
                                [](const runtime_agent::PatchBinding& prepared) {
                                    manyOriginal[1].store(reinterpret_cast<Function>(prepared.original));
                                }) == RUNTIME_AGENT_PATCH_OK
            && service.bindTrap(trapped, reinterpret_cast<void*>(&manyReplacement0), 17, flags, upper, error)
                == RUNTIME_AGENT_PATCH_OK;
        check(made && branch_first(5) == 14 && localCalls.load() == 1 && trap_many_table[3](1) == 1 + shift,
              QStringLiteral("a jump binding and three stacked trap bindings, the middle one another "
                             "module's: %1")
                  .arg(error));

        // The service refuses the whole set when one of its ids is not live,
        // and every binding of the set stays in place.
        std::vector<std::uint64_t> released;
        error.clear();
        const std::int32_t refused =
            service.release({entry[0].id, lower.id, upper.id, 999999}, true, released, error);
        check(refused == RUNTIME_AGENT_PATCH_UNBIND_NOT_LIVE && released.empty()
                  && trapListing(service, upper.id).value(QStringLiteral("selectedBinding")).toString()
                         == QString::number(upper.id)
                  && branch_first(5) == 14 && localCalls.load() == 2,
              QStringLiteral("a set with an id that is not live keeps every binding: %1").arg(error));

        // Module 17's unbind of a set that contains module 19's binding is
        // refused before any binding of the set is released.
        error.clear();
        const std::int32_t foreign = service.unbind({entry[0].id, middle.id}, 17, error);
        check(foreign == RUNTIME_AGENT_PATCH_UNBIND_WRONG_OWNER && branch_first(5) == 14
                  && localCalls.load() == 3,
              QStringLiteral("an unbind that refers to another module's trap binding leaves every binding in place: %1")
                  .arg(error));

        // Release the lower trap binding first, while the two bindings above it
        // are live, and then module 17's other bindings. Module 19's middle
        // binding is then the selected one.
        error.clear();
        const std::int32_t first = service.release({lower.id}, false, released, error);
        check(first == RUNTIME_AGENT_PATCH_OK && trap_many_table[3](1) == 1 + shift,
              QStringLiteral("a trap binding below the newest one is released and the selection stays: %1").arg(error));
        error.clear();
        const std::int32_t rest = service.release({entry[0].id, upper.id}, false, released, error);
        const QJsonObject listed = trapListing(service, middle.id);
        check(rest == RUNTIME_AGENT_PATCH_OK && branch_first(5) == 14 && localCalls.load() == 3
                  && listed.value(QStringLiteral("selectedBinding")).toString() == QString::number(middle.id)
                  && trap_many_table[3](1) == 1 + shift,
              QStringLiteral("the jump binding and the selected trap binding go together, and "
                             "module 19's middle binding is selected: %1")
                  .arg(error));
        error.clear();
        const std::int32_t last = service.release({middle.id}, true, released, error);
        std::vector<std::uint64_t> gone;
        QString gateway;
        const std::int32_t jumpGateway = service.releaseEntry(jumped, true, gone, gateway);
        check(last == RUNTIME_AGENT_PATCH_OK && jumpGateway == RUNTIME_AGENT_PATCH_OK
                  && std::memcmp(trappedBefore, trapped, sizeof trappedBefore) == 0
                  && std::memcmp(jumpedBefore, jumped, sizeof jumpedBefore) == 0
                  && trap_many_table[3](1) == 1,
              QStringLiteral("the last released with the byte back, and the jump gateway removed: %1 %2")
                  .arg(error, gateway));
    }

    std::printf("a mixed release restores selections, owners, and permissions on refusal\n");
    {
        const auto bytes = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
        void* pageA = ::mmap(nullptr, 2 * bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (pageA == MAP_FAILED) {
            return 2;
        }
        void* pageB = static_cast<char*>(pageA) + bytes;
        auto** wordA = static_cast<void**>(pageA);
        auto** wordB = static_cast<void**>(pageB);
        auto** neighborB = wordB + 1;
        void* original = reinterpret_cast<void*>(&branch_first);
        void* lowerReplacement = reinterpret_cast<void*>(&localReplacement);
        void* upperReplacement = reinterpret_cast<void*>(&manyReplacement0);
        *wordA = original;
        *wordB = original;
        *neighborB = original;
        if (::mprotect(pageA, 2 * bytes, PROT_READ) != 0) {
            return 2;
        }
        runtime_agent::GotRegistry slotRegistry(&releaseProtect);
        slotRegistry.setIdSource(&runtime_agent::PatchManager::takeBindingId);
        runtime_agent::PatchService transactional(slotRegistry);
        std::string why;
        auto bindWord = [&](void** word, const char* name, void* replacement, runtime_agent::GotBinding& out) {
            runtime_agent::GotSite site;
            site.slot = word;
            site.symbol = name;
            site.resolved = original;
            site.pageProtection = PROT_READ;
            return slotRegistry.bind(site, replacement, 17, runtime_agent::LandingPadRule::NotChecked, out, why);
        };
        runtime_agent::GotBinding lowerA, upperA, lowerB, upperB, neighbor;
        if (!bindWord(wordA, "transaction-word-a", lowerReplacement, lowerA)
            || !bindWord(wordA, "transaction-word-a", upperReplacement, upperA)
            || !bindWord(wordB, "transaction-word-b", lowerReplacement, lowerB)
            || !bindWord(wordB, "transaction-word-b", upperReplacement, upperB)
            || !bindWord(neighborB, "transaction-word-neighbor", lowerReplacement, neighbor)) {
            check(false, QString::fromStdString(why));
            return 2;
        }
        void* jumped = original;
        auto* trapped = reinterpret_cast<void*>(trap_many_table[3]);
        const std::uint32_t flags =
            RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE | RUNTIME_AGENT_PATCH_ENTERED_ONLY_ON_BINDING_THREAD;
        std::vector<runtime_agent::PatchBinding> entries;
        runtime_agent::PatchBinding trapLower, trapUpper;
        QString error;
        std::size_t failed = 0;
        std::vector<std::uint64_t> entryIds;
        for (const std::uint64_t owner : {19, 17, 17}) {
            if (transactional.bind({{jumped, lowerReplacement}}, owner, true, entries, failed, error)
                != RUNTIME_AGENT_PATCH_OK) {
                check(false, error);
                return 2;
            }
            entryIds.push_back(entries[0].id);
        }
        if (transactional.bindTrap(trapped, lowerReplacement, 19, flags, trapLower, error) != RUNTIME_AGENT_PATCH_OK
            || transactional.bindTrap(trapped, upperReplacement, 17, flags, trapUpper, error) != RUNTIME_AGENT_PATCH_OK) {
            check(false, error);
            return 2;
        }
        const std::vector<std::uint64_t> requested{entryIds[2], trapUpper.id, upperA.id, lowerA.id,
                                                  entryIds[1], upperB.id, lowerB.id};
        std::vector<std::uint64_t> released;
        std::vector<void*> observed;
        transactional.setObserver([&](void* addr) { observed.push_back(addr); });
        const auto before = transactional.entries();
        auto trapBefore = trapListing(transactional, trapUpper.id);
        const auto totalsBefore = runtime_agent::trapGatewayTotals();
        struct sigaction handlerBefore{};
        if (::sigaction(SIGTRAP, nullptr, &handlerBefore) != 0
            || (handlerBefore.sa_flags & SA_SIGINFO) == 0 || totalsBefore.sigtrapAction != "gateways") {
            return 2;
        }
        auto entryListing = [&] {
            for (const QJsonValue& item : transactional.entries()) {
                if (item.toObject().value(QStringLiteral("selectedBinding")).toString()
                    == QString::number(entryIds[2])) {
                    return item.toObject();
                }
            }
            return QJsonObject{};
        };
        const auto entryBefore = entryListing();
        check(!entryBefore.isEmpty() && !trapBefore.isEmpty(),
              QStringLiteral("the initial entry and trap selections are listed"));
        auto hasProtection = [&](void* addr, int expected) {
            int protection = 0;
            return runtime_agent::pageProtectionOf(addr, protection, why) && protection == expected;
        };
        auto unchanged = [&] {
            struct sigaction handlerNow{};
            const auto totals = runtime_agent::trapGatewayTotals();
            return ::sigaction(SIGTRAP, nullptr, &handlerNow) == 0
                && handlerNow.sa_flags == handlerBefore.sa_flags
                && handlerNow.sa_sigaction == handlerBefore.sa_sigaction
                && totals.handlerInstalled == totalsBefore.handlerInstalled
                && totals.sigtrapAction == totalsBefore.sigtrapAction
                && totals.sites == totalsBefore.sites && totals.trapsTaken == totalsBefore.trapsTaken
                && transactional.entries() == before && observed.empty()
                && *wordA == upperReplacement && *wordB == upperReplacement && *neighborB == lowerReplacement
                && hasProtection(pageA, PROT_READ) && hasProtection(pageB, PROT_READ);
        };
        releaseFault = {};
        auto invalid = requested;
        invalid.push_back(999999);
        check(transactional.release(invalid, true, released, error) == RUNTIME_AGENT_PATCH_UNBIND_NOT_LIVE
                  && released.empty() && unchanged() && releaseFault.permissionCalls == 0,
              QStringLiteral("the non-live id is refused before any permissions or selections change"));
        auto duplicate = requested;
        duplicate.push_back(entryIds[2]);
        check(transactional.release(duplicate, true, released, error) == RUNTIME_AGENT_PATCH_UNBIND_REFUSED
                  && released.empty() && unchanged() && releaseFault.permissionCalls == 0,
              QStringLiteral("a repeated binding id is refused before writes"));
        auto foreign = requested;
        foreign.push_back(trapLower.id);
        check(transactional.unbind(foreign, 17, error) == RUNTIME_AGENT_PATCH_UNBIND_WRONG_OWNER
                  && unchanged() && releaseFault.permissionCalls == 0,
              QStringLiteral("owner mismatch after live ids is refused before writes"));

        check(transactional.release(requested, true, released, error, true) == RUNTIME_AGENT_PATCH_UNBIND_REFUSED
                  && error.contains(QStringLiteral("raw GOT slot")) && released.empty()
                  && unchanged() && releaseFault.permissionCalls == 0,
              QStringLiteral("atomic mixed release refuses before any write"));
        check(transactional.release({upperA.id, upperB.id}, false, released, error, true)
                  == RUNTIME_AGENT_PATCH_UNBIND_REFUSED && released.empty() && unchanged()
                  && releaseFault.permissionCalls == 0,
              QStringLiteral("atomic release of two selected raw slots refuses before any write"));
        check(transactional.release({trapUpper.id, upperA.id}, false, released, error, true)
                  == RUNTIME_AGENT_PATCH_UNBIND_REFUSED && released.empty() && unchanged()
                  && releaseFault.permissionCalls == 0,
              QStringLiteral("atomic release of one raw slot and a changed gateway refuses before any write"));

        releaseFault.denyWritable = pageB;
        const auto openFailed = transactional.release(requested, true, released, error);
        check(openFailed == RUNTIME_AGENT_PATCH_UNBIND_REFUSED
                  && released.empty() && unchanged() && releaseFault.permissionCalls == 3,
              QStringLiteral("opening the second page fails; the first page and all bindings are restored: %1")
                  .arg(error));
        releaseFault = {.denyRestore = pageB, .watched = wordB, .expected = original};
        const auto restoreFailed = transactional.unbind(requested, 17, error);
        check(restoreFailed == RUNTIME_AGENT_PATCH_UNBIND_REFUSED
                  && releaseFault.observedWrite && unchanged() && error.contains("restore slot page protection"),
              QStringLiteral("failure after both stores rolls back words, permissions and ownership: %1").arg(error));

        using WordCall = long (*)(long);
        constexpr long sample = 23;
        const auto viaWordA = reinterpret_cast<WordCall>(*wordA)(sample);
        const auto viaWordB = reinterpret_cast<WordCall>(*wordB)(sample);
        const auto viaTrap = trap_many_table[3](sample);
        const auto totalsAfterCall = runtime_agent::trapGatewayTotals();
        const auto trapAfterCall = trapListing(transactional, trapUpper.id);
        check(viaWordA == manyReplacement0(sample) && viaWordB == manyReplacement0(sample)
                  && viaTrap == manyReplacement0(sample)
                  && totalsAfterCall.trapsTaken == totalsBefore.trapsTaken + 1
                  && trapAfterCall.value(QStringLiteral("trapsTaken")).toInteger()
                      == trapBefore.value(QStringLiteral("trapsTaken")).toInteger() + 1,
              QStringLiteral("restored words and handler dispatch correctly and only the trap counts a call"));
        trapBefore = trapAfterCall;

        releaseFault = {.denyRestore = pageB, .denyReopen = pageA, .watched = wordB,
                        .expected = original, .persistent = true};
        const auto refused = transactional.release(requested, true, released, error);
        runtime_agent::GotSlotStatus statusA, statusB, statusNeighbor;
        check(refused == RUNTIME_AGENT_PATCH_UNBIND_REFUSED
                  && released == std::vector<std::uint64_t>{upperA.id, lowerA.id}
                  && releaseFault.observedWrite && observed.empty()
                  && error.contains("recovery could not reopen") && error.contains("recovery left the slot page writable")
                  && error.contains(QString::number(upperA.id)) && error.contains(QString::number(lowerA.id))
                  && *wordA == original && hasProtection(pageA, PROT_READ)
                  && *wordB == upperReplacement && hasProtection(pageB, PROT_READ | PROT_WRITE)
                  && slotRegistry.statusOf(wordA, statusA) && statusA.liveBindings == 0 && statusA.selected == original
                  && slotRegistry.statusOf(wordB, statusB) && statusB.liveBindings == 2
                  && statusB.selectedBinding == upperB.id && statusB.selectedOwner == 17 && statusB.mappingLeftWritable
                  && *neighborB == lowerReplacement && slotRegistry.statusOf(neighborB, statusNeighbor)
                  && statusNeighbor.selectedBinding == neighbor.id && statusNeighbor.mappingLeftWritable
                  && entryListing() == entryBefore && trapListing(transactional, trapUpper.id) == trapBefore,
              QStringLiteral("failed recovery reports what remains released and what is still writable: %1").arg(error));
        releaseFault = {};
        if (::mprotect(pageB, bytes, PROT_READ) != 0) {
            return 2;
        }
        const std::vector<std::uint64_t> retry{entryIds[2], trapUpper.id, entryIds[1], upperB.id, lowerB.id};
        const auto retried = transactional.release(retry, true, released, error);
        check(retried == RUNTIME_AGENT_PATCH_OK && error.isEmpty()
                  && released == retry && *wordA == original && *wordB == original
                  && hasProtection(pageA, PROT_READ) && hasProtection(pageB, PROT_READ)
                  && slotRegistry.statusOf(neighborB, statusNeighbor) && !statusNeighbor.mappingLeftWritable
                  && observed == std::vector<void*>{jumped, trapped}
                  && trapListing(transactional, trapLower.id).value(QStringLiteral("selectedBinding")).toString()
                         == QString::number(trapLower.id),
              QStringLiteral("retry releases the requested bindings in order and keeps other owners: %1").arg(error));
        check(transactional.release({entryIds[0], trapLower.id, neighbor.id}, true, released, error) == RUNTIME_AGENT_PATCH_OK,
              QStringLiteral("the remaining bindings and idle gateways can now be released: %1").arg(error));
        ::munmap(pageA, 2 * bytes);
    }

    std::printf("trap gateway sites are not limited to a fixed number\n");
    {
        const std::uint32_t flags =
            RUNTIME_AGENT_PATCH_ACCEPT_INCOMPLETE | RUNTIME_AGENT_PATCH_ENTERED_ONLY_ON_BINDING_THREAD;
        const std::size_t sitesBefore = runtime_agent::trapGatewayTotals().sites;
        std::size_t done = 0;
        QString error;
        for (std::size_t index = 0; index < trapManyCount; ++index) {
            auto* const target = reinterpret_cast<void*>(trap_many_table[index]);
            unsigned char before[4];
            std::memcpy(before, target, sizeof before);
            runtime_agent::PatchBinding bound;
            error.clear();
            if (service.bindTrap(target, reinterpret_cast<void*>(&manyReplacement0), 17, flags, bound,
                                 error, [](const runtime_agent::PatchBinding& prepared) {
                                     manyOriginal[0].store(reinterpret_cast<Function>(prepared.original));
                                 })
                != RUNTIME_AGENT_PATCH_OK) {
                break;
            }
            const long x = static_cast<long>(index);
            const bool trapped = trap_many_table[index](x) == x + shift;
            std::vector<std::uint64_t> released;
            const bool put = service.release({bound.id}, true, released, error) == RUNTIME_AGENT_PATCH_OK;
            if (!trapped || !put || std::memcmp(before, target, sizeof before) != 0
                || trap_many_table[index](x) != x) {
                break;
            }
            ++done;
        }
        // The first four functions of the table were already sites, from the
        // cases above.
        const std::size_t sitesAfter = runtime_agent::trapGatewayTotals().sites;
        check(done == trapManyCount && sitesAfter == sitesBefore + trapManyCount - 4,
              QStringLiteral("each of %1 functions was bound, trapped into its replacement and "
                             "released with its byte back, with %2 sites known in all; it stopped "
                             "at %3: %4")
                  .arg(trapManyCount)
                  .arg(sitesAfter)
                  .arg(done)
                  .arg(error));
    }

    std::printf("a slot of the global offset table is redirected by one store and released\n");
    {
        runtime_agent::PatchBinding bound;
        QString error;
        const std::int32_t code = service.bindSlot(
            QStringLiteral("libQt6Core.so.6"), QStringLiteral("malloc"),
            reinterpret_cast<void*>(&slotMalloc), 13, bound, error,
            [](const runtime_agent::PatchBinding& prepared) {
                slotOriginal.store(reinterpret_cast<Allocator>(prepared.original));
            });
        check(code == RUNTIME_AGENT_PATCH_OK && slotOriginal.load() != nullptr,
              QStringLiteral("bound QtCore's malloc slot, with its original handed over first: %1")
                  .arg(error));
        const long before = slotCalls.load();
        {
            QByteArray block(1 << 20, 'x');
            block[0] = 'y';
            check(block.at(0) == 'y', QStringLiteral("QtCore allocated through the slot"));
        }
        check(slotCalls.load() > before, QStringLiteral("QtCore's allocation passed through the replacement"));
        bool listed = false;
        for (const QJsonValue& item : service.entries()) {
            const QJsonObject entry = item.toObject();
            listed = listed
                || (entry.value(QStringLiteral("kind")) == QStringLiteral("slot")
                    && entry.value(QStringLiteral("symbol")) == QStringLiteral("malloc")
                    && entry.value(QStringLiteral("selectedBinding")).toString()
                           == QString::number(bound.id));
        }
        check(listed, QStringLiteral("the slot is listed beside the entries, with its binding"));
        std::vector<std::uint64_t> released;
        error.clear();
        check(service.release({bound.id}, false, released, error) == RUNTIME_AGENT_PATCH_OK
                  && released == std::vector<std::uint64_t>{bound.id},
              QStringLiteral("released by its id like an entry's binding: %1").arg(error));
        const long after = slotCalls.load();
        {
            QByteArray block(1 << 20, 'x');
            block[0] = 'z';
        }
        check(slotCalls.load() == after, QStringLiteral("and QtCore allocates without it again"));
    }

    std::printf("a slot binding is handed the function as original, and the original still works once the "
                "binding below it is released\n");
    {
        runtime_agent::PatchBinding lower;
        runtime_agent::PatchBinding upper;
        QString error;
        const bool stacked =
            service.bindSlot(QStringLiteral("libQt6Core.so.6"), QStringLiteral("malloc"),
                             reinterpret_cast<void*>(&slotMalloc), 13, lower, error,
                             [](const runtime_agent::PatchBinding& prepared) {
                                 slotOriginal.store(reinterpret_cast<Allocator>(prepared.original));
                             }) == RUNTIME_AGENT_PATCH_OK
            && service.bindSlot(QStringLiteral("libQt6Core.so.6"), QStringLiteral("malloc"),
                                reinterpret_cast<void*>(&slotMallocUpper), 14, upper, error,
                                [](const runtime_agent::PatchBinding& prepared) {
                                    upperOriginal.store(reinterpret_cast<Allocator>(prepared.original));
                                }) == RUNTIME_AGENT_PATCH_OK;
        check(stacked && upper.original == lower.original
                  && upper.previous == reinterpret_cast<void*>(&slotMalloc)
                  && lower.previous == lower.original,
              QStringLiteral("both are handed QtCore's malloc as original, and the upper one the "
                             "lower replacement as previous: %1")
                  .arg(error));
        std::vector<std::uint64_t> released;
        error.clear();
        check(service.release({lower.id}, false, released, error) == RUNTIME_AGENT_PATCH_OK,
              QStringLiteral("the lower binding released first: %1").arg(error));
        const long lowerBefore = slotCalls.load();
        const long upperBefore = upperCalls.load();
        {
            QByteArray block(1 << 20, 'x');
            block[0] = 'u';
            check(block.at(0) == 'u', QStringLiteral("QtCore allocates through the upper binding"));
        }
        check(upperCalls.load() > upperBefore && slotCalls.load() == lowerBefore,
              QStringLiteral("whose original reaches malloc without the released replacement"));
        error.clear();
        check(service.release({upper.id}, false, released, error) == RUNTIME_AGENT_PATCH_OK,
              QStringLiteral("and the upper one released: %1").arg(error));
    }

    std::printf("an address that is not a function's entry is refused, and why\n");
    {
        runtime_agent::FunctionSymbol found;
        std::string why;
        auto* const middle = reinterpret_cast<unsigned char*>(&local_target) + 3;
        check(!runtime_agent::functionAt(middle, found, why)
                  && why.find("inside 'local_target'") != std::string::npos
                  && why.find("0x3 bytes past its entry") != std::string::npos,
              QStringLiteral("the middle of a function: %1").arg(QString::fromStdString(why)));
        std::vector<runtime_agent::PatchBinding> out;
        std::size_t failed = 0;
        QString error;
        check(service.bind({{middle, reinterpret_cast<void*>(&localReplacement)}}, 11, true, out,
                           failed, error)
                  != RUNTIME_AGENT_PATCH_OK
                  && entryFor(reinterpret_cast<void*>(&local_target)).isEmpty(),
              QStringLiteral("and bind refuses it without writing: %1").arg(error));
        runtime_agent::FunctionQuery cold;
        cold.name = "local_target.cold";
        check(!runtime_agent::resolveFunction(cold, found, why)
                  && why.find("moved out of line") != std::string::npos,
              QStringLiteral("a cold part: %1").arg(QString::fromStdString(why)));
        runtime_agent::FunctionQuery sizeless;
        sizeless.name = "local_sizeless";
        check(!runtime_agent::resolveFunction(sizeless, found, why)
                  && why.find("does not record a size") != std::string::npos,
              QStringLiteral("a function without a size: %1").arg(QString::fromStdString(why)));
    }

    std::printf("a local name two files use is refused until the request says which\n");
    {
        runtime_agent::FunctionSymbol found;
        std::string why;
        runtime_agent::FunctionQuery query;
        query.name = "local_twin";
        check(!runtime_agent::resolveFunction(query, found, why)
                  && why.find("2 functions are called local_twin") != std::string::npos,
              QStringLiteral("ambiguous: %1").arg(QString::fromStdString(why)));
        const auto object = runtime_agent::loadedObjectAt(reinterpret_cast<void*>(&local_twin), why);
        const std::uint64_t offset = reinterpret_cast<std::uintptr_t>(&local_twin) - object->bias;
        char shown[32];
        std::snprintf(shown, sizeof shown, "0x%llx", static_cast<unsigned long long>(offset));
        check(why.empty() || why.find(shown) != std::string::npos,
              QStringLiteral("each candidate is listed with its offset, %1 among them").arg(shown));
        QString error;
        void* named = runtime_agent::PatchService::targetFrom(
            QJsonValue(QStringLiteral("local_twin")), QJsonValue(), QJsonValue(QString::fromLatin1(shown)),
            error);
        check(named == reinterpret_cast<void*>(&local_twin),
              QStringLiteral("and the one at %1 is taken when the request gives its offset: %2").arg(shown, error));
        std::vector<runtime_agent::PatchBinding> out;
        std::size_t failed = 0;
        localCalls.store(0);
        const std::int32_t code = service.bind(
            {{named, reinterpret_cast<void*>(&localReplacement)}}, 11, true, out, failed, error,
            [](const std::vector<runtime_agent::PatchBinding>& prepared) {
                localOriginal.store(reinterpret_cast<Function>(prepared[0].original));
            });
        check(code == RUNTIME_AGENT_PATCH_OK && local_twin(1) == 101 && twin_in_second(1) == 201
                  && localCalls.load() == 1,
              QStringLiteral("bound, it redirects that function and not its namesake: %1").arg(error));
        std::vector<std::uint64_t> released;
        check(service.release({out.front().id}, true, released, error) == RUNTIME_AGENT_PATCH_OK,
              QStringLiteral("released: %1").arg(error));
    }

    std::printf("a request identifies a function by one rule\n");
    {
        using runtime_agent::FunctionRequest;
        using runtime_agent::functionRequestFrom;
        using runtime_agent::parseFunctionRequest;
        FunctionRequest request;
        std::string why;
        check(!parseFunctionRequest("", "", "", request, why) && why == "a symbol name is required",
              QStringLiteral("an empty symbol is refused: %1").arg(QString::fromStdString(why)));
        check(parseFunctionRequest("0x1000", "ignored", "zz", request, why)
                  && request.address == reinterpret_cast<const void*>(0x1000),
              QStringLiteral("an address is taken as it is, object and offset unread"));
        check(!parseFunctionRequest("0xzz", "", "", request, why) && why.find("not an address") != std::string::npos,
              QStringLiteral("an address that is not hexadecimal is refused: %1").arg(QString::fromStdString(why)));
        check(parseFunctionRequest("name", "0x2000", "0x10", request, why) && request.address == nullptr
                  && request.query.name == "name"
                  && request.query.inObject == reinterpret_cast<const void*>(0x2000)
                  && request.query.path.empty() && request.query.offset == 16U,
              QStringLiteral("a name in the object an address is inside, at a hexadecimal offset"));
        check(parseFunctionRequest("name", "/some/module.so", "16", request, why)
                  && request.query.path == "/some/module.so" && request.query.inObject == nullptr
                  && request.query.offset == 16U,
              QStringLiteral("a name in the object loaded from a path, at a decimal offset"));
        check(!parseFunctionRequest("name", "", "0x", request, why) && why.find("offset 0x") != std::string::npos,
              QStringLiteral("an offset without digits is refused: %1").arg(QString::fromStdString(why)));
        check(!parseFunctionRequest("name", "0xq", "", request, why) && why.find("object 0xq") != std::string::npos,
              QStringLiteral("an object address that is not hexadecimal is refused"));
        check(functionRequestFrom(QJsonValue(QStringLiteral("name")), QJsonValue(), QJsonValue(16), request, why)
                  && request.query.offset == 16U,
              QStringLiteral("a whole number is an offset"));
        check(!functionRequestFrom(QJsonValue(QStringLiteral("name")), QJsonValue(), QJsonValue(1.5), request, why)
                  && !functionRequestFrom(QJsonValue(QStringLiteral("name")), QJsonValue(), QJsonValue(-1), request, why)
                  && !functionRequestFrom(QJsonValue(QStringLiteral("name")), QJsonValue(), QJsonValue(true), request, why),
              QStringLiteral("a fraction, a negative number and a boolean are not offsets"));
        check(functionRequestFrom(QJsonValue(QJsonObject{{QStringLiteral("symbol"), QStringLiteral("name")},
                                                         {QStringLiteral("object"), QStringLiteral("/m.so")},
                                                         {QStringLiteral("offset"), QStringLiteral("0x20")}}),
                                  request, why)
                  && request.query.name == "name" && request.query.path == "/m.so" && request.query.offset == 32U,
              QStringLiteral("an object {symbol, object, offset} identifies a function on its own"));
        check(functionRequestFrom(QJsonValue(QStringLiteral("0x3000")), request, why)
                  && request.address == reinterpret_cast<const void*>(0x3000),
              QStringLiteral("and so does a symbol on its own"));
        const QJsonObject refused = service.checkNamed(QJsonValue(QJsonObject{{QStringLiteral("symbol"), QString()}}));
        check(refused.value(QStringLiteral("code")).toInt() == RUNTIME_AGENT_PATCH_BIND_TARGET_UNPATCHABLE
                  && refused.value(QStringLiteral("error")).toString() == QStringLiteral("a symbol name is required"),
              QStringLiteral("checkNamed answers a refusal with the code and the reason"));
    }

    std::printf("patching from another thread is refused\n");
    {
        std::int32_t code = 0;
        QString error;
        std::thread([&] {
            std::vector<runtime_agent::PatchBinding> out;
            std::size_t failed = 0;
            code = service.bind({{partner, reinterpret_cast<void*>(&partnerReplacement)}}, 9,
                                true, out, failed, error);
        }).join();
        check(code == RUNTIME_AGENT_PATCH_BIND_REFUSED
                  && error.contains(QStringLiteral("gui executor")),
              error);
    }

    stopping.store(true);
    for (std::thread& thread : threads) {
        thread.join();
    }
    long wrong = 0;
    for (const Worker& worker : workers) {
        wrong += worker.wrong.load();
    }
    check(wrong == 0, QStringLiteral("every call returned a value of one of the two functions (%1)").arg(wrong));

    testSetVisibility(service, target, partner);
    testMixedGatewayPublication(service, target);

    std::printf("%s\n", failures == 0 ? "all patch service checks passed"
                                      : "patch service checks failed");
    return failures == 0 ? 0 : 1;
}
