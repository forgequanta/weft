/*
 * Fake x86_64 libc.so.6 fixture (task 5.1).
 *
 * Used with an explicit absolute path to prove that a '/'-containing path
 * does not bypass the wrapped/emulated policy: libc.so.6 is a wrapped system
 * library, so the emulated fixture's unique probe must not be callable.
 */
int weft_libc_probe(void)
{
    return 321;
}

/* Second probe used when this fixture is built as libcrypt.so.1, a library
 * the documented policy classifies as wrapped but which is not in box64's
 * essential_libs list (so the precise/path heuristic can bypass wrapping). */
int weft_wrapped_policy_probe(void)
{
    return 331;
}
