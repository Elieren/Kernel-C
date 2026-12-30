/* mm/mmap.c — memory-syscall'ы: brk, mmap(anon), munmap, mprotect,
   mm_get_info, старые malloc/free/realloc поверх VMA.
   Страницы не мапятся: VMA + demand paging; W|X запрещено. */
#include "mm/mmap.h"
#include "mm/vma.h"
#include "mm/fault.h" /* mm_prefault (realloc), FAULT_RESOLVED */
#include "mm/paging/paging.h"
#include "mm/pmm/pmm.h"
#include "lib/string/string.h"
#include "lib/sync/spinlock/spinlock.h"
#include <asm/tlb.h> /* tlb_flush_mm (shootdown) */

/* PROT_* -> prot VMA; PROT_NONE (нет R/W/X) -> VMA_PROT_NONE. */
static uint32_t prot_to_vma(uint64_t prot)
{
    uint32_t p = 0;

    if (prot & PROT_WRITE)
        p |= VMA_W;
    if (prot & PROT_EXEC)
        p |= VMA_X;
    if (!(prot & (PROT_READ | PROT_WRITE | PROT_EXEC)))
        p |= VMA_PROT_NONE;
    return p;
}

/* Выровнять len вверх до страницы; 0 — если len == 0 или переполнение. */
static uint64_t len_to_pages(uint64_t len)
{
    if (len == 0 || len > (uint64_t)-1 - (PAGE_SIZE - 1))
        return 0;
    return PAGE_ALIGN_UP(len);
}

/* Проверяет, пересекается ли [start, end) с какой-либо VMA.
   Возвращает 1, если диапазон занят, и 0, если свободен.
   Требуется end > start и выравнивание границ по странице. */
static int vma_range_busy(const mm_t *mm, uint64_t start, uint64_t end)
{
    if (vma_find(mm, start) || vma_find(mm, end - 1))
        return 1;

    vma_t *v = vma_find_next(mm, start);
    return v && v->start < end;
}

/* SYSCALL_BRK */

/* Хватит ли слотов VMA на разрезы по addr и end (до мутаций). */
static int vma_split_room(mm_t *mm, uint64_t addr, uint64_t end)
{
    uint32_t need = 0;
    vma_t *v = vma_find(mm, addr);

    if (v && v->start != addr)
        need++;
    if (end)
    {
        v = vma_find(mm, end);
        if (v && v->start != end)
            need++;
    }

    if (mm->nr_vma + need <= mm->vma_limit && mm->nr_vma + need <= mm->vma_cap)
        return 1;
    return 0;
}

