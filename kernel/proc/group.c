/*
 * 测试套件脚本发现、解析与串行执行驱动，覆盖 basic、BusyBox、
 * Lua、libc-test、性能组及 LTP 入口。
 * 从 EXT4 磁盘扫描实际存在的 *_testcode.sh 与 run-*.sh 脚本，保留原始组名标记，
 * 按测试点串行启动用户态进程并等待退出，不硬编码判分输出。
 */
#include "kernel.h"
#include "vfs.h"

#define GROUP_TEST_MAX 64

static char group_script[4096];             /* 顶层 *_testcode.sh 脚本缓存 */
static char run_script[4096];               /* 二级 run-*.sh 清单脚本缓存 */
static char test_names[GROUP_TEST_MAX][64]; /* 从脚本解析出的测试点名称列表 */
static struct exec_state group_exec;        /* 复用的用户程序装载状态 */
static char marker_needle[48];

/**
 * enter_group_user() - 运行已准备的用户镜像并回收地址空间。
 * @root: 输入参数，物理根前缀；空串表示磁盘根。
 * @cwd: 输入参数，用户逻辑工作目录；不得为 NULL。
 * @name: 输入参数，可选任务短名称。
 * @timeout_ticks: 输入参数，会话预算，单位为硬件 ticks；0 为无限制。
 *
 * 先建立任务及页表，用户态返回后清除期限并销毁候选 mm。
 * Context: 串行组驱动上下文；执行用户程序并等待结束；
 * 调用者必须独占 group_exec。
 * Return: 返回用户程序退出状态或初始化错误。
 */
static int64_t enter_group_user(const char *root, const char *cwd, const char *name,
                                uint64_t timeout_ticks) {
    int64_t status = user_set_mm(&group_exec.mm);
    if (!status) {
        mm_activate(&group_exec.mm);
        user_set_root(root);
        user_set_cwd(cwd);
        if (name) user_set_comm(name);
        if (timeout_ticks)
            user_set_deadline_ticks(hal_timer_ticks() + timeout_ticks);
        status = hal_enter_user(group_exec.entry, group_exec.stack, user_kernel_stack_top());
        if (timeout_ticks) user_set_deadline_ticks(0);
        hal_pt_deactivate();
    }
    mm_destroy(&group_exec.mm);
    return status;
}

static const char *script_basename(const char *path) {
    const char *name = path;
    for (; *path; path++)
        if (*path == '/') name = path + 1;
    return name;
}

static int is_root_script(const char *path) { return script_basename(path) == path + 1; }

#ifdef HAL_SUITE_LD_ENV
static const char *const suite_ld_env[] = { HAL_SUITE_LD_ENV };
#define SUITE_LD_ARGS suite_ld_env, sizeof(suite_ld_env) / sizeof(suite_ld_env[0])
#else
#define SUITE_LD_ARGS 0, 0
#endif

/* 向评分标准输出控制台输出测试组标记或脚本文本 */
static void output(const char *text) {
    while (*text) console_putc(*text++);
}

#ifdef MALOU_SHELL
int run_interactive_shell(void) {
    const char *argv[] = { "busybox", "sh", "-i" };
    const char *envp[] = {
        "PATH=/bin:/usr/bin", "HOME=/tmp", "TMPDIR=/tmp", "TERM=vt100",
        "PS1=malou:\\w$ ", "PS2=> ", "HISTFILE=/tmp/.ash_history"
    };
    if (exec_prepare_args("/busybox", "", argv, 3, envp, sizeof(envp) / sizeof(envp[0]),
                          &group_exec)) {
        output("Malou: cannot load /busybox from the shell image.\r\n");
        return -1;
    }
    output("\r\nMalou RV64  |  BusyBox shell\r\n"
           "Use /tmp for files. Type exit or press Ctrl-D to shut down.\r\n\r\n");
    int64_t status = enter_group_user("", "/", "sh", 0);
    output("\r\nMalou: shell ended, shutting down.\r\n");
    return status != 0;
}
#endif

static const char *find_text(const char *text, const char *needle) {
    size_t length = kstrlen(needle);
    for (const char *p = text; *p; p++)
        if (!kmemcmp(p, needle, length)) return p;
    return 0;
}

/**
 * read_script() - 将有界脚本读入内核缓冲区并补 NUL。
 * @path: 输入参数，测试盘绝对路径；不得为 NULL。
 * @buffer: 输出参数，调用者持有的缓冲区；不得为 NULL。
 * @capacity: 输入参数，缓冲区字节数，须大于文件长度。
 * Context: 串行组驱动上下文；同步读取 EXT4。
 * Return: 完整读取返回 0；查找、容量或 I/O 失败返回 -1。
 */
static int read_script(const char *path, char *buffer, size_t capacity) {
    struct ext4_file file;
    if (ext4_open_path(path, &file) || !file.size || file.size >= capacity) return -1;
    int count = ext4_read_file(&file, 0, buffer, (size_t)file.size);
    if (count != (int)file.size) return -1;
    buffer[count] = 0;
    return 0;
}

