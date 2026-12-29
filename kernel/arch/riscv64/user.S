.section .text
.align 2
.globl supervisor_timer_entry
supervisor_timer_entry:
  csrrw t0, sscratch, t0
  li t0, 32
  csrc sie, t0
  csrrw t0, sscratch, t0
  sret

.align 2
.globl hal_enter_user
hal_enter_user:
  la t0, user_kernel_context
  sd ra, 0(t0)
  sd sp, 8(t0)
  sd gp, 16(t0)
  sd tp, 24(t0)
  sd s0, 32(t0)
  sd s1, 40(t0)
  sd s2, 48(t0)
  sd s3, 56(t0)
  sd s4, 64(t0)
  sd s5, 72(t0)
  sd s6, 80(t0)
  sd s7, 88(t0)
  sd s8, 96(t0)
  sd s9, 104(t0)
  sd s10, 112(t0)
  sd s11, 120(t0)
  csrr t1, sstatus
  sd t1, 232(t0)
  csrw sscratch, a2
  csrw sepc, a0
  csrr t0, sstatus
  li t1, ~((1 << 8) | 0x6000)
  and t0, t0, t1
  ori t0, t0, (1 << 5)
  csrw sstatus, t0
  mv sp, a1
  # This entry has no dynamic linker finalizer to register in a0.
  li a0, 0
  sret

.align 2
.globl hal_leave_user
hal_leave_user:
  la t0, user_kernel_context
  ld t1, 232(t0)
  csrw sscratch, zero
  csrw sstatus, t1
  ld ra, 0(t0)
  ld sp, 8(t0)
  ld gp, 16(t0)
  ld tp, 24(t0)
  ld s0, 32(t0)
  ld s1, 40(t0)
  ld s2, 48(t0)
  ld s3, 56(t0)
  ld s4, 64(t0)
  ld s5, 72(t0)
  ld s6, 80(t0)
  ld s7, 88(t0)
  ld s8, 96(t0)
  ld s9, 104(t0)
  ld s10, 112(t0)
  ld s11, 120(t0)
  ret

.align 2
.globl user_trap_entry
user_trap_entry:
  csrrw sp, sscratch, sp
  beqz sp, supervisor_trap_failure
  addi sp, sp, -560
  sd zero, 0(sp)
  sd ra, 8(sp)
  sd gp, 24(sp)
  sd tp, 32(sp)
  sd t0, 40(sp)
  sd t1, 48(sp)
  sd t2, 56(sp)
  sd s0, 64(sp)
  sd s1, 72(sp)
  sd a0, 80(sp)
  sd a1, 88(sp)
  sd a2, 96(sp)
  sd a3, 104(sp)
  sd a4, 112(sp)
  sd a5, 120(sp)
  sd a6, 128(sp)
  sd a7, 136(sp)
  sd s2, 144(sp)
  sd s3, 152(sp)
  sd s4, 160(sp)
  sd s5, 168(sp)
  sd s6, 176(sp)
  sd s7, 184(sp)
  sd s8, 192(sp)
  sd s9, 200(sp)
  sd s10, 208(sp)
  sd s11, 216(sp)
  sd t3, 224(sp)
  sd t4, 232(sp)
  sd t5, 240(sp)
  sd t6, 248(sp)
  csrr t0, sscratch
  sd t0, 16(sp)
  csrw sscratch, zero
  csrr t0, sepc
  sd t0, 256(sp)
  csrr t0, sstatus
  sd t0, 264(sp)
  csrr t0, scause
  sd t0, 272(sp)
  csrr t0, stval
  sd t0, 280(sp)
  call task_enter_kernel
  mv a0, sp
  call user_trap
  mv sp, a0
  call task_leave_kernel
  ld t0, 256(sp)
  csrw sepc, t0
  ld t0, 264(sp)
  csrw sstatus, t0
  ld ra, 8(sp)
  ld gp, 24(sp)
  ld tp, 32(sp)
  ld t1, 48(sp)
  ld t2, 56(sp)
  ld s0, 64(sp)
  ld s1, 72(sp)
  ld a0, 80(sp)
  ld a1, 88(sp)
  ld a2, 96(sp)
  ld a3, 104(sp)
  ld a4, 112(sp)
  ld a5, 120(sp)
  ld a6, 128(sp)
  ld a7, 136(sp)
  ld s2, 144(sp)
  ld s3, 152(sp)
  ld s4, 160(sp)
  ld s5, 168(sp)
  ld s6, 176(sp)
  ld s7, 184(sp)
  ld s8, 192(sp)
  ld s9, 200(sp)
  ld s10, 208(sp)
  ld s11, 216(sp)
  ld t3, 224(sp)
  ld t4, 232(sp)
  ld t5, 240(sp)
  ld t6, 248(sp)
  addi t0, sp, 560
  csrw sscratch, t0
  ld t0, 40(sp)
  ld sp, 16(sp)
  sret

