/* Exits with code 3: a non-zero exit without a signal. */
#include <stdio.h>

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("exiting with code 3\n");
    return 3;
}
