#include "tty.h"
#include "arch.h"
#include "kprintf.h"
#include "kstring.h"
#include "poll.h"
#include "proc.h"
#include "spinlock.h"
#include "syscall.h"
#include "timer.h"
#include "fs.h"
#include "uart.h"

/* Terminal line discipline and PTY pairs.
 *
 * Locking: each tty has a spinlock guarding its queues and flags.  Reader
 * and writer threads sleep on the per-tty rx/tx channels with the tty lock
 * held (raw-released across the swtch handoff); the UART interrupt pushes
 * console bytes in under the same lock (irqsave), which is safe because
 * the sleep side holds it via spin_lock (push_off) and the raw release.
 * Every queue transition also calls poll_wake() for the poll/epoll engine. */

static struct tty ttys[TTY_COUNT];
static int tty_rx_chans[TTY_COUNT];
static int tty_tx_chans[TTY_COUNT];

/* Linux ioctl numbers used here */
#define T_TCGETS     0x5401U
#define T_TCSETS     0x5402U
#define T_TCSETSW    0x5403U
#define T_TCSETSF    0x5404U
#define T_TIOCGWINSZ 0x5413U
#define T_TIOCSWINSZ 0x5414U
#define T_TIOCGPTN   0x80045430U
#define T_TIOCSPTLCK 0x40045431U
#define T_TIOCGDEV   0x80045432U
#define T_TIOCPKT    0x5420U
#define T_TIOCSCTTY  0x540EU
#define T_TIOCNOTTY  0x5422U

static void tty_cooked_defaults(struct ktermios *t) {
    memset(t, 0, sizeof(*t));
    t->c_iflag = TIO_ICRNL | TIO_IXON;
    t->c_oflag = TIO_OPOST | TIO_ONLCR;
    t->c_cflag = 0x4BU; /* B38400 | CS8 | CREAD | HUPCL */
    t->c_lflag = TIO_ISIG | TIO_ICANON | TIO_ECHO | TIO_ECHOE | TIO_ECHOK |
                 TIO_ECHOCTL | TIO_IEXTEN;
    t->c_line  = 0;
    t->c_cc[VINTR]  = 0x03;
    t->c_cc[VQUIT]  = 0x1C;
    t->c_cc[VERASE] = 0x7F;
    t->c_cc[VKILL]  = 0x15;
    t->c_cc[VEOF]   = 0x04;
    t->c_cc[VTIME]  = 0;
    t->c_cc[VMIN]   = 1;
    t->c_cc[VSTART] = 0x11;
    t->c_cc[VSTOP]  = 0x13;
    t->c_cc[VSUSP]  = 0x1A;
    t->c_cc[VLNEXT] = 0x16;
    t->c_cc[VWERASE] = 0x17;
    t->c_ispeed = 38400;
    t->c_ospeed = 38400;
}

/* Console compatibility: raw input (ICANON|ECHO off, ICRNL off), ISIG on,
 * output passed through to the UART layer unchanged */
static void tty_console_defaults(struct ktermios *t) {
    memset(t, 0, sizeof(*t));
    t->c_iflag = 0;
    t->c_oflag = 0;
    t->c_cflag = 0x4BU;
    t->c_lflag = TIO_ISIG;
    t->c_line  = 0;
    t->c_cc[VINTR]  = 0x03;
    t->c_cc[VQUIT]  = 0x1C;
    t->c_cc[VERASE] = 0x7F;
    t->c_cc[VKILL]  = 0x15;
    t->c_cc[VEOF]   = 0x04;
    t->c_cc[VTIME]  = 0;
    t->c_cc[VMIN]   = 1;
    t->c_cc[VSTART] = 0x11;
    t->c_cc[VSTOP]  = 0x13;
    t->c_cc[VSUSP]  = 0x1A;
    t->c_ispeed = 38400;
    t->c_ospeed = 38400;
}

void tty_init(void) {
    memset(ttys, 0, sizeof(ttys));
    for (int i = 0; i < TTY_COUNT; i++) {
        spin_init(&ttys[i].lock);
        ttys[i].index = i;
        ttys[i].rx_chan = 0;
        ttys[i].tx_chan = 0;
        tty_rx_chans[i] = 0;
        tty_tx_chans[i] = 0;
        ttys[i].ws_row = 24;
        ttys[i].ws_col = 80;
    }
    ttys[TTY_CONSOLE].used = true;
    ttys[TTY_CONSOLE].is_pty = false;
    tty_console_defaults(&ttys[TTY_CONSOLE].termios);
    for (int i = 1; i < TTY_COUNT; i++) {
        ttys[i].is_pty = true;
        tty_cooked_defaults(&ttys[i].termios);
    }

    /* Register the pty device nodes: /dev/ptmx (makedev(5,2)) and
     * /dev/pts/N (makedev(136,N)); grantpt's stat finds them here */
    if (vfs_register_dev_rdev("ptmx", 5, 2) < 0) {
        kprintf("[tty]  failed to register /dev/ptmx\n");
    }
    for (int i = 0; i < TTY_PTY_COUNT; i++) {
        char name[8];
        strcpy(name, "pts/x");
        name[4] = (char)('0' + i);
        if (vfs_register_dev_rdev(name, 136, (uint16_t)i) < 0) {
            kprintf("[tty]  failed to register /dev/pts/%d\n", i);
        }
    }
}

