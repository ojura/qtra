// Binding replacements for functions other threads are calling, through the
// core's PatchService: the path a module's patch_bind takes.
//
// The targets are written in assembly so their opening instructions are known
// exactly: drained_target and drained_partner open with a three-byte
// instruction, one_byte_first with push %rbx. Worker threads call
// drained_target in a loop throughout, half of them with every signal blocked,
// as Mesa's worker threads run, so a stop that needs signals delivered could
// not stop them.

#include "agent/agent_abi.h"
#include "agent/patch_service.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonObject>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <thread>
#include <vector>

#include <pthread.h>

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
)");

extern "C" long drained_target(long x);   // 3x + 1
extern "C" long drained_partner(long x);  // 5x + 32
extern "C" long one_byte_first(long x);   // x + 5

namespace {

int failures = 0;

void check(const bool condition, const QString& what)
{
    std::printf("  %s %s\n", condition ? "ok  " : "FAIL", qPrintable(what));
    failures += condition ? 0 : 1;
}

using Function = long (*)(long);
std::atomic<Function> targetOriginal{nullptr};
std::atomic<Function> partnerOriginal{nullptr};
std::atomic<Function> oneByteOriginal{nullptr};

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

struct Worker {
    std::atomic<long> original{0};
    std::atomic<long> replaced{0};
    std::atomic<long> wrong{0};
};

std::atomic<bool> stopping{false};

void work(Worker& worker, const bool blockSignals)
{
    if (blockSignals) {
        sigset_t all;
        sigfillset(&all);
        pthread_sigmask(SIG_BLOCK, &all, nullptr);
    }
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

// Waits until every worker has made a given number of calls of one kind.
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

} // namespace

int main(int argc, char** argv)
{
    QCoreApplication application(argc, argv);
    runtime_agent::PatchService& service = runtime_agent::PatchService::instance();
    auto* const target = reinterpret_cast<void*>(&drained_target);
    auto* const partner = reinterpret_cast<void*>(&drained_partner);
    auto* const oneByte = reinterpret_cast<void*>(&one_byte_first);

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
        threads.emplace_back(work, std::ref(workers[index]), index % 2 == 0);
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
              QStringLiteral("the entry was written by spin-and-drain, with no claim about "
                             "callers: %1")
                  .arg(admitted.value(QStringLiteral("provider")).toString()));
        check(entry.value(QStringLiteral("threadsAtInstall")).toInt() >= 7,
              QStringLiteral("with %1 threads in the process")
                  .arg(entry.value(QStringLiteral("threadsAtInstall")).toInt()));
    }
    check(waitFor(workers, &Worker::replaced, 1000),
          QStringLiteral("every worker then runs the replacement, which calls the original"));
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
              QStringLiteral("and releases none of it"));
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
    check(wrong == 0, QStringLiteral("no call returned a value of neither function (%1)").arg(wrong));

    std::printf("%s\n", failures == 0 ? "all patch service checks passed"
                                      : "patch service checks failed");
    return failures == 0 ? 0 : 1;
}
