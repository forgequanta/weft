/* Minimal x86_64 guest that requires a hostfunc symbol at load time. */
extern int shim_host_symbol(int x);

__attribute__((visibility("default")))
int req_call(int x)
{
    return shim_host_symbol(x);
}