struct tty *tty_get(int index) {
    if (index < 0 || index >= TTY_COUNT) {
        return NULL;
    }
    return &ttys[index];
}

struct tty *tty_console(void) {
    return &ttys[TTY_CONSOLE];
}

struct tty *tty_pty_alloc(void) {
    for (int i = 1; i < TTY_COUNT; i++) {
        struct tty *t = &ttys[i];
        uint64_t daif = spin_lock_irqsave(&t->lock);
        if (!t->used) {
            memset(t->line, 0, sizeof(t->line));
            t->in_r = t->in_w = 0;
            t->out_r = t->out_w = 0;
            t->line_len = 0;
            t->lit_next = false;
            t->eof_pending = false;
            t->flow_stopped = false;
            t->session = 0;
            t->fg_pgrp = 0;
            t->master_open = 0;
            t->slave_open = 0;
            t->hup_slave = false;
            t->hup_master = false;
            t->pty_locked = false;
            tty_cooked_defaults(&t->termios);
            t->used = true;
            spin_unlock_irqrestore(&t->lock, daif);
            return t;
        }
        spin_unlock_irqrestore(&t->lock, daif);
    }
    return NULL;
}

static uint32_t inq_avail(const struct tty *t) {
    return t->in_w - t->in_r;
}

static uint32_t outq_avail(const struct tty *t) {
    return t->out_w - t->out_r;
}

/* Push a byte into the master-read queue (slave output / echo) */
static void outq_push_locked(struct tty *t, uint8_t c) {
    if (outq_avail(t) >= TTY_OUTQ_SIZE) {
        return; /* drop when full (master not reading) */
    }
    t->out_q[t->out_w % TTY_OUTQ_SIZE] = c;
    t->out_w++;
}

/* Push a byte into the slave-read queue (line delivered) */
static void inq_push_locked(struct tty *t, uint8_t c) {
    if (inq_avail(t) >= TTY_INQ_SIZE) {
        return;
    }
    t->in_q[t->in_w % TTY_INQ_SIZE] = c;
    t->in_w++;
}

/* Echo one byte per termios (into out_q for ptys, straight UART for the
 * console).  tty lock held. */
static void echo_byte_locked(struct tty *t, uint8_t c) {
    if (!(t->termios.c_lflag & TIO_ECHO)) {
        return;
    }
    bool echoctl = (t->termios.c_lflag & TIO_ECHOCTL) != 0;
    if (c == '\n') {
        if (t->is_pty) {
            outq_push_locked(t, '\n');
            if (t->termios.c_oflag & TIO_ONLCR) {
                /* ONLCR handled by the output path; the echo of the line
                 * terminator must match, so push the same translation */
            }
        } else {
            uart_puts("\n"); /* uart layer translates to \r\n */
        }
        return;
    }
    if (c < 0x20U && c != '\t' && echoctl) {
        if (t->is_pty) {
            outq_push_locked(t, '^');
            outq_push_locked(t, (uint8_t)(c + 0x40U));
        } else {
            char buf[2] = { '^', (char)(c + 0x40U) };
            uart_puts(buf);
        }
        return;
    }
    if (c == 0x7FU && echoctl) {
        if (t->is_pty) {
            outq_push_locked(t, '^');
            outq_push_locked(t, '?');
        } else {
            uart_puts("^?");
        }
        return;
    }
    if (t->is_pty) {
        outq_push_locked(t, c);
    } else {
        uart_write_buf((const char *)&c, 1);
    }
}

static void erase_echo_locked(struct tty *t) {
    if (!(t->termios.c_lflag & TIO_ECHO) || !(t->termios.c_lflag & TIO_ECHOE)) {
        return;
    }
    if (t->is_pty) {
        outq_push_locked(t, '\b');
        outq_push_locked(t, ' ');
        outq_push_locked(t, '\b');
    } else {
        uart_puts("\b \b");
    }
}

/* Signal the tty's foreground pgrp (every thread via kill_pgrp) */
static void tty_signal_fg(struct tty *t, int sig) {
    if (t->fg_pgrp <= 0) {
        return;
    }
    proc_kill_pgrp(t->fg_pgrp, sig);
}

/* Deliver the assembled canonical line to the slave queue.  Returns false
 * when the queue has no room (line stays pending).  tty lock held. */
