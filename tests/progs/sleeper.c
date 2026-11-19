/* Sleeps (no CPU use): only the worker's wall-clock deadline can stop it, never RLIMIT_CPU. */
#include <stdio.h>
#include <unistd.h>

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("sleeping for 1000 s\n");
    sleep(1000);
    printf("woke up\n");
    return 0;
}
