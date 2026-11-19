/* Burns CPU forever: hits both the wall-clock deadline and RLIMIT_CPU. */
#include <stdio.h>

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("spinning forever\n");
    volatile unsigned long x = 0;
    for (;;)
        x++;
    return 0;
}