static bool line_deliver_locked(struct tty *t) {
    if (t->line_len + 1 > TTY_INQ_SIZE - inq_avail(t)) {
        return false;
    }
    for (uint32_t i = 0; i < t->line_len; i++) {
        inq_push_locked(t, t->line[i]);
    }
    t->line_len = 0;
    return true;
}

static void line_erase_char_locked(struct tty *t) {
    if (t->line_len == 0) {
        return;
    }
    t->line_len--;
    erase_echo_locked(t);
}

static void line_erase_word_locked(struct tty *t) {
    bool moved = false;
    while (t->line_len > 0) {
        uint8_t c = t->line[t->line_len - 1];
        if (!moved && (c == ' ' || c == '\t')) {
            /* trailing whitespace is erased too */
        } else if (c == ' ' || c == '\t') {
            break;
        }
        moved = true;
        t->line_len--;
        erase_echo_locked(t);
    }
}

/* Console echo of an ISIG char keeps the historical visuals (^C/^Z) even
 * though the console has ECHO off */
static void console_sig_echo(int sig) {
    /* historical console visuals: ^C\n for SIGINT, ^Z for SIGTSTP */
    if (sig == SIGINT) {
        uart_puts("^C\n");
    } else if (sig == SIGQUIT) {
        uart_puts("^\\\n");
    } else {
        uart_puts("^Z");
    }
}

/* Line-discipline input processing: one byte from the master (pty) or the
 * UART (console).  tty lock held. */
static void tty_input_locked(struct tty *t, uint8_t c) {
    struct ktermios *ti = &t->termios;

    if (ti->c_iflag & TIO_ISTRIP) {
        c &= 0x7FU;
    }
    if (ti->c_iflag & TIO_IXON) {
        if (c == ti->c_cc[VSTOP]) {
            t->flow_stopped = true;
            return;
        }
        if (c == ti->c_cc[VSTART]) {
            t->flow_stopped = false;
            return;
        }
    }
    if ((ti->c_lflag & TIO_ISIG) && !t->lit_next) {
        if (c == ti->c_cc[VINTR] || c == ti->c_cc[VQUIT] || c == ti->c_cc[VSUSP]) {
            int sig = (c == ti->c_cc[VINTR]) ? SIGINT
                    : (c == ti->c_cc[VQUIT]) ? SIGQUIT : SIGTSTP;
            bool has_fg = t->fg_pgrp > 0;
            if (has_fg) {
                if (!t->is_pty) {
                    console_sig_echo(sig);
                } else if (ti->c_lflag & TIO_ECHO) {
                    /* pty: echo ^X + newline into the master queue */
                    char b = '^';
                    outq_push_locked(t, (uint8_t)b);
                    outq_push_locked(t, (uint8_t)(c + 0x40U));
                    outq_push_locked(t, '\n');
                }
                if (!(ti->c_lflag & TIO_NOFLSH)) {
                    t->in_r = t->in_w;
                    t->line_len = 0;
                    t->eof_pending = false;
                }
                t->lit_next = false;
                /* Deliver directly: proc_kill_pgrp is irqsave-safe from both
                 * the UART interrupt and thread context */
                spin_unlock_raw(&t->lock);
                tty_signal_fg(t, sig);
                spin_lock_raw(&t->lock);
                return;
            }
            /* no foreground group: the byte falls through as data */
        }
    }
    t->lit_next = false;

    if (ti->c_iflag & TIO_ICRNL) {
        if (c == '\r') {
            c = '\n';
        }
    } else if (ti->c_iflag & TIO_IGNCR) {
        if (c == '\r') {
            return;
        }
    } else if (ti->c_iflag & TIO_INLCR) {
        if (c == '\n') {
            c = '\r';
        }
    }

    if (!(ti->c_lflag & TIO_ICANON)) {
        inq_push_locked(t, c);
        echo_byte_locked(t, c);
        return;
    }

    /* canonical mode */
    if (ti->c_lflag & TIO_IEXTEN) {
        if (c == ti->c_cc[VLNEXT]) {
            t->lit_next = true;
            if (ti->c_lflag & TIO_ECHO) {
                if (t->is_pty) {
                    outq_push_locked(t, '^');
                } else {
                    uart_puts("^");
                }
            }
            return;
        }
        if (c == ti->c_cc[VWERASE]) {
            line_erase_word_locked(t);
            return;
        }
        if (c == ti->c_cc[VREPRINT]) {
            for (uint32_t i = 0; i < t->line_len; i++) {
                echo_byte_locked(t, t->line[i]);
            }
            return;
        }
    }
    if (c == ti->c_cc[VERASE]) {
        line_erase_char_locked(t);
        return;
    }
    if (c == ti->c_cc[VKILL]) {
        if (ti->c_lflag & TIO_ECHO) {
            if (ti->c_lflag & TIO_ECHOKE) {
                /* visual erase of the whole line */
                for (uint32_t i = 0; i < t->line_len; i++) {
                    erase_echo_locked(t);
                }
            } else if (ti->c_lflag & TIO_ECHOK) {
                if (t->is_pty) {
                    outq_push_locked(t, '\n');
                } else {
                    uart_puts("\n");
                }
            }
        }
        t->line_len = 0;
        return;
    }
    if (c == ti->c_cc[VEOF]) {
        if (t->line_len == 0) {
            t->eof_pending = true;
            proc_wakeup(&t->rx_chan);
            poll_wake();
            return;
        }
        /* partial line delivered without the EOF */
        line_deliver_locked(t);
        proc_wakeup(&t->rx_chan);
        poll_wake();
        return;
    }
    if (c == '\n' || (ti->c_cc[VEOL] != POSIX_VDISABLE && c == ti->c_cc[VEOL]) ||
        (ti->c_cc[VEOL2] != POSIX_VDISABLE && c == ti->c_cc[VEOL2])) {
        if (t->line_len + 1 <= TTY_LINE_MAX) {
            t->line[t->line_len++] = c;
        }
        if (ti->c_lflag & TIO_ECHO) {
            echo_byte_locked(t, c);
        }
        line_deliver_locked(t);
        proc_wakeup(&t->rx_chan);
        poll_wake();
        return;
    }

    /* ordinary byte: append to the line */
    if (t->line_len + 1 <= TTY_LINE_MAX) {
        t->line[t->line_len++] = c;
        if (ti->c_lflag & TIO_ECHO) {
            echo_byte_locked(t, c);
        }
    }
}

