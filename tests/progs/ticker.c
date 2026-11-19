/* Prints "tick i" every 500 ms, 20 times (10 s), then exits 0. For streaming logs and drain. */
#include <stdio.h>
#include <unistd.h>

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (int i = 1; i <= 20; i++) {
        printf("tick %d\n", i);
        usleep(500 * 1000);
    }
    printf("ticker done\n");
    return 0;
}
