/* mm/vma.c — VMA-слой: отсортированный массив VMA в mm_struct.
   vma_insert() соседей не сливает — слияние явное, через vma_try_merge(). */
#include "mm/vma.h"
#include "lib/string/string.h"
#include <stddef.h>

/* W и X одновременно — нельзя (проверка на уровне VMA и PTE). */
int vma_check_prot(uint32_t prot)
{
    if ((prot & VMA_W) && (prot & VMA_X))
        return -1;
    if ((prot & VMA_PROT_NONE) && (prot & (VMA_W | VMA_X)))
        return -1;
    return 0;
}

/* Первый индекс i, у которого vma[i].start >= start (lower_bound). */
static uint32_t vma_lower_bound(const mm_t *mm, uint64_t start)
{
    uint32_t lo = 0, hi = mm->nr_vma;

    while (lo < hi)
    {
        uint32_t mid = lo + (hi - lo) / 2;
        if (mm->vma[mid].start < start)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

vma_t *vma_find(const mm_t *mm, uint64_t addr)
{
    if (!mm || !mm->vma)
        return NULL;

    uint32_t lo = 0, hi = mm->nr_vma;

    while (lo < hi)
    {
        uint32_t mid = lo + (hi - lo) / 2;
        vma_t *v = &mm->vma[mid];

        if (addr < v->start)
            hi = mid;
        else if (addr >= v->end)
            lo = mid + 1;
        else
            return v;
    }
    return NULL;
}

vma_t *vma_find_next(const mm_t *mm, uint64_t addr)
{
    if (!mm || !mm->vma)
        return NULL;

    uint32_t i = vma_lower_bound(mm, addr);
    return i < mm->nr_vma ? &mm->vma[i] : NULL;
}

/* Пересчёт vsz: сумма (end - start) по всем VMA. O(n), n <= vma_limit. */
void vma_account(mm_t *mm)
{
    if (!mm)
        return;

    uint64_t total = 0;

    for (uint32_t i = 0; i < mm->nr_vma; i++)
    {
        if (mm->vma[i].end > mm->vma[i].start)
            total += mm->vma[i].end - mm->vma[i].start;
    }
    mm->vsz_bytes = total;
}

int vma_insert(mm_t *mm, uint64_t start, uint64_t end, uint32_t prot, uint32_t flags)
{
    if (!mm || !mm->vma || !mm->vma_limit)
        return VMA_EINVAL;

    start = PAGE_ALIGN_DOWN(start);
    end = PAGE_ALIGN_UP(end);

    if (end <= start || !is_user_addr(end - 1))
        return VMA_EINVAL;

    /* W+X — отказ на уровне VMA, а не только PTE. */
    if (vma_check_prot(prot) != 0)
        return VMA_EPERM;

    uint32_t i = vma_lower_bound(mm, start);

    if (i > 0 && mm->vma[i - 1].end > start)
        return VMA_EEXIST;
    /* пересечение с правым (и всеми, кто начинается внутри [start,end)) */
    if (i < mm->nr_vma && mm->vma[i].start < end)
        return VMA_EEXIST;

    if (mm->nr_vma >= mm->vma_limit || mm->nr_vma >= mm->vma_cap)
    {
        return VMA_ENOMEM;
    }

    if (i < mm->nr_vma)
        memmove(&mm->vma[i + 1], &mm->vma[i],
                (size_t)(mm->nr_vma - i) * sizeof(vma_t));

    mm->vma[i].start = start;
    mm->vma[i].end = end;
    mm->vma[i].prot = prot;
    mm->vma[i].flags = flags;
    mm->vma[i].file = NULL;
    mm->nr_vma++;

    vma_account(mm);
    return VMA_OK;
}

int vma_split(mm_t *mm, uint64_t addr)
{
    if (!mm || !mm->vma)
        return VMA_EINVAL;

    addr = PAGE_ALIGN_DOWN(addr);

    vma_t *v = vma_find(mm, addr);
    if (!v || v->start == addr)
        return VMA_OK; /* резать нечего: граница уже есть */

    uint32_t idx = (uint32_t)(v - mm->vma);

    if (mm->nr_vma >= mm->vma_limit || mm->nr_vma >= mm->vma_cap)
    {
        return VMA_ENOMEM;
    }

    if (idx + 1 < mm->nr_vma)
        memmove(&mm->vma[idx + 2], &mm->vma[idx + 1],
                (size_t)(mm->nr_vma - idx - 1) * sizeof(vma_t));

    mm->vma[idx + 1] = mm->vma[idx];
    mm->vma[idx + 1].start = addr;
    if (mm->vma[idx + 1].flags & VMA_MALLOC)
        mm->vma[idx + 1].flags |= VMA_MALLOC_CONT;
    mm->vma[idx].end = addr;
    mm->nr_vma++;

    vma_account(mm);
    return VMA_OK;
}

/* Блоки malloc (VMA_MALLOC) не сливаются: блок — ровно одна VMA. */
static int vma_mergeable(const vma_t *a, const vma_t *b)
{
    if (a->end != b->start || a->prot != b->prot)
        return 0;
    if (a->flags != b->flags || a->file != b->file)
        return 0;
    if (a->flags & VMA_MALLOC)
        return 0;
    return 1;
}

/* Слияние vma[idx] с соседями. Возврат — сколько слияний произошло. */
int vma_try_merge(mm_t *mm, uint32_t idx)
{
    if (!mm || !mm->vma || idx >= mm->nr_vma)
        return VMA_EINVAL;

    int merged = 0;

    if (idx + 1 < mm->nr_vma)
    {
        vma_t *a = &mm->vma[idx], *b = &mm->vma[idx + 1];

        if (vma_mergeable(a, b))
        {
            a->end = b->end;
            if (idx + 1 < mm->nr_vma - 1)
                memmove(&mm->vma[idx + 1], &mm->vma[idx + 2],
                        (size_t)(mm->nr_vma - idx - 2) * sizeof(vma_t));
            mm->nr_vma--;
            merged++;
        }
    }

    /* с левым (после правого индексы не поменялись) */
    if (idx > 0)
    {
        vma_t *a = &mm->vma[idx - 1], *b = &mm->vma[idx];

        if (vma_mergeable(a, b))
        {
            a->end = b->end;
            if (idx < mm->nr_vma - 1)
                memmove(&mm->vma[idx], &mm->vma[idx + 1],
                        (size_t)(mm->nr_vma - idx - 1) * sizeof(vma_t));
            mm->nr_vma--;
            merged++;
        }
    }

    if (merged)
    {
        vma_account(mm);
    }
    return merged;
}

int vma_remove(mm_t *mm, uint32_t idx)
{
    if (!mm || !mm->vma || idx >= mm->nr_vma)
        return VMA_EINVAL;

    if (idx + 1 < mm->nr_vma)
        memmove(&mm->vma[idx], &mm->vma[idx + 1],
                (size_t)(mm->nr_vma - idx - 1) * sizeof(vma_t));

    mm->nr_vma--;
    vma_account(mm);
    return VMA_OK;
}
