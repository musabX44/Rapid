/* rapidc --baremetal-x64: x86_64 64-bit ikili. Yuklenme adresi 0x200000 (stub
   bu adrese kopyalar). Ilk bolum .text.start (_start) olmali. */
ENTRY(_start)

MEMORY
{
    RAM (rwx) : ORIGIN = 0x200000, LENGTH = 64M
}

PHDRS
{
    text PT_LOAD FLAGS(5);  /* R + X */
    data PT_LOAD FLAGS(6);  /* R + W */
}

SECTIONS
{
    . = ORIGIN(RAM);

    .text : {
        *(.text.start)
        *(.text .text.*)
    } > RAM :text

    /* _start her zaman 0x200000'da: .note _start'tan SONRA (stub oraya dallanir) */
    .note : {
        *(.note .note.*)
    } > RAM :text

    .rodata : {
        *(.rodata .rodata.*)
    } > RAM :text

    .data : {
        *(.data .data.*)
    } > RAM :data

    .bss (NOLOAD) : {
        . = ALIGN(16);
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        . = ALIGN(16);
        __bss_end = .;
    } > RAM :data

    . = ALIGN(4096);
    __heap_start = .;
    __stack_top = ORIGIN(RAM) + LENGTH(RAM);
    __heap_end = __stack_top - 1M;

    /DISCARD/ : {
        *(.comment)
        *(.eh_frame*)
    }
}
