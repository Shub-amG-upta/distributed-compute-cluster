/* Tries to fork 100 children (each sleeps 2 s). Reports how many forks succeeded,
 * which shows RLIMIT_NPROC in action (it counts all processes of the user). */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    int ok = 0, first_err = 0;
    for (int i = 0; i < 100; i++) {
        pid_t p = fork();
        if (p == 0) {
            sleep(2);
            _exit(0);
        }
        if (p < 0) {
            if (!first_err)
                first_err = errno;
            continue;
        }
        ok++;
    }
    printf("forked %d of 100 children", ok);
    if (first_err)
        printf(" (first error: %s)", strerror(first_err));
    printf("\n");
    while (wait(NULL) > 0)
        ;
    return 0;
}
