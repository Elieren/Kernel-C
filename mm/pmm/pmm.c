// физический аллокатор (buddy) + массив struct page
#include "mm/pmm/pmm.h"
#include "mm/memblock/memblock.h"
#include <boot/bootinfo.h>
#include "lib/sync/spinlock/spinlock.h"
#include "lib/string/string.h"
#include "kernel/panic/panic.h"


typedef struct
{
    uint64_t total_pages;                /* отдано зоне (usable) */
    uint64_t free_pages;
    uint32_t free_list[PMM_MAX_ORDER];   /* PFN головы или PMM_PFN_NONE */
    spinlock_t lock;                     /* свой лок на зону (листовой) */
} pmm_zone_t;

/* Метаданные: массив физических адресов чанков struct page.
   Один чанк = PMM_META_CHUNK_PAGES страниц (1 GiB физики), 4 MiB metadata. */
#define PMM_META_CHUNK_BYTES (PMM_META_CHUNK_PAGES * 16ULL)
_Static_assert(PMM_META_CHUNK_BYTES == (4ULL << 20),
               "metadata chunk size must stay 4 MiB");
static uint64_t   g_meta_chunk_pa[PMM_META_MAX_CHUNKS];
static uint8_t    g_meta_needed[(PMM_META_MAX_CHUNKS + 7u) / 8u];
static uint64_t   g_meta_phys;      /* PA первого chunk (для лога) */
static uint32_t   g_meta_chunk_count;
static uint64_t   g_page_count;     /* = ceil(max_phys_addr / 4 КиБ) */
static pmm_zone_t g_zones[PMM_ZONE_COUNT];
static uint64_t   g_zero_page;      /* PA нулевой страницы */
static uint64_t   g_alloc_count, g_free_count;
static uint64_t   g_bad_free;       /* отвергнутые free (двойное и пр.) */
static uint64_t   g_zero_skipped;   /* пропущено зануление (dmap ещё не готов) */

static uint32_t   g_region_count;
static uint32_t   g_map_regions;    /* boot_info.region_count */
static uint32_t   g_map_usable;     /* boot_info.usable_count */
static uint64_t   g_meta_bytes;     /* фактически взято под struct page */
static uint64_t   g_max_phys;       /* copy max_phys_addr (для dump) */
static uint64_t   g_usable_total;   /* usable на входе в pmm */
static uint64_t   g_other_bytes;    /* взято из memblock до pmm (куча и пр.) */
static bool       g_pmm_ready;


/* Указатель на struct page или NULL для pfn вне выделенных чанков.
   До pmm_init() массив чанков нулевой, поэтому page_try() безопасен. */
static inline page_t *page_try(uint64_t pfn)
{
    if (pfn >= g_page_count)
        return NULL;

    uint64_t ci = pmm_meta_chunk_index(pfn);
    if (ci >= PMM_META_MAX_CHUNKS)
        return NULL;

    uint64_t pa = g_meta_chunk_pa[ci];
    if (!pa)
        return NULL;

    return (page_t *)pmm_phys_to_virt(pa) + pmm_meta_chunk_offset(pfn);
}

static inline page_t *page_at(uint64_t pfn)
{
    return page_try(pfn);
}

static inline uint32_t zone_of_pfn(uint64_t pfn)
{
    return (pfn < (PMM_DMA32_LIMIT >> PMM_PAGE_SHIFT)) ? PMM_ZONE_DMA32 : PMM_ZONE_NORMAL;
}

static inline uint64_t block_bytes(uint32_t order)
{
    return (uint64_t)PMM_PAGE_SIZE << order;
}

/* списки свободных блоков (под локом зоны) */

static void list_push(pmm_zone_t *z, uint32_t order, uint32_t pfn)
{
    page_t *p = page_at(pfn);
    uint32_t head = z->free_list[order];

    p->free.prev = PMM_PFN_NONE;
    p->free.next = head;
    if (head != PMM_PFN_NONE)
        page_at(head)->free.prev = pfn;
    z->free_list[order] = pfn;
}

