/*
 * 进程镜像装载模块（execve 核心）
 * 负责装载主 ELF 与可选动态链接器（PT_INTERP），分配用户栈并按 Linux ABI 压入
 * argc/argv/envp/auxv（16 字节对齐），支持 musl/glibc 解释器路径映射。
 */
#include "kernel.h"
#include "vfs.h"

#define MAIN_BIAS 0x10000UL        /* PIE（ET_DYN）主程序的加载基址偏移 */
#define INTERP_BIAS 0x20000000UL   /* 动态链接器（ld.so / libc.so）加载基址偏移 */
#define STACK_TOP 0x40000000UL     /* 用户初始栈顶（1GiB 以下） */
#define STACK_INIT_BYTES (128UL * 1024) /* argv、envp 和 auxv 的初始栈预算 */
#define STACK_VMA_BYTES (8UL * 1024 * 1024) /* 栈 VMA 最大增长范围：8MiB */

/**
 * put_user() - 按需提交并写入目标进程的初始栈页。
 * @mm: 输入输出；正在构建且由调用者独占的地址空间，不可为 NULL。
 * @address: 输入只读；目标用户虚拟地址，单位为字节。
 * @src: 输入只读；至少包含 @count 字节，不可为 NULL。
 * @count: 输入只读；写入长度，单位为字节。
 *
 * Context: exec 装载上下文；不可休眠；不获取锁。
 * Return: 成功返回 0；地址或内存分配失败返回 -1。
 */
static int put_user(struct mm *mm, uint64_t address, const void *src, size_t count) {
    const uint8_t *in = src;
    while (count) {
        uint8_t *out = mm_user_access(mm, address, MM_WRITE);
        if (!out) return -1;
        size_t n = HAL_PAGE_SIZE - (size_t)(address & (HAL_PAGE_SIZE - 1));
        if (n > count) n = count;
        kmemcpy(out, in, n);
        address += n; in += n; count -= n;
    }
    return 0;
}

static int contains_text(const char *s, const char *needle) {
    size_t n = kstrlen(needle);
    for (const char *p = s; *p; p++)
        if (!kmemcmp(p, needle, n)) return 1;
    return 0;
}

/**
 * inspect_interpreter() - 查找主 ELF 指定的动态解释器。
 * @interpreter_root: 输入参数，优先查找的文件系统前缀；不得为 NULL。
 * @main: 输入参数，已解析且包含 PT_INTERP 的主 ELF；不得为 NULL。
 * @out: 输出参数，解释器的 ELF 元数据；不得为 NULL。
 *
 * 先尝试前缀路径，再按 musl 或 glibc 已知布局回退；
 * 候选解释器本身不得再次声明 PT_INTERP。
 * Context: exec 准备阶段；可同步读取文件；调用者须稳定主 ELF 元数据。
 * Return: 找到并解析解释器返回 0；所有候选失败返回 -1。
 */
static int inspect_interpreter(const char *interpreter_root, const struct elf_image *main,
                               struct elf_image *out) {
    const char *interp_name = main->interpreter;
    char candidate[256];
    size_t root_len = kstrlen(interpreter_root), suffix_len = kstrlen(interp_name);
    if (root_len + suffix_len + 1 <= sizeof(candidate)) {
        kmemcpy(candidate, interpreter_root, root_len);
        kmemcpy(candidate + root_len, interp_name, suffix_len + 1);
        if (!elf_inspect(candidate, out) && !out->interpreter[0]) return 0;
    }
    if (contains_text(interp_name, "ld-musl")) {
        if (root_len + sizeof("/lib/libc.so") <= sizeof(candidate)) {
            kmemcpy(candidate, interpreter_root, root_len);
            kmemcpy(candidate + root_len, "/lib/libc.so", sizeof("/lib/libc.so"));
            if (!elf_inspect(candidate, out) && !out->interpreter[0]) return 0;
        }
        static const char *const musl_fallbacks[] = {
            "/musl/lib/libc.so",
            "/musl" HAL_MUSL_LOADER,
            "/musl" HAL_MUSL_ALT_LOADER
        };
        for (unsigned i = 0; i < sizeof(musl_fallbacks) / sizeof(musl_fallbacks[0]); i++)
            if (!elf_inspect(musl_fallbacks[i], out) && !out->interpreter[0]) return 0;
    }
    if (contains_text(interp_name, "ld-linux")) {
        static const char *const glibc_fallbacks[] = {
            "/glibc" HAL_GLIBC_LOADER,
            "/glibc" HAL_GLIBC_ALT_LOADER
        };
        for (unsigned i = 0; i < sizeof(glibc_fallbacks) / sizeof(glibc_fallbacks[0]); i++)
            if (!elf_inspect(glibc_fallbacks[i], out) && !out->interpreter[0]) return 0;
    }
    if (!elf_inspect(interp_name, out) && !out->interpreter[0]) return 0;
    return -1;
}

