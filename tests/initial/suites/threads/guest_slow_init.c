/*
 * Guest fixture whose constructor calls a host callback; used to verify
 * constructor host-callback execution while the context is valid.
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
