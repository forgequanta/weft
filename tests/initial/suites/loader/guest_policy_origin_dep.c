/*
 * Policy/search-isolation fixture dependency (task 5.1).
 *
 * Built twice: normally into the controlled $ORIGIN directory (returns 41),
 * and with WEFT_POLICY_EVIL defined into the hostile LD_LIBRARY_PATH /
 * BOX64_LD_LIBRARY_PATH directory (returns 999).  A parent library must load
 * the controlled copy, never the environment-selected copy.
 */
int policy_origin_dep_value(void)
{
#ifdef WEFT_POLICY_EVIL
    return 999;
#else
    return 41;
#endif
}