/**
 * prepare_image() - 构建可提交的 ELF 地址空间与初始用户栈。
 * @path: 输入参数，主程序的绝对物理路径；不得为 NULL。
 * @interpreter_root: 输入参数，解释器查找前缀；空串表示磁盘根。
 * @argv: 输入参数，@argc 个 NUL 结尾参数；@argc 为 0 时可为 NULL。
 * @argc: 输入参数，参数个数，最多 32。
 * @envp: 输入参数，@envc 个 NUL 结尾环境项；@envc 为 0 时可为 NULL。
 * @envc: 输入参数，环境项个数，最多 32。
 * @out: 输出参数，调用者持有的 exec_state；成功后须接管其 mm。
 *
 * 先完整构造页表、解释器和 auxv；失败时销毁候选地址空间。
 * Context: 进程 exec 路径；可同步读取文件并分配页；
 * 调用者必须独占候选 @out 和其地址空间。
 * Return: 成功返回 0；路径、格式、分配或装载失败返回 -1。
 */
static int prepare_image(const char *path, const char *interpreter_root,
                         const char *const *argv, unsigned argc,
                         const char *const *envp, unsigned envc, struct exec_state *out,
                         int demand) {
    if (!out || !path || !interpreter_root || path[0] != '/' ||
        (*interpreter_root && *interpreter_root != '/')) return -1;
    if (argc > 32 || envc > 32) return -1;
    struct elf_image main, interp;
    if (elf_inspect(path, &main)) {
        log_text("ELF inspect failed: "); log_text(path); log_text("\n");
        return -1;
    }
    if (main.interpreter[0]) {
        if (inspect_interpreter(interpreter_root, &main, &interp)) return -1;
        interp.demand_load = demand;
    }
    main.demand_load = demand;
    out->mm.pt.root = 0;
    if (mm_create(&out->mm)) return -1;
    uint64_t main_bias = main.type == 3 ? MAIN_BIAS : 0;
    uint64_t interp_bias = main.interpreter[0] && interp.type == 3 ? INTERP_BIAS : 0;
    uint64_t main_entry, interpreter_entry;
    if (elf_map_image(&out->mm, &main, main_bias, &main_entry)) {
        log_text("ELF main mapping failed: "); log_text(path); log_text("\n");
        goto fail;
    }
    interpreter_entry = main_entry;
    if (main.interpreter[0] && elf_map_image(&out->mm, &interp, interp_bias, &interpreter_entry)) goto fail;
    /* 初始栈由 put_user 填入所需页，其余区间在用户态缺页时分配。 */
    if (mm_add_stack(&out->mm, STACK_TOP - STACK_VMA_BYTES, STACK_TOP)) goto fail;
    uint64_t sp = STACK_TOP;
    size_t path_len = kstrlen(path) + 1;
    if (path_len > 256) goto fail;
    sp -= path_len;
    if (put_user(&out->mm, sp, path, path_len)) goto fail;
    uint64_t execfn = sp;
    uint64_t arg_addresses[32], env_addresses[32];
    for (unsigned i = 0; i < argc; i++) {
        size_t length = kstrlen(argv[i]) + 1;
        if (length > 256 || sp < STACK_TOP - STACK_INIT_BYTES + length) goto fail;
        sp -= length;
        if (put_user(&out->mm, sp, argv[i], length)) goto fail;
        arg_addresses[i] = sp;
    }
    for (unsigned i = 0; i < envc; i++) {
        size_t length = kstrlen(envp[i]) + 1;
        if (length > 256 || sp < STACK_TOP - STACK_INIT_BYTES + length) goto fail;
        sp -= length;
        if (put_user(&out->mm, sp, envp[i], length)) goto fail;
        env_addresses[i] = sp;
    }
    uint64_t seed = hal_timer_ticks();
    uint64_t random[2] = {seed ^ 0x9e3779b97f4a7c15UL, (seed << 17) ^ (seed >> 13)};
    sp -= sizeof(random);
    if (put_user(&out->mm, sp, random, sizeof(random))) goto fail;
    uint64_t random_at = sp;
    uint64_t initial_stack[96];
    unsigned words = 0;
    initial_stack[words++] = argc;
    for (unsigned i = 0; i < argc; i++) initial_stack[words++] = arg_addresses[i];
    initial_stack[words++] = 0;
    for (unsigned i = 0; i < envc; i++) initial_stack[words++] = env_addresses[i];
    initial_stack[words++] = 0;
    const uint64_t aux[] = {
        3, main_bias + main.phdr_vaddr, 4, 56, 5, main.phnum,
        9, main_entry, 7, interp_bias, 6, HAL_PAGE_SIZE,
        25, random_at, 11, 0, 12, 0, 13, 0, 14, 0,
        31, execfn, 0, 0
    };
    kmemcpy(initial_stack + words, aux, sizeof(aux));
    words += sizeof(aux) / sizeof(aux[0]);
    sp = (sp - (uint64_t)words * sizeof(uint64_t)) & ~15UL;
    if (sp < STACK_TOP - STACK_INIT_BYTES ||
        put_user(&out->mm, sp, initial_stack, (size_t)words * sizeof(uint64_t))) goto fail;
    out->entry = interpreter_entry;
    /* Fully preloaded segments have no file VMA to hold the executable.
     * The reference belongs to the new mm, including aborted exec commits. */
    if (main.vnode) {
        vfs_inode_get(main.vnode);
        main.vnode->exec_refs++;
        out->mm.executable = main.vnode;
    }
    out->stack = sp;
    out->brk = (main_bias + main.image_end + HAL_PAGE_SIZE - 1) & ~(HAL_PAGE_SIZE - 1);
    out->mm.brk_base = out->brk;
    out->mm.brk_current = out->brk;
    return 0;
fail:
    log_text("ELF stack or interpreter setup failed: "); log_text(path); log_text("\n");
    mm_destroy(&out->mm);
    return -1;
}