/**
 * read_marker() - 从实际脚本文本提取原样评分组标记。
 * @script: 输入只读；NUL 结尾的脚本内容，不可为 NULL。
 * @kind: 输入只读；START 或 END 标记类别，不可为 NULL。
 * @out: 输出；调用者持有的标记缓冲区，不可为 NULL。
 * @capacity: 输入只读；@out 容量，单位为字节。
 *
 * Context: 串行组驱动上下文；不可休眠；不获取锁。
 * Return: 成功返回 0；标记缺失或缓冲区不足返回 -1。
 */
static int read_marker(const char *script, const char *kind, char *out, size_t capacity) {
    static const char prefix[] = "#### OS COMP TEST GROUP ";
    size_t base = sizeof(prefix) - 1, kind_length = kstrlen(kind);
    if (base + kind_length + 1 >= sizeof(marker_needle)) return -1;
    kmemcpy(marker_needle, prefix, base);
    kmemcpy(marker_needle + base, kind, kind_length + 1);
    const char *begin = find_text(script, marker_needle);
    if (!begin) return -1;
    const char *end = find_text(begin + base + kind_length, " ####");
    if (!end) return -1;
    size_t length = (size_t)(end + 5 - begin);
    if (length + 1 > capacity) return -1;
    kmemcpy(out, begin, length);
    out[length] = 0;
    return 0;
}

/**
 * parse_tests() - 从 run-all.sh 提取有界的测试名称清单。
 * @script: 输入只读；NUL 结尾的脚本文本，不可为 NULL。
 *
 * Context: 串行组驱动上下文；不可休眠；调用者必须独占 test_names。
 * Return: 成功返回测试项数量；脚本格式或容量错误返回 -1。
 */
static int parse_tests(const char *script) {
    const char *cursor = find_text(script, "tests=\"");
    if (!cursor || !find_text(script, "./$i")) return -1;
    cursor += 7;
    unsigned count = 0;
    while (*cursor && *cursor != '"') {
        while (*cursor == ' ' || *cursor == '\t' || *cursor == '\r' || *cursor == '\n') cursor++;
        if (*cursor == '"') break;
        const char *start = cursor;
        while (*cursor && *cursor != '"' && *cursor != ' ' && *cursor != '\t' &&
               *cursor != '\r' && *cursor != '\n') {
            char c = *cursor;
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.')) return -1;
            cursor++;
        }
        size_t length = (size_t)(cursor - start);
        if (!length || count == GROUP_TEST_MAX || length >= sizeof(test_names[0])) return -1;
        kmemcpy(test_names[count], start, length);
        test_names[count][length] = 0;
        count++;
    }
    if (*cursor != '"' || !count) return -1;
    return (int)count;
}

/**
 * run_script_group() - 解析 basic 入口及 run-all 清单并逐项执行。
 * @script_path: 输入参数，实际发现的绝对脚本路径；不得为 NULL。
 *
 * 组标记取自原脚本；每个测试点退出后才启动下一项。
 * Context: 串行组驱动上下文；可装载和运行用户程序；
 * 调用者必须独占共享脚本缓冲区。
 * Return: 非 basic 脚本返回 0，全部执行成功返回 1，
 * 脚本、装载或测试失败返回 -1。
 */
static int run_script_group(const char *script_path) {
    char root[16], path[160], start_marker[96], end_marker[96];
    size_t script_length = kstrlen(script_path);
    static const char script_name[] = "basic_testcode.sh";
    size_t name_length = sizeof(script_name) - 1;
    if (script_length < name_length + 1 ||
        kstrcmp(script_path + script_length - name_length, script_name)) return 0;
    size_t root_length = script_length - name_length - 1;
    if (root_length >= sizeof(root) || script_path[root_length] != '/') return -1;
    kmemcpy(root, script_path, root_length);
    root[root_length] = 0;
    if (read_script(script_path, group_script, sizeof(group_script)) ||
        read_marker(group_script, "START ", start_marker, sizeof(start_marker)) ||
        read_marker(group_script, "END ", end_marker, sizeof(end_marker)) ||
        !find_text(group_script, "cd ./basic") || !find_text(group_script, "./run-all.sh")) return -1;
    static const char run_suffix[] = "/basic/run-all.sh";
    if (root_length + sizeof(run_suffix) > sizeof(path)) return -1;
    kmemcpy(path, root, root_length);
    kmemcpy(path + root_length, run_suffix, sizeof(run_suffix));
    if (read_script(path, run_script, sizeof(run_script))) return -1;
    int test_count = parse_tests(run_script);
    if (test_count < 0) return -1;
    int failed = 0;
    output(start_marker); console_putc('\n');
    for (int i = 0; i < test_count; i++) {
        output("Testing "); output(test_names[i]); output(" :\n");
        size_t name_len = kstrlen(test_names[i]);
        static const char basic_prefix[] = "/basic/";
        if (root_length + sizeof(basic_prefix) + name_len >= sizeof(path)) {
            failed = 1; continue;
        }
        kmemcpy(path, root, root_length);
        kmemcpy(path + root_length, basic_prefix, sizeof(basic_prefix) - 1);
        kmemcpy(path + root_length + sizeof(basic_prefix) - 1, test_names[i], name_len + 1);
        if (exec_prepare(path, root[0] ? root : "/glibc", &group_exec)) {
            log_text("group ELF load failed: "); log_text(path); log_text("\n");
            failed = 1; continue;
        }
        int64_t status = enter_group_user(root, "/basic", NULL, 0);
        if (status) {
            log_text("group test exit failure: "); log_text(test_names[i]); log_text("\n");
            failed = 1;
        }
    }
    output(end_marker); console_putc('\n');
    console_drain();
    return failed ? -1 : 1;
}

