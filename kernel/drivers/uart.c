#include "uart.h"
#include "arch.h"
#include "board.h"
#include "gic.h"
#include "kstring.h"
#include "poll.h"
#include "proc.h"
#include "spinlock.h"
#include "tty.h"
#include "virtio_console.h"

static uintptr_t uart_base;
static bool      uart_use_pl011;

#define UART_DR     (uart_base + 0x000UL)
#define UART_FR     (uart_base + 0x018UL)
#define UART_LCR_H  (uart_base + 0x02CUL)
#define UART_CR     (uart_base + 0x030UL)
#define UART_IMSC   (uart_base + 0x038UL)
#define UART_ICR    (uart_base + 0x044UL)

#define UART_FR_RXFE (1U << 4)
#define UART_FR_TXFF (1U << 5)

#define UART_LCR_WLEN8 (3U << 5)
#define UART_CR_UARTEN (1U << 0)
#define UART_CR_TXE    (1U << 8)
#define UART_CR_RXE    (1U << 9)

#define UART_INT_RX    (1U << 4)
#define UART_INT_RT    (1U << 6)

struct spinlock        uart_tx_lock = SPINLOCK_INIT;
static struct spinlock uart_rx_lock = SPINLOCK_INIT;

void uart_init(void) {
    spin_init(&uart_tx_lock);
    spin_init(&uart_rx_lock);

    uart_base = 0;
    uart_use_pl011 = false;

    if (g_board.uart_is_pl011 && g_board.uart_pa != 0) {
        uart_base = PHYS_TO_VIRT(g_board.uart_pa);
        uart_use_pl011 = true;

        /* Disable UART during configuration */
        mmio_write32(UART_CR, 0);
        /* Clear pending interrupts */
        mmio_write32(UART_ICR, 0x7FFU);
        /* 8N1, FIFO disabled so every RX byte fires RXIM immediately */
        mmio_write32(UART_LCR_H, UART_LCR_WLEN8);
        /* Mask interrupts until GIC is ready */
        mmio_write32(UART_IMSC, 0);
        /* Enable UART TX and RX */
        mmio_write32(UART_CR, UART_CR_UARTEN | UART_CR_TXE | UART_CR_RXE);
    } else if (g_board.pci_ecam_pa != 0) {
        (void)virtio_console_init();
    }
}

void uart_enable_irq(void) {
    if (uart_use_pl011) {
        mmio_write32(UART_ICR, 0x7FFU);
        mmio_write32(UART_IMSC, UART_INT_RX | UART_INT_RT);
        if (g_board.uart_irq != 0) {
            gic_enable_irq(g_board.uart_irq);
        }
    } else if (virtio_console_active()) {
        virtio_console_ack_isr();
        if (g_board.uart_irq != 0) {
            gic_enable_irq(g_board.uart_irq);
        }
    }
}

void uart_putc_raw(char c) {
    if (uart_use_pl011) {
        if (c == '\n') {
            while (mmio_read32(UART_FR) & UART_FR_TXFF) {
            }
            mmio_write32(UART_DR, '\r');
        }
        while (mmio_read32(UART_FR) & UART_FR_TXFF) {
        }
        mmio_write32(UART_DR, (uint32_t)(uint8_t)c);
    } else if (virtio_console_active()) {
        virtio_console_putc_raw(c);
    }
}

void uart_puts_raw(const char *s) {
    if (!s) {
        return;
    }
    if (uart_use_pl011) {
        while (*s) {
            uart_putc_raw(*s++);
        }
    } else if (virtio_console_active()) {
        while (*s) {
            virtio_console_putc_raw(*s++);
        }
    }
}

void uart_flush(void) {
    if (!uart_use_pl011 && virtio_console_active()) {
        virtio_console_flush();
    }
}

void uart_putc(char c) {
    uint64_t daif = spin_lock_irqsave(&uart_tx_lock);
    uart_putc_raw(c);
    uart_flush();
    spin_unlock_irqrestore(&uart_tx_lock, daif);
}

void uart_puts(const char *s) {
    uint64_t daif = spin_lock_irqsave(&uart_tx_lock);
    if (uart_use_pl011) {
        uart_puts_raw(s);
    } else if (virtio_console_active() && s) {
        virtio_console_write_raw(s, strlen(s));
    }
    spin_unlock_irqrestore(&uart_tx_lock, daif);
}

void uart_write_buf(const char *buf, size_t len) {
    uint64_t daif = spin_lock_irqsave(&uart_tx_lock);
    if (uart_use_pl011) {
        for (size_t i = 0; i < len; i++) {
            uart_putc_raw(buf[i]);
        }
    } else if (virtio_console_active()) {
        virtio_console_write_raw(buf, len);
    }
    spin_unlock_irqrestore(&uart_tx_lock, daif);
}

/* --- RX: every byte goes straight into the console tty, which owns the
 * line discipline, ISIG visuals (^C/^Z) and input queueing --- */

struct uart_rx_ctx {
    uint32_t count;
};

static void uart_rx_accept_locked(char c, void *ctx_ptr) {
    struct uart_rx_ctx *ctx = (struct uart_rx_ctx *)ctx_ptr;
    tty_console_input(c);
    ctx->count++;
}

static bool uart_drain_hw_locked(void) {
    struct uart_rx_ctx ctx = { .count = 0 };

    if (uart_use_pl011) {
        while (!(mmio_read32(UART_FR) & UART_FR_RXFE)) {
            char c = (char)(mmio_read32(UART_DR) & 0xFFU);
            uart_rx_accept_locked(c, &ctx);
        }
    } else if (virtio_console_active()) {
        virtio_console_drain_rx(uart_rx_accept_locked, &ctx);
    }

    return ctx.count > 0;
}

void uart_handle_irq(void) {
    uint64_t daif = spin_lock_irqsave(&uart_rx_lock);
    if (!uart_use_pl011 && virtio_console_active()) {
        virtio_console_ack_isr();
    }
    uart_drain_hw_locked();
    if (uart_use_pl011) {
        /* The receive interrupt announces an event, not a level: QEMU's
         * PL011 raises it when the FIFO fill level reaches the trigger, so
         * a character arriving between the drain and the clear is cleared
         * with the interrupt and no later arrival raises it again (the
         * console then never reads another byte).  Look once more after
         * the clear and keep draining until the FIFO stays empty. */
        for (;;) {
            mmio_write32(UART_ICR, UART_INT_RX | UART_INT_RT);
            if (mmio_read32(UART_FR) & UART_FR_RXFE) {
                break;
            }
            uart_drain_hw_locked();
        }
    }
    spin_unlock_irqrestore(&uart_rx_lock, daif);
}

void uart_poll_rx(void) {
    if (uart_use_pl011 || !virtio_console_active()) {
        return;
    }
    if (!virtio_console_has_rx()) {
        return;
    }
    uint64_t daif = spin_lock_irqsave(&uart_rx_lock);
    uart_drain_hw_locked();
    spin_unlock_irqrestore(&uart_rx_lock, daif);
}

/* Console input bytes currently buffered in the tty (FIONREAD / poll) */
int uart_rx_available(void) {
    return tty_console_rx_available();
}
