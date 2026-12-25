#include "poll.h"
#include "arch.h"
#include "fs.h"
#include "net.h"
#include "proc.h"
#include "smp.h"
#include "spinlock.h"
#include "timer.h"
#include "uart.h"

#include <malix/syscall.h>

/* True-blocking readiness engine.
 *
 * Pollers (poll/ppoll/pselect/epoll) snapshot the generation, scan their
 * fds, and if nothing is ready sleep on one shared channel.  Any state
 * change on a pollable object (pipe byte arrives, tty input, socket
 * data/connection/hangup, space to write) calls poll_wake(), which wakes
 * all current pollers AND bumps a generation counter.  The generation
 * closes the scan->sleep race:
 *
 *   sleeper: gen0 = snapshot -> scan (not ready) -> lock gen
 *            -> if (gen != gen0) rescan
 *            -> register SLEEPING under the gen lock -> swtch
 *   waker:   lock gen -> gen++ -> unlock -> proc_wakeup(&poll_chan)
 *
 * A waker cannot complete between the sleeper's gen re-check and its
 * registration (both hold the gen lock), so no wakeup can be lost.  The
 * caller must re-scan after every return from poll_block, including
 * timeouts (the tick may race with a wakeup).
 *
 * The generation is shared by every pollable object of every process, so a
 * sleeper is woken for changes it has no interest in.  A "rescan" return
 * refreshes the caller's saved generation to the one it just saw: a caller
 * whose descriptors are still not ready then sleeps on its next call rather
 * than rescanning against the same wake forever.  The wake of any pollable
 * object can land in the window between another process's scan and its
 * re-check, so on a second CPU this path runs all the time. */

static struct spinlock poll_gen_lk = SPINLOCK_INIT;
static uint64_t        poll_gen;
static int             poll_chan;

void poll_init(void) {
    spin_init(&poll_gen_lk);
    poll_gen = 0;
}

void poll_wake(void) {
    uint64_t daif = spin_lock_irqsave(&poll_gen_lk);
    poll_gen++;
    spin_unlock_irqrestore(&poll_gen_lk, daif);
    proc_wakeup(&poll_chan);
}

uint64_t poll_gen_snapshot(void) {
    uint64_t daif = spin_lock_irqsave(&poll_gen_lk);
    uint64_t g = poll_gen;
    spin_unlock_irqrestore(&poll_gen_lk, daif);
    return g;
}

/* Events currently ready on fd (masked by the caller).  Regular files and
 * directories are always ready; pipes/tty report data/space/hangup; sockets
 * report rx data, pending connections, writability and resets. */
uint32_t poll_file_events(struct fdtable *ft, int fd) {
    if (fd < 0) {
        return 0; /* fd < 0 ignored by poll */
    }
    if (!ft || fd >= NOFILE || !ft->ofile[fd]) {
        return POLLNVAL;
    }
    struct file *f = ft->ofile[fd];
    uint32_t ev = 0;
    switch (f->type) {
    case FT_DEV:
        if (tty_is_console_file(f)) {
            if (uart_rx_available() > 0) {
                ev |= POLLIN | POLLRDNORM;
            }
            ev |= POLLOUT | POLLWRNORM;
        } else if (f->inode && f->inode->dev && f->inode->dev->poll) {
            /* The device knows its own readiness (e.g. /dev/input); a
             * callback runs with no locks held and must not sleep */
            ev |= f->inode->dev->poll(f->inode->dev->priv);
            ev |= POLLOUT | POLLWRNORM;
        } else {
            ev |= POLLIN | POLLOUT | POLLRDNORM | POLLWRNORM;
        }
        break;
    case FT_TTY:
        ev |= fs_tty_poll_events(f);
        break;
    case FT_PIPE:
        if (f->pipe_write) {
            if (f->pipe && f->pipe->readers == 0) {
                ev |= POLLHUP | POLLERR;
            } else if (f->pipe && f->pipe->wpos - f->pipe->rpos < PIPE_BUF_SIZE) {
                ev |= POLLOUT | POLLWRNORM;
            }
        } else {
            if (f->pipe) {
                if (f->pipe->rpos != f->pipe->wpos) {
                    ev |= POLLIN | POLLRDNORM;
                }
                if (f->pipe->writers == 0) {
                    /* the last writer gone: the end of the file, which reads
                     * as data end, and a hangup as Linux reports it */
                    ev |= POLLIN | POLLRDHUP | POLLHUP;
                }
            } else {
                ev |= POLLHUP;
            }
        }
        break;
    case FT_SOCK:
        ev |= sock_poll_events(f->sock);
        break;
    case FT_EPOLL:
        ev |= POLLIN;
        break;
    default:
        /* regular files and directories are always ready */
        ev |= POLLIN | POLLOUT | POLLRDNORM | POLLWRNORM;
        break;
    }
    return ev;
}

