#include "uart.h"
#include "arch.h"
#include "board.h"
#include "gic.h"
#include "proc.h"
#include "spinlock.h"

static uintptr_t uart_base;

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

#define RX_BUF_SIZE 256U

struct spinlock        uart_tx_lock = SPINLOCK_INIT;
static struct spinlock uart_rx_lock = SPINLOCK_INIT;

static char     rx_buf[RX_BUF_SIZE];
static uint32_t rx_head;
static uint32_t rx_tail;

static int uart_rx_chan;

void uart_init(void) {
    uart_base = PHYS_TO_VIRT(g_board.uart_pa);

    spin_init(&uart_tx_lock);
    spin_init(&uart_rx_lock);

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

    rx_head = 0;
    rx_tail = 0;
}

void uart_enable_irq(void) {
    mmio_write32(UART_ICR, 0x7FFU);
    mmio_write32(UART_IMSC, UART_INT_RX | UART_INT_RT);
    if (g_board.uart_irq != 0) {
        gic_enable_irq(g_board.uart_irq);
    }
}

void uart_putc_raw(char c) {
    if (c == '\n') {
        while (mmio_read32(UART_FR) & UART_FR_TXFF) {
        }
        mmio_write32(UART_DR, '\r');
    }
    while (mmio_read32(UART_FR) & UART_FR_TXFF) {
    }
    mmio_write32(UART_DR, (uint32_t)(uint8_t)c);
}

void uart_puts_raw(const char *s) {
    while (*s) {
        uart_putc_raw(*s++);
    }
}

void uart_putc(char c) {
    uint64_t daif = spin_lock_irqsave(&uart_tx_lock);
    uart_putc_raw(c);
    spin_unlock_irqrestore(&uart_tx_lock, daif);
}

void uart_puts(const char *s) {
    uint64_t daif = spin_lock_irqsave(&uart_tx_lock);
    uart_puts_raw(s);
    spin_unlock_irqrestore(&uart_tx_lock, daif);
}

void uart_write_buf(const char *buf, size_t len) {
    uint64_t daif = spin_lock_irqsave(&uart_tx_lock);
    for (size_t i = 0; i < len; i++) {
        uart_putc_raw(buf[i]);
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

static bool uart_drain_hw_locked(bool *ctrlc_out) {
    bool got = false;
    while (!(mmio_read32(UART_FR) & UART_FR_RXFE)) {
        char c = (char)(mmio_read32(UART_DR) & 0xFFU);
        if (c == 0x03) {
            pid_t fg = proc_get_fg_pid();
            if (fg > 0) {
                if (ctrlc_out) {
                    *ctrlc_out = true;
                }
                continue;
            }
        }
        uart_rx_push_locked(c);
        got = true;
    }
    if (got) {
        proc_wakeup(&uart_rx_chan);
    }
    return got;
}

static void uart_handle_ctrlc(void) {
    pid_t fg = proc_get_fg_pid();
    if (fg > 0) {
        uart_puts("^C\n");
        proc_kill(fg, SIGINT);
    }
}

void uart_handle_irq(void) {
    bool ctrlc = false;
    uint64_t daif = spin_lock_irqsave(&uart_rx_lock);
    uart_drain_hw_locked(&ctrlc);
    mmio_write32(UART_ICR, UART_INT_RX | UART_INT_RT);
    spin_unlock_irqrestore(&uart_rx_lock, daif);
    if (ctrlc) {
        uart_handle_ctrlc();
    }
}

int uart_getc_nonblock(void) {
    bool ctrlc = false;
    uint64_t daif = spin_lock_irqsave(&uart_rx_lock);
    uart_drain_hw_locked(&ctrlc);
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
    return res;
}

int uart_getc(void) {
    for (;;) {
        bool ctrlc = false;
        spin_lock(&uart_rx_lock);
        uart_drain_hw_locked(&ctrlc);
        if (rx_head != rx_tail) {
            char c = rx_buf[rx_tail];
            rx_tail = (rx_tail + 1U) % RX_BUF_SIZE;
            spin_unlock(&uart_rx_lock);
            if (ctrlc) {
                uart_handle_ctrlc();
            }
            return (int)(uint8_t)c;
        }
        if (ctrlc) {
            spin_unlock(&uart_rx_lock);
            uart_handle_ctrlc();
            continue;
        }
        struct proc *p = proc_current();
        if (p) {
            if (p->sig_pending != 0) {
                spin_unlock(&uart_rx_lock);
                return -EINTR;
            }
            proc_sleep_unlock(&uart_rx_chan, &uart_rx_lock);
        }
        spin_unlock(&uart_rx_lock);
    }
}
