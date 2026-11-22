#pragma once

// Redirecting a function whose entry the jump redirect refuses, by one byte.
//
// The jump redirect writes five to seven bytes over a function's opening, and
// refuses a function where that is not safe: a one-byte first instruction
// (the spin of the wait-for-threads write needs two), an indirect jump or a
// branch into the bytes taken anywhere in the body (nothing read here could
// show a thread does not land inside them), or a call or an exit among them.
//
// A trap gateway writes one byte: INT3 (0xCC) over the first byte of the first
// instruction. One byte is written in one store, so no thread can execute half
// of an old instruction and half of a new one, and a thread is never inside an
// instruction (it stands between two), so the first byte is the only place a
// thread can meet the change. A branch anywhere into the function's body lands
// on unchanged bytes, except one to the first instruction itself, which traps.
// A call there is a recursive call and traps like any call, and so does a jump
// to the landing pad before it, a tail call of the function to itself. A jump
// to the first instruction itself closes a loop whose every pass would enter
// the replacement, so the install sweeps the body with the planner's decoder
// and refuses a direct jump there, and refuses when the sweep cannot finish.
// An indirect jump anywhere in the body could arrive there too, so it is
// refused unless the caller accepts it (TrapEvidence::acceptIndirectJumps).
// So of the jump redirect's reasons above, a one-byte first instruction, a
// branch into the later bytes of the opening, and a call or an exit after the
// first instruction do not apply; the first instruction has to be one this can
// move (the decoder's approved forms, without a position-dependent operand).
//
// The trap is handled by a SIGTRAP handler the gateway installs once: when the
// trapping address is a gateway's entry, the thread resumes at what the
// gateway's word selects, the replacement or the copy of the original, with
// every register as the call left it, so the replacement is entered as the
// function would have been. Any other SIGTRAP goes to the handler that was
// installed before, or to the default action. The handler is installed at the
// first install and never removed. Code that installs its own SIGTRAP handler
// later takes every gateway's trap, and a thread that handler lets go on
// resumes after the INT3, inside the first instruction. sigtrapAction() reads
// whether the gateways' handler is still the process's action, and the
// listing and the host's hello report it, so a displaced handler is seen
// before a trap is taken.
//
// A thread that blocks SIGTRAP never reaches that handler. The INT3 raises a
// synchronous SIGTRAP, which the kernel sends with force_sig (x86's
// do_int3_user calls do_trap, which calls force_sig); when the signal is
// blocked in that thread, force_sig_info_to_task unblocks it and resets the
// process's action for SIGTRAP to the default (kernel/signal.c in Linux 7.0;
// signal(7) gives SIGTRAP's default action as a core dump). So the first entry
// of a trapped function on such a thread ends the whole process. Threads that
// block every signal are common: Mesa starts its worker threads that way, and
// so does qtra's own patch service selftest, on purpose.
//
// The rule, applied when the INT3 is written (installTrapGateway): while any
// thread of the process blocks SIGTRAP, the gateway is installed only on the
// evidence of which threads enter the function, which is either the caller's
// statement that it is entered only on the thread the bind is made on
// (TrapEvidence::onlyBindingThread) or the build's coverage manifest showing
// every caller runs on that thread; that thread's own mask is then checked.
// Without the evidence it is refused, and the refusal lists the threads that
// block SIGTRAP, by id and name. While no thread blocks it, the gateway is
// installed, and the listing says that was the basis. A thread started later
// that blocks SIGTRAP is not seen at the install: the statement, or the
// manifest, is what covers it, and when it is wrong the process ends. The
// byte, not a binding, is what makes the hazard: a gateway whose bindings are
// all released still traps, into the original, until its byte is put back.
//
// A tracer attached to the process is told of every trap before the process
// is, and refuses the install: gdb's default for SIGTRAP is to stop and not
// pass it on, after which the thread resumes after the INT3, inside the first
// instruction. Detaching the tracer supplies the install.
//
// The copy of the original runs the moved first instruction and jumps to the
// second, through an absolute jump, so the copy can sit anywhere.
//
// What it costs: every call goes through the kernel (the trap and the return
// from the handler), a few microseconds where the jump redirect costs nothing
// measurable. That is acceptable for a counter, a printf or a timer on most
// functions, and wrong on a function called on every frame.

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace runtime_agent {

struct GatewaySelectionBanks;

struct TrapGateway {
    void* entry = nullptr;
    // Runs the original: the moved first instruction, then the rest of the
    // function. What a replacement calls to reach the original.
    void* original = nullptr;
    // What a trapped thread resumes at: the replacement, or original.
    std::atomic<void*>* selection = nullptr;
    std::atomic<const GatewaySelectionBanks*>* pendingSelection = nullptr;
    // The byte INT3 replaced, to put back.
    std::uint8_t savedByte = 0;
    std::size_t firstInstructionBytes = 0;
};

// What the bind establishes before the INT3 is written: which threads enter
// the function, and whether the caller accepts an indirect jump in its body.
struct TrapEvidence {
    // The caller's statement: the function is entered only on the thread the
    // bind is made on (RUNTIME_AGENT_PATCH_ENTERED_ONLY_ON_BINDING_THREAD).
    bool onlyBindingThread = false;
    // The build's coverage manifest shows that every caller runs on the thread
    // the bind is made on (authorizesLiveTextWrite), with what it recorded.
    bool callersOnBindingThreadByManifest = false;
    std::string manifestEvidence;
    // The caller accepts an indirect jump in the body, which could arrive at
    // the first instruction (RUNTIME_AGENT_PATCH_ACCEPT_INDIRECT_JUMPS).
    bool acceptIndirectJumps = false;
};

// A thread of this process, by its id and its name (/proc/self/task/*/comm).
struct ProcessThread {
    long tid = 0;
    std::string name;
};

// The threads of this process that block the signal now, from SigBlk in
// /proc/self/task/*/status. False with error set when that cannot be read.
[[nodiscard]] bool threadsBlocking(int signal, std::vector<ProcessThread>& threads,
                                   std::string& error);

// What the install of the gateway at a site established, for the listing.
struct TrapSiteRecord {
    bool found = false;
    // "the caller's statement", "the coverage manifest", or "no thread blocked
    // SIGTRAP": what the install rested on.
    std::string basis;
    std::string detail;
    // The threads that blocked SIGTRAP when the INT3 was written.
    std::vector<ProcessThread> blockingAtInstall;
    // The indirect jumps in the body the caller accepted, 0 when it has none.
    std::size_t indirectJumpsAccepted = 0;
};

// Whether a trap gateway can be put at this entry for this evidence, and why
// not, without writing anything.
[[nodiscard]] bool trapGatewayUsable(void* entry, const TrapEvidence& evidence, std::string& error);

// Puts a trap gateway at entry, by the rule above. Selects the original until
// select() names a replacement. The gateway's copy and word are kept for the
// life of the process, as the jump redirect's are: a thread may be inside the
// copy, or trapped and about to read the word, at any moment.
[[nodiscard]] bool installTrapGateway(void* entry, const TrapEvidence& evidence,
                                      TrapGateway& gateway, std::string& error);

// Puts the first byte back. The word keeps selecting the original, so a
// thread that trapped before the byte was back still runs the function.
// Returns true if the byte was restored. A permission failure after the
// store still reports an error, and the gateway is no longer installed.
[[nodiscard]] bool removeTrapGateway(const TrapGateway& gateway, std::string& error);

// What the latest install at the gateway's site established (gateway.entry).
[[nodiscard]] TrapSiteRecord trapSiteRecord(const TrapGateway& gateway);

// How many traps the handler has turned into a resume at the gateway's site
// (gateway.entry), since the first install there.
[[nodiscard]] std::uint64_t trapsTakenAt(const TrapGateway& gateway) noexcept;

// SIGTRAP's action now, as sigaction reads it: "gateways" when it is the
// handler the gateways installed, "other" when another handler has replaced
// it, which then takes every gateway's trap, "default" or "ignore" when it was
// never installed or something reset it, or "unreadable: " and why.
[[nodiscard]] std::string sigtrapAction();

// What a call arriving at a gateway does under that action, when the action
// is not the gateways' handler; empty when it is.
[[nodiscard]] std::string trapOutcomeUnder(const std::string& action);

// The process's trap gateways as a whole, for the host's hello.
struct TrapGatewayTotals {
    // The sites the handler knows, installed now or before.
    std::size_t sites = 0;
    // The traps taken at all of them: the sum of each site's count.
    std::uint64_t trapsTaken = 0;
    // Whether the gateways installed their handler, at the first install.
    bool handlerInstalled = false;
    std::string sigtrapAction;
};
[[nodiscard]] TrapGatewayTotals trapGatewayTotals();

} // namespace runtime_agent
