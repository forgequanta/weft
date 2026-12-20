/*
 * Test-only LD_PRELOAD interposer for task 2.1 D2 red tests.
 *
 * While WEFT_D2_FAIL_ENGINE_FLAG names an existing file, dlopen() calls for
 * libweft-engine.so fail. All other calls delegate to libc's dlopen.
 */
#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void *dlopen(const char *filename, int flags)
{
    static void *(*real_dlopen)(const char *, int) = NULL;
    const char *flag = getenv("WEFT_D2_FAIL_ENGINE_FLAG");

    if (flag != NULL && flag[0] != '\0' && filename != NULL &&
        strstr(filename, "libweft-engine.so") != NULL &&
        access(flag, F_OK) == 0)
        return NULL;
    if (real_dlopen == NULL)
        real_dlopen = (void *(*)(const char *, int))dlsym(RTLD_NEXT, "dlopen");
    if (real_dlopen == NULL)
        return NULL;
    return real_dlopen(filename, flags);
}
