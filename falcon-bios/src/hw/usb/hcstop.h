/* falcon jump: stopping the USB controllers a module started (DESIGN
 * Section 13.6). See hcstop.c. */

#ifndef FALCON_BIOS_HCSTOP_H
#define FALCON_BIOS_HCSTOP_H

#include <stdint.h>

/* Stops every controller of the kind the USB module in slot `slot`
 * (JMOD_SLOT_UHCI, _OHCI, _EHCI) drives, said on serial; any other slot is
 * nothing to stop. Only for a module that has probed: before that the
 * controllers are the BIOS's. */
void hcstop_slot(unsigned slot);

/* The same for the module the entry point `entry` is in. */
void hcstop_entry(uint32_t entry);

#endif /* FALCON_BIOS_HCSTOP_H */
