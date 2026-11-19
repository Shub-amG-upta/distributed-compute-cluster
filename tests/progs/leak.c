/* Every 500 ms allocates 10 MB and touches every page, forever.
 * Resident memory climbs (telemetry test) until RLIMIT_AS / the macOS RSS check kills it. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    size_t total_mb = 0;
    for (;;) {
        char *p = malloc(10 * 1024 * 1024);
        if (!p) {
            printf("malloc failed after %zu MB\n", total_mb);
            return 1;
        }
        memset(p, 1, 10 * 1024 * 1024);   /* touching the pages makes them resident */
        total_mb += 10;
        printf("leaked %zu MB\n", total_mb);
        usleep(500 * 1000);
    }
}
