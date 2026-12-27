// dma.c — DMA API: зона DMA32 и преобразование указатель <-> DMA-адрес
#include "mm/dma/dma.h"
#include "mm/pmm/pmm.h"
#include "lib/string/string.h"

dma_buf_t dma_alloc(size_t size, size_t align, uint32_t flags)
{
    dma_buf_t r = {0, 0, 0};

    if (size == 0 || size > SIZE_MAX - (size_t)(PMM_PAGE_SIZE - 1))
        return r;

    size_t bytes = (size + (size_t)(PMM_PAGE_SIZE - 1)) & ~(size_t)(PMM_PAGE_SIZE - 1);

    /* align — степень двойки, не меньше страницы */
    if (align < (size_t)PMM_PAGE_SIZE || (align & (align - 1)) != 0)
        align = (size_t)PMM_PAGE_SIZE;

    /* зона DMA32 (< 4 ГиБ) */
    uint64_t pa = pmm_alloc_contig(bytes / (size_t)PMM_PAGE_SIZE, align,
                                   PMM_DMA32_LIMIT);
    if (!pa)
        return r;

    r.phys = pa;
    r.virt = pmm_phys_to_virt(pa);

    /* фактический размер блока buddy */
    r.size = pmm_block_bytes(pa);
    if (r.size == 0)
        r.size = pmm_block_size(bytes / (size_t)PMM_PAGE_SIZE);

    if (!(flags & DMA_F_NONZERO))
        memset(r.virt, 0, r.size);   /* зануляем весь блок */

    return r;
}

void dma_free(dma_buf_t *buf)
{
    if (!buf || !buf->phys)
        return;

    /* освобождаем по фактическому размеру блока */
    size_t bytes = pmm_block_bytes(buf->phys);
    if (bytes >= (size_t)PMM_PAGE_SIZE)
        pmm_free_pages(buf->phys, pmm_order_for(bytes / (size_t)PMM_PAGE_SIZE));

    buf->virt = NULL;
    buf->phys = 0;
    buf->size = 0;
}

uint64_t dma_to_phys(const void *virt)
{
    if (!virt)
        return 0;

    return pmm_virt_to_phys(virt);
}

void *dma_to_virt(uint64_t dma_addr)
{
    if (!dma_addr)
        return NULL;

    return pmm_phys_to_virt(dma_addr);
}
