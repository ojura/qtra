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

// The size of the jump written at the entry, declared and described in
// prologue_relocation.h. The planner, the install and the callers that ask for
// the minimum size of a plan all read this one constant.
using runtime_agent::entryJumpBytes;

// ENDBR64. On a build that asks for landing pads, a function begins with one.
// The bytes are declared in patch_site.h beside requiresEndbr64, the property
// of a site that requires them. The alias landingPad is used here because what
// matters in this file is that the copy begins with one.
constexpr auto& landingPad = runtime_agent::endbr64Bytes;

// The size of a direct relative jump (jmp rel32). The copy ends with one to
// jump back into the function.
//
// An absolute jump through a register would reach any address, but the jump at
// the end of the copy must not change any register. A gateway written at a
// function's entry may use r11, because r11 is caller-saved and the function
// has not started running yet. The end of a relocated prologue is not an
// entry: the instructions just copied are the function's own, and one of them
// may have put a value in r11 for the rest of the function to read.
// Overwriting r11 there would corrupt the function in a way that shows up as a
// wrong value and not as a crash.
//
// A direct jump also does not need a landing pad at its destination. Where
// indirect branches may only reach an ENDBR64, the continuation in the middle
// of the function does not begin with one.
//
// The copy is placed near the function so that the jump's four-byte
// displacement reaches the function, and writeRelativeJump below refuses the
// install when it does not.
//
// That refusal could be avoided: an indirect jump that reads its destination
// from the eight bytes after it leaves every register unchanged, and a NOTRACK
// prefix on it removes the need for a landing pad at the destination (the
// prefix has no effect where indirect branch tracking is off). That encoding
// is not built: the refusal has not been seen, and replacing a tested encoding
// with an untested one for a case that has not occurred would add risk.
constexpr std::size_t relativeJumpBytes = 5;

std::string hex(const std::uint8_t byte)
{
    static const char digits[] = "0123456789abcdef";
    std::string text = "0x";
    text += digits[byte >> 4U];
    text += digits[byte & 0x0FU];
    return text;
}

// For each opcode, the parts of the instruction that follow it, so a length is
// computed and never guessed, and, as a separate decision, whether the forms of
// the opcode are approved for relocation.
//
// An opcode whose entry is left unset is refused. An uncertain length can make
// the sweep continue from the middle of an instruction, and after that, every
// boundary and branch target reported by the sweep is wrong.
enum OpcodeFlags : unsigned {
    formUnknown = 0U,
    formKnown = 1U << 0U,
    formModRM = 1U << 1U,
    formImm8 = 1U << 2U,

    // An immediate of sixteen or thirty-two bits, chosen by the operand size,
    // never sixty-four.
    formImmZ = 1U << 3U,

    // An immediate of sixteen, thirty-two or sixty-four bits. Only the moves of
    // an immediate into a register (B8 to BF) take this form.
    formImmV = 1U << 4U,

    formRel8 = 1U << 5U,
    formRelZ = 1U << 6U,

    // The unary group (F6 and F7). Two of its eight operations take an
    // immediate, and the ModR/M byte selects the operation.
    formGroupUnary = 1U << 7U,

    // The instruction contains an absolute address, eight bytes wide in long
    // mode.
    formMemoryOffset = 1U << 8U,

    // Approval for copying every form of this table entry. An entry without it
    // can still be decoded for the body sweep. For an opcode whose ModR/M
    // extension selects between movable and nonmovable forms, the decoder
    // decides after reading that byte.
    formMovable = 1U << 9U,
};

struct OpcodeTables {
    unsigned one[256]{};
    unsigned two[256]{};
};

