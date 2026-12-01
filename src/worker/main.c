/* ./worker — runs jobs for the scheduler (spec §2B, §4C, §5, §9, §13, §14).
 *
 *   ./worker [<scheduler_ip> <scheduler_port>] -cores <num> -ram <MB> [-gpu <num>]
 *            [-discovery-port <port>]
 *
 * Concurrency model (docs/00-base.md §1): ONE thread runs a poll() loop over
 *   - the scheduler connection (frames in, buffered frames out),
 *   - stdin (admin commands: "drain", "status"),
 *   - a self-pipe that signal handlers write one byte into (SIGCHLD/SIGINT/SIGTERM).
 * Two timers (heartbeat every 2 s, tick every 500 ms) decide poll()'s timeout.
 * Nothing in the loop blocks, so a slow scheduler or a chatty job never stalls
 * heartbeats.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/types.h>
#include <sys/sysctl.h>
#endif

#include "cache.h"
#include "drain.h"
#include "jobs.h"
#include "log.h"
#include "monitor.h"
#include "msg.h"
#include "net.h"
#include "util.h"
#include "wconn.h"
#include "wjobs.h"
#include "worker.h"

#define RECONNECT_DELAY_MS 2000

worker_cfg_t g_cfg;

static int  g_sigpipe[2] = { -1, -1 };  /* [0] read end (polled), [1] write end (handlers) */
static bool g_stdin_open = true;
static char g_line[256];                /* partial stdin line */
static size_t g_line_len = 0;
static bool g_line_overflow = false;

static int64_t g_next_hb = 0;
static int64_t g_next_tick = 0;

/* ======================= command line ======================= */

static void usage(const char *prog) __attribute__((noreturn));
static void usage(const char *prog)
{
    fprintf(stderr, "usage: %s [<scheduler_ip> <scheduler_port>] -cores <num> -ram <MB> "
                    "[-gpu <num>] [-discovery-port <port>]\n", prog);
    exit(1);
}

static uint32_t flag_value(int argc, char **argv, int *i)
{
    uint32_t v = 0;
    if (*i + 1 >= argc || parse_u32(argv[*i + 1], &v) < 0) {
        fprintf(stderr, "worker: %s needs a non-negative whole number\n", argv[*i]);
        usage(argv[0]);
    }
    (*i)++;
    return v;
}

static void parse_args(int argc, char **argv)
{
    const char *pos[2];
    int npos = 0;
    bool have_cores = false, have_ram = false;

    memset(&g_cfg, 0, sizeof g_cfg);
    g_cfg.discovery_port = DEFAULT_DISCOVERY_PORT;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-cores") == 0) {
            g_cfg.cores = flag_value(argc, argv, &i);
            have_cores = true;
        } else if (strcmp(a, "-ram") == 0) {
            g_cfg.ram_mb = flag_value(argc, argv, &i);
            have_ram = true;
        } else if (strcmp(a, "-gpu") == 0) {
            g_cfg.gpus = flag_value(argc, argv, &i);
        } else if (strcmp(a, "-discovery-port") == 0) {
            uint32_t p = flag_value(argc, argv, &i);
            if (p == 0 || p > 65535) {
                fprintf(stderr, "worker: -discovery-port must be 1..65535\n");
                usage(argv[0]);
            }
            g_cfg.discovery_port = (uint16_t)p;
        } else if (a[0] == '-') {
            fprintf(stderr, "worker: unknown option %s\n", a);
            usage(argv[0]);
        } else {
            if (npos == 2) {
                fprintf(stderr, "worker: too many arguments\n");
                usage(argv[0]);
            }
            pos[npos++] = a;
        }
    }

    if (!have_cores || !have_ram || g_cfg.cores == 0 || g_cfg.ram_mb == 0) {
        fprintf(stderr, "worker: -cores and -ram are required and must be positive\n");
        usage(argv[0]);
    }
    if (npos == 1) {
        fprintf(stderr, "worker: give both <scheduler_ip> and <scheduler_port>, or neither\n");
        usage(argv[0]);
    }
    if (npos == 2) {
        uint32_t port;
        struct in_addr tmp;
        /* tcp_connect takes a dotted IPv4 address; reject anything else now
         * with a clear message instead of failing later at connect time. */
        if (inet_pton(AF_INET, pos[0], &tmp) != 1) {
            fprintf(stderr, "worker: '%s' is not an IPv4 address\n", pos[0]);
            usage(argv[0]);
        }
        if (parse_u32(pos[1], &port) < 0 || port == 0 || port > 65535) {
            fprintf(stderr, "worker: '%s' is not a valid port\n", pos[1]);
            usage(argv[0]);
        }
        strlcpy_osn(g_cfg.fallback_ip, pos[0], sizeof g_cfg.fallback_ip);
        g_cfg.fallback_port = (uint16_t)port;
    }
}

