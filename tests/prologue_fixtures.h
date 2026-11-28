#pragma once

// Functions whose opening bytes are known exactly, so
// tests/hotpatch_selftest.cpp can expect an exact answer from the prologue
// planner for each of them.

#include <cstdint>

extern "C" {

// Adds one to its argument. Its prologue is made of whole instructions known
// to the decoder. Their operands are registers and immediates, so they can be
// copied unchanged, and the body does not branch back into them.
int fixtureAddsOne(int value);

// A data object, not a function. hotpatch_selftest passes its address to the
// planner and expects a refusal, because the symbol's bytes are data.
extern unsigned long long fixtureNotAFunction;

// Reads a counter through an operand that gives the counter's address as a
// distance from the instruction after it, so the copy of that instruction
// needs a corrected distance.
int fixtureCounter(void);
extern int fixtureCounterStorage;

// Opens with CPUID. The decoder knows its length, so the body sweep can step
// over it, but CPUID is not approved for relocation. The test plans this
// function and never calls it.
int fixtureKnownButUnapproved(void);

// Opens with fldz, an x87 floating-point instruction. The decoder does not
// read x87 instructions, so the planner refuses this function.
int fixtureUndecodable(void);

// Each opens with a relative branch: fixtureOpensWithABranch with a short jump
// to a place inside the bytes that would be taken, and fixtureOpensWithJrcxz
// with JRCXZ, a branch that has no four-byte form.
int fixtureOpensWithABranch(void);
int fixtureOpensWithJrcxz(void);

// Loops back to a place inside the bytes that would be overwritten by the
// entry jump.
int fixtureBranchesIntoItsPrologue(void);

// Puts a value in r11 in its opening bytes and reads it afterwards.
//
// r11 is caller-saved, so a gateway at a function's entry may use it, because
// at the entry the function has not started running. The jump back at the end
// of a relocated copy is not at an entry. The instructions copied before it
// are the function's own. In this function one of them puts a value in r11,
// and the rest of the function reads that value. A jump back through r11 would
// overwrite the value, and the function would return a different answer
// without crashing.
int fixtureKeepsAValueInR11(void);

// Calls through a register in its opening bytes. The test plans this function
// and never calls it, because rax is not set up with an address to call.
//
// A thread that has made that call is executing in the callee, with its return
// address inside the bytes that would be overwritten by the entry jump. A
// check that reads the threads' instruction pointers finds that thread outside
// those bytes, and the call's destination is decided at run time, so a scan of
// the body does not show where the call goes either.
int fixtureCallsThroughARegister(void);

} // extern "C"
