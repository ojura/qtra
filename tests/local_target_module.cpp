// A module whose functions have local binding, for binding a function that no
// dynamic symbol names (tests/test_patch_any_function.py, LocalFunctions).
//
// local_hidden_step and local_twin are static, so they are only in this
// module's .symtab; noipa keeps each one function the compiler neither inlines
// nor copies. local_twin has a namesake in local_target_twin.cpp.
//
// Request: {"calls": n}. It calls local_hidden_step n times and each
// local_twin once, and answers what they returned.
//
// For trap gateways (tests/test_patch_any_function.py, TrapAndSlotBindings),
// three functions written in assembly so their bodies are known exactly, each
// opening with a one-byte push the jump redirect refuses:
//   local_trap_one_byte  x + 5, a straight body;
//   local_trap_indirect  x + 3, through an indirect jump in its body;
//   local_trap_loop      a loop whose head is its first instruction.
// {"oneByteCalls": n, "indirectCalls": n} calls the first two n times each,
// on the thread the request runs on, and answers their sums. {"blocker":
// "start" | "stop"} starts or stops a thread named sigtrap-block that blocks
// every signal and enters none of them, as Mesa's threads do, and answers its
// id. {"clockCalls": n} calls the host's monotonic_time_ns n times, through the
// struct the host handed this invocation. Every request calls
// QJsonDocument::toJson once, through this module's global offset table, which
// is the slot a test redirects.

#include "agent/agent_abi.h"

#include <QJsonDocument>
#include <QJsonObject>

#include <atomic>
#include <condition_variable>
#include <csignal>
#include <mutex>
#include <thread>

#include <pthread.h>
#include <unistd.h>
#include <sys/syscall.h>

asm(R"(
    .text
    .type local_trap_one_byte, @function
    .p2align 4
local_trap_one_byte:
    pushq %rbx
    popq %rbx
    leaq 5(%rdi), %rax
    ret
    .size local_trap_one_byte, .-local_trap_one_byte

    .type local_trap_indirect, @function
    .p2align 4
local_trap_indirect:
    pushq %rbx
    leaq 1f(%rip), %rax
    jmp *%rax
1:
    leaq 3(%rdi), %rax
    popq %rbx
    ret
    .size local_trap_indirect, .-local_trap_indirect

    .type local_trap_loop, @function
    .p2align 4
local_trap_loop:
0:
    pushq %rbx
    popq %rbx
    subq $1, %rdi
    jg 0b
    movq %rdi, %rax
    ret
    .size local_trap_loop, .-local_trap_loop
)");

extern "C" long local_trap_one_byte(long x);
extern "C" long local_trap_indirect(long x);

extern "C" {
// Bodies of several instructions, so each has room for the jump the
// relocated entry needs.
__attribute__((noipa)) static long local_hidden_step(const long x)
{
    return (x * 37 + 11) / 5 * 3 + 1;
}

__attribute__((noipa)) static long local_twin(const long x)
{
    return (x * 29 + 3) / 7 + 100;
}
}

long twinInSecondUnit(long x);

namespace {

// The thread that blocks every signal, waiting until it is told to stop.
struct Blocker {
    std::mutex mutex;
    std::condition_variable wake;
    bool stop = false;
    std::atomic<long> tid{0};
    std::thread thread;
};
Blocker* blocker = nullptr;

long startBlocker()
{
    if (blocker != nullptr) {
        return blocker->tid.load();
    }
    blocker = new Blocker;
    // Blocked before the thread starts, so it never runs with SIGTRAP open.
    sigset_t all;
    sigset_t kept;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &kept);
    blocker->thread = std::thread([state = blocker] {
        pthread_setname_np(pthread_self(), "sigtrap-block");
        state->tid.store(static_cast<long>(::syscall(SYS_gettid)));
        std::unique_lock<std::mutex> held(state->mutex);
        state->wake.wait(held, [state] { return state->stop; });
    });
    pthread_sigmask(SIG_SETMASK, &kept, nullptr);
    while (blocker->tid.load() == 0) {
        std::this_thread::yield();
    }
    return blocker->tid.load();
}

void stopBlocker()
{
    if (blocker == nullptr) {
        return;
    }
    {
        const std::lock_guard<std::mutex> held(blocker->mutex);
        blocker->stop = true;
    }
    blocker->wake.notify_all();
    blocker->thread.join();
    delete blocker;
    blocker = nullptr;
}

void run(const RuntimeAgentHost* host)
{
    const QJsonObject request =
        QJsonDocument::fromJson(QByteArray(host->request_json(host->invocation_context))).object();
    const int calls = request.value(QStringLiteral("calls")).toInt(0);
    long steps = 0;
    for (int index = 0; index < calls; ++index) {
        steps += local_hidden_step(index);
    }
    long oneByte = 0;
    for (int index = 0; index < request.value(QStringLiteral("oneByteCalls")).toInt(0); ++index) {
        oneByte += local_trap_one_byte(index);
    }
    long indirect = 0;
    for (int index = 0; index < request.value(QStringLiteral("indirectCalls")).toInt(0); ++index) {
        indirect += local_trap_indirect(index);
    }
    for (int index = 0; index < request.value(QStringLiteral("clockCalls")).toInt(0); ++index) {
        (void)host->monotonic_time_ns(host->agent_context);
    }
    const QString blocking = request.value(QStringLiteral("blocker")).toString();
    long blockerTid = 0;
    if (blocking == QStringLiteral("start")) {
        blockerTid = startBlocker();
    } else if (blocking == QStringLiteral("stop")) {
        stopBlocker();
    }
    const QJsonObject result{
        {QStringLiteral("steps"), static_cast<qint64>(steps)},
        {QStringLiteral("twin"), static_cast<qint64>(local_twin(1))},
        {QStringLiteral("secondTwin"), static_cast<qint64>(twinInSecondUnit(1))},
        {QStringLiteral("oneByte"), static_cast<qint64>(oneByte)},
        {QStringLiteral("indirect"), static_cast<qint64>(indirect)},
        {QStringLiteral("blockerTid"), static_cast<qint64>(blockerTid)},
    };
    host->complete_json(host->invocation_context,
                        QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
}

const RuntimeAgentSnippet descriptor{
    RUNTIME_AGENT_ABI, sizeof(RuntimeAgentSnippet), "local target", &run, nullptr,
};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init()
{
    return &descriptor;
}
