#pragma once

#include "agent/module_handover.h"
#include "agent/painting.h"
#include <QThread>

// Put QTRA_DRAWING_UNIT in the translation unit containing the incoming draw
// routine. The build records the identity of the other objects in the module.
// Keep the routine stateless: it receives the frame from the resident runtime.
#define QTRA_DRAWING_UNIT \
    [[gnu::used, gnu::section(".qtra_drawing")]] static const char qtraDrawingUnit = 1

namespace qtra::drawing {
using Draw = void (*)(void* frame);

// Local to each module generation. write_record fills these bytes after link.
[[gnu::used, gnu::section(".qtra_retained")]] inline char identity[65] = {};

struct Runtime {
    const RuntimeAgentReplacement* owner;
    Draw draw;
    RuntimeAgentSnippetRun run;
    RuntimeAgentSnippetRun release;
    void (*selected)(const RuntimeAgentHost* host) noexcept;
};

// Each module supplies exactly one local Runtime and one drawing routine.
// Cached Qt callbacks continue to call Local.draw, including callbacks the
// original generation connected before a successor adopted the runtime.
template<Runtime& Local, Draw Paint>
struct Generation {
    static inline Runtime* runtime = &Local;
    static void* active() noexcept { return runtime->owner == &replacement ? runtime : nullptr; }
    static void select(void* value, const RuntimeAgentHost* host) noexcept
    {
        runtime = static_cast<Runtime*>(value);
        runtime->owner = &replacement;
        runtime->draw = Paint;
        runtime->selected(host);
    }
    static bool ready() noexcept { return !qtra::drawingWidget(); }
    static inline const RuntimeAgentReplacement replacement{identity, active, select, ready};
    static void run(const RuntimeAgentHost* host)
    {
        if (QThread::currentThread() != QCoreApplication::instance()->thread()) {
            host->fail(host->invocation_context, "this drawing runtime needs the GUI thread");
            return;
        }
        if (!runtime->owner) runtime = &Local;
        if (runtime->owner && runtime->owner != &replacement) {
            if (Local.owner && Local.owner != &replacement) {
                host->fail(host->invocation_context, "this generation's runtime was adopted; select this generation to take it back");
                return;
            }
            runtime = &Local;
        }
        runtime->owner = &replacement;
        runtime->draw = Paint;
        runtime->run(host);
    }
    static void release(const RuntimeAgentHost* host)
    {
        if (QThread::currentThread() != QCoreApplication::instance()->thread()) {
            host->fail(host->invocation_context, "this drawing runtime needs the GUI thread");
            return;
        }
        if (runtime->owner != &replacement) {
            host->complete_json(host->invocation_context, "{\"removed\":false}");
            return;
        }
        runtime->release(host);
        // Ownership is checked against the installed mark as well. A failed
        // release can leave resources in place and can be retried by exact ID.
    }
};
} // namespace qtra::drawing
