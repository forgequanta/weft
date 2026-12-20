/* UNKNOWN-kind dlsym lookup of a hostdata symbol (task 5.4). The data symbol
 * also has a direct GLOB_DAT relocation so both addresses must match. */
#include <dlfcn.h>

extern int test_host_data_alias;

int check_unknown_hostdata_alias(void)
{
    void *p = dlsym(RTLD_DEFAULT, "test_host_data_alias");
    return p == (void *)&test_host_data_alias ? 1 : 0;
}
