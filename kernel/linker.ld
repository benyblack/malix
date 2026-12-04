KERNEL_VA_OFFSET = 0xFFFFFF8000000000;
KERNEL_PHYS_BASE = DEFINED(KERNEL_PHYS_BASE) ? KERNEL_PHYS_BASE : 0x40200000;

ENTRY(_start_phys)

SECTIONS
{
    . = KERNEL_VA_OFFSET + KERNEL_PHYS_BASE;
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
        . = ALIGN(8);
    }

    __progbits_end = .;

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
    __progbits_size = __progbits_end - __kernel_start;
    __image_size = __kernel_end - __kernel_start;
    __kernel_end_phys = __kernel_end - KERNEL_VA_OFFSET;

    /DISCARD/ : {
        *(.comment)
        *(.eh_frame*)
        *(.note.gnu.build-id)
    }
}

/* boot.S copies the first page of the image down and runs its forward
 * relocation loop from there (the destination grows over the code at the
 * load address when the image is larger than the load/link gap) */
ASSERT(__reloc_code_end - __kernel_start <= 4096,
       "boot: the relocation code does not fit in the first page of the image")