/* Batch input from a producer (master write / uart drain).  Bytes are
 * processed under one lock acquisition and the readers woken once. */
void tty_input_batch(struct tty *t, const char *buf, size_t len) {
    uint64_t daif = spin_lock_irqsave(&t->lock);
    for (size_t i = 0; i < len; i++) {
        tty_input_locked(t, (uint8_t)buf[i]);
    }
    uint32_t avail = inq_avail(t);
    spin_unlock_irqrestore(&t->lock, daif);
    (void)avail;
    proc_wakeup(&t->rx_chan);
    poll_wake();
}

/* Console intake from the UART interrupt (one byte at a time) */
void tty_console_input(char c) {
    struct tty *t = tty_console();
    uint64_t daif = spin_lock_irqsave(&t->lock);
    tty_input_locked(t, (uint8_t)c);
    bool got = inq_avail(t) != 0;
    spin_unlock_irqrestore(&t->lock, daif);
    if (got) {
        proc_wakeup(&t->rx_chan);
        poll_wake();
    }
}

/* --- open/close bookkeeping --- */

int tty_master_open(struct tty *t) {
    uint64_t daif = spin_lock_irqsave(&t->lock);
    if (!t->used || !t->is_pty || t->master_open > 0 || t->hup_slave) {
        /* a pty pair serves exactly one master */
        if (t->master_open > 0) {
            spin_unlock_irqrestore(&t->lock, daif);
            return -EPERM;
        }
        if (!t->used || !t->is_pty) {
            spin_unlock_irqrestore(&t->lock, daif);
            return -ENXIO;
        }
    }
    t->master_open++;
    spin_unlock_irqrestore(&t->lock, daif);
    return 0;
}

/* Opening /dev/pts/N never makes the pair anyone's controlling terminal:
 * a session leader acquires it with TIOCSCTTY (login_tty / forkpty). */
int tty_slave_open(struct tty *t) {
    uint64_t daif = spin_lock_irqsave(&t->lock);
    if (!t->used || !t->is_pty || t->master_open == 0) {
        spin_unlock_irqrestore(&t->lock, daif);
        return t->hup_slave ? -EIO : -ENXIO;
    }
    t->slave_open++;
    t->hup_master = false;
    spin_unlock_irqrestore(&t->lock, daif);
    return 0;
}

void tty_master_close(struct tty *t) {
    pid_t hung_session = 0;
    uint64_t daif = spin_lock_irqsave(&t->lock);
    if (t->master_open > 0) {
        t->master_open--;
    }
    if (t->master_open == 0 && t->is_pty) {
        t->hup_slave = true;
        /* The pair is hung up and leaves its session: slave reads see EOF,
         * writes fail, and the controlling process (the session leader) is
         * told with SIGHUP below. */
        hung_session = t->session;
        t->session = 0;
        t->fg_pgrp = 0;
        t->in_r = t->in_w; /* discard pending input */
        t->line_len = 0;
        proc_wakeup(&t->rx_chan);
        proc_wakeup(&t->tx_chan); /* blocked slave writers fail with EIO */
        poll_wake();
    }
    if (t->master_open == 0 && t->slave_open == 0) {
        t->used = false;
    }
    spin_unlock_irqrestore(&t->lock, daif);
    if (hung_session > 0) {
        proc_hangup_session(hung_session);
    }
}

