#pragma once

// Redirecting a function that has no area reserved at its entry, by moving the
// instructions at its entry somewhere else.
//
// The entry patcher (entry_hotpatch.h) writes into an area reserved by the
// compiler with -fpatchable-function-entry, so the object that defines the
// target has to be built with that flag. The GOT patcher (got_site.h) needs a
// call that goes from one loaded object to another, because such a call goes
// through a slot of the global offset table that can be pointed elsewhere.
// Neither of them reaches a function that was built without the flag and is
// called only from inside its own object.
//
// This file copies the first whole instructions of the target to a new place,
// writes a jump to the replacement over them, and ends the copy with a jump
// back to the first instruction after the copied ones. A replacement calls the
// copy to run the original function.
//
// A thread that is already past those first bytes keeps running the original
// code: the redirection changes the destination of new calls and leaves calls
// already under way as they are.
//
// There are three hazards, and for each of them the planner refuses the site
// when the hazard is not ruled out.
//
// Instruction boundaries. Taking part of an instruction leaves the rest of it
// behind as the tail of whatever is written over it. The decoder below
// recognises a listed subset of instruction forms and refuses every other form,
// so a length is never guessed.
//
// Position dependence. An instruction that refers to an address relative to
// its own position reaches a different address once it is moved. RIP-relative
// operands are adjusted, since the copy's address is known and the correction
// is arithmetic. A direct jump (Jcc or JMP, short or near) is re-encoded in its
// four-byte form, so it reaches the same destination from the copy; when its
// destination is inside the range being taken, the sweep below refuses it, as
// it refuses every branch into that range. A relative call is refused because
// of the return address left by the call (see Transfer::Call below). LOOP and
// JCXZ are refused because they have no four-byte form, and so is every branch
// with a prefix.
//
// Branches back into the bytes taken. A loop later in the function whose
// target is inside the overwritten range would jump into the middle of the
// written jump and execute whatever bytes are there. The entry does not show
// such a branch, so the planner sweeps the whole body and collects every
// branch target. A target anywhere in the taken range, its first byte
// included, refuses the site.
//
// The sweep decodes from the entry forward and assumes that every instruction
// is followed by another instruction. That is not true of arbitrary code: data
// mixed into a function's body, or a jump table placed inline by the compiler,
// will be decoded as instructions, and the result will be wrong. The sweep is
// still usable here because bytes that do not decode refuse the site instead
// of being skipped, so the sweep either covers the whole body with recognised
// instructions or gives up.
//
// The quiescence lease covers only one of two conditions on the bytes being
// overwritten: a thread must not be executing inside them, and a branch must
// not jump into them. The first condition is about the moment of the write,
// and a quiescer (quiescence.h) can establish it. The second is about the code
// itself, and a quiescer checks only threads, so the sweep establishes it.

#include "agent/entry_hotpatch.h"
#include "agent/quiescence.h"

#include <cstddef>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace runtime_agent {

// One instruction, decoded as far as is needed to move it or refuse it.
//
// Decoding and approval for relocation are separate. The decoder recognises
// enough forms to walk a function body and find its control transfers,
// including forms that must not be copied into the trampoline. movable is set
// only for forms that were reviewed and found to be straight-line arithmetic,
// data movement, stack work, comparison, no-op or vector work. A form added to
// the decoder later stays nonmovable until it is approved explicitly.
//
// The distinction matters even when the length is exact. An unreviewed form
// such as CPUID is decoded, so the body sweep can step over it, but it is not
// accepted in the bytes being moved. Control-transfer forms are refused with
// their own, more specific reasons.
struct DecodedInstruction {
    std::size_t length = 0;

    // Set when the form of this instruction is approved for copying.
    // Position-dependent operands and control transfers are reported in the
    // fields below and handled separately.
    bool movable = false;

    // The instruction refers to an address as a distance from its own end, so
    // moving it makes it reach a different address. displacementOffset is the
    // offset of that four-byte distance inside the instruction.
    bool ripRelative = false;
    std::size_t displacementOffset = 0;

    // A branch whose destination is encoded as a distance. The sweep collects
    // its target and refuses the site when the target is inside the range
    // being taken. Inside the taken range itself, a direct jump is re-encoded
    // and every other relative branch is refused.
    bool relativeBranch = false;

    // How the instruction hands control on, when it does. The planner refuses
    // each kind for a different reason, and the refusal has to state the right
    // one, because a wrong reason misleads more than a missing one.
    enum class Transfer {
        None,
        // Control comes back, so a thread can be in the callee with its return
        // address inside the bytes about to be overwritten.
        Call,
        // The destination is decided when the instruction runs, so the bytes
        // read here do not show whether it is inside the bytes being taken.
        IndirectJump,
        // Control leaves and does not come back to the next instruction, so an
        // opening that contains one does not reach the jump back that ends the
        // copy.
        Exit,
    };
    Transfer transfer = Transfer::None;