long sys_brk(mm_t *mm, uint64_t addr)
{
    if (!mm || !mm->pt_root)
        return -1;

    /* addr == 0 — «спросить текущий brk» (как brk(0) в POSIX) */
    if (addr == 0)
        return (long)mm->brk_end;

    uint64_t old = mm->brk_end;
    uint64_t new_end = PAGE_ALIGN_UP(addr);

    if (new_end <= mm->brk_start)
    {
        /* Ниже brk_start — отказ (нельзя отдать .bss образа). */
        if (new_end < mm->brk_start)
        {
            return -1;
        }
    }

    if (new_end == old)
        return (long)old; /* ничего не изменилось */

    /* Не выше mmap_base - MM_BRK_GUARD и целиком в user-половине. */
    if (new_end >= USER_TOP || new_end > mm->mmap_base ||
        mm->mmap_base - new_end < MM_BRK_GUARD)
    {
        return -1;
    }

    mm_lock();

    if (new_end > old)
    {
        if (new_end - mm->brk_start > mm->process_limit ||
            mm->vsz_bytes + (new_end - old) > mm->process_limit)
        {
            mm_unlock();
            return -1;
        }

        /* не перепрыгнуть VMA mmap'ов/стека: [old,new_end) обязано быть
           свободно */
        if (vma_range_busy(mm, old, new_end))
        {
            mm_unlock();
            return -1;
        }

        /* Растим VMA, кончающуюся на старом brk; если её prot не RW — новая VMA. */
        vma_t *last = old > mm->brk_start ? vma_find(mm, old - 1) : NULL;

        if (last && last->end == old && last->flags == VMA_ANON &&
            last->prot == VMA_W)
        {
            uint32_t idx = (uint32_t)(last - mm->vma);

            mm->vma[idx].end = new_end;
            vma_account(mm);
            (void)vma_try_merge(mm, idx);
        }
        else if (vma_insert(mm, old, new_end, VMA_W, VMA_ANON) != VMA_OK)
        {
            mm_unlock();
            return -1;
        }

        mm->brk_end = new_end;
        mm_unlock();
        return (long)new_end;
    }

    if (new_end < old)
    {
        if (new_end < mm->brk_start)
            new_end = mm->brk_start;

        /* Границы new_end И old — границы VMA: иначе VMA, слитая с соседним
           mmap-отображением за old (brk-рост/mprotect умеют сливать ANON RW),
           удалилась бы целиком вместе с чужими PTE (ghost-страницы). */
        if (!vma_split_room(mm, new_end, old))
        {
            mm_unlock();
            return -1;
        }
        (void)vma_split(mm, new_end);
        (void)vma_split(mm, old);
        mm_unmap_range(mm, new_end, old);
        tlb_flush_mm(mm, new_end, old - new_end); /* shootdown */

        /* кусков может быть несколько (mprotect внутри кучи) */
        for (uint64_t p = new_end; p < old;)
        {
            vma_t *nv = vma_find(mm, p);
            if (!nv)
                nv = vma_find_next(mm, p);
            if (!nv || nv->start < new_end || nv->start >= old ||
                nv->end > old ||
                !(nv->flags & VMA_ANON) || (nv->flags & VMA_GROWSDOWN))
                break;
            p = nv->start;
            vma_remove(mm, (uint32_t)(nv - mm->vma));
        }
    }

    mm->brk_end = new_end;
    mm_unlock();
    return (long)new_end;
}

/* SYSCALL_MMAP */

/* Свободное место сверху вниз от mmap_base; 0 — нашли, -1 — нет. */
static int mmap_find_free(mm_t *mm, uint64_t len, uint64_t *out)
{
    uint64_t lo_limit = mm->brk_end + MM_BRK_GUARD;
    uint64_t base = PAGE_ALIGN_DOWN(mm->mmap_base);

    if (lo_limit < mm->mmap_min_addr)
        lo_limit = mm->mmap_min_addr;
    if (base <= len || base - len < lo_limit)
        return -1;

    uint64_t va = base - len;

    for (;;)
    {
        if (va < lo_limit)
            return -1;

        /* первая VMA, пересекающая [va, va+len) */
        vma_t *v = vma_find(mm, va);
        if (!v)
            v = vma_find_next(mm, va);

        if (!v || v->start >= va + len)
            break; /* свободно */

        if (v->start < len + lo_limit)
            return -1; /* ниже уже некуда */

        uint64_t vstart = PAGE_ALIGN_DOWN(v->start);
        if (vstart < len)
            return -1; /* защита от underflow vstart - len */
        va = vstart - len;
    }

    *out = va;
    return 0;
}

long sys_mmap(mm_t *mm, uint64_t addr_hint, uint64_t len, uint64_t prot)
{
    if (!mm || !mm->pt_root)
        return -1;

    uint64_t bytes = len_to_pages(len);
    if (bytes == 0 || bytes > MMAP_MAX_LEN)
        goto refuse;

    uint32_t vprot = prot_to_vma(prot);
    if (vma_check_prot(vprot) != 0) /* W|X — отказ */
        goto refuse;

    uint64_t va;

    mm_lock();

    if (addr_hint != 0)
    {
        va = PAGE_ALIGN_DOWN(addr_hint);
        if (va < mm->mmap_min_addr || va >= USER_TOP || bytes > USER_TOP - va ||
            vma_range_busy(mm, va, va + bytes) ||
            va < mm->brk_end + MM_BRK_GUARD)
        {
            mm_unlock();
            goto refuse;
        }
    }
    else if (mmap_find_free(mm, bytes, &va) != 0)
    {
        mm_unlock();
        goto refuse;
    }

    if (mm->vsz_bytes + bytes > mm->process_limit)
    {
        mm_unlock();
        goto refuse;
    }

    if (vma_insert(mm, va, va + bytes, vprot, VMA_ANON) != VMA_OK)
    {
        mm_unlock();
        goto refuse;
    }

    /* Следующий mmap(0,..) пойдёт от нового mmap_base. Отображение по hint
       базу не двигает: иначе низкий hint запирает и mmap, и brk. */
    if (addr_hint == 0 && va + bytes <= mm->mmap_base)
        mm->mmap_base = va;

    mm_unlock();
    return (long)va;

refuse:
    return -1;
}