/* ======================= capacity clamping (spec §2B) ======================= */

/* Physical memory in MB, or 0 if it cannot be determined. */
static unsigned long long physical_ram_mb(void)
{
#ifdef __APPLE__
    /* macOS: the documented way is sysctl hw.memsize (a 64-bit byte count). */
    int mib[2] = { CTL_HW, HW_MEMSIZE };
    uint64_t bytes = 0;
    size_t len = sizeof bytes;
    if (sysctl(mib, 2, &bytes, &len, NULL, 0) < 0)
        return 0;
    return (unsigned long long)(bytes / (1024 * 1024));
#else
    /* Linux: number of physical pages times the page size. */
    long pages = sysconf(_SC_PHYS_PAGES);
    long psize = sysconf(_SC_PAGESIZE);
    if (pages <= 0 || psize <= 0)
        return 0;
    return (unsigned long long)pages * (unsigned long long)psize / (1024ULL * 1024ULL);
#endif
}

/* The worker only ADVERTISES capacity, nothing is reserved. But advertising
 * more than the machine has would let the scheduler overbook it, so clamp. */
static void clamp_capacity(void)
{
    /* CPUs currently online (may be fewer than installed ones). */
    long online = sysconf(_SC_NPROCESSORS_ONLN);
    if (online < 1)
        online = 1;
    g_cfg.online_cpus = online;
    if ((long long)g_cfg.cores > (long long)online) {
        log_line("WARNING: -cores %u exceeds the %ld online CPUs; advertising %ld.",
                 g_cfg.cores, online, online);
        g_cfg.cores = (uint32_t)online;
    }

    unsigned long long phys = physical_ram_mb();
    if (phys > 0 && (unsigned long long)g_cfg.ram_mb > phys) {
        log_line("WARNING: -ram %uMB exceeds physical memory (%lluMB); advertising %lluMB.",
                 g_cfg.ram_mb, phys, phys);
        g_cfg.ram_mb = (uint32_t)phys;
    }
    /* -gpu is never clamped: there is no portable way to count GPUs. */
}

static void setup_identity(void)
{
    g_cfg.as_root = (geteuid() == 0);
    if (!g_cfg.as_root) {
        log_line("WARNING: not running as root; jobs will run WITHOUT privilege dropping "
                 "(no chown, no setuid to nobody).");
        log_line("WARNING: RLIMIT_NPROC is also skipped when not root "
                 "(it would count all of your own processes).");
        return;
    }
    /* Look up "nobody" ONCE, here, before any fork(). getpwnam() may read files
     * and take locks; calling it in a forked child is not safe in general, and
     * doing it once also means every job uses the same ids. */
    errno = 0;
    struct passwd *pw = getpwnam("nobody");
    if (pw == NULL) {
        log_line("Error: user 'nobody' not found; cannot drop privileges for jobs.");
        exit(1);
    }
    g_cfg.nobody_uid = pw->pw_uid;
    g_cfg.nobody_gid = pw->pw_gid;
}

/* ======================= signals ======================= */

/* Runs asynchronously, in the middle of whatever the loop was doing. Only
 * async-signal-safe calls are allowed here (printf, malloc, waitpid-then-log
 * are not), so we just write the signal number into the self-pipe and let the
 * poll() loop do the real work. */