int poll_block(uint64_t deadline_tick, uint64_t *gen0_inout) {
    struct proc *p = proc_current();
    if (!p) {
        return 0;
    }
    uint64_t daif = spin_lock_irqsave(&poll_gen_lk);
    if (poll_gen != *gen0_inout) {
        /* A wakeup raced with the caller's scan: rescan immediately */
        *gen0_inout = poll_gen;
        spin_unlock_irqrestore(&poll_gen_lk, daif);
        return 1;
    }
    if (deadline_tick != 0 && timer_ticks() >= deadline_tick) {
        spin_unlock_irqrestore(&poll_gen_lk, daif);
        return 0; /* timeout due; caller reports 0 after the final scan */
    }
    spin_unlock_irqrestore(&poll_gen_lk, daif);
    /* Re-check under proc_lock: a waker (gen_lk -> proc_lock) that ran
     * between the unlock above and here has already bumped the generation,
     * so no wakeup can be lost across this window.  The lock is taken with
     * the counting kind, spin_lock: a sleep crosses the switch with the
     * count of the locks held (the note in proc.h). */
    proc_lock_take();
    if (poll_gen != *gen0_inout) {
        *gen0_inout = poll_gen;
        proc_lock_give();
        return 1;
    }
    if (deadline_tick != 0 && timer_ticks() >= deadline_tick) {
        proc_lock_give();
        return 0;
    }
    /* A signal to be taken ends the wait before it begins: one that came
     * while the caller scanned, or that a mask swapped in for the wait lets
     * through, as pselect's does */
    if (sig_actionable_mask(p) != 0) {
        proc_lock_give();
        return -EINTR;
    }
    proc_sleep_registered(&poll_chan, deadline_tick);
    proc_lock_give();
    /* The caller re-scans; only EINTR is reported specially. */
    *gen0_inout = poll_gen_snapshot();
    return sig_actionable_mask(p) != 0 ? -EINTR : 0;
}

/* Shared scan+block core of poll(2)/ppoll/pselect for both ABIs (the Linux
 * and Malix struct pollfd have the same layout: int32 fd, int16 events,
 * int16 revents).  pfds is a KERNEL-side array.  deadline_tick is an
 * absolute tick deadline, 0 = wait forever.  Returns the number of
 * descriptors with a non-zero revents, 0 on timeout, -EINTR when a signal
 * is actionable.  Like Linux, POLLERR/POLLHUP/POLLNVAL are reported even
 * when not asked for (a hung-up pty master wakes a poll() watching POLLIN
 * only). */
int poll_wait(struct proc *p, struct pollfd *pfds, int nfds, uint64_t deadline_tick) {
    struct fdtable *ft = p->fdtab;
    uint64_t gen = poll_gen_snapshot();
    for (;;) {
        int ready = 0;
        for (int i = 0; i < nfds; i++) {
            uint32_t ev = poll_file_events(ft, pfds[i].fd);
            pfds[i].revents = (int16_t)(ev & (pfds[i].events | POLL_ALWAYS));
            if (pfds[i].revents != 0) {
                ready++;
            }
        }
        if (ready > 0) {
            return ready;
        }
        if (sig_actionable_mask(p) != 0) {
            return -EINTR;
        }
        if (deadline_tick != 0 && timer_ticks() >= deadline_tick) {
            return 0;
        }
        int rc = poll_block(deadline_tick, &gen);
        if (rc == -EINTR && sig_actionable_mask(p) != 0) {
            return -EINTR;
        }
    }
}