    // Whether this instruction hands control somewhere by any means: a
    // relative branch, a call or jump through a register or memory, a return,
    // an interrupt, an entry into the kernel, a halt or a deliberate fault.
    //
    // relativeBranch is about an instruction that would mean something
    // different at another address. transfersControl is about an instruction
    // that can take a thread out of these bytes, possibly with a way back into
    // them: a thread parked in a callee has its return address in the range
    // about to be overwritten, and a quiescer that reads instruction pointers
    // does not see that return address.
    //
    // The sweep does not help with that either: an indirect branch's
    // destination is decided at run time, so a scan of the bytes does not show
    // whether it enters the taken bytes.
    bool transfersControl = false;

    // Set when reading the function does not establish the destination.
    //
    // An indirect jump takes its destination from a register or from memory at
    // the moment it runs. The sweep sees that the instruction is there but not
    // its destination, so in a body that contains one, the sweep's conclusion
    // that every branch stays out of the bytes being taken does not hold. An
    // indirect call is different because it returns: the danger from it is a
    // return address inside those bytes and not a jump into them, so the
    // decoder classifies the two differently.
    bool unprovableTarget = false;

    // The branch target, as an integer and not as a pointer.
    //
    // A call reaches another function, so its target is outside the object
    // that contains the instruction bytes. Forming that address by adding to a
    // pointer, and comparing it with a range through the relational operators,
    // are both undefined in C++ once the result leaves that object. This code
    // has compiled as intended so far, and the compiler is not obliged to keep
    // it that way.
    std::uintptr_t branchTarget = 0;
};

// Reads one instruction, and refuses any form of unknown length. A successful
// decode can still report movable=false.
//
// available is the number of bytes that belong to the code being read, and an
// instruction that would run past them is refused. Without that limit the
// decoder would read past the end of a short function into the next one: for a
// symbol of one byte it would produce a plan that takes bytes of the next
// function, and installing that plan would overwrite bytes outside the
// requested function. An x86-64 instruction is at most fifteen bytes long, so a
// longer result is a decoding mistake and not a long instruction.
[[nodiscard]] bool decodeInstruction(const std::uint8_t* at,
                                     std::size_t available,
                                     DecodedInstruction& decoded,
                                     std::string& error);

// The size of the jump written at the entry, and so the minimum number of bytes
// taken by a plan.
//
// The jump is jmp qword ptr [rip+disp32]: two bytes of opcode, then a
// four-byte distance from the end of the jump to a word, and the jump reads its
// destination from that word. The word has to be within two gigabytes of the
// entry, and the destination can be anywhere. A jump that encoded the
// destination directly would fit in five bytes, but it would limit a
// replacement to two gigabytes around the function. Modules placed by the
// dynamic loader are mapped terabytes away, and this backend exists to reach
// them.
//
// The jump also leaves every register unchanged, and it has to: the
// instructions being moved are the function's own, and one of them may have
// left a value in a register for the rest of the function to read.
inline constexpr std::size_t entryJumpBytes = 6;

// The result of planning at a function's entry: the bytes found there, and
// where the jump can go.
//
// Planning does not write anything, and every refusal comes before any byte
// changes, so a caller can ask whether a function can be redirected without
// damaging the function to find out.
struct ProloguePlan {
    void* entry = nullptr;

    // Where the jump is written: after the landing pad when the function
    // begins with one. Overwriting an ENDBR64 would make every indirect call to
    // this function fault on a machine that enforces indirect branch tracking.
    void* patchAddress = nullptr;

    // The number of bytes taken, in whole instructions: at least
    // entryJumpBytes, rounded up to the end of the last instruction overlapped
    // by the jump.
    std::size_t takenBytes = 0;

    // The size of the whole function, from the symbol table. The sweep needs it.
    std::size_t functionBytes = 0;

    bool keepsLandingPad = false;
    bool adjustedRipRelative = false;
    // Set when the bytes taken contain a direct jump; the copy re-encodes it.
    bool rewroteBranches = false;

    // A copy of the bytes chosen to be moved, kept so the install can check
    // that the entry still holds them. The install also builds the trampoline
    // from this copy.
    //
    // Planning and installing are separate calls, and anything may write to a
    // function between them: another patcher, a probe or a debugger.
    std::vector<std::uint8_t> expectedBytes;

    // A digest of the whole body read by the sweep.
    //
    // The sweep's conclusion is about the entire function and not only its
    // opening. A writer could leave the opening unchanged and add a branch into
    // it further down, and comparing only the bytes being moved would not
    // detect that. The digest covers the same bytes as the sweep's conclusion.
    std::uint64_t bodyDigest = 0;

