/* Guest main library whose DT_NEEDED dependency defines test_host_emu. */
extern int test_host_emu(int x);

int call_test_host_emu(int x)
{
    return test_host_emu(x);
}
