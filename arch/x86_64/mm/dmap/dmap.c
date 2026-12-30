/* dmap.c — direct map физической памяти: VA = DIRECT_MAP_BASE + PA */

#include "mm/dmap/dmap.h"
#include <asm/pgtable.h>
#include "mm/layout.h"
#include "mm/memblock/memblock.h"
#include "kernel/panic/panic.h"
#include <asm/cpu.h>
#include <string.h>

/* До переключения CR3 доступна только identity 0..4 GiB, поэтому страницы
   таблиц dmap выделяются из memblock ниже 4 GiB. После CR3 switch direct map
   покрывает всю RAM, и pmm_init() может брать metadata-чанки по всей памяти. */
#define DMAP_IDENTITY_LIMIT 0x100000000ULL

#define DMAP_MAX_RANGES (BOOT_MAX_REGIONS + 2u)

typedef struct
{
    uint64_t base;
    uint64_t end; /* не включая */
} dmap_range_t;

static dmap_range_t g_ranges[DMAP_MAX_RANGES];
static uint32_t     g_range_count;

static bool         g_use_1g;
static uint64_t     g_pml4_pa;


static inline uint64_t dmap_read_cr3(void)
{
    uint64_t v;
    __asm__ volatile("mov %%cr3, %0" : "=r"(v));
    return v;
}

static inline void dmap_write_cr3(uint64_t v)
{
    __asm__ volatile("mov %0, %%cr3" ::"r"(v) : "memory");
}

/* Пересекается ли [lo, hi) со списком диапазонов */
static bool dmap_overlaps(uint64_t lo, uint64_t hi)
{
    for (uint32_t i = 0; i < g_range_count; i++)
        if (g_ranges[i].base < hi && g_ranges[i].end > lo)
            return true;
    return false;
}

/* Покрыт ли 1 ГиБ блок мапящимися регионами целиком */
static bool dmap_block1g_covered(uint64_t blk)
{
    uint64_t end = blk + HUGE_1G_SIZE;

    for (uint64_t s = blk; s < end; s += HUGE_2M_SIZE)
        if (!dmap_overlaps(s, s + HUGE_2M_SIZE))
            return false;
    return true;
}

/* Страница таблицы из memblock (ниже 4 GiB, занулённая).
   Причина: dmap_init() выполняется до pmm_init() и до переключения CR3
   доступен только identity 0..4 GiB. Учтённые memblock страницы потом
   не попадут в pmm (уйдут в g_other_bytes статистики pmm). */
static uint64_t dmap_alloc_table(void)
{
    uint64_t pa = memblock_alloc_phys(PAGE_SIZE, PAGE_SIZE, DMAP_IDENTITY_LIMIT);

    if (!pa)
        panic("DMAP_NO_TABLE_PAGE", true, false);

    memset(phys_to_virt(pa), 0, PAGE_SIZE); /* g_dmap_off == 0: identity */
    return pa;
}

static uint64_t *dmap_next_table(uint64_t *entry, uint64_t *counter)
{
    if (!(*entry & PTE_P))
    {
        uint64_t pa = dmap_alloc_table();
        *entry = pa | PTE_P | PTE_W; /* U/S = 0: только ядро */
        if (counter)
            (*counter)++;
    }
    return (uint64_t *)phys_to_virt(*entry & PTE_ADDR);
}


static void dmap_add_range(uint64_t base, uint64_t end)
{
    if (end <= base || base >= DIRECT_MAP_SIZE)
        return; /* вне direct map */
    if (end > DIRECT_MAP_SIZE)
        end = DIRECT_MAP_SIZE;

    uint64_t b = base & PAGE_MASK;
    uint64_t e = PAGE_ALIGN_UP(end);
    if (e < b)
        e = ~0ULL;

    if (g_range_count >= DMAP_MAX_RANGES)
        return;
    g_ranges[g_range_count].base = b;
    g_ranges[g_range_count].end = e;
    g_range_count++;
}