static void on_signal(int signo)
{
    self_pipe_notify(g_sigpipe[1], (uint8_t)signo);
}

static void install_signals(void)
{
    ignore_sigpipe();
    if (self_pipe_init(g_sigpipe) < 0) {
        log_line("Error: self-pipe: %s", strerror(errno));
        exit(1);
    }
    int sigs[3] = { SIGCHLD, SIGINT, SIGTERM };
    for (int i = 0; i < 3; i++) {
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = on_signal;
        sigemptyset(&sa.sa_mask);
        /* SA_RESTART: slow syscalls interrupted by the signal are restarted
         * instead of failing with EINTR. SA_NOCLDSTOP: no SIGCHLD when a child is
         * merely stopped/continued, only when it ends. */
        sa.sa_flags = SA_RESTART | (sigs[i] == SIGCHLD ? SA_NOCLDSTOP : 0);
        if (sigaction(sigs[i], &sa, NULL) < 0) {
            log_line("Error: sigaction: %s", strerror(errno));
            exit(1);
        }
    }
}

static void shutdown_now(void)
{
    /* Decision 16: SIGTERM = stop NOW (not graceful). The jobs die without
     * reports; the scheduler sees the connection close and rescues them. */
    log_line("SIGTERM: killing %d job(s) and exiting", wjob_count_active());
    jobs_kill_all_silently();           /* C4: kill + reap + clean up each job */
    wconn_close();
    exit(0);
}

/* Read every pending byte from the self-pipe and act on each signal. */
static void handle_signals(void)
{
    uint8_t buf[64];
    bool reap = false;
    for (;;) {
        ssize_t n = read(g_sigpipe[0], buf, sizeof buf);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;                      /* EAGAIN: pipe empty (it is non-blocking) */
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] == SIGCHLD)
                reap = true;            /* one reap pass handles any number of children */
            else if (buf[i] == SIGINT)
                drain_request();        /* spec §9: Ctrl+C behaves exactly like "drain" */
            else if (buf[i] == SIGTERM)
                shutdown_now();
        }
    }
    if (reap)
        jobs_reap();
}

/* ======================= connecting ======================= */

/* Sleep for ms while still reacting to signals (a SIGTERM during the wait
 * must still shut us down, a SIGCHLD must still reap). */
static void wait_handling_signals(int ms)
{
    int64_t until = now_ms() + ms;
    for (;;) {
        int64_t left = until - now_ms();
        if (left <= 0)
            return;
        struct pollfd p = { .fd = g_sigpipe[0], .events = POLLIN, .revents = 0 };
        int r = poll(&p, 1, (int)left);
        if (r < 0 && errno != EINTR) {
            log_line("poll: %s", strerror(errno));
            return;
        }
        if (r > 0)
            handle_signals();
    }
}

/* Find the scheduler (discovery, then fallback), connect and register, retrying
 * every 2 s until it works. Signals are still handled between attempts. */
static void connect_until_registered(bool at_startup)
{
    for (;;) {
        if (wconn_find_and_connect(at_startup) == 0 && wconn_register() >= 0)
            break;
        log_line("Retrying in %d s...", RECONNECT_DELAY_MS / 1000);
        wait_handling_signals(RECONNECT_DELAY_MS);
    }
    /* First heartbeat right away, then every HEARTBEAT_MS. */
    g_next_hb = now_ms();
}

static void handle_disconnect(void)
{
    if (drain_active()) {
        /* We were leaving anyway: don't come back under a new id. The scheduler
         * rescues the jobs we could not finish. */
        log_line("Lost connection while draining; killing %d job(s) and exiting", wjob_count_active());
        jobs_kill_all_silently();
        wconn_close();
        exit(1);
    }
    wconn_on_disconnect();              /* log, kill jobs silently, forget our id */
    connect_until_registered(false);    /* rediscover; new registration => new worker id */
}

/* ======================= heartbeat ======================= */

/* 1-minute load average as a percentage of the online CPUs, capped at 100.
 * It is an exponentially-smoothed average of runnable tasks, so it lags: a
 * job that just started shows up gradually over tens of seconds. */
