/* Weft guest executable launcher.
 *
 * Invoked as:
 *   weft-exec <x86_64-executable> [args...]
 *
 * Runs the x86_64 executable inside the embedding host process with the same
 * embedded box64-based Weft engine used by libweft-engine.so.  This is the
 * launcher target for guest fork+execve of x86_64 helper binaries.
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "weft_engine.h"

static int parse_int_env(const char *name, int fallback)
{
    const char *v = getenv(name);
    if (v == NULL || *v == '\0')
        return fallback;
    char *end = NULL;
    long n = strtol(v, &end, 10);
    if (end == v || !isdigit((unsigned char)v[0]) || n < -1 || n > 2)
        return fallback;
    return (int)n;
}

int main(int argc, char **argv, char **envp)
{
    weft_engine_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.library_paths = getenv("WEFT_EXEC_LIBRARY_PATHS");
    cfg.dynarec = parse_int_env("WEFT_EXEC_DYNAREC", -1);
    cfg.trace = parse_int_env("WEFT_EXEC_TRACE", 0);
    cfg.exit_policy = WEFT_EXIT_LINUX;
    cfg.host_dispatch_signal = 0;
    return weft_engine_exec_main(&cfg, argc, (const char *const *)argv, envp);
}
