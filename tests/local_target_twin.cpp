// This local_twin is a namesake of the one in local_target_module.cpp, so the
// module's .symtab has two local functions called local_twin.

extern "C" {
__attribute__((noipa)) static long local_twin(const long x)
{
    return (x * 29 + 3) / 7 + 200;
}
}

long twinInSecondUnit(const long x)
{
    return local_twin(x);
}
