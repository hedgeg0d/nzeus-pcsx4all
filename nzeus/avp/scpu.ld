/* SCPU drawing worker: linked at 0, relocated at load time (base 64 KiB aligned, KSEG0). */
ENTRY(_start)
SECTIONS {
  . = 0;
  .text : { KEEP(*(.text.start)) *(.text .text.*) }
  .rodata : ALIGN(16) { *(.rodata .rodata.*) }
  .data : ALIGN(16) { *(.data .data.* .sdata .sdata.*) }
  .init_array : ALIGN(4) { __init_array_start = .; KEEP(*(.init_array .init_array.* .ctors)); __init_array_end = .; }
  __image_file_end = .;
  .bss (NOLOAD) : ALIGN(16) { __bss_start = .; *(.bss .bss.* .sbss .sbss.* COMMON) . = ALIGN(16); __bss_end = .; }
  .stack (NOLOAD) : ALIGN(16) { . += 0x8000; __stack_top = .; }
  __image_end = .;
  /DISCARD/ : { *(.MIPS.abiflags) *(.reginfo) *(.pdr) *(.comment) *(.gnu.attributes) *(.note*) *(.eh_frame*) *(.gcc_except_table*) }
}