// The tables are built by filling ranges, because a literal of 256 entries is
// hard to check by reading.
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

    // The arithmetic block repeats every eight opcodes: memory with register and
    // register with memory, each for a byte and a wide operand, then the
    // accumulator with an immediate.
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
    // 9b (WAIT) is left unset. It is one byte long, but compilers emit it in
    // front of an x87 floating-point instruction, and this decoder does not
    // read those. Decoding it as one byte would succeed and then refuse the
    // next byte anyway, so the decoder refuses 9b itself, and the refusal
    // message reports opcode 0x9b.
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

    // Approval for relocation is kept separate from length decoding on
    // purpose: a new table entry above stays nonmovable until it is reviewed
    // and added here. The approved forms are straight-line integer arithmetic,
    // data movement, stack work, comparisons, shifts, no-ops, and the vector
    // forms commonly emitted by compilers at the opening of a function. For a
    // group opcode with both approved and refused operations, decodeInstruction
    // decides from the ModR/M extension.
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

    // The decoder reads from a copy of the bytes that belong to this function,
    // so every read stays inside them. Checking the length afterwards would come
    // too late: the read would already have gone past the end, and the byte
    // after a function can be on a page that is not mapped.
    //
    // At most fifteen bytes are copied, because the architecture limits an
    // instruction to fifteen bytes, and an instruction that needs more than
    // that, or more than belong to the function, is refused below. The buffer
    // is twice that size, so parsing that runs further before it is refused
    // stays inside the buffer: a run of prefix bytes without an opcode would
    // otherwise run off the end of a buffer of exactly fifteen bytes. The
    // padding is zero, and zero is not a prefix, so the prefix loop stops there.
    constexpr std::size_t longestInstruction = 15;
    std::uint8_t window[longestInstruction * 2] = {};
    const std::size_t readable = available < longestInstruction ? available
                                                                : longestInstruction;
    std::memcpy(window, at, readable);

    // The instruction's real address. A branch encodes its destination as a
    // distance from the end of the instruction, so the target is computed from
    // the real address; computed from the copy's address, it would point into
    // this stack frame.
    const std::uint8_t* const origin = at;
    at = window;

    std::size_t offset = 0;
    bool operandSize16 = false;
    bool rexW = false;

    // Legacy prefixes. The address-size prefix is refused because it changes
    // the meaning of the addressing bytes, and the code emitted by compilers
    // here does not need it.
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
            error = "an address-size prefix changes the meaning of the addressing bytes, and "
                    "this decoder does not read that form";
            return false;
        }
        break;
    }

    // The VEX prefixes (C4 and C5) are refused explicitly, so the message
    // reports the prefix that was found instead of calling it an unknown
    // opcode.
    if (at[offset] == 0xC4U || at[offset] == 0xC5U) {
        error = "a vector prefix at " + hex(at[offset])
            + " introduces the extended encoding, and this decoder does not read that encoding. The "
              "sweep does not handle a build that uses those instructions";
        return false;
    }

    // A REX prefix comes immediately before the opcode.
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
        // The opcode is recorded, because the code below needs the
        // instruction's identity and not only its length.
        primaryOpcode = second;
        if (second == 0x38U || second == 0x3AU) {
            // The three-byte opcode maps 0F 38 and 0F 3A. Every instruction in
            // the first takes a ModR/M byte, and every instruction in the second
            // takes a ModR/M byte and a one-byte immediate.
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
                // A SIB (scale-index-base) byte follows and describes the
                // address.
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
                // The only form that encodes an address as a distance from the
                // end of the instruction (RIP-relative).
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
    // that transfer control or have not been reviewed. Each approved ModR/M
    // extension is listed here; a known length for the group does not approve
    // its members.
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
        // A near branch in long mode always has a four-byte displacement. The
        // operand-size prefix does not shorten it, and compilers emit that
        // prefix here only as padding to align the code after it, so reading
        // two bytes because the prefix is present would end the decode in the
        // middle of the displacement.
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
        // A relative call comes back and a relative jump does not. Either way,
        // moving the instruction changes its destination, and that is handled
        // separately: the planner re-encodes a direct jump in the bytes taken
        // (relocatableBranch) and refuses every other relative branch there.
        decoded.transfer = (!escaped && primaryOpcode == 0xE8U)
            ? DecodedInstruction::Transfer::Call
            : DecodedInstruction::Transfer::Exit;
        // The target is computed with integers, not by advancing the pointer.
        //
        // origin points into a function's instructions. This program never
        // declared those bytes as an array, so the language does not define how
        // far a pointer into them may be advanced, and a compiler may assume
        // that the pointer stays within an object that does not exist. Integer
        // arithmetic gives the same result on the machine and does not let the
        // compiler assume anything about objects.
        //
        // delta is signed and often negative. Converting it to the unsigned type
        // and adding wraps around to exactly the two's-complement result wanted,
        // and unsigned wraparound is defined, unlike signed overflow.
        const auto instructionEnd =
            reinterpret_cast<std::uintptr_t>(origin) + static_cast<std::uintptr_t>(offset);
        decoded.branchTarget = instructionEnd + static_cast<std::uintptr_t>(delta);
    }

    // XBEGIN (C7 F8) shares its opcode with an ordinary move, and the ModR/M
    // byte tells the two apart. Its operand is the distance to the address
    // where the processor continues if the transaction aborts, so moving it
    // would send an abort somewhere else. It is a relative branch, so the
    // decoder marks it as one, and the planner refuses it.
    if (!escaped && primaryOpcode == 0xC7U && modrmByte == 0xF8U) {
        decoded.relativeBranch = true;
        decoded.transfersControl = true;
        decoded.transfer = DecodedInstruction::Transfer::Call;
        // The decoder does not read the distance, so the abort address is not
        // known here. The instruction is marked unprovable, so the sweep refuses
        // it anywhere in the body as well as in the bytes being taken: without
        // the target, the sweep cannot show that it does not enter them.
        decoded.unprovableTarget = true;
    }

    // XABORT (C6 F8) shares its opcode with an ordinary byte-sized move and is
    // told apart the same way. Inside a transaction it ends the transaction and
    // continues at the abort address given by the matching XBEGIN, so it does
    // not reach the instruction after it.
    if (!escaped && primaryOpcode == 0xC6U && modrmByte == 0xF8U) {
        decoded.transfersControl = true;
        decoded.transfer = DecodedInstruction::Transfer::Exit;
        decoded.unprovableTarget = true;
    }

    // Instructions that leave and do not continue into the next instruction: a
    // return to a different privilege level (SYSRET), a resume from system
    // management mode (RSM), a deliberate fault (UD2 and UD0) and a halt (HLT).
    // An opening that contains one does not reach the jump back that ends the
    // copy.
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

    // The other instructions that transfer control: indirect calls and jumps,
    // returns, software interrupts and system calls.
    //
    // The reg field of the ModR/M byte selects one of the eight operations of
    // opcode FF: an increment, a decrement, two calls, two jumps, a push and
    // one reserved encoding. Only the middle four transfer control, and the two
    // jumps are worse than the two calls: a jump's destination is decided at
    // run time, and the sweep over the body reads only the bytes, so it does
    // not show whether the jump enters the bytes being taken.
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
        // A software interrupt comes back to the next instruction; a return,
        // IRET included, does not.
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
        // Of the eight operations of this opcode, only TEST (reg field 0 or 1)
        // takes an immediate, and the reg field of the ModR/M byte selects the
        // operation. F6, the byte-wide form, takes a one-byte immediate
        // whatever the operand size.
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

    // An x86-64 instruction is at most fifteen bytes long, so a longer result
    // means the decode went wrong and the extra bytes belong to other
    // instructions.
    if (decoded.length > longestInstruction) {
        error = "the instruction decoded to " + std::to_string(decoded.length)
            + " bytes, and an x86 instruction is at most fifteen bytes long, so this decode is wrong";
        return false;
    }
    // The instruction also has to fit in the bytes that belong to the code being
    // read. Otherwise a symbol of one byte could yield an instruction five bytes
    // long, made of its own byte and the bytes that follow it.
    if (decoded.length > available) {
        error = "the instruction at this address needs " + std::to_string(decoded.length)
            + " bytes and only " + std::to_string(available)
            + " belong to this function, so reading it would be reading past the end of it";
        return false;
    }

    // movable is false for every control transfer, even where an approved
    // table range includes its opcode. The planner refuses control transfers
    // with their specific reasons before it checks movable, so this is a
    // second check and not the only one.
    decoded.movable = movable && !decoded.relativeBranch && !decoded.transfersControl;
    return true;
}

