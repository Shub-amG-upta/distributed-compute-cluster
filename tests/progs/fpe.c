/* Integer division by zero: dies with SIGFPE on x86 (on ARM/Apple Silicon integer division
 * by zero does NOT trap, so we raise SIGFPE ourselves to get the same diagnosis everywhere). */
#include <signal.h>
#include <stdio.h>

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("about to divide by zero\n");
    volatile int zero = 0;
    volatile int r = 1 / zero;
    printf("no trap on this CPU (result %d); raising SIGFPE\n", r);
    raise(SIGFPE);
    return 0;
}
