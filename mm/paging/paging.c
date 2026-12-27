#include "paging.h"
#include <stdint.h>
#include <stddef.h>
#include "mm/layout.h"
#include "mm/pmm/pmm.h"

uint64_t *pool_alloc(void)
{
    uint64_t pa = pmm_alloc_pages_zeroed(0, PMM_ZONE_MASK_KERNEL_PHYS);

    if (!pa)
        return NULL;
    return (uint64_t *)phys_to_virt(pa);
}

void pool_free(uint64_t *pt)
{
    if (!pt)
        return;

    uint64_t pa = virt_to_phys((const void *)pt);

    if (!pa || (pa & (PAGE_SIZE - 1)) != 0)
        return;

    pmm_free_pages(pa, 0);
}

uint64_t pool_phys(const uint64_t *pt)
{

    return virt_to_phys((const void *)pt);
}