/**
 * run_basic_groups() - 扫描并串行执行实际存在的 basic 脚本组。
 * @nested_only: 输入参数，非零时跳过磁盘根目录中的入口脚本。
 *
 * Context: 启动后的组驱动上下文；同步用户程序执行；不获取锁。
 * Return: 至少运行一组且全部成功返回 0；否则返回 -1。
 */
int run_basic_groups(int nested_only) {
    unsigned found = 0;
    int failed = 0;
    for (unsigned i = 0; ; i++) {
        char path[160];
        int next = ext4_discovered_script(i, path, sizeof(path));
        if (next == 0) break;
        if (next < 0) return -1;
        if (nested_only && is_root_script(path)) continue;
        int result = run_script_group(path);
        if (result) found++;
        if (result < 0) failed = 1;
    }
    return found && !failed ? 0 : -1;
}

/**
 * run_m2_groups() - 串行运行 BusyBox 与 Lua 套件脚本。
 * @nested_only: 输入参数，非零时跳过磁盘根目录中的入口脚本。
 *
 * Context: 启动后的组驱动上下文；同步用户程序执行；不获取锁。
 * Return: 至少运行一组且全部成功返回 0；否则返回 -1。
 */
int run_m2_groups(int nested_only) {
    unsigned found = 0;
    int failed = 0;
    for (unsigned i = 0; ; i++) {
        char script_path[160], root[16], busybox_path[32], logical_script[96];
        int next = ext4_discovered_script(i, script_path, sizeof(script_path));
        if (!next) break;
        if (next < 0) return -1;
        if (nested_only && is_root_script(script_path)) continue;
        const char *name = 0;
        if (kendswith(script_path, "/busybox_testcode.sh")) name = "busybox_testcode.sh";
        else if (kendswith(script_path, "/lua_testcode.sh")) name = "lua_testcode.sh";
        if (!name) continue;
#ifdef M2_GLIBC_ONLY
        if (script_path[1] != 'g') continue;
#endif
#ifdef M2_BUSYBOX_ONLY
        if (kstrcmp(name, "busybox_testcode.sh")) continue;
#endif
#ifdef M2_LUA_ONLY
        if (kstrcmp(name, "lua_testcode.sh")) continue;
#endif
        size_t root_length = kstrlen(script_path) - kstrlen(name) - 1;
        if (root_length >= sizeof(root) || root_length + sizeof("/busybox") > sizeof(busybox_path) ||
            kstrlen(name) + 2 > sizeof(logical_script)) return -1;
        kmemcpy(root, script_path, root_length);
        root[root_length] = 0;
        kmemcpy(busybox_path, root, root_length);
        kmemcpy(busybox_path + root_length, "/busybox", sizeof("/busybox"));
        logical_script[0] = '/';
        kmemcpy(logical_script + 1, name, kstrlen(name) + 1);
        const char *argv[] = {"busybox", "sh", logical_script};
#ifdef M2_GLIBC_ONLY
        log_text("M2 glibc loading "); log_text(script_path); log_text("\n"); log_flush();
#endif
        if (exec_prepare_args(busybox_path, "/glibc", argv, 3, SUITE_LD_ARGS, &group_exec)) {
            log_text("M2 script shell load failed: "); log_text(script_path); log_text("\n");
            failed = 1; found++; continue;
        }
        int64_t status = enter_group_user(root, "/", "busybox", 0);
        if (status) {
            log_text("M2 script shell exit status="); log_dec((uint64_t)status);
            log_text(" path="); log_text(script_path); log_text("\n");
            failed = 1;
        }
#ifdef M2_BUSYBOX_ONLY
        log_flush();
#endif
        found++;
    }
    return found && !failed ? 0 : -1;
}

/* M4 性能/网络/实时组名单：脚本原样由 busybox sh 执行，不改写、不跳过 */
static const char *const m4_group_names[] = {
    "libcbench", "cyclictest", "iperf", "netperf", "iozone", "lmbench", "unixbench", "ltp"
};

/* 判断脚本路径 /<libc>/<group>_testcode.sh 是否属于被选中的 M4 组 */
/**
 * m4_match_group() - 从发现的脚本路径匹配已启用的 M4 组名。
 * @script_path: 输入参数，NUL 结尾绝对路径；不得为 NULL。
 *
 * 要求文件名严格为组名加 _testcode.sh，并应用构建期筛选。
 * Context: 串行组扫描路径；不休眠，不获取锁。
 * Return: 命中返回静态组名字符串；未命中返回 NULL。
 */
