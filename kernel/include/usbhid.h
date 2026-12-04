#ifndef MALIX_USBHID_H
#define MALIX_USBHID_H

/* USB HID class driver on top of the xHCI transport (xhci.h): enumerates
 * descriptors over control transfers, classifies every HID interface as
 * keyboard or pointer, switches boot-protocol keyboards to the boot report
 * layout, parses pointer report descriptors and decodes reports into evdev
 * events in the input core (input.c). */

/* Called once from kmain after xhci_init(); a no-op without USB devices */
void usbhid_init(void);

#endif /* MALIX_USBHID_H */
