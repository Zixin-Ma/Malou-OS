.section .text.init
.globl _start
_start:
  la sp, boot_stack_top
  call kernel_main
1: wfi
  j 1b

.section .bss
.align 12
boot_stack:
  .space 16384
boot_stack_top:
