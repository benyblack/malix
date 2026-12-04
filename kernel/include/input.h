#ifndef MALIX_INPUT_CORE_H
#define MALIX_INPUT_CORE_H

#include <malix/input.h>
#include <malix/types.h>

/* Input core: every input device (virtio-input, USB HID) queues Linux evdev
 * events here and the single /dev/input node hands them to readers in the
 * order they arrived. */

void input_init(void);

/* Called once a producer exists.  The first call registers /dev/input. */
void input_register(const char *name);

bool input_ready(void);

/* Queue one event.  Safe from interrupt handlers and from any CPU; a full
 * ring drops the event.  Readers are woken by EV_SYN events and whenever an
 * empty ring gets its first event, so producers end every report with
 * input_sync() or a real EV_SYN. */
void input_push(uint16_t type, uint16_t code, int32_t value);

/* EV_SYN / SYN_REPORT: the end of one report */
void input_sync(void);

/* Poll-driven producers (USB) plug their hardware drain in here.  It runs
 * with no input lock held: before /dev/input blocks, from poll scans, and
 * on every timer tick of CPU 0 (interrupt context: it must not sleep). */
void input_set_drain(void (*drain)(void));

/* The timer tick: service poll-driven producers */
void input_tick(void);

/* /dev/input: the events waiting right now (POLLIN | POLLRDNORM, or 0) */
uint32_t input_poll_events(void);

#endif /* MALIX_INPUT_CORE_H */
