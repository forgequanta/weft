/* Emulated x86 library used as a DT_NEEDED dependency to verify resolver
 * precedence over emulated-library fallback. */
int test_host_emu(int x)
{
    return x + 1000;
}
