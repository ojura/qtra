// The namesake of patch_service_selftest.cpp's local_twin: a function with
// local binding and the same name in another translation unit, so the
// executable's .symtab has two functions of that name.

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
