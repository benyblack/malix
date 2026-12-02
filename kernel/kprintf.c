#include "kprintf.h"
#include "arch.h"
#include "uart.h"
#include <stdarg.h>

static void print_uint(uint64_t val, int base, bool upper, int width, char pad) {
    static const char digits_lo[] = "0123456789abcdef";
    static const char digits_hi[] = "0123456789ABCDEF";
    const char *digits = upper ? digits_hi : digits_lo;
    char buf[32];
    int i = 0;

    if (val == 0) {
        buf[i++] = '0';
    } else {
        while (val > 0) {
            buf[i++] = digits[val % (uint64_t)base];
            val /= (uint64_t)base;
        }
    }

    while (i < width) {
        uart_putc(pad);
        width--;
    }
    while (i > 0) {
        uart_putc(buf[--i]);
    }
}

static void kvprintf(const char *fmt, va_list ap) {
    for (; *fmt; fmt++) {
        if (*fmt != '%') {
            uart_putc(*fmt);
            continue;
        }
        fmt++;
        char pad = ' ';
        int width = 0;
        if (*fmt == '0') {
            pad = '0';
            fmt++;
        }
        while (*fmt >= '0' && *fmt <= '9') {
            width = width * 10 + (*fmt - '0');
            fmt++;
        }
        bool is_long = false;
        if (*fmt == 'l') {
            is_long = true;
            fmt++;
            if (*fmt == 'l') {
                fmt++;
            }
        }
        switch (*fmt) {
        case 'c':
            uart_putc((char)va_arg(ap, int));
            break;
        case 's': {
            const char *s = va_arg(ap, const char *);
            if (!s) {
                s = "(null)";
            }
            int len = 0;
            while (s[len]) {
                len++;
            }
            uart_puts(s);
            while (len < width) {
                uart_putc(' ');
                len++;
            }
            break;
        }
        case 'd':
        case 'i': {
            int64_t v = is_long ? va_arg(ap, int64_t) : (int64_t)va_arg(ap, int);
            uint64_t uv;
            if (v < 0) {
                uart_putc('-');
                uv = (uint64_t)(-(v + 1)) + 1UL;
                if (width > 0) {
                    width--;
                }
            } else {
                uv = (uint64_t)v;
            }
            print_uint(uv, 10, false, width, pad);
            break;
        }
        case 'u': {
            uint64_t v = is_long ? va_arg(ap, uint64_t) : (uint64_t)va_arg(ap, unsigned int);
            print_uint(v, 10, false, width, pad);
            break;
        }
        case 'x': {
            uint64_t v = is_long ? va_arg(ap, uint64_t) : (uint64_t)va_arg(ap, unsigned int);
            print_uint(v, 16, false, width, pad);
            break;
        }
        case 'X': {
            uint64_t v = is_long ? va_arg(ap, uint64_t) : (uint64_t)va_arg(ap, unsigned int);
            print_uint(v, 16, true, width, pad);
            break;
        }
        case 'p': {
            uint64_t v = (uint64_t)va_arg(ap, void *);
            uart_puts("0x");
            print_uint(v, 16, false, 16, '0');
            break;
        }
        case '%':
            uart_putc('%');
            break;
        default:
            uart_putc('%');
            if (*fmt) {
                uart_putc(*fmt);
            }
            break;
        }
    }
}

void kprintf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    kvprintf(fmt, ap);
    va_end(ap);
}

void kputs(const char *s) {
    uart_puts(s);
    uart_putc('\n');
}

void kpanic(const char *fmt, ...) {
    irq_disable();
    uart_puts("\n[KERNEL PANIC] ");
    va_list ap;
    va_start(ap, fmt);
    kvprintf(fmt, ap);
    va_end(ap);
    uart_puts("\nSystem halted.\n");
    for (;;) {
        cpu_wfi();
    }
}
