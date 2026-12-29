#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile uint64_t global_value = 0x12345678;
static struct timeval child_time;

int main(void) {
    uint64_t *mapped = mmap(0, 4096, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapped == MAP_FAILED) return 1;
    *mapped = 0xabcdef;
    pid_t child = fork();
    if (child < 0) return 2;
    if (child == 0) {
        global_value = 0xfeedbeef;
        *mapped = 0xdeadbeef;
        if (gettimeofday(&child_time, 0)) _exit(3);
        _exit(global_value == 0xfeedbeef && *mapped == 0xdeadbeef &&
              child_time.tv_sec > 0 ? 0 : 4);
    }
    int status = -1;
    if (waitpid(child, &status, 0) != child) return 5;
    if (status || global_value != 0x12345678 || *mapped != 0xabcdef ||
        child_time.tv_sec != 0) {
        printf("COW FAIL status=%d global=%lx mapped=%lx copyout=%ld\n",
               status, (unsigned long)global_value, (unsigned long)*mapped,
               (long)child_time.tv_sec);
        return 6;
    }
    puts("COW global, anonymous mmap, and kernel copyout PASS");
    return 0;
}
