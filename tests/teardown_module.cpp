// A module whose run only completes with an empty result, for the test that
// asks whether a module outlives the adapter that loaded it. It is built twice
// (CMakeLists.txt): teardown_module, without an interface record, so the test
// loads it unchecked, and recorded_module, with one.

#include "agent/agent_abi.h"

namespace {

void run(const RuntimeAgentHost* host)
{
    if (host != nullptr && host->complete_json != nullptr) {
        host->complete_json(host->invocation_context, "{}");
    }
}

const RuntimeAgentSnippet descriptor{
    RUNTIME_AGENT_ABI,
    sizeof(RuntimeAgentSnippet),
    "a module that does nothing",
    &run,
    nullptr,
};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet*
runtime_agent_snippet_init()
{
    return &descriptor;
}