supervisor_trap_failure:
  csrrw sp, sscratch, sp
  addi sp, sp, -160
  sd ra, 0(sp)
  sd t0, 8(sp)
  sd t1, 16(sp)
  sd t2, 24(sp)
  sd t3, 32(sp)
  sd t4, 40(sp)
  sd t5, 48(sp)
  sd t6, 56(sp)
  sd a0, 64(sp)
  sd a1, 72(sp)
  sd a2, 80(sp)
  sd a3, 88(sp)
  sd a4, 96(sp)
  sd a5, 104(sp)
  sd a6, 112(sp)
  sd a7, 120(sp)
  csrr t0, sepc
  sd t0, 128(sp)
  csrr t1, sstatus
  sd t1, 136(sp)
  csrr a0, scause
  mv a1, t0
  csrr a2, stval
  addi a3, sp, 128
  call supervisor_trap_handle
  beqz a0, .Lsupervisor_fatal
  ld t0, 128(sp)
  csrw sepc, t0
  ld t1, 136(sp)
  csrw sstatus, t1
  ld ra, 0(sp)
  ld t0, 8(sp)
  ld t1, 16(sp)
  ld t2, 24(sp)
  ld t3, 32(sp)
  ld t4, 40(sp)
  ld t5, 48(sp)
  ld t6, 56(sp)
  ld a0, 64(sp)
  ld a1, 72(sp)
  ld a2, 80(sp)
  ld a3, 88(sp)
  ld a4, 96(sp)
  ld a5, 104(sp)
  ld a6, 112(sp)
  ld a7, 120(sp)
  addi sp, sp, 160
  sret
.Lsupervisor_fatal:
  call kernel_fault
1: wfi
  j 1b

.macro ex_op fixup, insn:vararg
9998:
  \insn
  .pushsection .ex_table, "a"
  .align 3
  .quad 9998b, \fixup
  .popsection
.endm

.align 2
.globl hal_copy_user_raw
hal_copy_user_raw:
  li t5, (1 << 18)
  csrs sstatus, t5
  li t0, 8
  bltu a2, t0, .Lcopy_bytes
  xor t1, a0, a1
  andi t1, t1, 7
  bnez t1, .Lcopy_bytes
  /* Equal alignment: peel at most seven bytes. */
.Lcopy_align:
  andi t1, a0, 7
  beqz t1, .Lcopy_bulk
  ex_op .Lcopy_fault, lbu t2, 0(a1)
  ex_op .Lcopy_fault, sb t2, 0(a0)
  addi a0, a0, 1
  addi a1, a1, 1
  addi a2, a2, -1
  j .Lcopy_align
.Lcopy_bulk:
  li t0, 64
  bltu a2, t0, .Lcopy_tail
  /* Page-indexed translation caches can evict the opposite operand on
     every access. Pick the grouped loop once for likely conflicts in a
     direct-mapped cache of 64 or more power-of-two entries. Require both
     operands to be 64-byte aligned, keeping every group inside one page. */
  xor t1, a0, a1
  srli t1, t1, 12
  or t2, a0, a1
  or t1, t1, t2
  andi t1, t1, 63
  beqz t1, .Lcopy_alias_loop
.Lcopy_bulk_loop:
  ex_op .Lcopy_fault, ld t2, 0(a1)
  ex_op .Lcopy_fault, sd t2, 0(a0)
  ex_op .Lcopy_fault, ld t2, 8(a1)
  ex_op .Lcopy_fault, sd t2, 8(a0)
  ex_op .Lcopy_fault, ld t2, 16(a1)
  ex_op .Lcopy_fault, sd t2, 16(a0)
  ex_op .Lcopy_fault, ld t2, 24(a1)
  ex_op .Lcopy_fault, sd t2, 24(a0)
  ex_op .Lcopy_fault, ld t2, 32(a1)
  ex_op .Lcopy_fault, sd t2, 32(a0)
  ex_op .Lcopy_fault, ld t2, 40(a1)
  ex_op .Lcopy_fault, sd t2, 40(a0)
  ex_op .Lcopy_fault, ld t2, 48(a1)
  ex_op .Lcopy_fault, sd t2, 48(a0)
  ex_op .Lcopy_fault, ld t2, 56(a1)
  ex_op .Lcopy_fault, sd t2, 56(a0)
  addi a0, a0, 64
  addi a1, a1, 64
  addi a2, a2, -64
  bgeu a2, t0, .Lcopy_bulk_loop
