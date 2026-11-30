/* Ignores SIGTERM and sleeps forever: the migrate grace test (C4). The worker sends
 * SIGTERM, waits MIGRATE_GRACE_MS (2 s), then sends SIGKILL, which can't be ignored. */
#include <signal.h>
#include <stdio.h>
#include <unistd.h>

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGTERM, SIG_IGN);
    printf("ignoring SIGTERM\n");
    for (;;)
        pause();
}
