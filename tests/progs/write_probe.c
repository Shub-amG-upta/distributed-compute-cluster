/* Prints uid/gid, then tries to create files in places a job must NOT be able to write.
 * Under the sandbox (running as nobody) every attempt should print "Permission denied". */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void probe(const char *path)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd >= 0) {
        close(fd);
        unlink(path);   /* don't leave litter if the sandbox is broken */
        printf("%s: OK (created!)\n", path);
    } else {
        printf("%s: %s\n", path, strerror(errno));
    }
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("uid=%d euid=%d gid=%d egid=%d\n", (int)getuid(), (int)geteuid(), (int)getgid(), (int)getegid());
    probe("/etc/osn_probe");
    probe("/root/osn_probe");
    const char *dir = getenv("OSN_PROBE_DIR");
    if (dir && *dir) {
        char path[1024];
        snprintf(path, sizeof path, "%s/osn_probe", dir);
        probe(path);
    }
    probe("./osn_probe_in_job_dir");   /* this one SHOULD succeed: the job owns its directory */
    return 0;
}