void tty_slave_close(struct tty *t) {
    uint64_t daif = spin_lock_irqsave(&t->lock);
    if (t->slave_open > 0) {
        t->slave_open--;
    }
    if (t->slave_open == 0 && t->is_pty) {
        t->hup_master = true;
        proc_wakeup(&t->tx_chan);
        poll_wake();
    }
    if (t->master_open == 0 && t->slave_open == 0) {
        t->used = false;
    }
    spin_unlock_irqrestore(&t->lock, daif);
}

/* --- slave read: line discipline delivery + VMIN/VTIME --- */

static bool tty_bg_reader(struct tty *t, struct proc *p) {
    if (!p || p->sid == 0) {
        return false;
    }
    uint64_t daif = spin_lock_irqsave(&t->lock);
    bool bg = t->session == p->sid && t->fg_pgrp > 0 &&
              p->pgrp != t->fg_pgrp;
    spin_unlock_irqrestore(&t->lock, daif);
    return bg;
}

ssize_t tty_read_slave(struct tty *t, void *buf, size_t count, bool nonblock) {
    struct proc *p = proc_current();
    uint8_t *d = (uint8_t *)buf;
    if (count == 0) {
        return 0;
    }
    struct ktermios *ti = &t->termios;
    bool canon = (ti->c_lflag & TIO_ICANON) != 0;
    uint8_t vmin = ti->c_cc[VMIN];
    uint8_t vtime = ti->c_cc[VTIME];
    uint64_t vtime_deadline = 0;

    for (;;) {
        if (tty_bg_reader(t, p)) {
            proc_kill(p->tgid, SIGTTIN);
            return -EINTR;
        }
        uint64_t daif = spin_lock_irqsave(&t->lock);
        if (t->hup_slave && inq_avail(t) == 0) {
            spin_unlock_irqrestore(&t->lock, daif);
            return 0; /* master hung up: EOF */
        }
        if (canon && t->eof_pending) {
            t->eof_pending = false;
            spin_unlock_irqrestore(&t->lock, daif);
            return 0; /* ^D on an empty line: EOF */
        }
        uint32_t avail = inq_avail(t);
        if (avail > 0) {
            uint32_t n = count < avail ? (uint32_t)count : avail;
            for (uint32_t i = 0; i < n; i++) {
                d[i] = t->in_q[t->in_r % TTY_INQ_SIZE];
                t->in_r++;
            }
            spin_unlock_irqrestore(&t->lock, daif);
            proc_wakeup(&t->rx_chan); /* room freed for the line assembly */
            return (ssize_t)n;
        }
        spin_unlock_irqrestore(&t->lock, daif);

        if (nonblock) {
            return -EAGAIN;
        }
        if (p && sig_actionable_mask(p) != 0) {
            return -EINTR;
        }
        /* VMIN=0/VTIME=0: non-blocking read returns 0 */
        if (!canon && vmin == 0 && vtime == 0) {
            return 0;
        }
        uint64_t deadline = 0;
        if (!canon && vmin == 0 && vtime > 0) {
            /* VMIN=0/VTIME>0: any byte satisfies the read; with none the
             * decisecond timer started by the call ends it with 0 */
            if (vtime_deadline == 0) {
                vtime_deadline = timer_ticks() + (uint64_t)vtime;
            } else if (timer_ticks() >= vtime_deadline) {
                return 0;
            }
            deadline = vtime_deadline;
        }
        if (p) {
            if (tty_bg_reader(t, p)) {
                continue;
            }
            proc_lock_take();
            daif = spin_lock_irqsave(&t->lock);
            bool empty = inq_avail(t) == 0 && !t->eof_pending &&
                         !(t->hup_slave);
            spin_unlock_irqrestore(&t->lock, daif);
            if (!empty || sig_actionable_mask(p) != 0) {
                proc_lock_give();
                continue;
            }
            proc_sleep_registered(&t->rx_chan, deadline);
            proc_lock_give();
        }
        /* loop re-scans */
    }
}

/* --- slave write: OPOST into the master queue --- */

