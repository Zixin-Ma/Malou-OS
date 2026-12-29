/*
 * 内核自有的字节与 NUL 结尾字符串操作。
 * 所属子系统：lib；供各模块在无 libc 环境下使用。
 * 函数不持有全局状态或锁；调用者必须保证传入缓冲区的有效性。
 */
#include "kernel.h"

/* 只对自然对齐、完整的字使用宽访存。允许任意对象表示，尾部不越界。 */
typedef uint64_t alias_word __attribute__((__may_alias__));

/**
 * kmemcpy() - 复制指定数量的字节。
 * @dst: 输出；至少容纳 @n 字节，不得与 @src 重叠。
 * @src: 输入只读；至少包含 @n 字节。
 * @n: 输入只读；复制长度，单位为字节。
 *
 * Context: 任意内核上下文；不可休眠；不获取锁。
 * Return: @dst。
 */
void *kmemcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = dst;
    const uint8_t *s = src;
    if (n >= 8 && !(((uintptr_t)d ^ (uintptr_t)s) & 7U)) {
        while ((uintptr_t)d & 7U) { *d++ = *s++; n--; }
        while (n >= 64) {
            alias_word *out = (alias_word *)d;
            const alias_word *in = (const alias_word *)s;
            out[0] = in[0]; out[1] = in[1];
            out[2] = in[2]; out[3] = in[3];
            out[4] = in[4]; out[5] = in[5];
            out[6] = in[6]; out[7] = in[7];
            d += 64; s += 64; n -= 64;
        }
        while (n >= 8) {
            *(alias_word *)d = *(const alias_word *)s;
            d += 8; s += 8; n -= 8;
        }
    }
    for (size_t i = 0; i < n; i++) d[i] = s[i];
    return dst;
}
/**
 * kmemcmp() - 按无符号字节顺序比较两个缓冲区。
 * @a: 输入只读；至少包含 @n 字节。
 * @b: 输入只读；至少包含 @n 字节。
 * @n: 输入只读；比较长度，单位为字节。
 *
 * Context: 任意内核上下文；不可休眠；不获取锁。
 * Return: 首个不同字节的差值；内容相等返回 0。
 */
int kmemcmp(const void *a, const void *b, size_t n) {
    const uint8_t *x = a, *y = b;
    for (size_t i = 0; i < n; i++) if (x[i] != y[i]) return x[i] - y[i];
    return 0;
}
/**
 * kmemset() - 以给定字节值填充缓冲区。
 * @dst: 输出；至少容纳 @n 字节。
 * @value: 输入只读；截为低 8 位的填充值。
 * @n: 输入只读；填充长度，单位为字节。
 *
 * Context: 任意内核上下文；不可休眠；不获取锁。
 * Return: @dst。
 */
void *kmemset(void *dst, int value, size_t n) {
    uint8_t *d = dst;
    if (n >= 8) {
        while ((uintptr_t)d & 7U) { *d++ = (uint8_t)value; n--; }
        uint64_t pattern = (uint64_t)(uint8_t)value * 0x0101010101010101ULL;
        while (n >= 64) {
            alias_word *out = (alias_word *)d;
            out[0] = pattern; out[1] = pattern;
            out[2] = pattern; out[3] = pattern;
            out[4] = pattern; out[5] = pattern;
            out[6] = pattern; out[7] = pattern;
            d += 64; n -= 64;
        }
        while (n >= 8) {
            *(alias_word *)d = pattern;
            d += 8; n -= 8;
        }
    }
    for (size_t i = 0; i < n; i++) d[i] = (uint8_t)value;
    return dst;
}
/**
 * kstrcmp() - 比较两个 NUL 结尾字符串。
 * @a: 输入只读；有效的 NUL 结尾字符串，不可为 NULL。
 * @b: 输入只读；有效的 NUL 结尾字符串，不可为 NULL。
 *
 * Context: 任意内核上下文；不可休眠；不获取锁。
 * Return: 首个不同无符号字节的差值；相等返回 0。
 */
int kstrcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (uint8_t)*a - (uint8_t)*b;
}
/**
 * kstrlen() - 计算 NUL 结尾字符串的长度。
 * @s: 输入只读；有效的 NUL 结尾字符串，不可为 NULL。
 *
 * Context: 任意内核上下文；不可休眠；不获取锁。
 * Return: NUL 前的字节数。
 */
size_t kstrlen(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}
/**
 * kendswith() - 判断名称是否以指定后缀结尾。
 * @name: 输入只读；NUL 结尾的完整名称，不可为 NULL。
 * @suffix: 输入只读；NUL 结尾的后缀，可为空字符串，不可为 NULL。
 *
 * Context: 任意内核上下文；不可休眠；不获取锁。
 * Return: 匹配返回 1，否则返回 0。
 */
int kendswith(const char *name, const char *suffix) {
    size_t n = kstrlen(name), s = kstrlen(suffix);
    return n >= s && kstrcmp(name + n - s, suffix) == 0;
}

/**
 * __clzdi2() - 为无运行时构建提供 64 位前导零计数。
 * @x: 输入只读；待扫描的 64 位字；零值被定义为返回 64。
 * Context: 编译器生成的整数辅助调用；不休眠，不获取锁。
 * Return: 前导零位数，范围 0..64。
 */
int __clzdi2(uint64_t x) {
    if (!x) return 64;
    int n = 0;
    if (!(x & 0xffffffff00000000ULL)) { n += 32; x <<= 32; }
    if (!(x & 0xffff000000000000ULL)) { n += 16; x <<= 16; }
    if (!(x & 0xff00000000000000ULL)) { n += 8; x <<= 8; }
    if (!(x & 0xf000000000000000ULL)) { n += 4; x <<= 4; }
    if (!(x & 0xc000000000000000ULL)) { n += 2; x <<= 2; }
    if (!(x & 0x8000000000000000ULL)) { n += 1; }
    return n;
}

/**
 * __ctzdi2() - 为无运行时构建提供 64 位尾随零计数。
 * @x: 输入只读；待扫描的 64 位字；零值被定义为返回 64。
 * Context: 编译器生成的整数辅助调用；不休眠，不获取锁。
 * Return: 尾随零位数，范围 0..64。
 */
int __ctzdi2(uint64_t x) {
    if (!x) return 64;
    int n = 0;
    if (!(x & 0x00000000ffffffffULL)) { n += 32; x >>= 32; }
    if (!(x & 0x000000000000ffffULL)) { n += 16; x >>= 16; }
    if (!(x & 0x00000000000000ffULL)) { n += 8; x >>= 8; }
    if (!(x & 0x000000000000000fULL)) { n += 4; x >>= 4; }
    if (!(x & 0x0000000000000003ULL)) { n += 2; x >>= 2; }
    if (!(x & 0x0000000000000001ULL)) { n += 1; }
    return n;
}

/* GCC 可能将聚合对象的复制和初始化转换为对这些符号的调用（RV64/LA64 通用）。 */
extern __typeof__(kmemcpy) memcpy __attribute__((alias("kmemcpy")));
extern __typeof__(kmemset) memset __attribute__((alias("kmemset")));
