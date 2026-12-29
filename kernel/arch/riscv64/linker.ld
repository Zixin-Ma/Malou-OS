OUTPUT_ARCH(riscv)
ENTRY(_start)
SECTIONS {
  . = 0x80200000;
  .text : { *(.text.init) *(.text .text.*) }
  .rodata : {
    *(.rodata .rodata.*)
    . = ALIGN(8);
    PROVIDE(__ex_table_start = .);
    *(.ex_table)
    PROVIDE(__ex_table_end = .);
  }
  . = ALIGN(4096);
  .data : { *(.sdata .sdata.*) *(.data .data.*) }
  .bss : { *(.sbss .sbss.*) *(.bss .bss.* COMMON) }
  . = ALIGN(4096);
  PROVIDE(_kernel_end = .);
}
