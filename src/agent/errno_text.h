#pragma once

// Formats an errno value as text.
//
// A caller that reports a failed system call writes its own sentence around
// the value, because it knows which call failed and why it made the call.
// errnoText formats the value, so that every message that uses it shows the
// value in the same form: the strerror text followed by the number.
//
// The number helps when the text is generic. "Invalid argument" from an
// mprotect says little on its own, and "Invalid argument (errno=22)" can be
// looked up and matched against strace output.

#include <cerrno>
#include <cstring>
#include <string>

namespace runtime_agent {

// Takes the value as an argument and does not read errno. Reading errno here
// would give its value at the point where the message is built, and that is
// not always where the call failed: anything in between, such as a destructor
// or another system call in an argument, may have set it. A caller passes the
// value errno had right after the failed call.
//
// std::strerror is not required to be thread-safe, and the agent formats
// errors on more than one thread. A switch to strerror_r made here covers the
// callers of errnoText; the files that call std::strerror directly would need
// the same change.
[[nodiscard]] inline std::string errnoText(const int number)
{
    return std::string(std::strerror(number)) + " (errno=" + std::to_string(number) + ')';
}

} // namespace runtime_agent
