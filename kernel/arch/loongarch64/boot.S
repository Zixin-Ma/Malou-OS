.section .text.init,"ax"
.globl _start
_start:
    # MMIO 使用无缓存窗口，内核使用一致性缓存窗口，两者仅允许 PLV0 访问。
    li.d $t0, 0x8000000000000001
    csrwr $t0, 0x180
    li.d $t0, 0x9000000000000011
    csrwr $t0, 0x181
    li.w $t0, 0xb0
    csrwr $t0, 0
    li.w $t0, 1
    csrwr $t0, 2
    la.local $sp, boot_stack_top
    csrrd $a0, 0x20
    # QEMU virt 直接启动 ELF 时将设备树放在物理地址 1 MiB。
    li.d $a1, 0x9000000000100000
    bl kernel_main
1:  idle 0
    b 1b

.section .bss
.balign 16
boot_stack:
    .space 65536
boot_stack_top:
