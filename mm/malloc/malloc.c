#include "malloc.h"
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <asm/cpu.h>
#include "lib/sync/spinlock/spinlock.h"
#include "kernel/syscall/syscall.h"
#include "kernel/panic/panic.h"
#include "mm/pmm/pmm.h"
#include "mm/vmalloc/vmalloc.h"

/* Конфигурация */
/* 16: payload должен быть выровнен под SSE (movaps, fxsave/fxrstor) */
#define ALIGN 16
#define MAGIC 0xB16B00B5U

/* Заголовок блока (payload идёт сразу после заголовка) */
typedef struct block_header
{
    uint32_t magic;
    size_t size; /* payload size в байтах */
    int free;    /* 1 если свободен, 0 если занят */
    struct block_header *prev;
    struct block_header *next;
    uint64_t _pad; /* sizeof(block_header_t) == 48, кратно ALIGN */
} block_header_t;

_Static_assert(sizeof(block_header_t) % ALIGN == 0, "payload must stay ALIGN-aligned");

#define MIN_SPLIT_SIZE (sizeof(block_header_t) + ALIGN)

#define HEAP_CHUNK_MIN_ORDER 8u  /* 1 МиБ */
#define HEAP_CHUNK_MAX_ORDER 11u /* 8 МиБ */
#define HEAP_CHUNK_MIN_BYTES (1ULL << (HEAP_CHUNK_MIN_ORDER + 12))
#define HEAP_CHUNK_MAX_BYTES (1ULL << (HEAP_CHUNK_MAX_ORDER + 12))

#define HEAP_ZONE_MASK PMM_ZONE_MASK_KERNEL_PHYS

#define HEAP_MAX_CHUNKS 256

#define KMALLOC_VMALLOC_THRESHOLD (128u * 1024u)

/* Заголовок блока malloc_pages() в его первой странице */
#define PMAGIC      0x50414745U /* 'PAGE': живой блок */
#define PMAGIC_BUSY 0x5041474FU /* 'PAGO': блок забран realloc'ом (идёт копирование) */

typedef struct
{
    uint32_t magic;  /* PMAGIC | PMAGIC_BUSY | 0 (освобождён/не занят) */
    uint32_t npages; /* число страниц payload */
    uint32_t order;  /* порядок buddy-блока */
    uint32_t pad;
    uint64_t base;   /* физ. адрес головы блока */
} mm_page_block_t;

_Static_assert(sizeof(mm_page_block_t) <= HEAP_PAGE_SIZE, "header fits in a page");

typedef struct
{
    char *base;  /* начало чанка */
    size_t size; /* размер чанка в байтах */
} heap_chunk_t;

/* Куча общая для всех ядер: cli защищает только свой CPU, поэтому операции
 * сериализуются спинлоком (с отключением прерываний). */
static spinlock_t g_heap_lock = SPINLOCK_INIT;

/* Page-block'и malloc_pages(): заголовок в отдельной supervisor-странице; состояние под g_page_block_lock.
 * Порядок локов: g_page_block_lock -> pmm zone lock; g_heap_lock и g_page_block_lock не вместе. */
static spinlock_t g_page_block_lock = SPINLOCK_INIT;


static block_header_t *heap_head = NULL;
static heap_chunk_t heap_chunks[HEAP_MAX_CHUNKS];
static int heap_chunk_count = 0;

/* Внешние функции (реализованы в других файлах вашего ядра) */
extern void *memcpy(void *dst, const void *src, size_t n);

static inline size_t align_up(size_t n)
{
    return (n + (ALIGN - 1)) & ~(ALIGN - 1);
}
static inline void *header_to_payload(block_header_t *h)
{
    return (void *)((char *)h + sizeof(block_header_t));
}
static inline block_header_t *payload_to_header(void *p)
{
    return (block_header_t *)((char *)p - sizeof(block_header_t));
}

static const heap_chunk_t *heap_chunk_of(const void *p)
{
    uintptr_t a = (uintptr_t)p;

    for (int i = 0; i < heap_chunk_count; i++)
    {
        uintptr_t b = (uintptr_t)heap_chunks[i].base;
        if (a >= b && a < b + heap_chunks[i].size)
            return &heap_chunks[i];
    }
    return NULL;
}

