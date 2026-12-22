extern int dep_marker(void);

int chain_marker(void)
{
    return dep_marker() + 1;
}
