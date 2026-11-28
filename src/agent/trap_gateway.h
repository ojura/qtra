#pragma once

// A trap gateway redirects a function by writing one byte. It is used where
// the jump redirect refuses the function's entry.
//
// The jump redirect writes five to seven bytes over a function's opening, and
// refuses a function where that write is unsafe: when the first instruction is
// one byte long (the wait-for-threads write first stores a two-byte spin
// there); when the body has a branch into the overwritten bytes, or an
// indirect jump (its target is computed when it runs and may be inside them);
// or when a call, or an instruction that leaves the function without coming
// back, is among those bytes.
//
// A trap gateway writes INT3 (0xCC) over the first byte of the first
// instruction. One byte is written in one store, so a thread executes either
// the old instruction or the INT3, and a thread's instruction pointer is
// always at the start of an instruction, so a thread meets the change only
// when it starts the first instruction. A branch to any other place in the
// body arrives at unchanged bytes. A recursive call traps like any other call,
// and so does a jump to the landing pad before the first instruction: such a
// jump is a tail call of the function to itself. A jump to the first
// instruction itself closes a loop, and every pass of that loop would trap
// and enter the replacement. So the install decodes the whole body with the
// planner's decoder, refuses when it finds a direct jump to the first
// instruction, and refuses when the decoding stops before the end of the body.
// An indirect jump anywhere in the body could also arrive at the first
// instruction, so a body with one is refused unless the caller accepts it
// (TrapEvidence::acceptIndirectJumps). Three of the jump redirect's reasons
// above therefore do not apply: a one-byte first instruction, a branch into
// the later bytes of the opening, and a call or an exit after the first
// instruction. The copy has to be allowed to move the first instruction: the
// decoder approves its form, it does not address memory relative to its own
// position, and it does not branch or hand control on in another way.
//
// The gateways' SIGTRAP handler is installed by the first install and stays
// installed. When the trapping address is a gateway's entry, the handler sets
// the thread's instruction pointer to the gateway's selected destination, the
// replacement or the copy of the original, and leaves every other register as
// the call left it, so the replacement is entered as the function would have
// been. During a set publication the destination comes from the banks
// (selection_publication.h). Any other SIGTRAP goes to the handler that was
// installed before the gateways' handler, or is ignored when that was the
// action, or gets the default action. When other code installs its own
// SIGTRAP handler later, that handler receives every gateway's trap, and when
// it lets the trapped thread continue, the thread resumes after the INT3,
// inside the first instruction. sigtrapAction() reads whether the gateways'
// handler is still the process's action for SIGTRAP, and the listing and the
// host's hello report it, so a reader sees a replaced handler before a trap
// reaches it.
//
// The handler does not run on a thread that blocks SIGTRAP. The INT3 raises a
// synchronous SIGTRAP, and the kernel sends it with force_sig (x86's
// do_int3_user calls do_trap, and do_trap calls force_sig). When the signal is
// blocked in that thread, force_sig_info_to_task unblocks it and resets the
// process's action for SIGTRAP to the default (kernel/signal.c in Linux 7.0;
// signal(7) gives SIGTRAP's default action as a core dump). So the first entry
// of a trapped function on such a thread ends the whole process. Threads that
// block every signal are common: Mesa starts its worker threads that way, and
// qtra's own patch service selftest does so on purpose.
//
// installTrapGateway applies this rule when it writes the INT3: while any
// thread of the process blocks SIGTRAP, it installs the gateway only with
// evidence of which threads enter the function. The evidence is either the
// caller's statement that the function is entered only on the thread that
// makes the bind (TrapEvidence::onlyBindingThread), or the build's coverage
// manifest showing that every caller runs on that thread, and the install
// then checks that this thread does not block SIGTRAP. Without the evidence
// the install is refused, and the refusal lists the threads that block
// SIGTRAP, by id and name. When SIGTRAP is unblocked in every thread, the
// gateway is installed, and the listing gives that as the basis. The install
// does not see a thread that starts later and blocks SIGTRAP: only the
// caller's statement or the manifest covers such a thread, and when that
// evidence is wrong the process ends. The hazard comes from the byte and not
// from a binding: a gateway whose bindings are all released still traps, into
// the original, until its byte is put back.
//
// The install is refused while a tracer is attached to the process. The
// kernel reports every trap to the tracer before the process sees it, and
// gdb's default for SIGTRAP is to stop and not pass the signal on, so the
// thread then resumes after the INT3, inside the first instruction. Detaching
// the tracer removes this refusal.
//
// The copy of the original runs the moved first instruction and then jumps to
// the second through an absolute jump, so the copy can be placed at any
// address.
//
// Every call through a trap gateway goes through the kernel (the trap and the
// return from the handler) and takes a few microseconds, while the jump
// redirect adds too little to measure. That cost is acceptable for a counter,
// a printf or a timer on most functions, and too high for a function called
// on every frame.

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace runtime_agent {

struct GatewaySelectionBanks;

struct TrapGateway {
    void* entry = nullptr;
    // The copy that runs the original: the moved first instruction, then the
    // rest of the function. A replacement calls it to reach the original.
    void* original = nullptr;
    // The word that selects where a trapped thread resumes: the replacement,
    // or original.
    std::atomic<void*>* selection = nullptr;
    std::atomic<const GatewaySelectionBanks*>* pendingSelection = nullptr;
    // The byte that the INT3 replaced; removeTrapGateway puts it back.
    std::uint8_t savedByte = 0;
    std::size_t firstInstructionBytes = 0;
};

// TrapEvidence holds the facts established by the bind before the INT3 is
// written: which threads enter the function, and whether the caller accepts
// an indirect jump in its body.
struct TrapEvidence {
    // The caller's statement: the function is entered only on the thread that
    // makes the bind (RUNTIME_AGENT_PATCH_ENTERED_ONLY_ON_BINDING_THREAD).
    bool onlyBindingThread = false;
    // Set when the build's coverage manifest shows that every caller runs on
    // the thread that makes the bind (authorizesLiveTextWrite).
    // manifestEvidence holds the manifest's record of it.
    bool callersOnBindingThreadByManifest = false;
    std::string manifestEvidence;
    // The caller accepts an indirect jump in the body, although such a jump
    // could arrive at the first instruction
    // (RUNTIME_AGENT_PATCH_ACCEPT_INDIRECT_JUMPS).
    bool acceptIndirectJumps = false;
};

// A thread of this process, by its id and its name (/proc/self/task/*/comm).
struct ProcessThread {
    long tid = 0;
    std::string name;
};

// Lists the threads of this process that block the signal now, from SigBlk in
// /proc/self/task/*/status. Returns false with error set when
// /proc/self/task cannot be opened. A thread that ends before its status file
// is read is left out of the list.
[[nodiscard]] bool threadsBlocking(int signal, std::vector<ProcessThread>& threads,
                                   std::string& error);

// TrapSiteRecord holds the facts established by the install of the gateway at
// a site, for the listing.
struct TrapSiteRecord {
    bool found = false;
    // The basis of the install: "the caller's statement", "the coverage
    // manifest", or "every thread left SIGTRAP unblocked".
    std::string basis;
    std::string detail;
    // The threads that blocked SIGTRAP when the INT3 was written.
    std::vector<ProcessThread> blockingAtInstall;
    // The number of indirect jumps in the body. The caller accepted all of
    // them.
    std::size_t indirectJumpsAccepted = 0;
};

// Checks whether a trap gateway can be put at this entry with this evidence,
// without writing anything, and sets error to the reason when it cannot.
[[nodiscard]] bool trapGatewayUsable(void* entry, const TrapEvidence& evidence, std::string& error);

// Puts a trap gateway at entry, by the rule above. The gateway's word selects
// the original until PatchService::bindTrap stores a replacement in it. The
// gateway's copy and word are kept for the life of the process, as the jump
// redirect's are: a thread may be inside the copy, or trapped and about to
// read the word, at any moment.
[[nodiscard]] bool installTrapGateway(void* entry, const TrapEvidence& evidence,
                                      TrapGateway& gateway, std::string& error);

// Puts the first byte back. The word is set to select the original first, so
// a thread that trapped before the byte was put back still runs the function.
// Returns true if the byte was restored. When the page's permissions cannot
// be restored after the store, it still returns true, because the gateway is
// removed, and sets error to the permission failure.
[[nodiscard]] bool removeTrapGateway(const TrapGateway& gateway, std::string& error);

// Returns the record of the latest install at the gateway's site
// (gateway.entry).
[[nodiscard]] TrapSiteRecord trapSiteRecord(const TrapGateway& gateway);

// Returns how many times the handler has redirected a trap at the gateway's
// site (gateway.entry) since the first install there.
[[nodiscard]] std::uint64_t trapsTakenAt(const TrapGateway& gateway) noexcept;

// Returns SIGTRAP's current action, as sigaction reports it: "gateways" for
// the gateways' handler; "other" when another handler has replaced it, and
// that handler then receives every gateway's trap; "default" or "ignore" when
// the gateways' handler was never installed or something reset the action;
// or "unreadable: " followed by the reason.
[[nodiscard]] std::string sigtrapAction();

// Describes what happens to a call that arrives at a gateway under that
// action, when the action is not the gateways' handler; empty when it is.
[[nodiscard]] std::string trapOutcomeUnder(const std::string& action);

// Totals over all of the process's trap gateways, for the host's hello.
struct TrapGatewayTotals {
    // The number of sites known to the handler, whether their gateway is
    // installed now or was removed.
    std::size_t sites = 0;
    // The traps taken at all of them: the sum of the sites' counts.
    std::uint64_t trapsTaken = 0;
    // Whether the gateways' handler has been installed. The first install
    // installs it.
    bool handlerInstalled = false;
    std::string sigtrapAction;
};
[[nodiscard]] TrapGatewayTotals trapGatewayTotals();

} // namespace runtime_agent
