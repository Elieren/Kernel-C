/* mm/fault.c — обработка #PF: demand paging, рост стека, CoW. */
#include "mm/fault.h"
#include "mm/vma.h"
#include "mm/paging/paging.h"
#include "mm/pmm/pmm.h"
#include "lib/string/string.h"    /* memcpy: CoW-копия страницы */
#include <asm/tlb.h>           /* tlb_flush_mm (shootdown по mm->cpumask) */
#include <asm/exception.h>     /* EXIT_SIGSEGV/EXIT_SIGBUS                    */


/* Выдача одной страницы (общий путь #PF и mm_prefault). */

/* Выделить нулевую страницу, поставить лист по prot, учесть RSS. */
static int fault_give_page(mm_t *mm, uint64_t va, uint32_t prot, uint64_t *out_pa)
{
    va = PAGE_ALIGN_DOWN(va);

    uint64_t pa = pmm_alloc_pages_zeroed(0, PMM_ZONE_MASK_KERNEL_PHYS);
    if (!pa)
        return 0;

    /* paging_set_user_page() сам делает tlb_flush_range(). */
    if (!paging_set_user_page(mm->pt_root, va, pa, prot))
    {
        pmm_free_pages(pa, 0);
        return 0;
    }

    tlb_flush_mm(mm, va, PAGE_SIZE);

    mm->rss_pages++;
    if (out_pa)
        *out_pa = pa;
    return 1;
}


/* addr ниже VMA_GROWSDOWN: расширить стек на одну страницу в пределах stack_limit. */
static vma_t *fault_grow_stack(mm_t *mm, uint64_t addr, int *limit_hit)
{
    (void)limit_hit;

    vma_t *v = vma_find_next(mm, addr);
    if (!v || !(v->flags & VMA_GROWSDOWN))
        return NULL;

    uint64_t page = PAGE_ALIGN_DOWN(addr);

    if (page + PAGE_SIZE < v->start)
        return NULL;

    if (addr < USER_TOP - mm->stack_limit)
        return NULL;

    uint32_t idx = (uint32_t)(v - mm->vma);

    if (page < v->start)
    {
        mm->vma[idx].start = page;
        vma_account(mm);                 /* vsz вырос на (старый start - page) */
    }

    (void)vma_try_merge(mm, idx);

    return vma_find(mm, page);           /* после merge индекс мог сдвинуться */
}


/* 1 — доступ разрешён: FAULT_F_EXEC требует X, FAULT_F_WRITE — W, чтение — всегда. */
static int fault_perm_ok(uint32_t prot, uint64_t flags)
{
    if (prot & VMA_PROT_NONE)
        return 0;                     /* PROT_NONE: доступа нет вообще */
    if (flags & FAULT_F_EXEC)
        return (prot & VMA_X) != 0;
    if (flags & FAULT_F_WRITE)
        return (prot & VMA_W) != 0;
    return 1;
}


/* mm_lock(): два CPU могут одновременно обрабатывать #PF одного mm. */
int mm_handle_fault(mm_t *mm, uint64_t addr, uint64_t flags)
{
    if (!mm || !mm->pt_root)
        return FAULT_SEGV;

    if (addr >= USER_TOP)
    {
        return FAULT_SEGV;
    }

    /* Ниже mmap_min_addr: страница 0 не мапится никогда. */
    if (addr < mm->mmap_min_addr)
    {
        return FAULT_SEGV;
    }

    mm_lock();

    vma_t *v = vma_find(mm, addr);

    if (!v)
    {
        v = fault_grow_stack(mm, addr, NULL);
        if (!v)
        {
            mm_unlock();
            return FAULT_SEGV;
        }
    }

    /* Страницы нет: demand paging для анонимной VMA. */
    if (!(flags & FAULT_F_PRESENT))
    {
        if (!fault_perm_ok(v->prot, flags))
        {
            mm_unlock();
            return FAULT_SEGV;
        }

        if (!(v->flags & VMA_ANON))
        {
            mm_unlock();
            return FAULT_SEGV;
        }

        uint32_t prot = v->prot;

        if (!fault_give_page(mm, addr, prot, NULL))
        {
            mm_unlock();
            return FAULT_BUS;
        }
        mm_unlock();
        return FAULT_RESOLVED;
    }

    if (!fault_perm_ok(v->prot, flags))
    {
        mm_unlock();
        return FAULT_SEGV;
    }

    /* Права даёт VMA; mm_cow_fault() решит — копия или W обратно. */
    int cow = mm_cow_fault(mm, addr, flags);

    if (cow == FAULT_RESOLVED)
    {
        mm_unlock();
        return FAULT_RESOLVED;
    }
    if (cow == FAULT_BUS)
    {
        mm_unlock();
        return FAULT_BUS;
    }
    mm_unlock();
    return FAULT_SEGV;
}


