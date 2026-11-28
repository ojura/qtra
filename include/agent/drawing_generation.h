#pragma once

#include "agent/module_handover.h"
#include "agent/painting.h"
#include <QThread>

// Put QTRA_DRAWING_UNIT in the translation unit that contains the incoming
// draw routine. The build computes the module's runtime identity from the
// module's other object files and leaves this unit out, so a generation that
// changes only the draw routine has the same identity as the running runtime
// and can take it over. Keep the routine stateless: it receives the frame
// from the resident runtime.
#define QTRA_DRAWING_UNIT \
    [[gnu::used, gnu::section(".qtra_drawing")]] static const char qtraDrawingUnit = 1

namespace qtra::drawing {
using Draw = void (*)(void* frame);

// Each module generation has its own copy. write_record
// (tools/module_interface.py) writes the runtime identity into these bytes
// after the module is linked.
[[gnu::used, gnu::section(".qtra_retained")]] inline char identity[65] = {};

struct Runtime {
    const RuntimeAgentReplacement* owner;
    Draw draw;
    RuntimeAgentSnippetRun run;
    RuntimeAgentSnippetRun release;
    void (*selected)(const RuntimeAgentHost* host) noexcept;
};

// Each module supplies exactly one local Runtime and one drawing routine. Qt
// callbacks keep calling the routine through the Runtime's draw pointer,
// including callbacks connected by the original generation before a successor
// adopted the runtime, and select sets that pointer to the successor's
// routine.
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
        // Ownership is also checked against the installed mark
        // (module_handover.h). A failed release can leave resources in place,
        // and the release can then be retried with the module's exact ID.
    }
};
} // namespace qtra::drawing
