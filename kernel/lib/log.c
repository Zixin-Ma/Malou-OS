/*
 * 内核诊断日志的有界缓冲与关机收尾。
 * 所属子系统：lib/console；日志由 UART 独立输出，不属于测试程序 stdout。
 * 调用者必须串行化全局日志缓冲访问；本文件没有内部锁。
 */
#include "kernel.h"
#include "vfs.h"

static char kernel_log[8192];
static size_t log_len;

/**
 * log_copy() - 复制当前诊断日志并可选择清空缓冲区。
 * @dst: 输出；容量至少为 @capacity 字节，可为 NULL 以只查询复制长度。
 * @capacity: 输入只读；最多复制的字节数。
 * @clear: 输入只读；非零时将日志长度清零。
 *
 * Context: 内核上下文；不可休眠；调用者必须串行化日志写入和读取。
 * Return: 实际可复制的字节数，不添加 NUL。
 */
size_t log_copy(char *dst, size_t capacity, int clear) {
    size_t n = log_len < capacity ? log_len : capacity;
    if (dst) kmemcpy(dst, kernel_log, n);
    if (clear) log_len = 0;
    return n;
}

/**
 * log_text() - 向有界诊断缓冲区追加文本。
 * @s: 输入只读；NUL 结尾字符串，不可为 NULL；空间不足时截断。
 *
 * Context: 内核上下文；不可休眠；调用者必须串行化日志写入。
 */
void log_text(const char *s) {
    while (*s && log_len < sizeof(kernel_log) - 1) kernel_log[log_len++] = *s++;
}
/**
 * log_hex() - 追加带 0x 前缀的固定宽度十六进制数。
 * @n: 输入只读；待格式化的 64 位无符号值。
 *
 * Context: 内核上下文；不可休眠；调用者必须串行化日志写入。
 */
void log_hex(uint64_t n) {
    static const char digits[] = "0123456789abcdef";
    log_text("0x");
    for (int i = 60; i >= 0; i -= 4) {
        char c[2] = { digits[(n >> i) & 15], 0 };
        log_text(c);
    }
}
/**
 * log_dec() - 追加无符号十进制数。
 * @n: 输入只读；待格式化的 64 位无符号值。
 *
 * Context: 内核上下文；不可休眠；调用者必须串行化日志写入。
 */
void log_dec(uint64_t n) {
    char b[21];
    unsigned i = sizeof(b);
    b[--i] = 0;
    do { b[--i] = (char)('0' + n % 10); n /= 10; } while (n);
    log_text(&b[i]);
}
/**
 * log_flush() - 将诊断缓冲区排空到 UART 并等待发送完成。
 *
 * Context: 内核上下文；同步轮询不可休眠；调用者必须串行化日志和控制台访问。
 */
void log_flush(void) {
    for (size_t i = 0; i < log_len; i++) console_putc(kernel_log[i]);
    console_drain();
    log_len = 0;
}
/**
 * shutdown() - 同步文件系统、排空诊断输出并请求 SBI 关机。
 * @failed: 输入只读；非零表示失败退出；EXT4 收尾失败也会置为失败。
 *
 * Context: 停机路径；同步设备轮询不可休眠；调用者必须保证不再并发写入文件系统和日志。
 */
void shutdown(int failed) {
    static int shutting_down;
    if (shutting_down) hal_shutdown(1);
    shutting_down = 1;
    if (pagecache_writeback_all()) {
        log_text("Pagecache writeback failed\n");
        failed = 1;
    }
    if (ext4_sync()) {
        log_text("EXT4 cleanup failed\n");
        failed = 1;
    }
    (void)block_flush();
#ifdef M4_GROUP_TEST
    /* 性能记录：块缓存命中/缺失/写回块数（内核日志，不属于评分输出的一部分） */
    uint64_t cache[3];
    ext4_cache_stats(cache);
    log_text("EXT4 cache hits="); log_dec(cache[0]);
    log_text(" misses="); log_dec(cache[1]);
    log_text(" flushes="); log_dec(cache[2]); log_text("\n");
    struct vm_steal_stats st;
    vm_steal_get_stats(&st);
    log_text("VM steal attempt="); log_dec(st.attempt);
    log_text(" success="); log_dec(st.success);
    log_text(" fallback="); log_dec(st.fallback);
    log_text(" shootdown_ipi="); log_dec(st.shootdown_ipi); log_text("\n");
#endif
#if defined(M1_GROUP_TEST) || (!defined(M0_DIAGNOSTIC) && !defined(M0_TEST_TRAP) && \
    !defined(M1_FS_TEST) && !defined(M1_VM_TEST) && !defined(M1_USER_TEST) && \
    !defined(M1_VFS_TEST) && !defined(M1_BASIC_TEST) && !defined(M1_SERIAL_TEST) && \
    !defined(M2_GROUP_TEST) && !defined(M3_GROUP_TEST) && !defined(M4_GROUP_TEST))
    if (failed) log_flush();
    console_drain();
    hal_shutdown(failed);
#elif defined(M3_GROUP_TEST) || defined(M4_GROUP_TEST)
    log_text(failed ? "Group execution failed\n" : "Group execution complete\n");
#elif defined(M1_BASIC_TEST) || defined(M1_SERIAL_TEST) || defined(M1_USER_TEST) || defined(M1_VFS_TEST) || defined(M2_GROUP_TEST)
    log_text(failed ? "M1 execution failed\n" : "M1 execution complete\n");
#else
    log_text(failed ? "M0 FAIL\n" : "M0 diagnostic complete; no tests executed\n");
#endif
    log_flush();
    console_drain();
    hal_shutdown(failed);
}
