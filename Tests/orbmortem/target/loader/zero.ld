/* Everything from address zero up, with the one function that has to be first, first */
ENTRY(main)
SECTIONS
{
    . = 0;
    .text : { KEEP(*(.first)) *(.text*) *(.rodata*) }
    .data : { *(.data*) }
    .bss  : { *(.bss*) *(COMMON) }
}