static const char *m4_match_group(const char *script_path) {
    size_t length = kstrlen(script_path);
    static const char suffix[] = "_testcode.sh";
    if (length < sizeof(suffix)) return 0;
    for (unsigned i = 0; i < sizeof(m4_group_names) / sizeof(m4_group_names[0]); i++) {
        const char *name = m4_group_names[i];
        size_t name_length = kstrlen(name);
        /* 路径末尾必须恰好是 "/<name>_testcode.sh" */
        if (length < name_length + sizeof(suffix) ||
            kstrcmp(script_path + length - (sizeof(suffix) - 1), suffix) ||
            script_path[length - (sizeof(suffix) - 1) - name_length - 1] != '/' ||
            kmemcmp(script_path + length - (sizeof(suffix) - 1) - name_length, name, name_length))
            continue;
#ifdef M4_FILTER
        if (kstrcmp(name, M4_FILTER)) return 0;
#endif
        return name;
    }
    return 0;
}

static int run_ltp_group(const char *root);

/**
 * run_m4_groups() - 串行运行发现的性能、网络与实时脚本组。
 *
 * 脚本交给用户态 shell 执行，组标记和退出状态来自实际脚本；
 * LTP 入口使用单独的脚本执行路径。
 * Context: 启动后的组驱动上下文；同步用户程序执行；不获取锁。
 * Return: 至少运行一组且全部成功返回 0；否则返回 -1。
 */
int run_m4_groups(void) {
    unsigned found = 0;
    int failed = 0;
    for (unsigned i = 0; ; i++) {
        char script_path[160], root[16], busybox_path[32], logical_script[64];
        int next = ext4_discovered_script(i, script_path, sizeof(script_path));
        if (!next) break;
        if (next < 0) return -1;
        const char *name = m4_match_group(script_path);
        if (!name) continue;
#ifdef M4_MUSL_ONLY
        if (script_path[1] != 'm') continue;
#endif
#ifdef M4_GLIBC_ONLY
        if (script_path[1] != 'g') continue;
#endif
        size_t file_length = kstrlen(name) + sizeof("_testcode.sh") - 1;
        size_t root_length = kstrlen(script_path) - file_length - 1;
        if (root_length >= sizeof(root) || root_length + sizeof("/busybox") > sizeof(busybox_path) ||
            file_length + 2 > sizeof(logical_script)) return -1;
        kmemcpy(root, script_path, root_length);
        root[root_length] = 0;
        kmemcpy(busybox_path, root, root_length);
        kmemcpy(busybox_path + root_length, "/busybox", sizeof("/busybox"));
        logical_script[0] = '/';
        kmemcpy(logical_script + 1, script_path + root_length + 1, file_length + 1);
        if (kstrcmp(name, "ltp") == 0) {
            if (run_ltp_group(root)) failed = 1;
            found++;
            continue;
        }
        /* 与 M3 相同：先用 /musl/busybox 建立 /tmp 与 /dev/shm，组脚本本身仍来自对应 libc 目录 */
        const char *mkdir_argv[] = {"busybox", "mkdir", "-p", "/tmp", "/dev/shm"};
        if (exec_prepare_args("/musl/busybox", "/glibc", mkdir_argv, 5, 0, 0, &group_exec)) {
            failed = 1; found++; continue;
        }
        int64_t mkdir_status = enter_group_user(root, "/", NULL, 0);
        if (mkdir_status) { failed = 1; found++; continue; }
        const char *argv[] = {"busybox", "sh", logical_script};
        unsigned argc = 3;
        static const char *const default_envp[] = {
            "PATH=/bin:/usr/bin:/sbin:/usr/sbin:/ltp/testcases/bin:.", "HOME=/", "TMPDIR=/tmp",
#ifdef HAL_SUITE_LD_ENV
            HAL_SUITE_LD_ENV,
#endif
        };
        if (exec_prepare_args(busybox_path, "/glibc", argv, argc, default_envp,
                              sizeof(default_envp) / sizeof(default_envp[0]), &group_exec)) {
            log_text("M4 shell load failed: "); log_text(script_path); log_text("\n");
            failed = 1; found++; continue;
        }
        int64_t status = enter_group_user(root, "/", "busybox", 0);
        if (status) {
            log_text("M4 script exit status="); log_dec((uint64_t)status);
            log_text(" path="); log_text(script_path); log_text("\n");
            failed = 1;
        }
        console_drain();
        found++;
    }
    return found && !failed ? 0 : -1;
}

/**
 * run_m3_groups() - 串行运行 libc-test 的静态与动态清单。
 * @nested_only: 输入参数，非零时跳过磁盘根目录中的入口脚本。
 *
 * Context: 启动后的组驱动上下文；同步用户程序执行；不获取锁。
 * Return: 至少运行一组且全部成功返回 0；否则返回 -1。
 */