static uint32_t cpu_load_percent(void)
{
    double l;
    if (getloadavg(&l, 1) != 1 || l < 0)
        return 0;
    double pct = l / (double)g_cfg.online_cpus * 100.0;
    if (pct > 100.0)
        pct = 100.0;
    return (uint32_t)(pct + 0.5);
}

static void send_heartbeat(void)
{
    m_heartbeat_t hb;
    memset(&hb, 0, sizeof hb);
    hb.cpu_load = cpu_load_percent();
    hb.njobs = (uint32_t)wjob_count_active();
    /* Spec §4C/§5D: one telemetry entry per RUNNING job, from the latest 500 ms
     * sample (monitor_tick -> telemetry_sample). The scheduler stores it, and
     * `status <id>` shows it. */
    int it = 0;
    wjob_t *w;
    while ((w = wjob_next(&it)) != NULL && hb.ntel < MAX_JOBS_PER_WORKER) {
        if (w->phase != WJ_RUNNING)
            continue;
        hb.tel[hb.ntel].job_id = w->job_id;
        hb.tel[hb.ntel].t = w->tel;
        hb.ntel++;
    }
    wconn_send(MSG_W_HEARTBEAT, &hb);
}

/* ======================= scheduler frames ======================= */

/* Returns 0, or -1 for a protocol error (the caller disconnects). */
static int dispatch(uint16_t type, const uint8_t *p, uint32_t len)
{
    switch (type) {
    case MSG_S_START_JOB: {
        m_start_job_t m;
        if (msg_decode(type, p, len, &m) < 0)
            break;
        jobs_on_start(&m);
        return 0;
    }
    case MSG_S_KILL_JOB: {
        m_kill_job_t m;
        if (msg_decode(type, p, len, &m) < 0)
            break;
        jobs_on_kill(&m);
        return 0;
    }
    case MSG_S_BIN_BEGIN: {
        m_bin_begin_t m;
        if (msg_decode(type, p, len, &m) < 0)
            break;
        cache_on_bin_begin(&m);
        return 0;
    }
    case MSG_S_BIN_CHUNK: {
        m_bin_chunk_t m;
        if (msg_decode(type, p, len, &m) < 0)
            break;
        cache_on_bin_chunk(&m);
        return 0;
    }
    case MSG_S_BIN_END: {
        m_bin_end_t m;
        if (msg_decode(type, p, len, &m) < 0)
            break;
        cache_on_bin_end(&m);
        return 0;
    }
    case MSG_S_CKPT_PUT: {
        m_ckpt_put_t m;
        if (msg_decode(type, p, len, &m) < 0)
            break;
        log_line("received S_CKPT_PUT for Job %u (%u bytes) (handled in C7)", m.job_id, m.len);
        return 0;
    }
    case MSG_S_REGISTER_ACK:
        log_line("Ignoring unexpected S_REGISTER_ACK");
        return 0;
    default:
        log_line("Protocol error: unexpected message type 0x%04x (%s)", (unsigned)type,
                 msg_type_name(type));
        return -1;
    }
    log_line("Protocol error: malformed %s", msg_type_name(type));
    return -1;
}

/* Read what the socket has and handle every complete frame.
 * Returns 0, or -1 if the connection is gone or broken. */
static int read_from_scheduler(void)
{
    conn_t *c = wconn_conn();
    ssize_t n = conn_fill(c);
    if (n == 0 || n == -1)
        return -1;                      /* 0 = scheduler closed, -1 = read error */
    /* n > 0, or -2 = nothing right now (spurious wake-up): either way, parse
     * whatever complete frames are buffered. TCP is a byte stream, so one read
     * may hold half a frame or several. */
    for (;;) {
        uint16_t type;
        const uint8_t *payload;
        uint32_t len;
        int r = conn_frame(c, &type, &payload, &len);
        if (r == 0)
            return 0;                   /* need more bytes */
        if (r < 0) {
            log_line("Protocol error: bad frame header");
            return -1;
        }
        if (dispatch(type, payload, len) < 0)
            return -1;
    }
}

