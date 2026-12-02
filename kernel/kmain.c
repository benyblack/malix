#include "arch.h"
#include "ext2.h"
#include "fs.h"
#include "gic.h"
#include "kmalloc.h"
#include "kprintf.h"
#include "mm.h"
#include "mmu.h"
#include "net.h"
#include "proc.h"
#include "procfs.h"
#include "timer.h"
#include "uart.h"
#include "virtio.h"
#include "virtio_blk.h"
#include "virtio_gpu.h"
#include "virtio_input.h"
#include "virtio_net.h"

extern const uint8_t __initrd_start[];
extern const uint8_t __initrd_end[];

void kmain(uint64_t dtb_pa) {
    uart_init();
    kprintf("[boot] Malix 0.1.0 (aarch64) starting at EL%lu (dtb=0x%lx)\n",
            read_current_el(), dtb_pa);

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
    proc_spawn_init("/bin/init");
    kprintf("[proc] launching PID 1 (/bin/init) in EL0...\n");

    proc_scheduler();
}
