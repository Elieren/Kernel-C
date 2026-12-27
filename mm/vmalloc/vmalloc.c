/* mm/vmalloc/vmalloc.c — виртуально-непрерывные буферы ядра.
   PDPT-уровень окна (PML4[384..447]) создаётся в vmalloc_init и не
   освобождается (на него ссылаются копии PML4 в user-задачах); пустые
   PT/PD освобождаются при vfree() и откате неудачного vmap_alloc_locked(). */

#include "vmalloc.h"
#include "mm/layout.h"
#include "mm/pmm/pmm.h"
#include "mm/paging/paging.h"
#include "mm/malloc/malloc.h"
#include "lib/sync/spinlock/spinlock.h"
#include <asm/cpu.h>
#include <asm/tlb.h>
#include <string.h>

/* Биты атрибутов кэша в PTE (для самопроверки WB). */
#define VMAP_PTE_PWT (1ULL << 3)
#define VMAP_PTE_PCD (1ULL << 4)
#define VMAP_PTE_PAT (1ULL << 7)   /* бит 7 — PAT, не PS */

/* Слоты PML4 окна. */
#define VMAP_PML4_FIRST PML4_VMALLOC
#define VMAP_PML4_LAST  (PML4_VMALLOC + (uint32_t)(VMALLOC_SIZE >> 39)) /* 448 */

/* Учёт областей; фиксированный массив, не зависит от RAM. */
#define VMAP_MAX_AREAS 1024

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
static uint64_t    g_vmap_pml4_pa;             /* PML4 ЯДРА (слоты 384..447) */
static bool        g_ready;

static spinlock_t g_vmap_lock = SPINLOCK_INIT;


static inline uint64_t vmap_read_cr3(void)
{
    uint64_t v;
    __asm__ volatile("mov %%cr3, %0" : "=r"(v));
    return v;
}

/* NX ставится только при EFER.NXE = 1. */
static uint64_t vmap_nx_mask(void)
{
    return (cpu_has_nx() && cpu_efer_nxe_enabled()) ? PTE_NX : 0ULL;
}

/* Флаги листа по VMAP_F_*: по умолчанию P|W|NX, для VMAP_F_X — W^X. */
static uint64_t vmap_leaf_flags(uint64_t flags)
{
    uint64_t f = PTE_P | vmap_nx_mask();

    if (!(flags & VMAP_F_RO))
        f |= PTE_W;

    if (flags & VMAP_F_X)
    {
        f &= ~PTE_NX;
        f &= ~PTE_W;
    }
    return f;
}


/* Страница таблицы из pmm. */
static uint64_t vmap_alloc_table(void)
{
    uint64_t pa = pmm_alloc_pages_zeroed(0, PMM_ZONE_MASK_KERNEL_PHYS);

    if (!pa)
        return 0;
    return pa;
}

/* Вернуть пустую таблицу PT/PD в pmm (под g_vmap_lock). PDPT сюда не
   попадает: PML4-слоты окна предсозданы и не снимаются. */
static void vmap_free_table(uint64_t pa)
{
    if (!pa)
        return;
    pmm_free_pages(pa, 0);
}

/* PML4 ядра; физ. адрес кэшируется. */
static uint64_t vmap_pml4_pa(void)
{
    if (!g_vmap_pml4_pa)
    {
        g_vmap_pml4_pa = paging_kernel_cr3();
        if (!g_vmap_pml4_pa)
            g_vmap_pml4_pa = vmap_read_cr3() & PTE_ADDR;
    }
    return g_vmap_pml4_pa;
}

/* PTE для VA в окне; create — создать недостающие таблицы. */
static uint64_t *vmap_pte(uint64_t va, int create)
{
    if (!is_vmalloc_addr(va))
        return NULL;

    uint64_t *pml4 = (uint64_t *)phys_to_virt(vmap_pml4_pa());
    uint32_t i4 = PML4_IDX(va);

    if (i4 < VMAP_PML4_FIRST || i4 >= VMAP_PML4_LAST)
        return NULL;

    uint32_t idx[3] = { i4, PDPT_IDX(va), PD_IDX(va) };
    uint64_t *tbl = pml4;

    for (int lvl = 0; lvl < 3; lvl++)
    {
        uint64_t *e = &tbl[idx[lvl]];

        if (!(*e & PTE_P))
        {
            if (!create)
                return NULL;
            uint64_t pa = vmap_alloc_table();
            if (!pa)
                return NULL;
            /* U/S = 0 на всех уровнях: окно только для ядра */
            *e = pa | PTE_P | PTE_W;
        }
        if (*e & PTE_PS)
            return NULL;   /* крупная страница на пути */

        tbl = (uint64_t *)phys_to_virt(*e & PTE_ADDR);
    }
    return &tbl[PT_IDX(va)];
}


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
        {
            uint64_t *pte = vmap_pte(va + (uint64_t)(done + i) * PAGE_SIZE, 0);

            pas[i] = 0;
            if (pte && (*pte & PTE_P))
            {
                pas[i] = *pte & PTE_ADDR;
                *pte = 0;
            }
        }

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