static void dmap_merge_ranges(void)
{
    for (uint32_t i = 1; i < g_range_count; i++)
    {
        dmap_range_t r = g_ranges[i];
        uint32_t j = i;
        while (j > 0 && g_ranges[j - 1].base > r.base)
        {
            g_ranges[j] = g_ranges[j - 1];
            j--;
        }
        g_ranges[j] = r;
    }

    uint32_t w = 0;
    for (uint32_t i = 0; i < g_range_count; i++)
    {
        if (w > 0 && g_ranges[i].base <= g_ranges[w - 1].end)
        {
            if (g_ranges[i].end > g_ranges[w - 1].end)
                g_ranges[w - 1].end = g_ranges[i].end;
            continue;
        }
        g_ranges[w++] = g_ranges[i];
    }
    g_range_count = w;
}

static bool dmap_type_is_ram(uint32_t type)
{
    return type == BOOT_MEM_USABLE || type == BOOT_MEM_ACPI ||
           type == BOOT_MEM_ACPI_NVS;
}

static bool dmap_ram_overlaps(const boot_info_t *bi, uint64_t lo, uint64_t hi)
{
    for (uint32_t i = 0; i < bi->region_count && i < BOOT_MAX_REGIONS; i++)
    {
        const boot_mem_region_t *r = &bi->regions[i];

        if (r->size == 0 || !dmap_type_is_ram(r->type))
            continue;
        if (r->base < hi && r->base + r->size > lo)
            return true;
    }
    return false;
}

/* RESERVED считается RAM, если делит 2 МиБ блок с RAM */
static bool dmap_reserved_is_ram(const boot_info_t *bi, uint64_t base, uint64_t end)
{
    for (uint64_t b = base & HUGE_2M_MASK; b < end; b += HUGE_2M_SIZE)
        if (dmap_ram_overlaps(bi, b, b + HUGE_2M_SIZE))
            return true;
    return false;
}


static uint64_t dmap_pdpte_1g(uint64_t phys, uint64_t flags)
{
    if (phys & (HUGE_1G_SIZE - 1))
        panic("DMAP_1G_UNALIGNED", true, false);

    return (phys & PTE_ADDR) | PTE_PS | flags;
}

static uint64_t dmap_pde_2m(uint64_t phys, uint64_t flags)
{
    if (phys & (HUGE_2M_SIZE - 1))
        panic("DMAP_2M_UNALIGNED", true, false);

    return (phys & PTE_ADDR) | PTE_PS | flags;
}

bool dmap_phys_mapped(uint64_t pa, uint64_t len)
{
    if (len == 0 || pa > UINT64_MAX - len)
        return false;
    if (g_range_count == 0)
        return true;               /* dmap ещё не инициализирован */
    uint64_t end = pa + len;
    if (end > DIRECT_MAP_SIZE)
        return false;

    /* Проверяем именно фактические 2 MiB/1 GiB отображения: g_ranges может
       не включать reserved-дыру, но весь её 2 MiB блок отображён, если он
       пересекается с любым мапящимся диапазоном (например, low 0..0xF0000). */
    for (uint64_t s = pa & HUGE_2M_MASK; s < end; s += HUGE_2M_SIZE)
    {
        if (g_use_1g && dmap_block1g_covered(s & HUGE_1G_MASK))
            continue;
        if (!dmap_overlaps(s, s + HUGE_2M_SIZE))
            return false;
    }
    return true;
}

