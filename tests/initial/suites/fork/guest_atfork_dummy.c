/* Tiny guest library used by the fork suite to obtain a foreign library
 * owner handle for atfork-entry removal stress. */
__attribute__((visibility("default")))
int dummy_atfork_marker(void)
{
    return 42;
}
