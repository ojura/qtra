#include "agent/prologue_relocation.h"

#include "agent/elf_object.h"

#include "agent/errno_text.h"
#include "agent/page_span.h"
#include "agent/patch_site.h"

#include <atomic>
#include <new>
#include <cerrno>
#include <cstring>
#include <limits>
#include <sstream>

#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <sys/mman.h>
#include <unistd.h>

namespace runtime_agent {
namespace {

// The jump written at the entry, described where it is declared. Named here so
// the code that writes it and the callers that ask what a plan must take read
// one number.
using runtime_agent::entryJumpBytes;

// endbr64, which a function begins with on a build asking for landing pads.
// The bytes are declared beside the site rule that requires them; this is the
// name they go by here, where what matters is that the copy starts with one.
constexpr auto& landingPad = runtime_agent::endbr64Bytes;

// A direct relative jump, which is what the tail of the copy uses.
//
// An absolute jump through a register would reach anywhere, but there is no
// register free to reach it with. r11 is caller-saved, so a gateway written at
// a function's entry may use it: nothing has run yet. The tail of a relocated
// prologue is not an entry. The instructions just copied are the function's
// own, and one of them may have put something in r11 that the rest of the
// function is about to read. Overwriting it there corrupts the function in a
// way that shows up as a wrong value and not as a crash.
//
// It also keeps the jump direct, which matters where indirect branches must
// land on a marker: the continuation is in the middle of a function and has
// none.
//
// The copy is placed near the function for exactly this reason, so the
// displacement fits, and the refusal below is what happens when it does not.
//
// That refusal is avoidable if it ever fires: an indirect jump reading its
// destination from the eight bytes after it clobbers no register, and a NOTRACK
// prefix on it means no landing pad is required at the other end, which is
// harmless where indirect branch tracking is off. Not built, because nothing
// has needed it and an untested encoding in place of a tested one is worth less
// than the case it covers.
constexpr std::size_t relativeJumpBytes = 5;

std::string hex(const std::uint8_t byte)
{
    static const char digits[] = "0123456789abcdef";
    std::string text = "0x";
    text += digits[byte >> 4U];
    text += digits[byte & 0x0FU];
    return text;
}

// What follows an opcode, so a length is computed and never guessed, plus the
// separate positive decision that its forms may be relocated.
//
// Anything left unset is refused. An uncertain length can make the sweep start
// in the middle of an instruction, after which every boundary and branch target
// it reports is wrong.
enum OpcodeFlags : unsigned {
    formUnknown = 0U,
    formKnown = 1U << 0U,
    formModRM = 1U << 1U,
    formImm8 = 1U << 2U,

    // Sixteen or thirty-two bits by the operand size, never sixty-four.
    formImmZ = 1U << 3U,

    // Sixteen, thirty-two or sixty-four, which only the register-immediate
    // moves reach.
    formImmV = 1U << 4U,

    formRel8 = 1U << 5U,
    formRelZ = 1U << 6U,

    // The unary group, where two of the eight operations carry an immediate and
    // the addressing byte says which one this is.
    formGroupUnary = 1U << 7U,

    // An absolute address inside the instruction, eight bytes wide in long mode.
    formMemoryOffset = 1U << 8U,

