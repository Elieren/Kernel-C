#include "mm/mm_struct.h"
#include "mm/vma.h"
#include "mm/fault.h"
#include "mm/paging/paging.h"
#include "mm/malloc/malloc.h"
#include "mm/pmm/pmm.h"
#include "lib/string/string.h"
#include "lib/sync/spinlock/spinlock.h"
#include <asm/smp.h>
#include <asm/tlb.h>


/* Один лок на mm-слой; берётся до локов pmm/кучи/TLB. */
static spinlock_t g_mm_lock = SPINLOCK_INIT;

void mm_lock(void)
{
    spin_lock(&g_mm_lock);
}

void mm_unlock(void)
{
    spin_unlock(&g_mm_lock);
}

mm_t *mm_create(void)
{
    mm_t *mm = (mm_t *)malloc(sizeof(mm_t));
    if (!mm)
        return NULL;

    memset(mm, 0, sizeof(*mm));

    /* Верхняя половина корня — ссылки на таблицы ядра. */
    mm->pt_root = paging_new_root();
    if (!mm->pt_root)
    {
        free(mm);
        return NULL;
    }
    mm->pt_root_pa = virt_to_phys(mm->pt_root);

    mm->vma_limit = MM_VMA_LIMIT_DEFAULT;
    mm->vma_cap = mm->vma_limit;
    mm->vma = (struct vma *)malloc((size_t)mm->vma_cap * sizeof(vma_t));
    if (!mm->vma)
    {
        paging_destroy_user_task(mm->pt_root);
        free(mm);
        return NULL;
    }
    mm->nr_vma = 0;

    mm->rss_pages = 0;
    mm->vsz_bytes = 0;
    mm->brk_start = 0;
    mm->brk_end = 0;
    mm->mmap_base = MMAP_BASE_DEFAULT;      /* USER_TOP - 1 ГиБ, вниз */
    mm->stack_limit = MM_STACK_LIMIT_DEFAULT;
    mm->mmap_min_addr = MM_MMAP_MIN_ADDR;
    mm->process_limit = MM_PROCESS_LIMIT_DEFAULT;

    mm->refcount = 1;
    mm->cpumask = 0;
    return mm;
}

mm_t *mm_ref(mm_t *mm)
{
    if (!mm)
        return NULL;
    __atomic_add_fetch(&mm->refcount, 1, __ATOMIC_RELAXED);
    return mm;
}

void mm_destroy(mm_t *mm)
{
    if (!mm)
        return;

    /* Сначала снять страницы по VMA: PTE ещё нужны. */
    for (uint32_t i = 0; i < mm->nr_vma; i++)
        mm_unmap_range(mm, mm->vma[i].start, mm->vma[i].end);

    /* Таблицы задачи и корень — обратно в pmm; верхняя половина — ядра. */
    if (mm->pt_root)
    {
        paging_destroy_user_task(mm->pt_root);
        mm->pt_root = NULL;
        mm->pt_root_pa = 0;
    }

    if (mm->vma)
    {
        free(mm->vma);
        mm->vma = NULL;
    }
    mm->nr_vma = 0;

    free(mm);
}

void mm_unref(mm_t *mm)
{
    if (!mm)
        return;

    int32_t left = __atomic_sub_fetch(&mm->refcount, 1, __ATOMIC_SEQ_CST);
    if (left <= 0)
        mm_destroy(mm);
}

/* Клон адресного пространства для fork: страницы общие, запись — CoW. */
mm_t *mm_dup(mm_t *parent)
{
    if (!parent || !parent->pt_root || !parent->vma)
        return NULL;

    mm_t *child = mm_create();
    if (!child)
        return NULL;

    child->nr_vma = parent->nr_vma;
    for (uint32_t i = 0; i < parent->nr_vma; i++)
        child->vma[i] = parent->vma[i];

    child->brk_start = parent->brk_start;
    child->brk_end = parent->brk_end;
    child->mmap_base = parent->mmap_base;
    child->stack_limit = parent->stack_limit;
    child->mmap_min_addr = parent->mmap_min_addr;
    child->vma_limit = parent->vma_limit;
    child->process_limit = parent->process_limit;
    child->vsz_bytes = parent->vsz_bytes;
    child->rss_pages = 0;

    uint64_t mapped = 0;

    for (uint32_t i = 0; i < child->nr_vma; i++)
    {
        uint64_t start = child->vma[i].start;
        uint64_t end = child->vma[i].end;
        uint32_t vprot = child->vma[i].prot;

        uint32_t cperm = (vprot & VMA_X) ? USER_PERM_X : 0u;
        if (vprot & VMA_W)
            cperm |= USER_PERM_COW;
        if (vprot & VMA_PROT_NONE)
            cperm |= USER_PERM_NONE;

        for (uint64_t va = start; va < end; va += PAGE_SIZE)
        {
            uint64_t pa = 0;

            if (!paging_get_user_page(parent->pt_root, va, &pa, NULL))
                continue;                 /* demand: выдаст #PF */

            pmm_get_page(pa);             /* до снятия W в parent */

            if (!paging_set_user_page(child->pt_root, va, pa, cperm))
            {
                /* откат ссылки */
                if (pmm_put_page(pa))
                    pmm_free_pages(pa, 0);
                goto fail;
            }

            if (vprot & VMA_W)
            {
                /* W=0|CoW */
                if (!paging_set_user_page_cow(parent->pt_root, va))
                    goto fail;            /* child уже держит: mm_unref вернёт */
                tlb_flush_mm(parent, va, PAGE_SIZE);

/* PG_COW — информационный флаг. */
                page_t *pg = pmm_page(pa);
                if (pg)
                    pg->flags |= PG_COW;
            }

            mapped++;
            child->rss_pages++;
        }
    }

    (void)mapped;


    return child;

fail:
    mm_unref(child);
    return NULL;
}

