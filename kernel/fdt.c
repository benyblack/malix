#include "fdt.h"
#include "kstring.h"

#define FDT_MAGIC       0xd00dfeedU
#define FDT_BEGIN_NODE  1U
#define FDT_END_NODE    2U
#define FDT_PROP        3U
#define FDT_NOP         4U
#define FDT_END         9U

#define FDT_MAX_DEPTH   12
#define FDT_MAX_RANGES  8
#define FDT_MAX_PHANDLES 16

struct fdt_phandle_info {
    uint32_t phandle;
    uint32_t addr_cells; /* explicit #address-cells on node, else 0 per DT spec 2.4.3 */
    uint32_t irq_cells;  /* #interrupt-cells on node, else 0 */
};

struct fdt_pci_imap_ctx {
    const uint8_t *imap;
    uint32_t       imap_len;
    const uint8_t *imask;
    uint32_t       imask_len;
    uint32_t       addr_cells;
    uint32_t       irq_cells;
};

struct fdt_parse_state {
    struct fdt_phandle_info phandles[FDT_MAX_PHANDLES];
    uint32_t                num_phandles;
    struct fdt_pci_imap_ctx pci_imap;
};

struct fdt_header {
    uint32_t magic;
    uint32_t totalsize;
    uint32_t off_dt_struct;
    uint32_t off_dt_strings;
    uint32_t off_mem_rsvmap;
    uint32_t version;
    uint32_t last_comp_version;
    uint32_t boot_cpuid_phys;
    uint32_t size_dt_strings;
    uint32_t size_dt_struct;
};

struct fdt_range {
    uint64_t child_base;
    uint64_t parent_base;
    uint64_t size;
};

struct fdt_node_ctx {
    char             name[64];
    uint32_t         addr_cells;
    uint32_t         size_cells;
    bool             has_addr_cells;
    uint32_t         irq_cells;
    uint32_t         phandle;
    bool             has_ranges;
    uint32_t         num_ranges;
    struct fdt_range ranges[FDT_MAX_RANGES];

    /* Properties collected for current node (applied before descending or on END_NODE) */
    bool             processed;
    char             device_type[32];
    char             status[16];
    char             method[16];
    char             enable_method[32];
    bool             has_release_addr;
    uint64_t         release_addr;
    const uint8_t   *compat;
    uint32_t         compat_len;
    const uint8_t   *reg;
    uint32_t         reg_len;
    const uint8_t   *interrupts;
    uint32_t         interrupts_len;
    const uint8_t   *ranges_prop;
    uint32_t         ranges_len;
    const uint8_t   *imap_prop;
    uint32_t         imap_len;
    const uint8_t   *imask_prop;
    uint32_t         imask_len;
};

static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |
           ((uint32_t)p[3]);
}

static uint64_t read_cells(const uint8_t *p, uint32_t cells) {
    if (cells == 1) {
        return (uint64_t)be32(p);
    }
    if (cells == 2) {
        return ((uint64_t)be32(p) << 32) | (uint64_t)be32(p + 4);
    }
    return 0;
}

static bool compat_contains(const uint8_t *compat, uint32_t len, const char *needle) {
    if (!compat || len == 0) {
        return false;
    }
    size_t nlen = strlen(needle);
    uint32_t off = 0;
    while (off < len) {
        const char *s = (const char *)(compat + off);
        size_t slen = strnlen(s, len - off);
        if (slen == nlen && memcmp(s, needle, nlen) == 0) {
            return true;
        }
        /* Also allow substring match for versioned compatible strings */
        if (slen > nlen) {
            for (size_t i = 0; i + nlen <= slen; i++) {
                if (memcmp(s + i, needle, nlen) == 0) {
                    return true;
                }
            }
        }
        off += (uint32_t)slen + 1U;
    }
    return false;
}

