#include "asm-layout.h"
.section .text

.globl hal_enter_user
hal_enter_user:
    la.local $t0, kernel_context
    st.d $ra, $t0, 8
    st.d $tp, $t0, 16
    st.d $sp, $t0, 24
    .irp n,22,23,24,25,26,27,28,29,30,31
        st.d $r\n, $t0, 8*\n
    .endr
    .irp n,24,25,26,27,28,29,30,31
        fst.d $f\n, $t0, 256+8*(\n-24)
    .endr
    movfcsr2gr $t1, $fcsr0
    st.w $t1, $t0, 320
    addi.d $sp, $a2, -LA_FRAME_SIZE
    move $t0, $sp
    li.w $t1, LA_FRAME_SIZE/8
1:  st.d $zero, $t0, 0
    addi.d $t0, $t0, 8
    addi.d $t1, $t1, -1
    bnez $t1, 1b
    st.d $a0, $sp, 256
    st.d $a1, $sp, 24
    li.w $t0, 7
    st.d $t0, $sp, 264
    b return_to_user

.globl hal_leave_user
hal_leave_user:
    csrwr $zero, 0x41
    li.w $t1, 1
    csrwr $t1, 0x44
    la.local $t0, kernel_context
    ld.d $ra, $t0, 8
    ld.d $tp, $t0, 16
    ld.d $sp, $t0, 24
    .irp n,22,23,24,25,26,27,28,29,30,31
        ld.d $r\n, $t0, 8*\n
    .endr
    .irp n,24,25,26,27,28,29,30,31
        fld.d $f\n, $t0, 256+8*(\n-24)
    .endr
    ld.w $t1, $t0, 320
    movgr2fcsr $fcsr0, $t1
    jr $ra

.balign 4096
.globl la_exception
la_exception:
    csrwr $t0, 0x31
    csrrd $t0, 1
    andi $t0, $t0, 3
    beqz $t0, la_kernel_fault
    csrwr $sp, 0x30
    addi.d $sp, $sp, -LA_FRAME_SIZE
    .irp n,0,1,2,4,5,6,7,8,9,10,11,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
        st.d $r\n, $sp, 8*\n
    .endr
    csrrd $t0, 0x30
    st.d $t0, $sp, 24
    csrrd $t0, 0x31
    st.d $t0, $sp, 96
    csrrd $t0, 6
    st.d $t0, $sp, 256
    csrrd $t0, 1
    st.d $t0, $sp, 264
    csrrd $t0, 5
    st.d $t0, $sp, 272
    csrrd $t0, 7
    st.d $t0, $sp, 280
    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
        fst.d $f\n, $sp, 288+8*\n
    .endr
    movfcsr2gr $t0, $fcsr0
    st.d $t0, $sp, 544
    .irp n,0,1,2,3,4,5,6,7
        movcf2gr $t0, $fcc\n
        st.b $t0, $sp, 552+\n
    .endr
    bl task_enter_kernel
    move $a0, $sp
    bl user_trap
    move $sp, $a0
    bl task_leave_kernel
return_to_user:
    ld.d $t0, $sp, 256
    csrwr $t0, 6
    ld.d $t0, $sp, 264
    csrwr $t0, 1
    ld.d $t0, $sp, 544
    movgr2fcsr $fcsr0, $t0
    .irp n,0,1,2,3,4,5,6,7
        ld.bu $t0, $sp, 552+\n
        movgr2cf $fcc\n, $t0
    .endr
    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
        fld.d $f\n, $sp, 288+8*\n
    .endr
    addi.d $t0, $sp, LA_FRAME_SIZE
    csrwr $t0, 0x30
    .irp n,1,2,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
        ld.d $r\n, $sp, 8*\n
    .endr
    ld.d $sp, $sp, 24
    ertn

/* TLB 重填异常在直接地址模式运行。沿物理地址遍历页表，
   成对装入相邻的偶数页和奇数页，包括无效页表项。 */
.balign 4096
.globl la_refill
la_refill:
    csrwr $t0, 0x8b
    csrwr $t1, 0x32
    csrrd $t1, 0x89
    srli.d $t0, $t1, 38
    bnez $t0, 2f
    csrrd $t0, 0x19
    beqz $t0, 2f
    .irp shift,30,21
        csrrd $t1, 0x89
        bstrpick.d $t1, $t1, \shift+8, \shift
        alsl.d $t0, $t1, $t0, 3
        ld.d $t0, $t0, 0
        beqz $t0, 2f
    .endr
    csrrd $t1, 0x89
    bstrpick.d $t1, $t1, 20, 13
    alsl.d $t0, $t1, $t0, 4
    ld.d $t1, $t0, 0
    csrwr $t1, 0x8c
    ld.d $t1, $t0, 8
    csrwr $t1, 0x8d
    b 3f
2:  csrwr $zero, 0x8c
    csrwr $zero, 0x8d
3:  li.w $t0, 12
    li.w $t1, 63
    csrxchg $t0, $t1, 0x8e
    tlbfill
    csrrd $t1, 0x32
    csrrd $t0, 0x8b
    ertn

.section .bss
.balign 16
kernel_context:
    .space 336