/* Диапазон [p, p+n) целиком в чанках кучи; n == 0 — только p */
static bool heap_range_in_chunks(const void *p, size_t n)
{
    uintptr_t a = (uintptr_t)p;
    uintptr_t end = a + (n ? n : 1);

    if (end < a || end == 0)
        return false;

    while (a < end)
    {
        const heap_chunk_t *c = heap_chunk_of((const void *)a);
        if (!c)
            return false;
        uintptr_t ce = (uintptr_t)c->base + c->size;
        if (ce >= end)
            return true;
        a = ce;
    }
    return true;
}


/* Результат проверки указателя page-block'а (под g_page_block_lock). */
typedef enum
{
    PB_NONE = 0, /* не page-block */
    PB_VALID,    /* живой блок, владение можно забрать */
    PB_BUSY,     /* блок в процессе realloc: чужой free/realloc запрещены */
} page_block_state_t;

/* Проверяет ptr как payload malloc_pages(); заголовок читается под g_page_block_lock. */
static page_block_state_t page_block_lookup_locked(void *ptr, mm_page_block_t **out_h,
                                                   uint64_t *out_base)
{
    if (((uintptr_t)ptr & (HEAP_PAGE_SIZE - 1)) != 0)
        return PB_NONE;

    uint64_t pa = pmm_virt_to_phys(ptr);
    if (pa < HEAP_PAGE_SIZE)
        return PB_NONE;

    uint64_t base = pa - HEAP_PAGE_SIZE;
    page_t *pg = pmm_page(base);
    if (!pg || !(__atomic_load_n(&pg->flags, __ATOMIC_ACQUIRE) & PG_BLOCK))
        return PB_NONE;

    mm_page_block_t *h = (mm_page_block_t *)pmm_phys_to_virt(base);
    uint32_t magic = __atomic_load_n(&h->magic, __ATOMIC_ACQUIRE);

    if (magic == PMAGIC_BUSY)
    {
        if (h->base != base)
            return PB_NONE;
        if (out_h)
            *out_h = h;
        if (out_base)
            *out_base = base;
        return PB_BUSY;
    }

    if (magic != PMAGIC || h->base != base)
        return PB_NONE;

    /* защита от повреждённого заголовка до pmm_free_pages()/умножений */
    uint32_t order = h->order;
    if (order > PMM_MAX_ORDER_IDX || h->npages == 0 ||
        (uint64_t)h->npages + 1 > (1ULL << order))
        return PB_NONE;

    if (out_h)
        *out_h = h;
    if (out_base)
        *out_base = base;
    return PB_VALID;
}


static void heap_list_insert(block_header_t *h)
{
    block_header_t *prev = NULL, *cur = heap_head;

    while (cur && (char *)cur < (char *)h)
    {
        prev = cur;
        cur = cur->next;
    }

    h->prev = prev;
    h->next = cur;
    if (prev)
        prev->next = h;
    else
        heap_head = h;
    if (cur)
        cur->prev = h;
}


/* Регистрирует чанк и вставляет его блок в список */
static bool heap_register_chunk(char *base, size_t size)
{
    if (heap_chunk_count >= HEAP_MAX_CHUNKS)
        return false;
    if (!base || size < sizeof(block_header_t) + ALIGN)
        return false;

    if (((uintptr_t)base & (ALIGN - 1)) != 0)
        return false;
    size &= ~(size_t)(ALIGN - 1);

    int idx = heap_chunk_count;
    heap_chunks[idx].base = base;
    heap_chunks[idx].size = size;
    heap_chunk_count++;

    block_header_t *h = (block_header_t *)base;
    h->magic = MAGIC;
    h->size = size - sizeof(block_header_t);
    h->free = 1;
    h->prev = h->next = NULL;
    heap_list_insert(h);

    (void)idx;
    return true;
}

void malloc_init(void *heap_start, size_t heap_size)
{
    if (!heap_start || heap_size < sizeof(block_header_t) + ALIGN)
        return;

    /* начало вверх, размер вниз до ALIGN: первый payload и все последующие
       остаются выровненными */
    uintptr_t aligned = ((uintptr_t)heap_start + (ALIGN - 1)) & ~(uintptr_t)(ALIGN - 1);
    size_t skip = aligned - (uintptr_t)heap_start;
    if (heap_size <= skip + sizeof(block_header_t))
        return;
    heap_size = (heap_size - skip) & ~(size_t)(ALIGN - 1);
    heap_start = (void *)aligned;

    heap_chunk_count = 0;
    heap_head = NULL;

    if (!heap_register_chunk((char *)heap_start, heap_size))
        return;
}


