/* Prints one line and exits 0. Built twice: hello and hello2 (-DVARIANT=2),
 * so the two binaries differ by a few bytes and have different SHA-256 hashes. */
#include <stdio.h>
#include <unistd.h>

#ifndef VARIANT
#define VARIANT 1
#endif

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("Hello from job (pid %d, variant %d)\n", (int)getpid(), VARIANT);
    return 0;
}
