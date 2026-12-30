/* pci_config.c — доступ к конфигурационному пространству PCI (x86_64). */

#include <asm/pci.h>
#include <asm/io.h>
#include <stdint.h>

#define CONFIG_ADDRESS_PORT 0xCF8
#define CONFIG_DATA_PORT 0xCFC

/* Формирование 32-битного адреса конфигурации (Mechanism #1) */
static uint32_t pci_conf_addr(uint8_t bus, uint8_t device,
                              uint8_t function, uint8_t offset)
{
    return (uint32_t)((1u << 31) |
                      ((uint32_t)bus << 16) |
                      ((uint32_t)device << 11) |
                      ((uint32_t)function << 8) |
                      (offset & 0xFC));
}

uint32_t arch_pci_config_read32(uint8_t bus, uint8_t device,
                                uint8_t function, uint8_t offset)
{
    uint32_t addr = pci_conf_addr(bus, device, function, offset);
    io_write32(CONFIG_ADDRESS_PORT, addr);
    return io_read32(CONFIG_DATA_PORT);
}

void arch_pci_config_write32(uint8_t bus, uint8_t device,
                             uint8_t function, uint8_t offset, uint32_t value)
{
    uint32_t addr = pci_conf_addr(bus, device, function, offset);
    io_write32(CONFIG_ADDRESS_PORT, addr);
    io_write32(CONFIG_DATA_PORT, value);
}
