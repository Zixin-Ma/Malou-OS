/* RV64 regression for partial-VMA advice. Run on a private fixture image. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "mm-policy line %d failed (%s), errno %d\n", __LINE__, #expr, errno); \
    exit(1); \
} } while (0)

static int flag_at(void *addr, const char *flag)
{
    FILE *fp = fopen("/proc/self/smaps", "r");
    CHECK(fp != NULL);
    char line[512];
    unsigned long from, to;
    int here = 0, ret = -1;
    while (fgets(line, sizeof line, fp)) {
        if (sscanf(line, "%lx-%lx", &from, &to) == 2)
            here = from <= (unsigned long)addr && (unsigned long)addr < to;
        if (here && !strncmp(line, "VmFlags:", 8)) {
            ret = strstr(line, flag) != NULL;
            break;
        }
    }
    fclose(fp);
    return ret;
}

static void verify_fork(char *p, size_t page, int masked)
{
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        unsigned char vec;
        if (p[0] != 'a' || p[page * 3] != 'd') _exit(10);
        if (p[page] != (masked ? 0 : 'b')) _exit(11);
        if (masked) {
            errno = 0;
            if (mincore(p + 2 * page, page, &vec) != -1 || errno != ENOMEM) _exit(12);
        } else if (p[2 * page] != 'c') _exit(13);
        p[page] = 'x';
        _exit(0);
    }
    int st;
    CHECK(waitpid(child, &st, 0) == child);
    if (st) fprintf(stderr, "fork verification status %d\n", st);
    CHECK(st == 0 && p[page] == 'b' && p[2 * page] == 'c');
}

static void verify_remap(size_t page)
{
    const size_t n = 32 * 1024 * 1024;
    int rw = PROT_READ | PROT_WRITE;
    char *s = mmap(NULL, n, rw, MAP_ANONYMOUS | MAP_SHARED, -1, 0);
    char *p = mmap(NULL, 2 * page, rw, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    char *dst = mmap(NULL, 2 * page, PROT_NONE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    CHECK(s != MAP_FAILED && p != MAP_FAILED && dst != MAP_FAILED);
    p[0] = 'p';
    p[page] = 'q';
    CHECK(mprotect(p + page, page, PROT_NONE) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        /* Neither address in s was resident at fork time. */
        s[0] = 'a';
        s[n-page] = 'b';
        if (mremap(p, page, page, MREMAP_MAYMOVE | MREMAP_FIXED, dst) != dst) _exit(20);
        if (dst[0] != 'p') _exit(21);
        dst[0] = 'c';
        if (mprotect(p + page, page, rw) || p[page] != 'q') _exit(22);
        p[page] = 'r';
        _exit(0);
    }
    int st;
    CHECK(waitpid(child, &st, 0) == child && !st);
    CHECK(mprotect(p + page, page, rw) == 0);
    CHECK(p[0] == 'p' && p[page] == 'q');
    CHECK(s[0] == 'a' && s[n-page] == 'b');
    char *alias = mremap(s + n-page, 0, page, MREMAP_MAYMOVE);
    CHECK(alias != MAP_FAILED && alias[0] == 'b');
    alias[0] = 'd';
    CHECK(madvise(s + n-page, page, MADV_DONTNEED) == 0 && s[n-page] == 'd');
    CHECK(mremap(p, 0, page, MREMAP_MAYMOVE) == MAP_FAILED && errno == EINVAL);
    CHECK(munmap(s, n) == 0 && alias[0] == 'd');
    CHECK(munmap(alias, page) == 0 && munmap(p, 2 * page) == 0);
    CHECK(munmap(dst, 2 * page) == 0);
    puts("Shared first fault, remap alias and private COW PASS");
}