int mm_prefault(mm_t *mm, uint64_t va, size_t len)
{
    return mm_fault_in(mm, va, len, 0);
}

int mm_fault_in(mm_t *mm, uint64_t va, size_t len, int write)
{
    if (!mm || !mm->pt_root)
        return FAULT_SEGV;
    if (len == 0)
        return FAULT_RESOLVED;

    if (va >= USER_TOP || len > USER_TOP - va)
        return FAULT_SEGV;

    uint64_t end = va + len;
    int rc = FAULT_RESOLVED;

    mm_lock();

    for (uint64_t page = PAGE_ALIGN_DOWN(va); page < end; page += PAGE_SIZE)
    {
        uint64_t pa = 0;
        uint32_t leaf = 0;

        if (paging_get_user_page(mm->pt_root, page, &pa, &leaf))
        {
            if (!write || !(leaf & USER_PERM_COW))
                continue;

            /* CoW разрываем только если VMA сама разрешает запись */
            vma_t *cv = vma_find(mm, page);
            if (!cv || !(cv->prot & VMA_W))
            {
                rc = FAULT_SEGV;
                break;
            }
            int cow = mm_cow_fault(mm, page, FAULT_F_PRESENT | FAULT_F_WRITE);
            if (cow != FAULT_RESOLVED)
            {
                rc = cow;
                break;
            }
            continue;
        }

        if (page < mm->mmap_min_addr)
        {
            rc = FAULT_SEGV;
            break;
        }

        vma_t *v = vma_find(mm, page);
        if (!v)
        {
            v = fault_grow_stack(mm, page, NULL);
            if (!v)
            {
                rc = FAULT_SEGV;
                break;
            }
        }

        if (!(v->flags & VMA_ANON))
        {
            rc = FAULT_SEGV;
            break;
        }
        if (v->prot & VMA_PROT_NONE)
        {
            rc = FAULT_SEGV;
            break;
        }

        if (!fault_give_page(mm, page, v->prot, NULL))
        {
            rc = FAULT_BUS;
            break;
        }
    }

    mm_unlock();
    return rc;
}

/* CoW-отказ: страница общая (refcount > 1) — скопировать, иначе вернуть W. */
int mm_cow_fault(mm_t *mm, uint64_t addr, uint64_t flags)
{
    (void)flags;

    if (!mm || !mm->pt_root)
        return FAULT_SEGV;

    uint64_t va = PAGE_ALIGN_DOWN(addr);
    uint64_t pa = 0;
    uint32_t prot = 0;

    if (!paging_get_user_page(mm->pt_root, va, &pa, &prot))
        return FAULT_SEGV;

    if (!(prot & USER_PERM_COW) || (prot & USER_PERM_NONE))
        return FAULT_SEGV;

    page_t *p = pmm_page(pa);
    uint32_t new_prot = (prot & ~USER_PERM_COW) | USER_PERM_W;

    if (p && p->refcount > 1)
    {
        uint64_t newpa = pmm_alloc_pages_zeroed(0, PMM_ZONE_MASK_KERNEL_PHYS);
        if (!newpa)
            return FAULT_BUS;                   /* OOM → SIGBUS (-7) */

        memcpy(phys_to_virt(newpa), phys_to_virt(pa), PAGE_SIZE);

        /* paging_set_user_page() пишет лист целиком, CoW-бит стирается. */
        if (!paging_set_user_page(mm->pt_root, va, newpa, new_prot))
        {
            pmm_free_pages(newpa, 0);
            return FAULT_SEGV;
        }

        if (pmm_put_page(pa))
            pmm_free_pages(pa, 0);

        /* rss не меняется: один кадр в этом mm заменён другим */
    }
    else
    {
        if (!paging_protect_user_page(mm->pt_root, va, new_prot))
            return FAULT_SEGV;
        if (p)
            p->flags &= (uint16_t)~PG_COW;
    }

    tlb_flush_mm(mm, va, PAGE_SIZE);   /* по mm->cpumask */
    return FAULT_RESOLVED;
}
