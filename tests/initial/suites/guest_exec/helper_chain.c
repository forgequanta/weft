#include <stdio.h>

extern int chain_marker(void);

int main(void)
{
    printf("CHAIN=%d\n", chain_marker());
    fflush(stdout);
    return 0;
}
