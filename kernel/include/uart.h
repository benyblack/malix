#ifndef MALIX_UART_H
#define MALIX_UART_H

#include <malix/types.h>
#include "spinlock.h"

extern struct spinlock uart_tx_lock;

void uart_init(void);
void uart_enable_irq(void);
void uart_putc_raw(char c);
void uart_puts_raw(const char *s);
void uart_flush(void);
void uart_putc(char c);
void uart_puts(const char *s);
void uart_write_buf(const char *buf, size_t len);
int  uart_getc_nonblock(void);
int  uart_rx_available(void);
int  uart_getc(void);
void uart_handle_irq(void);
void uart_poll_rx(void);

#endif /* MALIX_UART_H */