/* Добавляет чанк под блок не меньше need (под g_heap_lock) */
static bool heap_add_chunk(size_t need)
{
    size_t total = need + sizeof(block_header_t);

    if (total > HEAP_CHUNK_MAX_BYTES) /* больше максимального чанка */
        return false;

    /* минимальный порядок, вмещающий блок (не меньше 1 МиБ) */
    uint32_t order = 0;
    while (order < HEAP_CHUNK_MAX_ORDER &&
           (1ULL << (order + PMM_PAGE_SHIFT)) < (uint64_t)total)
        order++;
    if (order < HEAP_CHUNK_MIN_ORDER)
        order = HEAP_CHUNK_MIN_ORDER;
    if ((1ULL << (order + PMM_PAGE_SHIFT)) < (uint64_t)total)
        return false;

    for (uint32_t o = order; o <= HEAP_CHUNK_MAX_ORDER; o++)
    {
        uint64_t pa = pmm_alloc_pages(o, HEAP_ZONE_MASK);
        if (!pa)
            continue;

        size_t bytes = (size_t)(1ULL << (o + PMM_PAGE_SHIFT));
        if (!heap_register_chunk((char *)pmm_phys_to_virt(pa), bytes))
        {
            pmm_free_pages(pa, o); /* реестр переполнен */
            return false;
        }
        return true;
    }
    return false;
}

/* find first-fit */
static block_header_t *find_fit(size_t size)
{
    block_header_t *cur = heap_head;
    while (cur)
    {
        if (cur->free && cur->size >= size)
            return cur;
        cur = cur->next;
    }
    return NULL;
}

/* split блока */
static void split_block(block_header_t *h, size_t req_size)
{
    if (!h)
        return;
    if (h->size < req_size + MIN_SPLIT_SIZE)
        return;

    char *new_hdr_addr = (char *)header_to_payload(h) + req_size;
    block_header_t *newh = (block_header_t *)new_hdr_addr;
    newh->magic = MAGIC;
    newh->free = 1;
    newh->size = h->size - req_size - sizeof(block_header_t);
    newh->prev = h;
    newh->next = h->next;
    if (newh->next)
        newh->next->prev = newh;
    h->next = newh;
    h->size = req_size;
}

/* coalesce */
static void coalesce(block_header_t *h)
{
    if (!h)
        return;

    while (h->next && h->next->free &&
           (char *)h + sizeof(block_header_t) + h->size == (char *)h->next)
    {
        block_header_t *n = h->next;
        h->size += sizeof(block_header_t) + n->size;
        h->next = n->next;
        if (n->next)
            n->next->prev = h;
        n->magic = 0; /* отравить magic */
        n->prev = n->next = NULL;
    }

    if (h->prev && h->prev->free &&
        (char *)h->prev + sizeof(block_header_t) + h->prev->size == (char *)h)
    {
        block_header_t *p = h->prev;
        p->size += sizeof(block_header_t) + h->size;
        p->next = h->next;
        if (h->next)
            h->next->prev = p;
        h->magic = 0;
        h->prev = h->next = NULL;
    }
}

void *malloc(size_t size)
{
    if (size == 0)
        return NULL;

    if (size > (size_t)HEAP_CHUNK_MAX_BYTES - sizeof(block_header_t) && vmalloc_ready())
        return vmalloc(size);

    unsigned long flags = spin_lock_irqsave(&g_heap_lock);

    size = align_up(size);

    block_header_t *fit = find_fit(size);
    int attempts = 0;

    while (!fit)
    {
        if (++attempts > 3)
        {
            spin_unlock_irqrestore(&g_heap_lock, flags);
            return NULL;
        }

        if (!heap_add_chunk(size))
        {
            spin_unlock_irqrestore(&g_heap_lock, flags);
            return NULL;
        }
        fit = find_fit(size);
    }

    split_block(fit, size);
    fit->free = 0;
    spin_unlock_irqrestore(&g_heap_lock, flags);

    return header_to_payload(fit);
}