void mm_switch(mm_t *mm)
{
/* NULL -> CR3 ядра. */
    paging_switch(mm ? mm->pt_root : NULL);
}

/* Бит CPU в cpumask; CPU >= 64 не учитываются. */
void mm_activate(mm_t *mm)
{
    if (!mm)
        return;

    uint32_t cpu = smp_cpu_index();
    if (cpu < 64)
        __atomic_fetch_or(&mm->cpumask, 1ULL << cpu, __ATOMIC_SEQ_CST);
}

void mm_deactivate(mm_t *mm)
{
    if (!mm)
        return;

    uint32_t cpu = smp_cpu_index();
    if (cpu < 64)
        __atomic_fetch_and(&mm->cpumask, ~(1ULL << cpu), __ATOMIC_SEQ_CST);
}

bool mm_is_active_other(const mm_t *mm)
{
    if (!mm)
        return false;

    uint32_t cpu = smp_cpu_index();
    uint64_t mask = __atomic_load_n(&mm->cpumask, __ATOMIC_SEQ_CST);

    if (cpu >= 64)
        return mask != 0;          /* CPU >= 64 считаем активным везде */
    return (mask & ~(1ULL << cpu)) != 0;
}


int mm_map_page(mm_t *mm, uint64_t va, uint64_t pa, uint32_t prot)
{
    if (!mm || !mm->pt_root)
        return -1;

    va = PAGE_ALIGN_DOWN(va);
    pa = PAGE_ALIGN_DOWN(pa);

    /* Учитывать RSS только для новой страницы. */
    int had = paging_get_user_page(mm->pt_root, va, NULL, NULL);

    if (!paging_set_user_page(mm->pt_root, va, pa, prot))
        return -1;

    /* paging_set_user_page TLB не сбрасывает. */
    tlb_flush_mm(mm, va, PAGE_SIZE);

    if (!had)
    {
        mm->rss_pages++;
    }
    return 0;
}

/* Копия между user VA одного mm; страницы должны быть замаплены. */
int mm_copy_va(mm_t *mm, uint64_t dst, uint64_t src, size_t n)
{
    if (!mm || !mm->pt_root)
        return -1;

    while (n)
    {
        size_t doff = (size_t)(dst & (PAGE_SIZE - 1));
        size_t soff = (size_t)(src & (PAGE_SIZE - 1));
        size_t chunk = PAGE_SIZE - doff;
        if (chunk > PAGE_SIZE - soff)
            chunk = PAGE_SIZE - soff;
        if (chunk > n)
            chunk = n;

        uint8_t *d = (uint8_t *)mm_kva(mm, dst);
        uint8_t *s = (uint8_t *)mm_kva(mm, src);
        if (!d || !s)
            return -1;
        memcpy(d, s, chunk);

        dst += chunk;
        src += chunk;
        n -= chunk;
    }
    return 0;
}

int mm_unmap_page(mm_t *mm, uint64_t va)
{
    if (!mm || !mm->pt_root)
        return -1;

    va = PAGE_ALIGN_DOWN(va);

    uint64_t pa = 0;
    if (!paging_get_user_page(mm->pt_root, va, &pa, NULL))
        return -1;

    if (!paging_unmap_user_page(mm->pt_root, va))
        return -1;

    if (mm->rss_pages)
    {
        mm->rss_pages--;
    }

    /* Последняя ссылка возвращает страницу в pmm. */
    if (pa)
    {
        if (pmm_put_page(pa))
            pmm_free_pages(pa, 0);
        else
        {
            page_t *p = pmm_page(pa);
            if (p)
                p->flags &= (uint16_t)~PG_COW;
        }
    }

    return 0;
}

void mm_unmap_range(mm_t *mm, uint64_t start, uint64_t end)
{
    if (!mm || !mm->pt_root)
        return;

    start = PAGE_ALIGN_DOWN(start);
    end = PAGE_ALIGN_UP(end);
    if (end <= start)
        return;

    for (uint64_t va = start; va < end; va += PAGE_SIZE)
        mm_unmap_page(mm, va);

    /* Пустые PT/PD/PDPT — в pmm, иначе пользователь копит таблицы
       mmap/munmap'ом вне process_limit. */
    paging_trim_user_range(mm->pt_root, start, end);
}

/* user VA -> адрес ядра (PA из PTE + direct map). */
void *mm_kva(const mm_t *mm, uint64_t va)
{
    uint64_t pa = 0;

    if (!mm || !mm->pt_root)
        return NULL;
    if (!paging_get_user_page(mm->pt_root, va, &pa, NULL))
        return NULL;
    return (void *)((uint8_t *)phys_to_virt(pa) + (va & (PAGE_SIZE - 1)));
}