int exec_prepare_args(const char *path, const char *interpreter_root,
                      const char *const *argv, unsigned argc,
                      const char *const *envp, unsigned envc, struct exec_state *out) {
    return prepare_image(path, interpreter_root, argv, argc, envp, envc, out, 0);
}

int exec_prepare_batch(const char *path, const char *interpreter_root,
                       const char *const *argv, unsigned argc,
                       const char *const *envp, unsigned envc, struct exec_state *out) {
    return prepare_image(path, interpreter_root, argv, argc, envp, envc, out, 1);
}

/**
 * exec_prepare() - 以程序路径作为唯一 argv 参数准备新镜像。
 * @path: 输入只读；主程序绝对路径，不可为 NULL。
 * @interpreter_root: 输入只读；套件根的前缀，空字符串表示磁盘根。
 * @out: 输出；成功后由调用者接管的 exec_state，不可为 NULL。
 *
 * Context: 进程 exec 上下文；同步文件读取不可休眠；调用者必须独占 @out。
 * Return: 成功返回 0；准备失败返回 -1。
 */
int exec_prepare(const char *path, const char *interpreter_root, struct exec_state *out) {
    const char *argv[1] = { path };
    return exec_prepare_args(path, interpreter_root, argv, 1, 0, 0, out);
}