void *malloc_pages(size_t npages)
{
    if (npages == 0 || npages > (SIZE_MAX / HEAP_PAGE_SIZE) - 1)
        return NULL;

    size_t total_pages = npages + 1;
    if (total_pages > ((size_t)1u << PMM_MAX_ORDER_IDX)) /* больше максимального блока pmm */
        return NULL;

    uint32_t order = pmm_order_for(total_pages);
    uint64_t pa = pmm_alloc_pages(order, PMM_ZONE_MASK_KERNEL_PHYS);
    if (!pa)
        return NULL;

    void *ptr = pmm_phys_to_virt(pa + HEAP_PAGE_SIZE);
    memset(ptr, 0, npages * HEAP_PAGE_SIZE);

    /* Публикуем блок только под g_page_block_lock: заголовок полностью
       заполнен, PG_BLOCK выставляется последним, до этого lookup его не видит. */
    mm_page_block_t *h = (mm_page_block_t *)pmm_phys_to_virt(pa);
    unsigned long flags = spin_lock_irqsave(&g_page_block_lock);
    h->npages = (uint32_t)npages;
    h->order = order;
    h->pad = 0;
    h->base = pa;
    __atomic_store_n(&h->magic, PMAGIC, __ATOMIC_RELEASE);
    pmm_mark_block(pa);
    spin_unlock_irqrestore(&g_page_block_lock, flags);
    return ptr;
}

void free(void *ptr)
{
    if (!ptr)
        return;

    if (is_vmalloc_addr((uint64_t)(uintptr_t)ptr))
    {
        vfree(ptr);
        return;
    }

    {
        mm_page_block_t *h = NULL;
        uint64_t base = 0;
        unsigned long pb_flags = spin_lock_irqsave(&g_page_block_lock);
        page_block_state_t st = page_block_lookup_locked(ptr, &h, &base);

        if (st == PB_BUSY)
        {

            spin_unlock_irqrestore(&g_page_block_lock, pb_flags);
            return;
        }

        if (st == PB_VALID)
        {
            uint32_t order = h->order;

            /* Атомарно забираем владение: только один free снимет PMAGIC.
               pmm_free_pages() вызывается под page-lock (page -> zone),
               пока PG_BLOCK ещё виден снаружи только нам. */
            if (__atomic_exchange_n(&h->magic, 0, __ATOMIC_ACQ_REL) == PMAGIC)
            {
                h->npages = 0;
                h->order = 0;
                h->pad = 0;
                h->base = 0;
                pmm_free_pages(base, order);
            }
            spin_unlock_irqrestore(&g_page_block_lock, pb_flags);
            return;
        }
        spin_unlock_irqrestore(&g_page_block_lock, pb_flags);
    }

    unsigned long flags = spin_lock_irqsave(&g_heap_lock);

    block_header_t *h = payload_to_header(ptr);

    if (h->magic != MAGIC)
    {
        spin_unlock_irqrestore(&g_heap_lock, flags);
        panic("HEAP_CORRUPTION_INVALID_MAGIC", false, true);
    }

    if (h->free)
    {
        spin_unlock_irqrestore(&g_heap_lock, flags);
        panic("DOUBLE_FREE_DETECTED", false, true);
    }

    h->free = 1;

    /* объединяем соседние свободные блоки */
    coalesce(h);
    spin_unlock_irqrestore(&g_heap_lock, flags);
}