/* SYSCALL_MUNMAP */

long sys_munmap(mm_t *mm, uint64_t addr, uint64_t len)
{
    if (!mm || !mm->pt_root)
        return -1;

    if (addr & (PAGE_SIZE - 1))
        goto refuse;

    uint64_t bytes = len_to_pages(len);
    if (bytes == 0 || addr >= USER_TOP || bytes > USER_TOP - addr)
        goto refuse;

    uint64_t end = addr + bytes;

    mm_lock();

    /* [addr,end) обязан быть полностью покрыт VMA; дырка — отказ. */
    for (uint64_t p = addr; p < end;)
    {
        vma_t *v = vma_find(mm, p);
        if (!v)
        {
            mm_unlock();
            goto refuse;
        }
        if (v->end <= p)
        {
            mm_unlock();
            goto refuse;
        }
        p = v->end < end ? v->end : end;
    }

    /* границы диапазона — границы VMA */
    if (!vma_split_room(mm, addr, end))
    {
        mm_unlock();
        goto refuse;
    }
    (void)vma_split(mm, addr);
    (void)vma_split(mm, end);

    /* снять страницы и удалить VMA по одной */
    for (uint64_t p = addr; p < end;)
    {
        vma_t *v = vma_find(mm, p);
        if (!v)
            break;

        uint64_t stop = v->end < end ? v->end : end;

        mm_unmap_range(mm, v->start, stop);
        vma_t *cur = vma_find(mm, v->start);
        if (cur)
            vma_remove(mm, (uint32_t)(cur - mm->vma));

        p = stop;
    }

    /* один TLB-сброс на весь диапазон */
    tlb_flush_mm(mm, addr, bytes);

    /* Освобождённый диапазон выше mmap_base возвращаем в оборот. */
    if (addr + bytes > mm->mmap_base && addr + bytes <= MMAP_BASE_DEFAULT)
        mm->mmap_base = addr + bytes;

    /* Хвост разрезанного malloc-блока после дырки становится отдельным блоком. */
    {
        vma_t *t = vma_find(mm, end);
        if (t && t->start == end)
            t->flags &= ~(uint32_t)VMA_MALLOC_CONT;
    }

    /* слияние соседей после удаления */
    {
        vma_t *v = vma_find_next(mm, addr);
        if (v)
        {
            uint32_t idx = (uint32_t)(v - mm->vma);
            if (idx > 0)
                (void)vma_try_merge(mm, idx - 1);
        }
    }

    mm_unlock();
    return 0;

refuse:
    return -1;
}

/* SYSCALL_MPROTECT */

