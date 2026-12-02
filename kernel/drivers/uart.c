#include "uart.h"
#include "arch.h"
#include "gic.h"
#include "proc.h"

#define UART_DR     (UART0_BASE + 0x000UL)
#define UART_FR     (UART0_BASE + 0x018UL)
#define UART_LCR_H  (UART0_BASE + 0x02CUL)
#define UART_CR     (UART0_BASE + 0x030UL)
#define UART_IMSC   (UART0_BASE + 0x038UL)
#define UART_ICR    (UART0_BASE + 0x044UL)

#define UART_FR_RXFE (1U << 4)
#define UART_FR_TXFF (1U << 5)

#define UART_LCR_WLEN8 (3U << 5)
#define UART_CR_UARTEN (1U << 0)
#define UART_CR_TXE    (1U << 8)
#define UART_CR_RXE    (1U << 9)

#define UART_INT_RX    (1U << 4)
#define UART_INT_RT    (1U << 6)

#define RX_BUF_SIZE 256U

static char     rx_buf[RX_BUF_SIZE];
static uint32_t rx_head;
static uint32_t rx_tail;

static int uart_rx_chan;

void uart_init(void) {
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
    gic_enable_irq(IRQ_UART0);
}

void uart_putc(char c) {
    if (c == '\n') {
        while (mmio_read32(UART_FR) & UART_FR_TXFF) {
        }
        mmio_write32(UART_DR, '\r');
    }
    while (mmio_read32(UART_FR) & UART_FR_TXFF) {
    }
    mmio_write32(UART_DR, (uint32_t)(uint8_t)c);
}

void uart_puts(const char *s) {
    while (*s) {
        uart_putc(*s++);
    }
}

static void uart_rx_push(char c) {
    uint32_t next = (rx_head + 1U) % RX_BUF_SIZE;
    if (next != rx_tail) {
        rx_buf[rx_head] = c;
        rx_head = next;
    }
}

static void uart_drain_hw(void) {
    bool got = false;
    while (!(mmio_read32(UART_FR) & UART_FR_RXFE)) {
        char c = (char)(mmio_read32(UART_DR) & 0xFFU);
        if (c == 0x03) {
            pid_t fg = proc_get_fg_pid();
            if (fg > 0) {
                uart_puts("^C\n");
                proc_kill(fg, SIGINT);
                continue;
            }
        }
        uart_rx_push(c);
        got = true;
    }
    if (got) {
        proc_wakeup(&uart_rx_chan);
    }
}

void uart_handle_irq(void) {
    uart_drain_hw();
    mmio_write32(UART_ICR, UART_INT_RX | UART_INT_RT);
}

int uart_getc_nonblock(void) {
    uart_drain_hw();
    if (rx_head == rx_tail) {
        return -1;
    }
    char c = rx_buf[rx_tail];
    rx_tail = (rx_tail + 1U) % RX_BUF_SIZE;
    return (int)(uint8_t)c;
}

int uart_getc(void) {
    for (;;) {
        int c = uart_getc_nonblock();
        if (c >= 0) {
            return c;
        }
        struct proc *p = proc_current();
        if (p) {
            if (p->sig_pending != 0) {
                return -EINTR;
            }
            proc_sleep(&uart_rx_chan);
        }
    }
}
