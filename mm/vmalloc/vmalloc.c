/* mm/vmalloc/vmalloc.c — виртуально-непрерывные буферы ядра.
   Таблицы страниц окна и их освобождение реализует arch/x86_64/mm/kmap.c. */

#include "vmalloc.h"
#include "mm/layout.h"
#include "mm/pmm/pmm.h"
#include "mm/paging/paging.h"
#include "mm/malloc/malloc.h"
#include "mm/kmap.h"
#include "lib/sync/spinlock/spinlock.h"
#include <asm/tlb.h>
#include <string.h>

/* Учёт областей; фиксированный массив, не зависит от RAM. */
#define VMAP_MAX_AREAS 16384

typedef struct
{
    uint64_t va;      /* начало области (выровнено на страницу)            */
    uint64_t bytes;   /* виртуальный размер (кратен странице)              */
    uint32_t pages;   /* число страниц                                     */
    uint32_t flags;   /* VMAP_F_* (для самопроверки листьев)               */
    uint8_t  used;    /* 1 — слот занят                                    */
    uint8_t  owned;   /* 1 — кадры наши (vmalloc): vfree вернёт их в pmm    */
} vmap_area_t;

_Static_assert(sizeof(vmap_area_t) % 8 == 0, "vmap_area_t layout");

static vmap_area_t g_areas[VMAP_MAX_AREAS];
static uint64_t    g_vmap_next = VMALLOC_BASE; /* bump по VA окна */

/* Свободные диапазоны VA (отсортированы по va) для переиспользования. */
#define VMAP_MAX_HOLES (VMAP_MAX_AREAS * 2)

typedef struct
{
    uint64_t va;
    uint64_t bytes;
} vmap_hole_t;

static vmap_hole_t g_holes[VMAP_MAX_HOLES];
static uint32_t    g_hole_count;
static bool        g_ready;

static spinlock_t g_vmap_lock = SPINLOCK_INIT;


#define VMAP_FREE_CHUNK 32u   /* страниц на один tlb_flush_range */

/* Снять [va, va + pages*PAGE_SIZE) и вернуть кадры при owned. */
static void vmap_unmap_locked(uint64_t va, size_t pages, int owned)
{
    uint64_t pas[VMAP_FREE_CHUNK];
    size_t done = 0;

    while (done < pages)
    {
        size_t n = pages - done;
        if (n > VMAP_FREE_CHUNK)
            n = VMAP_FREE_CHUNK;

        for (size_t i = 0; i < n; i++)
            pas[i] = arch_kunmap_page(va + (uint64_t)(done + i) * PAGE_SIZE);

        tlb_flush_range(0, va + (uint64_t)done * PAGE_SIZE, n * PAGE_SIZE);

        if (owned)
        {
            for (size_t i = 0; i < n; i++)
                if (pas[i])
                    pmm_free_pages(pas[i], 0);
        }

        done += n;
    }
}

/* Освободить пустые таблицы PT/PD в [start,end) после снятия листьев и
   TLB-сброса (вызывать под g_vmap_lock). Соседние/чужие области в тех же
   таблицах сохраняются: таблица освобождается только если в ней нет ни одной
   present-записи. Таблицы верхнего уровня окна не снимаем: они предсозданы в
   vmalloc_init и скопированы в корни таблиц уже созданных user-задач. */
static void vmap_trim_tables_locked(uint64_t start, uint64_t end)
{
    if (end <= start || !is_vmalloc_addr(start))
        return;

    start = PAGE_ALIGN_DOWN(start);
    end = PAGE_ALIGN_UP(end);
    if (end <= start)
        return;
    if (end > VMALLOC_END)
        end = VMALLOC_END;
    if (end <= start)
        return;

    /* Таблицы возвращаются в pmm под g_vmap_lock, затем сбрасывается TLB. */
    if (arch_kmap_trim(start, end))
        tlb_flush_range(0, start, end - start);
}


/* Забрать первый подходящий диапазон из дыр; 1 — нашли. */
static int vmap_hole_take_locked(uint64_t bytes, uint64_t *out_va)
{
    for (uint32_t i = 0; i < g_hole_count; i++)
    {
        if (g_holes[i].bytes < bytes)
            continue;

        uint64_t va = g_holes[i].va;

        if (g_holes[i].bytes == bytes)
        {
            for (uint32_t j = i + 1; j < g_hole_count; j++)
                g_holes[j - 1] = g_holes[j];
            g_hole_count--;
        }
        else
        {
            g_holes[i].va += bytes;
            g_holes[i].bytes -= bytes;
        }

        *out_va = va;
        return 1;
    }
    return 0;
}

