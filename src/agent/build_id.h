#pragma once

#include <QString>

namespace runtime_agent {

// The GNU build id of the running executable, as lowercase hex. It identifies
// one build of the host: hello reports it, and the file name of a build's
// coverage manifest contains it. Empty when the executable does not contain
// a build id note.
[[nodiscard]] QString hostBuildId();

} // namespace runtime_agent
