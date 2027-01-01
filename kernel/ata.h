#ifndef MATENOS_ATA_H
#define MATENOS_ATA_H

#include <stdint.h>

int ata_init(void);
int ata_available(void);
int ata_read_sector(uint32_t lba, void *buffer);
int ata_write_sector(uint32_t lba, const void *buffer);
int ata_flush(void);

#endif