ssize_t tty_write_slave(struct tty *t, const void *buf, size_t count, bool nonblock) {
    const uint8_t *s = (const uint8_t *)buf;
    struct ktermios *ti = &t->termios;

    /* The console has no pty master: cooked output goes straight to the
     * UART layer.  With the console defaults (OPOST off) the bytes pass
     * through unchanged and the UART keeps its \n -> \r
 translation. */
    if (!t->is_pty) {
        uint64_t daif = spin_lock_irqsave(&t->lock);
        uint32_t iflag = ti->c_iflag;
        uint32_t oflag = ti->c_oflag;
        (void)iflag;
        spin_unlock_irqrestore(&t->lock, daif);
        if (oflag & TIO_OPOST) {
            /* minimal OPOST for the console: ONLCR (the UART translates
             * \n again, so keep the pair consistent by writing raw) */
            uart_write_buf((const char *)buf, count);
        } else {
            uart_write_buf((const char *)buf, count);
        }
        return (ssize_t)count;
    }

    bool opost = (ti->c_oflag & TIO_OPOST) != 0;
    bool onlcr = (ti->c_oflag & TIO_ONLCR) != 0;
    bool ocrnl = (ti->c_oflag & TIO_OCRNL) != 0;
    bool onocr = (ti->c_oflag & TIO_ONOCR) != 0;
    uint32_t col = 0;

    size_t i = 0;
    while (i < count) {
        uint64_t daif = spin_lock_irqsave(&t->lock);
        if (t->hup_slave || (t->slave_open == 0 && t->hup_master)) {
            /* the master is gone: a hung-up slave refuses writes */
            spin_unlock_irqrestore(&t->lock, daif);
            return i > 0 ? (ssize_t)i : -EIO;
        }
        if (t->flow_stopped) {
            spin_unlock_irqrestore(&t->lock, daif);
            if (nonblock) {
                return i > 0 ? (ssize_t)i : -EAGAIN;
            }
            struct proc *p = proc_current();
            if (p && sig_actionable_mask(p) != 0) {
                return i > 0 ? (ssize_t)i : -EINTR;
            }
            proc_lock_take();
            daif = spin_lock_irqsave(&t->lock);
            bool stopped = t->flow_stopped;
            spin_unlock_irqrestore(&t->lock, daif);
            if (!stopped) {
                proc_lock_give();
                continue;
            }
            proc_sleep_registered(&t->tx_chan, 0);
            proc_lock_give();
            continue;
        }
        /* drain what we can */
        while (i < count) {
            uint8_t c = s[i];
            if (opost) {
                if (c == '\r' && ocrnl) {
                    c = '\n';
                }
                if (c == '\r' && onocr && col == 0) {
                    i++;
                    continue;
                }
                if (c == '\n') {
                    if (onlcr) {
                        if (outq_avail(t) >= TTY_OUTQ_SIZE - 1) {
                            break; /* need room for \r\n */
                        }
                        outq_push_locked(t, '\r');
                        outq_push_locked(t, '\n');
                    } else {
                        if (outq_avail(t) >= TTY_OUTQ_SIZE) {
                            break;
                        }
                        outq_push_locked(t, '\n');
                    }
                    col = 0;
                    i++;
                    continue;
                }
            }
            if (outq_avail(t) >= TTY_OUTQ_SIZE) {
                break;
            }
            outq_push_locked(t, c);
            col = (c == '\b') ? (col > 0 ? col - 1 : 0) : col + 1;
            i++;
        }
        bool made_room = outq_avail(t) < TTY_OUTQ_SIZE;
        spin_unlock_irqrestore(&t->lock, daif);
        proc_wakeup(&t->tx_chan);
        poll_wake();
        if (i >= count) {
            break;
        }
        if (nonblock && !made_room) {
            return i > 0 ? (ssize_t)i : -EAGAIN;
        }
        struct proc *p = proc_current();
        if (p && sig_actionable_mask(p) != 0) {
            return i > 0 ? (ssize_t)i : -EINTR;
        }
        /* wait for master-read to drain the output queue */
        proc_lock_take();
        daif = spin_lock_irqsave(&t->lock);
        bool full = outq_avail(t) >= TTY_OUTQ_SIZE;
        spin_unlock_irqrestore(&t->lock, daif);
        if (!full) {
            proc_lock_give();
            continue;
        }
        proc_sleep_registered(&t->tx_chan, 0);
        proc_lock_give();
    }
    return (ssize_t)i;
}

/* --- master read: cooked slave output --- */

