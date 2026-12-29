/* 单个 RV64 串口终端。调度器和系统调用在同一启动核上串行访问。 */
#include "syscall_internal.h"

/* Linux asm-generic UAPI，RV64 使用 19 个控制字符的内核 termios。 */
enum { VINTR = 0, VQUIT, VERASE, VKILL, VEOF, VTIME, VMIN, VSUSP = 10 };
enum { INLCR = 000100, IGNCR = 000200, ICRNL = 000400 };
enum { OPOST = 1, ONLCR = 4 };
enum { ISIG = 1, ICANON = 2, ECHO = 010, ECHOE = 020, ECHOK = 040 };
struct tty_settings {
    uint32_t input, output, control, local;
    uint8_t line, cc[19];
};
_Static_assert(sizeof(struct tty_settings) == 36, "RV64 termios ABI");
static struct tty_settings settings = {
    .input = ICRNL, .output = OPOST | ONLCR, .control = 0000277, /* B38400 | CS8 | CREAD */
    .local = ISIG | ICANON | ECHO | ECHOE | ECHOK,
    .cc = { [VINTR] = 3, [VQUIT] = 28, [VERASE] = 127, [VKILL] = 21,
            [VEOF] = 4, [VMIN] = 1, [VSUSP] = 26 }
};
static uint16_t winsize[4] = {24, 80, 0, 0};
static uint32_t foreground;
struct wait_queue_head terminal_readers = { LIST_HEAD_INIT(terminal_readers.head) };

/* 单个有界输入环。前 ready 个位置可读，其余为尚未提交的规范行。
 * EOF 单独占一个位置，空行的 Ctrl-D 只让一次 read 返回 0。 */
enum { CAPACITY = 1024, END_OF_INPUT = 256 };
static uint16_t input[CAPACITY];
static unsigned head, used, ready;

static void flush_input(void) {
    head = used = ready = 0;
}

static unsigned position(unsigned i) {
    return (head + i) % CAPACITY;
}

void terminal_putc(char c) {
    if (c == '\n' && (settings.output & (OPOST | ONLCR)) == (OPOST | ONLCR))
        console_putc('\r');
    console_putc(c);
}

static uint32_t fg_group(void) {
    return foreground ? foreground : initial_task.pgid;
}

static void signal_foreground(int sig) {
    uint32_t group = fg_group();
    for (unsigned i = 0; i < task_high_water; i++) {
        struct task *t = task_at(i);
        if (t->state != TASK_UNUSED && t->state < TASK_ZOMBIE && !t->is_thread &&
            t->sid == initial_task.sid && t->pgid == group)
            deliver_process_signal(t, sig);
    }
}

static void erase_char(void) {
    if (used == ready) return;
    while (--used > ready && (input[position(used)] & 0xc0) == 0x80) {}
    if ((settings.local & (ECHO | ECHOE)) == (ECHO | ECHOE)) {
        console_putc('\b');
        console_putc(' ');
        console_putc('\b');
    }
}

static void receive(uint8_t c) {
    if (c == '\r') {
        if (settings.input & IGNCR) return;
        if (settings.input & ICRNL) c = '\n';
    } else if (c == '\n' && (settings.input & INLCR)) c = '\r';

    if ((settings.local & ISIG) && c) {
        int sig = c == settings.cc[VINTR] ? 2 : c == settings.cc[VQUIT] ? 3 :
                  c == settings.cc[VSUSP] ? 20 : 0;
        if (sig) {
            flush_input();
            if (settings.local & ECHO) {
                console_putc('^');
                console_putc((char)(c + '@'));
                terminal_putc('\n');
            }
            signal_foreground(sig);
            return;
        }
    }
    if (settings.local & ICANON) {
        if (c && (c == settings.cc[VERASE] || c == '\b')) {
            erase_char();
            return;
        }
        if (c && c == settings.cc[VKILL]) {
            while (used > ready) erase_char();
            return;
        }
        if (c && c == settings.cc[VEOF]) {
            if (used < CAPACITY) {
                input[position(used++)] = END_OF_INPUT;
                ready = used;
            }
            return;
        }
        if (used == CAPACITY - 1 && c != '\n') return;
    }
    if (used == CAPACITY) return;
    input[position(used++)] = c;
    if (!(settings.local & ICANON) || c == '\n') ready = used;
    if (settings.local & ECHO) terminal_putc((char)c);
}

