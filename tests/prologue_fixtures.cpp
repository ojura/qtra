// Functions whose prologues are chosen to produce each of the planner's
// answers.
//
// They are written in assembly because the tests depend on the exact opening
// bytes. A C++ function compiled at the optimization level of the build would
// not do: the compiler decides its prologue, and it decides differently
// between builds, so a test written against one build would pass or fail for
// reasons unrelated to the case it checks.
//
// Each fixture has a .size directive, because the planner reads a function's
// extent from the symbol table and refuses a symbol whose recorded size is
// zero.

#include "tests/prologue_fixtures.h"

// The landing pad that opens each fixture, present exactly when the build asks
// for indirect branch tracking.
//
// The fixtures are written in assembly, so an unconditional endbr64 would give
// them a pad in a build that compiles its code without pads. A replacement
// compiled in that build would then lack a pad, while the fixture's entry
// begins with one and so requires one. Binding would be refused because the
// fixture differs from the compiled code, not because of a decision made by
// the code under test.
#if defined(__CET__) && ((__CET__ & 2) != 0)
#  define FIXTURE_LANDING_PAD "    endbr64\n"
#else
#  define FIXTURE_LANDING_PAD ""
#endif


// Returns its argument plus one. Its prologue is made of whole instructions
// known to the decoder. Their operands are registers and immediates, so they
// can be copied unchanged, and the body does not branch back into the opening
// bytes.
asm(".text\n"
    ".globl fixtureAddsOne\n"
    ".type fixtureAddsOne, @function\n"
    "fixtureAddsOne:\n"
    FIXTURE_LANDING_PAD
    R"(    push %rbp
    mov  %rsp, %rbp
    mov  %edi, %eax
    add  $1, %eax
    pop  %rbp
    ret
.size fixtureAddsOne, .-fixtureAddsOne
)");

// Like fixtureAddsOne, but it reads a counter through an operand that gives the
// counter's address as a distance from the instruction after it. If that
// instruction were moved without a corrected distance, the copy would read
// whatever is at that distance from the copy instead.
asm(".text\n"
    ".globl fixtureCounter\n"
    ".type fixtureCounter, @function\n"
    "fixtureCounter:\n"
    FIXTURE_LANDING_PAD
    R"(    mov  fixtureCounterStorage(%rip), %eax
    add  $1, %eax
    ret
.size fixtureCounter, .-fixtureCounter

.data
.globl fixtureCounterStorage
.type fixtureCounterStorage, @object
.size fixtureCounterStorage, 4
fixtureCounterStorage:
    .long 41
)");

// Opens with fldz (0xd9 0xee), an x87 floating-point instruction. The
// decoder's tables leave the x87 opcodes 0xd8 to 0xdf unset, so the decoder
// does not know the instruction's length and the planner refuses the function.
asm(".text\n"
    ".globl fixtureUndecodable\n"
    ".type fixtureUndecodable, @function\n"
    "fixtureUndecodable:\n"
    FIXTURE_LANDING_PAD
    R"(    fldz
    fstp %st(0)
    mov  $7, %eax
    ret
.size fixtureUndecodable, .-fixtureUndecodable
)");

// Opens with CPUID. The decoder knows its length, so the body sweep can step
// over it, but CPUID is not approved for copying into the trampoline. The test
// plans this function and never calls it, and checks that decoding a form does
// not approve it for relocation.
asm(".text\n"
    ".globl fixtureKnownButUnapproved\n"
    ".type fixtureKnownButUnapproved, @function\n"
    "fixtureKnownButUnapproved:\n"
    FIXTURE_LANDING_PAD
    R"(    cpuid
    nop
    nop
    nop
    ret
.size fixtureKnownButUnapproved, .-fixtureKnownButUnapproved
)");

