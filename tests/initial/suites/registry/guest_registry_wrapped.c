/* Undefined libc symbol normally resolved by box64 wrapped libc (abs).
 * Call through a volatile pointer to prevent the compiler from inlining the
 * builtin, forcing a PLT relocation for the symbol-resolution hook. */
extern int abs(int x);

int call_abs(int x)
{
    int (*volatile fn)(int) = abs;
    return fn(x);
}
