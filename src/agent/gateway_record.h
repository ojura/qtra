#pragma once

// GatewayRecord holds the state of one installed gateway.
//
// An entry rewritten to jump to a fixed address has to be rewritten again to
// point somewhere else. That write spans several bytes, so it is not one
// atomic store, and it needs every thread accounted for. An entry rewritten to
// jump through a slot is written once. Choosing what runs afterwards is a
// store to the slot, and an aligned pointer-sized store on x86-64 is atomic: a
// thread reading the slot gets the old address or the new one.
//
// So the code write happens once, when the gateway is installed, and every
// later change is a single store, made without quiescing the threads.
//
// A record is allocated when its gateway is installed and is not moved or
// freed afterwards: PatchManager's destructor releases its unique_ptr to the
// record without deleting the record. The manager holds the record in a
// unique_ptr because it allocated the record, and the unique_ptr does not mean
// that the manager may free it. Code reached through the slot stays loaded,
// and a thread can be between the gateway's load and its jump at any instant.
// Reclaiming a record would need a check that every thread is outside that
// window, and the host does not have such a check. The host keeps every
// loaded module for the life of the process in the same way.

#include "agent/patch_site.h"

#include <atomic>
#include <cstdint>

namespace runtime_agent {

struct GatewayRecord {
    // The gateway loads its destination from this word when the gateway can
    // reach the record. A gateway written into a prepared area loads the word
    // through a register, and a register can hold any address, so such a
    // gateway always uses this word.
    //
    // The word is lock-free and pointer-aligned, so selecting a replacement is
    // a single atomic store and not a code write.
    alignas(sizeof(void*)) std::atomic<void*> slot{nullptr};

    // The word where the selection is published.
    //
    // When this is null, the selection is published in slot. An entry without
    // a prepared area is rewritten to a jump that reads its destination from
    // an address given as a distance from the jump. Such a distance reaches
    // two gigabytes, while this record is wherever the allocator put it. So
    // that install provides a word near the entry and points selection at it.
    // Code that chooses what runs stores through selected() and works the same
    // way for both arrangements.
    std::atomic<void*>* selection = nullptr;

    [[nodiscard]] std::atomic<void*>& selected() noexcept
    {
        return selection != nullptr ? *selection : slot;
    }

    // Where a call goes while the selection holds the continuation, as it
    // does when an install starts. In a prepared area it is the address
    // immediately after the jump: an ENDBR64 followed by the remaining NOPs,
    // and the NOPs fall through into the function's own instructions, so the
    // call runs the original. For an entry whose opening was relocated, it is
    // the relocated copy of the original.
    void* continuation = nullptr;

    PatchSite site;


    // The gateway loads this storage as one pointer word, so the atomic has to
    // be represented as exactly that word. GNU/x86-64 provides this, and the
    // C++ standard does not guarantee it, so the static_asserts below check it.
    static_assert(std::atomic<void*>::is_always_lock_free,
                  "the gateway loads this word directly, so it cannot contain a lock");
    static_assert(sizeof(std::atomic<void*>) == sizeof(void*),
                  "the gateway reads one pointer, so the atomic cannot be wider than one");
    static_assert(alignof(std::atomic<void*>) >= sizeof(void*),
                  "an unaligned slot does not have an atomic store");
};

} // namespace runtime_agent
