/*
 * Fake x86_64 C++ runtime fixture (task 5.1).
 *
 * Built as libstdc++.so.6 (cxx probe returns 111) and libgcc_s.so.1 (gcc
 * probe returns 222).  The runner compares the real engine's actual loading
 * category against the documented loader policy decision.
 */
#ifdef WEFT_POLICY_RUNTIME_GCC
int weft_gcc_runtime_probe(void)
{
    return 222;
}
#else
int weft_cxx_runtime_probe(void)
{
    return 111;
}
#endif