/* Положить диапазон в дыры, сливая соседние. */
static void vmap_hole_put_locked(uint64_t va, uint64_t bytes)
{
    if (bytes == 0 || g_hole_count >= VMAP_MAX_HOLES)
        return;

    uint32_t i = 0;
    while (i < g_hole_count && g_holes[i].va < va)
        i++;

    if (i > 0 && g_holes[i - 1].va + g_holes[i - 1].bytes == va)
    {
        g_holes[i - 1].bytes += bytes;

        if (i < g_hole_count && g_holes[i - 1].va + g_holes[i - 1].bytes ==
                                g_holes[i].va)
        {
            g_holes[i - 1].bytes += g_holes[i].bytes;
            for (uint32_t j = i + 1; j < g_hole_count; j++)
                g_holes[j - 1] = g_holes[j];
            g_hole_count--;
        }
        return;
    }

    if (i < g_hole_count && va + bytes == g_holes[i].va)
    {
        g_holes[i].va = va;
        g_holes[i].bytes += bytes;
        return;
    }

    for (uint32_t j = g_hole_count; j > i; j--)
        g_holes[j] = g_holes[j - 1];
    g_holes[i].va = va;
    g_holes[i].bytes = bytes;
    g_hole_count++;
}

/* Общая часть vmalloc()/vmap_pages(); phys[i] == 0 — guard. */
static void *vmap_alloc_locked(size_t npages, uint32_t flags,
                               const uint64_t *phys, int owned)
{
    uint64_t bytes;
    uint64_t va;
    int slot = -1;

    if (npages == 0 || npages > (size_t)(VMALLOC_SIZE / PAGE_SIZE) ||
        npages > (size_t)UINT32_MAX)
        return NULL;

    bytes = (uint64_t)npages * PAGE_SIZE;

    /* Сначала дыры (переиспользование таблиц), затем bump. */
    int from_hole = vmap_hole_take_locked(bytes, &va);
    if (!from_hole)
    {
        va = g_vmap_next;
        if (va < VMALLOC_BASE || bytes > VMALLOC_END - va)
            return NULL;
    }

    for (int i = 0; i < VMAP_MAX_AREAS; i++)
    {
        if (!g_areas[i].used)
        {
            slot = i;
            break;
        }
    }
    if (slot < 0)
    {
        if (from_hole)
            vmap_hole_put_locked(va, bytes);
        return NULL;
    }

    uint64_t leaf = arch_kmap_prot(!(flags & VMAP_F_RO),
                                   (flags & VMAP_F_X) != 0);
    size_t done = 0;

    /* VMAP_F_GUARD: первая страница остаётся без листа. */
    int guard_first = (flags & VMAP_F_GUARD) != 0;

    for (; done < npages; done++)
    {
        uint64_t pa;

        if (done == 0 && guard_first)
            continue;                   /* guard-страница снизу: листа нет */

        if (phys)
        {
            pa = phys[done] & PAGE_MASK;
            if (pa == 0)
                continue;               /* guard-страница: листа нет */
        }
        else
        {
            pa = pmm_alloc_pages_zeroed(0, PMM_ZONE_MASK_KERNEL_PHYS);
            if (!pa)
                break;
        }

        if (!arch_kmap_page(va + (uint64_t)done * PAGE_SIZE, pa, leaf))
        {
            if (!phys)
                pmm_free_pages(pa, 0);
            break;
        }
    }

    if (done != npages)
    {
        /* Откат: снять уже записанные листья (vmap_unmap_locked сбрасывает
           TLB до возврата кадров), затем вернуть в pmm опустевшие PT/PD,
           которые успел связать arch_kmap_page(), и диапазон VA —
           обратно в дыры. */
        vmap_unmap_locked(va, done, owned);

        /* Индекс done тоже проверяем: неудачный arch_kmap_page() мог создать
           пустые PD/PT до отказа выделения следующего уровня. */
        size_t touched = done + 1;
        if (touched > npages)
            touched = npages;
        vmap_trim_tables_locked(va, va + (uint64_t)touched * PAGE_SIZE);

        if (from_hole)
            vmap_hole_put_locked(va, bytes);
        return NULL;
    }

    /* PTE изменены — сброс TLB на всех ядрах. */
    tlb_flush_range(0, va, bytes);

    /* бамп двигаем только вперёд */
    if (va + bytes > g_vmap_next)
        g_vmap_next = va + bytes;

    vmap_area_t *a = &g_areas[slot];
    a->va = va;
    a->bytes = bytes;
    a->pages = (uint32_t)npages;
    a->flags = flags;
    a->used = 1;
    a->owned = owned ? 1 : 0;


    return (void *)(uintptr_t)va;
}


void vmalloc_init(void)
{
    if (g_ready)
        return;

    /* Заранее создать PDPT всех слотов окна для видимости в user-таблицах. */
    arch_kmap_prealloc(VMALLOC_BASE, VMALLOC_SIZE);

    g_ready = true;
}

