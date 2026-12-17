/*
 * Bad guest fixture: references a symbol that no guest dependency, wrapped
 * system library, or host symbol provides.
 */
extern int weft_deps_missing_symbol_9f3a(void);

int guest_bad_symbol_call(void)
{
    return weft_deps_missing_symbol_9f3a();
}
