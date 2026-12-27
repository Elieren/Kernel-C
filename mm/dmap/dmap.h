#ifndef MM_DMAP_H
#define MM_DMAP_H

/* direct map всей физической памяти: VA = DIRECT_MAP_BASE + PA */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <boot/bootinfo.h>

/* Строит direct map и переключает CR3; вызывать после memblock_init() и
   до pmm_init()/paging_init(). Таблицы выделяются из memblock (< 4 GiB). */
uint64_t dmap_init(const boot_info_t *bi);

/* Диапазон физических адресов попадает в замапленные direct map диапазоны. */
bool dmap_phys_mapped(uint64_t pa, uint64_t len);

#endif /* MM_DMAP_H */
