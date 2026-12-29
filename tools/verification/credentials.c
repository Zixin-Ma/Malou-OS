/* RV64-only fixture. Runs as the initial user in a disposable guest. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/fsuid.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "credentials line %d failed (%s), errno %d\n", __LINE__, #expr, errno); \
    exit(1); \
} } while (0)

enum { MAX_GIDS = 65536 };
static gid_t groups[MAX_GIDS];
static const char file[] = "/tmp/group-credentials";

static void check_groups(void)
{
    gid_t got[4];
    CHECK(getgroups(0, NULL) == 4);
    CHECK(getgroups(3, got) == -1 && errno == EINVAL);
    CHECK(getgroups(4, got) == 4 && got[0] == 42 && got[1] == 77 &&
          got[2] == 77 && got[3] == 5011);
}

static void check_caps(int keep)
{
    struct __user_cap_header_struct h = { _LINUX_CAPABILITY_VERSION_3, 0 };
    struct __user_cap_data_struct d[2] = {0};
    CHECK(syscall(SYS_capget, &h, d) == 0);
    CHECK(!d[0].effective && !d[1].effective);
    CHECK(!!(d[0].permitted & (1U << CAP_SETUID)) == keep);
}

static void reap(pid_t child)
{
    int status;
    CHECK(waitpid(child, &status, 0) == child && status == 0);
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "inherited")) {
        check_groups();
        CHECK(prctl(PR_GET_KEEPCAPS, 0, 0, 0, 0) == 0);
        return 0;
    }
    CHECK(geteuid() == 0);
    for (unsigned i = 0; i < MAX_GIDS; ++i) groups[i] = MAX_GIDS - i;
    CHECK(syscall(SYS_setgroups, MAX_GIDS, groups) == 0);
    CHECK(getgroups(0, NULL) == MAX_GIDS && getgroups(MAX_GIDS, groups) == MAX_GIDS);
    for (unsigned i = 0; i < MAX_GIDS; ++i) CHECK(groups[i] == i + 1);
    CHECK(syscall(SYS_setgroups, MAX_GIDS + 1, groups) == -1 && errno == EINVAL);
    CHECK(getgroups(0, NULL) == MAX_GIDS);
    gid_t first[] = { 77, 5011, 42, 77 };
    CHECK(syscall(SYS_setgroups, 4, first) == 0);
    check_groups();
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    gid_t *partial = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE,
                          MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    CHECK(partial != MAP_FAILED && mprotect((char *)partial + page, page, PROT_NONE) == 0);
    CHECK(syscall(SYS_setgroups, page / sizeof(gid_t) + 1, partial) == -1 && errno == EFAULT);
    CHECK(munmap(partial, 2 * page) == 0);
    groups[1024] = (gid_t)-1;
    CHECK(syscall(SYS_setgroups, 1025, groups) == -1 && errno == EINVAL);
    check_groups();
    int fd = open(file, O_CREAT | O_EXCL | O_WRONLY, 0600);
    CHECK(fd >= 0 && close(fd) == 0);
    CHECK(setfsuid(2000) == 0 && setfsuid((uid_t)-1) == 2000);
    CHECK(open(file, O_RDONLY) == -1 && errno == EACCES);
    CHECK(setfsuid(0) == 2000);
    CHECK(chown(file, 1000, 5011) == 0 && chmod(file, 0040) == 0);
    for (int keep = 0; keep < 2; ++keep) {
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            CHECK(prctl(PR_SET_KEEPCAPS, keep, 0, 0, 0) == 0);
            if (!keep) CHECK(syscall(SYS_setgroups, 0, NULL) == 0);
            CHECK(setgid(2000) == 0 && setuid(2000) == 0);
            check_caps(keep);
            CHECK(syscall(SYS_setgroups, 4, first) == -1 && errno == EPERM);
            fd = open(file, O_RDONLY);
            if (keep) CHECK(fd >= 0 && close(fd) == 0);
            else CHECK(fd == -1 && errno == EACCES);
            _exit(0);
        }
        reap(child);
        check_groups();
    }
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(prctl(PR_SET_KEEPCAPS, 1, 0, 0, 0) == 0);
        execl("/credentials", "credentials", "inherited", (char *)0);
        _exit(125);
    }
    reap(child);
    CHECK(unlink(file) == 0);
    puts("Supplementary groups, access checks and capability transitions PASS");
    return 0;
}
