#include "input.h"
#include "arch.h"
#include "fs.h"
#include "poll.h"
#include "proc.h"
#include "spinlock.h"

/* Input core (see input.h): one ring between the drivers and /dev/input.
 *
 * Locking: producers and readers take input_lock with spin_lock_irqsave
 * (keeping CPU noff balanced across proc_sleep_unlock's raw handoff).
 * A producer's wake is issued under the lock, so
 * a reader that found the ring empty and is about to sleep either registered
 * first (and is woken) or rescans the ring after the producer released it. */

#define INPUT_RING_CAP 256U

static struct spinlock   input_lock = SPINLOCK_INIT;
static struct input_event input_ring[INPUT_RING_CAP];
static uint32_t          input_head; /* next free slot (producers) */
static uint32_t          input_tail; /* next event to read (reader) */
static uint32_t          input_dropped;
static int               input_wait_chan;
static bool              input_node;
static void             (*input_drain)(void);
static void input_run_drain(void);

void input_init(void) {
    spin_init(&input_lock);
    input_head = 0;
    input_tail = 0;
    input_dropped = 0;
    input_node = false;
    input_drain = NULL;
}

/* /dev/input read: as many whole events as fit.  Blocking until one
 * arrives, -EAGAIN at once when there is none and nonblock, -EINTR when a
 * signal is pending */
static ssize_t input_read(void *dst, size_t len, bool nonblock) {
    if (!input_node || len < sizeof(struct input_event)) {
        return -EINVAL;
    }

    size_t max_ev = len / sizeof(struct input_event);
    size_t count = 0;
    struct input_event *out = (struct input_event *)dst;

    for (;;) {
        /* Without the lock: the drain pushes events, and takes the lock */
        input_run_drain();

        uint64_t daif = spin_lock_irqsave(&input_lock);
        while (count < max_ev && input_tail != input_head) {
            out[count++] = input_ring[input_tail];
            input_tail = (input_tail + 1U) % INPUT_RING_CAP;
        }
        if (count > 0) {
            spin_unlock_irqrestore(&input_lock, daif);
            break;
        }
        if (nonblock) {
            spin_unlock_irqrestore(&input_lock, daif);
            return -EAGAIN;
        }
        struct proc *p = proc_current();
        if (p && sig_actionable_mask(p) != 0) {
            spin_unlock_irqrestore(&input_lock, daif);
            return -EINTR;
        }
        proc_sleep_unlock(&input_wait_chan, &input_lock);
        spin_unlock_irqrestore(&input_lock, daif);
    }

    return (ssize_t)(count * sizeof(struct input_event));
}

static ssize_t input_dev_read(void *priv, uint32_t off, void *dst, size_t len) {
    (void)priv;
    (void)off;
    return input_read(dst, len, false);
}

static ssize_t input_dev_read_nb(void *priv, uint32_t off, void *dst, size_t len) {
    (void)priv;
    (void)off;
    return input_read(dst, len, true);
}

static uint32_t input_dev_poll(void *priv) {
    (void)priv;
    return input_poll_events();
}

void input_register(const char *name) {
    (void)name;
    if (!input_node) {
        vfs_register_dev("input", input_dev_read, NULL, NULL, NULL);
        vfs_dev_set_read_nb("input", input_dev_read_nb);
        /* poll()/select() on /dev/input reports only real events; the
         * callback also services poll-driven producers on every scan */
        vfs_dev_set_poll("input", input_dev_poll);
        input_node = true;
    }
}

bool input_ready(void) {
    return input_node;
}

static void input_wake(void) {
    proc_wakeup(&input_wait_chan);
    poll_wake();
}

void input_push(uint16_t type, uint16_t code, int32_t value) {
    bool wake = false;
    uint64_t daif = spin_lock_irqsave(&input_lock);
    uint32_t next = (input_head + 1U) % INPUT_RING_CAP;
    if (next == input_tail) {
        input_dropped++;
    } else {
        input_ring[input_head].type = type;
        input_ring[input_head].code = code;
        input_ring[input_head].value = (uint32_t)value;
        /* One wake per report: at its EV_SYN, or when the ring was empty */
        wake = (type == EV_SYN) || (input_head == input_tail);
        input_head = next;
    }
    if (wake) {
        input_wake();
    }
    spin_unlock_irqrestore(&input_lock, daif);
}

void input_sync(void) {
    input_push(EV_SYN, SYN_REPORT, 0);
}

void input_set_drain(void (*drain)(void)) {
    input_drain = drain;
}

static void input_run_drain(void) {
    void (*drain)(void) = input_drain;
    if (drain) {
        drain();
    }
}

void input_tick(void) {
    input_run_drain();
}

uint32_t input_poll_events(void) {
    /* Scan time is drain time for poll-driven producers */
    input_run_drain();
    if (input_head != input_tail) {
        return POLLIN | POLLRDNORM;
    }
    return 0;
}