static void list_remove(pmm_zone_t *z, uint32_t order, uint32_t pfn)
{
    page_t *p = page_at(pfn);

    if (p->free.prev != PMM_PFN_NONE)
        page_at(p->free.prev)->free.next = p->free.next;
    else
        z->free_list[order] = p->free.next;
    if (p->free.next != PMM_PFN_NONE)
        page_at(p->free.next)->free.prev = p->free.prev;
    p->free.next = PMM_PFN_NONE;
    p->free.prev = PMM_PFN_NONE;
}

/* освобождение с объединением buddy */

/* вернуть блок в free-список, сливая с buddy той же зоны и региона */
static void __pmm_free_one(uint64_t pfn, uint32_t order)
{
    page_t *p = page_at(pfn);

    while (order < PMM_MAX_ORDER_IDX)
    {
        uint64_t buddy = pfn ^ (1ULL << order);
        if (buddy >= g_page_count)
            break;

        page_t *b = page_try(buddy);
        if (!b || !(b->flags & PG_FREE))
            break;                                  /* занят/резерв/дыра/нет metadata */
        if (b->order != (uint8_t)order)
            break;                                  /* не голова блока этого порядка */
        if (b->zone != p->zone)
            break;                                  /* НЕ через границу зоны (4 ГиБ) */
        if (b->region != p->region)
            break;                                  /* НЕ через границу региона */

        list_remove(&g_zones[b->zone], order, (uint32_t)buddy);
        b->flags &= (uint16_t)~PG_FREE;
        b->order = 0;

        if (buddy < pfn)                            /* голова — младший адрес */
        {
            p->flags = PG_TAIL;                     /* больше не голова */
            p->order = 0;
            pfn = buddy;
            p = page_at(pfn);
        }
        else
        {
            b->flags = PG_TAIL;
        }
        order++;
    }

    p->order = (uint8_t)order;
    p->refcount = 0;
    p->flags = (uint16_t)((p->flags & ~(PG_BLOCK | PG_COMPOUND | PG_RESERVED |
                                        PG_TAIL)) |
                          PG_FREE);
    list_push(&g_zones[p->zone], order, (uint32_t)pfn);
}

/* выделение (под локом зоны) */

/* раздробить блок до order; верхние половины — в списки */
static void zone_split_take(pmm_zone_t *z, uint32_t pfn, uint32_t o, uint32_t order)
{
    page_t *p = page_at(pfn);

    p->flags &= (uint16_t)~(PG_FREE | PG_RESERVED | PG_ZERO);

    while (o > order)
    {
        o--;
        uint32_t upper = pfn + (1u << o);
        page_t *u = page_at(upper);

        u->flags = PG_FREE;
        u->order = (uint8_t)o;
        u->zone = p->zone;
        u->region = p->region;
        u->refcount = 0;
        u->pad = 0;
        list_push(z, o, upper);
    }

    p->order = (uint8_t)order;
    p->refcount = 1;
    if (order > 0)
    {
        p->flags |= PG_COMPOUND;
        for (uint64_t i = 1; i < (1ULL << order); i++)
            page_at(pfn + i)->flags = PG_TAIL;
    }
    z->free_pages -= 1ULL << order;
}

static uint32_t zone_alloc(pmm_zone_t *z, uint32_t order)
{
    for (uint32_t o = order; o < PMM_MAX_ORDER; o++)
    {
        uint32_t pfn = z->free_list[o];
        if (pfn == PMM_PFN_NONE)
            continue;

        list_remove(z, o, pfn);
        zone_split_take(z, pfn, o, order);
        return pfn;
    }
    return PMM_PFN_NONE;
}


