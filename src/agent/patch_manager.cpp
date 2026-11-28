#include "agent/patch_manager.h"

#include "agent/quiescence_providers.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstring>
#include <utility>

namespace runtime_agent {

const char* describe(const PatchState state) noexcept
{
    switch (state) {
    case PatchState::NoGateway:
        return "pristine";
    case PatchState::GatewayOriginal:
        return "original";
    case PatchState::GatewayReplacement:
        return "replacement";
    }
    return "unknown";
}

PatchManager::~PatchManager()
{
    // A gateway in a prepared area contains this record's slot address as an
    // immediate, and a thread can be between loading the destination and
    // jumping at any moment, so the record has to outlive whatever installed
    // it. Freeing it here would leave every later call loading a destination
    // from released memory, and the manager going away is not a reason for the
    // entry to stop working. So the unique_ptr lets go of the record without
    // deleting it: the record is unreachable afterwards, on purpose, because it
    // must stay allocated for the life of the process.
    (void)m_record.release();
}

bool PatchManager::installGateway(const PatchSite& site,
                                  const LiveTextWriteAdmission& admission,
                                  Quiescer& quiescer,
                                  std::string& error,
                                  TextWriter* const writer)
{
    error.clear();
    if (!site.valid()) {
        error = "a resolved site is required to install a gateway";
        return false;
    }
    if (m_state != PatchState::NoGateway) {
        error = "this entry already has a gateway; selecting its destination is a store and "
                "does not need another write";
        return false;
    }
    // Checked before anything is written: a later reader of a record that
    // cannot be attributed cannot tell what admitted the write, and by then the
    // bytes have changed.
    if (!attributable(admission, error)) {
        return false;
    }
    if (!siteAcceptsGateway(site, error)) {
        return false;
    }

    auto record = std::make_unique<GatewayRecord>();
    record->site = site;
    record->continuation = GatewayLayout::continuationAddress(site.patchAddress);

    // Stored before the gateway exists, so the first gateway instruction that
    // reads the slot already finds the original. An install that changes bytes
    // and then fails still runs the original function.
    record->slot.store(record->continuation, std::memory_order_release);

    const std::vector<std::uint8_t> gateway = encodeGateway(&record->slot, site.availableBytes);
    if (gateway.empty()) {
        error = "the gateway could not be encoded for this site";
        return false;
    }

    // Recorded before acquire, so a refusal, like a success, reports the thread
    // count at the time of the decision.
    m_threadsAtInstall = observedThreadCount();

    // The quiescer is given the bytes about to change, so a quiescer that
    // accounts for threads can check that every thread is outside them.
    std::unique_ptr<QuiescenceLease> lease =
        quiescer.acquire(WriteRegion{site.patchAddress, gateway.size()}, error);
    if (lease == nullptr) {
        return false;
    }

    // Between here and releasing the lease, the code only checks the site
    // again and makes the write, and it does not allocate. The site is checked
    // again because everything above happened while the target was still
    // running, and the check uses the form of siteAcceptsGateway that does not
    // say why: a parked thread may hold the allocator's lock, so composing a
    // sentence here would wait for a thread that is waiting for this one.
    const bool stillAcceptsGateway = siteAcceptsGateway(site);
    const TextWriteResult write = stillAcceptsGateway
        ? (writer != nullptr ? *writer : *m_write)
              .write(site.patchAddress, gateway.data(), gateway.size())
        : TextWriteResult{};

    lease.reset();

    if (!stillAcceptsGateway) {
        // Asked again, now that the threads are running, to get the reason.
        //
        // The two forms of siteAcceptsGateway ask the same questions in the
        // same order, so this call normally fills in the reason. It can still
        // report that the site is acceptable: the threads are running again by
        // now, and whatever made the site unacceptable can have been undone in
        // between. Refusing with an empty error would leave the caller with a
        // failure and no message, so in that case the error says what
        // happened.
        if (siteAcceptsGateway(site, error)) {
            error = "the prepared area was not usable at the moment the write would have "
                    "happened, and it is usable again now, so the entry was not written and there "
                    "is no lasting reason to report";
        }
        return false;
    }

    // Once the write has changed the bytes, the admission of this write
    // describes the entry from then on, whether or not the write completed.
    if (write.complete()) {
        m_installedUnder = admission;
        m_record = std::move(record);
        m_state = PatchState::GatewayOriginal;
        return true;
    }

    error = write.message();
    if (!write.changedBytes()) {
        return false;
    }

    // The whole gateway was copied, and the mapping could not be made
    // executable again. The writer does not copy part of an instruction
    // stream, so the entry holds a complete, working gateway: its slot holds
    // the continuation, so the original function runs, and choosing a
    // replacement afterwards is a store like any other.
    //
    // So this is an installed gateway with one fault: its page is still
    // writable. A state that required putting the entry's bytes back would
    // claim that the bytes are wrong, and they are correct.
    m_record = std::move(record);
    m_installedUnder = admission;
    m_mappingLeftWritable = true;
    m_state = PatchState::GatewayOriginal;
    error += "; the gateway is installed and runs the original, and its page is "
             "still writable; repairing that needs neither a code write nor a stop";
    return true;
}

const PatchManager::Generation* PatchManager::newestLive(
    const std::unordered_set<std::uint64_t>* excluded) const noexcept
{
    for (auto it = m_generations.rbegin(); it != m_generations.rend(); ++it) {
        if (!it->released && (excluded == nullptr || !excluded->contains(it->id))) {
            return &(*it);
        }
    }
    return nullptr;
}

void PatchManager::publishSelection() noexcept
{
    if (m_record == nullptr) {
        return;
    }
    const Generation* live = newestLive();
    void* target = live != nullptr ? live->replacement : m_record->continuation;
    m_record->selected().store(target, std::memory_order_release);
    m_state = live != nullptr ? PatchState::GatewayReplacement : PatchState::GatewayOriginal;
}

void* PatchManager::continuation() const noexcept
{
    return m_record != nullptr ? m_record->continuation : nullptr;
}

bool PatchManager::installRelocatedGateway(const ProloguePlan& plan,
                                           const LiveTextWriteAdmission& admission,
                                           Quiescer& quiescer,
                                           std::string& error,
                                           TextWriter* const writer)
{
    error.clear();
    if (!plan.valid()) {
        error = "a planned site is required to relocate a prologue";
        return false;
    }
    if (m_state != PatchState::NoGateway) {
        error = "this entry already has a gateway; selecting its destination is a store and "
                "does not need another write";
        return false;
    }
    if (!attributable(admission, error)) {
        return false;
    }

    m_threadsAtInstall = observedThreadCount();

    // The copy runs while the entry selects the original, so the word holds the
    // copy's address from the start. Installing with the copy as the
    // destination means that the entry reaches the original function from the
    // first instruction after the write, and binding a replacement afterwards
    // is a store.
    RelocatedPrologue installed;
    const bool wrote = installRelocatedPrologue(plan, nullptr, quiescer,
                                                writer != nullptr ? *writer : *m_write,
                                                installed, error);
    if (!wrote && installed.selection == nullptr) {
        return false;
    }

    auto record = std::make_unique<GatewayRecord>();
    record->site = PatchSite{};
    record->site.entry = plan.entry;
    record->site.patchAddress = plan.patchAddress;
    record->site.availableBytes = plan.takenBytes;
    // The jump at the entry reads its destination from a word, so it is an
    // indirect branch, and where the build asks for landing pads, every
    // destination of the jump has to begin with one. plan.keepsLandingPad is
    // set when the plan keeps the function's own landing pad, and that shows
    // that this build asks for landing pads; bind checks each replacement
    // against requiresEndbr64.
    record->site.requiresEndbr64 = plan.keepsLandingPad;
    record->continuation = installed.original;
    // The install already left the copy's address in the word, so the word is
    // not stored again here: storing it here as well would make two places
    // responsible for the word's value.
    record->selection = installed.selection;

    m_record = std::move(record);
    m_relocated = std::move(installed);
    m_installedUnder = admission;
    m_state = PatchState::GatewayOriginal;

    if (!wrote) {
        // The bytes changed, and the mapping's permissions could not be put
        // back. The entry works and reaches the original; only a permission
        // needs restoring.
        m_mappingLeftWritable = true;
    }
    return true;
}

namespace {

// One counter for every entry, so an id identifies one binding in the whole
// process, and a release finds the binding from the id alone.
std::atomic<std::uint64_t> nextBinding{1};

std::uint64_t nextBindingId() noexcept
{
    return nextBinding.fetch_add(1, std::memory_order_relaxed);
}

} // namespace

std::uint64_t PatchManager::takeBindingId() noexcept
{
    return nextBindingId();
}

bool PatchManager::prepareBinding(void* replacement,
                                  PatchBinding& binding,
                                  std::string& error) const
{
    error.clear();
    binding = PatchBinding{};
    if (replacement == nullptr) {
        error = "a replacement is required";
        return false;
    }
    if (m_state == PatchState::NoGateway) {
        error = "this entry does not have a gateway to select through; install "
                "one first";
        return false;
    }

    // Checked against the site where the gateway was installed, because the
    // jump is taken from that site.
    if (!replacementIsReachable(m_record->site, replacement, error)) {
        return false;
    }

    // The destination displaced by this binding; a replacement chains to it.
    const Generation* displaced = newestLive();
    binding.previous = displaced != nullptr ? displaced->replacement : m_record->continuation;
    binding.original = m_record->continuation;
    binding.id = nextBindingId();
    return true;
}

void PatchManager::reserveBinding()
{
    if (m_generations.size() == m_generations.capacity()) {
        m_generations.reserve(m_generations.size() + std::max(m_generations.size(), std::size_t{1}));
    }
}

void PatchManager::recordBinding(const PatchBinding& binding, void* replacement,
                                 const std::uint64_t owner) noexcept
{
    m_generations.push_back(Generation{binding.id, owner, replacement, false});
    m_state = PatchState::GatewayReplacement;
}

void PatchManager::commitBinding(const PatchBinding& binding,
                                 void* replacement,
                                 const std::uint64_t owner)
{
    reserveBinding();
    recordBinding(binding, replacement, owner);
    publishSelection();
}

std::atomic<void*>* PatchManager::selectionWord() noexcept
{
    return &m_record->selected();
}

void* PatchManager::destinationWithout(const std::unordered_set<std::uint64_t>& ids) const noexcept
{
    const Generation* live = newestLive(&ids);
    return live != nullptr ? live->replacement : m_record->continuation;
}

void PatchManager::recordRelease(const std::unordered_set<std::uint64_t>& ids) noexcept
{
    for (Generation& generation : m_generations) {
        if (ids.contains(generation.id)) {
            generation.released = true;
        }
    }
    m_state = newestLive() != nullptr ? PatchState::GatewayReplacement : PatchState::GatewayOriginal;
}

PatchUnbindCheck PatchManager::checkUnbind(const std::uint64_t id,
                                           const std::uint64_t owner) const noexcept
{
    for (const Generation& generation : m_generations) {
        if (generation.id != id) {
            continue;
        }
        if (generation.owner != owner) {
            return PatchUnbindCheck::WrongOwner;
        }
        return generation.released ? PatchUnbindCheck::NotLive : PatchUnbindCheck::Releasable;
    }
    return PatchUnbindCheck::NotLive;
}

std::vector<std::pair<std::uint64_t, std::uint64_t>> PatchManager::liveBindings() const
{
    std::vector<std::pair<std::uint64_t, std::uint64_t>> live;
    for (const Generation& generation : m_generations) {
        if (!generation.released) {
            live.emplace_back(generation.id, generation.owner);
        }
    }
    return live;
}

bool PatchManager::removeGateway(Quiescer& quiescer, TextWriter* const writer, std::string& error)
{
    error.clear();
    if (m_state != PatchState::GatewayOriginal) {
        error = m_state == PatchState::NoGateway
            ? "this entry does not have a gateway"
            : "a replacement is still selected through this entry; release it first";
        return false;
    }
    if (!m_relocated.has_value()) {
        error = "this entry's gateway is in an area prepared by the build, and it stays there: "
                "removing it would put back the area's one-byte NOPs, SpinAndDrain does not "
                "write over a one-byte first instruction, and so the next bind would need a "
                "write at a request boundary or a stop of every thread";
        return false;
    }
    if (!restoreRelocatedPrologue(*m_relocated, quiescer, writer != nullptr ? *writer : *m_write,
                                  error)) {
        return false;
    }
    // The record stays allocated: a thread can still be between loading the
    // word and jumping, and a replacement may hold the copy's address.
    (void)m_record.release();
    m_relocated.reset();
    m_installedUnder.reset();
    m_state = PatchState::NoGateway;
    return true;
}

bool PatchManager::holds(const std::uint64_t id) const noexcept
{
    return std::any_of(m_generations.begin(), m_generations.end(),
                       [id](const Generation& generation) { return generation.id == id; });
}

bool PatchManager::bind(void* replacement,
                        const std::uint64_t owner,
                        PatchBinding& binding,
                        std::string& error)
{
    if (!prepareBinding(replacement, binding, error)) {
        return false;
    }
    commitBinding(binding, replacement, owner);
    return true;
}

PatchUnbindResult PatchManager::unbindWithResult(const std::uint64_t id,
                                                 const std::uint64_t owner,
                                                 std::string& error)
{
    error.clear();
    for (Generation& generation : m_generations) {
        if (generation.id != id) {
            continue;
        }
        if (generation.owner != owner) {
            error = "this binding belongs to another module";
            return PatchUnbindResult::WrongOwner;
        }
        if (generation.released) {
            error = "this binding was already released";
            return PatchUnbindResult::NotLive;
        }
        generation.released = true;
        // The selection is recomputed from the bindings that are still live, so
        // releasing a binding that was not selected leaves the slot alone, and
        // releasing the selected one falls back to the newest predecessor and
        // not to the original.
        publishSelection();
        return PatchUnbindResult::Released;
    }
    error = "there is no such binding";
    return PatchUnbindResult::NotLive;
}

bool PatchManager::unbind(const std::uint64_t id,
                          const std::uint64_t owner,
                          std::string& error)
{
    return unbindWithResult(id, owner, error) == PatchUnbindResult::Released;
}

PatchStatus PatchManager::status() const
{
    PatchStatus status;
    status.state = m_state;
    status.installedUnder = m_installedUnder;
    status.threadsAtInstall = m_threadsAtInstall;
    status.mappingLeftWritable = m_mappingLeftWritable;
    if (m_record != nullptr) {
        status.site = m_record->site;
        status.slotAddress = &m_record->selected();
        if (const Generation* live = newestLive(); live != nullptr) {
            status.replacement = live->replacement;
            status.selectedBinding = live->id;
            status.selectedOwner = live->owner;
        }
    }
    for (const Generation& generation : m_generations) {
        if (!generation.released) {
            ++status.liveBindings;
        }
    }
    return status;
}

} // namespace runtime_agent
