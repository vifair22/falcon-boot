/* falcon jump: stopping the USB controllers a module started (DESIGN
 * Section 13.6).
 *
 * A running controller is a bus master with addresses in its module's slot:
 * UHCI walks a frame list there every millisecond, OHCI writes its frame
 * number there as often, and what either finds after the memory has a new
 * owner it takes for descriptors. So the controller stops before the slot's
 * memory is anybody else's.
 *
 * In the core and not an operation of the module, because the module can be
 * another program's: station-legacy releases the resident of the jump that
 * started it, and has only the block's entry points to know it by.
 *
 * Halted and no more: the ports, their owners and bus mastering stay as they
 * are, for whatever system resets the controller next.
 */

#include <start/bios.h>

#include <hw/usb/hcstop.h>
#include <hw/pci.h>

#define CTL_MAX 4u              /* of a kind, as the modules start */
#define WAIT_STEPS 2000u        /* 10 us each */

static int uhci_halt(const pci_loc *at)
{
    uint16_t io = (uint16_t)(pci_read32(at->bus, at->dev, at->fn, 0x20) &
                             0xFFE0u);
    unsigned i;

    if (io == 0)
        return 0;
    outw(io, 0);                             /* USBCMD: run off */
    for (i = 0; i < WAIT_STEPS; i++) {
        if ((inw((uint16_t)(io + 2u)) & 0x0020u) != 0)  /* USBSTS halted */
            return 1;
        io_delay_us(10);
    }
    return 0;
}

/* The controller's registers, or NULL where the modules would not have
 * started it either. */
static volatile uint8_t *mem_bar(const pci_loc *at)
{
    uint32_t bar = pci_read32(at->bus, at->dev, at->fn, 0x10);

    if ((bar & 1u) != 0 || (bar & ~0xFu) == 0 ||
        ((bar & 0x6u) == 0x4u &&
         pci_read32(at->bus, at->dev, at->fn, 0x14) != 0))
        return (volatile uint8_t *)0;
    return (volatile uint8_t *)(uintptr_t)(bar & ~0xFu);
}

static int ohci_halt(const pci_loc *at)
{
    volatile uint8_t *mm = mem_bar(at);
    volatile uint32_t *control;

    if (mm == (volatile uint8_t *)0)
        return 0;
    control = (volatile uint32_t *)(mm + 0x04u);
    *control = 0;                            /* the USBRESET state, lists off */
    io_delay_us(2000);                       /* the frame it was in */
    return (*control & 0xC0u) == 0;
}

static int ehci_halt(const pci_loc *at)
{
    volatile uint8_t *mm = mem_bar(at);
    volatile uint32_t *cmd;
    volatile uint32_t *sts;
    unsigned i;

    if (mm == (volatile uint8_t *)0)
        return 0;
    cmd = (volatile uint32_t *)(mm + mm[0]);
    sts = cmd + 1;
    *cmd &= ~1u;                             /* USBCMD: run off */
    for (i = 0; i < WAIT_STEPS; i++) {
        if ((*sts & 0x1000u) != 0)           /* USBSTS halted */
            return 1;
        io_delay_us(10);
    }
    return 0;
}

static const struct {
    unsigned    slot;
    uint32_t    pci;
    const char *name;
    int       (*halt)(const pci_loc *at);
} k_kinds[] = {
    { JMOD_SLOT_UHCI, 0x0C0300u, "UHCI", uhci_halt },
    { JMOD_SLOT_OHCI, 0x0C0310u, "OHCI", ohci_halt },
    { JMOD_SLOT_EHCI, 0x0C0320u, "EHCI", ehci_halt },
};

void hcstop_slot(unsigned slot)
{
    unsigned k;

    for (k = 0; k < sizeof k_kinds / sizeof k_kinds[0]; k++) {
        pci_loc at;
        unsigned nth;
        unsigned halted = 0;

        if (k_kinds[k].slot != slot)
            continue;
        for (nth = 0; nth < CTL_MAX &&
                      pci_find_class(k_kinds[k].pci, nth, &at) == 0; nth++)
            halted += k_kinds[k].halt(&at) != 0;
        bios_puts("falcon-bios: USB: ");
        bios_puts(k_kinds[k].name);
        bios_puts(" stopped, ");
        bios_put_dec(halted);
        bios_puts(" of ");
        bios_put_dec(nth);
        bios_puts("\n");
    }
}

void hcstop_entry(uint32_t entry)
{
    if (entry >= JMOD_REGION && entry < JMOD_REGION_END)
        hcstop_slot((entry - JMOD_REGION) / JMOD_SLOT_BYTES);
}
