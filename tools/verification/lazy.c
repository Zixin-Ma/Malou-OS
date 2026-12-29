/* Separate one large request from two concurrent sparse mappings. */
#include <errno.h>
#include <stdio.h>
#include <sys/mman.h>

static void *reserve(size_t n) {
    return mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}

int main(void) {
    const size_t size = 135UL << 20;
    const size_t offsets[] = {0, 67UL << 20, size - 1};
    void *big = reserve(size * 2);
    if (big == MAP_FAILED) {
        int code = errno;
        printf("single 270 MiB mmap errno=%d\n", code);
        if (code != ENOMEM) return 5;
    } else {
        puts("single 270 MiB mmap accepted");
        if (munmap(big, size * 2)) return 6;
    }
    for (int round = 0; round < 2; ++round) {
        volatile unsigned char *p[2];
        for (int j = 0; j < 2; ++j) {
            p[j] = reserve(size);
            if (p[j] == MAP_FAILED) return 1;
            for (int i = 0; i < 3; ++i) {
                if (p[j][offsets[i]] != 0) return 2;
                p[j][offsets[i]] = 41 + i + 3*j;
            }
        }
        for (int j = 0; j < 2; ++j) {
            for (int i = 0; i < 3; ++i)
                if (p[j][offsets[i]] != 41 + i + 3*j) return 3;
            if (munmap((void *)p[j], size)) return 4;
        }
    }
    puts("anonymous maps 2 x 135 MiB, 6 offsets, remap zero PASS");
    return 0;
}
