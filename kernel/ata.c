#include "ata.h"
#include "io.h"
#include "serial.h"

/* Primary PATA channel.  We only use the master device with 28-bit LBA
 * polling.  No IRQ14 is enabled, so this works before the IDT/PIC are ready. */

#define ATA_DATA    0x1F0
#define ATA_ERROR   0x1F1
#define ATA_COUNT   0x1F2
#define ATA_LBA0    0x1F3
#define ATA_LBA1    0x1F4
#define ATA_LBA2    0x1F5
#define ATA_DRIVE   0x1F6
#define ATA_STATUS  0x1F7
#define ATA_COMMAND 0x1F7
#define ATA_CTRL    0x3F6

#define ATA_SR_BSY  0x80
#define ATA_SR_DRQ  0x08
#define ATA_SR_ERR  0x01

static int ata_ready = 0;

static int ata_fail(const char *why)
{
    serial_write("ata: ");
    serial_write(why);
    serial_write("\n");
    return 0;
}

static void ata_delay(void)
{
    /* Four reads of the alternate status register give roughly 400 ns. */
    (void)inb(ATA_CTRL);
    (void)inb(ATA_CTRL);
    (void)inb(ATA_CTRL);
    (void)inb(ATA_CTRL);
}

static int ata_wait(int need_drq)
{
    uint32_t i;

    for (i = 0; i < 1000000u; i++) {
        uint8_t status = inb(ATA_STATUS);

        if (status == 0xFF)
            return 0;
        if (status & ATA_SR_BSY)
            continue;
        if (status & ATA_SR_ERR)
            return 0;
        if (!need_drq || (status & ATA_SR_DRQ))
            return 1;
    }
    return 0;
}

int ata_init(void)
{
    int i;
    uint16_t id[256];

    ata_ready = 0;

    /* Select primary master with LBA enabled and send IDENTIFY DEVICE. */
    outb(ATA_DRIVE, 0xE0);
    ata_delay();
    outb(ATA_COUNT, 0);
    outb(ATA_LBA0, 0);
    outb(ATA_LBA1, 0);
    outb(ATA_LBA2, 0);
    outb(ATA_COMMAND, 0xEC);
    ata_delay();

    if (inb(ATA_STATUS) == 0 || inb(ATA_STATUS) == 0xFF)
        return ata_fail("IDENTIFY: no primary master");

    if (!ata_wait(1))
        return ata_fail("IDENTIFY: timeout/error");

    /* ATAPI devices leave a non-zero signature in LBA1/LBA2 after
     * IDENTIFY; those are not usable as raw ATA block devices here. */
    if (inb(ATA_LBA1) == 0x14 && inb(ATA_LBA2) == 0xEB)
        return ata_fail("primary master is ATAPI, not ATA");

    for (i = 0; i < 256; i++)
        id[i] = inw(ATA_DATA);

    if (id[0] == 0)
        return ata_fail("IDENTIFY: zero device signature");

    (void)ata_wait(0);
    ata_ready = 1;
    serial_write("ata: primary master IDENTIFY ok\n");
    return 1;
}

int ata_available(void)
{
    return ata_ready;
}

static int ata_set_lba(uint32_t lba)
{
    if (!ata_ready || lba > 0x0FFFFFFFu)
        return 0;

    outb(ATA_DRIVE, (uint8_t)(0xE0 | ((lba >> 24) & 0x0F)));
    ata_delay();
    outb(ATA_COUNT, 1);
    outb(ATA_LBA0, (uint8_t)(lba & 0xFF));
    outb(ATA_LBA1, (uint8_t)((lba >> 8) & 0xFF));
    outb(ATA_LBA2, (uint8_t)((lba >> 16) & 0xFF));
    return 1;
}

int ata_read_sector(uint32_t lba, void *buffer)
{
    uint16_t *words = (uint16_t *)buffer;
    int i;

    if (!ata_set_lba(lba))
        return 0;
    outb(ATA_COMMAND, 0x20);
    ata_delay();
    if (!ata_wait(1))
        return 0;

    for (i = 0; i < 256; i++)
        words[i] = inw(ATA_DATA);

    if (!ata_wait(0))
        return 0;
    return 1;
}

int ata_write_sector(uint32_t lba, const void *buffer)
{
    const uint16_t *words = (const uint16_t *)buffer;
    int i;

    if (!ata_set_lba(lba)) {
        serial_write("ata: write LBA select failed\n");
        return 0;
    }
    outb(ATA_COMMAND, 0x30);
    ata_delay();
    if (!ata_wait(1)) {
        serial_write("ata: write DRQ timeout\n");
        return 0;
    }

    for (i = 0; i < 256; i++)
        outw(ATA_DATA, words[i]);

    ata_delay();
    if (!ata_wait(0)) {
        serial_write("ata: write completion error\n");
        return 0;
    }
    return 1;
}

int ata_flush(void)
{
    if (!ata_ready)
        return 0;
    outb(ATA_COMMAND, 0xE7);
    ata_delay();
    if (!ata_wait(0)) {
        serial_write("ata: FLUSH failed\n");
        return 0;
    }
    return 1;
}