.Lcopy_tail:
  li t0, 8
  bltu a2, t0, .Lcopy_bytes
.Lcopy_words:
  ex_op .Lcopy_fault, ld t2, 0(a1)
  ex_op .Lcopy_fault, sd t2, 0(a0)
  addi a0, a0, 8
  addi a1, a1, 8
  addi a2, a2, -8
  bgeu a2, t0, .Lcopy_words
.Lcopy_bytes:
  beqz a2, .Lcopy_done
.Lcopy_byte_loop:
  ex_op .Lcopy_fault, lbu t2, 0(a1)
  ex_op .Lcopy_fault, sb t2, 0(a0)
  addi a0, a0, 1
  addi a1, a1, 1
  addi a2, a2, -1
  bnez a2, .Lcopy_byte_loop
.Lcopy_done:
  csrc sstatus, t5
  li a0, 0
  ret
.Lcopy_fault:
  csrc sstatus, t5
  li a0, -14
  ret

  /* Load and then store one complete block. Keep the same ascending
     store order and a fixup on each access, including page-fault retries. */
.Lcopy_alias_loop:
  ex_op .Lcopy_fault, ld a3, 0(a1)
  ex_op .Lcopy_fault, ld a4, 8(a1)
  ex_op .Lcopy_fault, ld a5, 16(a1)
  ex_op .Lcopy_fault, ld a6, 24(a1)
  ex_op .Lcopy_fault, ld a7, 32(a1)
  ex_op .Lcopy_fault, ld t1, 40(a1)
  ex_op .Lcopy_fault, ld t2, 48(a1)
  ex_op .Lcopy_fault, ld t3, 56(a1)
  ex_op .Lcopy_fault, sd a3, 0(a0)
  ex_op .Lcopy_fault, sd a4, 8(a0)
  ex_op .Lcopy_fault, sd a5, 16(a0)
  ex_op .Lcopy_fault, sd a6, 24(a0)
  ex_op .Lcopy_fault, sd a7, 32(a0)
  ex_op .Lcopy_fault, sd t1, 40(a0)
  ex_op .Lcopy_fault, sd t2, 48(a0)
  ex_op .Lcopy_fault, sd t3, 56(a0)
  addi a0, a0, 64
  addi a1, a1, 64
  addi a2, a2, -64
  bgeu a2, t0, .Lcopy_alias_loop
  j .Lcopy_tail

.align 2
.globl hal_strncpy_from_user_raw
hal_strncpy_from_user_raw:
  li t5, (1 << 18)
  csrs sstatus, t5
.Lstr_loop:
  beqz a2, .Lstr_toolong
  ex_op .Lstr_fault, lbu t2, 0(a1)
  sb t2, 0(a0)
  beqz t2, .Lstr_done
  addi a0, a0, 1
  addi a1, a1, 1
  addi a2, a2, -1
  j .Lstr_loop
.Lstr_done:
  csrc sstatus, t5
  li a0, 0
  ret
.Lstr_toolong:
  csrc sstatus, t5
  li a0, -36
  ret
.Lstr_fault:
  csrc sstatus, t5
  li a0, -14
  ret

.option push
#if !defined(__riscv_flen) || __riscv_flen < 64
.option arch, +d
#endif
.align 2
.globl hal_fp_save_raw
hal_fp_save_raw:
  csrr t1, sstatus
  li t2, 0x2000
  csrs sstatus, t2
  fsd f0, 0(a0)
  fsd f1, 8(a0)
  fsd f2, 16(a0)
  fsd f3, 24(a0)
  fsd f4, 32(a0)
  fsd f5, 40(a0)
  fsd f6, 48(a0)
  fsd f7, 56(a0)
  fsd f8, 64(a0)
  fsd f9, 72(a0)
  fsd f10, 80(a0)
  fsd f11, 88(a0)
  fsd f12, 96(a0)
  fsd f13, 104(a0)
  fsd f14, 112(a0)
  fsd f15, 120(a0)
  fsd f16, 128(a0)
  fsd f17, 136(a0)
  fsd f18, 144(a0)
  fsd f19, 152(a0)
  fsd f20, 160(a0)
  fsd f21, 168(a0)
  fsd f22, 176(a0)
  fsd f23, 184(a0)
  fsd f24, 192(a0)
  fsd f25, 200(a0)
  fsd f26, 208(a0)
  fsd f27, 216(a0)
  fsd f28, 224(a0)
  fsd f29, 232(a0)
  fsd f30, 240(a0)
  fsd f31, 248(a0)
  frcsr t0
  sd t0, 256(a0)
  csrw sstatus, t1
  ret

