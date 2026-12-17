/* Already-loaded guest library defining symbols that collide with resolver
 * entries; it must take priority over the hostfunc/hostdata resolver. */
int test_host_i(int x)
{
    return x * 100 + 5;
}

int test_host_data = 77;

int get_priority_data(void)
{
    return test_host_data;
}
