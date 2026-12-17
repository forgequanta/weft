/* Undefined symbol used for RTLD_NOW failure and RTLD_LAZY late-binding. */
extern int weft_missing_symbol(int x);

int call_missing(int x)
{
    return weft_missing_symbol(x);
}