/* Освободить пустые PT/PD в [start,end) после снятия листьев и TLB-сброса
   (вызывать под g_vmap_lock). Соседние/чужие области в тех же таблицах
   сохраняются: таблица освобождается только если в ней нет ни одной
   present-записи. PDPT (PML4-слоты окна) не снимаем: они предсозданы в
   vmalloc_init и скопированы в PML4 уже созданных user-задач. */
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

    uint64_t *pml4 = (uint64_t *)phys_to_virt(vmap_pml4_pa());
    int changed = 0;

    for (uint64_t va4 = start; va4 < end;)
    {
        uint32_t i4 = (uint32_t)PML4_IDX(va4);
        /* Маска/сложение, а не i4 << 39: окно vmalloc лежит в верхней
           (канонической) половине, старшие биты адреса нужно сохранять. */
        uint64_t next4 = (va4 & ~((1ULL << 39) - 1)) + (1ULL << 39);
        if (next4 > end)
            next4 = end;

        if (i4 < VMAP_PML4_FIRST || i4 >= VMAP_PML4_LAST)
        {
            va4 = next4;
            continue;
        }

        uint64_t e4 = __atomic_load_n(&pml4[i4], __ATOMIC_ACQUIRE);
        if ((e4 & PTE_P) && !(e4 & PTE_PS))
        {
            uint64_t *pdpt = (uint64_t *)phys_to_virt(e4 & PTE_ADDR);

            for (uint64_t va3 = va4; va3 < next4;)
            {
                uint32_t i3 = (uint32_t)PDPT_IDX(va3);
                uint64_t next3 = (va3 & ~((1ULL << 30) - 1)) + (1ULL << 30);
                if (next3 > next4)
                    next3 = next4;

                uint64_t e3 = __atomic_load_n(&pdpt[i3], __ATOMIC_ACQUIRE);
                if ((e3 & PTE_P) && !(e3 & PTE_PS))
                {
                    uint64_t *pd = (uint64_t *)phys_to_virt(e3 & PTE_ADDR);

                    for (uint64_t va2 = va3; va2 < next3;)
                    {
                        uint32_t i2 = (uint32_t)PD_IDX(va2);
                        uint64_t next2 =
                            (va2 & ~((1ULL << 21) - 1)) + (1ULL << 21);
                        if (next2 > next3)
                            next2 = next3;

                        uint64_t e2 = __atomic_load_n(&pd[i2], __ATOMIC_ACQUIRE);
                        if ((e2 & PTE_P) && !(e2 & PTE_PS))
                        {
                            uint64_t *pt =
                                (uint64_t *)phys_to_virt(e2 & PTE_ADDR);
                            int empty = 1;

                            for (int k = 0; k < 512; k++)
                            {
                                if (__atomic_load_n(&pt[k], __ATOMIC_RELAXED) &
                                    PTE_P)
                                {
                                    empty = 0;
                                    break;
                                }
                            }
                            if (empty)
                            {
                                uint64_t pa = e2 & PTE_ADDR;
                                __atomic_store_n(&pd[i2], 0, __ATOMIC_RELEASE);
                                vmap_free_table(pa);
                                changed = 1;
                            }
                        }
                        va2 = next2;
                    }

                    /* PD мог опустеть после освобождения PT */
                    int empty_pd = 1;
                    for (int k = 0; k < 512; k++)
                    {
                        if (__atomic_load_n(&pd[k], __ATOMIC_RELAXED) & PTE_P)
                        {
                            empty_pd = 0;
                            break;
                        }
                    }
                    if (empty_pd)
                    {
                        uint64_t pa = e3 & PTE_ADDR;
                        __atomic_store_n(&pdpt[i3], 0, __ATOMIC_RELEASE);
                        vmap_free_table(pa);
                        changed = 1;
                    }
                }
                va3 = next3;
            }
        }
        va4 = next4;
    }

    /* Изменили нелистовые записи и вернули таблицы в pmm — сбросить TLB и
       paging-structure caches на всех ядрах до переиспользования страниц. */
    if (changed)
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

    uint64_t leaf = vmap_leaf_flags(flags);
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
            pa = phys[done] & PTE_ADDR;
            if (pa == 0)
                continue;               /* guard-страница: листа нет */
        }
        else
        {
            pa = pmm_alloc_pages_zeroed(0, PMM_ZONE_MASK_KERNEL_PHYS);
            if (!pa)
                break;
        }

        uint64_t *pte = vmap_pte(va + (uint64_t)done * PAGE_SIZE, 1);
        if (!pte)
        {
            if (!phys)
                pmm_free_pages(pa, 0);
            break;
        }
        *pte = pa | leaf;
    }

    if (done != npages)
    {
        /* Откат: снять уже записанные листья (vmap_unmap_locked сбрасывает
           TLB до возврата кадров), затем вернуть в pmm опустевшие PT/PD,
           которые успел связать vmap_pte(..., create=1), и диапазон VA —
           обратно в дыры. */
        vmap_unmap_locked(va, done, owned);

        /* Индекс done тоже проверяем: неудачный vmap_pte() мог создать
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

    g_vmap_pml4_pa = vmap_pml4_pa();

    /* Заранее создать PDPT всех слотов окна для видимости в user-таблицах. */
    uint64_t *pml4 = (uint64_t *)phys_to_virt(g_vmap_pml4_pa);
    uint32_t slots = 0;

    for (uint32_t i = VMAP_PML4_FIRST; i < VMAP_PML4_LAST; i++)
    {
        if (!(pml4[i] & PTE_P))
        {
            uint64_t pa = vmap_alloc_table();
            if (!pa)
                break;
            pml4[i] = pa | PTE_P | PTE_W;   /* U/S = 0: окно только ядру */
        }
        if (pml4[i] & PTE_PS)
            break;
        slots++;
    }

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