/* realloc */
void *realloc(void *ptr, size_t new_size)
{
    if (!ptr)
        return malloc(new_size);
    if (new_size == 0)
    {
        free(ptr);
        return NULL;
    }

    if (is_vmalloc_addr((uint64_t)(uintptr_t)ptr))
    {
        size_t old_size = vmalloc_usable_size(ptr);
        void *newp = malloc(new_size);
        if (!newp)
            return NULL;
        memcpy(newp, ptr, old_size < new_size ? old_size : new_size);
        vfree(ptr);
        return newp;
    }

    /* блок malloc_pages(): заголовка кучи перед ним нет */
    {
        mm_page_block_t *pb = NULL;
        uint64_t base = 0;
        unsigned long pb_flags = spin_lock_irqsave(&g_page_block_lock);
        page_block_state_t st = page_block_lookup_locked(ptr, &pb, &base);

        if (st == PB_BUSY)
        {
            spin_unlock_irqrestore(&g_page_block_lock, pb_flags);
            return NULL;
        }

        if (st == PB_VALID)
        {
            size_t old_size = (size_t)pb->npages * HEAP_PAGE_SIZE;
            if (new_size <= old_size)
            {
                spin_unlock_irqrestore(&g_page_block_lock, pb_flags);
                return ptr;
            }

            uint32_t order = pb->order;

            /* Забираем блок на время роста: конкурентные free()/realloc()
               увидят PB_BUSY и не тронут память, пока идёт копирование. */
            if (__atomic_exchange_n(&pb->magic, PMAGIC_BUSY, __ATOMIC_ACQ_REL) != PMAGIC)
            {
                spin_unlock_irqrestore(&g_page_block_lock, pb_flags);
                return NULL;
            }
            spin_unlock_irqrestore(&g_page_block_lock, pb_flags);

            void *newp = malloc(new_size);
            if (!newp)
            {
                pb_flags = spin_lock_irqsave(&g_page_block_lock);
                if (pb->base == base &&
                    __atomic_load_n(&pb->magic, __ATOMIC_ACQUIRE) == PMAGIC_BUSY)
                    __atomic_store_n(&pb->magic, PMAGIC, __ATOMIC_RELEASE);
                spin_unlock_irqrestore(&g_page_block_lock, pb_flags);
                return NULL;
            }

            memcpy(newp, ptr, old_size);

            pb_flags = spin_lock_irqsave(&g_page_block_lock);
            if (pb->base == base &&
                __atomic_exchange_n(&pb->magic, 0, __ATOMIC_ACQ_REL) == PMAGIC_BUSY)
            {
                pb->npages = 0;
                pb->order = 0;
                pb->pad = 0;
                pb->base = 0;
                pmm_free_pages(base, order);
            }
            spin_unlock_irqrestore(&g_page_block_lock, pb_flags);
            return newp;
        }
        spin_unlock_irqrestore(&g_page_block_lock, pb_flags);
    }

    unsigned long flags = spin_lock_irqsave(&g_heap_lock);

    block_header_t *h = payload_to_header(ptr);
    if (h->magic != MAGIC || h->free)
    {
        spin_unlock_irqrestore(&g_heap_lock, flags);
        return NULL;
    }

    if (new_size > SIZE_MAX - (ALIGN - 1))
    { /* защита от переполнения align_up() */
        spin_unlock_irqrestore(&g_heap_lock, flags);
        return NULL;
    }
    new_size = align_up(new_size);
    if (new_size <= h->size)
    {
        split_block(h, new_size);
        spin_unlock_irqrestore(&g_heap_lock, flags);
        return ptr;
    }

    if (h->next && h->next->free)
    {
        size_t sum = h->size;
        block_header_t *cur = h->next;

        while (cur && cur->free && sum < new_size &&
               (char *)h + sizeof(block_header_t) + sum == (char *)cur)
        {
            sum += sizeof(block_header_t) + cur->size;
            cur = cur->next;
        }

        if (sum >= new_size)
        {
            while (h->next && h->next->free && h->size < new_size &&
                   (char *)h + sizeof(block_header_t) + h->size == (char *)h->next)
            {
                block_header_t *t = h->next;
                h->size += sizeof(block_header_t) + t->size;
                h->next = t->next;
                if (t->next)
                    t->next->prev = h;
                t->magic = 0;
                t->prev = t->next = NULL;
            }
            split_block(h, new_size);
            h->free = 0;
            spin_unlock_irqrestore(&g_heap_lock, flags);
            return ptr;
        }
    }

    /* размер старого блока читаем до unlock: malloc()/free() берут тот же лок */
    size_t old_size = h->size;
    spin_unlock_irqrestore(&g_heap_lock, flags);
    void *newp = malloc(new_size);
    if (!newp)
        return NULL;
    size_t copy = (old_size < new_size) ? old_size : new_size;
    memcpy(newp, ptr, copy);
    free(ptr);
    return newp;
}

/* ---- stats for kernel malloc ---- */

/* Обойти список блоков и собрать статистику.
   heap_head и block_header_t — доступны в этом файле */
