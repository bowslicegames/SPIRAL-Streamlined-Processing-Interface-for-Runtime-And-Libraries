/* Spiral - xHCI host controller and USB HID boot devices
 *
 * Modern x86 machines have no PS/2 controller at all: the keyboard and the
 * mouse are USB devices behind an xHCI controller.  This driver talks to the
 * standard xHCI register interface (capability, operational, runtime and
 * doorbell register sets), drives the command/event/transfer rings from the
 * xHCI 1.0 specification, enumerates the root ports and binds the first
 * HID boot-protocol interface on each device to the kernel input model.
 *
 * The driver is polled: the event ring is drained from the timer tick, so it
 * does not need MSI/MSI-X or an interrupt route through the IOAPIC.  It never
 * assumes a port number or a vendor; a machine with no xHCI controller is
 * reported as absent.
 */
#ifndef SPIRAL_XHCI_H
#define SPIRAL_XHCI_H

#include "kernel.h"

#define XHCI_MAX_DEVICES 4

typedef struct {
    bool      present;
    char      version[16];       /* "xHCI 1.0" as reported by the controller */
    int       ports;             /* root ports enumerated */
    int       devices;           /* HID devices bound */
    int       keyboards;
    int       mice;
    char      note[64];          /* why a port or the controller was skipped */
} xhci_info_t;

void  xhci_init(void);            /* probe, reset, enumerate root ports */
void  xhci_shutdown(void);        /* quiesce for a soft restart of input */
void  xhci_poll(void);            /* drain the event ring (timer tick) */
const xhci_info_t *xhci_info(void);

/* Translate one HID keyboard usage into the kernel's input event.  Returns
 * the in_event_type, or -1 when the usage has no Spiral event; *ch receives
 * the character for IN_CHAR.  Used by the driver and checked by the test. */
int   xhci_hid_translate(uint8_t usage, bool shift, bool ctrl, bool num,
                          char *ch);

#endif /* SPIRAL_XHCI_H */