/* Translate a child bus address upward through ancestor ranges[] */
static uint64_t translate_addr(const struct fdt_node_ctx *stack, int depth, uint64_t addr) {
    for (int d = depth - 1; d >= 0; d--) {
        const struct fdt_node_ctx *parent = &stack[d];
        if (!parent->has_ranges || parent->num_ranges == 0) {
            continue;
        }
        for (uint32_t i = 0; i < parent->num_ranges; i++) {
            uint64_t cb = parent->ranges[i].child_base;
            uint64_t sz = parent->ranges[i].size;
            if (addr >= cb && addr - cb < sz) {
                addr = parent->ranges[i].parent_base + (addr - cb);
                break;
            }
        }
    }
    return addr;
}

static uint32_t parse_gic_irq(const uint8_t *prop, uint32_t len) {
    if (!prop || len < 12) {
        return 0;
    }
    uint32_t type = be32(prop);
    uint32_t num  = be32(prop + 4);
    if (type == 0) {
        return num + 32U; /* SPI */
    }
    if (type == 1) {
        return num + 16U; /* PPI */
    }
    return 0;
}

static void record_phandle(struct fdt_parse_state *st, const struct fdt_node_ctx *node) {
    if (!st || node->phandle == 0 || st->num_phandles >= FDT_MAX_PHANDLES) {
        return;
    }
    struct fdt_phandle_info *pi = &st->phandles[st->num_phandles++];
    pi->phandle    = node->phandle;
    pi->addr_cells = node->has_addr_cells ? node->addr_cells : 0U;
    pi->irq_cells  = node->irq_cells;
}

static void parse_pci_interrupt_map(const struct fdt_parse_state *st, struct fdt_board_info *out) {
    const struct fdt_pci_imap_ctx *im = &st->pci_imap;
    if (!im->imap || im->imap_len == 0 || !im->imask) {
        return;
    }
    uint32_t c_ac = im->addr_cells;
    uint32_t c_ic = (im->irq_cells > 0U) ? im->irq_cells : 1U;
    if (c_ac != 3U || im->imask_len < (c_ac + c_ic) * 4U) {
        return;
    }

    uint32_t mask_hi  = be32(im->imask);
    uint32_t mask_mid = be32(im->imask + 4U);
    uint32_t mask_lo  = be32(im->imask + 8U);
    uint32_t mask_pin = be32(im->imask + c_ac * 4U);

    uint32_t off = 0;
    while (off + (c_ac + c_ic + 1U) * 4U <= im->imap_len) {
        uint32_t parent_ph = be32(im->imap + off + (c_ac + c_ic) * 4U);
        uint32_t p_ac = 0U;
        uint32_t p_ic = 3U;
        for (uint32_t i = 0; i < st->num_phandles; i++) {
            if (st->phandles[i].phandle == parent_ph) {
                p_ac = st->phandles[i].addr_cells;
                p_ic = (st->phandles[i].irq_cells > 0U) ? st->phandles[i].irq_cells : 3U;
                break;
            }
        }

        uint32_t row_bytes = (c_ac + c_ic + 1U + p_ac + p_ic) * 4U;
        if (row_bytes == 0U || off + row_bytes > im->imap_len) {
            break;
        }

        uint32_t e_hi  = be32(im->imap + off);
        uint32_t e_mid = be32(im->imap + off + 4U);
        uint32_t e_lo  = be32(im->imap + off + 8U);
        uint32_t e_pin = be32(im->imap + off + c_ac * 4U);

        uint32_t irq = parse_gic_irq(im->imap + off + (c_ac + c_ic + 1U + p_ac) * 4U, p_ic * 4U);
        if (irq != 0U &&
            (e_mid & mask_mid) == 0U &&
            (e_lo & mask_lo) == 0U &&
            (e_pin & mask_pin) == (1U & mask_pin)) {
            for (uint32_t dev = 0; dev < 32U; dev++) {
                if (out->pci_irq_map[dev] == 0U &&
                    (((dev << 11) & mask_hi) == (e_hi & mask_hi))) {
                    out->pci_irq_map[dev] = irq;
                }
            }
        }
        off += row_bytes;
    }
}

