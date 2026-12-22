#include <stdio.h>

extern int dep_marker(void);

int main(void)
{
    printf("BAD=%d\n", dep_marker());
    fflush(stdout);
    return 0;
}
