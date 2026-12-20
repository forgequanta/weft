/* Default-search IFUNC parent fixture (task 5.4): depends on
 * libguest_ifunc_dep2.so resolved by the documented default search set. */
extern int dep2_ifunc(void);

int parent2_call_ifunc(void)
{
    int (*volatile fn)(void) = dep2_ifunc;
    return fn();
}
