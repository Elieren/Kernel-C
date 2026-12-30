/* kmap.c — таблицы страниц окон vmalloc/MMIO (PML4[384..479]). */

#include "mm/kmap.h"
#include "mm/layout.h"
#include "mm/paging/paging.h"
#include "mm/pmm/pmm.h"
#include <asm/pgtable.h>
#include <asm/cpu.h>

/* Слоты PML4 окна vmalloc и MMIO. */
#define KMAP_PML4_FIRST  PML4_VMALLOC
#define KMAP_PML4_LAST   (PML4_MMIO + (uint32_t)(MMIO_SIZE >> 39)) /* 480 */

static uint64_t g_kmap_root_pa;

static inline uint64_t kmap_read_cr3(void)
{
    uint64_t v;
    __asm__ volatile("mov %%cr3, %0" : "=r"(v));
    return v;
}

/* PML4 ядра; физ. адрес кэшируется. */
static uint64_t kmap_root_pa(void)
{
    if (!g_kmap_root_pa)
    {
        g_kmap_root_pa = paging_kernel_root_pa();
        if (!g_kmap_root_pa)
            g_kmap_root_pa = kmap_read_cr3() & PTE_ADDR;
    }
    return g_kmap_root_pa;
}

static int kmap_va_ok(uint64_t va)
{
    return is_vmalloc_addr(va) || is_mmio_addr(va);
}

/* Страница таблицы из pmm. */
static uint64_t kmap_alloc_table(void)
{
    return pmm_alloc_pages_zeroed(0, PMM_ZONE_MASK_KERNEL_PHYS);
}

/* Вернуть пустую таблицу PT/PD в pmm. PDPT сюда не попадает: слоты окна
   предсозданы и не снимаются. */
static void kmap_free_table(uint64_t pa)
{
    if (!pa)
        return;
    pmm_free_pages(pa, 0);
}

uint64_t arch_kmap_prot(bool writable, bool executable)
{
    uint64_t nx = (cpu_has_nx() && cpu_efer_nxe_enabled()) ? PTE_NX : 0ULL;
    uint64_t f = PTE_P | nx;

    if (executable)
    {
        f &= ~(PTE_NX | PTE_W);
    }
    else if (writable)
    {
        f |= PTE_W;
    }
    return f;
}

int arch_kmap_page(uint64_t va, uint64_t pa, uint64_t prot)
{
    if (!kmap_va_ok(va))
        return 0;

    uint64_t *root = (uint64_t *)phys_to_virt(kmap_root_pa());
    uint32_t i4 = PML4_IDX(va);

    if (i4 < KMAP_PML4_FIRST || i4 >= KMAP_PML4_LAST)
        return 0;

    uint32_t idx[3] = { i4, PDPT_IDX(va), PD_IDX(va) };
    uint64_t *tbl = root;

    for (int lvl = 0; lvl < 3; lvl++)
    {
        uint64_t *e = &tbl[idx[lvl]];

        if (!(*e & PTE_P))
        {
            uint64_t npa = kmap_alloc_table();
            if (!npa)
                return 0;
            /* U/S = 0 на всех уровнях: окно только для ядра */
            *e = npa | PTE_P | PTE_W;
        }
        if (*e & PTE_PS)
            return 0;   /* крупная страница на пути */

        tbl = (uint64_t *)phys_to_virt(*e & PTE_ADDR);
    }

    tbl[PT_IDX(va)] = (pa & PTE_ADDR) | prot;
    return 1;
}

uint64_t arch_kunmap_page(uint64_t va)
{
    if (!kmap_va_ok(va))
        return 0;

    uint64_t *root = (uint64_t *)phys_to_virt(kmap_root_pa());
    uint32_t i4 = PML4_IDX(va);

    if (i4 < KMAP_PML4_FIRST || i4 >= KMAP_PML4_LAST)
        return 0;

    uint64_t e = root[i4];
    if (!(e & PTE_P) || (e & PTE_PS))
        return 0;
    uint64_t *pdpt = (uint64_t *)phys_to_virt(e & PTE_ADDR);

    e = pdpt[PDPT_IDX(va)];
    if (!(e & PTE_P) || (e & PTE_PS))
        return 0;
    uint64_t *pd = (uint64_t *)phys_to_virt(e & PTE_ADDR);

    e = pd[PD_IDX(va)];
    if (!(e & PTE_P) || (e & PTE_PS))
        return 0;
    uint64_t *pt = (uint64_t *)phys_to_virt(e & PTE_ADDR);

    uint64_t *pte = &pt[PT_IDX(va)];
    if (!(*pte & PTE_P))
        return 0;

    uint64_t pa = *pte & PTE_ADDR;
    *pte = 0;
    return pa;
}

int arch_kmap_trim(uint64_t start, uint64_t end)
{
    start = PAGE_ALIGN_DOWN(start);
    end = PAGE_ALIGN_UP(end);
    if (end <= start || !is_vmalloc_addr(start))
        return 0;
    if (end > VMALLOC_END)
        end = VMALLOC_END;
    if (end <= start)
        return 0;

    uint64_t *root = (uint64_t *)phys_to_virt(kmap_root_pa());
    int changed = 0;

    for (uint64_t va4 = start; va4 < end;)
    {
        uint32_t i4 = (uint32_t)PML4_IDX(va4);
        /* Маска/сложение, а не i4 << 39: окно лежит в верхней половине. */
        uint64_t next4 = (va4 & ~((1ULL << 39) - 1)) + (1ULL << 39);
        if (next4 > end)
            next4 = end;

        if (i4 < KMAP_PML4_FIRST || i4 >= KMAP_PML4_LAST)
        {
            va4 = next4;
            continue;
        }

        uint64_t e4 = __atomic_load_n(&root[i4], __ATOMIC_ACQUIRE);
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
                                kmap_free_table(pa);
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
                        kmap_free_table(pa);
                        changed = 1;
                    }
                }
                va3 = next3;
            }
        }
        va4 = next4;
    }

    return changed;
}

void arch_kmap_prealloc(uint64_t base, uint64_t size)
{
    if (size == 0 || base > UINT64_MAX - size)
        return;

    uint32_t first = PML4_IDX(base);
    uint32_t last = PML4_IDX(base + size - 1);
    if (first < PML4_KERNEL_FIRST || last < first)
        return;

    uint64_t *root = (uint64_t *)phys_to_virt(kmap_root_pa());

    for (uint32_t i = first; i <= last; i++)
    {
        if (!(root[i] & PTE_P))
        {
            uint64_t pa = kmap_alloc_table();
            if (!pa)
                break;
            root[i] = pa | PTE_P | PTE_W;   /* U/S = 0: окно только ядру */
        }
        if (root[i] & PTE_PS)
            break;
    }
}
