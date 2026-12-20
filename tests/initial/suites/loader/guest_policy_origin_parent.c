/*
 * Policy/search-isolation fixture parent (task 5.1).
 *
 * Links against libpolicy_origin_dep.so.  Built once with $ORIGIN RUNPATH and
 * co-located dependency under an explicit library_paths directory, and once
 * without RUNPATH where the dependency exists only in a hostile environment
 * directory.
 */
extern int policy_origin_dep_value(void);

int policy_origin_parent_call(void)
{
    return policy_origin_dep_value() + 1;
}
