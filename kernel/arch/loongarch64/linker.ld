OUTPUT_ARCH(loongarch)
ENTRY(_start)
SECTIONS {
  . = 0x9000000000200000;
  .text : { *(.text.init) *(.text .text.*) }
  .rodata : { *(.rodata .rodata.*) }
  . = ALIGN(4096);
  .data : { *(.data .data.* .sdata .sdata.*) }
  .bss : { *(.bss .bss.* .sbss .sbss.* COMMON) }
  . = ALIGN(4096);
  PROVIDE(_kernel_end = .);
}
