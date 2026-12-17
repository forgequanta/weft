/*
 * Bad guest fixture: linked against a stub libweft_missing_dep.so that is not
 * present at runtime, so its DT_NEEDED dependency is unresolvable.
 */
extern int weft_missing_dep_func(void);

int guest_bad_dep_call(void)
{
    return weft_missing_dep_func();
}