/* ======================= stdin commands ======================= */

static const char *phase_name(wjob_phase_t p)
{
    switch (p) {
    case WJ_PENDING_BIN: return "PENDING_BIN";
    case WJ_RUNNING:     return "RUNNING";
    case WJ_FINISHING:   return "FINISHING";
    default:             return "FREE";
    }
}

static void print_status(void)
{
    int it = 0, n = 0;
    wjob_t *w;
    while ((w = wjob_next(&it)) != NULL) {
        printf("Job %u %s pid %d cmd %s rss %lluKB peak %lluKB cpu %llums\n", w->job_id,
               phase_name(w->phase), (int)w->pid, w->req.cmd, (unsigned long long)w->tel.rss_kb,
               (unsigned long long)w->tel.peak_rss_kb, (unsigned long long)w->tel.cpu_ms);
        n++;
    }
    if (n == 0)
        printf("no active jobs (worker %d, %s%s)\n", (int)wconn_worker_id(),
               wconn_connected() ? "connected" : "not connected", drain_active() ? ", draining" : "");
    fflush(stdout);
}

static void run_command(char *line)
{
    /* trim leading/trailing spaces and the '\r' a terminal may add */
    while (*line == ' ' || *line == '\t')
        line++;
    size_t n = strlen(line);
    while (n > 0 && (line[n - 1] == ' ' || line[n - 1] == '\t' || line[n - 1] == '\r'))
        line[--n] = '\0';
    if (n == 0)
        return;
    if (strcmp(line, "drain") == 0)
        drain_request();
    else if (strcmp(line, "status") == 0)
        print_status();
    else {
        printf("commands: drain, status\n");
        fflush(stdout);
    }
}

static void read_stdin(void)
{
    char buf[512];
    /* stdin stays a BLOCKING fd (making it non-blocking would also affect the
     * shell that shares the terminal). poll() said it is readable, so this one
     * read() returns immediately. */
    ssize_t n = read(STDIN_FILENO, buf, sizeof buf);
    if (n < 0) {
        if (errno == EINTR || errno == EAGAIN)
            return;
        g_stdin_open = false;           /* e.g. EIO: give up on admin commands */
        return;
    }
    if (n == 0) {
        /* EOF (e.g. started with </dev/null): stop polling stdin, keep running. */
        g_stdin_open = false;
        return;
    }
    for (ssize_t i = 0; i < n; i++) {
        if (buf[i] == '\n') {
            g_line[g_line_len] = '\0';
            if (!g_line_overflow)
                run_command(g_line);
            g_line_len = 0;
            g_line_overflow = false;
        } else if (g_line_len + 1 < sizeof g_line) {
            g_line[g_line_len++] = buf[i];
        } else {
            g_line_overflow = true;     /* overlong line: ignore it entirely */
        }
    }
}

/* A background job (./worker ... &) that read()s the terminal gets SIGTTIN and is
 * STOPPED. So only poll a terminal stdin while we are its foreground group. */
static bool stdin_usable(void)
{
    if (!g_stdin_open)
        return false;
    if (!isatty(STDIN_FILENO))
        return true;
    return tcgetpgrp(STDIN_FILENO) == getpgrp();
}

/* ======================= the loop ======================= */

static int min_timeout(int64_t now)
{
    int64_t next = g_next_hb < g_next_tick ? g_next_hb : g_next_tick;
    int64_t dl = monitor_next_deadline();      /* wake exactly at a job's wall-clock deadline */
    if (dl < next)
        next = dl;
    int64_t t = next - now;
    if (t < 0)
        t = 0;                          /* a timer is already due: don't block at all */
    return (int)t;
}

