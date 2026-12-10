#include "mm/paging/paging.h"
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include <asm/cpu.h>
#include <asm/tlb.h>

/* ─── Размерные константы ───────────────────────────────────────── */
#define PAGE_SIZE 4096ULL
#define TWO_MB (2ULL << 20)
#define PTE_ADDR 0x000FFFFFFFFFF000ULL

/* ─── Флаги PTE ─────────────────────────────────────────────────── */
#define PTE_P (1ULL << 0)   /* Present                         */
#define PTE_W (1ULL << 1)   /* Writable                        */
#define PTE_U (1ULL << 2)   /* User-accessible (ring-3 может)  */
#define PTE_PS (1ULL << 7)  /* Page Size: 2MB large page       */
#define PTE_NX (1ULL << 63) /* No-Execute (требует EFER.NXE)   */

/* ─── Индексы уровней ───────────────────────────────────────────── */
#define PML4_IDX(va) (((uint64_t)(va) >> 39) & 0x1FF)
#define PDPT_IDX(va) (((uint64_t)(va) >> 30) & 0x1FF)
#define PD_IDX(va) (((uint64_t)(va) >> 21) & 0x1FF)
#define PT_IDX(va) (((uint64_t)(va) >> 12) & 0x1FF)

/* Выравнивания */
#define ALIGN_DOWN_2MB(x) ((uint64_t)(x) & ~(TWO_MB - 1))
#define ALIGN_UP_2MB(x) (((uint64_t)(x) + TWO_MB - 1) & ~(TWO_MB - 1))
#define ALIGN_DOWN_4KB(x) ((uint64_t)(x) & ~(PAGE_SIZE - 1))
#define ALIGN_UP_4KB(x) (((uint64_t)(x) + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1))

/* ─── CPU-хелперы ───────────────────────────────────────────────── */
static inline uint64_t read_cr3(void)
{
    uint64_t v;
    __asm__ volatile("mov %%cr3, %0" : "=r"(v));
    return v;
}

static inline void write_cr3(uint64_t v)
{
    __asm__ volatile("mov %0, %%cr3" ::"r"(v) : "memory");
}

/* ─── Глобальное состояние ──────────────────────────────────────── */
static uint64_t kernel_cr3 = 0;
static uint64_t phys_mem_total = 0;

/* NX: бит 63 в PTE ставится только при EFER.NXE = 1 (иначе он зарезервирован) */
static bool g_nx_supported = false;
static bool g_nx_enabled = false;
static bool g_nx_usable = false;

static inline uint64_t nx_mask(void)
{
    return g_nx_usable ? PTE_NX : 0ULL;
}

/* MMIO-диапазоны ядра (LAPIC, framebuffer). User-таблицы строятся только по RAM,
 * без явного маппинга обращение к MMIO из user-контекста даст #PF. */
#define MAX_MMIO_RANGES 8
typedef struct
{
    uint64_t start;
    uint64_t end;
} mmio_range_t;

static mmio_range_t g_mmio[MAX_MMIO_RANGES];
static int g_mmio_count = 0;

void paging_reserve_kernel_mmio(uint64_t phys, size_t size)
{
    if (size == 0 || g_mmio_count >= MAX_MMIO_RANGES)
        return;
    uint64_t start = ALIGN_DOWN_4KB(phys);
    uint64_t end = ALIGN_UP_4KB(phys + size);
    g_mmio[g_mmio_count].start = start;
    g_mmio[g_mmio_count].end = end;
    g_mmio_count++;
}

static int overlaps_mmio(uint64_t start, uint64_t end)
{
    for (int i = 0; i < g_mmio_count; i++)
        if (start < g_mmio[i].end && end > g_mmio[i].start)
            return 1;
    return 0;
}

/* ─── Внутренние утилиты ────────────────────────────────────────── */
static uint64_t *get_or_create_supervisor(uint64_t *entry)
{
    if (!(*entry & PTE_P))
    {
        uint64_t *tbl = pool_alloc();
        if (!tbl)
            return NULL;
        *entry = (uint64_t)(uintptr_t)tbl | PTE_P | PTE_W;
        return tbl;
    }
    if (*entry & PTE_PS)
        return NULL;
    return (uint64_t *)(*entry & PTE_ADDR);
}

