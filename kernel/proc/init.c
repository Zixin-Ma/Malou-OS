/*
 * 内核主启动入口与阶段调度模块
 * 负责硬件与陷入初始化、FDT 时钟探测、VirtIO 块设备与 EXT4 挂载、
 * 按构建宏串行触发 M1/M2/M3 测试组，并在全部完成后同步磁盘、排空串口与主动关机。
 */
#include "kernel.h"

#ifdef M1_FS_TEST
/**
 * probe_basic_elf() - 检查指定基础测例的解释器装载信息。
 * @path: 输入只读；EXT4 中的绝对路径，不可为 NULL。
 *
 * Context: 启动核的诊断流程；同步磁盘读取不可休眠；无并发任务。
 * Return: 存在解释器时返回 0；读取失败或缺少解释器时返回 -1。
 */
static int probe_basic_elf(const char *path) {
    struct elf_image image;
    if (elf_inspect(path, &image)) return -1;
    log_text("M1 ELF "); log_text(path); log_text(" type="); log_dec(image.type);
    log_text(" entry="); log_hex(image.entry);
    log_text(" phdr="); log_hex(image.phdr_vaddr);
    log_text(" segments="); log_dec(image.segment_count); log_text("\n");
    log_text("M1 interpreter="); log_text(image.interpreter); log_text("\n");
    return image.interpreter[0] ? 0 : -1;
}
#endif

#ifdef M1_SERIAL_TEST
/**
 * run_basic_case() - 装载并独立运行一个基础测例。
 * @name: 输入只读；/glibc/basic 下的文件名，不可为 NULL。
 *
 * 每次执行后撤销用户页表并销毁地址空间，防止下一测例继承前一项状态。
 * Context: 启动核串行测试流程；不可休眠；调用者须独占当前用户地址空间。
 * Return: 测例正常退出且状态为零时返回 0；装载或执行失败返回 -1。
 */
static int run_basic_case(const char *name) {
    char path[64];
    const char *prefix_text = "/glibc/basic/";
    size_t prefix = kstrlen(prefix_text), length = kstrlen(name);
    if (prefix + length + 1 > sizeof(path)) return -1;
    kmemcpy(path, prefix_text, prefix);
    kmemcpy(path + prefix, name, length + 1);
    struct exec_state state;
    if (exec_prepare(path, "/glibc", &state)) return -1;
    log_text("M1 serial begin "); log_text(name); log_text("\n");
    log_flush();
    if (user_set_mm(&state.mm)) shutdown(1);
    mm_activate(&state.mm);
    user_set_root("/glibc");
    user_set_cwd("/basic");
    int64_t status = hal_enter_user(state.entry, state.stack, user_kernel_stack_top());
    hal_pt_deactivate();
    mm_destroy(&state.mm);
    log_text("M1 serial end "); log_text(name); log_text(" status=");
    if (status < 0) log_text("fault"); else log_dec((uint64_t)status);
    log_text("\n");
    log_flush();
    return status == 0 ? 0 : -1;
}
#endif

#if defined(M1_SERIAL_TEST) && defined(M1_SERIAL_FAULT_TEST)
/**
 * run_fault_case() - 验证用户异常返回后内核仍可继续执行。
 *
 * Context: 启动核串行诊断流程；不可休眠；无并发用户任务。
 * Return: 捕获预期用户异常时返回 0；创建地址空间或执行异常时返回 -1。
 */
