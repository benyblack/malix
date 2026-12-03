#include "uart.h"
#include "arch.h"
#include "board.h"
#include "gic.h"
#include "kstring.h"
#include "poll.h"
#include "kprintf.h"
#include "proc.h"
#include "spinlock.h"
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

#define RX_BUF_SIZE 512U

struct spinlock        uart_tx_lock = SPINLOCK_INIT;
static struct spinlock uart_rx_lock = SPINLOCK_INIT;

static char     rx_buf[RX_BUF_SIZE];
static uint32_t rx_head;
static uint32_t rx_tail;

static int uart_rx_chan;

void uart_init(void) {
    spin_init(&uart_tx_lock);
    spin_init(&uart_rx_lock);

    rx_head = 0;
    rx_tail = 0;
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

static void uart_rx_push_locked(char c) {
    uint32_t next = (rx_head + 1U) % RX_BUF_SIZE;
    if (next != rx_tail) {
        rx_buf[rx_head] = c;
        rx_head = next;
    }
}

struct uart_rx_ctx {
    bool *ctrlc_out;
    bool *ctrlz_out;
    bool  got;
};

static void uart_rx_accept_locked(char c, void *ctx_ptr) {
    struct uart_rx_ctx *ctx = (struct uart_rx_ctx *)ctx_ptr;
    if (c == 0x03 || c == 0x1A) {
        /* Ctrl-C / Ctrl-Z: consumed by the tty as signal generators when a
         * foreground group exists; otherwise passed through to the reader */
        if (tty_has_foreground()) {
            if (c == 0x03) {
                if (ctx->ctrlc_out) {
                    *ctx->ctrlc_out = true;
                }
            } else {
                if (ctx->ctrlz_out) {
                    *ctx->ctrlz_out = true;
                }
            }
            return;
        }
    }
    uart_rx_push_locked(c);
    ctx->got = true;
}

static bool uart_drain_hw_locked(bool *ctrlc_out, bool *ctrlz_out) {
    struct uart_rx_ctx ctx = { .ctrlc_out = ctrlc_out, .ctrlz_out = ctrlz_out, .got = false };

    if (uart_use_pl011) {
        while (!(mmio_read32(UART_FR) & UART_FR_RXFE)) {
            char c = (char)(mmio_read32(UART_DR) & 0xFFU);
            uart_rx_accept_locked(c, &ctx);
        }
    } else if (virtio_console_active()) {
        virtio_console_drain_rx(uart_rx_accept_locked, &ctx);
    }

    if (ctx.got) {
        proc_wakeup(&uart_rx_chan);
        poll_wake(); /* console input readiness for poll/select/epoll */
    }
    return ctx.got;
}

static void uart_handle_ctrlc(void) {
    /* Deliver SIGINT to every process in the terminal's foreground group */
    uart_puts("^C\n");
    tty_signal_fg_pgrp(SIGINT);
}

static void uart_handle_ctrlz(void) {
    /* Deliver SIGTSTP to every process in the terminal's foreground group */
    uart_puts("^Z");
    tty_signal_fg_pgrp(SIGTSTP);
}

void uart_handle_irq(void) {
    bool ctrlc = false;
    bool ctrlz = false;
    uint64_t daif = spin_lock_irqsave(&uart_rx_lock);
    if (!uart_use_pl011 && virtio_console_active()) {
        virtio_console_ack_isr();
    }
    uart_drain_hw_locked(&ctrlc, &ctrlz);
    if (uart_use_pl011) {
        mmio_write32(UART_ICR, UART_INT_RX | UART_INT_RT);
    }
    spin_unlock_irqrestore(&uart_rx_lock, daif);
    if (ctrlc) {
        uart_handle_ctrlc();
    }
    if (ctrlz) {
        uart_handle_ctrlz();
    }
}

void uart_poll_rx(void) {
    if (uart_use_pl011 || !virtio_console_active()) {
        return;
    }
    if (!virtio_console_has_rx()) {
        return;
    }
    bool ctrlc = false;
    bool ctrlz = false;
    uint64_t daif = spin_lock_irqsave(&uart_rx_lock);
    uart_drain_hw_locked(&ctrlc, &ctrlz);
    spin_unlock_irqrestore(&uart_rx_lock, daif);
    if (ctrlc) {
        uart_handle_ctrlc();
    }
    if (ctrlz) {
        uart_handle_ctrlz();
    }
}

/* Bytes currently buffered in the RX ring (for FIONREAD / O_NONBLOCK) */
int uart_rx_available(void) {
    uint64_t daif = spin_lock_irqsave(&uart_rx_lock);
    int n;
    if (rx_head >= rx_tail) {
        n = (int)(rx_head - rx_tail);
    } else {
        n = (int)(RX_BUF_SIZE - rx_tail + rx_head);
    }
    spin_unlock_irqrestore(&uart_rx_lock, daif);
    return n;
}

int uart_getc_nonblock(void) {
    bool ctrlc = false;
    bool ctrlz = false;
    uint64_t daif = spin_lock_irqsave(&uart_rx_lock);
    uart_drain_hw_locked(&ctrlc, &ctrlz);
    int res = -1;
    if (rx_head != rx_tail) {
        char c = rx_buf[rx_tail];
        rx_tail = (rx_tail + 1U) % RX_BUF_SIZE;
        res = (int)(uint8_t)c;
    }
    spin_unlock_irqrestore(&uart_rx_lock, daif);
    if (ctrlc) {
        uart_handle_ctrlc();
    }
    if (ctrlz) {
        uart_handle_ctrlz();
    }
    return res;
}

int uart_getc(void) {
    for (;;) {
        bool ctrlc = false;
        bool ctrlz = false;
        spin_lock(&uart_rx_lock);
        uart_drain_hw_locked(&ctrlc, &ctrlz);
        if (rx_head != rx_tail) {
            char c = rx_buf[rx_tail];
            rx_tail = (rx_tail + 1U) % RX_BUF_SIZE;
            spin_unlock(&uart_rx_lock);
            if (ctrlc) {
                uart_handle_ctrlc();
            }
            if (ctrlz) {
                uart_handle_ctrlz();
            }
            return (int)(uint8_t)c;
        }
        if (ctrlc) {
            spin_unlock(&uart_rx_lock);
            uart_handle_ctrlc();
            continue;
        }
        if (ctrlz) {
            spin_unlock(&uart_rx_lock);
            uart_handle_ctrlz();
            continue;
        }
        struct proc *p = proc_current();
        if (p) {
            if (sig_actionable_mask(p) != 0) {
                spin_unlock(&uart_rx_lock);
                return -EINTR;
            }
            if (tty_background_reader(p)) {
                /* POSIX: background processes reading the controlling terminal
                 * get SIGTTIN and stop (checked again after resume) */
                spin_unlock(&uart_rx_lock);
                proc_kill(p->pid, SIGTTIN);
                return -EINTR;
            }
            proc_sleep_unlock(&uart_rx_chan, &uart_rx_lock);
        }
        spin_unlock(&uart_rx_lock);
    }
}