/* 调度器在空闲时睡到下一次定时器中断，最长每 4 ms 检查一次 UART。
 * 有未读行时仍接收控制字符，使 Ctrl-C 能打断正在运行的前台程序。 */
uint64_t terminal_tick(uint64_t now) {
    unsigned before = ready;
    for (unsigned i = 0; i < 64; i++) {
        int c = console_try_getc();
        if (c < 0) break;
        receive((uint8_t)c);
    }
    if (ready && ready != before) {
        wq_wake_all(&terminal_readers);
        wake_pollers();
    }
    return now + hal_timer_freq() / 250;
}

uint16_t terminal_poll(struct open_file *file, uint16_t events) {
    (void)file;
    return ready ? events & 0x41U : 0;
}

int64_t terminal_read(uint64_t address, uint64_t count) {
    if (!count) return 0;
    if (count > INT64_MAX || address + count < address) return -EINVAL;
    if (!ready) {
        if (!(settings.local & ICANON) && !settings.cc[VMIN]) return 0;
        return -EAGAIN;
    }
    /* 先收集一个读请求，等用户拷贝成功后再消费环内数据。 */
    uint8_t data[CAPACITY];
    unsigned n = 0, consumed = 0;
    while (consumed < ready) {
        uint16_t c = input[position(consumed)];
        if (c == END_OF_INPUT) {
            consumed++;
            break;
        }
        if (n == count) break;
        data[n++] = (uint8_t)c;
        consumed++;
        if ((settings.local & ICANON) && c == '\n') break;
    }
    if (n && copy_user_out(address, data, n)) return -EFAULT;
    head = position(consumed);
    used -= consumed;
    ready -= consumed;
    return (int64_t)n;
}

int64_t terminal_ioctl(unsigned request, uint64_t arg) {
    switch (request) {
    case 0x5401: /* TCGETS */
        return copy_user_out(arg, &settings, sizeof(settings));
    case 0x5402: case 0x5403: case 0x5404: { /* TCSETS, TCSETSW, TCSETSF */
        struct tty_settings next;
        if (copy_user_in(&next, arg, sizeof(next))) return -EFAULT;
        if (next.line || (!(next.local & ICANON) &&
            (next.cc[VTIME] || next.cc[VMIN] > 1))) return -EINVAL;
        if (request != 0x5402) console_drain();
        if (request == 0x5404) flush_input();
        settings = next;
        if (ready < used && !(settings.local & ICANON)) {
            ready = used;
            wq_wake_all(&terminal_readers);
            wake_pollers();
        }
        return 0;
    }
    case 0x540f: { /* TIOCGPGRP */
        uint32_t group = fg_group();
        return copy_user_out(arg, &group, sizeof(group));
    }
    case 0x5410: { /* TIOCSPGRP */
        int32_t group;
        if (copy_user_in(&group, arg, sizeof(group))) return -EFAULT;
        if (group <= 0) return -EINVAL;
        if (current->sid != initial_task.sid) return -ENOTTY;
        for (unsigned i = 0; i < task_high_water; i++) {
            struct task *t = task_at(i);
            if (t->state != TASK_UNUSED && t->state < TASK_ZOMBIE &&
                t->sid == current->sid && t->pgid == (uint32_t)group) {
                foreground = (uint32_t)group;
                return 0;
            }
        }
        return -EPERM;
    }
    case 0x5413: /* TIOCGWINSZ */
        return copy_user_out(arg, winsize, sizeof(winsize));
    case 0x5414: { /* TIOCSWINSZ */
        uint16_t size[4];
        if (copy_user_in(size, arg, sizeof(size))) return -EFAULT;
        if (kmemcmp(size, winsize, sizeof(size))) {
            kmemcpy(winsize, size, sizeof(size));
            signal_foreground(28);
        }
        return 0;
    }
    case 0x541b: { /* FIONREAD */
        uint32_t bytes = 0;
        for (unsigned i = 0; i < ready; i++)
            if (input[position(i)] != END_OF_INPUT) bytes++;
        return copy_user_out(arg, &bytes, sizeof(bytes));
    }
    default: return -ENOTTY;
    }
}
