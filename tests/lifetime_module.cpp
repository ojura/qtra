// A module that is still running when the agent is destroyed, and that calls
// back after the agent is gone.
//
// The host ABI states that agent_context and the callbacks last for the life
// of the process, and it allows a module to keep a copy of the host with
// invocation_context cleared, so the module can log or emit from a callback
// later. This module exercises those two promises: a run that is still inside
// the module when the agent goes away, and a saved host used after the agent
// is gone.

#include "agent/agent_abi.h"

#include <atomic>
#include <chrono>
#include <thread>

namespace {

// Set once run() has been entered, so a test can destroy the agent while
// module code is on a stack, without relying on timing.
std::atomic<bool> inside{false};

// Cleared by the test to let run() finish.
std::atomic<bool> held{true};

// Set when run() reaches its end, so the test can ask afterwards.
std::atomic<bool> finished{false};

// A copy of the host without the invocation context, as the ABI allows a
// module to keep.
RuntimeAgentHost saved{};
std::atomic<bool> savedIsSet{false};

void run(const RuntimeAgentHost* host)
{
    if (host == nullptr) {
        return;
    }
    saved = *host;
    saved.invocation_context = nullptr;
    savedIsSet.store(true, std::memory_order_release);

    inside.store(true, std::memory_order_release);
    while (held.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    // The thread is still inside the module, so memory freed by the host on
    // the way out would be freed under this code.
    if (host->log != nullptr) {
        host->log(host->agent_context, 0, "lifetime module finishing");
    }
    finished.store(true, std::memory_order_release);

    if (host->complete_json != nullptr) {
        host->complete_json(host->invocation_context, "{}");
    }
}

const RuntimeAgentSnippet descriptor{
    RUNTIME_AGENT_ABI,
    sizeof(RuntimeAgentSnippet),
    "a module that runs until it is told to stop",
    &run,
    &run,
};

} // namespace

extern "C" {

RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init()
{
    return &descriptor;
}

// Functions called by the test to control this module.
RUNTIME_AGENT_EXPORT bool lifetimeModuleIsInside()
{
    return inside.load(std::memory_order_acquire);
}

RUNTIME_AGENT_EXPORT void lifetimeModuleRelease()
{
    held.store(false, std::memory_order_release);
}

RUNTIME_AGENT_EXPORT bool lifetimeModuleFinished()
{
    return finished.load(std::memory_order_acquire);
}

// The test calls this between invocations to hold the next run.
RUNTIME_AGENT_EXPORT void lifetimeModuleHoldNext()
{
    held.store(true, std::memory_order_release);
    inside.store(false, std::memory_order_release);
    finished.store(false, std::memory_order_release);
}

// Uses the saved host after the agent is gone. The ABI allows this, and the
// call must not reach freed storage.
RUNTIME_AGENT_EXPORT bool lifetimeModuleCallAfterwards()
{
    if (!savedIsSet.load(std::memory_order_acquire) || saved.log == nullptr) {
        return false;
    }
    saved.log(saved.agent_context, 0, "lifetime module calling after teardown");
    return true;
}

} // extern "C"
