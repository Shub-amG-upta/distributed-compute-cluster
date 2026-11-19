/* A cooperative, checkpointing job (spec §14).
 * Counts 1..60, one per second, printing "count N". After each step it saves N to
 * $OSN_CHECKPOINT_DIR/state by writing state.tmp and rename()-ing it (atomic: a reader
 * never sees a half-written file). On start it resumes from state if present.
 * On SIGTERM it saves and exits 0 (that is what makes migration lossless). */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t g_term = 0;

static void on_term(int sig) { (void)sig; g_term = 1; }

static int save(const char *dir, int n)
{
    if (!dir)
        return 0;
    char tmp[1024], final[1024];
    snprintf(tmp, sizeof tmp, "%s/state.tmp", dir);
    snprintf(final, sizeof final, "%s/state", dir);
    FILE *f = fopen(tmp, "w");
    if (!f)
        return -1;
    fprintf(f, "%d\n", n);
    if (fclose(f) != 0)
        return -1;
    return rename(tmp, final);
}

static int load(const char *dir)
{
    if (!dir)
        return 0;
    char path[1024];
    snprintf(path, sizeof path, "%s/state", dir);
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    int n = 0;
    if (fscanf(f, "%d", &n) != 1)
        n = 0;
    fclose(f);
    return n;
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;     /* the handler only sets a flag: async-signal-safe */
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);

    const char *dir = getenv("OSN_CHECKPOINT_DIR");
    if (dir && !*dir)
        dir = NULL;
    int n = load(dir);
    if (n > 0)
        printf("resumed from %d\n", n);
    else
        printf("starting from 0%s\n", dir ? "" : " (no OSN_CHECKPOINT_DIR)");

    while (n < 60) {
        sleep(1);               /* a SIGTERM interrupts this early */
        if (g_term) {
            save(dir, n);
            printf("got SIGTERM, saved %d\n", n);
            return 0;
        }
        n++;
        printf("count %d\n", n);
        if (save(dir, n) != 0)
            printf("warning: could not save checkpoint\n");
    }
    printf("done at %d\n", n);
    return 0;
}
