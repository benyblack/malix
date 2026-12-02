KERNEL_VA_OFFSET = 0xFFFFFF8000000000;

ENTRY(_start_phys)

SECTIONS
{
    . = KERNEL_VA_OFFSET + 0x40200000;
    __kernel_start = .;

    .text : AT(ADDR(.text) - KERNEL_VA_OFFSET) ALIGN(4096) {
        KEEP(*(.text.boot))
        *(.text .text.*)
    }

    _start_phys = _start - KERNEL_VA_OFFSET;

    .rodata : AT(ADDR(.rodata) - KERNEL_VA_OFFSET) ALIGN(4096) {
        *(.rodata .rodata.*)
    }

    .data : AT(ADDR(.data) - KERNEL_VA_OFFSET) ALIGN(4096) {
        *(.data .data.*)
    }

    .bss : AT(ADDR(.bss) - KERNEL_VA_OFFSET) ALIGN(4096) {
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        . = ALIGN(16);
        __bss_end = .;
    }

    .boot.pgtables (NOLOAD) : AT(ADDR(.boot.pgtables) - KERNEL_VA_OFFSET) ALIGN(4096) {
        *(.boot.pgtables)
        . = ALIGN(4096);
        __boot_stack_bottom = .;
        . += 16384;
        __boot_stack_top = .;
        . = ALIGN(4096);
        __sec_stacks = .;
        . += 4 * 16384;
        __sec_stacks_end = .;
        . = ALIGN(4096);
    }

    __kernel_end = .;

    /DISCARD/ : {
        *(.comment)
        *(.eh_frame*)
        *(.note.gnu.build-id)
    }
}
