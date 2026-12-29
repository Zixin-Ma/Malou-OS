/*
 * Linux 通用错误码定义（RISC-V64 UAPI 兼容）。
 * 系统调用实现中返回负值（如 -EINVAL、-EBADF）表示对应错误。
 */
#ifndef KERNEL_ERRNO_H
#define KERNEL_ERRNO_H

#define EPERM        1   /* 操作不允许 */
#define ENOENT       2   /* 文件或目录不存在 */
#define ESRCH        3   /* 进程不存在 */
#define EINTR        4   /* 系统调用被信号中断 */
#define EIO          5   /* I/O 错误 */
#define ENXIO        6   /* 设备或地址不存在 */
#define E2BIG        7   /* 参数列表过长 */
#define ENOEXEC      8   /* 可执行文件格式错误 */
#define EBADF        9   /* 文件描述符无效 */
#define ECHILD      10   /* 无子进程 */
#define EAGAIN      11   /* 资源暂时不可用 */
#define EWOULDBLOCK EAGAIN
#define ENOMEM      12   /* 内存不足 */
#define EACCES      13   /* 权限不足 */
#define EFAULT      14   /* 用户地址无效 */
#define ENOTBLK     15   /* 需要块设备 */
#define EBUSY       16   /* 设备或资源忙 */
#define EEXIST      17   /* 文件已存在 */
#define EXDEV       18   /* 跨设备链接 */
#define ENODEV      19   /* 设备不存在 */
#define ENOTDIR     20   /* 非目录 */
#define EISDIR      21   /* 是目录 */
#define EINVAL      22   /* 无效参数 */
#define ENFILE      23   /* 系统打开文件数已达上限 */
#define EMFILE      24   /* 进程打开文件数已达上限 */
#define ENOTTY      25   /* 不适当的 ioctl 操作 */
#define ETXTBSY     26   /* 可执行文件正在使用 */
#define EFBIG       27   /* 文件过大 */
#define ENOSPC      28   /* 设备无剩余空间 */
#define ESPIPE      29   /* 非法 seek */
#define EROFS       30   /* 只读文件系统 */
#define EMLINK      31   /* 硬链接数达到上限 */
#define EPIPE       32   /* 管道破裂 */
#define ERANGE      34   /* 结果超出范围 */
#define EDEADLK     35   /* 进程记录锁形成等待环 */
#define ENAMETOOLONG 36  /* 路径名过长 */
#define ENOLCK      37   /* 无可用记录锁 */
#define ENOSYS      38   /* 系统调用未实现 */
#define ENOTEMPTY   39   /* 目录非空 */
#define ELOOP       40   /* 符号链接层数过多 */
#define ENOMSG      42   /* 无所需类型消息 */
#define EIDRM       43   /* 标识符已被移除 */
#define ENODATA     61   /* 无可用数据/扩展属性 */
#define ENOTSOCK    88   /* 描述符不指向套接字 */
#define EDESTADDRREQ 89  /* 缺少目的地址 */
#define EMSGSIZE    90   /* 报文过长 */
#define EPROTOTYPE  91   /* 套接字类型不匹配 */
#define ENOPROTOOPT 92   /* 未知协议选项 */
#define EPROTONOSUPPORT 93 /* 不支持该协议 */
#define ESOCKTNOSUPPORT 94 /* 不支持该套接字类型 */
#define EOPNOTSUPP  95   /* 操作不支持 */
#define EAFNOSUPPORT 97  /* 地址族不支持 */
#define EADDRINUSE  98   /* 地址已被占用 */
#define EADDRNOTAVAIL 99 /* 无法分配请求的地址 */
#define ECONNRESET 104   /* 对端重置连接 */
#define ENOBUFS    105   /* 缓冲区不足 */
#define EISCONN    106   /* 套接字已连接 */
#define ENOTCONN   107   /* 套接字未连接 */
#define ETIMEDOUT  110   /* 连接或操作超时 */
#define ECONNREFUSED 111 /* 连接被拒绝 */
#define EOVERFLOW  75    /* 值过大无法存入目标类型 */
#define EINPROGRESS 115  /* 操作正在进行中 */
#define ESTALE     116   /* 过期文件句柄 */

#endif
