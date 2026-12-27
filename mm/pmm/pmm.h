#ifndef MM_PMM_H
#define MM_PMM_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "mm/layout.h"   /* phys_to_virt()/virt_to_phys() */
#include "mm/pmm/pmm_chunk.h" /* chunked metadata, PMM_MAX_PAGES */
/* публичная статистика для SYSCALL_PMM_STATS */
#include "kernel/syscall/syscall.h"

/* Buddy-аллокатор с chunked struct page, зоны DMA32/NORMAL; лок зоны (g_heap_lock -> zone->lock). */

#define PMM_PAGE_SIZE      4096ULL
#define PMM_PAGE_SHIFT     12
#define PMM_MAX_ORDER      12u          /* порядки 0..11 */
#define PMM_MAX_ORDER_IDX  (PMM_MAX_ORDER - 1)

/* зоны: DMA32 — < 4 ГиБ, NORMAL — выше */
#define PMM_ZONE_DMA32     0u
#define PMM_ZONE_NORMAL    1u
#define PMM_ZONE_COUNT     2u
#define PMM_ZONE_NONE      0xFFu

#define PMM_ZONE_MASK(z)    (1u << (z))
#define PMM_ZONE_MASK_DMA32  PMM_ZONE_MASK(PMM_ZONE_DMA32)
#define PMM_ZONE_MASK_NORMAL PMM_ZONE_MASK(PMM_ZONE_NORMAL)
#define PMM_ZONE_MASK_ALL    (PMM_ZONE_MASK_DMA32 | PMM_ZONE_MASK_NORMAL)
#define PMM_DMA32_LIMIT      0x100000000ULL   /* 4 ГиБ */

#define PMM_ZONE_MASK_KERNEL_PHYS  PMM_ZONE_MASK_ALL

/* флаги struct page */

#define PG_FREE     0x0001u  /* голова блока в free_list */
#define PG_RESERVED 0x0002u  /* не отдаётся */
#define PG_ZERO     0x0004u  /* содержимое нулевое */
#define PG_BLOCK    0x0008u  /* выдан malloc_pages() */
#define PG_COMPOUND 0x0010u  /* голова составного блока */
/* хвост составного блока */
#define PG_TAIL     0x0020u
/* страница общая (CoW) */
#define PG_COW      0x0040u

#define PMM_PFN_NONE 0xFFFFFFFFu

/* 16 байт; ссылки в списках — индексы PFN */
typedef struct page
{
    union
    {
        struct { uint32_t next; uint32_t prev; } free; /* только при PG_FREE */
        uint64_t raw;
    };
    uint16_t flags;    /* PG_* */
    uint16_t refcount; /* 0..65535; для CoW. Обычный блок — 1 */
    uint8_t  order;    /* порядок buddy-блока, если это голова */
    uint8_t  zone;     /* PMM_ZONE_*; PMM_ZONE_NONE — страница не наша */
    uint8_t  region;   /* id региона карты; 0xFF — вне регионов */
    uint8_t  pad;      /* резерв */
} page_t;

_Static_assert(sizeof(page_t) == 16, "struct page must stay 16 bytes");


/* инициализация; вызывать один раз до включения прерываний */
void pmm_init(void);

/* физический адрес блока из 2^order страниц; 0 — нет памяти */
uint64_t pmm_alloc_pages(uint32_t order, uint32_t zone_mask);

/* то же + зануление блока */
uint64_t pmm_alloc_pages_zeroed(uint32_t order, uint32_t zone_mask);

/* вернуть блок; некорректный вызов игнорируется */
void pmm_free_pages(uint64_t phys, uint32_t order);

/* непрерывный блок >= npages, выровненный на align и ниже max_addr; 0 — нет места */
uint64_t pmm_alloc_contig(size_t npages, size_t align, uint64_t max_addr);

/* порядок для npages и размер блока */
uint32_t pmm_order_for(size_t npages);
size_t   pmm_block_size(size_t npages);

/* размер блока по физическому адресу; 0 — не наш/свободен */
size_t   pmm_block_bytes(uint64_t phys);

/* пометить голову блока PG_BLOCK */
void     pmm_mark_block(uint64_t phys);

uint64_t pmm_zero_page(void);

/* занулить блок */
void pmm_zero_block(uint64_t phys, uint32_t order);

/* struct page по физическому адресу */
page_t *pmm_page(uint64_t phys);

/* обёртки над phys_to_virt()/virt_to_phys() */
static inline void *pmm_phys_to_virt(uint64_t phys) { return phys_to_virt(phys); }
static inline uint64_t pmm_virt_to_phys(const void *va) { return virt_to_phys(va); }

/* refcount для CoW */
void pmm_get_page(uint64_t phys);  /* ++refcount */
int  pmm_put_page(uint64_t phys);  /* 1 — последняя ссылка (вызывать pmm_free_pages) */

typedef struct
{
    uint64_t total_pages;  /* отдано pmm (usable минус metadata/куча) */
    uint64_t free_pages;
    uint64_t used_pages;
    uint64_t total_bytes;
    uint64_t free_bytes;
    uint64_t metadata_bytes;
    uint64_t metadata_phys;    /* PA первого chunk (для лога/совместимости) */
    uint64_t max_phys_addr;
    uint64_t alloc_calls;
    uint64_t free_calls;
    uint64_t bad_free;         /* отвергнутые pmm_free_pages (двойное и пр.) */
    uint64_t zero_skipped;     /* пропущено зануление */
    uint32_t metadata_chunks;  /* число выделенных metadata-чанков */
    uint32_t regions;
    struct
    {
        uint64_t total_pages;
        uint64_t free_pages;
        uint32_t free_blocks[PMM_MAX_ORDER]; /* число блоков каждого порядка */
    } zone[PMM_ZONE_COUNT];
} pmm_kernel_stats_t;

void pmm_get_stats(pmm_kernel_stats_t *st);

/* публичная статистика для SYSCALL_PMM_STATS */
void pmm_get_public_stats(pmm_stats_t *st);


#endif /* MM_PMM_H */
