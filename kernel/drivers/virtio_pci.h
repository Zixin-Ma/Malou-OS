/*
 * VirtIO PCI transport 寄存器窗口接口。驱动在设备发现后取得窗口，
 * 使用者必须在设备及映射有效期间访问；此头文件不持有共享状态。
 */
#ifndef VIRTIO_PCI_H
#define VIRTIO_PCI_H
#include <stdint.h>
/**
 * struct virtio_pci_regs - 已映射的 VirtIO PCI 能力窗口。
 * @common: 通用配置寄存器的内核虚拟地址，0 表示未找到。
 * @device: 设备专用配置寄存器的内核虚拟地址，0 表示未找到。
 * @notify: 队列通知寄存器的内核虚拟地址，0 表示未找到。
 * @isr: 中断状态寄存器的内核虚拟地址，0 表示未找到。
 * @multiplier: 通知偏移乘数，单位为字节；由 PCI 能力结构提供。
 *
 * 窗口由设备映射持有，调用者不释放这些地址；并发访问必须遵循
 * 相应 VirtIO 队列的同步纪律。
 */
struct virtio_pci_regs {
    uintptr_t common, device, notify, isr;
    uint32_t multiplier;
};
int virtio_pci_block(unsigned slot, struct virtio_pci_regs *regs);
#endif
