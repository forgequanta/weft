/* IFUNC parent fixture (task 5.4): depends on relative soname
 * libguest_ifunc_dep.so via DT_NEEDED. */
extern int dep_ifunc(void);

int parent_call_ifunc(void)
{
    int (*volatile fn)(void) = dep_ifunc;
    return fn();
}