static void process_node(struct fdt_node_ctx *stack, int depth,
                         struct fdt_parse_state *st, struct fdt_board_info *out) {
    struct fdt_node_ctx *node = &stack[depth];
    if (node->processed) {
        return;
    }
    node->processed = true;
    record_phandle(st, node);

    uint32_t p_ac = (depth > 0) ? stack[depth - 1].addr_cells : 2U;
    uint32_t p_sc = (depth > 0) ? stack[depth - 1].size_cells : 1U;
    uint32_t entry_bytes = (p_ac + p_sc) * 4U;

    /* Skip explicitly disabled nodes */
    if (node->status[0] != '\0' &&
        strcmp(node->status, "okay") != 0 &&
        strcmp(node->status, "ok") != 0) {
        return;
    }

    /* CPU count and spin-table release addresses */
    if (strcmp(node->device_type, "cpu") == 0) {
        uint32_t cpu_idx = out->num_cpus;
        if (node->reg && p_ac > 0 && node->reg_len >= p_ac * 4U) {
            uint64_t mpidr = read_cells(node->reg, p_ac);
            cpu_idx = (uint32_t)(mpidr & 0xFFU);
        }
        if (strcmp(node->enable_method, "spin-table") == 0) {
            out->has_spin_table = true;
            if (node->has_release_addr && cpu_idx < FDT_MAX_CPUS) {
                out->cpu_release_addr[cpu_idx] = node->release_addr;
            }
        }
        out->num_cpus++;
        return;
    }

    /* PSCI conduit (hvc vs smc) */
    if ((node->compat && compat_contains(node->compat, node->compat_len, "arm,psci")) ||
        strcmp(node->name, "psci") == 0) {
        if (strcmp(node->method, "hvc") == 0) {
            out->psci_method = FDT_PSCI_HVC;
        } else if (strcmp(node->method, "smc") == 0) {
            out->psci_method = FDT_PSCI_SMC;
        }
        return;
    }

    /* ARM generic architected timer (2nd entry = non-secure EL1 physical timer PPI) */
    if (node->compat &&
        (compat_contains(node->compat, node->compat_len, "arm,armv8-timer") ||
         compat_contains(node->compat, node->compat_len, "arm,armv7-timer"))) {
        if (node->interrupts && node->interrupts_len >= 24U) {
            out->timer_irq = parse_gic_irq(node->interrupts + 12U, node->interrupts_len - 12U);
        }
        return;
    }

    /* Memory region */
    if ((strcmp(node->device_type, "memory") == 0 ||
         strncmp(node->name, "memory@", 7) == 0 ||
         strcmp(node->name, "memory") == 0) &&
        node->reg && entry_bytes > 0 && node->reg_len >= entry_bytes) {
        uint64_t base = translate_addr(stack, depth, read_cells(node->reg, p_ac));
        uint64_t size = read_cells(node->reg + p_ac * 4U, p_sc);
        if (out->ram_size == 0 || size > out->ram_size) {
            out->ram_base = base;
            out->ram_size = size;
        }
        return;
    }

    /* Hypervisor compatible string as fallback model when root has no model */
    if ((strcmp(node->name, "hypervisor") == 0 ||
         strncmp(node->name, "hypervisor@", 11) == 0) &&
        out->model[0] == '\0' && node->compat && node->compat_len > 0) {
        const char *s = (const char *)node->compat;
        size_t slen = strnlen(s, node->compat_len);
        if (slen > 0) {
            size_t copy = slen < sizeof(out->model) - 1 ? slen : sizeof(out->model) - 1;
            memcpy(out->model, s, copy);
            out->model[copy] = '\0';
        }
        return;
    }

    if (!node->compat || !node->reg || entry_bytes == 0 || node->reg_len < entry_bytes) {
        return;
    }

    /* UART */
    bool is_pl011 = compat_contains(node->compat, node->compat_len, "arm,pl011");
    bool is_other_uart = compat_contains(node->compat, node->compat_len, "brcm,bcm2835-aux-uart") ||
                         compat_contains(node->compat, node->compat_len, "ns16550");
    if (is_pl011 || is_other_uart) {
        if (!out->uart_is_pl011 || is_pl011) {
            if (!(out->uart_is_pl011 && out->uart_base != 0)) {
                uint64_t base = translate_addr(stack, depth, read_cells(node->reg, p_ac));
                out->uart_base = base;
                out->uart_irq = parse_gic_irq(node->interrupts, node->interrupts_len);
                out->uart_is_pl011 = is_pl011;
            }
        }
        return;
    }

    /* The real-time clock, an ARM PL031: the first one the tree names */
    if (compat_contains(node->compat, node->compat_len, "arm,pl031")) {
        if (out->rtc_base == 0) {
            out->rtc_base = translate_addr(stack, depth, read_cells(node->reg, p_ac));
        }
        return;
    }

    /* Interrupt controller (GICv2 / GIC-400 / GICv3; ignore GICv3 ITS child nodes) */
    bool is_gicv3 = compat_contains(node->compat, node->compat_len, "arm,gic-v3") &&
                    !compat_contains(node->compat, node->compat_len, "arm,gic-v3-its");
    bool is_gicv2 = compat_contains(node->compat, node->compat_len, "arm,cortex-a15-gic") ||
                    compat_contains(node->compat, node->compat_len, "arm,gic-400");
    if (is_gicv3 || is_gicv2) {
        out->gicd_base = translate_addr(stack, depth, read_cells(node->reg, p_ac));
        if (node->reg_len >= 2U * entry_bytes) {
            out->gicc_base = translate_addr(stack, depth,
                                            read_cells(node->reg + entry_bytes, p_ac));
        }
        out->gic_version = is_gicv3 ? 3U : 2U;
        return;
    }

    /* VirtIO MMIO devices */
    if (compat_contains(node->compat, node->compat_len, "virtio,mmio")) {
        if (out->num_virtio < FDT_MAX_VIRTIO) {
            struct fdt_virtio_dev *vd = &out->virtio[out->num_virtio++];
            vd->base = translate_addr(stack, depth, read_cells(node->reg, p_ac));
            vd->size = read_cells(node->reg + p_ac * 4U, p_sc);
            vd->irq  = parse_gic_irq(node->interrupts, node->interrupts_len);
        }
        return;
    }

    /* SD host controllers (BCM2711 "EMMC" and EMMC2).  The compatible list
     * in upstream DTBs is e.g. "brcm,bcm2711-emmc", "brcm,bcm2835-sdhci",
     * "brcm,sdhci-iproc" or "brcm,bcm2711-emmc2"; substring matching makes
     * one check cover them all. */
    if (compat_contains(node->compat, node->compat_len, "brcm,bcm2835-sdhci") ||
        compat_contains(node->compat, node->compat_len, "brcm,sdhci-iproc") ||
        compat_contains(node->compat, node->compat_len, "brcm,bcm2711-emmc")) {
        if (out->num_sdhci < FDT_MAX_SDHCI) {
            out->sdhci_base[out->num_sdhci] =
                translate_addr(stack, depth, read_cells(node->reg, p_ac));
            out->sdhci_irq[out->num_sdhci] =
                parse_gic_irq(node->interrupts, node->interrupts_len);
            out->num_sdhci++;
        }
        return;
    }

    /* Generic PCIe ECAM host bridge */
    if (compat_contains(node->compat, node->compat_len, "pci-host-ecam-generic")) {
        out->pci_ecam_base = translate_addr(stack, depth, read_cells(node->reg, p_ac));
        if (node->ranges_prop && node->ranges_len > 0 && node->addr_cells == 3U) {
            uint32_t c_ac = node->addr_cells;
            uint32_t c_sc = node->size_cells;
            uint32_t rbytes = (c_ac + p_ac + c_sc) * 4U;
            if (rbytes > 0) {
                uint32_t off = 0;
                while (off + rbytes <= node->ranges_len) {
                    uint32_t phys_hi = be32(node->ranges_prop + off);
                    uint32_t space   = (phys_hi >> 24) & 0x3U;
                    uint64_t cpu_addr = translate_addr(
                        stack, depth,
                        read_cells(node->ranges_prop + off + c_ac * 4U, p_ac));
                    if (space == 2U && out->pci_mmio32_base == 0) {
                        out->pci_mmio32_base = cpu_addr;
                    } else if (space == 3U && out->pci_mmio64_base == 0) {
                        out->pci_mmio64_base = cpu_addr;
                    }
                    off += rbytes;
                }
            }
        }
        if (node->imap_prop && node->imap_len > 0 && node->imask_prop && node->imask_len > 0) {
            st->pci_imap.imap       = node->imap_prop;
            st->pci_imap.imap_len   = node->imap_len;
            st->pci_imap.imask      = node->imask_prop;
            st->pci_imap.imask_len  = node->imask_len;
            st->pci_imap.addr_cells = node->addr_cells;
            st->pci_imap.irq_cells  = node->irq_cells;
        }
    }
}

