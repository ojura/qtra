#pragma once

#include <string>

namespace runtime_agent {

// Return the PROT_ flags for the mapping containing address, from /proc/self/maps.
[[nodiscard]] bool pageProtectionOf(const void* address, int& protection, std::string& error);

} // namespace runtime_agent
