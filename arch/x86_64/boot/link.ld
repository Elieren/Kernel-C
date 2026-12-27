OUTPUT_FORMAT(elf64-x86-64)
ENTRY(start)                 /* низкий 32-битный адрес */

KERNEL_VMA = 0xFFFFFFFF80000000;

PHDRS
{
  boot   PT_LOAD FLAGS(5);   /* .multiboot + .boot.*: R|X, VMA==LMA */
  text   PT_LOAD FLAGS(5);   /* .text   R|X */
  rodata PT_LOAD FLAGS(4);   /* .rodata R   */
  data   PT_LOAD FLAGS(6);   /* .data/.bss R|W */
}

SECTIONS
{
  /* загрузочная часть: VMA == LMA, ниже 4 ГиБ */
  . = 0x00100000;

  .multiboot ALIGN(8) : { KEEP(*(.multiboot)) } :boot

  .boot.text : { *(.boot.text) *(.boot.text.*) } :boot

  .boot.rodata : { *(.boot.rodata) *(.boot.rodata.*) } :boot

  .boot.data ALIGN(4096) : { *(.boot.data) *(.boot.data.*) } :boot

  .boot.bss ALIGN(16) : { *(.boot.bss) *(.boot.bss.*) } :boot

  /* конец загрузочной части */
  . = ALIGN(4096);
  _boot_end = .;

  /* high-half: VMA = LMA + KERNEL_VMA */
  . += KERNEL_VMA;

  .text ALIGN(4096) : AT(ADDR(.text) - KERNEL_VMA)
  {
    _text_start = .;
    *(.text) *(.text.*)
    _text_end = .;
  } :text

  .rodata ALIGN(4096) : AT(ADDR(.rodata) - KERNEL_VMA)
  {
    _rodata_start = .;
    *(.rodata) *(.rodata.*)
    /* таблица исключений */
    . = ALIGN(4);
    __ex_table_start = .;
    KEEP(*(__ex_table))
    __ex_table_end = .;
    _rodata_end = .;
  } :rodata

  .data ALIGN(4096) : AT(ADDR(.data) - KERNEL_VMA)
  {
    _data_start = .;
    *(.data) *(.data.*)
    _data_end = .;
  } :data

  .bss ALIGN(4096) : AT(ADDR(.bss) - KERNEL_VMA)
  {
    _bss_start = .;
    *(.bss) *(.bss.*)
    *(COMMON)
    . = ALIGN(16);
    _bss_end = .;
  } :data

  /* границы образа ядра */
  _kernel_start = 0x00100000;
  _kernel_end   = ALIGN(ADDR(.bss) + SIZEOF(.bss), 4096);

  /DISCARD/ : { *(.comment) *(.eh_frame*) *(.note*) }
}
