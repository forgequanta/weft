/* Attempts to call a symbol that the resolver only exposes as hostdata. */
extern int test_host_call(void);

int call_hostdata_as_function(void)
{
    return test_host_call();
}