static void pmm_add_region(uint64_t base, uint64_t size, uint8_t rid)
{
    uint64_t pfn = base >> PMM_PAGE_SHIFT;
    uint64_t end = pfn + (size >> PMM_PAGE_SHIFT);

    if (end > g_page_count)                 /* за пределами массива */
        end = g_page_count;

    while (pfn < end)
    {
        uint32_t zone = zone_of_pfn(pfn);
        uint32_t order = PMM_MAX_ORDER_IDX;

        /* максимальный порядок: выровнен, влезает в диапазон и зону */
        while (order > 0)
        {
            uint64_t span = 1ULL << order;

            if ((pfn & (span - 1)) != 0)
            {
                order--;
                continue;
            }
            if (pfn + span > end)
            {
                order--;
                continue;
            }
            if (zone_of_pfn(pfn + span - 1) != zone)
            {
                order--;
                continue;
            }
            break;
        }

        /* зона и регион всем страницам блока */
        for (uint64_t i = 0; i < (1ULL << order); i++)
        {
            page_t *p = page_at(pfn + i);

            p->zone = (uint8_t)zone;
            p->region = rid;
            p->flags = i ? PG_TAIL : 0;
            p->refcount = 0;
            p->order = 0;
            p->pad = 0;
        }

        pmm_zone_t *z = &g_zones[zone];
        unsigned long fl = spin_lock_irqsave(&z->lock);
        __pmm_free_one(pfn, order);          /* с возможным слиянием */
        z->total_pages += 1ULL << order;
        z->free_pages += 1ULL << order;
        spin_unlock_irqrestore(&z->lock, fl);

        pfn += 1ULL << order;
    }
}