uint64_t dmap_init(const boot_info_t *bi)
{
    if (!bi || bi->region_count == 0)
        panic("DMAP_NO_BOOT_INFO", true, false);

    g_range_count = 0;

    g_use_1g = cpu_has_pdpe1gb();

    for (uint32_t i = 0; i < bi->region_count && i < BOOT_MAX_REGIONS; i++)
    {
        const boot_mem_region_t *r = &bi->regions[i];

        if (r->size == 0 || r->type == BOOT_MEM_BAD)
            continue;

        uint64_t end = r->base + r->size;
        if (end < r->base)
            continue;

        if (!dmap_type_is_ram(r->type) &&
            !dmap_reserved_is_ram(bi, r->base, end))
            continue;

        dmap_add_range(r->base, end);
    }


    dmap_merge_ranges();

    uint64_t nx = (cpu_has_nx() && cpu_efer_nxe_enabled()) ? PTE_NX : 0ULL;
    uint64_t leaf_flags = PTE_P | PTE_W | nx; /* U/S = 0: только ядро */

    uint64_t old_cr3 = dmap_read_cr3();
    const uint64_t *old_pml4 = (const uint64_t *)phys_to_virt(old_cr3 & PTE_ADDR);

    uint64_t pml4_pa = dmap_alloc_table();
    uint64_t *pml4 = (uint64_t *)phys_to_virt(pml4_pa);

    for (uint32_t i = 0; i < 512; i++)
    {
        if (i < PML4_DIRECT_MAP)
            continue; /* нижнюю половину не переносим */
        if (i >= PML4_DIRECT_MAP && i < PML4_VMALLOC)
            continue; /* слоты direct map строим сами */
        if (old_pml4[i] & PTE_P)
            pml4[i] = old_pml4[i];
    }

    if (!(pml4[PML4_KERNEL_IMAGE] & PTE_P))
        panic("DMAP_NO_KERNEL_IMAGE", true, false);

    /* раскладка по 1 ГиБ блокам: один и тот же 1 GiB/2 MiB блок может
       встречаться в нескольких g_ranges; уже созданные записи не дублируем. */
    for (uint32_t ri = 0; ri < g_range_count; ri++)
    {
        uint64_t blk = g_ranges[ri].base & HUGE_1G_MASK;

        for (; blk < g_ranges[ri].end; blk += HUGE_1G_SIZE)
        {
            uint64_t va = DIRECT_MAP_BASE + blk;
            if (va < DIRECT_MAP_BASE || va >= DIRECT_MAP_END)
                continue; /* вне direct map */

            uint32_t i4 = PML4_IDX(va);
            uint32_t i3 = PDPT_IDX(va);

            /* 1 ГиБ страница, только если блок покрыт целиком */
            if (g_use_1g && dmap_block1g_covered(blk))
            {
                uint64_t *pdpt = dmap_next_table(&pml4[i4], NULL);
                if (pdpt[i3] & PTE_P)
                    continue; /* уже занят */

                pdpt[i3] = dmap_pdpte_1g(blk, leaf_flags);
                continue;
            }

            uint64_t bend = blk + HUGE_1G_SIZE;
            bool any = false;
            for (uint64_t s = blk; s < bend; s += HUGE_2M_SIZE)
                if (dmap_overlaps(s, s + HUGE_2M_SIZE))
                {
                    any = true;
                    break;
                }
            if (!any)
                continue;

            uint64_t *pdpt = dmap_next_table(&pml4[i4], NULL);
            uint64_t *pd;
            if (pdpt[i3] & PTE_P)
            {
                if (pdpt[i3] & PTE_PS)
                    continue;      /* уже 1 GiB-страница */
                pd = (uint64_t *)phys_to_virt(pdpt[i3] & PTE_ADDR);
            }
            else
            {
                pd = dmap_next_table(&pdpt[i3], NULL);
            }

            for (uint64_t s = blk; s < bend; s += HUGE_2M_SIZE)
            {
                /* 2 МиБ блок мапится, если в нём есть RAM; иначе PDE = 0 */
                if (!dmap_overlaps(s, s + HUGE_2M_SIZE))
                    continue;

                uint64_t *pde = &pd[PD_IDX(DIRECT_MAP_BASE + s)];
                if (*pde & PTE_P)
                    continue;

                *pde = dmap_pde_2m(s, leaf_flags);
            }
        }
    }

    g_pml4_pa = pml4_pa;
    dmap_write_cr3(pml4_pa);

    g_dmap_off = DIRECT_MAP_BASE;

    return 0;
}