static void run_timers(void)
{
    int64_t now = now_ms();
    if (now >= g_next_hb) {
        send_heartbeat();
        /* Advance from the planned time, not from "now", so heartbeats don't drift;
         * if we fell far behind (laptop lid closed), restart from now. */
        g_next_hb += HEARTBEAT_MS;
        if (g_next_hb <= now)
            g_next_hb = now + HEARTBEAT_MS;
    }
    if (now >= monitor_next_deadline())
        monitor_enforce_deadlines(now); /* precise timeouts, between ticks */
    if (now >= g_next_tick) {
        jobs_reap();                    /* in case SIGCHLD signals were coalesced */
        monitor_tick(now);
        g_next_tick += WORKER_TICK_MS;
        if (g_next_tick <= now)
            g_next_tick = now + WORKER_TICK_MS;
    }
}

static void event_loop(void)
{
    g_next_tick = now_ms() + WORKER_TICK_MS;
    for (;;) {
        run_timers();

        /* Try to write queued frames right away; whatever the kernel buffer can't
         * take now stays queued and we ask poll() for POLLOUT. */
        conn_t *c = wconn_conn();
        if (conn_pending(c) > 0 && conn_flush(c) < 0) {
            handle_disconnect();
            continue;
        }
        drain_check();                  /* draining, no jobs, everything sent => W_BYE, exit 0 */

        struct pollfd fds[3];
        int nfds = 0;
        fds[nfds++] = (struct pollfd){ .fd = g_sigpipe[0], .events = POLLIN, .revents = 0 };
        int conn_ix = nfds;
        fds[nfds++] = (struct pollfd){ .fd = c->fd,
                                       .events = (short)(POLLIN | (conn_pending(c) ? POLLOUT : 0)),
                                       .revents = 0 };
        int stdin_ix = -1;
        if (stdin_usable()) {
            stdin_ix = nfds;
            fds[nfds++] = (struct pollfd){ .fd = STDIN_FILENO, .events = POLLIN, .revents = 0 };
        }

        int r = poll(fds, (nfds_t)nfds, min_timeout(now_ms()));
        if (r < 0) {
            if (errno == EINTR)
                continue;
            log_line("poll: %s", strerror(errno));
            exit(1);
        }
        if (r == 0)
            continue;                   /* timer expired: handled at the top */

        if (fds[0].revents & POLLIN)
            handle_signals();

        short ev = fds[conn_ix].revents;
        if (ev & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) {
            /* POLLHUP/POLLERR: conn_fill reads the EOF or the error and we
             * notice it the same way as a clean close. */
            if (read_from_scheduler() < 0) {
                handle_disconnect();
                continue;
            }
        }
        if ((ev & POLLOUT) && conn_flush(wconn_conn()) < 0) {
            handle_disconnect();
            continue;
        }

        if (stdin_ix >= 0 && (fds[stdin_ix].revents & (POLLIN | POLLHUP | POLLERR)))
            read_stdin();
    }
}

/* If the worker was started with fd 0, 1 or 2 closed (e.g. "./worker ... <&-"),
 * the next open()/pipe() would get that number, and a job's dup2() onto
 * stdin/stdout/stderr would silently replace it (C2's error pipe!). Park
 * /dev/null on any closed standard fd first. */
static void ensure_std_fds(void)
{
    for (int fd = 0; fd <= 2; fd++) {
        if (fcntl(fd, F_GETFD) < 0 && errno == EBADF) {
            int n = open("/dev/null", fd == 0 ? O_RDONLY : O_WRONLY);
            if (n >= 0 && n != fd) {   /* open returns the lowest free fd, normally == fd */
                dup2(n, fd);
                close(n);
            }
        }
    }
}

int main(int argc, char **argv)
{
    ensure_std_fds();
    log_set_component("WORKER");
    log_set_worker_id(-1);              /* "[WORKER]" until the scheduler gives us an id */

    parse_args(argc, argv);
    clamp_capacity();
    setup_identity();
    install_signals();

    /* The cache talks to the scheduler through wconn and wakes waiting jobs. */
    cache_init(wconn_send, jobs_on_binary_stored);
    const char *cd = cache_dir();
    if (cd == NULL)
        log_line("WARNING: cannot use the cache directory: %s", strerror(errno));
    else
        log_line("Cache: %s (limit %llu MB)", cd, (unsigned long long)(cache_limit_bytes() >> 20));

    connect_until_registered(true);
    event_loop();
    return 0;
}
