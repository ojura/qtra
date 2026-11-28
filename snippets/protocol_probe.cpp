// A snippet that reports the data passed to it by the host, so that
// tests/test_protocol_surface.py can check three things:
//
//   a scalar request reaches the module as the same scalar;
//   a snippet's log event includes the id and the name of its module;
//   patch_unbind answers with the documented code for a binding that is not
//   live.
//
// The test holds the expected values, so the snippet completes with what it
// saw and the test decides whether that is right.

#include "agent/agent_abi.h"

#include <cstdio>
#include <string>

namespace {

// Returns the request's JSON text as a JSON string, so the test can compare
// the text exactly. A scalar must arrive as a scalar: the request 42 must not
// arrive as {} or as "42".
std::string quoted(const char* text)
{
    std::string out = "\"";
    for (const char* c = text; c != nullptr && *c != '\0'; ++c) {
        if (*c == '"' || *c == '\\') {
            out += '\\';
        }
        out += *c;
    }
    out += '"';
    return out;
}

void run(const RuntimeAgentHost* host)
{
    if (host == nullptr || host->complete_json == nullptr) {
        return;
    }

    // The snippet logs first, so the log event is in the event history by the
    // time the test asks for it. The test finds the event by this text and
    // checks the fields added to it by the host, moduleId and moduleName.
    if (host->log != nullptr) {
        host->log(host->agent_context, 0, "protocol probe reporting");
    }

    // The snippet makes two unbind calls, each for a binding that this module
    // does not hold.
    //
    // The host has not handed out the id 0xFFFFFFFF, so that binding is not
    // live, and the id zero is not live either. Both calls must return
    // RUNTIME_AGENT_PATCH_UNBIND_NOT_LIVE.
    std::int32_t notLive = 0;
    std::int32_t alsoNotLive = 0;
    if (host->patch_unbind != nullptr) {
        notLive = host->patch_unbind(host->agent_context, 0xFFFFFFFFULL);
        alsoNotLive = host->patch_unbind(host->agent_context, 0);
    }

    const std::string request =
        host->request_json != nullptr
            ? std::string(host->request_json(host->invocation_context))
            : std::string("null");

    std::string result = "{";
    result += "\"sawRequest\":" + quoted(request.c_str());
    result += ",\"unbindUnknownId\":" + std::to_string(notLive);
    result += ",\"unbindZeroId\":" + std::to_string(alsoNotLive);
    result += "}";

    host->complete_json(host->invocation_context, result.c_str());
}

const RuntimeAgentSnippet descriptor{
    RUNTIME_AGENT_ABI,
    sizeof(RuntimeAgentSnippet),
    "reports what the host handed it",
    &run,
    nullptr,
};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet* runtime_agent_snippet_init()
{
    return &descriptor;
}
