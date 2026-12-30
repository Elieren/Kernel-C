#ifndef X86_64_PCI_H
#define X86_64_PCI_H

#include <stdint.h>

/* Configuration space (Mechanism #1, ports 0xCF8/0xCFC). */
uint32_t arch_pci_config_read32(uint8_t bus, uint8_t device,
                                uint8_t function, uint8_t offset);
void arch_pci_config_write32(uint8_t bus, uint8_t device,
                             uint8_t function, uint8_t offset, uint32_t value);

#endif /* X86_64_PCI_H */