static int run_fault_case(void) {
    extern char user_fault_start[], user_fault_end[];
    struct mm fault_mm;
    if (mm_create(&fault_mm)) return -1;
    void *page = frame_alloc();
    if (!page || (size_t)(user_fault_end - user_fault_start) > HAL_PAGE_SIZE ||
        mm_map_user(&fault_mm, 0x10000, page, MM_READ | MM_EXEC) ||
        mm_add_vma(&fault_mm, 0x10000, 0x11000, MM_READ | MM_EXEC,
                   VMA_ANON, 0, 0)) shutdown(1);
    kmemcpy(page, user_fault_start, (size_t)(user_fault_end - user_fault_start));
    log_text("M1 fault probe begin\n"); log_flush();
    if (user_set_mm(&fault_mm)) shutdown(1);
    mm_activate(&fault_mm);
    int64_t status = hal_enter_user(0x10000, 0x3ffffff0, user_kernel_stack_top());
    hal_pt_deactivate();
    mm_destroy(&fault_mm);
    log_text("M1 fault probe end\n"); log_flush();
    return status == -1 ? 0 : -1;
}
#endif

/**
 * fatal_boot_trap() - 记录启动期无法恢复的陷入并关机。
 * @cause: 输入只读；硬件 scause 编码。
 * @pc: 输入只读；陷入时的指令地址，单位为字节。
 *
 * Context: 早期 S-mode 陷入上下文；不可休眠；不获取锁。
 */
static void fatal_boot_trap(uint64_t cause, uint64_t pc) {
    log_text("M0 trap cause="); log_hex(cause);
    log_text(" epc="); log_hex(pc); log_text("\n");
    shutdown(1);
}

/* 内核 S-mode 主入口：OpenSBI 在 -smp N 下可能从任意 Boot HART 启动，首个进入核认领启动，其余核 WFI */
static int boot_claimed;
/**
 * kernel_main() - 认领启动核并执行硬件、文件系统与测试组启动流程。
 * @hart: 输入只读；OpenSBI 传入的当前硬件线程号。
 * @fdt: 输入只读；固件提供的设备树地址，启动期间必须保持有效。
 *
 * 首个进入的核通过原子交换认领启动；其余核停驻在 WFI。
 * Context: S-mode 启动上下文；不可休眠；完成组驱动后经 shutdown() 关机。
 */