long sys_mprotect(mm_t *mm, uint64_t addr, uint64_t len, uint64_t prot)
{
    if (!mm || !mm->pt_root)
        return -1;

    if (addr & (PAGE_SIZE - 1))
        goto refuse;

    uint64_t bytes = len_to_pages(len);
    if (bytes == 0 || addr >= USER_TOP || bytes > USER_TOP - addr)
        goto refuse;

    uint32_t vprot = prot_to_vma(prot);
    if (vma_check_prot(vprot) != 0) /* W|X — отказ */
        goto refuse;

    uint64_t end = addr + bytes;

    mm_lock();

    /* тот же разбор, что в munmap: дырка -> отказ, ничего не меняем */
    for (uint64_t p = addr; p < end;)
    {
        vma_t *v = vma_find(mm, p);
        if (!v || v->end <= p)
        {
            mm_unlock();
            goto refuse;
        }
        p = v->end < end ? v->end : end;
    }

    if (!vma_split_room(mm, addr, end))
    {
        mm_unlock();
        goto refuse;
    }
    (void)vma_split(mm, addr);
    (void)vma_split(mm, end);

    for (uint64_t p = addr; p < end;)
    {
        vma_t *v = vma_find(mm, p);
        if (!v)
            break;

        uint32_t idx = (uint32_t)(v - mm->vma);
        uint64_t stop = v->end < end ? v->end : end;

        /* Present-страницы получают новые права; отсутствующие — по #PF. */
        for (uint64_t page = v->start; page < stop; page += PAGE_SIZE)
        {
            uint64_t pa = 0;

            if (!paging_get_user_page(mm->pt_root, page, &pa, NULL))
                continue;

            /* Общая страница после fork (CoW): W=0|COW, копию сделает первая запись. */
            uint32_t perm = vprot;
            page_t *pg = pmm_page(pa);
            if ((vprot & VMA_W) && pg && pg->refcount > 1)
                perm = (vprot & ~(uint32_t)VMA_W) | USER_PERM_COW;

            (void)paging_protect_user_page(mm->pt_root, page, perm);
        }

        mm->vma[idx].prot = vprot;
        p = stop;
    }

    vma_account(mm);
    tlb_flush_mm(mm, addr, bytes); /* shootdown */

    /* после смены прав соседи могли стать одинаковыми — сливаем */
    for (uint32_t i = 0; i < mm->nr_vma;)
    {
        vma_t *v = &mm->vma[i];
        if (v->end > addr && v->start < end)
        {
            int m = vma_try_merge(mm, i);
            if (m <= 0)
                i++;
            continue;
        }
        i++;
    }

    mm_unlock();
    return 0;

refuse:
    return -1;
}

/* SYSCALL_MM_INFO */

int mm_get_info(mm_t *mm, mm_info_t *out)
{
    if (!mm || !out)
        return -1;

    mm_lock();

    out->vsz = mm->vsz_bytes;
    out->rss = mm->rss_pages;
    out->brk_start = mm->brk_start;
    out->brk_end = mm->brk_end;
    out->mmap_base = mm->mmap_base;
    out->stack_limit = mm->stack_limit;
    out->vma_count = mm->nr_vma;
    out->vma_limit = mm->vma_limit;

    mm_unlock();
    return 0;
}

/* ABI-биты vma_info_t.prot/flags должны совпадать с VMA_*. */
_Static_assert(VMA_W == 0x1u, "ABI: vma_info_t.prot bit 0 = VMA_W");
_Static_assert(VMA_X == 0x2u, "ABI: vma_info_t.prot bit 1 = VMA_X");
_Static_assert(VMA_SHARED == 0x4u, "ABI: vma_info_t.flags bit 2");
_Static_assert(VMA_GROWSDOWN == 0x8u, "ABI: vma_info_t.flags bit 3");
_Static_assert(VMA_ANON == 0x10u, "ABI: vma_info_t.flags bit 4");
_Static_assert(VMA_FILE == 0x20u, "ABI: vma_info_t.flags bit 5");
_Static_assert(VMA_MALLOC == 0x40u, "ABI: vma_info_t.flags bit 6");

int mm_vma_snapshot(mm_t *mm, vma_info_t *buf, size_t max)
{
    if (!mm || !buf || max == 0)
        return -1;

    mm_lock();

    uint32_t n = mm->nr_vma;
    if (!mm->vma)
        n = 0;
    if ((size_t)n > max)
        n = (uint32_t)max;

    for (uint32_t i = 0; i < n; i++)
    {
        buf[i].start = mm->vma[i].start;
        buf[i].end = mm->vma[i].end;
        buf[i].prot = mm->vma[i].prot;
        buf[i].flags = mm->vma[i].flags;
    }

    mm_unlock();
    return (int)n;
}

/* Старые SYSCALL_MALLOC/FREE/REALLOC поверх VMA: блок = одна VMA_ANON|VMA_MALLOC
   с PROT_READ|PROT_WRITE, страницы по требованию. */

