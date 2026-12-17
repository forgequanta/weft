/*
 * Basic x86_64 guest fixture for Weft initial suites.
 *
 * Exported ABI (NBL-style signatures):
 *   const char *hello(void)          pFv
 *   int add(int a, int b)            iFii
 *   char *dup_str(const char *s)     pFp
 *   void free_str(char *p)           vFp
 *   void set_errno(int e)            vFi
 *   int get_errno(void)              iFv
 *   int fopen_errno(const char *p)   iFp
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *hello(void)
{
    return "hello from x86_64";
}

int add(int a, int b)
{
    return a + b;
}

char *dup_str(const char *s)
{
    size_t len;
    char *copy;

    if (s == NULL) {
        return NULL;
    }
    len = strlen(s);
    copy = (char *)malloc(len + 1);
    if (copy == NULL) {
        return NULL;
    }
    memcpy(copy, s, len + 1);
    return copy;
}

void free_str(char *p)
{
    free(p);
}

void set_errno(int e)
{
    errno = e;
}

int get_errno(void)
{
    return errno;
}

/* Attempt to open a (normally missing) path and return the libc errno. */
int fopen_errno(const char *path)
{
    FILE *f;

    if (path == NULL) {
        return EINVAL;
    }
    errno = 0;
    f = fopen(path, "rb");
    if (f != NULL) {
        fclose(f);
        return 0;
    }
    return errno;
}
