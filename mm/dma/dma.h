#ifndef MM_DMA_H
#define MM_DMA_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "mm/pmm/pmm.h"


#define DMA_ZONE_MASK   PMM_ZONE_MASK_DMA32

#define DMA_F_NONZERO 0x1u   /* не занулять буфер */

/* Результат dma_alloc: ядерный указатель, DMA-адрес и размер блока */
typedef struct
{
    void     *virt;
    uint64_t  phys;
    size_t    size;
} dma_buf_t;

/* Непрерывный буфер из зоны DMA32 (< 4 ГиБ); при ошибке — нули */
dma_buf_t dma_alloc(size_t size, size_t align, uint32_t flags);

void      dma_free(dma_buf_t *buf);

uint64_t  dma_to_phys(const void *virt);

void     *dma_to_virt(uint64_t dma_addr);

static inline bool dma_addr_ok_32(uint64_t addr, size_t size)
{
    return addr != 0 && addr + size >= addr && addr + size <= PMM_DMA32_LIMIT;
}

#define dma_wmb() __asm__ volatile("" ::: "memory")

#endif /* MM_DMA_H */
