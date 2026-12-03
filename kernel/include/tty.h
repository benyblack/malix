#ifndef MALIX_TTY_H
#define MALIX_TTY_H

#include <malix/types.h>
#include "spinlock.h"

/* Terminal subsystem: one struct tty per line (console + 16 pty pairs).
 *
 * The console (index 0) keeps the raw Malix behaviour: ICANON|ECHO off,
 * ISIG on, ICRNL off, output passed straight to the UART layer (which
 * translates \n -> \r\n).  PTY slaves get standard cooked defaults. */

#define TTY_CONSOLE     0
#define TTY_PTY_COUNT   16
#define TTY_COUNT       (1 + TTY_PTY_COUNT)

#define TTY_INQ_SIZE    2048U
#define TTY_OUTQ_SIZE   2048U
#define TTY_LINE_MAX    512U

/* termios flag bits (Linux asm-generic values) */
#define TIO_IGNBRK   0x00001U
#define TIO_BRKINT   0x00002U
#define TIO_ISTRIP   0x00020U
#define TIO_INLCR    0x00040U
#define TIO_IGNCR    0x00080U
#define TIO_ICRNL    0x00100U
#define TIO_IXON     0x00400U
#define TIO_OPOST    0x00001U
#define TIO_ONLCR    0x00004U
#define TIO_OCRNL    0x00008U
#define TIO_ONOCR    0x00010U
#define TIO_ISIG     0x00001U
#define TIO_ICANON   0x00002U
#define TIO_ECHO     0x00008U
#define TIO_ECHOE    0x00010U
#define TIO_ECHOK    0x00020U
#define TIO_ECHONL   0x00040U
#define TIO_NOFLSH   0x00080U
#define TIO_TOSTOP   0x00100U
#define TIO_ECHOCTL  0x00200U
#define TIO_ECHOKE   0x00800U
#define TIO_IEXTEN   0x08000U

/* c_cc indices (asm-generic) */
#define VINTR   0
#define VQUIT   1
#define VERASE  2
#define VKILL   3
#define VEOF    4
#define VTIME   5
#define VMIN    6
#define VSTART  8
#define VSTOP   9
#define VSUSP   10
#define VEOL    11
#define VREPRINT 12
#define VDISCARD 13
#define VWERASE 14
#define VLNEXT  15
#define VEOL2   16
#define NCCS    19

#define POSIX_VDISABLE 0

/* Kernel termios: matches the Linux aarch64 struct (44 bytes) */
struct ktermios {
    uint32_t c_iflag;
    uint32_t c_oflag;
    uint32_t c_cflag;
    uint32_t c_lflag;
    uint8_t  c_line;
    uint8_t  c_cc[NCCS];
    uint32_t c_ispeed;
    uint32_t c_ospeed;
};

struct tty {
    bool     used;
    int      index;          /* 0 = console, 1..16 = pty pair (pts index-1) */
    bool     is_pty;
    bool     pty_locked;     /* TIOCSPTLCK state (accepted, unused) */

    /* input side: bytes awaiting the slave reader (post-line-discipline) */
    uint8_t  in_q[TTY_INQ_SIZE];
    uint32_t in_r, in_w;
    /* canonical line under assembly */
    uint8_t  line[TTY_LINE_MAX];
    uint32_t line_len;
    bool     lit_next;       /* VLNEXT: literal-next escape */
    bool     eof_pending;    /* VEOF on an empty line: next read is EOF */

    /* output side: cooked bytes awaiting the master reader */
    uint8_t  out_q[TTY_OUTQ_SIZE];
    uint32_t out_r, out_w;

    struct ktermios termios;
    uint16_t ws_row, ws_col, ws_xpixel, ws_ypixel;

    pid_t    session;        /* controlling session (0 = none) */
    pid_t    fg_pgrp;        /* foreground process group (0 = none) */

    uint32_t master_open;    /* pty: open master fd count */
    uint32_t slave_open;     /* open slave fd count */
    bool     hup_slave;      /* master closed: slave sees EOF/POLLHUP */
    bool     hup_master;     /* all slaves closed: master reads EIO */

    bool     flow_stopped;   /* IXON: ^S received */

    int      rx_chan;
    int      tx_chan;

    struct spinlock lock;
};

void     tty_init(void);
struct tty *tty_get(int index);
struct tty *tty_console(void);
/* Allocate a free pty pair; returns NULL when all 16 are in use */
struct tty *tty_pty_alloc(void);
/* Open bookkeeping (called from fs_open for ptmx / pts/N files) */
int      tty_master_open(struct tty *t);
int      tty_slave_open(struct tty *t, pid_t opener_sid);
void     tty_master_close(struct tty *t);
void     tty_slave_close(struct tty *t);

/* Read/write on the slave side (line-discipline in, OPOST out) */
ssize_t  tty_read_slave(struct tty *t, void *buf, size_t count, bool nonblock);
ssize_t  tty_write_slave(struct tty *t, const void *buf, size_t count, bool nonblock);
/* Read/write on the pty master side */
ssize_t  tty_read_master(struct tty *t, void *buf, size_t count, bool nonblock);
ssize_t  tty_write_master(struct tty *t, const void *buf, size_t count, bool nonblock);

/* poll engine readiness for a tty file (master or slave) */
uint32_t tty_file_events(struct tty *t, bool master);

/* Bytes pending on the console input queue (FIONREAD / O_NONBLOCK reads) */
int      tty_console_rx_available(void);
/* Console raw byte intake from the UART interrupt (ISIG handled here) */
void     tty_console_input(char c);

/* Terminal ioctls (TCGETS/TCSETS, TIOCGWINSZ, ...); arg is a user VA */
struct proc;
int      tty_ioctl(struct tty *t, bool master, uint32_t req, uint64_t arg,
                   struct proc *p);
/* Per-tty foreground pgrp control */
pid_t    tty_tcgetpgrp_tty(struct tty *t);
pid_t    tty_session_of(struct tty *t);
void     tty_set_fg_pgrp(struct tty *t, pid_t pgrp);
void     tty_set_session(struct tty *t, pid_t sid);
/* True when p would read/write the tty from a background group */
bool     tty_background_reader_tty(struct tty *t, struct proc *p);

#endif /* MALIX_TTY_H */
