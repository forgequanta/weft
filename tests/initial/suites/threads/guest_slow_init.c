/*
 * Unrelated DSO whose constructor calls a blocking host callback. Used to
 * verify final dlclose reservation gates unrelated root dlopen constructors.
 */
extern int slow_init_host_cb(int);

__attribute__((constructor)) static void slow_init_ctor(void)
{
    (void)slow_init_host_cb(9);
}

int slow_init_probe(void)
{
    return 99;
}
