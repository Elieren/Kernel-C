#ifndef MM_MEMBLOCK_H
#define MM_MEMBLOCK_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <boot/bootinfo.h>

/* Bump-аллокатор физической памяти: BSP, до появления pmm. */

/* Забрать USABLE-регионы из boot_info, вырезать образ ядра. */
void memblock_init(const boot_info_t *bi);

/* Вырезать [base, base+size) из свободных. */
void memblock_reserve(uint64_t base, uint64_t size);
void memblock_reserve_range(uint64_t base, uint64_t size);

/* Вернуть последний выданный кусок (LIFO); иначе игнорируется. */
void memblock_free(uint64_t base, uint64_t size);

/* Аллокация физического адреса; 0 — нет места. */
uint64_t memblock_alloc_phys(size_t size, size_t align, uint64_t max_addr);

void *memblock_alloc(size_t size, size_t align);

/* Сколько ещё свободно (сумма по оставшимся диапазонам). */
uint64_t memblock_avail(void);

/* Итератор по свободным диапазонам; false — конец. */
bool memblock_available(uint32_t index, uint64_t *start, uint64_t *end);

/* Число оставшихся (непустых) свободных диапазонов. */
uint32_t memblock_available_count(void);

/* Отдать остаток pmm; после этого аллокации возвращают 0. */
void memblock_finalize(void);
bool memblock_finalized(void);

/* Статистика аллокатора. */
typedef struct
{
    uint64_t total;       /* всего usable на входе (сумма USABLE-регионов) */
    uint64_t reserved;    /* вырезано резервом */
    uint64_t allocated;   /* выдано и не возвращено */
    uint64_t avail;       /* остаток */
    uint32_t ranges;      /* число свободных диапазонов */
    uint32_t init_ranges; /* диапазонов на входе */
} memblock_stats_t;

void memblock_get_stats(memblock_stats_t *st);

#endif /* MM_MEMBLOCK_H */
