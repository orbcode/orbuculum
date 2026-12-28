/* Flow test image, runs entirely from RAM so the flash contents of the target are left alone. */
/* Override RAM_ORIGIN/RAM_LENGTH from the make command line for other targets.                */

MEMORY
{
    RAM (rwx) : ORIGIN = RAM_ORIGIN, LENGTH = RAM_LENGTH
    FAR (rwx) : ORIGIN = FAR_ORIGIN, LENGTH = 0x400
}

ENTRY(Reset_Handler)

SECTIONS
{
    .text :
    {
        KEEP(*(.vectors))
        *(.text*)
        *(.rodata*)
        . = ALIGN(4);
    } > RAM

    /* A little code a long way from the rest */
    .far :
    {
        KEEP(*(.far*))
        . = ALIGN(4);
    } > FAR

    .data :
    {
        *(.data*)
        . = ALIGN(4);
    } > RAM

    .bss (NOLOAD) :
    {
        _sbss = .;
        *(.bss*)
        *(COMMON)
        . = ALIGN(4);
        _ebss = .;
    } > RAM

    /* Not cleared at startup */
    .noinit (NOLOAD) :
    {
        *(.noinit*)
        . = ALIGN(4);
    } > RAM

    _estack = ORIGIN(RAM) + LENGTH(RAM);

    /DISCARD/ : { *(.ARM.exidx*) *(.ARM.extab*) *(.ARM.attributes) *(.comment) }
}
