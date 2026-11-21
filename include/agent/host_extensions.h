#pragma once

// The newer module-ABI calls, for a module in a host built before them.
//
// A host built from master offers patch_bind_set, patch_unbind_set,
// patch_bind_slot and patch_bind_trap in RuntimeAgentHost. A host built before
// them gets master's patch service as a module (src/agent/patch_bind_bridge.cpp),
// which publishes the same calls as a table in the host's stash, in memory
// only, under hostExtensionsKey. A module asks here for one of them: it gets
// the host's own function when the host's struct_size covers it, otherwise the
// table's, otherwise null, and so calls the newer function on either host the
// same way.
//
// The table lives in the patch-service module, which is never unloaded, so a
// pointer taken from it stays callable; when that generation is released it
// drops the entry, and asking again then answers null, or a newer
// generation's table.

#include "agent/agent_abi.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

struct RuntimeAgentHostExtensions {
    std::uint32_t struct_size;
    decltype(RuntimeAgentHost::patch_bind_set) patch_bind_set;
    decltype(RuntimeAgentHost::patch_unbind_set) patch_unbind_set;
    decltype(RuntimeAgentHost::patch_bind_slot) patch_bind_slot;
    decltype(RuntimeAgentHost::patch_bind_trap) patch_bind_trap;
};

namespace host_extensions {

inline constexpr const char* hostExtensionsKey = "agent host extensions/table";

// The table the patch-service module published, or null.
inline const RuntimeAgentHostExtensions* table(const RuntimeAgentHost* host)
{
    if (host == nullptr
        || host->struct_size < offsetof(RuntimeAgentHost, stash_get) + sizeof host->stash_get
        || host->stash_get == nullptr) {
        return nullptr;
    }
    const RuntimeAgentHostExtensions* found = nullptr;
    unsigned char bytes[sizeof found];
    if (host->stash_get(host->agent_context, hostExtensionsKey, bytes, sizeof bytes)
        != static_cast<std::int64_t>(sizeof bytes)) {
        return nullptr;
    }
    std::memcpy(&found, bytes, sizeof found);
    return found;
}

// The host's own field when its struct covers it, else the table's.
#define QTRA_HOST_EXTENSION(accessor, field)                                                      \
    inline decltype(RuntimeAgentHost::field) accessor(const RuntimeAgentHost* host)               \
    {                                                                                             \
        if (host != nullptr                                                                       \
            && host->struct_size >= offsetof(RuntimeAgentHost, field) + sizeof host->field        \
            && host->field != nullptr) {                                                          \
            return host->field;                                                                   \
        }                                                                                         \
        const RuntimeAgentHostExtensions* extensions = table(host);                               \
        if (extensions != nullptr                                                                 \
            && extensions->struct_size                                                            \
                   >= offsetof(RuntimeAgentHostExtensions, field) + sizeof extensions->field) {   \
            return extensions->field;                                                             \
        }                                                                                         \
        return nullptr;                                                                           \
    }

QTRA_HOST_EXTENSION(patchBindSet, patch_bind_set)
QTRA_HOST_EXTENSION(patchUnbindSet, patch_unbind_set)
QTRA_HOST_EXTENSION(patchBindSlot, patch_bind_slot)
QTRA_HOST_EXTENSION(patchBindTrap, patch_bind_trap)

#undef QTRA_HOST_EXTENSION

} // namespace host_extensions
