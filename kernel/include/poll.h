#ifndef MALIX_POLL_H
#define MALIX_POLL_H

#include <malix/types.h>

struct proc;
struct fdtable;
struct file;
struct pollfd;

/* Linux poll/event bits */
#define POLLIN      0x0001U
#define POLLPRI     0x0002U
#define POLLOUT     0x0004U
#define POLLERR     0x0008U
#define POLLHUP     0x0010U
#define POLLNVAL    0x0020U
#define POLLRDNORM  0x0040U
#define POLLRDBAND  0x0080U
#define POLLWRNORM  0x0100U
#define POLLWRBAND  0x0200U
#define POLLRDHUP   0x2000U
/* Always reported in revents, whether requested or not (Linux poll(2)) */
#define POLL_ALWAYS (POLLERR | POLLHUP | POLLNVAL)
/* select(2) readability/writability sets: hangup and error count as both */
#define POLL_SELECT_READ  (POLLIN | POLLRDNORM | POLLRDBAND | POLL_ALWAYS)
#define POLL_SELECT_WRITE (POLLOUT | POLLWRNORM | POLLWRBAND | POLLERR)

/* True-blocking readiness engine: pollers scan, then sleep on a shared
 * channel until any pollable object reports a state change.  Wakers must
 * call poll_wake() after every arrival/space/hangup/connection transition. */
void     poll_init(void);
void     poll_wake(void);

/* Compute the events currently ready on fd (0 = none, POLLNVAL on bad fd).
 * wanted masks the result like poll(2) (events | POLLNVAL etc. by caller). */
uint32_t poll_file_events(struct fdtable *ft, int fd);

/* tty readiness hook (implemented by kernel/tty.c): events ready on a tty
 * file (master or slave side per the file's flags) */
uint32_t fs_tty_poll_events(struct file *f);

/* Snapshot the generation before a scan */
uint64_t poll_gen_snapshot(void);
/* Block the calling thread until a poll_wake(), the deadline (ticks;
 * 0 = wait forever), or a signal.  *gen0_inout is the snapshot taken
 * before the scan; returns 1 when the generation moved (rescan), 0 when
 * woken/expired, -EINTR when a signal is actionable.  The caller must
 * re-scan after EVERY return. */
int      poll_block(uint64_t deadline_tick, uint64_t *gen0_inout);

/* Shared scan+block poll core for both ABIs over a KERNEL-side pollfd
 * array (deadline_tick: absolute tick deadline, 0 = wait forever).
 * Returns the number of descriptors with a non-zero revents, 0 on
 * timeout, -EINTR when a signal is actionable. */
int      poll_wait(struct proc *p, struct pollfd *pfds, int nfds,
                   uint64_t deadline_tick);

#endif /* MALIX_POLL_H */