void kernel_main(uint64_t hart, const void *fdt) {
    hal_cpu_init(hart);
    if (__atomic_exchange_n(&boot_claimed, 1, __ATOMIC_ACQ_REL)) for (;;) hal_wfi();
    hal_trap_init(fatal_boot_trap);
    hal_irq_disable();
    log_text("M0 boot hart="); log_dec(hart); log_text("\n");
    hal_timer_init(fdt);
    if (!hal_timer_freq()) {
        log_text("FDT timebase unavailable\n");
        shutdown(1);
    }
    uint64_t start = hal_timer_ticks();
    int failed = 0;
    log_text("timebase_hz="); log_dec(hal_timer_freq());
    log_text(" ticks="); log_dec(start); log_text("\n");
#ifdef M0_TEST_TRAP
    hal_debug_break();
#endif
#ifdef MALOU_SHELL
    /* 交互盘没有测例脚本，直接装载用户态 shell。 */
    if (block_init() || ext4_init() || vm_init(fdt)) shutdown(1);
    failed = run_interactive_shell() != 0;
#else
    if (block_init() || ext4_init() || ext4_probe()) shutdown(1);
#ifdef M2_GLIBC_ONLY
    log_text("M2 glibc scan complete\n"); log_flush();
#endif
#if defined(M1_GROUP_TEST) || defined(M2_GROUP_TEST) || defined(M3_GROUP_TEST) || defined(M4_GROUP_TEST)
    if (vm_init(fdt)) failed = 1;
    else {
#ifdef M1_GROUP_TEST
        if (run_basic_groups(0)) failed = 1;
#endif
#ifdef M2_GROUP_TEST
        if (run_m2_groups(0)) failed = 1;
#endif
#ifdef M3_GROUP_TEST
        if (run_m3_groups(0)) failed = 1;
#endif
#ifdef M4_GROUP_TEST
        if (run_m4_groups()) failed = 1;
#endif
    }
#elif !defined(M0_DIAGNOSTIC) && !defined(M0_TEST_TRAP) && !defined(M1_FS_TEST) && \
      !defined(M1_VM_TEST) && !defined(M1_USER_TEST) && !defined(M1_VFS_TEST) && \
      !defined(M1_BASIC_TEST) && !defined(M1_SERIAL_TEST)
    if (vm_init(fdt)) failed = 1;
    else if (run_default_groups()) failed = 1;
#endif
#ifdef M1_FS_TEST
    if (probe_basic_elf("/musl/basic/brk") || probe_basic_elf("/glibc/basic/brk")) shutdown(1);
#endif
#ifdef M1_VM_TEST
    struct mm test_mm;
    if (vm_init(fdt) || mm_create(&test_mm)) shutdown(1);
    void *test_page = frame_alloc();
    if (!test_page || mm_map_user(&test_mm, 0x4000, test_page, MM_READ | MM_WRITE) ||
        mm_lookup_user(&test_mm, 0x4000) != test_page) shutdown(1);
    mm_activate(&test_mm);
    struct elf_image test_image;
    if (elf_inspect("/musl/basic/brk", &test_image)) shutdown(1);
    uint64_t test_entry;
    if (elf_map_image(&test_mm, &test_image, 0x10000, &test_entry)) shutdown(1);
    uint8_t expected[16];
    if (ext4_read_file(&test_image.file, 0x1000, expected, sizeof(expected)) != sizeof(expected)) shutdown(1);
    const uint8_t *actual = mm_lookup_user(&test_mm, test_entry);
    for (size_t i = 0; i < sizeof(expected); i++) if (actual[i] != expected[i]) shutdown(1);
    if (hal_pt_protect(&test_mm.pt, 0x4000, HAL_PTE_R | HAL_PTE_U) ||
        hal_pt_lookup(&test_mm.pt, 0x4000, HAL_PTE_W | HAL_PTE_U) ||
        hal_pt_unmap(&test_mm.pt, 0x4000) != test_page ||
        mm_lookup_user(&test_mm, 0x4000)) shutdown(1);
    frame_release(test_page);
    hal_tlb_flush_all();
    log_text("M1 Sv39 active, mapped user page and loaded ELF entry=");
    log_hex(test_entry); log_text("\n");
#endif
#ifdef M1_USER_TEST
    extern char user_probe_start[], user_probe_end[];
    struct mm user_mm;
    if (vm_init(fdt) || mm_create(&user_mm)) shutdown(1);
    size_t probe_len = (size_t)(user_probe_end - user_probe_start);
    void *code_page = frame_alloc(), *stack_page = frame_alloc();
    if (!code_page || !stack_page || probe_len > HAL_PAGE_SIZE ||
        mm_map_user(&user_mm, 0x10000, code_page, MM_READ | MM_EXEC) ||
        mm_map_user(&user_mm, 0x3ffff000, stack_page, MM_READ | MM_WRITE) ||
        mm_add_vma(&user_mm, 0x10000, 0x11000, MM_READ | MM_EXEC, VMA_ANON, 0, 0) ||
        mm_add_vma(&user_mm, 0x3ffff000, 0x40000000, MM_READ | MM_WRITE, VMA_ANON, 0, 0)) shutdown(1);
    kmemcpy(code_page, user_probe_start, probe_len);
    log_text("M1 entering user probe\n");
    if (user_set_mm(&user_mm)) shutdown(1);
    mm_activate(&user_mm);
    failed |= hal_enter_user(0x10000, 0x3ffffff0, user_kernel_stack_top()) != 0;
    hal_pt_deactivate();
    mm_destroy(&user_mm);
#endif
#ifdef M1_VFS_TEST
    extern char vfs_probe_start[], vfs_probe_end[];
    struct mm vfs_mm;
    if (vm_init(fdt) || mm_create(&vfs_mm)) shutdown(1);
    size_t vfs_len = (size_t)(vfs_probe_end - vfs_probe_start);
    void *vfs_code = frame_alloc(), *vfs_data = frame_alloc(), *vfs_stack = frame_alloc();
    if (!vfs_code || !vfs_data || !vfs_stack || vfs_len > HAL_PAGE_SIZE ||
        mm_map_user(&vfs_mm, 0x10000, vfs_code, MM_READ | MM_EXEC) ||
        mm_map_user(&vfs_mm, 0x11000, vfs_data, MM_READ | MM_WRITE) ||
        mm_map_user(&vfs_mm, 0x3ffff000, vfs_stack, MM_READ | MM_WRITE) ||
        mm_add_vma(&vfs_mm, 0x10000, 0x11000, MM_READ | MM_EXEC, VMA_ANON, 0, 0) ||
        mm_add_vma(&vfs_mm, 0x11000, 0x12000, MM_READ | MM_WRITE, VMA_ANON, 0, 0) ||
        mm_add_vma(&vfs_mm, 0x3ffff000, 0x40000000, MM_READ | MM_WRITE, VMA_ANON, 0, 0)) shutdown(1);
    kmemcpy(vfs_code, vfs_probe_start, vfs_len);
    log_text("M1 VFS roundtrip probe\n"); log_flush();
    if (user_set_mm(&vfs_mm)) shutdown(1);
    mm_activate(&vfs_mm);
    user_set_root("/glibc");
    user_set_cwd("/basic");
    failed |= hal_enter_user(0x10000, 0x3ffffff0, user_kernel_stack_top()) != 0;
    hal_pt_deactivate();
    mm_destroy(&vfs_mm);
#endif
#ifdef M1_BASIC_TEST
#ifdef M1_BASIC_MUSL_TEST
#define M1_BASIC_ROOT "/musl"
#else
#define M1_BASIC_ROOT "/glibc"
#endif
#ifndef M1_TEST_NAME
#define M1_TEST_NAME brk
#endif
/**
 * M1_STRINGIFY_INNER() - 将已传入的宏实参转为字符串字面量。
 * @x: 输入；预处理器 token 序列。
 *
 * Context: 编译期宏展开；不涉及运行时上下文或锁。
 * Return: 与 @x 对应的字符串字面量。
 */
#define M1_STRINGIFY_INNER(x) #x
/**
 * M1_STRINGIFY() - 先展开宏实参再转为字符串字面量。
 * @x: 输入；可包含待展开宏的预处理器 token 序列。
 *
 * Context: 编译期宏展开；不涉及运行时上下文或锁。
 * Return: 展开后的字符串字面量。
 */
#define M1_STRINGIFY(x) M1_STRINGIFY_INNER(x)
    struct exec_state basic_state;
    if (vm_init(fdt) || exec_prepare(M1_BASIC_ROOT "/basic/" M1_STRINGIFY(M1_TEST_NAME),
                                    "/glibc", &basic_state)) shutdown(1);
    log_text("M1 executing official basic ELF at "); log_hex(basic_state.entry); log_text("\n");
    if (user_set_mm(&basic_state.mm)) shutdown(1);
    mm_activate(&basic_state.mm);
    user_set_root(M1_BASIC_ROOT);
    user_set_cwd("/basic");
    failed |= hal_enter_user(basic_state.entry, basic_state.stack, user_kernel_stack_top()) != 0;
    hal_pt_deactivate();
    mm_destroy(&basic_state.mm);
#endif
#ifdef M1_SERIAL_TEST
    if (vm_init(fdt)) shutdown(1);
#ifdef M1_SERIAL_FAULT_TEST
    failed |= run_fault_case() != 0;
#else
    failed |= run_basic_case("brk") != 0;
#endif
    failed |= run_basic_case("getpid") != 0;
#endif
#endif /* MALOU_SHELL */
    log_text("elapsed_ticks="); log_dec(hal_timer_ticks() - start); log_text("\n");
    shutdown(failed);
}
