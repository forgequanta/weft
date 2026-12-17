/*
 * guest_ver_missing.c -- helper guest fixture linked at build time against a
 * stub libguest_dep_b.so exporting dep_b_versioned@@WEFT_2.0. At runtime the
 * real libguest_dep_b.so in the fixture directory only provides WEFT_1.0, so
 * loading this library must fail with a clear version/dependency error.
 */
extern int dep_b_versioned(void);

int ver_missing_call(void)
{
    return dep_b_versioned();
}
