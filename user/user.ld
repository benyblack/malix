ENTRY(_start)

SECTIONS
{
    . = 0x80000000;

    .text : ALIGN(4096) {
        KEEP(*(.text.start))
        *(.text .text.*)
    }

    .rodata : ALIGN(4096) {
        *(.rodata .rodata.*)
    }

    .data : ALIGN(4096) {
        *(.data .data.*)
    }

    .bss : ALIGN(4096) {
        *(.bss .bss.*)
        *(COMMON)
    }

    /DISCARD/ : {
        *(.comment)
        *(.eh_frame*)
        *(.note.gnu.build-id)
    }
}
