// This local_twin is a namesake of the one in patch_service_selftest.cpp: a
// function with local binding and the same name in another translation unit,
// so the executable's .symtab has two functions called local_twin.

asm(R"(
    .text
    .type local_twin, @function
    .p2align 4
local_twin:
    movq %rdi, %rax
    addq $200, %rax
    nop
    nop
    ret
    .size local_twin, .-local_twin
)");

extern "C" long local_twin(long x);

extern "C" long twin_in_second(const long x)
{
    return local_twin(x);
}

// The build compiles this file with -fpatchable-function-entry, so the
// compiler puts a prepared area before the opening CALL of
// prepared_opening_call. raw_opening_call has no prepared area
// (patchable_function_entry(0)), so its first instruction is the CALL. The
// callee of both CALLs is a leaf and does not depend on stack alignment.
extern "C" __attribute__((naked)) long prepared_call_callee(long)
{
    asm("lea 5(%rdi), %rax; ret");
}

extern "C" __attribute__((naked)) long prepared_opening_call(long)
{
    asm("call prepared_call_callee; add $2, %rax; ret");
}

extern "C" __attribute__((naked, patchable_function_entry(0))) long raw_opening_call(long)
{
    asm("call prepared_call_callee; add $2, %rax; ret");
}