/* Isolated fork regression. Both processes write after the clone. */
static void verify_cow_batch(size_t page)
{
    const size_t n = 4096;
    unsigned char *buf = mmap(NULL, n * page, PROT_READ | PROT_WRITE,
                              MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    CHECK(buf != MAP_FAILED);
    struct timespec begin, end;
    for (unsigned round = 1; round <= 5; round++) {
        for (size_t i = 0; i < n; i++) buf[i*page] = (unsigned char)(round + i);
        int gate[2];
        CHECK(pipe(gate) == 0);
        CHECK(clock_gettime(CLOCK_MONOTONIC, &begin) == 0);
        pid_t pid = fork();
        CHECK(pid >= 0);
        if (!pid) {
            unsigned char c;
            if (read(gate[0], &c, 1) != 1 || c != round) _exit(24);
            for (size_t i = 0; i < n; i++) {
                if (buf[i*page] != (unsigned char)(round + i)) _exit(25);
                buf[i*page] ^= 0x55;
            }
            _exit(0);
        }
        CHECK(clock_gettime(CLOCK_MONOTONIC, &end) == 0);
        CHECK(mprotect(buf, n * page, PROT_READ) == 0);
        CHECK(mprotect(buf, n * page, PROT_READ | PROT_WRITE) == 0);
        for (size_t i = 0; i < n; i += 31) buf[i*page] ^= 0xaa;
        unsigned char signal_byte = (unsigned char)round;
        CHECK(write(gate[1], &signal_byte, 1) == 1);
        int status;
        CHECK(waitpid(pid, &status, 0) == pid && status == 0);
        CHECK(close(gate[0]) == 0 && close(gate[1]) == 0);
        for (size_t i = 0; i < n; i++)
            CHECK(buf[i*page] == ((unsigned char)(round + i) ^ (i % 31 == 0 ? 0xaa : 0)));
        printf("fork pages=%zu round=%u parent_ns=%lld\n", n, round,
               (long long)(end.tv_sec - begin.tv_sec) * 1000000000LL +
               (end.tv_nsec - begin.tv_nsec));
    }
    CHECK(munmap(buf, n * page) == 0);
    puts("COW parent and child isolation PASS");
}

static void verify_links(void)
{
    const char *slow = "long-symbolic-link-on-the-private-extended-filesystem-crosses-sixty-bytes";
    const char *paths[] = { "/short-link", "/long-link", "/dangling-link", "/tmp/held-link" };
    const char *names[] = { "policy", slow, "absent", "held-target" };
    CHECK(symlink("held-target", paths[3]) == 0);
    for (unsigned i = 0; i < 4; i++) {
        char buf[128] = {0};
        struct stat st;
        size_t n = strlen(names[i]);
        CHECK(lstat(paths[i], &st) == 0 && S_ISLNK(st.st_mode));
        CHECK(readlink(paths[i], buf, 3) == 3 && !memcmp(buf, names[i], 3));
        CHECK(open(paths[i], O_RDONLY | O_NOFOLLOW) == -1 && errno == ELOOP);
        int fd = open(paths[i], O_PATH | O_NOFOLLOW);
        CHECK(fd >= 0 && fstat(fd, &st) == 0 && S_ISLNK(st.st_mode));
        if (i >= 2) CHECK(unlink(paths[i]) == 0);
        memset(buf, '#', sizeof(buf));
        CHECK(readlinkat(fd, "", buf, sizeof(buf)) == (ssize_t)n);
        CHECK(!memcmp(buf, names[i], n) && buf[n] == '#');
        CHECK(close(fd) == 0);
        CHECK(readlinkat(fd, "", buf, sizeof(buf)) == -1 && errno == EBADF);
        if (i < 2) CHECK(stat(paths[i], &st) == 0 && S_ISREG(st.st_mode));
    }
    puts("EXT4 and unlinked tmpfs symlink descriptors PASS");
}

int main(void)
{
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    verify_links();
    verify_remap(page);
    verify_cow_batch(page);
    int rw = PROT_READ | PROT_WRITE;
    char *p = mmap(NULL, 4 * page, rw, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(p != MAP_FAILED);
    for (unsigned i = 0; i < 4; ++i) p[i * page] = 'a' + i;
    CHECK(madvise(p + page, page, MADV_WIPEONFORK) == 0);
    CHECK(madvise(p + 2 * page, page, MADV_DONTFORK) == 0);
    verify_fork(p, page, 1);
    CHECK(madvise(p + page, page, MADV_KEEPONFORK) == 0);
    CHECK(madvise(p + 2 * page, page, MADV_DOFORK) == 0);
    verify_fork(p, page, 0);
    CHECK(madvise(p, page, MADV_DONTDUMP) == 0);
    CHECK(flag_at(p, " dd") == 1 && flag_at(p + page, " dd") == 0);
    CHECK(madvise(p, page, MADV_DODUMP) == 0 && flag_at(p, " dd") == 0);
    CHECK(mlock(p + 17, page) == 0 && mlock(p, page) == 0);
    CHECK(flag_at(p + page, " lo") == 1);
    CHECK(madvise(p, page, MADV_DONTNEED) == -1 && errno == EINVAL);
    CHECK(munlock(p, page) == 0 && flag_at(p, " lo") == 0);
    CHECK(madvise(p, page, MADV_DONTNEED) == 0 && p[0] == 0);
    CHECK(madvise(p + page, page, MADV_FREE) == -1 && errno == EINVAL);
    CHECK(munlockall() == 0 && flag_at(p + page, " lo") == 0);
    CHECK(madvise(p, 4 * page, MADV_COLD) == 0);
    CHECK(madvise(p, 4 * page, MADV_PAGEOUT) == 0);
    CHECK(p[page] == 'b' && p[2 * page] == 'c' && p[3 * page] == 'd');
    CHECK(mmap(p, page, rw, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
               -1, 0) == MAP_FAILED && errno == EEXIST);
    CHECK(munmap(p, 4 * page) == 0);

    int fd = open("/tmp/policy", O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0 && ftruncate(fd, page) == 0);
    char *s = mmap(NULL, page, rw, MAP_SHARED, fd, 0);
    char *q = mmap(NULL, page, rw, MAP_PRIVATE, fd, 0);
    CHECK(s != MAP_FAILED && q != MAP_FAILED);
    s[0] = 's';
    q[0] = 'q';
    CHECK(madvise(q, page, MADV_PAGEOUT) == 0 && q[0] == 'q' && s[0] == 's');
    CHECK(madvise(q, page, MADV_DONTNEED) == 0 && q[0] == 's');
    CHECK(madvise(s, page, MADV_DONTNEED) == 0 && s[0] == 's');
    CHECK(madvise(s, page, MADV_FREE) == -1 && errno == EINVAL);
    CHECK(madvise(q, page, MADV_WIPEONFORK) == -1 && errno == EINVAL);
    CHECK(munmap(q, page) == 0 && munmap(s, page) == 0 && close(fd) == 0);
    CHECK(unlink("/tmp/policy") == 0);
    puts("VMA advice, fork inheritance, locking and data preservation PASS");
    return 0;
}