bool fdt_valid(const void *dtb) {
    if (!dtb) {
        return false;
    }
    const uint8_t *b = (const uint8_t *)dtb;
    if (be32(b) != FDT_MAGIC) {
        return false;
    }
    uint32_t total = be32(b + 4);
    return total >= sizeof(struct fdt_header);
}

uint32_t fdt_total_size(const void *dtb) {
    if (!fdt_valid(dtb)) {
        return 0;
    }
    return be32((const uint8_t *)dtb + 4);
}

int fdt_parse_board(const void *dtb, struct fdt_board_info *out) {
    if (!out) {
        return -EINVAL;
    }
    memset(out, 0, sizeof(*out));
    if (!fdt_valid(dtb)) {
        return -EINVAL;
    }

    const uint8_t *base = (const uint8_t *)dtb;
    uint32_t total_size     = be32(base + 4);
    uint32_t off_struct     = be32(base + 8);
    uint32_t off_strings    = be32(base + 12);
    uint32_t size_strings   = be32(base + 32);
    uint32_t size_struct    = be32(base + 36);

    if (off_struct + size_struct > total_size || off_strings + size_strings > total_size) {
        return -EINVAL;
    }

    const uint8_t *p   = base + off_struct;
    const uint8_t *end = p + size_struct;
    const char *strings = (const char *)(base + off_strings);

    static struct fdt_node_ctx stack[FDT_MAX_DEPTH];
    struct fdt_parse_state st;
    memset(&st, 0, sizeof(st));
    int depth = -1;

    while (p + 4 <= end) {
        uint32_t tok = be32(p);
        p += 4;

        if (tok == FDT_NOP) {
            continue;
        }
        if (tok == FDT_END) {
            break;
        }
        if (tok == FDT_BEGIN_NODE) {
            /* Finalize parent before descending into children */
            if (depth >= 0 && depth < FDT_MAX_DEPTH) {
                process_node(stack, depth, &st, out);
            }
            const char *name = (const char *)p;
            size_t nlen = strnlen(name, (size_t)(end - p));
            p += ((nlen + 1U) + 3U) & ~3U;

            depth++;
            if (depth < FDT_MAX_DEPTH) {
                struct fdt_node_ctx *ctx = &stack[depth];
                memset(ctx, 0, sizeof(*ctx));
                strncpy(ctx->name, name, sizeof(ctx->name) - 1);
                ctx->addr_cells = 2U;
                ctx->size_cells = 1U;
            }
            continue;
        }
        if (tok == FDT_END_NODE) {
            if (depth >= 0 && depth < FDT_MAX_DEPTH) {
                process_node(stack, depth, &st, out);
            }
            if (depth >= 0) {
                depth--;
            }
            continue;
        }
        if (tok == FDT_PROP) {
            if (p + 8 > end) {
                return -EINVAL;
            }
            uint32_t plen    = be32(p);
            uint32_t nameoff = be32(p + 4);
            p += 8;
            if (p + plen > end || nameoff >= size_strings) {
                return -EINVAL;
            }
            const uint8_t *val = p;
            const char *pname = strings + nameoff;
            p += (plen + 3U) & ~3U;

            if (depth < 0 || depth >= FDT_MAX_DEPTH) {
                continue;
            }
            struct fdt_node_ctx *ctx = &stack[depth];

            if (depth == 0 && strcmp(pname, "model") == 0 && plen > 0) {
                size_t copy = plen < sizeof(out->model) - 1 ? plen : sizeof(out->model) - 1;
                memcpy(out->model, val, copy);
                out->model[copy] = '\0';
            } else if (depth == 1 && strcmp(ctx->name, "chosen") == 0 &&
                       strcmp(pname, "bootargs") == 0 && plen > 0) {
                /* The kernel command line (QEMU -append / boot scripts) */
                size_t copy = plen < sizeof(out->bootargs) - 1 ? plen : sizeof(out->bootargs) - 1;
                memcpy(out->bootargs, val, copy);
                out->bootargs[copy] = '\0';
            } else if (strcmp(pname, "#address-cells") == 0 && plen == 4) {
                ctx->addr_cells = be32(val);
                ctx->has_addr_cells = true;
            } else if (strcmp(pname, "#size-cells") == 0 && plen == 4) {
                ctx->size_cells = be32(val);
            } else if (strcmp(pname, "#interrupt-cells") == 0 && plen == 4) {
                ctx->irq_cells = be32(val);
            } else if ((strcmp(pname, "phandle") == 0 || strcmp(pname, "linux,phandle") == 0) && plen == 4) {
                ctx->phandle = be32(val);
            } else if (strcmp(pname, "interrupt-map") == 0) {
                ctx->imap_prop = val;
                ctx->imap_len  = plen;
            } else if (strcmp(pname, "interrupt-map-mask") == 0) {
                ctx->imask_prop = val;
                ctx->imask_len  = plen;
            } else if (strcmp(pname, "ranges") == 0) {
                ctx->ranges_prop = val;
                ctx->ranges_len  = plen;
                ctx->has_ranges = true;
                ctx->num_ranges = 0;
                uint32_t p_ac = (depth > 0) ? stack[depth - 1].addr_cells : 2U;
                uint32_t c_ac = ctx->addr_cells;
                uint32_t c_sc = ctx->size_cells;
                uint32_t rbytes = (c_ac + p_ac + c_sc) * 4U;
                if (c_ac <= 2U && rbytes > 0 && plen > 0) {
                    uint32_t off = 0;
                    while (off + rbytes <= plen && ctx->num_ranges < FDT_MAX_RANGES) {
                        struct fdt_range *r = &ctx->ranges[ctx->num_ranges++];
                        r->child_base  = read_cells(val + off, c_ac);
                        r->parent_base = read_cells(val + off + c_ac * 4U, p_ac);
                        r->size        = read_cells(val + off + (c_ac + p_ac) * 4U, c_sc);
                        off += rbytes;
                    }
                }
            } else if (strcmp(pname, "device_type") == 0 && plen > 0) {
                size_t copy = plen < sizeof(ctx->device_type) - 1 ? plen : sizeof(ctx->device_type) - 1;
                memcpy(ctx->device_type, val, copy);
                ctx->device_type[copy] = '\0';
            } else if (strcmp(pname, "status") == 0 && plen > 0) {
                size_t copy = plen < sizeof(ctx->status) - 1 ? plen : sizeof(ctx->status) - 1;
                memcpy(ctx->status, val, copy);
                ctx->status[copy] = '\0';
            } else if (strcmp(pname, "method") == 0 && plen > 0) {
                size_t copy = plen < sizeof(ctx->method) - 1 ? plen : sizeof(ctx->method) - 1;
                memcpy(ctx->method, val, copy);
                ctx->method[copy] = '\0';
            } else if (strcmp(pname, "enable-method") == 0 && plen > 0) {
                size_t copy = plen < sizeof(ctx->enable_method) - 1 ? plen : sizeof(ctx->enable_method) - 1;
                memcpy(ctx->enable_method, val, copy);
                ctx->enable_method[copy] = '\0';
            } else if (strcmp(pname, "cpu-release-addr") == 0 && (plen == 8 || plen == 4)) {
                ctx->has_release_addr = true;
                ctx->release_addr = (plen == 8) ? read_cells(val, 2U) : read_cells(val, 1U);
            } else if (strcmp(pname, "compatible") == 0) {
                ctx->compat = val;
                ctx->compat_len = plen;
            } else if (strcmp(pname, "reg") == 0) {
                ctx->reg = val;
                ctx->reg_len = plen;
            } else if (strcmp(pname, "interrupts") == 0) {
                ctx->interrupts = val;
                ctx->interrupts_len = plen;
            }
            continue;
        }
        return -EINVAL;
    }

    parse_pci_interrupt_map(&st, out);
    out->valid = true;
    return 0;
}