long sys_malloc_vma(mm_t *mm, uint64_t bytes)
{
    if (!mm || !mm->pt_root)
        return 0;
    /* Учитываем и в счётчиках mmap, как mmap(0, ..). */

    /* Размер блока округляется вверх до страниц; 0 или переполнение — ошибка. */
    uint64_t len = len_to_pages(bytes);
    if (len == 0 || len > MMAP_MAX_LEN)
    {
        return 0;
    }

    uint64_t va = 0;

    mm_lock();

    /* Сверху вниз от mmap_base, мимо VMA и не впритык к куче. */
    if (mmap_find_free(mm, len, &va) != 0 ||
        mm->vsz_bytes + len > mm->process_limit)
    {
        if (mm->vsz_bytes + len > mm->process_limit)
            mm_unlock();
        return 0;
    }

    if (vma_insert(mm, va, va + len, VMA_W, VMA_ANON | VMA_MALLOC) != VMA_OK)
    {
        mm_unlock();
        return 0;
    }

    if (va + len <= mm->mmap_base)
        mm->mmap_base = va;

    mm_unlock();
    return (long)va;
}

/* Начинается ли в ptr malloc-блок; его размер — все куски после mprotect.
   0 — не блок. Под mm_lock. */
static uint64_t malloc_block_size(const mm_t *mm, uint64_t ptr)
{
    const vma_t *v = vma_find(mm, ptr);

    if (!v || v->start != ptr || !(v->flags & VMA_MALLOC) ||
        (v->flags & VMA_MALLOC_CONT))
        return 0;

    uint64_t end = v->end;
    for (v++; v < mm->vma + mm->nr_vma && v->start == end &&
              (v->flags & VMA_MALLOC_CONT);
         v++)
        end = v->end;
    return end - ptr;
}

/* Снять VMA_MALLOC с ptr и её страницы; чужой указатель игнорируется. */
long sys_free_vma(mm_t *mm, uint64_t ptr)
{
    if (!mm || !mm->pt_root || ptr == 0)
        return 0;

    ptr = PAGE_ALIGN_DOWN(ptr);

    mm_lock();

    uint64_t size = malloc_block_size(mm, ptr);
    if (size == 0)
    {
        mm_unlock();
        return 0;
    }

    uint64_t start = ptr, end = ptr + size;

    mm_unmap_range(mm, start, end); /* PTE -> pmm, rss-- */

    /* убрать все куски блока */
    for (uint64_t p = start; p < end;)
    {
        vma_t *v = vma_find(mm, p);
        if (!v)
            break;
        p = v->end;
        vma_remove(mm, (uint32_t)(v - mm->vma));
    }

    /* Вернуть VA в оборот (как в munmap). */
    if (end > mm->mmap_base && end <= MMAP_BASE_DEFAULT)
        mm->mmap_base = end;

    /* Соседей не сливаем: блок malloc — ровно одна VMA. */

    mm_unlock();

    tlb_flush_mm(mm, start, end - start); /* shootdown */
    return 0;
}

long sys_realloc_vma(mm_t *mm, uint64_t ptr, uint64_t bytes)
{
    if (!mm || !mm->pt_root)
        return 0;

    if (bytes == 0)
    {
        sys_free_vma(mm, ptr);
        return 0;
    }

    if (ptr == 0)
        return sys_malloc_vma(mm, bytes);

    uint64_t need = len_to_pages(bytes);
    if (need == 0)
        return 0;

    ptr = PAGE_ALIGN_DOWN(ptr);

    /* Размер блока = размер его VMA. */
    uint64_t old_size = 0;

    mm_lock();
    old_size = malloc_block_size(mm, ptr);
    if (old_size == 0)
    {
        mm_unlock();
        return 0; /* не наш блок */
    }
    mm_unlock();

    if (need <= old_size)
        return (long)ptr; /* места хватает — тот же блок */

    long new_va = sys_malloc_vma(mm, need);
    if (new_va <= 0)
        return 0;

    /* Страницы могут быть ещё не выданы — сначала mm_prefault. */
    uint64_t copy = old_size < need ? old_size : need;

    if (mm_prefault(mm, ptr, (size_t)copy) != FAULT_RESOLVED ||
        mm_prefault(mm, (uint64_t)new_va, (size_t)copy) != FAULT_RESOLVED ||
        mm_copy_va(mm, (uint64_t)new_va, ptr, (size_t)copy) != 0)
    {
        sys_free_vma(mm, (uint64_t)new_va);
        return 0;
    }

    sys_free_vma(mm, ptr);
    return new_va;
}