void pmm_init(void)
{
    const boot_info_t *bi = get_boot_info();

    if (g_pmm_ready)
        return;
    if (!bi)
        panic("PMM_NO_BOOT_INFO", true, false);

    g_max_phys = bi->max_phys_addr;
    g_map_regions = bi->region_count;
    g_map_usable = bi->usable_count;
    if (bi->max_phys_addr > UINT64_MAX - (PMM_PAGE_SIZE - 1))
        panic("PMM_BAD_MAX_PHYS", true, false);
    g_page_count = (bi->max_phys_addr + PMM_PAGE_SIZE - 1) >> PMM_PAGE_SHIFT;
    if (g_page_count == 0 || g_page_count > PMM_MAX_PAGES)
        panic("PMM_BAD_MAX_PHYS", true, false);

    /* Метаданные struct page: чанки по 1 GiB физики (4 MiB каждый).
       Выделяются из memblock по всей RAM (direct map уже построен dmap_init),
       а не одним непрерывным блоком ниже 4 GiB. Нужны только чанки,
       пересекающие доступные диапазоны memblock (дыры не занимают metadata). */
    memset(g_meta_chunk_pa, 0, sizeof(g_meta_chunk_pa));
    memset(g_meta_needed, 0, sizeof(g_meta_needed));
    g_meta_phys = 0;
    g_meta_chunk_count = 0;
    g_meta_bytes = 0;
    {
        uint64_t s = 0, e = 0;

        for (uint32_t idx = 0; memblock_available(idx, &s, &e); idx++)
        {
            if (e <= s)
                continue;

            uint64_t first_pfn = s >> PMM_PAGE_SHIFT;
            uint64_t last_pfn = (e - 1) >> PMM_PAGE_SHIFT;
            uint64_t c0 = pmm_meta_chunk_index(first_pfn);
            uint64_t c1 = pmm_meta_chunk_index(last_pfn);

            if (c1 >= PMM_META_MAX_CHUNKS)
                c1 = PMM_META_MAX_CHUNKS - 1;
            for (uint64_t c = c0; c <= c1; c++)
                g_meta_needed[c >> 3] |= (uint8_t)(1u << (c & 7u));
        }

        for (uint64_t c = 0; c < PMM_META_MAX_CHUNKS; c++)
        {
            if (!(g_meta_needed[c >> 3] & (uint8_t)(1u << (c & 7u))))
                continue;

            uint64_t pa = memblock_alloc_phys((size_t)PMM_META_CHUNK_BYTES,
                                              PMM_PAGE_SIZE, 0);
            if (!pa)
            {
                panic("PMM_METADATA_ALLOC_FAILED", true, false);
            }

            g_meta_chunk_pa[c] = pa;
            if (!g_meta_phys)
                g_meta_phys = pa;
            g_meta_chunk_count++;
            g_meta_bytes += PMM_META_CHUNK_BYTES;

            page_t *chunk = (page_t *)pmm_phys_to_virt(pa);
            memset(chunk, 0, (size_t)PMM_META_CHUNK_BYTES);
            /* все страницы изначально «не наши» */
            for (uint64_t i = 0; i < PMM_META_CHUNK_PAGES; i++)
                chunk[i].zone = PMM_ZONE_NONE;
        }
    }

    /* зоны: пустые списки и локи */
    for (uint32_t z = 0; z < PMM_ZONE_COUNT; z++)
    {
        memset(&g_zones[z], 0, sizeof(g_zones[z]));
        g_zones[z].lock = (spinlock_t)SPINLOCK_INIT;
        for (uint32_t o = 0; o < PMM_MAX_ORDER; o++)
            g_zones[z].free_list[o] = PMM_PFN_NONE;
    }

    /* регистрация остатка memblock отдельными регионами */
    {
        uint32_t rid = 0;
        uint32_t idx = 0;
        uint64_t s = 0, e = 0;

        while (memblock_available(idx++, &s, &e))
        {
            if (e <= s)
                continue;
            if (rid < 254)
                rid++;

            pmm_add_region(s, e - s, (uint8_t)rid);
        }
        g_region_count = rid;
    }

    /* снимок статистики memblock */
    {
        memblock_stats_t st;

        memblock_get_stats(&st);
        g_usable_total = st.total;
        g_other_bytes = (st.allocated > g_meta_bytes) ? (st.allocated - g_meta_bytes) : 0;
    }

    g_pmm_ready = true;

    {
        uint64_t z = pmm_alloc_pages(0, PMM_ZONE_MASK_KERNEL_PHYS);
        if (!z)
            z = pmm_alloc_pages(0, PMM_ZONE_MASK_ALL);
        if (!z)
            panic("PMM_ZERO_PAGE_ALLOC_FAILED", true, false);

        pmm_zero_block(z, 0);
        page_t *zp = pmm_page(z);
        if (zp)
        {
            zp->flags = PG_RESERVED | PG_ZERO;
            zp->refcount = 1;
        }
        g_zero_page = z;
    }

    /* memblock закрыт */
    memblock_finalize();

}


uint64_t pmm_alloc_pages(uint32_t order, uint32_t zone_mask)
{
    if (!g_pmm_ready || order > PMM_MAX_ORDER_IDX || zone_mask == 0)
        return 0;

    /* DMA32 первой */
    for (uint32_t z = 0; z < PMM_ZONE_COUNT; z++)
    {
        if (!(zone_mask & PMM_ZONE_MASK(z)))
            continue;

        pmm_zone_t *zone = &g_zones[z];
        unsigned long fl = spin_lock_irqsave(&zone->lock);
        uint32_t pfn = zone_alloc(zone, order);
        spin_unlock_irqrestore(&zone->lock, fl);

        if (pfn != PMM_PFN_NONE)
        {
            __atomic_add_fetch(&g_alloc_count, 1, __ATOMIC_RELAXED);
            return (uint64_t)pfn << PMM_PAGE_SHIFT;
        }
    }
    return 0;
}