    // Positive approval for copying every form represented by this table entry.
    // Entries without it can still be decoded for the body sweep. Opcodes whose
    // ModR/M extension selects between movable and nonmovable forms are decided
    // explicitly after that byte is read.
    formMovable = 1U << 9U,
};

struct OpcodeTables {
    unsigned one[256]{};
    unsigned two[256]{};
};

// Built by filling ranges, because a literal of 256 entries is a thing nobody
// can check by reading.
constexpr OpcodeTables buildTables()
{
    OpcodeTables tables{};
    const auto fill = [](unsigned* table, unsigned from, unsigned to, unsigned flags) {
        for (unsigned index = from; index <= to; ++index) {
            table[index] = flags;
        }
    };
    const auto approve = [](unsigned* table, unsigned from, unsigned to) {
        for (unsigned index = from; index <= to; ++index) {
            table[index] |= formMovable;
        }
    };

    // The arithmetic block repeats every eight opcodes: memory with register,
    // register with memory, twice over for byte and wide, then the accumulator
    // against an immediate.
    for (unsigned base = 0x00U; base <= 0x38U; base += 8U) {
        fill(tables.one, base, base + 3U, formKnown | formModRM);
        tables.one[base + 4U] = formKnown | formImm8;
        tables.one[base + 5U] = formKnown | formImmZ;
    }

    fill(tables.one, 0x50U, 0x5FU, formKnown);              // push and pop a register
    tables.one[0x63U] = formKnown | formModRM;              // movsxd
    tables.one[0x68U] = formKnown | formImmZ;               // push a wide immediate
    tables.one[0x69U] = formKnown | formModRM | formImmZ;   // imul, wide immediate
    tables.one[0x6AU] = formKnown | formImm8;               // push a byte
    tables.one[0x6BU] = formKnown | formModRM | formImm8;   // imul, byte immediate
    fill(tables.one, 0x70U, 0x7FU, formKnown | formRel8);   // the short conditional jumps
    tables.one[0x80U] = formKnown | formModRM | formImm8;   // the immediate group, byte
    tables.one[0x81U] = formKnown | formModRM | formImmZ;   // the immediate group, wide
    tables.one[0x83U] = formKnown | formModRM | formImm8;   // the immediate group, sign extended
    fill(tables.one, 0x84U, 0x8FU, formKnown | formModRM);  // test, xchg, mov, lea, pop
    fill(tables.one, 0x90U, 0x99U, formKnown);              // nop, xchg, sign extension
    // 9b is a wait, which stands alone in the stream but only ever appears in
    // front of a floating-point instruction this decoder does not read. Calling
    // it one byte would report a success and then refuse the next byte anyway,
    // so it refuses here where the message can say why.
    fill(tables.one, 0x9CU, 0x9FU, formKnown);              // the flag transfers
    fill(tables.one, 0xA0U, 0xA3U, formKnown | formMemoryOffset);
    fill(tables.one, 0xA4U, 0xA7U, formKnown);              // movs and cmps
    tables.one[0xA8U] = formKnown | formImm8;               // test the byte accumulator
    tables.one[0xA9U] = formKnown | formImmZ;               // test the wide accumulator
    fill(tables.one, 0xAAU, 0xAFU, formKnown);              // stos, lods, scas
    fill(tables.one, 0xB0U, 0xB7U, formKnown | formImm8);   // mov a byte immediate
    fill(tables.one, 0xB8U, 0xBFU, formKnown | formImmV);   // mov a wide immediate
    fill(tables.one, 0xC0U, 0xC1U, formKnown | formModRM | formImm8);   // shift by immediate
    tables.one[0xC3U] = formKnown;                          // ret
    tables.one[0xC6U] = formKnown | formModRM | formImm8;   // mov byte immediate
    tables.one[0xC7U] = formKnown | formModRM | formImmZ;   // mov wide immediate
    tables.one[0xC9U] = formKnown;                          // leave
    tables.one[0xCCU] = formKnown;                          // int3
    tables.one[0xCDU] = formKnown | formImm8;
    fill(tables.one, 0xD0U, 0xD3U, formKnown | formModRM);  // shift by one and by cl
    fill(tables.one, 0xE0U, 0xE3U, formKnown | formRel8);   // loopne, loope, loop, jrcxz
    tables.one[0xE8U] = formKnown | formRelZ;               // call
    tables.one[0xE9U] = formKnown | formRelZ;               // jmp
    tables.one[0xEBU] = formKnown | formRel8;               // jmp, one byte
    fill(tables.one, 0xF4U, 0xF5U, formKnown);              // hlt and cmc
    fill(tables.one, 0xF6U, 0xF7U, formKnown | formModRM | formGroupUnary);
    fill(tables.one, 0xF8U, 0xFDU, formKnown);              // the flag operations
    fill(tables.one, 0xFEU, 0xFFU, formKnown | formModRM);  // inc, dec, the indirect group

    fill(tables.two, 0x00U, 0x03U, formKnown | formModRM);  // the descriptor groups
    fill(tables.two, 0x05U, 0x09U, formKnown);              // syscall, clts, sysret, invd
    tables.two[0x0BU] = formKnown;                          // ud2
    tables.two[0x0DU] = formKnown | formModRM;              // prefetch
    fill(tables.two, 0x10U, 0x23U, formKnown | formModRM);  // the vector moves, endbr64, nop
    fill(tables.two, 0x28U, 0x2FU, formKnown | formModRM);  // conversions and comparisons
    fill(tables.two, 0x30U, 0x35U, formKnown);              // the model-specific registers
    tables.two[0x37U] = formKnown;                          // getsec
    fill(tables.two, 0x40U, 0x4FU, formKnown | formModRM);  // the conditional moves
    fill(tables.two, 0x50U, 0x6FU, formKnown | formModRM);  // the vector arithmetic block
    fill(tables.two, 0x70U, 0x73U, formKnown | formModRM | formImm8);   // the shuffles
    fill(tables.two, 0x74U, 0x76U, formKnown | formModRM);  // the vector equality tests
    tables.two[0x77U] = formKnown;                          // emms
    fill(tables.two, 0x7CU, 0x7FU, formKnown | formModRM);  // haddps and the wide moves
    fill(tables.two, 0x80U, 0x8FU, formKnown | formRelZ);   // the long conditional jumps
    fill(tables.two, 0x90U, 0x9FU, formKnown | formModRM);  // the conditional sets
    fill(tables.two, 0xA0U, 0xA2U, formKnown);              // push fs, pop fs, cpuid
    tables.two[0xA3U] = formKnown | formModRM;              // bt
    tables.two[0xA4U] = formKnown | formModRM | formImm8;   // shld by an immediate
    tables.two[0xA5U] = formKnown | formModRM;              // shld by cl
    fill(tables.two, 0xA8U, 0xAAU, formKnown);              // push gs, pop gs, rsm
    tables.two[0xABU] = formKnown | formModRM;              // bts
    tables.two[0xACU] = formKnown | formModRM | formImm8;   // shrd by an immediate
    fill(tables.two, 0xADU, 0xB9U, formKnown | formModRM);  // shrd, fences, imul, movzx, popcnt
    tables.two[0xBAU] = formKnown | formModRM | formImm8;   // the bit-test group
    fill(tables.two, 0xBBU, 0xC1U, formKnown | formModRM);  // btc, bsf, bsr, movsx, xadd
    tables.two[0xC2U] = formKnown | formModRM | formImm8;   // the vector compares
    tables.two[0xC3U] = formKnown | formModRM;              // movnti
    fill(tables.two, 0xC4U, 0xC6U, formKnown | formModRM | formImm8);   // pinsrw, pextrw, shufps
    tables.two[0xC7U] = formKnown | formModRM;              // the compare-exchange group
    fill(tables.two, 0xC8U, 0xCFU, formKnown);              // bswap
    fill(tables.two, 0xD0U, 0xFEU, formKnown | formModRM);  // the rest of the vector block

    // Relocation approval is deliberately separate from length decoding. A new
    // table entry above stays nonmovable until it is added here after review.
    // These are straight-line integer arithmetic, data movement, stack work,
    // comparisons, shifts, no-ops, and the vector forms compilers commonly put
    // at an opening. Group opcodes with both approved and refused operations are
    // handled from their ModR/M extension below.
    for (unsigned base = 0x00U; base <= 0x38U; base += 8U) {
        approve(tables.one, base, base + 5U);                // integer arithmetic
    }
    approve(tables.one, 0x50U, 0x5FU);                      // push and pop registers
    approve(tables.one, 0x63U, 0x63U);                      // movsxd
    approve(tables.one, 0x68U, 0x6BU);                      // push and imul immediates
    approve(tables.one, 0x80U, 0x81U);                      // arithmetic immediates
    approve(tables.one, 0x83U, 0x83U);
    approve(tables.one, 0x84U, 0x8DU);                      // test, xchg, mov, lea
    approve(tables.one, 0x90U, 0x99U);                      // nop, xchg, sign extension
    approve(tables.one, 0xA0U, 0xA3U);                      // mov with an absolute address
    approve(tables.one, 0xA8U, 0xA9U);                      // accumulator test
    approve(tables.one, 0xB0U, 0xBFU);                      // mov immediates
    approve(tables.one, 0xC0U, 0xC1U);                      // shifts by an immediate
    approve(tables.one, 0xC9U, 0xC9U);                      // leave
    approve(tables.one, 0xD0U, 0xD3U);                      // shifts by one or cl

    approve(tables.two, 0x0DU, 0x0DU);                      // prefetch
    approve(tables.two, 0x10U, 0x1FU);                      // vector moves, endbr, nop
    approve(tables.two, 0x28U, 0x2FU);                      // vector moves and conversions
    approve(tables.two, 0x40U, 0x4FU);                      // conditional moves
    approve(tables.two, 0x50U, 0x77U);                      // vector arithmetic and tests
    approve(tables.two, 0x7CU, 0x7FU);                      // vector arithmetic and moves
    approve(tables.two, 0x90U, 0x9FU);                      // conditional sets
    approve(tables.two, 0xA3U, 0xA5U);                      // bit test and shld
    approve(tables.two, 0xABU, 0xADU);                      // bts and shrd
    approve(tables.two, 0xAFU, 0xB1U);                      // imul and cmpxchg
    approve(tables.two, 0xB3U, 0xB3U);                      // btr
    approve(tables.two, 0xB6U, 0xB7U);                      // movzx
    approve(tables.two, 0xBBU, 0xC6U);                      // btc, scans, movsx, vector work
    approve(tables.two, 0xC8U, 0xFEU);                      // bswap and vector arithmetic

    return tables;
}

constexpr OpcodeTables tables = buildTables();

} // namespace

bool decodeInstruction(const std::uint8_t* at,
                       const std::size_t available,
                       DecodedInstruction& decoded,
                       std::string& error)
{
    decoded = DecodedInstruction{};
    if (at == nullptr) {
        error = "an address is required";
        return false;
    }
    if (available == 0) {
        error = "there are no bytes here to read";
        return false;
    }

    // Read through a copy of what belongs to this function, so no read can
    // leave it. Checking the length afterwards would already have read past the
    // end, and the byte after a function can be in a page that is not mapped.
    //
    // At most fifteen bytes are taken, because nothing on this architecture is
    // longer, and any instruction needing more than that or more than belongs
    // here is refused below. The buffer is larger than fifteen so that parsing
    // which walks further before being refused stays inside it: a run of
    // prefix bytes with no opcode would otherwise walk off the end of a buffer
    // exactly fifteen long. The padding is zero, which is not a prefix, so the
    // prefix loop stops there.
    constexpr std::size_t longestInstruction = 15;
    std::uint8_t window[longestInstruction * 2] = {};
    const std::size_t readable = available < longestInstruction ? available
                                                                : longestInstruction;
    std::memcpy(window, at, readable);

    // Where the instruction really is, kept because a branch names where it
    // goes as a distance from the instruction after it. Working that out from
    // the copy's address would give somewhere on this stack.
    const std::uint8_t* const origin = at;
    at = window;

    std::size_t offset = 0;
    bool operandSize16 = false;
    bool rexW = false;

    // Legacy prefixes. The address-size prefix is refused because it changes
    // what the addressing bytes mean, and nothing a compiler emits here needs
    // it.
    for (;; ++offset) {
        const std::uint8_t byte = at[offset];
        if (byte == 0x66U) {
            operandSize16 = true;
            continue;
        }
        if (byte == 0xF0U || byte == 0xF2U || byte == 0xF3U || byte == 0x2EU
            || byte == 0x36U || byte == 0x3EU || byte == 0x26U || byte == 0x64U
            || byte == 0x65U) {
            continue;
        }
        if (byte == 0x67U) {
            error = "an address-size prefix changes what the addressing bytes mean, and "
                    "this decoder does not read that form";
            return false;
        }
        break;
    }

    // The vector prefixes, refused by name so the message says what was found
    // instead of calling it an unknown opcode.
    if (at[offset] == 0xC4U || at[offset] == 0xC5U) {
        error = "a vector prefix at " + hex(at[offset])
            + " introduces the extended encoding, which this decoder does not read. A "
              "build using those instructions cannot be swept";
        return false;
    }

    // REX, which sits immediately before the opcode.
    if ((at[offset] & 0xF0U) == 0x40U) {
        rexW = (at[offset] & 0x08U) != 0U;
        ++offset;
    }

    unsigned form = formUnknown;
    bool impliedImm8 = false;
    std::uint8_t primaryOpcode = 0;
    bool escaped = false;

    if (at[offset] == 0x0FU) {
        escaped = true;
        ++offset;
        const std::uint8_t second = at[offset];
        // Recorded, because what this instruction is has to be answerable
        // afterwards and not only how long it is.
        primaryOpcode = second;
        if (second == 0x38U || second == 0x3AU) {
            // The three-byte maps. Everything in the first takes an addressing
            // byte, everything in the second takes one and a byte of immediate.
            impliedImm8 = second == 0x3AU;
            ++offset;
            form = formKnown | formModRM;
        } else {
            form = tables.two[second];
            if ((form & formKnown) == 0U) {
                error = "the two-byte opcode 0f " + hex(second)
                    + " is not one this decoder reads, so its length is unknown and "
                      "guessing it would be silent";
                return false;
            }
        }
    } else {
        primaryOpcode = at[offset];
        form = tables.one[primaryOpcode];
        if ((form & formKnown) == 0U) {
            error = "the opcode " + hex(primaryOpcode)
                + " is not one this decoder reads, so its length is unknown and guessing "
                  "it would be silent";
            return false;
        }
    }
    ++offset;

    std::uint8_t modrmReg = 0;
    std::uint8_t modrmByte = 0;
    if ((form & formModRM) != 0U) {
        const std::uint8_t modrm = at[offset];
        modrmByte = modrm;
        ++offset;
        const std::uint8_t mod = (modrm >> 6U) & 0x03U;
        modrmReg = (modrm >> 3U) & 0x07U;
        const std::uint8_t rm = modrm & 0x07U;

        if (mod != 0x03U) {
            bool ripRelative = false;
            unsigned displacement = 0;

            if (rm == 0x04U) {
                // A scale-index-base byte describes the address instead.
                const std::uint8_t sib = at[offset];
                ++offset;
                const std::uint8_t base = sib & 0x07U;
                if (mod == 0x00U && base == 0x05U) {
                    displacement = 4;
                } else if (mod == 0x01U) {
                    displacement = 1;
                } else if (mod == 0x02U) {
                    displacement = 4;
                }
            } else if (mod == 0x00U && rm == 0x05U) {
                // The one form naming an address as a distance from the end of
                // the instruction.
                ripRelative = true;
                displacement = 4;
            } else if (mod == 0x01U) {
                displacement = 1;
            } else if (mod == 0x02U) {
                displacement = 4;
            }

            if (ripRelative) {
                decoded.ripRelative = true;
                decoded.displacementOffset = offset;
            }
            offset += displacement;
        }
    }

    bool movable = (form & formMovable) != 0U;

    // These opcode groups mix operations that can be copied with operations
    // that transfer control or encodings that have not been reviewed. Approval
    // is positive for the individual ModR/M extension, not inherited from the
    // fact that the group's length is known.
    if (!escaped) {
        switch (primaryOpcode) {
        case 0x8FU:
            movable = modrmReg == 0U;                        // pop
            break;
        case 0xC6U:
        case 0xC7U:
            movable = modrmReg == 0U;                        // mov immediate
            break;
        case 0xF6U:
        case 0xF7U:
            movable = modrmReg != 1U;                        // test, not, neg, mul, div
            break;
        case 0xFEU:
            movable = modrmReg <= 1U;                        // inc and dec
            break;
        case 0xFFU:
            movable = modrmReg <= 1U || modrmReg == 6U;      // inc, dec, push
            break;
        default:
            break;
        }
    } else if (primaryOpcode == 0xBAU) {
        movable = modrmReg >= 4U;                            // bt, bts, btr, btc
    }

    if ((form & (formRel8 | formRelZ)) != 0U) {
        const std::size_t displacementAt = offset;
        // A near branch in long mode always carries four bytes of displacement.
        // The operand-size prefix does not shrink it, and compilers emit that
        // prefix here purely as padding to align what follows, so reading two
        // bytes because it is present walks into the middle of the branch.
        const std::size_t width = (form & formRel8) != 0U ? 1U : 4U;
        offset += width;

        std::int64_t delta = 0;
        if (width == 1U) {
            delta = static_cast<std::int8_t>(at[displacementAt]);
        } else {
            std::int32_t wide = 0;
            std::memcpy(&wide, at + displacementAt, sizeof(wide));
            delta = wide;
        }
        decoded.relativeBranch = true;
        decoded.transfersControl = true;
        // A relative call comes back; a relative jump does not, and either way
        // moving it changes where it goes, which is refused separately.
        decoded.transfer = (!escaped && primaryOpcode == 0xE8U)
            ? DecodedInstruction::Transfer::Call
            : DecodedInstruction::Transfer::Exit;
        // Formed as integers, not by advancing the pointer.
        //
        // origin points into a function's instructions. Those are bytes this
        // program never declared as an array, so how far a pointer into them may
        // legally be advanced is not something the language defines, and a
        // compiler is entitled to assume it stays within an object that is not
        // there. Casting to an integer first asks the same arithmetic of the
        // machine and leaves nothing for it to assume.
        //
        // delta is signed and often negative. Converting it to the unsigned type
        // and adding wraps, which is exactly the two's-complement result wanted,
        // and unlike signed overflow it is defined.
        const auto instructionEnd =
            reinterpret_cast<std::uintptr_t>(origin) + static_cast<std::uintptr_t>(offset);
        decoded.branchTarget = instructionEnd + static_cast<std::uintptr_t>(delta);
    }

    // XBEGIN, which shares its opcode with an ordinary move and is told apart
    // by the addressing byte. It carries a distance to the address the
    // processor goes to if the region aborts, so moving it sends an abort
    // somewhere else. Marked as a relative branch, which is what it is, and
    // refused for that.
    if (!escaped && primaryOpcode == 0xC7U && modrmByte == 0xF8U) {
        decoded.relativeBranch = true;
        decoded.transfersControl = true;
        decoded.transfer = DecodedInstruction::Transfer::Call;
        // Its distance is not read, so where it goes on an abort is not known
        // here. Marked unprovable, which refuses it in the body as well as in
        // the bytes being taken: without the target, the sweep cannot say it
        // does not enter them.
        decoded.unprovableTarget = true;
    }

    // XABORT, which shares its opcode with an ordinary byte-sized move and is
    // told apart the same way. It ends the transaction and continues where the
    // matching XBEGIN said, so it does not reach the instruction after it.
    if (!escaped && primaryOpcode == 0xC6U && modrmByte == 0xF8U) {
        decoded.transfersControl = true;
        decoded.transfer = DecodedInstruction::Transfer::Exit;
        decoded.unprovableTarget = true;
    }

    // Leaving in a way this cannot copy: a return to a different privilege
    // level, a resume from system management mode, a deliberate fault, or a
    // halt. None of them continue into the next instruction, so an opening
    // containing one never reaches the continuation the copy ends with.
    if (!escaped && primaryOpcode == 0xF4U) {
        decoded.transfersControl = true;
        decoded.transfer = DecodedInstruction::Transfer::Exit;
    }
    if (escaped
        && (primaryOpcode == 0x07U || primaryOpcode == 0x0BU || primaryOpcode == 0xAAU
            || primaryOpcode == 0xFFU)) {
        decoded.transfersControl = true;
        decoded.transfer = DecodedInstruction::Transfer::Exit;
    }

    // Anything that hands control somewhere, by whatever means.
    //
    // The addressing byte's middle field says which of the eight operations
    // sharing 0xFF this is: two calls, two jumps, a push, and an increment or
    // decrement. Only the middle four move control, and the two jumps are worse
    // than the two calls: a jump's destination is decided at run time, so a
    // sweep over the body cannot show it does not enter the bytes being taken.
    if (!escaped && primaryOpcode == 0xFFU && modrmReg >= 2U && modrmReg <= 5U) {
        decoded.transfersControl = true;
        decoded.unprovableTarget = modrmReg == 4U || modrmReg == 5U;
        decoded.transfer = decoded.unprovableTarget
            ? DecodedInstruction::Transfer::IndirectJump
            : DecodedInstruction::Transfer::Call;
    }
    if (!escaped
        && (primaryOpcode == 0xC2U || primaryOpcode == 0xC3U || primaryOpcode == 0xCAU
            || primaryOpcode == 0xCBU || primaryOpcode == 0xCCU || primaryOpcode == 0xCDU
            || primaryOpcode == 0xCEU || primaryOpcode == 0xCFU)) {
        decoded.transfersControl = true;  // returns and software interrupts
        // An interrupt comes back; a return does not.
        decoded.transfer = (primaryOpcode == 0xCCU || primaryOpcode == 0xCDU
                            || primaryOpcode == 0xCEU)
            ? DecodedInstruction::Transfer::Call
            : DecodedInstruction::Transfer::Exit;
    }
    if (escaped
        && (primaryOpcode == 0x05U || primaryOpcode == 0x34U || primaryOpcode == 0x35U)) {
        decoded.transfersControl = true;  // syscall, sysenter, sysexit
        // syscall and sysenter return where they were called from; sysexit
        // does not.
        decoded.transfer = primaryOpcode == 0x35U
            ? DecodedInstruction::Transfer::Exit
            : DecodedInstruction::Transfer::Call;
    }

    std::size_t immediate = 0;
    if ((form & formGroupUnary) != 0U) {
        // Of the eight operations sharing this opcode only test carries an
        // immediate, and the addressing byte's middle field says which one this
        // is. The byte-wide member takes a byte whatever the operand size says.
        if (modrmReg <= 1U) {
            immediate = primaryOpcode == 0xF6U ? 1U : (operandSize16 ? 2U : 4U);
        }
    } else if ((form & formImm8) != 0U) {
        immediate = 1;
    } else if ((form & formImmZ) != 0U) {
        immediate = operandSize16 ? 2U : 4U;
    } else if ((form & formImmV) != 0U) {
        immediate = operandSize16 ? 2U : (rexW ? 8U : 4U);
    } else if ((form & formMemoryOffset) != 0U) {
        immediate = 8;
    }
    if (impliedImm8) {
        immediate += 1;
    }
    offset += immediate;

    decoded.length = offset;

    // Nothing on this architecture is longer than fifteen bytes, so a longer
    // answer means the decode went wrong and reading it as an instruction would
    // be reading somebody else's.
    if (decoded.length > longestInstruction) {
        error = "the instruction decoded to " + std::to_string(decoded.length)
            + " bytes, and nothing here is longer than fifteen, so this decode is wrong";
        return false;
    }
    // And it has to fit in what belongs to the thing being read. A symbol of one
    // byte otherwise yields an instruction five bytes long, made of itself and
    // whatever follows it.
    if (decoded.length > available) {
        error = "the instruction at this address needs " + std::to_string(decoded.length)
            + " bytes and only " + std::to_string(available)
            + " belong to this function, so reading it would be reading past the end of it";
        return false;
    }

    // Control forms keep their specific classification even where a table range
    // includes their opcode. The planner refuses them anyway and says why, so
    // this is a second answer to the same question and not the only one.
    decoded.movable = movable && !decoded.relativeBranch && !decoded.transfersControl;
    return true;
}

namespace {

// A summary of a run of bytes, for noticing that they changed.
//
// Not a defence against an arranged collision: it answers whether the function
// is still the one that was swept, where the other answer means a second
// patcher or a probe wrote to it. Allocates nothing, because it is recomputed
// with every thread stopped.
std::uint64_t digestOf(const std::uint8_t* const from, const std::size_t bytes) noexcept
{
    std::uint64_t hash = 1469598103934665603ULL;
    for (std::size_t i = 0; i < bytes; ++i) {
        hash ^= from[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

// The function's extent, which the sweep needs and nothing else provides:
// from the dynamic symbol table, or from the .symtab of the object the
// address is mapped from (elf_object.h).
//
// The symbol has to start where the caller pointed, and has to be a function.
// An address partway into a function is refused and not answered with that
// function's entry: everything downstream would then plan against an entry
// nobody asked for, so the sweep would measure the wrong body, the bytes taken
// would come from the wrong place, and the jump would be written at the start
// of a function the caller did not name. A pointer into data is refused for
// the same reason, since relocating a prologue there would decode whatever the
// bytes happen to be as instructions.
bool extentOf(void* const function, const std::uint8_t*& entry, std::size_t& bytes,
              std::string& error)
{
    runtime_agent::FunctionSymbol found;
    if (!runtime_agent::functionAt(function, found, error)) {
        return false;
    }
    entry = static_cast<const std::uint8_t*>(found.entry);
    bytes = found.size;
    return true;
}

// Somewhere to put the copy, close enough that a moved operand naming its
// address as a distance can still reach what it named.
//
// The correction is a signed thirty-two bit distance, so the copy has to sit
// within two gigabytes of the original. Asking for an address near the function
// is what makes that true. Falling back to anywhere still installs, as long as
// nothing taken was position-dependent.
void* allocateNear(const std::uint8_t* const target, const std::size_t bytes)
{
    const std::size_t page = runtime_agent::pageSize();
    std::size_t rounded = 0;
    if (page == 0 || !runtime_agent::roundUpToPages(bytes, page, rounded)) {
        return nullptr;
    }
    const auto base = runtime_agent::pageBase(reinterpret_cast<std::uintptr_t>(target), page);
    const auto stride = static_cast<std::uintptr_t>(page);

    // Outward from the function in both directions, staying well inside the
    // reach of a thirty-two bit displacement.
    constexpr std::uintptr_t limit = 1ULL << 30U;
    for (std::uintptr_t step = stride; step < limit; step *= 2U) {
        // Below the function only while there is room below it. These are
        // unsigned, so a step larger than the address wraps to somewhere near
        // the top of the space, and every attempt at that address fails for a
        // reason that has nothing to do with the search. A binary linked at a
        // fixed low address reaches that within a few doublings, and the whole
        // low half of the search would quietly stop happening.
        const std::uintptr_t below = step <= base ? base - step : 0U;
        const std::uintptr_t candidates[]{base + step, below};
        for (const std::uintptr_t candidate : candidates) {
            if (candidate < stride) {
                continue;
            }
            void* const hint = reinterpret_cast<void*>(candidate);
            void* const mapping = ::mmap(hint, rounded, PROT_READ | PROT_WRITE,
                                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
                                         -1, 0);
            if (mapping != MAP_FAILED) {
                return mapping;
            }
        }
    }

    void* const anywhere = ::mmap(nullptr, rounded, PROT_READ | PROT_WRITE,
                                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return anywhere == MAP_FAILED ? nullptr : anywhere;
}

[[nodiscard]] bool writeRelativeJump(std::uint8_t* const at, const void* const destination,
                                     std::string& error)
{
    const auto from = reinterpret_cast<std::uintptr_t>(at) + relativeJumpBytes;
    const auto to = reinterpret_cast<std::uintptr_t>(destination);
    const auto delta = static_cast<std::int64_t>(to) - static_cast<std::int64_t>(from);
    if (delta < INT32_MIN || delta > INT32_MAX) {
        error = "the copy was placed too far from the function for the jump back to reach "
                "it, and there is no register free to make that jump through: whatever the "
                "copied instructions left in one is about to be read by the rest of the "
                "function";
        return false;
    }
    at[0] = 0xE9U;
    const auto narrowed = static_cast<std::int32_t>(delta);
    std::memcpy(at + 1, &narrowed, sizeof(narrowed));
    return true;
}

} // namespace

namespace {

// A direct jump in the bytes taken, re-encoded for its new place: the four
// forms with a rel32 encoding (Jcc rel8 and rel32, JMP rel8 and rel32), each
// written as its rel32 form, which reaches the same destination from the copy
// when the copy is within reach of it. Everything else that branches by a
// distance (a call, LOOP and JCXZ, which have no rel32 form, a prefixed branch)
// is not re-encoded. delta is the distance the original names, from its end.
struct RelocatedBranch {
    std::uint8_t opcode[2] = {0, 0};
    std::size_t opcodeBytes = 0;
    std::int64_t delta = 0;
    [[nodiscard]] std::size_t length() const noexcept { return opcodeBytes + 4U; }
};

bool relocatableBranch(const std::uint8_t* const at, const std::size_t length,
                       RelocatedBranch& branch, std::string& why)
{
    if (length == 2U && at[0] >= 0x70U && at[0] <= 0x7FU) {   // Jcc rel8
        branch.opcode[0] = 0x0FU;
        branch.opcode[1] = static_cast<std::uint8_t>(0x80U + (at[0] - 0x70U));
        branch.opcodeBytes = 2U;
        branch.delta = static_cast<std::int8_t>(at[1]);
        return true;
    }
    if (length == 2U && at[0] == 0xEBU) {                      // JMP rel8
        branch.opcode[0] = 0xE9U;
        branch.opcodeBytes = 1U;
        branch.delta = static_cast<std::int8_t>(at[1]);
        return true;
    }
    if (length == 5U && at[0] == 0xE9U) {                      // JMP rel32
        branch.opcode[0] = 0xE9U;
        branch.opcodeBytes = 1U;
        std::int32_t wide = 0;
        std::memcpy(&wide, at + 1, sizeof(wide));
        branch.delta = wide;
        return true;
    }
    if (length == 6U && at[0] == 0x0FU && at[1] >= 0x80U && at[1] <= 0x8FU) {   // Jcc rel32
        branch.opcode[0] = 0x0FU;
        branch.opcode[1] = at[1];
        branch.opcodeBytes = 2U;
        std::int32_t wide = 0;
        std::memcpy(&wide, at + 2, sizeof(wide));
        branch.delta = wide;
        return true;
    }
    why = "it is a branch by a distance in a form this relocator does not re-encode (a "
          "call, LOOP or JCXZ, which have no four-byte form, or a branch with a prefix)";
    return false;
}

} // namespace

bool planPrologueRelocation(void* const function, ProloguePlan& plan, std::string& error)
{
    plan = ProloguePlan{};
    error.clear();
    if (function == nullptr) {
        error = "a function address is required";
        return false;
    }

    const std::uint8_t* entry = nullptr;
    std::size_t functionBytes = 0;
    if (!extentOf(function, entry, functionBytes, error)) {
        return false;
    }

    // A landing pad stays where it is. Writing over it would leave every
    // indirect call to this function faulting on a machine enforcing them.
    const std::uint8_t* patchAt = entry;
    bool keepsLandingPad = false;
    if (functionBytes >= sizeof(landingPad)
        && std::memcmp(entry, landingPad, sizeof(landingPad)) == 0) {
        patchAt = entry + sizeof(landingPad);
        keepsLandingPad = true;
    }

    // Whole instructions, until there is room for the jump.
    std::size_t taken = 0;
    while (taken < entryJumpBytes) {
        const std::size_t reached = static_cast<std::size_t>(patchAt - entry) + taken;
        if (reached >= functionBytes) {
            error = "this function's body ends before enough whole instructions have been "
                    "read to hold a jump, so there is nothing here to take";
            return false;
        }

        DecodedInstruction decoded;
        std::string why;
        if (!decodeInstruction(patchAt + taken, functionBytes - reached,
                               decoded, why)) {
            error = "the instruction at offset " + std::to_string(taken)
                + " of this function's opening bytes cannot be read: " + why
                + ". A prologue using forms this decoder does not know cannot be moved; the "
                  "entry patcher or a call through the table may still reach this function";
            return false;
        }
        // A direct jump is re-encoded in the copy to reach the same place
        // (relocatableBranch). One whose destination is strictly inside the
        // bytes taken is refused by the sweep below, like any branch there.
        if (decoded.relativeBranch && decoded.transfer != DecodedInstruction::Transfer::Call
            && !decoded.unprovableTarget) {
            RelocatedBranch branch;
            std::string branchWhy;
            if (!relocatableBranch(patchAt + taken, decoded.length, branch, branchWhy)) {
                error = "the instruction at offset " + std::to_string(taken)
                    + " of this function's opening bytes branches somewhere named as a distance "
                      "from itself, and " + branchWhy + ", so the site is refused";
                return false;
            }
            plan.rewroteBranches = true;
            taken += decoded.length;
            continue;
        }
        if (decoded.transfersControl) {
            error = "the instruction at offset " + std::to_string(taken)
                + " of this function's opening bytes ";
            switch (decoded.transfer) {
            case DecodedInstruction::Transfer::Call:
                error += "calls somewhere and comes back, so a thread that has gone through "
                         "it is standing in the callee with its return address inside the "
                         "bytes about to be overwritten. Nothing that reads instruction "
                         "pointers can see that";
                break;
            case DecodedInstruction::Transfer::IndirectJump:
                error += "jumps to an address it works out when it runs, so nothing read "
                         "here can say where a thread that took it has gone";
                break;
            case DecodedInstruction::Transfer::Exit:
            case DecodedInstruction::Transfer::None:
                error += "leaves without coming back, so moving it would put that departure "
                         "in a copy that ends by continuing into the rest of the function, "
                         "which is not where this goes";
                break;
            }
            return false;
        }
        if (!decoded.movable) {
            error = "the instruction at offset " + std::to_string(taken)
                + " of this function's opening bytes has a known length, but its form has "
                  "not been approved for relocation. The body decoder can step over it while "
                  "checking branch targets; that does not prove that moving it preserves what "
                  "it does";
            return false;
        }
        if (decoded.ripRelative) {
            plan.adjustedRipRelative = true;
        }
        taken += decoded.length;
    }

    // The whole body, for anything jumping back into what would be taken.
    // As integers, for the same reason the target is: a branch reaching another
    // function gives an address outside these bytes, and comparing that with
    // the relational operators on pointers is undefined once it leaves them.
    const auto takenBegin = reinterpret_cast<std::uintptr_t>(patchAt);
    const auto takenEnd = takenBegin + taken;

    std::size_t offset = 0;
    while (offset < functionBytes) {
        DecodedInstruction decoded;
        std::string why;
        if (!decodeInstruction(entry + offset, functionBytes - offset, decoded, why)) {
            error = "sweeping this function for branches stopped at offset "
                + std::to_string(offset) + ": " + why
                + ". Without a complete sweep there is no way to know whether something "
                  "later jumps into the bytes that would be overwritten, and writing "
                  "without knowing is the outcome worth avoiding";
            plan = ProloguePlan{};
            return false;
        }

        // An indirect jump anywhere in the body takes its destination at the
        // moment it runs, so nothing read here can show it does not land in the
        // bytes being taken. The sweep's whole claim is that no branch enters
        // them, and one of these makes that claim unavailable.
        if (decoded.unprovableTarget) {
            std::ostringstream message;
            message << "the instruction at offset " << offset
                    << " jumps to an address it works out when it runs, so nothing read "
                       "here can show it does not land in the "
                    << taken << " bytes a jump would be written over";
            error = message.str();
            plan = ProloguePlan{};
            return false;
        }

        // The first overwritten byte counts. A loop back to exactly there
        // lands on the jump that was written, so the body starts calling the
        // replacement, and the original handed out no longer behaves as the
        // function did.
        if (decoded.relativeBranch && decoded.branchTarget >= takenBegin
            && decoded.branchTarget < takenEnd) {
            std::ostringstream message;
            message << "the instruction at offset " << offset << " branches to offset "
                    << static_cast<std::size_t>(decoded.branchTarget
                                                - reinterpret_cast<std::uintptr_t>(entry))
                    << ", which is inside the " << taken
                    << " bytes a jump would be written over. That branch would land in the "
                       "middle of the jump and run whatever the remaining bytes happen to "
                       "be. Nothing can be written here; the entry patcher or a call through "
                       "the table may still reach this function";
            error = message.str();
            plan = ProloguePlan{};
            return false;
        }

        offset += decoded.length;
    }

    plan.entry = const_cast<std::uint8_t*>(entry);
    plan.functionBytes = functionBytes;
    plan.patchAddress = const_cast<std::uint8_t*>(patchAt);
    plan.takenBytes = taken;
    plan.expectedBytes.assign(patchAt, patchAt + taken);
    plan.bodyDigest = digestOf(entry, functionBytes);
    plan.keepsLandingPad = keepsLandingPad;
    return true;
}

bool installRelocatedPrologue(const ProloguePlan& plan,
                              void* const replacement,
                              Quiescer& quiescer,
                              TextWriter& writer,
                              RelocatedPrologue& installed,
                              std::string& error)
{
    installed = RelocatedPrologue{};
    error.clear();

    if (!plan.valid()) {
        error = "a planned site is required";
        return false;
    }

    auto* const patchAt = static_cast<std::uint8_t*>(plan.patchAddress);

    // Where the replacement is does not matter, because the entry reads its
    // destination from a word instead of naming it. What has to be near is that
    // word, and it is placed here.
    //
    // Two pages from one mapping, so both are near the entry. The first holds
    // the copy and is made executable; the second holds the word and stays
    // writable, because choosing what runs is a store into it. They cannot
    // share a page: a page that is both executable and writable is one this
    // does not need and should not ask for.
    const std::size_t page = runtime_agent::pageSize();
    // The copy's length: a re-encoded branch grows to its four-byte form.
    std::size_t relocatedBytes = 0;
    for (std::size_t at = 0; at < plan.takenBytes;) {
        DecodedInstruction decoded;
        std::string why;
        if (!decodeInstruction(plan.expectedBytes.data() + at, plan.takenBytes - at, decoded, why)) {
            error = "the recorded prologue cannot be decoded while sizing its copy: " + why;
            return false;
        }
        RelocatedBranch branch;
        std::string branchWhy;
        relocatedBytes += decoded.relativeBranch
                && relocatableBranch(plan.expectedBytes.data() + at, decoded.length, branch, branchWhy)
            ? branch.length()
            : decoded.length;
        at += decoded.length;
    }
    const std::size_t trampolineBytes =
        sizeof(landingPad) + relocatedBytes + relativeJumpBytes;
    std::size_t codeBytes = 0;
    if (page == 0 || !runtime_agent::roundUpToPages(trampolineBytes, page, codeBytes)) {
        error = "the system page size could not be determined, so the copy cannot be given "
                "pages of its own";
        return false;
    }
    const std::size_t mappedBytes = codeBytes + page;
    void* const trampoline = allocateNear(patchAt, mappedBytes);
    if (trampoline == nullptr) {
        error = "no memory could be mapped near this entry for the copy of its prologue and "
                "the word its jump reads";
        return false;
    }

    // The word the entry will read, at the start of the second page and
    // therefore aligned.
    auto* const selection = new (static_cast<std::uint8_t*>(trampoline) + codeBytes)
        std::atomic<void*>(nullptr);

    auto* const copy = static_cast<std::uint8_t*>(trampoline);
    // Reached through a pointer, which is an indirect branch, so it begins with
    // a landing pad whatever the target did.
    std::memcpy(copy, landingPad, sizeof(landingPad));
    // From what the plan recorded, not from the function. Reading the live
    // bytes here means a writer changing them during this copy and putting them
    // back before the comparison below leaves a trampoline holding half of each
    // while the check finds nothing wrong. The plan already owns the bytes it
    // decided about, and those are the ones being moved.
    // Copied instruction by instruction, since a re-encoded branch is longer
    // than the original: offset is where it sat, emitted where it now sits.
    //
    // Every operand naming an address as a distance from where it sat has to
    // name the same address from where it now sits.
    std::size_t offset = 0;
    std::size_t emitted = 0;
    while (offset < plan.takenBytes) {
        const std::uint8_t* const plannedAt = plan.expectedBytes.data() + offset;
        DecodedInstruction decoded;
        std::string why;
        if (!decodeInstruction(plannedAt, plan.takenBytes - offset, decoded, why)) {
            (void)::munmap(trampoline, mappedBytes);
            error = "the recorded prologue cannot be decoded while building its copy: " + why;
            return false;
        }
        std::uint8_t* const copiedAt = copy + sizeof(landingPad) + emitted;
        RelocatedBranch branch;
        std::string branchWhy;
        if (decoded.relativeBranch
            && relocatableBranch(plannedAt, decoded.length, branch, branchWhy)) {
            // The destination the original names, as an integer like the
            // planner's target, and the same destination from the copy.
            const auto destination = static_cast<std::intptr_t>(
                reinterpret_cast<std::uintptr_t>(patchAt) + offset + decoded.length
                + static_cast<std::uintptr_t>(branch.delta));
            const auto copiedEnd = reinterpret_cast<std::intptr_t>(copiedAt + branch.length());
            const std::intptr_t distance = destination - copiedEnd;
            if (distance > std::numeric_limits<std::int32_t>::max()
                || distance < std::numeric_limits<std::int32_t>::min()) {
                (void)::munmap(trampoline, mappedBytes);
                error = "the copy landed too far from a branch's destination for its four-byte "
                        "form to reach it";
                return false;
            }
            const auto narrowed = static_cast<std::int32_t>(distance);
            std::memcpy(copiedAt, branch.opcode, branch.opcodeBytes);
            std::memcpy(copiedAt + branch.opcodeBytes, &narrowed, sizeof(narrowed));
            offset += decoded.length;
            emitted += branch.length();
            continue;
        }
        if (!decoded.movable) {
            (void)::munmap(trampoline, mappedBytes);
            error = "the recorded prologue contains an instruction that is not approved for "
                    "relocation";
            return false;
        }
        std::memcpy(copiedAt, plannedAt, decoded.length);
        if (decoded.ripRelative) {
            std::int32_t displacement = 0;
            std::memcpy(&displacement, plannedAt + decoded.displacementOffset,
                        sizeof(displacement));

            // The original's end is formed as an integer for the same reason as
            // the branch target above: patchAt points into the function being
            // moved, which is not an array object this program declared. The
            // copy is our own mapping, so that one stays a pointer.
            const auto originalEnd = static_cast<std::intptr_t>(
                reinterpret_cast<std::uintptr_t>(patchAt) + offset + decoded.length);
            const auto copiedEnd = reinterpret_cast<std::intptr_t>(copiedAt + decoded.length);
            const std::intptr_t corrected =
                static_cast<std::intptr_t>(displacement) + originalEnd - copiedEnd;
            if (corrected > std::numeric_limits<std::int32_t>::max()
                || corrected < std::numeric_limits<std::int32_t>::min()) {
                (void)::munmap(trampoline, mappedBytes);
                error = "the copy landed too far from the original for an operand naming its "
                        "address as a distance to still reach what it named";
                return false;
            }
            const auto narrowed = static_cast<std::int32_t>(corrected);
            std::memcpy(copiedAt + decoded.displacementOffset, &narrowed, sizeof(narrowed));
        }
        offset += decoded.length;
        emitted += decoded.length;
    }

    if (!writeRelativeJump(copy + sizeof(landingPad) + emitted,
                           patchAt + plan.takenBytes, error)) {
        (void)::munmap(trampoline, mappedBytes);
        return false;
    }

    if (::mprotect(trampoline, codeBytes, PROT_READ | PROT_EXEC) != 0) {
        const std::string reason = errnoText(errno);
        (void)::munmap(trampoline, mappedBytes);
        error = "the copy could not be made executable: " + reason;
        return false;
    }
    __builtin___clear_cache(static_cast<char*>(trampoline),
                            static_cast<char*>(trampoline) + trampolineBytes);

    // Everything that allocates is done before anything is parked.
    //
    // StopTheWorldQuiescer stops threads wherever they are, including inside
    // malloc holding its lock. An allocation after that waits for a lock whose
    // holder cannot run until the lease is released, and the lease is held by
    // the thread doing the allocating. So the bytes to write, the room to save
    // the old ones into, and every part of the record that owns memory are
    // prepared here, and what runs under the lease only compares, copies and
    // stores. The prepared backend states the same rule over its own write.
    std::vector<std::uint8_t> written(plan.takenBytes, 0x90U);
    // jmp qword ptr [rip+disp32]. The distance is from the end of this
    // instruction to the word, and the word holds where to go.
    // Formed as an integer, like the two above: patchAt points into the
    // function being patched, and advancing it past the jump is arithmetic on
    // an object this program never declared.
    const auto fromEnd = static_cast<std::intptr_t>(
        reinterpret_cast<std::uintptr_t>(patchAt) + entryJumpBytes);
    const auto toSlot = reinterpret_cast<std::intptr_t>(selection);
    const std::intptr_t reach = toSlot - fromEnd;
    if (reach > std::numeric_limits<std::int32_t>::max()
        || reach < std::numeric_limits<std::int32_t>::min()) {
        (void)::munmap(trampoline, mappedBytes);
        error = "the word this entry's jump has to read was mapped further away than the "
                "jump can name";
        return false;
    }
    written[0] = 0xFFU;
    written[1] = 0x25U;
    const auto narrowed = static_cast<std::int32_t>(reach);
    std::memcpy(written.data() + 2, &narrowed, sizeof(narrowed));

    // Storage for what the entry holds now, so copying it under the lease is a
    // memcpy into room that already exists. The record's own vectors are filled
    // in here too; the fields that say a write happened are not, because a
    // caller reads selection to tell a refusal from a partial write.
    installed.savedBytes.assign(plan.takenBytes, 0U);
    installed.plan = plan;
    installed.installedBytes = written;

    // Several bytes change at once, so a thread standing inside them would run
    // the join of what was there and what is arriving. That range is exactly
    // what a policy able to account for threads has to be asked about, and it
    // is the same range nothing may jump into, which is the question the sweep
    // answers because no policy can.
    std::unique_ptr<QuiescenceLease> lease =
        quiescer.acquire(WriteRegion{plan.patchAddress, plan.takenBytes}, error);
    if (lease == nullptr) {
        (void)::munmap(trampoline, mappedBytes);
        installed = RelocatedPrologue{};
        return false;
    }

    // The bytes have to still be the ones that were swept. Anything may write
    // to a function's entry between planning and now: another patcher, a probe,
    // a debugger. If they changed, what was copied into the trampoline is not
    // what is here, and the conclusion that nothing branches into these bytes
    // was reached about different instructions. Compared with execution stopped,
    // because comparing while they can change answers nothing.
    // Two separate questions with two separate answers. The bytes being moved
    // decide whether what was copied is what is there. The whole body decides
    // whether the sweep's conclusion still holds, and changing a later
    // instruction into a branch back into the opening leaves the opening equal.
    const bool openingMatches =
        std::memcmp(patchAt, plan.expectedBytes.data(), plan.takenBytes) == 0;
    const bool bodyMatches =
        digestOf(static_cast<const std::uint8_t*>(plan.entry), plan.functionBytes)
        == plan.bodyDigest;
    if (!openingMatches || !bodyMatches) {
        // Threads first: formatting the refusal can wait on a lock a parked
        // thread is holding.
        lease.reset();
        (void)::munmap(trampoline, mappedBytes);
        installed = RelocatedPrologue{};
        error = openingMatches
            ? "this function's opening bytes are unchanged, and something wrote elsewhere in "
              "its body since it was planned. The sweep that found nothing branching into "
              "the bytes being taken was about instructions that are no longer there. Plan "
              "again"
            : "this function's opening bytes are not the ones this plan was made from, so "
              "something wrote to them in between and what was copied is not what is there. "
              "Plan again";
        return false;
    }

    // What the entry reaches from its first call, in the word before the jump
    // that reads it exists. A caller with nothing to select yet asks for the
    // copy, which runs the original: installing early is a write and nothing
    // else, and choosing comes afterwards.
    selection->store(replacement != nullptr ? replacement : copy,
                     std::memory_order_release);

    // Into room taken above, so this is a copy and not an allocation.
    std::memcpy(installed.savedBytes.data(), patchAt, plan.takenBytes);

    const TextWriteResult result = writer.write(patchAt, written.data(), written.size());

    // Threads go here, before anything below can allocate. What is left is
    // reading the result, filling in scalar fields, and possibly building an
    // error string, and the last of those takes the allocator.
    lease.reset();

    if (!result.changedBytes()) {
        (void)::munmap(trampoline, mappedBytes);
        installed = RelocatedPrologue{};
        error = result.message();
        return false;
    }

    // Scalars, and the fields a caller reads to tell a partial write from a
    // refusal. The vectors are filled in above, before the lease.
    installed.trampoline = trampoline;
    installed.trampolineBytes = trampolineBytes;
    installed.mappedBytes = mappedBytes;
    installed.selection = selection;
    installed.original = copy;

    if (!result.complete()) {
        // The bytes changed and the mapping could not be put back. The entry
        // reaches the replacement as asked, and something that should be
        // read-only is not, so the caller is told both.
        error = result.message();
        return false;
    }
    return true;
}

bool restoreRelocatedPrologue(const RelocatedPrologue& installed,
                              Quiescer& quiescer,
                              TextWriter& writer,
                              std::string& error)
{
    error.clear();
    if (installed.savedBytes.empty() || !installed.plan.valid()) {
        error = "there is nothing recorded to put back";
        return false;
    }
    if (installed.installedBytes.size() != installed.savedBytes.size()) {
        error = "this record does not say what installing wrote, so there is no way to tell "
                "whether the entry is still the one it describes";
        return false;
    }

    // The same bytes going back, so the same question about them.
    std::unique_ptr<QuiescenceLease> lease = quiescer.acquire(
        WriteRegion{installed.plan.patchAddress, installed.plan.takenBytes}, error);
    if (lease == nullptr) {
        return false;
    }

    // The entry has to still hold what this record's install put there.
    //
    // Installing compares the opening and the body before writing, and restore
    // had no equivalent: it wrote savedBytes back whenever the record looked
    // filled in. A record outliving its claim on the entry would then put its
    // bytes over whatever holds the entry now, which is the newer install, and
    // the caller would be told it succeeded.
    if (std::memcmp(installed.plan.patchAddress, installed.installedBytes.data(),
                    installed.installedBytes.size())
        != 0) {
        // Threads first: building the message can wait on a lock a parked
        // thread holds.
        lease.reset();
        error = "this entry no longer holds what installing wrote, so this record is not the "
                "one describing it and putting these bytes back would overwrite whatever "
                "does";
        return false;
    }

    const TextWriteResult result =
        writer.write(installed.plan.patchAddress, installed.savedBytes.data(),
                     installed.savedBytes.size());

    // Threads go before anything composes a message, for the reason the check
    // above gives.
    lease.reset();

    if (result.changedBytes() && !result.complete()) {
        // The entry holds the function's own bytes again and the page is
        // writable. Reporting that as a failure would say the restore did not
        // happen, and a caller acting on it would put the same bytes back over
        // themselves or leave the entry described as still redirected.
        error = result.message()
            + "; the entry holds the function's own bytes again, and the page it is on is "
              "still writable, which repairing needs no code write and no stop";
        return true;
    }
    if (!result.complete()) {
        error = result.message();
        return false;
    }

    // The copy stays mapped. A replacement was handed its address and may still
    // hold it, and a thread may be executing inside it now.
    return true;
}

} // namespace runtime_agent
