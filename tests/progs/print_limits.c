/* Prints the resource limits, identity, working directory and checkpoint dir it runs with. */
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <unistd.h>

static void show(const char *name, int res)
{
    struct rlimit rl;
    if (getrlimit(res, &rl) != 0) {
        printf("%s: getrlimit failed\n", name);
        return;
    }
    char soft[32], hard[32];
    if (rl.rlim_cur == RLIM_INFINITY) snprintf(soft, sizeof soft, "unlimited");
    else snprintf(soft, sizeof soft, "%llu", (unsigned long long)rl.rlim_cur);
    if (rl.rlim_max == RLIM_INFINITY) snprintf(hard, sizeof hard, "unlimited");
    else snprintf(hard, sizeof hard, "%llu", (unsigned long long)rl.rlim_max);
    printf("%s soft=%s hard=%s\n", name, soft, hard);
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    show("RLIMIT_CPU", RLIMIT_CPU);
    show("RLIMIT_AS", RLIMIT_AS);
    show("RLIMIT_NPROC", RLIMIT_NPROC);
    char cwd[PATH_MAX];
    printf("cwd=%s\n", getcwd(cwd, sizeof cwd) ? cwd : "?");
    printf("uid=%d gid=%d\n", (int)getuid(), (int)getgid());
    const char *ck = getenv("OSN_CHECKPOINT_DIR");
    printf("OSN_CHECKPOINT_DIR=%s\n", ck ? ck : "(unset)");
    return 0;
}
