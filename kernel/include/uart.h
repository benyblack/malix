#ifndef MALIX_UART_H
#define MALIX_UART_H

#include <malix/types.h>

void uart_init(void);
void uart_enable_irq(void);
void uart_putc(char c);
void uart_puts(const char *s);
int  uart_getc_nonblock(void);
int  uart_getc(void);
void uart_handle_irq(void);

#endif /* MALIX_UART_H */