static uint64_t *ensure_user_parent(uint64_t *entry)
{
    if (!(*entry & PTE_P))
    {
        uint64_t *tbl = pool_alloc();
        if (!tbl)
            return NULL;
        *entry = (uint64_t)(uintptr_t)tbl | PTE_P | PTE_W | PTE_U;
        return tbl;
    }
    *entry |= PTE_U;
    if (*entry & PTE_PS)
        return NULL;
    return (uint64_t *)(*entry & PTE_ADDR);
}

static uint64_t *split_large_2mb(uint64_t *pd, int pd_i)
{
    uint64_t large = pd[pd_i];
    if (!(large & PTE_P) || !(large & PTE_PS))
        return NULL;

    uint64_t base_pa = large & ~(TWO_MB - 1);
    uint64_t *pt = pool_alloc();
    if (!pt)
        return NULL;

    for (int i = 0; i < 512; i++)
        pt[i] = (base_pa + (uint64_t)i * PAGE_SIZE) | PTE_P | PTE_W; /* U=0 */

    pd[pd_i] = (uint64_t)(uintptr_t)pt | PTE_P | PTE_W | PTE_U;
    return pt;
}

static uint64_t *get_or_create_pt_for_user(uint64_t *pml4, uint64_t va)
{
    uint64_t *pdpt = ensure_user_parent(&pml4[PML4_IDX(va)]);
    if (!pdpt)
        return NULL;

    uint64_t *pdpte = &pdpt[PDPT_IDX(va)];
    if (*pdpte & PTE_PS)
        return NULL;
    uint64_t *pd = ensure_user_parent(pdpte);
    if (!pd)
        return NULL;

    uint64_t *pde = &pd[PD_IDX(va)];

    if (!(*pde & PTE_P))
    {
        uint64_t *pt = pool_alloc();
        if (!pt)
            return NULL;
        uint64_t base = ALIGN_DOWN_2MB(va);
        for (int i = 0; i < 512; i++)
            pt[i] = (base + (uint64_t)i * PAGE_SIZE) | PTE_P | PTE_W; /* U=0 */
        *pde = (uint64_t)(uintptr_t)pt | PTE_P | PTE_W | PTE_U;
        return pt;
    }

    if (*pde & PTE_PS)
        return split_large_2mb(pd, (int)PD_IDX(va));

    return (uint64_t *)(*pde & PTE_ADDR);
}

/* ═══════════════════════════════════════════════════════════════════
 *  PUBLIC API
 * ═══════════════════════════════════════════════════════════════════ */

bool paging_nx_supported(void)
{
    return g_nx_supported;
}

bool paging_nx_enabled(void)
{
    return g_nx_enabled;
}

bool paging_nx_usable(void)
{
    return g_nx_usable;
}

void paging_init(uint64_t total_phys_mem)
{
    kernel_cr3 = read_cr3();
    phys_mem_total = total_phys_mem;

    g_nx_supported = cpu_has_nx();
    g_nx_enabled = cpu_efer_nxe_enabled();
    g_nx_usable = g_nx_supported && g_nx_enabled;

    pool_reset();
}

void paging_switch(uint64_t *pml4)
{
    /* запись CR3 сбрасывает TLB: ядрам без этих таблиц shootdown не нужен */
    uint64_t target = pml4 ? (uint64_t)(uintptr_t)pml4 : kernel_cr3;
    tlb_set_active_root(target);
    write_cr3(target);
}

