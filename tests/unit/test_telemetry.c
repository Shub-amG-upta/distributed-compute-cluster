/* Unit tests for live telemetry (src/worker/telemetry.c) on real child processes. */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif

#include "check.h"
#include "telemetry.h"

/* Child: touch `mb` MB (so it becomes resident), then optionally spin, then sleep. */
static pid_t child(int mb, int spin_ms, const char *name)
{
    int ready[2];
    if (pipe(ready) < 0)
        return -1;
    pid_t p = fork();
    if (p == 0) {
        close(ready[0]);
#ifdef __linux__
        if (name)
            prctl(PR_SET_NAME, name);   /* what /proc/<pid>/stat shows as (comm) */
#else
        (void)name;
#endif
        if (mb > 0) {
            /* volatile: otherwise the compiler sees the memory is never read and
             * removes the malloc + writes entirely (then nothing becomes resident) */
            volatile char *m = malloc((size_t)mb * 1024 * 1024);
            if (m)
                for (size_t i = 0; i < (size_t)mb * 1024 * 1024; i += 4096)
                    m[i] = 1;
        }
        struct timespec a, b;
        clock_gettime(CLOCK_MONOTONIC, &a);
        do
            clock_gettime(CLOCK_MONOTONIC, &b);
        while ((b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000 < spin_ms);
        char c = 'x';
        if (write(ready[1], &c, 1) != 1)
            _exit(1);
        for (;;)
            pause();
    }
    close(ready[1]);
    char c;
    if (read(ready[0], &c, 1) != 1)
        p = -1;
    close(ready[0]);
    return p;
}

static void reap(pid_t p)
{
    kill(p, SIGKILL);
    waitpid(p, NULL, 0);
}

int main(void)
{
    telemetry_t t;

    /* 60 MB touched => resident; RSS and peak reflect it */
    pid_t p = child(60, 0, NULL);
    CHECK(p > 0);
    CHECK_EQ_INT(telemetry_read(p, &t), 0);
    printf("60 MB child: rss %llu KB, minflt %llu, majflt %llu, cpu %llu ms, peak %llu KB\n",
           (unsigned long long)t.rss_kb, (unsigned long long)t.minflt, (unsigned long long)t.majflt,
           (unsigned long long)t.cpu_ms, (unsigned long long)t.peak_rss_kb);
    CHECK(t.rss_kb >= 60 * 1024);
    CHECK(t.rss_kb < 200 * 1024);
    CHECK(t.minflt >= 60 * 1024 / 16);  /* touching new pages = minor faults (>= 1 per 4-16 KB page) */
#ifdef __linux__
    CHECK(t.peak_rss_kb >= t.rss_kb);   /* VmHWM */
#endif
    reap(p);

    /* 400 ms of busy CPU => cpu_ms roughly 400 (clock ticks are 10 ms on Linux) */
    p = child(0, 400, NULL);
    CHECK(p > 0);
    CHECK_EQ_INT(telemetry_read(p, &t), 0);
    printf("busy child: cpu %llu ms\n", (unsigned long long)t.cpu_ms);
    CHECK(t.cpu_ms >= 300 && t.cpu_ms <= 1500);
    reap(p);

#ifdef __linux__
    /* A process name with spaces and ')' must not break the /proc/<pid>/stat parse. */
    p = child(20, 0, "x) y (z");
    CHECK(p > 0);
    CHECK_EQ_INT(telemetry_read(p, &t), 0);
    CHECK(t.rss_kb >= 20 * 1024);
    CHECK(t.minflt > 0);
    reap(p);
#endif

    /* A zombie (dead, not yet reaped) and a pid that doesn't exist both fail,
     * so the caller keeps its last sample. */
    p = fork();
    if (p == 0)
        _exit(0);
    usleep(100000);                     /* now a zombie */
    CHECK_EQ_INT(telemetry_read(p, &t), -1);
    waitpid(p, NULL, 0);
    CHECK_EQ_INT(telemetry_read(p, &t), -1);

    /* telemetry_sample keeps a running peak and keeps old numbers when the read fails */
    wjob_t w;
    memset(&w, 0, sizeof w);
    p = child(40, 0, NULL);
    w.pid = p;
    telemetry_sample(&w);
    uint64_t peak = w.tel.peak_rss_kb;
    CHECK(peak >= 40 * 1024);
    reap(p);
    telemetry_sample(&w);               /* process gone: nothing changes */
    CHECK(w.tel.peak_rss_kb == peak);
    CHECK(w.tel.rss_kb >= 40 * 1024);

    return CHECK_SUMMARY();
}