void get_kmalloc_stats(kmalloc_stats_t *st)
{
    if (!st)
        return;
    st->total_managed = 0;
    st->used_payload = 0;
    st->free_payload = 0;
    st->largest_free = 0;
    st->num_blocks = st->num_used = st->num_free = 0;

    /* обход списка без лока гонится с coalesce()/split() на другом ядре */
    unsigned long flags = spin_lock_irqsave(&g_heap_lock);
    block_header_t *cur = heap_head;
    while (cur)
    {
        st->num_blocks++;
        st->total_managed += sizeof(block_header_t) + cur->size;
        if (cur->free)
        {
            st->num_free++;
            st->free_payload += cur->size;
            if (cur->size > st->largest_free)
                st->largest_free = cur->size;
        }
        else
        {
            st->num_used++;
            st->used_payload += cur->size;
        }
        cur = cur->next;
    }
    spin_unlock_irqrestore(&g_heap_lock, flags);
}


size_t malloc_usable_size(void *ptr)
{
    if (!ptr)
        return 0;

    if (is_vmalloc_addr((uint64_t)(uintptr_t)ptr))
        return vmalloc_usable_size(ptr);

    {
        mm_page_block_t *h = NULL;
        unsigned long pb_flags = spin_lock_irqsave(&g_page_block_lock);
        page_block_state_t st = page_block_lookup_locked(ptr, &h, NULL);
        size_t r = (st == PB_VALID) ? (size_t)h->npages * HEAP_PAGE_SIZE : 0;
        spin_unlock_irqrestore(&g_page_block_lock, pb_flags);
        if (st != PB_NONE)
            return r;                     /* PB_BUSY -> 0 */
    }

    block_header_t *h = payload_to_header(ptr);
    unsigned long flags = spin_lock_irqsave(&g_heap_lock);
    size_t r = 0;
    if (h->magic == MAGIC && !h->free)
        r = h->size;
    spin_unlock_irqrestore(&g_heap_lock, flags);
    return r;
}

static size_t malloc_checked_size_locked(void *ptr)
{
    char *p = (char *)ptr;

    if (!p || !heap_head || ((uintptr_t)p & (ALIGN - 1)))
        return 0;

    if (!heap_range_in_chunks(p, 0))
        return 0;
    if (!heap_range_in_chunks(p - sizeof(block_header_t), sizeof(block_header_t)))
        return 0;

    block_header_t *h = payload_to_header(ptr);
    if (h->magic != MAGIC || h->free)
        return 0;
    if (!heap_range_in_chunks(p, h->size))
        return 0;

    if (h->next)
    {
        char *n = (char *)h->next;
        if (((uintptr_t)n & (ALIGN - 1)) ||
            !heap_range_in_chunks(n, sizeof(block_header_t)) || h->next->prev != h)
            return 0;
    }
    if (h->prev)
    {
        char *q = (char *)h->prev;
        if (((uintptr_t)q & (ALIGN - 1)) ||
            !heap_range_in_chunks(q, sizeof(block_header_t)) || h->prev->next != h)
            return 0;
    }
    return h->size;
}

size_t malloc_checked_size(void *ptr)
{
    if (!ptr)
        return 0;

    if (is_vmalloc_addr((uint64_t)(uintptr_t)ptr))
        return vmalloc_usable_size(ptr);

    {
        mm_page_block_t *h = NULL;
        unsigned long pb_flags = spin_lock_irqsave(&g_page_block_lock);
        page_block_state_t st = page_block_lookup_locked(ptr, &h, NULL);
        size_t r = (st == PB_VALID) ? (size_t)h->npages * HEAP_PAGE_SIZE : 0;
        spin_unlock_irqrestore(&g_page_block_lock, pb_flags);
        if (st != PB_NONE)
            return r;                     /* PB_BUSY -> 0 */
    }

    unsigned long flags = spin_lock_irqsave(&g_heap_lock);
    size_t r = malloc_checked_size_locked(ptr);
    spin_unlock_irqrestore(&g_heap_lock, flags);
    return r;
}

void malloc_panic_reset_lock(void)
{
    atomic_store(&g_heap_lock.flag, false);
    atomic_store(&g_page_block_lock.flag, false);
}