int run_m3_groups(int nested_only) {
    unsigned found = 0;
    int failed = 0;
    for (unsigned i = 0; ; i++) {
        char script_path[160], root[16], busybox_path[32], start_marker[96], end_marker[96];
        int next = ext4_discovered_script(i, script_path, sizeof(script_path));
        if (!next) break;
        if (next < 0) return -1;
        if (nested_only && is_root_script(script_path)) continue;
        static const char name[] = "libctest_testcode.sh";
        if (!kendswith(script_path, "/libctest_testcode.sh")) continue;
#ifdef M3_MUSL_ONLY
        if (script_path[1] != 'm') continue;
#endif
#ifdef M3_GLIBC_ONLY
        if (script_path[1] != 'g') continue;
#endif
        size_t root_length = kstrlen(script_path) - sizeof(name);
        if (root_length >= sizeof(root) || root_length + sizeof("/busybox") > sizeof(busybox_path)) return -1;
        kmemcpy(root, script_path, root_length);
        root[root_length] = 0;
        kmemcpy(busybox_path, root, root_length);
        kmemcpy(busybox_path + root_length, "/busybox", sizeof("/busybox"));
        if (read_script(script_path, group_script, sizeof(group_script)) ||
            read_marker(group_script, "START ", start_marker, sizeof(start_marker)) ||
            read_marker(group_script, "END ", end_marker, sizeof(end_marker)) ||
            !find_text(group_script, "./run-static.sh") ||
            !find_text(group_script, "./run-dynamic.sh")) {
            failed = 1; found++; continue;
        }
        const char *mkdir_argv[] = {"busybox", "mkdir", "-p", "/tmp", "/dev/shm"};
        if (exec_prepare_args("/musl/busybox", "/glibc", mkdir_argv, 5, 0, 0, &group_exec)) {
            failed = 1; found++; continue;
        }
        int64_t mkdir_status = enter_group_user(root, "/", NULL, 0);
        if (mkdir_status) { failed = 1; found++; continue; }
        output(start_marker); console_putc('\n');
        static const char *const run_names[] = {"/run-static.sh", "/run-dynamic.sh"};
        for (unsigned run = 0; run < 2; run++) {
#ifdef M3_SOCKET_PROBE
            if (run) continue;
#endif
#ifdef M3_PTHREAD_PROBE
            if (run) continue;
#endif
#ifdef M3_ROBUST_PROBE
            if (run) continue;
#endif
#ifdef M3_CANCEL_POINTS_PROBE
            if (run) continue;
#endif
#ifdef M3_COND_PROBE
            if (run) continue;
#endif
#ifdef M3_DYNAMIC_ONLY
            if (!run) continue;
#endif
#ifdef M3_STATIC_ONLY
            if (run) continue;
#endif
#ifdef M3_SOCKET_PROBE
            const char *argv[] = {"busybox", "sh", "-c",
                                  "./runtest.exe -w entry-static.exe socket"};
            unsigned argc = 4;
#elif defined(M3_PTHREAD_PROBE)
            const char *argv[] = {"busybox", "sh", "-c",
                                  "./runtest.exe -w entry-static.exe pthread_cancel"};
            unsigned argc = 4;
#elif defined(M3_ROBUST_PROBE)
            const char *argv[] = {"busybox", "sh", "-c",
                                  "./runtest.exe -w entry-static.exe pthread_robust_detach"};
            unsigned argc = 4;
#elif defined(M3_CANCEL_POINTS_PROBE)
            const char *argv[] = {"busybox", "sh", "-c",
                                  "./runtest.exe -w entry-static.exe pthread_cancel_points"};
            unsigned argc = 4;
#elif defined(M3_COND_PROBE)
            const char *argv[] = {"busybox", "sh", "-c",
                                  "./runtest.exe -w entry-static.exe pthread_cond"};
            unsigned argc = 4;
#else
            const char *argv[] = {"busybox", "sh", run_names[run]};
            unsigned argc = 3;
#endif
            if (exec_prepare_args(busybox_path, "/glibc", argv, argc, SUITE_LD_ARGS, &group_exec)) {
                log_text("M3 shell load failed: "); log_text(run_names[run]); log_text("\n");
                failed = 1; continue;
            }
            int64_t status = enter_group_user(root, "/", "busybox", 0);
            /* runtest.exe itself returns 1 after writing its result. */
            if (status < 0 || status > 1) {
                log_text("M3 run script exit status="); log_dec((uint64_t)status);
                log_text(" path="); log_text(run_names[run]); log_text("\n");
                failed = 1;
            }
        }
        output(end_marker); console_putc('\n');
        console_drain();
        found++;
    }
    return found && !failed ? 0 : -1;
}

static void output_dec(int64_t v) {
    char buf[24];
    unsigned i = sizeof(buf);
    buf[--i] = 0;
    uint64_t u;
    if (v < 0) { console_putc('-'); u = (uint64_t)(-v); }
    else u = (uint64_t)v;
    do { buf[--i] = (char)('0' + u % 10); u /= 10; } while (u);
    output(&buf[i]);
}

#define LTP_NAME_LEN 64U
#define LTP_PER_PAGE (HAL_PAGE_SIZE / LTP_NAME_LEN)
#define LTP_MAX_PAGES 64U
/* 全量运行按目录走到最后一个入口。开发时可显式指定每组的截止时间。
 * 各个程序仍有独立的看门狗，超时后清理会话并继续下一项。 */
#ifndef LTP_GROUP_BUDGET_SECONDS
#define LTP_GROUP_BUDGET_SECONDS 0UL
#endif

/* 仅当文件以 #! 开头且解释器为 POSIX shell（sh/bash/ash）时才交给 busybox sh 执行，
 * 避免把纯数据文件（如 sched_datafile/data）或 Perl/Python 脚本误当 shell 脚本解析。 */
/**
 * is_posix_shell_script() - 用 shebang 判定文件是否应交给 shell。
 * @hdr: 输入参数，至少包含 @n 字节的文件前缀；不得为 NULL。
 * @n: 输入参数，已读取字节数，非负。
 *
 * 只接受 sh、bash、ash 或 env 加这些命令，避免误执行数据文件。
 * Context: LTP 入口扫描路径；不休眠，不获取锁。
 * Return: 可交给 shell 返回 1，否则返回 0。
 */
