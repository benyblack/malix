#ifndef MALIX_XHCI_H
#define MALIX_XHCI_H

#include <malix/types.h>

/* xHCI host controller driver (USB 3 eXtensible Host Controller Interface).
 *
 * Minimal and poll-driven: no interrupts, no MSI.  The controller is found by
 * PCI class, reset and brought up once at boot, every root-hub port with a
 * device is given a slot (Enable Slot + Address Device), and after that the
 * event ring only moves when xhci_poll() is called -- from the timer tick on
 * CPU 0 and from /dev/input reads and poll scans.  Every wait is bounded: a
 * controller that does not answer is logged and abandoned, boot never hangs. */

#define XHCI_MAX_DEV_SLOTS 4U

/* One USB device the driver addressed on a root-hub port */
struct xhci_usb_dev {
    uint8_t  slot_id;
    uint8_t  port;
    uint8_t  speed;    /* PORTSC speed: 1 FS, 2 LS, 3 HS, 4 SS */
    uint16_t mps0;     /* EP0 max packet size (guessed from speed) */
    uint16_t vendor;   /* filled by the class layer (device descriptor) */
    uint16_t product;
};

/* USB SETUP packet (USB 2.0 spec 9.3) as passed to control transfers */
struct usb_setup {
    uint8_t  bmRequestType;
    uint8_t  bRequest;
    uint16_t wValue;
    uint16_t wIndex;
    uint16_t wLength;
} __attribute__((packed));

/* Probe PCI for the controller, reset it and address every connected device.
 * Returns the number of devices found (bounded by XHCI_MAX_DEV_SLOTS). */
uint32_t xhci_init(void);

/* Enumerated devices (0 .. xhci_dev_count()-1) */
uint32_t              xhci_dev_count(void);
struct xhci_usb_dev  *xhci_dev(uint32_t i);

/* One control transfer over a slot's EP0: SETUP, optional data stage, status.
 * got_out (optional) receives the bytes actually transferred (IN).  Returns
 * 0 on success (completion code Success or Short Packet), -EIO otherwise. */
int xhci_control_transfer(uint8_t slot_id, const void *setup, void *data,
                          uint16_t len, uint16_t *got_out, bool data_in);

/* Re-read the EP0 max packet size from the input context (Evaluate Context),
 * for after the device descriptor corrected the speed-based guess. */
int xhci_evaluate_ep0(uint8_t slot_id, uint16_t mps);

/* Configure the slot's interrupt-IN endpoint (Configure Endpoint) and queue
 * the first transfer; reports then flow to the handler below. */
int xhci_start_int_ep(uint8_t slot_id, uint8_t ep, uint16_t mps,
                      uint8_t binterval);

/* Report delivery: set once by the HID layer before any endpoint runs; the
 * call happens outside every lock, in whatever context ran xhci_poll(). */
typedef void (*xhci_report_fn)(uint8_t slot_id, const uint8_t *buf, uint32_t len);
void xhci_set_report_handler(xhci_report_fn fn);

/* Service the event ring, deliver reports and re-queue interrupt transfers.
 * Safe from the timer tick (interrupt context, any CPU) and from process
 * context; never sleeps, never waits. */
void xhci_poll(void);

#endif /* MALIX_XHCI_H */
