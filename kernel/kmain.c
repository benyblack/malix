#include "arch.h"
#include "ext2.h"
#include "fdt.h"
#include "fs.h"
#include "gic.h"
#include "kmalloc.h"
#include "kprintf.h"
#include "mm.h"
#include "mmu.h"
#include "net.h"
#include "proc.h"
#include "procfs.h"
#include "smp.h"
#include "timer.h"
#include "uart.h"
#include "virtio.h"
#include "virtio_blk.h"
#include "virtio_gpu.h"
#include "virtio_input.h"
#include "virtio_net.h"

extern const uint8_t __initrd_start[];
extern const uint8_t __initrd_end[];
extern char __kernel_start[];
extern char __progbits_end[];

void kmain(uint64_t dtb_pa, uint64_t load_pa, uint64_t entry_el) {
    smp_init_boot_cpu();
    uart_init();
    uint64_t link_pa = VIRT_TO_PHYS((uintptr_t)__kernel_start);
    kprintf("[boot] Malix 0.1.0 (aarch64) starting at EL%lu (entry=EL%lu load=0x%lx link=0x%lx dtb=0x%lx)\n",
            read_current_el(), entry_el, load_pa, link_pa, dtb_pa);
    if (load_pa != link_pa) {
        uint64_t progbits_sz = (uint64_t)((uintptr_t)__progbits_end - (uintptr_t)__kernel_start);
        kprintf("[boot] relocated image 0x%lx -> 0x%lx (%lu bytes)\n",
                load_pa, link_pa, progbits_sz);
    }

    uint32_t num_cpus = 1U;
    uint64_t fdt_pa = 0;
    if (dtb_pa >= RAM_BASE && dtb_pa < RAM_END &&
        fdt_valid((const void *)PHYS_TO_VIRT(dtb_pa))) {
        fdt_pa = dtb_pa;
    } else if (fdt_valid((const void *)PHYS_TO_VIRT(RAM_BASE))) {
        /* QEMU virt places the generated DTB at RAM_BASE (0x40000000) for ELF kernels */
        fdt_pa = RAM_BASE;
    }
    if (fdt_pa != 0) {
        struct fdt_board_info bi;
        if (fdt_parse_board((const void *)PHYS_TO_VIRT(fdt_pa), &bi) == 0 &&
            bi.num_cpus > 0) {
            num_cpus = bi.num_cpus;
        }
    }
    if (num_cpus > MAX_CPUS) {
        num_cpus = MAX_CPUS;
    }

    mm_init();
    kprintf("[mm]   %lu MiB available (%lu pages of 4 KiB)\n",
            (mm_total_pages() * PAGE_SIZE) / (1024UL * 1024UL),
            mm_total_pages());

    mmu_init();
    kprintf("[mmu]  stage-1 4 KiB paging enabled (39-bit VA, split TTBR0/TTBR1)\n");

    kmalloc_init();
    kmalloc_selftest();
    kprintf("[heap] kmalloc slab/page allocator initialized (selftest ok)\n");

    gic_init();
    uart_enable_irq();
    timer_init();
    kprintf("[irq]  GICv2 + PL011 UART (IRQ %u) + Generic Timer (IRQ %u, %u Hz)\n",
            IRQ_UART0, IRQ_TIMER_PHYS, TIMER_HZ);

    size_t initrd_size = (size_t)(__initrd_end - __initrd_start);
    fs_init(__initrd_start, initrd_size);

    proc_init();
    procfs_init();
    virtio_probe_all();
    virtio_blk_init();
    ext2_init();
    virtio_net_init();
    net_init();
    virtio_gpu_init();
    virtio_input_init();

    smp_init(num_cpus);

    proc_spawn_init("/bin/init");
    kprintf("[proc] launching PID 1 (/bin/init) in EL0...\n");

    proc_scheduler();
}
