#include "arch.h"
#include "blkdev.h"
#include "board.h"
#include "ext2.h"
#include "fat.h"
#include "fdt.h"
#include "fs.h"
#include "gic.h"
#include "input.h"
#include "kmalloc.h"
#include "kprintf.h"
#include "mm.h"
#include "mmu.h"
#include "net.h"
#include "pagecache.h"
#include "proc.h"
#include "futex.h"
#include "poll.h"
#include "tty.h"
#include "procfs.h"
#include "rtc.h"
#include "sdhci.h"
#include "smp.h"
#include "spinlock.h"
#include "timer.h"
#include "uart.h"
#include "usbhid.h"
#include "xhci.h"
#include "virtio.h"
#include "virtio_blk.h"
#include "virtio_gpu.h"
#include "virtio_input.h"
#include "virtio_net.h"

extern const uint8_t __initrd_start[];
extern const uint8_t __initrd_end[];
extern char __kernel_start[];
extern char __progbits_end[];

static const char *board_smp_desc(const struct board *b) {
    if (b->psci_method == PSCI_METHOD_HVC) {
        return "psci=hvc";
    }
    if (b->psci_method == PSCI_METHOD_SMC) {
        return "psci=smc";
    }
    if (b->smp_method == SMP_METHOD_SPIN_TABLE) {
        return "smp=spin-table";
    }
    return "psci=none";
}

void kmain(uint64_t dtb_pa, uint64_t load_pa, uint64_t entry_el) {
    smp_init_boot_cpu();
    board_init_defaults(&g_board);

    /* Parse live FDT before UART/MM init (PA 0 is valid on boards with RAM at 0) */
    bool has_fdt = false;
    uint64_t fdt_pa = 0;
    uint64_t ram_floor = g_board.ram_base;
    if (dtb_pa >= ram_floor && dtb_pa < 0xC0000000UL &&
        (dtb_pa & 3UL) == 0 &&
        fdt_valid((const void *)PHYS_TO_VIRT(dtb_pa))) {
        fdt_pa = dtb_pa;
        has_fdt = true;
    } else if (fdt_valid((const void *)PHYS_TO_VIRT(ram_floor))) {
        /* QEMU virt places generated DTB at RAM_BASE (0x40000000) for ELF kernels */
        fdt_pa = ram_floor;
        has_fdt = true;
    }
    if (has_fdt) {
        struct fdt_board_info bi;
        if (fdt_parse_board((const void *)PHYS_TO_VIRT(fdt_pa), &bi) == 0) {
            board_apply_fdt(&g_board, &bi);
        }
    }

    uint32_t num_cpus = g_board.num_cpus;
    if (num_cpus < 1U) {
        num_cpus = 1U;
    }
    if (num_cpus > MAX_CPUS) {
        num_cpus = MAX_CPUS;
    }

    uart_init();
    uint64_t link_pa = VIRT_TO_PHYS((uintptr_t)__kernel_start);
    kprintf("[boot] Malix 0.1.0 (aarch64) starting at EL%lu (entry=EL%lu load=0x%lx link=0x%lx dtb=0x%lx)\n",
            read_current_el(), entry_el, load_pa, link_pa, dtb_pa);
    if (load_pa != link_pa) {
        uint64_t progbits_sz = (uint64_t)((uintptr_t)__progbits_end - (uintptr_t)__kernel_start);
        kprintf("[boot] relocated image 0x%lx -> 0x%lx (%lu bytes)\n",
                load_pa, link_pa, progbits_sz);
    }
    kprintf("[fdt]  model=\"%s\" ram=0x%lx+0x%lx uart=0x%lx(irq %u) gicv%u(d=0x%lx,%c=0x%lx) cpus=%u virtio=%u %s%s\n",
            g_board.model,
            g_board.ram_base, g_board.ram_size,
            g_board.uart_pa, g_board.uart_irq,
            g_board.gic_version, g_board.gicd_pa,
            g_board.gic_version == 3U ? 'r' : 'c',
            g_board.gic_version == 3U ? g_board.gicr_pa : g_board.gicc_pa,
            num_cpus, g_board.num_virtio,
            board_smp_desc(&g_board),
            g_board.from_fdt ? "" : " (defaults)");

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
    rtc_init(); /* before the timer: the wall clock is read from it */
    timer_init();
    kprintf("[irq]  GICv%u + %s (IRQ %u) + Generic Timer (IRQ %u, %u Hz)\n",
            g_board.gic_version,
            g_board.uart_is_pl011 ? "PL011 UART" : "VirtIO-PCI Console",
            g_board.uart_irq, g_board.timer_irq, TIMER_HZ);
    lo_announce(); /* a line, in the witness build only (make build-lockorder) */

    size_t initrd_size = (size_t)(__initrd_end - __initrd_start);
    pagecache_init(); /* before fs_init: ramfs unpacks into the page cache */
    fs_init(__initrd_start, initrd_size);

    tty_init();
    proc_init();
    futex_init();
    poll_init();
    input_init();
    procfs_init();
    blkdev_init();
    virtio_probe_all();
    virtio_blk_init();
#if defined(BOARD_RASPI4B)
    sdhci_early_probe();
#endif
    ext2_init();
    fat_init();
    virtio_net_init();
    net_init();
    virtio_gpu_init();
    virtio_input_init();
    /* USB input (xHCI + HID) after the VirtIO input producer: PCI is probed
     * by then; boards without PCIe make this a no-op */
    xhci_init();
    usbhid_init();

    /* The root on the disk, where the command line names one, is kept only if
     * there is something on it to boot from; else the tree in the image is the
     * root and the disk is at /disk */
    if (!fs_boot_root()) {
        ext2_root_fallback();
    }

    smp_init(num_cpus);

    proc_spawn_init("/bin/init");
    kprintf("[proc] launching PID 1 (/bin/init) in EL0...\n");

    proc_scheduler();
}