.align 2
.globl hal_fp_restore_raw
hal_fp_restore_raw:
  csrr t1, sstatus
  li t2, 0x2000
  csrs sstatus, t2
  fld f0, 0(a0)
  fld f1, 8(a0)
  fld f2, 16(a0)
  fld f3, 24(a0)
  fld f4, 32(a0)
  fld f5, 40(a0)
  fld f6, 48(a0)
  fld f7, 56(a0)
  fld f8, 64(a0)
  fld f9, 72(a0)
  fld f10, 80(a0)
  fld f11, 88(a0)
  fld f12, 96(a0)
  fld f13, 104(a0)
  fld f14, 112(a0)
  fld f15, 120(a0)
  fld f16, 128(a0)
  fld f17, 136(a0)
  fld f18, 144(a0)
  fld f19, 152(a0)
  fld f20, 160(a0)
  fld f21, 168(a0)
  fld f22, 176(a0)
  fld f23, 184(a0)
  fld f24, 192(a0)
  fld f25, 200(a0)
  fld f26, 208(a0)
  fld f27, 216(a0)
  fld f28, 224(a0)
  fld f29, 232(a0)
  fld f30, 240(a0)
  fld f31, 248(a0)
  ld t0, 256(a0)
  fscsr t0
  csrw sstatus, t1
  ret
.option pop

.section .bss
.align 3
user_kernel_context:
  .space 240

#ifdef M1_SERIAL_FAULT_TEST
.section .rodata
.align 2
.globl user_fault_start
.globl user_fault_end
user_fault_start:
  ebreak
user_fault_end:
#endif

#ifdef M1_USER_TEST
.section .rodata
.align 2
.globl user_probe_start
.globl user_probe_end
user_probe_start:
  li t0, 0x3ff0000000000000
  fmv.d.x f0, t0
  fadd.d f1, f0, f0
  li a7, 172
  ecall
  li t0, 2
  bne a0, t0, user_probe_fail
  fmv.x.d t0, f1
  li t1, 0x4000000000000000
  bne t0, t1, user_probe_fail
  li a7, 999
  ecall
  li t0, -38
  bne a0, t0, user_probe_fail
  li a0, 1
  la a1, user_probe_text
  li a2, 8
  li a7, 64
  ecall
  li t0, 8
  bne a0, t0, user_probe_fail
  li a7, 93
  li a0, 0
  ecall
user_probe_fail:
  li a7, 93
  li a0, 1
  ecall
user_probe_text:
  .ascii "user ok\n"
user_probe_end:
#endif

#ifdef M1_VFS_TEST
.section .rodata
.align 2
.globl vfs_probe_start
.globl vfs_probe_end
vfs_probe_start:
  li a0, -100
  la a1, vfs_probe_name
  li a2, 0x242
  li a3, 0600
  li a7, 56
  ecall
  bltz a0, vfs_probe_fail
  mv s0, a0
  mv a0, s0
  la a1, vfs_probe_data
  li a2, 10
  li a7, 64
  ecall
  li t0, 10
  bne a0, t0, vfs_probe_fail
  mv a0, s0
  li a7, 57
  ecall
  bnez a0, vfs_probe_fail
  li a0, -100
  la a1, vfs_probe_name
  li a2, 0
  li a7, 56
  ecall
  bltz a0, vfs_probe_fail
  mv s0, a0
  li a0, -100
  la a1, vfs_probe_name
  li a2, 0
  li a7, 35
  ecall
  bnez a0, vfs_probe_fail
  mv a0, s0
  li a1, 0x11000
  li a2, 10
  li a7, 63
  ecall
  li t0, 10
  bne a0, t0, vfs_probe_fail
  li t0, 0x11000
  la t1, vfs_probe_data
  li t2, 10
