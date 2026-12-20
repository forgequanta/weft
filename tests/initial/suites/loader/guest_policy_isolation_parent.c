/*
 * Policy/search-isolation fixture parent (task 5.1).
 *
 * Depends on libffi.so.6, which is not wrapped/essential in the default Weft
 * policy and is available in host default x86 directories on the test target.
 * The fixture itself lives alone in an explicit library_paths directory; once
 * explicit library_paths is truly isolated, it must fail to load because its
 * dependency is not in that directory, RPATH/RUNPATH, or $ORIGIN.
 */
extern char ffi_type_complex_double;
char *volatile policy_ffi_anchor = &ffi_type_complex_double;

int policy_isolation_dep_nonnull(void)
{
    return policy_ffi_anchor != 0 ? 1 : 0;
}
