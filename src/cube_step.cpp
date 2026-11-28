#include "demo/cube_step_abi.h"

#include <cmath>

// The source of this function does not prepare it for replacement; the flags
// that CMakeLists.txt applies to this file do. They reserve the NOP area at the
// entry, keep the body in an ordinary object file so that callers in other
// translation units are compiled against the declaration alone, and stop the
// compiler from folding the body together with an identical one. A function
// needs no change in its source to become replaceable.
//
// RUNTIME_AGENT_EXPORT on the declaration in cube_step_abi.h gives the function
// the visibility that lets the agent resolve it by name.
extern "C" CubeStepOutput cube_step_builtin(const CubeStepInput* input) noexcept
{
    if (input == nullptr) {
        return CubeStepOutput{0.0F, 1.0F, 1.0F, 1.0F, 1.0F};
    }

    float angle = input->angle_degrees
        + input->angular_velocity_degrees_per_second * input->delta_seconds;
    angle = std::fmod(angle, 360.0F);
    if (angle < 0.0F) {
        angle += 360.0F;
    }

    return CubeStepOutput{angle, 1.0F, 1.0F, 1.0F, 1.0F};
}