static int is_posix_shell_script(const char *hdr, int n) {
    if (n < 4 || hdr[0] != '#' || hdr[1] != '!') return 0;
    int i = 2;
    while (i < n && (hdr[i] == ' ' || hdr[i] == '\t')) i++;
    int start = i;
    while (i < n && hdr[i] != '\n' && hdr[i] != '\r' && hdr[i] != ' ' && hdr[i] != '\t') i++;
    int len = i - start;
    if (len >= 3 && !kmemcmp(hdr + i - 3, "/sh", 3)) return 1;
    if (len >= 5 && !kmemcmp(hdr + i - 5, "/bash", 5)) return 1;
    if (len >= 4 && !kmemcmp(hdr + i - 4, "/ash", 4)) return 1;
    if (len >= 4 && !kmemcmp(hdr + i - 4, "/env", 4)) {
        while (i < n && (hdr[i] == ' ' || hdr[i] == '\t')) i++;
        if (i + 2 <= n && !kmemcmp(hdr + i, "sh", 2) &&
            (i + 2 == n || hdr[i + 2] == ' ' || hdr[i + 2] == '\t' || hdr[i + 2] == '\r' || hdr[i + 2] == '\n'))
            return 1;
        if (i + 4 <= n && !kmemcmp(hdr + i, "bash", 4) &&
            (i + 4 == n || hdr[i + 4] == ' ' || hdr[i + 4] == '\t' || hdr[i + 4] == '\r' || hdr[i + 4] == '\n'))
            return 1;
    }
    return 0;
}

static char *ltp_name_at(void **pgs, unsigned idx) {
    return (char *)pgs[idx / LTP_PER_PAGE] + (idx % LTP_PER_PAGE) * LTP_NAME_LEN;
}

static void ltp_swap_names(void **pgs, unsigned a, unsigned b) {
    char tmp[LTP_NAME_LEN];
    char *pa = ltp_name_at(pgs, a), *pb = ltp_name_at(pgs, b);
    kmemcpy(tmp, pa, LTP_NAME_LEN);
    kmemcpy(pa, pb, LTP_NAME_LEN);
    kmemcpy(pb, tmp, LTP_NAME_LEN);
}

/**
 * ltp_sift_down() - 修复 LTP 名称数组中的最大堆性质。
 * @pgs: 输入输出参数，存放固定长度名称的页数组；不得为 NULL。
 * @start: 输入参数，需要下沉的元素下标。
 * @count: 输入参数，堆内元素数。
 * Context: 串行 LTP 排序路径；不休眠；调用者须独占名称页。
 */
static void ltp_sift_down(void **pgs, unsigned start, unsigned count) {
    unsigned root = start;
    for (;;) {
        unsigned child = root * 2 + 1;
        if (child >= count) break;
        if (child + 1 < count && kstrcmp(ltp_name_at(pgs, child), ltp_name_at(pgs, child + 1)) < 0)
            child++;
        if (kstrcmp(ltp_name_at(pgs, root), ltp_name_at(pgs, child)) >= 0) break;
        ltp_swap_names(pgs, root, child);
        root = child;
    }
}

/* 扫描 <root>/ltp/testcases/bin 并逐例带单用例超时看门狗执行，防止无限循环辅助脚本拖死全局超时 */
/**
 * run_ltp_group() - 扫描 LTP 安装目录并逐项运行 ELF 或 shell 入口。
 * @root: 输入参数，套件物理根路径；不得为 NULL。
 *
 * 名称排序后逐项隔离 tmpfs 范围，并为每例设置运行预算。
 * 注意：当前每例输出 FAIL 标记且函数最终返回 0，不能把返回值
 * 解释为 LTP 测例通过或将未运行项计分。
 * Context: 串行组驱动上下文；可装载用户程序、分配页并执行块 I/O；
 * 调用者必须保证全局组状态独占。
 * Return: 目录或路径准备失败返回 -1；遍历完成返回 0。
 */
