/* Writes through a NULL pointer: dies with SIGSEGV. */
#include <stdio.h>

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("about to dereference NULL\n");
    volatile int *p = NULL;
    *p = 42;
    return 0;
}