// Opens with a short jump over three bytes to a place inside the bytes that
// would be taken. The copy would re-encode the jump, but its destination is
// inside the taken bytes, and the body sweep refuses a branch into them.
asm(".text\n"
    ".globl fixtureOpensWithABranch\n"
    ".type fixtureOpensWithABranch, @function\n"
    "fixtureOpensWithABranch:\n"
    FIXTURE_LANDING_PAD
    R"(    jmp  1f
    nop
    nop
    nop
1:
    mov  $9, %eax
    ret
.size fixtureOpensWithABranch, .-fixtureOpensWithABranch
)");

// Opens with JRCXZ, a relative branch that has no four-byte form. The
// relocator re-encodes only branches that have one, so the planner refuses
// this opening.
asm(".text\n"
    ".globl fixtureOpensWithJrcxz\n"
    ".type fixtureOpensWithJrcxz, @function\n"
    "fixtureOpensWithJrcxz:\n"
    FIXTURE_LANDING_PAD
    R"(    jrcxz 1f
    mov  $7, %eax
    mov  $8, %edx
    nop
    nop
    nop
    nop
    nop
    nop
    nop
    nop
1:
    mov  $9, %eax
    ret
.size fixtureOpensWithJrcxz, .-fixtureOpensWithJrcxz
)");

// A branch later in the body jumps back into the middle of the bytes that
// would be overwritten by the entry jump.
//
// With a landing pad, the pad takes the first four bytes, so the entry jump
// would start at offset four. The jump needs six bytes (entryJumpBytes). The
// two-byte xor and the three-byte add supply five, so the three-byte cmp is
// taken too, and the bytes taken run from offset four to offset eleven. The
// loop target is at offset six, at the start of the add, inside that range.
// A branch there would enter the written jump two bytes in, at its four-byte
// displacement, and the processor would run the displacement and the bytes
// after it as instructions. Without a landing pad, every offset is four lower.
asm(".text\n"
    ".globl fixtureBranchesIntoItsPrologue\n"
    ".type fixtureBranchesIntoItsPrologue, @function\n"
    "fixtureBranchesIntoItsPrologue:\n"
    FIXTURE_LANDING_PAD
    R"(    xor  %eax, %eax
2:
    add  $1, %eax
    cmp  $3, %eax
    jl   2b
    ret
.size fixtureBranchesIntoItsPrologue, .-fixtureBranchesIntoItsPrologue

# Loads a value into r11 among the bytes a jump would be written over, and reads
# it back afterwards. Anything that uses r11 to get from the copy back to the
# body returns a different answer, with nothing crashing to draw attention.
.globl fixtureKeepsAValueInR11
.type fixtureKeepsAValueInR11, @function
fixtureKeepsAValueInR11:
)"
    FIXTURE_LANDING_PAD
    R"(    mov  $0x5EED, %r11d
    nop
    nop
    nop
    nop
    nop
    nop
    mov  %r11d, %eax
    ret
.size fixtureKeepsAValueInR11, .-fixtureKeepsAValueInR11

# Calls through a register in the first bytes a jump would be written over.
#
# Planned and never run: the register holds nothing, so calling it would go
# somewhere arbitrary. What is being tested is that the planner refuses it, and
# setting the register up first would push the call past the bytes taken and
# test nothing.
.globl fixtureCallsThroughARegister
.type fixtureCallsThroughARegister, @function
fixtureCallsThroughARegister:
)"
    FIXTURE_LANDING_PAD
    R"(    call *%rax
    nop
    nop
    nop
    ret
.size fixtureCallsThroughARegister, .-fixtureCallsThroughARegister
)");

// A symbol that is not a function, for the planner's type check.
//
// It is an ordinary C++ definition, unlike the fixtures above, because the
// compiler already emits an exported symbol of type STT_OBJECT with a size,
// and those are the properties the planner reads. Written as an asm block of
// its own in .data, it breaks an LTO build: GCC attaches debug line
// information to inline assembly, and the assembler rejects that information
// in a data section.
unsigned long long fixtureNotAFunction = 0x1122334455667788ULL;
