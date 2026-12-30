#ifndef X86_64_MMIO_H
#define X86_64_MMIO_H

#include <stdint.h>

/* Атрибуты листа окна MMIO (P|W|attr|NX) по флагам MMIO_*; заодно
   выбирает PAT-режим или PCD/PWT, если WC недоступен. */
uint64_t arch_mmio_prot(uint32_t flags);

/* Максимальный допустимый физический адрес для окна MMIO. */
uint64_t arch_mmio_phys_max(void);

#endif /* X86_64_MMIO_H */
