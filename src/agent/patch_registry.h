#pragma once

// PatchRegistry owns the state behind every patched entry, for the life of the
// process.
//
// A gateway written into a function's entry loads its destination from a slot
// in the entry's GatewayRecord, and a thread can be between that load and the
// jump at any moment, also after a relocated gateway has been removed. So the
// code does not free a record: freeing it would need proof that every thread
// that loaded the slot has also taken the jump, and the code does not
// establish that.
//
// The owner of this state therefore has to outlive every caller that asks for
// a patch. The registry is that owner. It holds each manager for the life of
// the process and hands out references, so a caller does not have to remember
// not to destroy a manager.
//
// The registry holds the state of patched entries only. The lifetime of a
// loaded module depends on what may still call into it, and keeping modules
// and entries in one object would tie each to the other's rules.

#include "agent/entry_hotpatch.h"
#include "agent/patch_manager.h"

#include <memory>
#include <mutex>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

namespace runtime_agent {

class PatchRegistry final {
public:
    // A null writer is refused here as well as in PatchManager, so a registry
    // with a null writer is refused when it is built and does not fail later,
    // on the first entry asked for.
    explicit PatchRegistry(std::shared_ptr<TextWriter> writer = processTextWriter())
        : m_write(std::move(writer))
    {
        if (m_write == nullptr) {
            throw std::invalid_argument("a patch registry needs something to write with");
        }
    }

    PatchRegistry(const PatchRegistry&) = delete;
    PatchRegistry& operator=(const PatchRegistry&) = delete;

    // The registry the process uses, allocated on first use and never
    // destroyed, so every reference that forEntry hands out stays valid until
    // the process ends, also while it exits. The memory is released with the
    // rest of the process when it ends.
    [[nodiscard]] static PatchRegistry& instance();

    // Returns the manager for this entry, created on the first call for the
    // entry and kept afterwards.
    //
    // The map is keyed by the entry, so two callers that ask for the same
    // function get the same manager, and they cannot install two gateways over
    // each other. A caller may keep the reference for as long as it likes; the
    // manager belongs to the registry.
    //
    // The function is safe to call from any thread: the map is locked, and the
    // reference stays valid however the map grows afterwards, because each
    // manager is a separate allocation.
    //
    // The lock only covers finding and creating a manager. A manager's
    // operations after it is handed out, and its status, are not guarded here,
    // so patching has to run on one thread. The requirement comes from
    // the write: a write into an entry has to happen on a thread that is
    // allowed to write it, and a lock in this class does not establish that,
    // because it only orders the callers of the registry.
    [[nodiscard]] PatchManager& forEntry(void* entry);

    // Returns whether the registry has created a manager for this entry. That
    // is a question about the registry and not about the entry's condition: a
    // manager can exist for an entry without a gateway.
    [[nodiscard]] bool knows(void* entry) const;

    // Returns every entry that has a manager, for reporting.
    [[nodiscard]] std::vector<void*> entries() const;

private:
    // Guards the map only. The caller orders a manager's operations after the
    // manager is handed out: a write into an entry has to happen on a thread
    // that may write it, and that requirement is stronger than a lock here
    // could express.
    mutable std::mutex m_mutex;
    std::shared_ptr<TextWriter> m_write;
    std::unordered_map<void*, std::unique_ptr<PatchManager>> m_managers;
};

} // namespace runtime_agent
