#include "agent/patch_registry.h"

namespace runtime_agent {

PatchRegistry& PatchRegistry::instance()
{
    // Allocated once and never deleted, so the managers stay valid until the
    // process ends (instance() in patch_registry.h).
    static PatchRegistry* const registry = new PatchRegistry();
    return *registry;
}

PatchManager& PatchRegistry::forEntry(void* const entry)
{
    const std::lock_guard<std::mutex> held(m_mutex);
    std::unique_ptr<PatchManager>& manager = m_managers[entry];
    if (manager == nullptr) {
        manager = std::make_unique<PatchManager>(m_write);
    }
    return *manager;
}

bool PatchRegistry::knows(void* const entry) const
{
    const std::lock_guard<std::mutex> held(m_mutex);
    return m_managers.find(entry) != m_managers.end();
}

std::vector<void*> PatchRegistry::entries() const
{
    const std::lock_guard<std::mutex> held(m_mutex);
    std::vector<void*> known;
    known.reserve(m_managers.size());
    for (const auto& [entry, manager] : m_managers) {
        known.push_back(entry);
    }
    return known;
}

} // namespace runtime_agent