namespace {

// A digest of a run of bytes (64-bit FNV-1a), for noticing that they changed.
//
// It does not resist a deliberately constructed collision. It answers whether
// the function is still the one that was swept, and a different digest means
// that another patcher or a probe wrote to it. It does not allocate, because
// it is recomputed while every thread is stopped.
std::uint64_t digestOf(const std::uint8_t* const from, const std::size_t bytes) noexcept
{
    std::uint64_t hash = 1469598103934665603ULL;
    for (std::size_t i = 0; i < bytes; ++i) {
        hash ^= from[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

// The function's extent. The sweep needs it, and here it comes from the symbol
// tables: the dynamic symbol table, or the .symtab of the object that contains
// the address (functionAt, elf_object.h).
//
// The symbol has to start at the address given by the caller, and it has to
// be a function. An address partway into a function is refused instead of
// being answered with that function's entry, because everything downstream
// would then plan against an entry other than the requested address: the
// sweep would measure the wrong body, the bytes taken would come from the
// wrong place, and the jump would be written at the start of a function that
// was not requested. A pointer into data is refused for the same reason, since
// relocating a prologue there would decode whatever the bytes happen to be as
// instructions.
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

// Maps room for the copy close enough to the function that a moved operand
// encoding an address as a distance still reaches that address.
//
// The correction is a signed thirty-two-bit distance, so the copy has to be
// within two gigabytes of the original, and asking for an address near the
// function achieves that. When every nearby attempt fails, the pages are
// mapped anywhere. The install then succeeds only if those pages happen to be
// within reach of the function, because the jump back at the end of the copy
// (writeRelativeJump) and every adjusted operand or re-encoded branch are
// refused when their distance does not fit in thirty-two bits.
void* allocateNear(const std::uint8_t* const target, const std::size_t bytes)
{
    const std::size_t page = runtime_agent::pageSize();
    std::size_t rounded = 0;
    if (page == 0 || !runtime_agent::roundUpToPages(bytes, page, rounded)) {
        return nullptr;
    }
    const auto base = runtime_agent::pageBase(reinterpret_cast<std::uintptr_t>(target), page);
    const auto stride = static_cast<std::uintptr_t>(page);

    // The search goes outward from the function in both directions, in steps
    // that double up to one gigabyte, well inside the two-gigabyte reach of a
    // thirty-two-bit displacement.
    constexpr std::uintptr_t limit = 1ULL << 30U;
    for (std::uintptr_t step = stride; step < limit; step *= 2U) {
        // The search goes below the function only while there is room below
        // it. The addresses are unsigned, so a step larger than the address
        // would wrap to near the top of the address space, and every attempt
        // there would fail for a reason unrelated to the search. For a binary
        // linked at a fixed low address, the step exceeds the address within a
        // few doublings, and without this check every later attempt below the
        // function would fail, so the search would continue only above it.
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

// A direct jump in the bytes taken, re-encoded for its new place. The four
// forms that have a rel32 encoding (Jcc rel8 and rel32, JMP rel8 and rel32)
// are each written in their rel32 form, and the rel32 form reaches the same
// destination from the copy as long as the copy is within two gigabytes of
// it. relocatableBranch refuses every other branch by a distance: a call,
// LOOP and JCXZ (these two have no rel32 form) and a branch with a prefix.
// delta is the distance encoded in the original, measured from its end.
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
    why = "the relocator re-encodes only an unprefixed JMP or Jcc (LOOP and JCXZ do not have a "
          "four-byte form)";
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

    // A landing pad stays where it is. Writing over it would make every
    // indirect call to this function fault on a machine that enforces indirect
    // branch tracking.
    const std::uint8_t* patchAt = entry;
    bool keepsLandingPad = false;
    if (functionBytes >= sizeof(landingPad)
        && std::memcmp(entry, landingPad, sizeof(landingPad)) == 0) {
        patchAt = entry + sizeof(landingPad);
        keepsLandingPad = true;
    }

    // Whole instructions are taken until there is room for the jump.
    std::size_t taken = 0;
    while (taken < entryJumpBytes) {
        const std::size_t reached = static_cast<std::size_t>(patchAt - entry) + taken;
        if (reached >= functionBytes) {
            error = "this function's body ends before enough whole instructions have been "
                    "read to hold a jump, so the jump does not fit in this function";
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
        // (relocatableBranch). If its destination is inside the bytes taken,
        // the sweep below refuses it, as it refuses every branch into them.
        if (decoded.relativeBranch && decoded.transfer != DecodedInstruction::Transfer::Call
            && !decoded.unprovableTarget) {
            RelocatedBranch branch;
            std::string branchWhy;
            if (!relocatableBranch(patchAt + taken, decoded.length, branch, branchWhy)) {
                error = "the instruction at offset " + std::to_string(taken)
                    + " of this function's opening bytes branches to a target given as a distance "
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
                error += "calls another function and returns, so a thread that has gone through "
                         "it is executing in the callee with its return address inside the "
                         "bytes about to be overwritten. A check of the threads' instruction "
                         "pointers does not see that thread";
                break;
            case DecodedInstruction::Transfer::IndirectJump:
                error += "jumps to an address computed when it runs, so the bytes read "
                         "here do not show where a thread that took it has gone";
                break;
            case DecodedInstruction::Transfer::Exit:
            case DecodedInstruction::Transfer::None:
                error += "leaves the function without returning, so moving it would put that exit "
                         "in a copy that ends by continuing into the rest of the function, "
                         "and this instruction does not go there";
                break;
            }
            return false;
        }
        if (!decoded.movable) {
            error = "the instruction at offset " + std::to_string(taken)
                + " of this function's opening bytes has a known length, but its form has "
                  "not been approved for relocation. The body decoder can step over it while "
                  "checking branch targets; that does not prove that moving it preserves its "
                  "effect";
            return false;
        }
        if (decoded.ripRelative) {
            plan.adjustedRipRelative = true;
        }
        taken += decoded.length;
    }

    // The whole body is swept for a branch back into the bytes that would be
    // taken. The bounds are integers for the same reason as the branch target:
    // a branch that reaches another function gives an address outside these
    // bytes, and comparing that address with pointer bounds through the
    // relational operators is undefined once it leaves them.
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
        // moment it runs, so the bytes read here do not show whether its
        // destination is inside the bytes being taken. The sweep exists to
        // conclude that every branch stays out of them, and a single indirect
        // jump prevents that conclusion.
        if (decoded.unprovableTarget) {
            std::ostringstream message;
            message << "the instruction at offset " << offset
                    << " jumps to an address computed when it runs, so the bytes read "
                       "here do not show that it stays out of the "
                    << taken << " bytes to be overwritten by the entry jump";
            error = message.str();
            plan = ProloguePlan{};
            return false;
        }

        // The first overwritten byte counts too. A loop back to exactly that
        // byte arrives at the written jump, so the body would start calling the
        // replacement, and the copy given out as the original would no longer
        // behave as the function did.
        if (decoded.relativeBranch && decoded.branchTarget >= takenBegin
            && decoded.branchTarget < takenEnd) {
            std::ostringstream message;
            message << "the instruction at offset " << offset << " branches to offset "
                    << static_cast<std::size_t>(decoded.branchTarget
                                                - reinterpret_cast<std::uintptr_t>(entry))
                    << ", inside the " << taken
                    << " bytes to be overwritten by the entry jump. That branch would arrive in the "
                       "middle of the jump and run the remaining bytes as instructions. The "
                       "entry is not written here; the entry patcher or a call through "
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

    // The replacement can be anywhere, because the entry reads its destination
    // from a word instead of encoding the destination itself. The word has to
    // be near the entry, and it is placed here.
    //
    // The copy's pages and the word's page come from one mapping, so all of
    // them are near the entry. The copy's pages are made executable; the
    // word's page stays writable, because choosing the destination is a store
    // into it. They are kept on separate pages because a page that is both
    // executable and writable is not needed here and should not be requested.
    const std::size_t page = runtime_agent::pageSize();
    // The copy's length. A re-encoded branch is longer in the copy, because it
    // takes its four-byte form.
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
        error = "memory near this entry could not be mapped for the copy of its prologue and "
                "the word read by its jump";
        return false;
    }

    // The word to be read by the entry's jump, at the start of the page after
    // the copy's pages, and therefore aligned.
    auto* const selection = new (static_cast<std::uint8_t*>(trampoline) + codeBytes)
        std::atomic<void*>(nullptr);

    auto* const copy = static_cast<std::uint8_t*>(trampoline);
    // The copy is reached through a pointer, so a call to it is an indirect
    // branch, and the copy begins with a landing pad whether or not the target
    // does.
    std::memcpy(copy, landingPad, sizeof(landingPad));
    // The copy is built from the bytes recorded in the plan, not from the
    // function. If the live bytes were read here, a writer could change them
    // during this copy and put them back before the comparison below, and the
    // trampoline would hold part of each version while the check passes. The
    // plan holds a copy of the bytes chosen during planning, and those are the
    // bytes being moved.
    //
    // The bytes are copied one instruction at a time, because a re-encoded
    // branch is longer than the original: offset is the instruction's position
    // in the original, and emitted is its position in the copy.
    //
    // Every operand that encodes an address as a distance from its old
    // position has to reach the same address from its new position.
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
            // The destination encoded in the original, computed as an integer
            // like the planner's target, and the distance to the same
            // destination from the copy.
            const auto destination = static_cast<std::intptr_t>(
                reinterpret_cast<std::uintptr_t>(patchAt) + offset + decoded.length
                + static_cast<std::uintptr_t>(branch.delta));
            const auto copiedEnd = reinterpret_cast<std::intptr_t>(copiedAt + branch.length());
            const std::intptr_t distance = destination - copiedEnd;
            if (distance > std::numeric_limits<std::int32_t>::max()
                || distance < std::numeric_limits<std::int32_t>::min()) {
                (void)::munmap(trampoline, mappedBytes);
                error = "the copy was mapped too far from a branch's destination for its four-byte "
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

            // The original's end is computed as an integer for the same reason
            // as the branch target above: patchAt points into the function
            // being moved, and this program did not declare the function's
            // bytes as an array object. The copy is this program's own mapping,
            // so its address stays a pointer.
            const auto originalEnd = static_cast<std::intptr_t>(
                reinterpret_cast<std::uintptr_t>(patchAt) + offset + decoded.length);
            const auto copiedEnd = reinterpret_cast<std::intptr_t>(copiedAt + decoded.length);
            const std::intptr_t corrected =
                static_cast<std::intptr_t>(displacement) + originalEnd - copiedEnd;
            if (corrected > std::numeric_limits<std::int32_t>::max()
                || corrected < std::numeric_limits<std::int32_t>::min()) {
                (void)::munmap(trampoline, mappedBytes);
                error = "the copy was mapped too far from the original for an operand that gives an "
                        "address as a distance to still reach that address";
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

    // Everything that allocates is done before any thread is parked.
    //
    // StopTheWorldQuiescer stops threads wherever they are, including inside
    // malloc while it holds its lock. An allocation after that would wait for
    // a lock whose holder cannot run until the lease is released, and the
    // thread doing the allocation holds the lease. So the bytes to write, the
    // storage for the old bytes, and every part of the record that owns memory
    // are prepared here, and the code under the lease only compares, copies
    // and stores. The prepared backend follows the same rule for its own
    // write.
    std::vector<std::uint8_t> written(plan.takenBytes, 0x90U);
    // jmp qword ptr [rip+disp32]. The distance is from the end of this
    // instruction to the word, and the word holds the destination.
    //
    // The end is computed as an integer, like the two above: patchAt points
    // into the function being patched, and advancing it past the jump would be
    // pointer arithmetic outside any object declared by this program.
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

    // Storage for the entry's current bytes, so that copying them under the
    // lease is a memcpy into storage that already exists. The record's own
    // vectors are filled in here too. The fields that report a write are not,
    // because a caller reads selection to tell a refusal from a partial write.
    installed.savedBytes.assign(plan.takenBytes, 0U);
    installed.plan = plan;
    installed.installedBytes = written;

    // Several bytes change at once, so a thread executing inside them would
    // run a mix of the old and the new bytes. A quiescer that accounts for
    // threads has to be asked about exactly that range. Branches into the same
    // range were ruled out by the sweep, because a quiescer does not check
    // branches.
    std::unique_ptr<QuiescenceLease> lease =
        quiescer.acquire(WriteRegion{plan.patchAddress, plan.takenBytes}, error);
    if (lease == nullptr) {
        (void)::munmap(trampoline, mappedBytes);
        installed = RelocatedPrologue{};
        return false;
    }

    // The bytes have to be the ones that were swept. Anything may write to a
    // function's entry between planning and now: another patcher, a probe or a
    // debugger. If the bytes changed, the trampoline holds a copy of different
    // bytes, and the sweep's conclusion about branches into these bytes was
    // reached about different instructions. They are compared while execution
    // is stopped, because a comparison made while they can still change would
    // be out of date at once.
    //
    // The opening and the body are two separate checks. The bytes being moved
    // show whether the copy matches the entry. The whole body shows whether
    // the sweep's conclusion still holds, and changing a later instruction into
    // a branch back into the opening leaves the opening unchanged.
    const bool openingMatches =
        std::memcmp(patchAt, plan.expectedBytes.data(), plan.takenBytes) == 0;
    const bool bodyMatches =
        digestOf(static_cast<const std::uint8_t*>(plan.entry), plan.functionBytes)
        == plan.bodyDigest;
    if (!openingMatches || !bodyMatches) {
        // Release the threads first: formatting the refusal can wait on a lock
        // held by a parked thread.
        lease.reset();
        (void)::munmap(trampoline, mappedBytes);
        installed = RelocatedPrologue{};
        error = openingMatches
            ? "this function's opening bytes are unchanged, and something wrote elsewhere in "
              "its body since it was planned. The sweep that checked for branches into "
              "the bytes being taken read instructions that have since changed. Plan "
              "again"
            : "this function's opening bytes are not the ones this plan was made from, so "
              "something wrote to them in between and what was copied is not what is there. "
              "Plan again";
        return false;
    }

    // The word holds the entry's destination before the jump that reads it
    // exists, so the first call through the jump already goes there. A caller
    // that is not selecting a replacement yet passes null and gets the copy,
    // so the entry keeps running the original function: the install is then
    // only a write, and the choice comes afterwards.
    selection->store(replacement != nullptr ? replacement : copy,
                     std::memory_order_release);

    // This copies into storage reserved above, so it does not allocate.
    std::memcpy(installed.savedBytes.data(), patchAt, plan.takenBytes);

    const TextWriteResult result = writer.write(patchAt, written.data(), written.size());

    // The threads are released here, before anything below can allocate. The
    // rest reads the result, fills in scalar fields and may build an error
    // string, and building the string takes the allocator.
    lease.reset();

    if (!result.changedBytes()) {
        (void)::munmap(trampoline, mappedBytes);
        installed = RelocatedPrologue{};
        error = result.message();
        return false;
    }

    // The scalars, including the fields read by a caller to tell a partial
    // write from a refusal. The vectors were filled in above, before the lease.
    installed.trampoline = trampoline;
    installed.trampolineBytes = trampolineBytes;
    installed.mappedBytes = mappedBytes;
    installed.selection = selection;
    installed.original = copy;

    if (!result.complete()) {
        // The bytes changed, and the protection of the mapping could not be
        // restored. The entry reaches the requested destination, and the page
        // that holds the entry is still writable, so the caller is told both.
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

    // The restore writes the same bytes as the install, so it asks the
    // quiescer about the same range.
    std::unique_ptr<QuiescenceLease> lease = quiescer.acquire(
        WriteRegion{installed.plan.patchAddress, installed.plan.takenBytes}, error);
    if (lease == nullptr) {
        return false;
    }

    // The entry has to hold the bytes written by this record's install.
    //
    // Installing compares the opening and the body before writing, and the
    // restore compares the entry with installedBytes for the same reason.
    // Without that check, a record that outlived its claim on the entry would
    // put its bytes over the newer install that holds the entry now, and the
    // caller would be told that the restore succeeded.
    if (std::memcmp(installed.plan.patchAddress, installed.installedBytes.data(),
                    installed.installedBytes.size())
        != 0) {
        // Release the threads first: building the message can wait on a lock
        // held by a parked thread.
        lease.reset();
        error = "this entry has changed since the install wrote it, so this record does not "
                "describe it, and putting these bytes back would overwrite the code there "
                "now";
        return false;
    }

    const TextWriteResult result =
        writer.write(installed.plan.patchAddress, installed.savedBytes.data(),
                     installed.savedBytes.size());

    // The threads are released before a message is built, for the reason
    // given at the check above.
    lease.reset();

    if (result.changedBytes() && !result.complete()) {
        // The entry holds the function's own bytes again, and its page is still
        // writable. Reporting that as a failure would say that the restore did
        // not happen, and a caller acting on it would write the same bytes back
        // over themselves or keep describing the entry as redirected.
        error = result.message()
            + "; the entry holds the function's own bytes again, and its page is "
              "still writable; repairing that needs neither a code write nor a stop";
        return true;
    }
    if (!result.complete()) {
        error = result.message();
        return false;
    }

    // The copy stays mapped. A replacement was given its address and may still
    // hold it, and a thread may be executing inside it now.
    return true;
}

} // namespace runtime_agent