uint64_t *paging_create_user_task(void *user_mem, size_t user_size)
{
    if (!user_mem || user_size == 0 || phys_mem_total == 0)
        return NULL;

    uint64_t user_start = ALIGN_DOWN_4KB((uint64_t)(uintptr_t)user_mem);
    uint64_t user_end = ALIGN_UP_4KB((uint64_t)(uintptr_t)user_mem + user_size);

    uint64_t *pml4 = pool_alloc();
    if (!pml4)
        return NULL;

    /* MMIO ядра: 2MB supervisor-страницы */
    for (int m = 0; m < g_mmio_count; m++)
    {
        uint64_t s = ALIGN_DOWN_2MB(g_mmio[m].start);
        uint64_t e = ALIGN_UP_2MB(g_mmio[m].end);
        for (uint64_t addr = s; addr < e; addr += TWO_MB)
        {
            uint64_t *pdpt = get_or_create_supervisor(&pml4[PML4_IDX(addr)]);
            if (!pdpt)
                goto fail;
            uint64_t *pd = get_or_create_supervisor(&pdpt[PDPT_IDX(addr)]);
            if (!pd)
                goto fail;
            uint64_t *pde = &pd[PD_IDX(addr)];
            if (!(*pde & PTE_P))
                *pde = addr | PTE_P | PTE_W | PTE_PS | nx_mask();
        }
    }

    uint64_t map_end = ALIGN_UP_2MB(phys_mem_total);

    for (uint64_t addr = 0; addr < map_end; addr += TWO_MB)
    {
        uint64_t range_end = addr + TWO_MB;
        /* MMIO уже замаплен отдельно */
        if (overlaps_mmio(addr, range_end))
            continue;

        int overlaps = (addr < user_end && range_end > user_start);

        if (!overlaps)
        {
            /* ── Чистый ядровой блок: 2MB large page, U/S=0 ── */
            uint64_t *pdpt = get_or_create_supervisor(&pml4[PML4_IDX(addr)]);
            if (!pdpt)
                goto fail;
            uint64_t *pd = get_or_create_supervisor(&pdpt[PDPT_IDX(addr)]);
            if (!pd)
                goto fail;

            uint64_t *pde = &pd[PD_IDX(addr)];
            if (!(*pde & PTE_P))
                *pde = addr | PTE_P | PTE_W | PTE_PS;
        }
        else
        {
            /* ── Смешанный блок: PT 4KB, user-страницы U/S=1 ── */
            uint64_t *pdpt = ensure_user_parent(&pml4[PML4_IDX(addr)]);
            if (!pdpt)
                goto fail;

            uint64_t *pdpte = &pdpt[PDPT_IDX(addr)];
            if (*pdpte & PTE_PS)
                goto fail;
            uint64_t *pd = ensure_user_parent(pdpte);
            if (!pd)
                goto fail;

            uint64_t *pt = pool_alloc();
            if (!pt)
                goto fail;

            for (int pt_i = 0; pt_i < 512; pt_i++)
            {
                uint64_t page_pa = addr + (uint64_t)pt_i * PAGE_SIZE;
                int is_user = (page_pa >= user_start && page_pa < user_end);
                pt[pt_i] = page_pa | PTE_P | PTE_W | (is_user ? PTE_U : 0);
            }

            pd[PD_IDX(addr)] = (uint64_t)(uintptr_t)pt | PTE_P | PTE_W | PTE_U;
        }
    }

    return pml4;

fail:
    paging_destroy_user_task(pml4);
    return NULL;
}

static int map_user_region(uint64_t *pml4, void *addr, size_t size, int nx)
{
    if (!pml4 || !addr || size == 0)
        return 0;

    uint64_t start = ALIGN_DOWN_4KB((uint64_t)(uintptr_t)addr);
    uint64_t end = ALIGN_UP_4KB((uint64_t)(uintptr_t)addr + size);

    if (start >= phys_mem_total)
        return 0;

    for (uint64_t page = start; page < end; page += PAGE_SIZE)
    {
        if (page >= phys_mem_total)
            break;

        uint64_t *pt = get_or_create_pt_for_user(pml4, page);
        if (!pt)
        {
            /* уже изменённые страницы тоже надо сбросить */
            tlb_flush_range((uint64_t)(uintptr_t)pml4, start, page - start + PAGE_SIZE);
            return 0;
        }

        uint64_t *pte = &pt[PT_IDX(page)];

        *pte |= PTE_U;
        if (nx)
            *pte |= nx_mask();
        else
            *pte &= ~PTE_NX;
    }

    tlb_flush_range((uint64_t)(uintptr_t)pml4, start, end - start);
    return 1;
}