    [[nodiscard]] bool valid() const noexcept
    {
        return patchAddress != nullptr && takenBytes != 0 && functionBytes != 0
            && expectedBytes.size() == takenBytes;
    }
};

// Decides whether this function's opening instructions can be moved, and which
// ones.
//
// The function's extent comes from the dynamic symbol table, or from the
// .symtab of the object that contains the function (functionAt, elf_object.h).
// A function that is in neither table is refused: the sweep needs the end of
// the body, and the sweep is the only check against the third hazard, a branch
// back into the bytes taken.
[[nodiscard]] bool planPrologueRelocation(void* function,
                                          ProloguePlan& plan,
                                          std::string& error);

// A prologue that has been moved, and everything needed to put it back.
struct RelocatedPrologue {
    ProloguePlan plan;

    // The copy. It runs the instructions that were at the entry and then
    // continues into the rest of the function, and a replacement calls it to
    // run the original function. It begins with a landing pad because a call
    // through a pointer is an indirect branch.
    void* original = nullptr;

    // The word read by the entry's jump to find its destination, so a store
    // into the word chooses between the replacement and the copy. The word is
    // mapped near the entry, because the jump encodes the word's address as a
    // distance from the jump.
    //
    // The prepared backend (entry_hotpatch.h) uses the same arrangement, so
    // PatchManager manages the generations of both in the same way: installing
    // writes the entry once, choosing a generation is one aligned store into
    // this word, and a replacement chains by calling the word's previous value.
    std::atomic<void*>* selection = nullptr;

    void* trampoline = nullptr;
    std::size_t trampolineBytes = 0;

    // The size of the whole mapping: the copy's pages and the word's page.
    //
    // Once an install succeeds, the mapping is kept for the life of the
    // process, on purpose. A replacement was given the copy's address as the
    // way to run the original function and may have stored it, and a thread
    // can be executing inside the copy at any moment. The host tracks neither,
    // so it cannot tell when unmapping the pages would be safe. Restoring the
    // entry's bytes does not change that, so a restore does not unmap the pages
    // either.
    //
    // An install that is refused unmaps them, because it has not given the
    // copy's address to anyone. The refusal paths are therefore the only places
    // where pages could leak, and hotpatch_selftest compares the process's
    // mapped bytes before and after a refused install to check that they do
    // not.
    //
    // One path does grow: each restore followed by a new install at the same
    // entry maps a fresh copy, because the earlier copy is kept. Choosing among
    // replacements only stores into the selection word. An install happens when
    // a bind finds the entry without a gateway, and a restore when a release
    // with removeGateways finds the entry idle (PatchManager::removeGateway), so
    // a client that alternates the two adds one mapping per cycle. Reusing the
    // existing mapping when the entry, patchAddress, takenBytes and
    // expectedBytes all match would stop that growth, and extending the
    // mapped-bytes check in hotpatch_selftest to a reinstall would test the
    // reuse.
    std::size_t mappedBytes = 0;

    // The entry's bytes from before the install, so a restore copies them back
    // instead of reconstructing them.
    std::vector<std::uint8_t> savedBytes;

    // The bytes written by the install, so a restore can check that the entry
    // still holds them and that this record still describes the entry.
    //
    // Without the check, a restore would be unconditional, and a record kept
    // after something else took over the entry would write its saved bytes
    // over that newer install. The comparison runs under the quiescence lease,
    // for the same reason as the install's comparison of the opening and the
    // body: the answer has to be about the bytes while every thread is kept out
    // of them.
    std::vector<std::uint8_t> installedBytes;
};

// Moves the prologue and points the entry at the replacement.
//
// The jump written at the entry reads its destination from a word mapped
// within two gigabytes of the entry (entryJumpBytes), so the replacement can be
// anywhere, including in a module placed by the dynamic loader terabytes away.
// After the install, a store into that word chooses the entry's destination.
//
// The quiescer is asked to stop execution for the one write, because several
// bytes change, and a thread executing inside them would run a mix of the old
// and the new bytes. The quiescer is given the range being written, because a
// quiescer that accounts for threads checks that range.
//
// A null replacement installs the jump with the copy selected, so the entry
// keeps reaching the original function and a replacement can be chosen
// afterwards with a store. PatchManager installs this way.
[[nodiscard]] bool installRelocatedPrologue(const ProloguePlan& plan,
                                            void* replacement,
                                            Quiescer& quiescer,
                                            TextWriter& writer,
                                            RelocatedPrologue& installed,
                                            std::string& error);

// Puts the entry's own bytes back. The trampoline stays mapped, because a
// replacement may still hold the copy's address and a thread may be executing
// inside the copy.
[[nodiscard]] bool restoreRelocatedPrologue(const RelocatedPrologue& installed,
                                            Quiescer& quiescer,
                                            TextWriter& writer,
                                            std::string& error);

} // namespace runtime_agent
