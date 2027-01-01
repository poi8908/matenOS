#include "power.h"
#include "ata.h"
#include "io.h"
#include "serial.h"

/* ACPI S5 values used by the common emulated chipsets.  Real hardware
 * normally needs the PM1a control port and SLP_TYP from its ACPI tables;
 * these three ports cover QEMU, Bochs and VirtualBox. */
#define PIIX4_PM1A_CNT   0x604
#define BOCHS_PM1A_CNT   0xB004
#define VBOX_PM1A_CNT    0x4004
#define ACPI_S5_ENABLE   0x2000

void power_shutdown(void)
{
    serial_write("power: shutdown requested\n");

    /* Every SYSTEM write already flushes, but make the final state explicit
     * before asking the chipset to cut power. */
    (void)ata_flush();

    outw(PIIX4_PM1A_CNT, ACPI_S5_ENABLE);
    outw(BOCHS_PM1A_CNT, ACPI_S5_ENABLE);
    outw(VBOX_PM1A_CNT, ACPI_S5_ENABLE);

    /* If the firmware does not implement ACPI S5, stop safely instead of
     * spinning in a busy loop. */
    cpu_cli();
    for (;;)
        cpu_hlt();
}
