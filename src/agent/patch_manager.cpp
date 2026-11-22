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
    // The gateway is permanent and carries this record's slot address as an
    // immediate, so the storage has to outlive whatever installed it. Freeing it
    // here would leave every later call loading a destination out of released
    // memory, and the manager going away is not a reason for the entry to stop
    // working. So the record is released deliberately: it is unreachable
    // afterwards and that is the intent, since nothing may ever reclaim it.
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
        error = "this entry already has a gateway; selecting what it reaches is a store and "
                "needs no further write";
        return false;
    }
    // Before anything is written, because a record that cannot be attributed is
    // worth nothing to whoever finds it later, and by then the bytes have
    // changed.
    if (!attributable(admission, error)) {
        return false;
    }
    if (!siteAcceptsGateway(site, error)) {
        return false;
    }

    auto record = std::make_unique<GatewayRecord>();
    record->site = site;
    record->continuation = GatewayLayout::continuationAddress(site.patchAddress);

    // Published before the gateway exists, so the first instruction that reads
    // it already finds the original. An install that changes bytes and then
    // fails still runs the original function.
    record->slot.store(record->continuation, std::memory_order_release);

    const std::vector<std::uint8_t> gateway = encodeGateway(&record->slot, site.availableBytes);
    if (gateway.empty()) {
        error = "the gateway could not be encoded for this site";
        return false;
    }

    // Recorded before acquiring, so a refusal reports what it was judged
    // against as well as a success.
    m_threadsAtInstall = observedThreadCount();

    // The bytes about to change, so a policy able to account for threads can
    // check that none of them is standing inside them.
    std::unique_ptr<QuiescenceLease> lease =
        quiescer.acquire(WriteRegion{site.patchAddress, gateway.size()}, error);
    if (lease == nullptr) {
        return false;
    }

    // Everything between here and releasing is the write and what it needs,
    // and none of it allocates. The site is checked again because everything
    // above happened while the target was still running, and it is checked with
    // the form that answers without saying why: a parked thread may hold the
    // allocator's lock, so composing a sentence here would be waiting for a
    // thread that is waiting for this one.
    const bool stillAcceptsGateway = siteAcceptsGateway(site);
    const TextWriteResult write = stillAcceptsGateway
        ? (writer != nullptr ? *writer : *m_write)
              .write(site.patchAddress, gateway.data(), gateway.size())
        : TextWriteResult{};

    lease.reset();

    if (!stillAcceptsGateway) {
        // Asked again now that everything is running, for the reason.
        //
        // The two forms ask the same questions in the same order, so this
        // normally fills in why. It can still come back saying the site is fine:
        // the threads are running again by now, and whatever made the site
        // unacceptable can have been undone in between. Refusing with an empty
        // error would leave a caller with a failure and nothing to print, so
        // that case says what happened instead.
        if (siteAcceptsGateway(site, error)) {
            error = "the prepared area was not usable at the moment the write would have "
                    "happened, and it is usable again now, so nothing was written and there "
                    "is no lasting reason to report";
        }
        return false;
    }

    // From here the bytes have changed, whatever the outcome, so what admitted
    // that write is what describes the entry from now on.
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

    // The whole gateway was copied and the mapping could not be made executable
    // again. There is no outcome here that copies part of an instruction
    // stream, so the entry holds a complete, working gateway: its slot names
    // the continuation, so the original function runs, and choosing a
    // replacement afterwards is a store like any other.
    //
    // So this is an installed gateway with one thing wrong with it, and what is
    // wrong is a page that should not be writable. Calling it a state needing
    // the entry's bytes put back would say the bytes are wrong, which they are
    // not.
    m_record = std::move(record);
    m_installedUnder = admission;
    m_mappingLeftWritable = true;
    m_state = PatchState::GatewayOriginal;
    error += "; the gateway is installed and runs the original, and the page it is on is "
             "still writable, which repairing needs no code write and no stop";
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
        error = "this entry already has a gateway; selecting what it reaches is a store and "
                "needs no further write";
        return false;
    }
    if (!attributable(admission, error)) {
        return false;
    }

    m_threadsAtInstall = observedThreadCount();

    // The copy is what runs when nothing is selected, so it is what the word
    // holds to begin with. Installing with the copy as the destination means
    // the entry reaches the original function from the first instruction after
    // the write, and binding a replacement afterwards is a store.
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
    // The jump written here reads its destination from a word, which is an
    // indirect branch, so where the build asks for landing pads whatever it
    // reaches has to begin with one. The plan keeping the function's own pad is
    // what says this build asks for them, and bind checks each replacement
    // against this.
    record->site.requiresEndbr64 = plan.keepsLandingPad;
    record->continuation = installed.original;
    // Installing already left the word naming the copy, so nothing is stored
    // here. Writing it again would give one fact two owners that could drift.
    record->selection = installed.selection;

    m_record = std::move(record);
    m_relocated = std::move(installed);
    m_installedUnder = admission;
    m_state = PatchState::GatewayOriginal;

    if (!wrote) {
        // The bytes changed and the mapping could not be put back. The entry
        // works and reaches the original; a permission needs restoring.
        m_mappingLeftWritable = true;
    }
    return true;
}

namespace {

// One counter for every entry, so an id names one binding in the whole process
// and a release needs nothing else to find it.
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
        error = "this entry has no gateway, so there is nothing to select through; install "
                "one first";
        return false;
    }

    // Against the site the gateway was installed at, which is the one the jump
    // will actually be taken from.
    if (!replacementIsReachable(m_record->site, replacement, error)) {
        return false;
    }

    // What this binding displaces, which is what a replacement chains to.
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
            ? "this entry has no gateway"
            : "a replacement is still selected through this entry; release it first";
        return false;
    }
    if (!m_relocated.has_value()) {
        error = "this entry's gateway is in an area the build prepared, whose NOPs no write "
                "that keeps other threads out can cover, so it stays";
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
        // Recomputed from what is still live, so releasing something that was
        // not selected leaves the slot alone and releasing the selected one
        // falls back to the newest predecessor, not to the original.
        publishSelection();
        return PatchUnbindResult::Released;
    }
    error = "no such binding";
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