bool vmalloc_ready(void)
{
    return g_ready;
}

void *vmalloc(size_t size)
{
    if (size == 0 || size > SIZE_MAX - (PAGE_SIZE - 1))
        return NULL;

    size_t npages = (size + (PAGE_SIZE - 1)) / PAGE_SIZE;
    unsigned long irq = spin_lock_irqsave(&g_vmap_lock);
    void *p = vmap_alloc_locked(npages, 0, NULL, 1);
    spin_unlock_irqrestore(&g_vmap_lock, irq);
    return p;
}

/* Область-стек с неотображённой guard-страницей снизу; возвращает адрес guard. */
void *vmalloc_guarded(size_t usable)
{
    if (usable == 0 || usable > SIZE_MAX - (PAGE_SIZE - 1))
        return NULL;

    size_t stack_pages = (usable + (PAGE_SIZE - 1)) / PAGE_SIZE;
    if (stack_pages == 0 || stack_pages + 1 > VMAP_GUARD_MAX_PAGES)
        return NULL;

    size_t npages = stack_pages + 1;          /* + guard снизу */
    unsigned long irq = spin_lock_irqsave(&g_vmap_lock);
    void *p = vmap_alloc_locked(npages, VMAP_F_GUARD, NULL, 1);
    spin_unlock_irqrestore(&g_vmap_lock, irq);
    return p;
}


uint32_t vmalloc_guard_count(void)
{
    uint32_t n = 0;

    unsigned long irq = spin_lock_irqsave(&g_vmap_lock);
    for (int i = 0; i < VMAP_MAX_AREAS; i++)
        if (g_areas[i].used && (g_areas[i].flags & VMAP_F_GUARD))
            n++;
    spin_unlock_irqrestore(&g_vmap_lock, irq);
    return n;
}

void *vmap_pages(const uint64_t *phys, size_t npages, uint64_t flags)
{
    if (!phys || npages == 0)
        return NULL;

    /* PA выровнен на страницу (0 — guard). */
    for (size_t i = 0; i < npages; i++)
        if (phys[i] & (PAGE_SIZE - 1))
            return NULL;

    unsigned long irq = spin_lock_irqsave(&g_vmap_lock);
    void *p = vmap_alloc_locked(npages, (uint32_t)flags, phys, 0);
    spin_unlock_irqrestore(&g_vmap_lock, irq);
    return p;
}

void vfree(void *ptr)
{
    uint64_t va = (uint64_t)(uintptr_t)ptr;

    if (!ptr || !is_vmalloc_addr(va))
        return;

    unsigned long irq = spin_lock_irqsave(&g_vmap_lock);

    for (int i = 0; i < VMAP_MAX_AREAS; i++)
    {
        vmap_area_t *a = &g_areas[i];

        if (!a->used || a->va != va)
            continue;

        size_t pages = a->pages;
        int owned = a->owned;
        uint64_t abytes = a->bytes;

        /* Снять листья и сбросить TLB до возврата VA в дыры. */
        vmap_unmap_locked(va, pages, owned);

        /* Вернуть в pmm опустевшие после снятия листьев PT/PD (PDPT не
           трогаем: см. vmap_trim_tables_locked). */
        vmap_trim_tables_locked(va, va + abytes);


        a->va = 0;
        a->bytes = 0;
        a->pages = 0;
        a->flags = 0;
        a->used = 0;
        a->owned = 0;

        vmap_hole_put_locked(va, abytes);
        break;
    }

    spin_unlock_irqrestore(&g_vmap_lock, irq);
}


/* Живая область, начинающаяся ровно с ptr (NULL — нет такой). */
static const vmap_area_t *vmap_find_locked(const void *ptr)
{
    uint64_t va = (uint64_t)(uintptr_t)ptr;

    for (int i = 0; i < VMAP_MAX_AREAS; i++)
        if (g_areas[i].used && g_areas[i].va == va)
            return &g_areas[i];
    return NULL;
}

bool vmalloc_owns(const void *ptr)
{
    if (!ptr || !is_vmalloc_addr((uint64_t)(uintptr_t)ptr))
        return false;

    unsigned long irq = spin_lock_irqsave(&g_vmap_lock);
    const vmap_area_t *a = vmap_find_locked(ptr);
    spin_unlock_irqrestore(&g_vmap_lock, irq);
    return a != NULL;
}

size_t vmalloc_usable_size(const void *ptr)
{
    if (!ptr || !is_vmalloc_addr((uint64_t)(uintptr_t)ptr))
        return 0;

    unsigned long irq = spin_lock_irqsave(&g_vmap_lock);
    const vmap_area_t *a = vmap_find_locked(ptr);
    size_t bytes = a ? (size_t)a->bytes : 0;
    spin_unlock_irqrestore(&g_vmap_lock, irq);
    return bytes;
}