void pmm_free_pages(uint64_t phys, uint32_t order)
{
    if (!g_pmm_ready || phys == 0 || order > PMM_MAX_ORDER_IDX)
        return;

    uint64_t pfn = phys >> PMM_PAGE_SHIFT;
    uint64_t span = 1ULL << order;

    if (pfn >= g_page_count || pfn + span > g_page_count ||
        (pfn & (span - 1)) != 0 || (phys & (PMM_PAGE_SIZE - 1)) != 0)
    {
        __atomic_add_fetch(&g_bad_free, 1, __ATOMIC_RELAXED);
        return;
    }

    page_t *p = page_try(pfn);

    /* резерв/дыра/двойное освобождение — игнорируем */
    if (!p || p->zone == PMM_ZONE_NONE || p->zone >= PMM_ZONE_COUNT ||
        (p->flags & (PG_FREE | PG_RESERVED | PG_TAIL)) ||
        p->order != (uint8_t)order)
    {
        __atomic_add_fetch(&g_bad_free, 1, __ATOMIC_RELAXED);
        return;
    }

    /* Атомарно снять одну ссылку. Последнюю (1 -> 0) забирает ровно один
       поток: иначе два параллельных free одной страницы оба прошли бы
       проверку и вставили её в buddy дважды. */
    uint16_t old = __atomic_load_n(&p->refcount, __ATOMIC_SEQ_CST);
    for (;;)
    {
        if (old == 0)
        {
            __atomic_add_fetch(&g_bad_free, 1, __ATOMIC_RELAXED);
            return;
        }
        if (old > 1)
        {
            if (__atomic_compare_exchange_n(&p->refcount, &old,
                                            (uint16_t)(old - 1), 0,
                                            __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
                return;                       /* CoW: сняли общую ссылку */
            continue;
        }
        /* old == 1: пытаемся атомарно забрать последнюю ссылку */
        if (__atomic_compare_exchange_n(&p->refcount, &old, 0, 0,
                                        __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            break;
    }

    /* зона страницы не меняется; pmm_get_page() с refcount==0 не оживит её */
    pmm_zone_t *z = &g_zones[p->zone];
    unsigned long fl = spin_lock_irqsave(&z->lock);

    p->flags &= (uint16_t)~(PG_BLOCK | PG_COMPOUND | PG_ZERO | PG_COW);
    p->refcount = 0;
    /* хвосты остаются PG_TAIL, пока не станут головой при дроблении */
    for (uint64_t i = 1; i < span; i++)
        page_at(pfn + i)->flags = PG_TAIL;
    __pmm_free_one(pfn, order);
    z->free_pages += span;
    __atomic_add_fetch(&g_free_count, 1, __ATOMIC_RELAXED);

    spin_unlock_irqrestore(&z->lock, fl);
}

void pmm_get_page(uint64_t phys)
{
    page_t *p = pmm_page(phys);

    if (!p || p->zone == PMM_ZONE_NONE)
        return;
    /* Свободная/чужая/резервная страница не должна «оживать» из refcount 0. */
    if (p->flags & (PG_FREE | PG_TAIL | PG_RESERVED))
        return;

    uint16_t old = __atomic_load_n(&p->refcount, __ATOMIC_SEQ_CST);
    while (old > 0 && old != 0xFFFFu)
    {
        if (__atomic_compare_exchange_n(&p->refcount, &old, (uint16_t)(old + 1),
                                        0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
            return;
    }
}

int pmm_put_page(uint64_t phys)
{
    page_t *p = pmm_page(phys);

    if (!p || p->zone == PMM_ZONE_NONE)
        return 0;

    uint16_t old = __atomic_load_n(&p->refcount, __ATOMIC_SEQ_CST);
    for (;;)
    {
        if (old == 0)
            return 0;
        if (old == 1)
            return 1;                         /* последняя: освободит pmm_free_pages */
        if (__atomic_compare_exchange_n(&p->refcount, &old,
                                        (uint16_t)(old - 1), 0,
                                        __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            return 0;
    }
}

uint32_t pmm_order_for(size_t npages)
{
    uint32_t o = 0;

    if (npages == 0)
        return 0;
    while (o < PMM_MAX_ORDER_IDX && ((size_t)1u << o) < npages)
        o++;
    return o;
}

size_t pmm_block_size(size_t npages)
{
    return (size_t)block_bytes(pmm_order_for(npages));
}

uint64_t pmm_alloc_contig(size_t npages, size_t align, uint64_t max_addr)
{
    if (!g_pmm_ready || npages == 0 || npages > ((size_t)1u << PMM_MAX_ORDER_IDX))
        return 0;

    if (align < (size_t)PMM_PAGE_SIZE || (align & (align - 1)) != 0)
        align = (size_t)PMM_PAGE_SIZE;

    uint32_t order = pmm_order_for(npages);
    uint64_t need = block_bytes(order);

    uint32_t mask = PMM_ZONE_MASK_ALL;
    if (max_addr && max_addr <= PMM_DMA32_LIMIT)
        mask = PMM_ZONE_MASK_DMA32;

    for (uint32_t z = 0; z < PMM_ZONE_COUNT; z++)
    {
        if (!(mask & PMM_ZONE_MASK(z)))
            continue;

        pmm_zone_t *zone = &g_zones[z];
        unsigned long fl = spin_lock_irqsave(&zone->lock);

        /* обход списков из-за align/max_addr; операция редкая */
        for (uint32_t o = order; o < PMM_MAX_ORDER; o++)
        {
            for (uint32_t pfn = zone->free_list[o]; pfn != PMM_PFN_NONE;
                 pfn = page_at(pfn)->free.next)
            {
                uint64_t pa = (uint64_t)pfn << PMM_PAGE_SHIFT;

                if ((pa & (uint64_t)(align - 1)) != 0)
                    continue;
                if (max_addr && (pa > max_addr || need > max_addr - pa))
                    continue;

                /* снять блок и раздробить */
                list_remove(zone, o, pfn);
                zone_split_take(zone, pfn, o, order);
                spin_unlock_irqrestore(&zone->lock, fl);

                __atomic_add_fetch(&g_alloc_count, 1, __ATOMIC_RELAXED);
                return pa;
            }
        }

        spin_unlock_irqrestore(&zone->lock, fl);
    }
    return 0;
}

size_t pmm_block_bytes(uint64_t phys)
{
    page_t *p = pmm_page(phys);

    if (!p || p->zone == PMM_ZONE_NONE ||
        (p->flags & (PG_FREE | PG_TAIL)) || p->order > PMM_MAX_ORDER_IDX)
        return 0;
    return (size_t)block_bytes(p->order);
}

void pmm_mark_block(uint64_t phys)
{
    page_t *p = pmm_page(phys);

    if (p && p->zone != PMM_ZONE_NONE)
        p->flags |= PG_BLOCK;
}

uint64_t pmm_zero_page(void)
{
    return g_zero_page;
}

void pmm_zero_block(uint64_t phys, uint32_t order)
{
    if (order > PMM_MAX_ORDER_IDX)
        return;

    uint64_t bytes = block_bytes(order);

    /* Direct map строится до pmm_init(), поэтому вся RAM доступна.
       Защитный пропуск оставлен только для гипотетического вызова до dmap
       (тогда identity покрывает лишь 0..4 GiB). */
    if (phys == 0 ||
        (g_dmap_off == 0 &&
         (bytes > PMM_DMA32_LIMIT || phys > PMM_DMA32_LIMIT - bytes)))
    {
        __atomic_add_fetch(&g_zero_skipped, 1, __ATOMIC_RELAXED);
        return;
    }

    memset(pmm_phys_to_virt(phys), 0, (size_t)bytes);
}

uint64_t pmm_alloc_pages_zeroed(uint32_t order, uint32_t zone_mask)
{
    uint64_t pa = pmm_alloc_pages(order, zone_mask);

    if (!pa)
        return 0;

    uint64_t skipped = g_zero_skipped;
    pmm_zero_block(pa, order);
    if (g_zero_skipped == skipped)             /* занулили по-настоящему */
    {
        page_t *p = pmm_page(pa);
        if (p)
            p->flags |= PG_ZERO;
    }
    return pa;
}

page_t *pmm_page(uint64_t phys)
{
    uint64_t pfn = phys >> PMM_PAGE_SHIFT;

    if (pfn >= g_page_count)
        return NULL;
    return page_try(pfn);
}


void pmm_get_stats(pmm_kernel_stats_t *st)
{
    if (!st)
        return;

    memset(st, 0, sizeof(*st));
    st->metadata_bytes = g_meta_bytes;
    st->metadata_phys = g_meta_phys; /* первый chunk */
    st->metadata_chunks = g_meta_chunk_count;
    st->max_phys_addr = g_max_phys;
    st->regions = g_region_count;
    st->alloc_calls = __atomic_load_n(&g_alloc_count, __ATOMIC_RELAXED);
    st->free_calls = __atomic_load_n(&g_free_count, __ATOMIC_RELAXED);
    st->bad_free = __atomic_load_n(&g_bad_free, __ATOMIC_RELAXED);
    st->zero_skipped = __atomic_load_n(&g_zero_skipped, __ATOMIC_RELAXED);

    for (uint32_t z = 0; z < PMM_ZONE_COUNT; z++)
    {
        pmm_zone_t *zone = &g_zones[z];
        unsigned long fl = spin_lock_irqsave(&zone->lock);

        st->zone[z].total_pages = zone->total_pages;
        st->zone[z].free_pages = zone->free_pages;

        for (uint32_t o = 0; o < PMM_MAX_ORDER; o++)
        {
            uint32_t n = 0;

            for (uint32_t pfn = zone->free_list[o]; pfn != PMM_PFN_NONE;
                 pfn = page_at(pfn)->free.next)
                n++;
            st->zone[z].free_blocks[o] = n;
        }

        spin_unlock_irqrestore(&zone->lock, fl);

        st->total_pages += st->zone[z].total_pages;
        st->free_pages += st->zone[z].free_pages;
    }

    st->used_pages = st->total_pages - st->free_pages;
    st->total_bytes = st->total_pages << PMM_PAGE_SHIFT;
    st->free_bytes = st->free_pages << PMM_PAGE_SHIFT;
}

/* публичная статистика для SYSCALL_PMM_STATS */
_Static_assert(PMM_STATS_ZONES == PMM_ZONE_COUNT,
               "pmm_stats_t.zone[] must match PMM_ZONE_COUNT");
_Static_assert(PMM_STATS_MAX_ORDER == PMM_MAX_ORDER,
               "pmm_stats_t.zone[].free_blocks[] must match PMM_MAX_ORDER");
_Static_assert(sizeof(pmm_stats_t) <= 256,
               "pmm_stats_t is user-visible ABI: keep it small (<= 256 bytes)");

void pmm_get_public_stats(pmm_stats_t *out)
{
    pmm_kernel_stats_t st;

    if (!out)
        return;

    pmm_get_stats(&st);
    memset(out, 0, sizeof(*out));

    out->total_pages = st.total_pages;
    out->free_pages = st.free_pages;
    out->used_pages = st.used_pages;
    out->metadata_bytes = st.metadata_bytes;
    out->max_phys_addr = st.max_phys_addr;
    out->alloc_calls = st.alloc_calls;
    out->free_calls = st.free_calls;
    out->regions = g_map_regions;
    out->usable_regions = g_map_usable;

    for (uint32_t z = 0; z < PMM_STATS_ZONES; z++)
    {
        out->zone[z].total_pages = st.zone[z].total_pages;
        out->zone[z].free_pages = st.zone[z].free_pages;
        for (uint32_t o = 0; o < PMM_STATS_MAX_ORDER; o++)
            out->zone[z].free_blocks[o] = st.zone[z].free_blocks[o];
    }
}
