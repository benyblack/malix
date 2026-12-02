#ifndef MALIX_FDT_H
#define MALIX_FDT_H

#include <malix/types.h>

#define FDT_MAX_VIRTIO 32

struct fdt_virtio_dev {
    uint64_t base;
    uint64_t size;
    uint32_t irq; /* GIC SPI + 32, or 0 if unknown */
};

struct fdt_board_info {
    bool     valid;
    uint64_t ram_base;
    uint64_t ram_size;
    uint64_t uart_base;
    uint32_t uart_irq;
    bool     uart_is_pl011;
    uint64_t gicd_base;
    uint64_t gicc_base;
    uint32_t gic_version; /* 2 or 3 */
    uint32_t num_cpus;
    char     model[64];
    struct fdt_virtio_dev virtio[FDT_MAX_VIRTIO];
    uint32_t num_virtio;
};

bool     fdt_valid(const void *dtb);
uint32_t fdt_total_size(const void *dtb);
int      fdt_parse_board(const void *dtb, struct fdt_board_info *out);

#endif /* MALIX_FDT_H */