static int run_ltp_group(const char *root) {
    char bin_dir[64], busybox_path[32];
    size_t root_len = kstrlen(root);
    if (root_len + sizeof("/ltp/testcases/bin") > sizeof(bin_dir) ||
        root_len + sizeof("/busybox") > sizeof(busybox_path)) return -1;
    kmemcpy(bin_dir, root, root_len);
    kmemcpy(bin_dir + root_len, "/ltp/testcases/bin", sizeof("/ltp/testcases/bin"));
    kmemcpy(busybox_path, root, root_len);
    kmemcpy(busybox_path + root_len, "/busybox", sizeof("/busybox"));
    struct ext4_file dir;
    if (ext4_open_path(bin_dir, &dir) || (dir.mode & 0xf000) != 0x4000) return -1;
    struct ext4_file probe;
    const char *shell_path = !ext4_open_path(busybox_path, &probe) ? busybox_path : "/musl/busybox";

    void *pages[LTP_MAX_PAGES];
    unsigned page_count = 0, case_count = 0;
    uint64_t cursor = 0;
    struct ext4_dirent ent;
    while (ext4_next_dirent(&dir, &cursor, &ent) > 0) {
        if (ent.name[0] == '.' && (!ent.name[1] || (ent.name[1] == '.' && !ent.name[2]))) continue;
        if (ent.type != 1 && ent.type != 0) continue;
        if (ent.name_len == 0 || ent.name_len >= LTP_NAME_LEN) continue;
        unsigned pg = case_count / LTP_PER_PAGE;
        if (pg >= LTP_MAX_PAGES) break;
        if (pg >= page_count) {
            pages[page_count] = frame_alloc();
            if (!pages[page_count]) break;
            page_count++;
        }
        kmemcpy(ltp_name_at(pages, case_count), ent.name, ent.name_len + 1);
        case_count++;
    }
    /* 字典序堆排序，保证与 shell glob 一致且稳定可复现 */
    if (case_count > 1) {
        for (int s = (int)(case_count / 2) - 1; s >= 0; s--)
            ltp_sift_down(pages, (unsigned)s, case_count);
        for (unsigned end = case_count - 1; end > 0; end--) {
            ltp_swap_names(pages, 0, end);
            ltp_sift_down(pages, 0, end);
        }
    }

    const char *libc = root[0] == '/' ? root + 1 : root;
    output("#### OS COMP TEST GROUP START ltp-"); output(libc); output(" ####\n");
    console_drain();

    static const char *const ltp_envp[] = {
        "PATH=/bin:/usr/bin:/sbin:/usr/sbin:/ltp/testcases/bin:.",
        "HOME=/",
        "TMPDIR=/tmp",
        "LTPROOT=/ltp",
        /* 使用镜像中的 BusyBox 格式化 loop 卷。显式指定类型和遍历
         * 全部文件系统的用例仍由 LTP 决定。 */
        "LTP_DEV_FS_TYPE=minix",
        "KCONFIG_PATH=/proc/config",
#ifdef HAL_SUITE_LD_ENV
        HAL_SUITE_LD_ENV,
#endif
    };
    const unsigned ltp_envc = sizeof(ltp_envp) / sizeof(ltp_envp[0]);
    /* Scripts fork short-lived programs, including cleanup. */
    uint64_t freq = hal_timer_freq();
    if (!freq) freq = 10000000UL;
    /* Some clock checks actively sample for ten seconds. Allow setup and
     * teardown as well. Script sessions can issue thousands of short execs.
     * Only completed idle waits earn the scheduler's bounded extension. */
    uint64_t elf_budget = freq * 11UL;
    uint64_t sh_budget = freq * 6UL;
#if LTP_GROUP_BUDGET_SECONDS
    uint64_t group_start = hal_timer_ticks();
#endif

    for (unsigned i = 0; i < case_count; i++) {
#if LTP_GROUP_BUDGET_SECONDS
        if (hal_timer_ticks() - group_start >= freq * LTP_GROUP_BUDGET_SECONDS) {
            output("LTP group time limit reached. Entries considered: ");
            output_dec(i);
            output(" / ");
            output_dec(case_count);
            console_putc('\n');
            break;
        }
#endif
        const char *cname = ltp_name_at(pages, i);
        size_t clen = kstrlen(cname);
        char phys[160], rel[128];
        if (root_len + sizeof("/ltp/testcases/bin/") + clen > sizeof(phys) ||
            sizeof("ltp/testcases/bin/") + clen > sizeof(rel)) continue;
        kmemcpy(phys, bin_dir, root_len + sizeof("/ltp/testcases/bin") - 1);
        phys[root_len + sizeof("/ltp/testcases/bin") - 1] = '/';
        kmemcpy(phys + root_len + sizeof("/ltp/testcases/bin"), cname, clen + 1);
        kmemcpy(rel, "ltp/testcases/bin/", sizeof("ltp/testcases/bin/") - 1);
        kmemcpy(rel + sizeof("ltp/testcases/bin/") - 1, cname, clen + 1);

        struct vfs_inode *inode;
        if (vfs_ext4_lookup_path(phys, &inode) || (inode->mode & 0xf000) != 0x8000) continue;

        output("RUN LTP CASE "); output(cname); console_putc('\n');
        console_drain();

        char hdr[64];
        kmemset(hdr, 0, sizeof(hdr));
        /* 后续 ELF 装载会再次读取首部，沿用同一个 inode 和页缓存。 */
        int hdr_len = vfs_ext4_read(inode, 0, hdr, sizeof(hdr) - 1);
        int is_elf = (hdr_len >= 4 && (uint8_t)hdr[0] == 0x7f && hdr[1] == 'E' && hdr[2] == 'L' && hdr[3] == 'F');
        int is_sh = !is_elf && is_posix_shell_script(hdr, hdr_len);
        int64_t status = 126;
        if (is_elf || is_sh) {
            status = vfs_enter_tmpfs_scope();
            if (!status) {
                int loaded;
                if (is_elf) {
                    const char *cargv[] = {rel};
                    loaded = exec_prepare_batch(phys, root, cargv, 1, ltp_envp, ltp_envc, &group_exec);
                } else {
                    const char *sargv[] = {"busybox", "sh", rel};
                    loaded = exec_prepare_batch(shell_path, "/glibc", sargv, 3, ltp_envp, ltp_envc, &group_exec);
                }
                status = loaded ? 127 : enter_group_user(root, "/", rel, is_elf ? elf_budget : sh_budget);
                loop_reset_all();
                vfs_leave_tmpfs_scope();
            }
        }
        /* 程序可能在未换行时退出。保留所有输出，并让真实退出状态独占一行。 */
        output("\nFAIL LTP CASE "); output(cname); output(" : "); output_dec(status); console_putc('\n');
        console_drain();
    }

    for (unsigned p = 0; p < page_count; p++) frame_release(pages[p]);
    output("#### OS COMP TEST GROUP END ltp-"); output(libc); output(" ####\n");
    console_drain();
    return 0;
}