vfs_probe_compare:
  lbu t3, 0(t0)
  lbu t4, 0(t1)
  bne t3, t4, vfs_probe_fail
  addi t0, t0, 1
  addi t1, t1, 1
  addi t2, t2, -1
  bnez t2, vfs_probe_compare
  mv a0, s0
  li a7, 57
  ecall
  bnez a0, vfs_probe_fail
  li a0, -100
  la a1, vfs_probe_name
  li a2, 0
  li a7, 56
  ecall
  li t0, -2
  bne a0, t0, vfs_probe_fail
  li a0, -100
  la a1, vfs_probe_name
  li a2, 0x42
  li a3, 0600
  li a7, 56
  ecall
  bltz a0, vfs_probe_fail
  mv s0, a0
  mv a0, s0
  la a1, vfs_probe_data
  li a2, 10
  li a7, 64
  ecall
  li t0, 10
  bne a0, t0, vfs_probe_fail
  mv a0, s0
  li a7, 57
  ecall
  bnez a0, vfs_probe_fail
  li a0, -100
  la a1, vfs_probe_name
  li a2, 0x202
  li a7, 56
  ecall
  bltz a0, vfs_probe_fail
  mv s0, a0
  mv a0, s0
  li a1, 0x11000
  li a2, 1
  li a7, 63
  ecall
  bnez a0, vfs_probe_fail
  mv a0, s0
  la a1, vfs_probe_data
  li a2, 10
  li a7, 64
  ecall
  li t0, 10
  bne a0, t0, vfs_probe_fail
  li a0, 0
  li a1, 10
  li a2, 1
  li a3, 2
  mv a4, s0
  li a5, 0
  li a7, 222
  ecall
  bltz a0, vfs_probe_fail
  mv s1, a0
  lbu t0, 0(s1)
  li t1, 's'
  bne t0, t1, vfs_probe_fail
  mv a0, s1
  li a1, 10
  li a7, 215
  ecall
  bnez a0, vfs_probe_fail
  li a0, 0
  li a1, 10
  li a2, 3
  li a3, 2
  mv a4, s0
  li a5, 0
  li a7, 222
  ecall
  bltz a0, vfs_probe_fail
  mv s1, a0
  li t0, 'P'
  sb t0, 0(s1)
  mv a0, s1
  li a1, 10
  li a7, 215
  ecall
  bnez a0, vfs_probe_fail
  li a0, 0
  li a1, 10
  li a2, 3
  li a3, 1
  mv a4, s0
  li a5, 0
  li a7, 222
  ecall
  bltz a0, vfs_probe_fail
  mv s1, a0
  lbu t0, 0(s1)
  li t1, 's'
  bne t0, t1, vfs_probe_fail
  li t0, 'X'
  sb t0, 0(s1)
  mv a0, s1
  li a1, 10
  li a7, 215
  ecall
  bnez a0, vfs_probe_fail
  mv a0, s0
  li a7, 57
  ecall
  bnez a0, vfs_probe_fail
  li a0, -100
  la a1, vfs_probe_name
  li a2, 0
  li a7, 56
  ecall
  bltz a0, vfs_probe_fail
  mv s0, a0
  mv a0, s0
  li a1, 0x11000
  li a2, 10
  li a7, 63
  ecall
  li t0, 10
  bne a0, t0, vfs_probe_fail
  li t0, 0x11000
  lbu t1, 0(t0)
  li t2, 'X'
  bne t1, t2, vfs_probe_fail
  addi t0, t0, 1
  la t1, vfs_probe_data
  addi t1, t1, 1
  li t2, 9
vfs_probe_compare_tail:
  lbu t3, 0(t0)
  lbu t4, 0(t1)
  bne t3, t4, vfs_probe_fail
  addi t0, t0, 1
  addi t1, t1, 1
  addi t2, t2, -1
  bnez t2, vfs_probe_compare_tail
  mv a0, s0
  li a7, 57
  ecall
  bnez a0, vfs_probe_fail
  li a0, -100
  la a1, vfs_probe_name
  li a2, 0
  li a7, 35
  ecall
  bnez a0, vfs_probe_fail
  li a0, 1
  la a1, vfs_probe_ok
  li a2, 17
  li a7, 64
  ecall
  li a0, 0
  li a7, 93
  ecall
vfs_probe_fail:
  li a0, 1
  li a7, 93
  ecall
vfs_probe_name:
  .asciz "step2_roundtrip"
vfs_probe_data:
  .ascii "step2-data"
vfs_probe_ok:
  .ascii "vfs roundtrip ok\n"
vfs_probe_end:
#endif
