// Binds a replacement for the step function through the host ABI and
// releases it again.
//
// The visualizer (audio_pulse.cpp) and the kangaroo planet
// (kangaroo_planet.cpp) also bind through the host ABI, and the visualizer is
// built only where PulseAudio is installed. This module needs only the host
// and the step function's ABI, so the build always produces it, and the tests
// of a stack bound both through the protocol and through the host ABI
// (MixedGenerations in tests/test_patch_activation.py) run wherever the demo
// runs.
//
// The replacement is simple on purpose: a steady spin and a tint of its own,
// so a person watching can see that it took effect. The tests check the
// module reached through the entry and the host's report about it, and the
// cube's motion does not matter to them.
//
// The replacement does not call cube_step_builtin. Once the gateway is
// installed, a call to that symbol enters the gateway, and the gateway jumps
// to the selected replacement. That replacement is this function, so the
// call would recurse until the stack overflows. A replacement that needs the
// original calls the address in its binding's `original` field, and that
// address continues past the gateway. This replacement does not use the
// original.
//
// {"release": true} releases the binding and leaves the module loaded, so a
// test can release a binding that is not the selected one.

#include "agent/agent_abi.h"
#include "demo/cube_step_abi.h"

#include <QJsonDocument>
#include <QJsonObject>

namespace {

// The snippet keeps a copy of the whole host structure, because patch_unbind
// must be called with the same agent context as patch_bind was. That context
// stays valid for the life of the process.
RuntimeAgentHost host{};
bool hostValid = false;
std::uint64_t binding = 0;

CubeStepOutput tintedStep(const CubeStepInput* input) noexcept
{
    CubeStepOutput output{};
    output.angle_degrees = input != nullptr
        ? input->angle_degrees + 40.0F * input->delta_seconds
        : 0.0F;
    output.tint_r = 0.4F;
    output.tint_g = 0.9F;
    output.tint_b = 0.6F;
    output.scale = 1.0F;
    return output;
}

void release(const RuntimeAgentHost* callingHost)
{
    if (callingHost == nullptr || callingHost->complete_json == nullptr) {
        return;
    }
    const bool had = binding != 0;
    if (had && hostValid) {
        // The binding is released through the host, so a binding made after
        // this one stays selected. A raw store into the gateway's slot would
        // replace that later binding.
        (void)host.patch_unbind(host.agent_context, binding);
        binding = 0;
    }
    callingHost->complete_json(
        callingHost->invocation_context,
        QJsonDocument(QJsonObject{{QStringLiteral("released"), had}})
            .toJson(QJsonDocument::Compact)
            .constData());
}

void run(const RuntimeAgentHost* callingHost)
{
    if (callingHost == nullptr || callingHost->complete_json == nullptr) {
        return;
    }

    const char* requestJson = callingHost->request_json != nullptr
        ? callingHost->request_json(callingHost->invocation_context)
        : nullptr;
    const QJsonObject request = QJsonDocument::fromJson(
        QByteArray(requestJson != nullptr ? requestJson : "{}")).object();
    if (request.value(QStringLiteral("release")).toBool(false)) {
        release(callingHost);
        return;
    }

    if (binding != 0) {
        callingHost->complete_json(
            callingHost->invocation_context,
            QJsonDocument(
                QJsonObject{{QStringLiteral("binding"), QString::number(binding)},
                            {QStringLiteral("alreadyBound"), true}})
                .toJson(QJsonDocument::Compact)
                .constData());
        return;
    }

    host = *callingHost;
    hostValid = true;

    RuntimeAgentPatchBinding bound{};
    // The call passes 0 for the flags, so the host applies the build's record
    // about the target and refuses the binding when the build did not record
    // the target.
    const std::int32_t result = host.patch_bind(host.agent_context,
                                                reinterpret_cast<void*>(&cube_step_builtin),
                                                reinterpret_cast<void*>(&tintedStep),
                                                0,
                                                &bound);
    if (result != 0) {
        callingHost->fail(callingHost->invocation_context,
                          QByteArray("the host refused to bind ("
                                     + QByteArray::number(result) + ")")
                              .constData());
        return;
    }

    binding = bound.id;
    callingHost->complete_json(
        callingHost->invocation_context,
        QJsonDocument(QJsonObject{{QStringLiteral("binding"), QString::number(binding)}})
            .toJson(QJsonDocument::Compact)
            .constData());
}

const RuntimeAgentSnippet descriptor{
    RUNTIME_AGENT_ABI,
    sizeof(RuntimeAgentSnippet),
    "bind a replacement through the host ABI",
    &run,
    &release,
};

} // namespace

extern "C" RUNTIME_AGENT_EXPORT const RuntimeAgentSnippet*
runtime_agent_snippet_init()
{
    return &descriptor;
}
