/* Live telemetry (spec §5D). */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __APPLE__
#include <libproc.h>
#include <mach/mach_time.h>
#include <sys/proc_info.h>
#endif

#include "telemetry.h"

#ifndef __APPLE__
/* Read a small /proc file into buf (NUL-terminated). Returns bytes or -1. */
static ssize_t read_small(const char *path, char *buf, size_t n)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t got = 0, r;
    while ((size_t)got < n - 1 && (r = read(fd, buf + got, n - 1 - (size_t)got)) != 0) {
        if (r < 0) {
            if (errno == EINTR)
                continue;
            close(fd);
            return -1;
        }
        got += r;
    }
    close(fd);
    buf[got] = '\0';
    return got;
}

int telemetry_read(pid_t pid, telemetry_t *t)
{
    char path[64], buf[4096];
    memset(t, 0, sizeof *t);

    /* /proc/<pid>/stat: "pid (comm) state ppid pgrp session tty tpgid flags
     *                     minflt cminflt majflt cmajflt utime stime ..."
     * Field 2, (comm), is the program name in parentheses, and it may itself
     * contain spaces and ')' (a program can call itself "a) b"). So never
     * split from the left: find the LAST ')' and parse what follows it. */
    snprintf(path, sizeof path, "/proc/%d/stat", (int)pid);
    if (read_small(path, buf, sizeof buf) <= 0)
        return -1;
    char *p = strrchr(buf, ')');
    if (p == NULL)
        return -1;
    char state;
    unsigned long minflt, majflt, utime, stime;
    /*               3    4    5    6    7    8    9    10   11    12   13    14   15 */
    if (sscanf(p + 1, " %c %*d %*d %*d %*d %*d %*u %lu %*u %lu %*u %lu %lu",
               &state, &minflt, &majflt, &utime, &stime) != 5)
        return -1;
    if (state == 'Z' || state == 'X')
        return -1;                      /* dead, waiting to be reaped: keep the last sample */
    /* utime/stime are in clock ticks: sysconf(_SC_CLK_TCK) per second (usually 100). */
    long hz = sysconf(_SC_CLK_TCK);
    if (hz <= 0)
        hz = 100;
    t->minflt = minflt;                 /* page was in RAM, just needed mapping */
    t->majflt = majflt;                 /* page had to be read from disk */
    t->cpu_ms = (uint64_t)(utime + stime) * 1000 / (uint64_t)hz;

    /* /proc/<pid>/statm: "size resident shared text lib data dt", in PAGES. */
    snprintf(path, sizeof path, "/proc/%d/statm", (int)pid);
    if (read_small(path, buf, sizeof buf) > 0) {
        unsigned long size, resident;
        if (sscanf(buf, "%lu %lu", &size, &resident) == 2)
            t->rss_kb = (uint64_t)resident * (uint64_t)sysconf(_SC_PAGESIZE) / 1024;
    }

    /* /proc/<pid>/status "VmHWM:" = the kernel's own peak RSS ("high water mark")
     * in kB, so a spike between two of our samples is not missed. */
    snprintf(path, sizeof path, "/proc/%d/status", (int)pid);
    if (read_small(path, buf, sizeof buf) > 0) {
        char *h = strstr(buf, "\nVmHWM:");
        if (h != NULL)
            t->peak_rss_kb = strtoull(h + 7, NULL, 10);
    }
    return 0;
}

#else /* __APPLE__ */

int telemetry_read(pid_t pid, telemetry_t *t)
{
    memset(t, 0, sizeof *t);
    struct proc_taskinfo ti;
    if (proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &ti, sizeof ti) != (int)sizeof ti)
        return -1;
    t->rss_kb = ti.pti_resident_size / 1024;              /* bytes -> KB */
    /* pti_faults counts all faults; pti_pageins the ones that read from disk. */
    t->majflt = (uint64_t)ti.pti_pageins;
    t->minflt = ti.pti_faults > ti.pti_pageins ? (uint64_t)(ti.pti_faults - ti.pti_pageins) : 0;
    /* pti_total_user/system are in MACH ABSOLUTE TIME units, not nanoseconds.
     * On Intel Macs one unit happens to be 1 ns; on Apple Silicon it is
     * 125/3 ns (a 24 MHz timer), so using them as ns is ~40x too small.
     * mach_timebase_info gives the ratio: ns = units * numer / denom. */
    static mach_timebase_info_data_t tb;
    if (tb.denom == 0)
        mach_timebase_info(&tb);
    uint64_t units = ti.pti_total_user + ti.pti_total_system;
    uint64_t ns = units / tb.denom * tb.numer + units % tb.denom * tb.numer / tb.denom;
    t->cpu_ms = ns / 1000000;
    t->peak_rss_kb = 0;                 /* macOS keeps no per-process peak here: running max below */
    return 0;
}

#endif

void telemetry_sample(wjob_t *w)
{
    if (w->pid <= 0)
        return;
    telemetry_t t;
    if (telemetry_read(w->pid, &t) < 0)
        return;                         /* exited between ticks: keep the last numbers */
    uint64_t peak = w->tel.peak_rss_kb;
    if (t.peak_rss_kb > peak)
        peak = t.peak_rss_kb;
    if (t.rss_kb > peak)
        peak = t.rss_kb;
    w->tel = t;
    w->tel.peak_rss_kb = peak;
}
