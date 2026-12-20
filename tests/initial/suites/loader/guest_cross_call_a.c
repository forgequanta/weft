#include <dlfcn.h>

int cross_a_call_b(void)
{
    int (*fn)(void) = (int (*)(void))dlsym(RTLD_DEFAULT, "cross_b_work");
    if (!fn)
        return -1;
    return fn();
}
