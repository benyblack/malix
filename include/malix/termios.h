#ifndef MALIX_TERMIOS_H
#define MALIX_TERMIOS_H

#include <stdint.h>

/* Terminal attributes and the tty ioctls that carry them (Linux asm-generic
 * numbers and layout, 36 bytes: four flag words, the line discipline and
 * the control characters).  ioctl(fd, TCGETS, &t) reads the attributes of a
 * terminal or pty, TCSETS replaces them; TIOCGWINSZ/TIOCSWINSZ carry the
 * window size; TIOCGPTN tells which /dev/pts/N belongs to a /dev/ptmx. */

#define TCGETS      0x5401u
#define TCSETS      0x5402u
#define TCSETSW     0x5403u
#define TCSETSF     0x5404u
#define TIOCSCTTY   0x540Eu
#define TIOCGPGRP   0x540Fu
#define TIOCSPGRP   0x5410u
#define TIOCGWINSZ  0x5413u
#define TIOCSWINSZ  0x5414u
#define TIOCPKT     0x5420u
#define TIOCNOTTY   0x5422u
#define TIOCGPTN    0x80045430u
#define TIOCSPTLCK  0x40045431u

#define NCCS 19

typedef uint32_t tcflag_t;
typedef uint8_t  cc_t;

struct termios {
    tcflag_t c_iflag;
    tcflag_t c_oflag;
    tcflag_t c_cflag;
    tcflag_t c_lflag;
    cc_t     c_line;
    cc_t     c_cc[NCCS];
};

/* c_cc indexes */
#define VINTR     0
#define VQUIT     1
#define VERASE    2
#define VKILL     3
#define VEOF      4
#define VTIME     5
#define VMIN      6
#define VSTART    8
#define VSTOP     9
#define VSUSP     10
#define VREPRINT  12
#define VWERASE   14
#define VLNEXT    15

/* c_iflag */
#define IGNBRK  0x00001u
#define BRKINT  0x00002u
#define IGNPAR  0x00004u
#define INPCK   0x00010u
#define ISTRIP  0x00020u
#define INLCR   0x00040u
#define IGNCR   0x00080u
#define ICRNL   0x00100u
#define IXON    0x00400u
#define IXANY   0x00800u
#define IMAXBEL 0x02000u

/* c_oflag */
#define OPOST   0x00001u
#define ONLCR   0x00004u
#define OCRNL   0x00008u
#define ONOCR   0x00010u
#define ONLRET  0x00020u

/* c_cflag: the low bits are the speed (B38400 = 0xF), then framing */
#define CSIZE   0x00030u
#define CS7     0x00020u
#define CS8     0x00030u
#define CSTOPB  0x00040u
#define CREAD   0x00080u
#define HUPCL   0x00400u
#define CLOCAL  0x00800u

/* c_lflag */
#define ISIG    0x00001u
#define ICANON  0x00002u
#define ECHO    0x00008u
#define ECHOE   0x00010u
#define ECHOK   0x00020u
#define ECHONL  0x00040u
#define NOFLSH  0x00080u
#define TOSTOP  0x00100u
#define ECHOCTL 0x00200u
#define ECHOKE  0x00800u
#define IEXTEN  0x08000u

struct winsize {
    uint16_t row;
    uint16_t col;
    uint16_t xpixel;
    uint16_t ypixel;
};

#endif /* MALIX_TERMIOS_H */