int paging_protect_user_image(uint64_t *pml4, void *image, size_t size,
                              const user_region_t *regions, size_t nregions)
{
    if (!pml4 || !image || size == 0 || (nregions && !regions))
        return 0;

    uint64_t base = (uint64_t)(uintptr_t)image;
    uint64_t start = ALIGN_DOWN_4KB(base);
    uint64_t end = ALIGN_UP_4KB(base + size);

    if (end <= start || end > phys_mem_total)
        return 0;

    int ok = 1;

    for (uint64_t page = start; page < end; page += PAGE_SIZE)
    {
        int covered = 0, w = 0, x = 0;

        for (size_t i = 0; i < nregions; i++)
        {
            if (regions[i].size == 0)
                continue;
            uint64_t rs = base + regions[i].offset;
            uint64_t re = rs + regions[i].size;
            if (re < rs)
            {
                ok = 0;
                break;
            }
            if (rs < page + PAGE_SIZE && re > page)
            {
                covered = 1;
                if (regions[i].perm & USER_PERM_W)
                    w = 1;
                if (regions[i].perm & USER_PERM_X)
                    x = 1;
            }
        }

        if (!covered)
            w = 1; /* вне регионов — данные */

        if (!ok || (w && x))
        {
            ok = 0;
            break;
        }

        uint64_t *pt = get_or_create_pt_for_user(pml4, page);
        if (!pt)
        {
            ok = 0;
            break;
        }

        uint64_t *pte = &pt[PT_IDX(page)];
        uint64_t v = (*pte & ~(PTE_W | PTE_NX)) | PTE_P | PTE_U;
        if (w)
            v |= PTE_W;
        if (!x)
            v |= nx_mask();
        *pte = v;
    }

    /* и при ошибке: часть страниц уже изменена */
    tlb_flush_range((uint64_t)(uintptr_t)pml4, start, end - start);
    return ok;
}

int paging_map_user_region(uint64_t *pml4, void *addr, size_t size)
{
    return map_user_region(pml4, addr, size, 0);
}

int paging_map_user_region_nx(uint64_t *pml4, void *addr, size_t size)
{
    return map_user_region(pml4, addr, size, 1);
}

void paging_unmap_user_region(uint64_t *pml4, void *addr, size_t size)
{
    if (!pml4 || !addr || size == 0)
        return;

    uint64_t start = ALIGN_DOWN_4KB((uint64_t)(uintptr_t)addr);
    uint64_t end = ALIGN_UP_4KB((uint64_t)(uintptr_t)addr + size);

    for (uint64_t page = start; page < end; page += PAGE_SIZE)
    {
        if (page >= phys_mem_total)
            break;

        uint64_t pml4e_v = pml4[PML4_IDX(page)];
        if (!(pml4e_v & PTE_P) || (pml4e_v & PTE_PS))
            continue;

        uint64_t *pdpt = (uint64_t *)(pml4e_v & PTE_ADDR);
        uint64_t pdpte_v = pdpt[PDPT_IDX(page)];
        if (!(pdpte_v & PTE_P) || (pdpte_v & PTE_PS))
            continue;

        uint64_t *pd = (uint64_t *)(pdpte_v & PTE_ADDR);
        uint64_t pde_v = pd[PD_IDX(page)];
        if (!(pde_v & PTE_P) || (pde_v & PTE_PS))
            continue;

        uint64_t *pt = (uint64_t *)(pde_v & PTE_ADDR);
        pt[PT_IDX(page)] &= ~PTE_U;
    }

    tlb_flush_range((uint64_t)(uintptr_t)pml4, start, end - start);
}

void paging_destroy_user_task(uint64_t *pml4)
{
    if (!pml4)
        return;

    for (int i4 = 0; i4 < 512; i4++)
    {
        if (!(pml4[i4] & PTE_P) || (pml4[i4] & PTE_PS))
            continue;
        uint64_t *pdpt = (uint64_t *)(pml4[i4] & PTE_ADDR);

        for (int i3 = 0; i3 < 512; i3++)
        {
            if (!(pdpt[i3] & PTE_P) || (pdpt[i3] & PTE_PS))
                continue;
            uint64_t *pd = (uint64_t *)(pdpt[i3] & PTE_ADDR);

            for (int i2 = 0; i2 < 512; i2++)
            {
                if (!(pd[i2] & PTE_P) || (pd[i2] & PTE_PS))
                    continue;
                pool_free((uint64_t *)(pd[i2] & PTE_ADDR));
            }
            pool_free(pd);
        }
        pool_free(pdpt);
    }
    pool_free(pml4);
}