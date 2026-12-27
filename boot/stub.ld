/* 32-bit onyukleyici ELF'i: stub 0x100000, payload 0x200000.
   Kod (R+X): multiboot, .text, payload. Veri (R+W): .data, .bss (gdt). */
OUTPUT_FORMAT(elf32-i386)
ENTRY(_mb_start)

PHDRS
{
    text PT_LOAD FLAGS(5);
    data PT_LOAD FLAGS(6);
}

SECTIONS
{
    . = 0x100000;
    .multiboot : { KEEP(*(.multiboot)) } :text
    .text : { *(.text) } :text
    . = 0x200000;
    .payload : { *(.payload) } :text
    . = 0x300000;
    .data : { *(.data) } :data
    .bss : { *(.bss) } :data
    /DISCARD/ : { *(.note*) *(.comment) }
}
