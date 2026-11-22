#pragma once

#include <QString>

namespace runtime_agent {

// The GNU build id of the running executable, as lowercase hex: one build of
// the host. hello reports it, and the coverage manifest of a build is named
// by it. Empty when the executable carries no build id note.
[[nodiscard]] QString hostBuildId();

} // namespace runtime_agent