ssize_t tty_read_master(struct tty *t, void *buf, size_t count, bool nonblock) {
    uint8_t *d = (uint8_t *)buf;
    for (;;) {
        uint64_t daif = spin_lock_irqsave(&t->lock);
        /* output written before the slave went away is still readable; the
         * error only comes once it has drained */
        uint32_t avail = outq_avail(t);
        if (avail > 0) {
            uint32_t n = count < avail ? (uint32_t)count : avail;
            for (uint32_t i = 0; i < n; i++) {
                d[i] = t->out_q[t->out_r % TTY_OUTQ_SIZE];
                t->out_r++;
            }
            spin_unlock_irqrestore(&t->lock, daif);
            proc_wakeup(&t->tx_chan); /* space freed for slave writers */
            poll_wake();
            return (ssize_t)n;
        }
        if (t->slave_open == 0 && t->hup_master) {
            spin_unlock_irqrestore(&t->lock, daif);
            return -EIO; /* no slave: reads fail */
        }
        spin_unlock_irqrestore(&t->lock, daif);
        if (nonblock) {
            return -EAGAIN;
        }
        struct proc *p = proc_current();
        if (p && sig_actionable_mask(p) != 0) {
            return -EINTR;
        }
        proc_lock_take();
        daif = spin_lock_irqsave(&t->lock);
        bool empty = outq_avail(t) == 0 && !(t->slave_open == 0 && t->hup_master);
        spin_unlock_irqrestore(&t->lock, daif);
        if (!empty || (p && sig_actionable_mask(p) != 0)) {
            proc_lock_give();
            continue;
        }
        proc_sleep_registered(&t->tx_chan, 0);
        proc_lock_give();
    }
}

/* --- master write: line discipline input --- */

ssize_t tty_write_master(struct tty *t, const void *buf, size_t count, bool nonblock) {
    const char *s = (const char *)buf;
    size_t done = 0;
    while (done < count) {
        uint64_t daif = spin_lock_irqsave(&t->lock);
        if (t->hup_slave || !t->used) {
            spin_unlock_irqrestore(&t->lock, daif);
            return done > 0 ? (ssize_t)done : -EIO;
        }
        tty_input_locked(t, (uint8_t)s[done]);
        done++;
        spin_unlock_irqrestore(&t->lock, daif);
    }
    proc_wakeup(&t->rx_chan);
    poll_wake();
    (void)nonblock;
    return (ssize_t)done;
}

/* --- readiness --- */

uint32_t tty_file_events(struct tty *t, bool master) {
    uint32_t ev = 0;
    uint64_t daif = spin_lock_irqsave(&t->lock);
    if (master) {
        if (t->slave_open == 0 && t->hup_master) {
            ev |= 0x0008U | 0x0010U; /* POLLERR | POLLHUP */
        }
        if (outq_avail(t) > 0) {
            ev |= 0x0001U | 0x0040U; /* POLLIN | POLLRDNORM */
        }
        if (t->slave_open > 0) {
            ev |= 0x0004U | 0x0100U; /* POLLOUT | POLLWRNORM */
        } else {
            ev |= 0x2000U; /* POLLRDHUP */
        }
    } else {
        if (t->hup_slave && inq_avail(t) == 0) {
            ev |= 0x0010U; /* POLLHUP (EOF reads as data end) */
        }
        if (inq_avail(t) > 0 || t->eof_pending) {
            ev |= 0x0001U | 0x0040U; /* POLLIN | POLLRDNORM */
        }
        if (t->hup_slave) {
            ev |= 0x2000U; /* POLLRDHUP */
        }
        if (outq_avail(t) < TTY_OUTQ_SIZE) {
            ev |= 0x0004U | 0x0100U; /* POLLOUT | POLLWRNORM */
        }
    }
    spin_unlock_irqrestore(&t->lock, daif);
    return ev;
}

int tty_console_rx_available(void) {
    struct tty *t = tty_console();
    uint64_t daif = spin_lock_irqsave(&t->lock);
    int n = (int)inq_avail(t);
    spin_unlock_irqrestore(&t->lock, daif);
    return n;
}

/* --- job control per tty --- */

bool tty_background_reader_tty(struct tty *t, struct proc *p) {
    if (!p || p->sid == 0) {
        return false;
    }
    uint64_t daif = spin_lock_irqsave(&t->lock);
    bool bg = t->session == p->sid && t->fg_pgrp > 0 &&
              p->pgrp != t->fg_pgrp;
    spin_unlock_irqrestore(&t->lock, daif);
    return bg;
}

pid_t tty_tcgetpgrp_tty(struct tty *t) {
    uint64_t daif = spin_lock_irqsave(&t->lock);
    pid_t fg = t->fg_pgrp;
    spin_unlock_irqrestore(&t->lock, daif);
    return fg;
}

pid_t tty_session_of(struct tty *t) {
    uint64_t daif = spin_lock_irqsave(&t->lock);
    pid_t sid = t->session;
    spin_unlock_irqrestore(&t->lock, daif);
    return sid;
}

void tty_set_fg_pgrp(struct tty *t, pid_t pgrp) {
    uint64_t daif = spin_lock_irqsave(&t->lock);
    t->fg_pgrp = pgrp;
    spin_unlock_irqrestore(&t->lock, daif);
}

void tty_set_session(struct tty *t, pid_t sid) {
    uint64_t daif = spin_lock_irqsave(&t->lock);
    t->session = sid;
    spin_unlock_irqrestore(&t->lock, daif);
}

/* Terminal ioctls.  arg values are user VAs resolved via copy_from/to_user
 * with the calling process's address space. */
