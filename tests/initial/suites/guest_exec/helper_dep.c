#include <stdio.h>

extern int dep_marker(void);

int main(void)
{
    printf("DEP=%d\n", dep_marker());
    fflush(stdout);
    return 0;
}
