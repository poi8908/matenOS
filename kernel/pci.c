#include "pci.h"
#include "io.h"

uint32_t pci_read32(uint8_t bus, uint8_t dev, uint8_t func, uint8_t off)
{
    uint32_t address = 0x80000000u |
        ((uint32_t)bus << 16) |
        ((uint32_t)dev << 11) |
        ((uint32_t)func << 8) |
        (off & 0xFC);
    outl(0xCF8, address);
    return inl(0xCFC);
}

void pci_write32(uint8_t bus, uint8_t dev, uint8_t func, uint8_t off, uint32_t value)
{
    uint32_t address = 0x80000000u |
        ((uint32_t)bus << 16) |
        ((uint32_t)dev << 11) |
        ((uint32_t)func << 8) |
        (off & 0xFC);
    outl(0xCF8, address);
    outl(0xCFC, value);
}

int pci_find(uint16_t vendor, uint16_t device, uint8_t *bus_out, uint8_t *dev_out, uint8_t *func_out)
{
    uint8_t bus, dev, func;
    for (bus = 0; bus < 255; bus++) {
        for (dev = 0; dev < 32; dev++) {
            for (func = 0; func < 8; func++) {
                uint32_t id = pci_read32(bus, dev, func, 0);
                if ((uint16_t)id == 0xFFFF)
                    continue;
                if ((uint16_t)id == vendor && (uint16_t)(id >> 16) == device) {
                    *bus_out = bus;
                    *dev_out = dev;
                    *func_out = func;
                    return 1;
                }
            }
        }
    }
    return 0;
}