int tty_ioctl(struct tty *t, bool master, uint32_t req, uint64_t arg,
              struct proc *p) {
    switch (req) {
    case T_TCGETS: {
        /* The user ABI struct termios is 36 bytes: 4 flags, c_line,
         * c_cc[19] — ispeed/ospeed are kernel-internal */
        uint8_t buf[36];
        uint64_t daif = spin_lock_irqsave(&t->lock);
        memcpy(buf, &t->termios, sizeof(buf));
        spin_unlock_irqrestore(&t->lock, daif);
        return copy_to_user(p, arg, buf, sizeof(buf)) < 0 ? -EFAULT : 0;
    }
    case T_TCSETS:
    case T_TCSETSW:
    case T_TCSETSF: {
        uint8_t buf[36];
        if (copy_from_user(p, buf, arg, sizeof(buf)) < 0) {
            return -EFAULT;
        }
        uint64_t daif = spin_lock_irqsave(&t->lock);
        /* The user ABI struct termios is 36 bytes: 4 flags, c_line,
         * c_cc[19] — the same layout as struct ktermios */
        memcpy(&t->termios, buf, sizeof(buf));
        spin_unlock_irqrestore(&t->lock, daif);
        return 0;
    }
    case T_TIOCGWINSZ: {
        uint16_t ws[4];
        uint64_t daif = spin_lock_irqsave(&t->lock);
        ws[0] = t->ws_row;
        ws[1] = t->ws_col;
        ws[2] = t->ws_xpixel;
        ws[3] = t->ws_ypixel;
        spin_unlock_irqrestore(&t->lock, daif);
        return copy_to_user(p, arg, ws, sizeof(ws)) < 0 ? -EFAULT : 0;
    }
    case T_TIOCSWINSZ: {
        uint16_t ws[4];
        if (copy_from_user(p, ws, arg, sizeof(ws)) < 0) {
            return -EFAULT;
        }
        uint64_t daif = spin_lock_irqsave(&t->lock);
        t->ws_row = ws[0];
        t->ws_col = ws[1];
        t->ws_xpixel = ws[2];
        t->ws_ypixel = ws[3];
        spin_unlock_irqrestore(&t->lock, daif);
        return 0;
    }
    case T_TIOCGPTN: {
        if (!master) {
            return -ENOTTY;
        }
        int n = t->index - 1;
        return copy_to_user(p, arg, &n, sizeof(n)) < 0 ? -EFAULT : 0;
    }
    case T_TIOCSPTLCK: {
        if (!master) {
            return -ENOTTY;
        }
        int v = 0;
        if (copy_from_user(p, &v, arg, sizeof(v)) < 0) {
            return -EFAULT;
        }
        uint64_t daif = spin_lock_irqsave(&t->lock);
        t->pty_locked = v != 0;
        spin_unlock_irqrestore(&t->lock, daif);
        return 0;
    }
    case T_TIOCGDEV: {
        /* older name for getting the device number: makedev(136, N) */
        if (!master) {
            return -ENOTTY;
        }
        unsigned int dev = 136U * 256U + (unsigned)(t->index - 1);
        return copy_to_user(p, arg, &dev, sizeof(dev)) < 0 ? -EFAULT : 0;
    }
    case T_TIOCPKT: {
        if (!master) {
            return -ENOTTY;
        }
        int v = 0;
        if (copy_from_user(p, &v, arg, sizeof(v)) < 0) {
            return -EFAULT;
        }
        return 0; /* accepted; packet mode not implemented */
    }
    case T_TIOCSCTTY: {
        /* session leader claims this tty as its controlling terminal */
        if (p->sid != p->tgid) {
            return -EPERM;
        }
        uint64_t daif = spin_lock_irqsave(&t->lock);
        pid_t owner = t->session;
        spin_unlock_irqrestore(&t->lock, daif);
        if (owner != 0 && owner != p->sid && proc_session_leader_alive(owner)) {
            return -EPERM; /* controlled by a live session */
        }
        daif = spin_lock_irqsave(&t->lock);
        if (t->session != 0 && t->session != p->sid && t->session != owner) {
            /* claimed by someone else while the lock was dropped */
            spin_unlock_irqrestore(&t->lock, daif);
            return -EPERM;
        }
        t->session = p->sid;
        t->fg_pgrp = p->pgrp;
        spin_unlock_irqrestore(&t->lock, daif);
        return 0;
    }
    case T_TIOCNOTTY: {
        uint64_t daif = spin_lock_irqsave(&t->lock);
        if (t->session == p->sid) {
            t->session = 0;
            t->fg_pgrp = 0;
        }
        spin_unlock_irqrestore(&t->lock, daif);
        return 0;
    }
    default:
        return -ENOTTY;
    }
}
