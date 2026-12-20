/* Consumer of the IFUNC dependency for sstrip tests (task 5.4). */
extern int dep_ifunc(void);

int ss_parent_call_ifunc(void)
{
    int (*volatile fn)(void) = dep_ifunc;
    return fn();
}