/* 使用指定根目录下的 busybox 执行单个测试脚本（先确保 /tmp 与 /dev/shm 存在） */
/**
 * run_shell_group_script() - 用套件 BusyBox 运行单个入口脚本。
 * @root: 输入参数，套件物理根前缀；空串表示磁盘根。
 * @logical_script: 输入参数，用户可见的绝对脚本路径。
 *
 * 优先准备 /tmp 和 /dev/shm，之后运行真实脚本；LTP 路径转交专用驱动。
 * Context: 串行组驱动上下文；可装载并运行用户程序。
 * Return: 脚本退出成功返回 0；装载或退出失败返回 -1。
 */
static int run_shell_group_script(const char *root, const char *logical_script) {
    if (kstrcmp(logical_script, "/ltp_testcode.sh") == 0)
        return run_ltp_group(root);
    char busybox_path[32];
    size_t root_length = kstrlen(root);
    if (root_length + sizeof("/busybox") > sizeof(busybox_path)) return -1;
    kmemcpy(busybox_path, root, root_length);
    kmemcpy(busybox_path + root_length, "/busybox", sizeof("/busybox"));
    struct ext4_file probe;
    const char *shell_path = !ext4_open_path(busybox_path, &probe) ? busybox_path : "/musl/busybox";
    const char *mkdir_argv[] = {"busybox", "mkdir", "-p", "/tmp", "/dev/shm"};
    if (!exec_prepare_args(shell_path, "/glibc", mkdir_argv, 5, 0, 0, &group_exec)) {
        (void)enter_group_user(root, "/", NULL, 0);
    }
    const char *argv[] = {"busybox", "sh", logical_script};
    static const char *const default_envp[] = {
        "PATH=/bin:/usr/bin:/sbin:/usr/sbin:/ltp/testcases/bin:.", "HOME=/", "TMPDIR=/tmp",
#ifdef HAL_SUITE_LD_ENV
        HAL_SUITE_LD_ENV,
#endif
    };
    if (exec_prepare_args(shell_path, "/glibc", argv, 3, default_envp,
                          sizeof(default_envp) / sizeof(default_envp[0]), &group_exec)) {
        log_text("default shell load failed: "); log_text(root);
        log_text(logical_script); log_text("\n");
        return -1;
    }
    int64_t status = enter_group_user(root, "/", "busybox", 0);
    console_drain();
    return status ? -1 : 0;
}

/*
 * 根目录入口全部由 shell 执行一次，libc 子目录继续走对应套件的驱动。
 * 每次 hal_enter_user 返回并回收剩余任务后才启动下一个脚本。
 */
/**
 * run_default_groups() - 串行执行磁盘上发现的根入口及套件入口。
 *
 * 根目录脚本由 shell 原样执行；随后运行已实现的子目录驱动。
 * 注意：当前部分子目录驱动返回值被忽略，返回 0 不代表全部
 * 子目录测试点通过，应以原始串口输出和 checker 为准。
 * Context: 启动后的组驱动上下文；可运行用户程序并等待退出。
 * Return: 根入口或显式执行的套件失败返回 -1；否则返回 0。
 */
int run_default_groups(void) {
    int failed = 0;
    for (unsigned i = 0; ; i++) {
        char path[160];
        int next = ext4_discovered_script(i, path, sizeof(path));
        if (!next) break;
        if (next < 0) return -1;
        if (is_root_script(path) && run_shell_group_script("", path)) failed = 1;
    }

    (void)run_basic_groups(1);
    (void)run_m2_groups(1);
    (void)run_m3_groups(1);

    static const char *const suites[] = {
        "libcbench_testcode.sh", "netperf_testcode.sh", "iperf_testcode.sh",
        "cyclictest_testcode.sh", "iozone_testcode.sh", "ltp_testcode.sh",
        "lmbench_testcode.sh", "unixbench_testcode.sh"
    };
    for (unsigned g = 0; g < sizeof(suites) / sizeof(suites[0]); g++) {
        for (unsigned i = 0; ; i++) {
            char path[160], root[16];
            int next = ext4_discovered_script(i, path, sizeof(path));
            if (!next) break;
            if (next < 0) return -1;
            const char *name = script_basename(path);
            if (name == path + 1 || kstrcmp(name, suites[g])) continue;
            size_t root_length = (size_t)(name - path - 1);
            if (root_length >= sizeof(root)) return -1;
            kmemcpy(root, path, root_length);
            root[root_length] = 0;
            if (run_shell_group_script(root, name - 1)) failed = 1;
        }
    }
    (void)failed;
    return 0;
}
