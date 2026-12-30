#include "mm/paging/paging.h"
#include "mm/layout.h"
#include <asm/pgtable.h>
#include "mm/pmm/pmm.h"
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include <asm/cpu.h>
#include <asm/tlb.h>

/* Выравнивания */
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

/* CR3 ядра для ассемблерного ap_entry64; 0 — до paging_init(). */
uint64_t g_kernel_cr3 = 0;

static uint64_t phys_mem_total = 0;

/* PML4 ядра; верхняя половина копируется задачам. */
static uint64_t *g_kernel_pml4 = NULL;

/* NX: бит 63 в PTE ставится только при EFER.NXE = 1 (иначе он зарезервирован) */
static bool g_nx_supported = false;
static bool g_nx_enabled = false;
static bool g_nx_usable = false;

static inline uint64_t nx_mask(void)
{
    return g_nx_usable ? PTE_NX : 0ULL;
}

/* ─── Внутренние утилиты ────────────────────────────────────────── */

static uint64_t *ensure_user_parent(uint64_t *entry)
{
    if (!(*entry & PTE_P))
    {
        uint64_t *tbl = pool_alloc();
        if (!tbl)
            return NULL;
        *entry = virt_to_phys(tbl) | PTE_P | PTE_W | PTE_U;
        return tbl;
    }
    *entry |= PTE_U;
    if (*entry & PTE_PS)
        return NULL;
    return phys_to_virt(*entry & PTE_ADDR);
}

static uint64_t *get_or_create_pt_for_user(uint64_t *pml4, uint64_t va)
{
    if (!pml4 || !is_user_addr(va))
        return NULL;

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
        *pde = virt_to_phys(pt) | PTE_P | PTE_W | PTE_U;
        return pt;
    }

    if (*pde & PTE_PS)
        return NULL;

    return phys_to_virt(*pde & PTE_ADDR);
}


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
    g_kernel_cr3 = kernel_cr3;

    g_kernel_pml4 = (uint64_t *)phys_to_virt(kernel_cr3 & PTE_ADDR);
    phys_mem_total = total_phys_mem;

    g_nx_supported = cpu_has_nx();
    g_nx_enabled = cpu_efer_nxe_enabled();
    g_nx_usable = g_nx_supported && g_nx_enabled;

}


uint64_t paging_kernel_root_pa(void)
{
    return kernel_cr3 & PTE_ADDR;
}

void paging_switch(uint64_t *pml4)
{

    uint64_t target = pml4 ? virt_to_phys(pml4) : kernel_cr3;
    tlb_set_active_root(target);
    write_cr3(target);
}


uint64_t paging_kernel_entry(uint32_t i4)
{
    if (!g_kernel_pml4 || i4 >= 512)
        return 0;
    return g_kernel_pml4[i4];
}


uint64_t *paging_new_root(void)
{
    if (!g_kernel_pml4)
        return NULL;

    uint64_t *pml4 = pool_alloc();
    if (!pml4)
        return NULL;

    for (uint32_t i4 = PML4_KERNEL_FIRST; i4 < 512; i4++)
        pml4[i4] = g_kernel_pml4[i4];

    return pml4;
}


int paging_set_user_page(uint64_t *pml4, uint64_t va, uint64_t pa, uint32_t perm)
{
    if (!pml4 || !is_user_addr(va) || (va & (PAGE_SIZE - 1)) != 0 ||
        (pa & (PAGE_SIZE - 1)) != 0 || pa == 0)
        return 0;


    if ((perm & USER_PERM_W) && (perm & USER_PERM_X))
        return 0;

    uint64_t *pt = get_or_create_pt_for_user(pml4, va);
    if (!pt)
        return 0;

    uint64_t v = pa | PTE_P;
    if (!(perm & USER_PERM_NONE))
    {
        v |= PTE_U;
        if (perm & USER_PERM_W)
            v |= PTE_W;

        if (perm & USER_PERM_COW)
            v |= PTE_COW;
    }
    if ((perm & USER_PERM_NONE) || !(perm & USER_PERM_X))
        v |= nx_mask();

    pt[PT_IDX(va)] = v;
    tlb_flush_range(virt_to_phys(pml4), va, PAGE_SIZE);
    return 1;
}

int paging_unmap_user_page(uint64_t *pml4, uint64_t va)
{
    if (!pml4 || !is_user_addr(va))
        return 0;

    uint64_t page = ALIGN_DOWN_4KB(va);
    uint64_t e4 = pml4[PML4_IDX(page)];

    if (!(e4 & PTE_P) || (e4 & PTE_PS))
        return 0;
    uint64_t *pdpt = phys_to_virt(e4 & PTE_ADDR);
    uint64_t e3 = pdpt[PDPT_IDX(page)];
    if (!(e3 & PTE_P) || (e3 & PTE_PS))
        return 0;
    uint64_t *pd = phys_to_virt(e3 & PTE_ADDR);
    uint64_t e2 = pd[PD_IDX(page)];
    if (!(e2 & PTE_P) || (e2 & PTE_PS))
        return 0;

    uint64_t *pt = phys_to_virt(e2 & PTE_ADDR);
    if (!(pt[PT_IDX(page)] & PTE_P))
        return 0;

    pt[PT_IDX(page)] = 0;
    tlb_flush_range(virt_to_phys(pml4), page, PAGE_SIZE);
    return 1;
}


uint32_t paging_unmap_user_range(uint64_t *pml4, uint64_t start, uint64_t end)
{
    if (!pml4)
        return 0;

    start = ALIGN_DOWN_4KB(start);
    end = ALIGN_UP_4KB(end);
    if (end <= start || !is_user_addr(start))
        return 0;

    uint32_t n = 0;

    for (uint64_t page = start; page < end; page += PAGE_SIZE)
    {
        if (page >= USER_TOP)
            break;

        uint64_t e4 = pml4[PML4_IDX(page)];
        if (!(e4 & PTE_P) || (e4 & PTE_PS))
            continue;
        uint64_t *pdpt = phys_to_virt(e4 & PTE_ADDR);
        uint64_t e3 = pdpt[PDPT_IDX(page)];
        if (!(e3 & PTE_P) || (e3 & PTE_PS))
            continue;
        uint64_t *pd = phys_to_virt(e3 & PTE_ADDR);
        uint64_t e2 = pd[PD_IDX(page)];
        if (!(e2 & PTE_P) || (e2 & PTE_PS))
            continue;
        uint64_t *pt = phys_to_virt(e2 & PTE_ADDR);

        if (pt[PT_IDX(page)] & PTE_P)
        {
            pt[PT_IDX(page)] = 0;
            n++;
        }
    }

    if (n)
        tlb_flush_range(virt_to_phys(pml4), start, end - start);

    return n;
}


/* Освободить пустые таблицы нижней половины в [start,end); TLB сбросить
   на всех, у кого активен этот pml4 (вызывающему: после снятия листьев). */
void paging_trim_user_range(uint64_t *pml4, uint64_t start, uint64_t end)
{
    if (!pml4)
        return;
    start = ALIGN_DOWN_4KB(start);
    end = ALIGN_UP_4KB(end);
    if (end <= start || start >= USER_TOP)
        return;
    if (end > USER_TOP)
        end = USER_TOP;
    if (end <= start)
        return;

    int freed = 0;

    for (uint64_t va4 = start; va4 < end;)
    {
        uint32_t i4 = (uint32_t)PML4_IDX(va4);
        uint64_t next4 = ((uint64_t)(i4 + 1)) << 39;
        if (next4 == 0 || next4 > end)
            next4 = end;

        uint64_t e4 = pml4[i4];
        if ((e4 & PTE_P) && !(e4 & PTE_PS))
        {
            uint64_t *pdpt = phys_to_virt(e4 & PTE_ADDR);

            for (uint64_t va3 = va4; va3 < next4;)
            {
                uint32_t i3 = (uint32_t)PDPT_IDX(va3);
                uint64_t next3 = ((uint64_t)i4 << 39) +
                                 ((uint64_t)(i3 + 1) << 30);
                if (next3 > next4)
                    next3 = next4;

                uint64_t e3 = pdpt[i3];
                if ((e3 & PTE_P) && !(e3 & PTE_PS))
                {
                    uint64_t *pd = phys_to_virt(e3 & PTE_ADDR);

                    for (uint64_t va2 = va3; va2 < next3;)
                    {
                        uint32_t i2 = (uint32_t)PD_IDX(va2);
                        uint64_t next2 = ((uint64_t)i4 << 39) +
                                         ((uint64_t)i3 << 30) +
                                         ((uint64_t)(i2 + 1) << 21);
                        if (next2 > next3)
                            next2 = next3;

                        uint64_t e2 = pd[i2];
                        if ((e2 & PTE_P) && !(e2 & PTE_PS))
                        {
                            uint64_t *pt = phys_to_virt(e2 & PTE_ADDR);
                            int empty = 1;
                            for (int k = 0; k < 512; k++)
                                if (pt[k] & PTE_P) { empty = 0; break; }
                            if (empty)
                            {
                                pool_free(pt);
                                pd[i2] = 0;
                                freed = 1;
                            }
                        }
                        va2 = next2;
                    }

                    int empty_pd = 1;
                    for (int k = 0; k < 512; k++)
                        if (pd[k] & PTE_P) { empty_pd = 0; break; }
                    if (empty_pd)
                    {
                        pool_free(pd);
                        pdpt[i3] = 0;
                        freed = 1;
                    }
                }
                va3 = next3;
            }

            int empty_pdpt = 1;
            for (int k = 0; k < 512; k++)
                if (pdpt[k] & PTE_P) { empty_pdpt = 0; break; }
            if (empty_pdpt)
            {
                pool_free(pdpt);
                pml4[i4] = 0;
                freed = 1;
            }
        }
        va4 = next4;
    }

    if (freed)
        tlb_flush_range(virt_to_phys(pml4), start, end - start);
}

int paging_get_user_page(const uint64_t *pml4, uint64_t va, uint64_t *out_pa,
                         uint32_t *out_perm)
{
    if (!pml4 || !is_user_addr(va))
        return 0;

    uint64_t page = ALIGN_DOWN_4KB(va);
    uint64_t e4 = pml4[PML4_IDX(page)];
    if (!(e4 & PTE_P) || (e4 & PTE_PS))
        return 0;
    const uint64_t *pdpt = phys_to_virt(e4 & PTE_ADDR);
    uint64_t e3 = pdpt[PDPT_IDX(page)];
    if (!(e3 & PTE_P) || (e3 & PTE_PS))
        return 0;
    const uint64_t *pd = phys_to_virt(e3 & PTE_ADDR);
    uint64_t e2 = pd[PD_IDX(page)];
    if (!(e2 & PTE_P) || (e2 & PTE_PS))
        return 0;
    const uint64_t *pt = phys_to_virt(e2 & PTE_ADDR);
    uint64_t e1 = pt[PT_IDX(page)];
    if (!(e1 & PTE_P))
        return 0;

    if (out_pa)
        *out_pa = e1 & PTE_ADDR;
    if (out_perm)
        *out_perm = ((e1 & PTE_W) ? USER_PERM_W : 0u) |
                    ((e1 & PTE_NX) ? 0u : USER_PERM_X) |
                    ((e1 & PTE_COW) ? USER_PERM_COW : 0u) |
                    ((e1 & PTE_U) ? 0u : USER_PERM_NONE);
    return 1;
}


int paging_set_user_page_cow(uint64_t *pml4, uint64_t va)
{
    if (!pml4 || !is_user_addr(va))
        return 0;

    uint64_t page = ALIGN_DOWN_4KB(va);
    uint64_t e4 = pml4[PML4_IDX(page)];
    if (!(e4 & PTE_P) || (e4 & PTE_PS))
        return 0;
    uint64_t *pdpt = phys_to_virt(e4 & PTE_ADDR);
    uint64_t e3 = pdpt[PDPT_IDX(page)];
    if (!(e3 & PTE_P) || (e3 & PTE_PS))
        return 0;
    uint64_t *pd = phys_to_virt(e3 & PTE_ADDR);
    uint64_t e2 = pd[PD_IDX(page)];
    if (!(e2 & PTE_P) || (e2 & PTE_PS))
        return 0;
    uint64_t *pt = phys_to_virt(e2 & PTE_ADDR);
    uint64_t *pte = &pt[PT_IDX(page)];
    if (!(*pte & PTE_P))
        return 0;

    *pte = (*pte & ~PTE_W) | PTE_COW;
    return 1;
}


int paging_protect_user_page(uint64_t *pml4, uint64_t va, uint32_t perm)
{
    if (!pml4 || !is_user_addr(va))
        return 0;


    if ((perm & USER_PERM_W) && (perm & USER_PERM_X))
        return 0;

    uint64_t page = ALIGN_DOWN_4KB(va);
    uint64_t e4 = pml4[PML4_IDX(page)];
    if (!(e4 & PTE_P) || (e4 & PTE_PS))
        return 0;
    uint64_t *pdpt = phys_to_virt(e4 & PTE_ADDR);
    uint64_t e3 = pdpt[PDPT_IDX(page)];
    if (!(e3 & PTE_P) || (e3 & PTE_PS))
        return 0;
    uint64_t *pd = phys_to_virt(e3 & PTE_ADDR);
    uint64_t e2 = pd[PD_IDX(page)];
    if (!(e2 & PTE_P) || (e2 & PTE_PS))
        return 0;
    uint64_t *pt = phys_to_virt(e2 & PTE_ADDR);
    uint64_t *pte = &pt[PT_IDX(page)];
    if (!(*pte & PTE_P))
        return 0;

    uint64_t v = (*pte & PTE_ADDR) | PTE_P;
    if (!(perm & USER_PERM_NONE))
    {
        v |= PTE_U;
        if (perm & USER_PERM_W)
            v |= PTE_W;

        if (perm & USER_PERM_COW)
            v |= PTE_COW;
    }
    if ((perm & USER_PERM_NONE) || !(perm & USER_PERM_X))
        v |= nx_mask();
    *pte = v;

    tlb_flush_range(virt_to_phys(pml4), page, PAGE_SIZE);
    return 1;
}

void paging_destroy_user_task(uint64_t *pml4)
{
    if (!pml4)
        return;

    /* Только нижняя половина: верхняя ссылается на таблицы ядра. */
    for (uint32_t i4 = 0; i4 < PML4_USER_SLOTS; i4++)
    {
        if (!(pml4[i4] & PTE_P) || (pml4[i4] & PTE_PS))
            continue;
        uint64_t *pdpt = phys_to_virt(pml4[i4] & PTE_ADDR);

        for (int i3 = 0; i3 < 512; i3++)
        {
            if (!(pdpt[i3] & PTE_P) || (pdpt[i3] & PTE_PS))
                continue;
            uint64_t *pd = phys_to_virt(pdpt[i3] & PTE_ADDR);

            for (int i2 = 0; i2 < 512; i2++)
            {
                if (!(pd[i2] & PTE_P) || (pd[i2] & PTE_PS))
                    continue;
                pool_free(phys_to_virt(pd[i2] & PTE_ADDR));
            }
            pool_free(pd);
        }
        pool_free(pdpt);
    }
    pool_free(pml4);
}


/* W^X образа ядра: 4-КиБ листы по секциям link.ld. */

extern char _text_start[], _text_end[];
extern char _rodata_start[], _rodata_end[];
extern char _data_start[], _data_end[];
extern char _bss_start[], _bss_end[];

#define WX_SECTIONS_MAX 8u

typedef struct
{
    uint64_t start;   /* первая страница секции (выровнена вниз) */
    uint64_t end;     /* конец (выровнен вверх)                   */
    uint64_t flags;   /* PTE-флаги листа                          */
} wx_section_t;


static wx_section_t g_wx_sec[WX_SECTIONS_MAX];
static uint32_t     g_wx_sec_count;
static int          g_wx_done;

static uint64_t *wx_table(void)
{
    return pool_alloc();
}

/* Лист 4 КиБ в окне образа; PT создаётся по пути. */
static void wx_set_leaf(uint64_t *pd, uint64_t va, uint64_t pa, uint64_t flags)
{
    uint32_t i2 = PD_IDX(va);
    uint64_t *pt = NULL;

    if (!(pd[i2] & PTE_P))
    {
        pt = wx_table();
        if (!pt)
            return;                        /* OOM: блок останется пустым */
        pd[i2] = virt_to_phys(pt) | PTE_P | PTE_W;   /* U/S = 0 */
    }
    else
    {
        if (pd[i2] & PTE_PS)
            return;                        /* 2-МиБ запись на пути */
        pt = phys_to_virt(pd[i2] & PTE_ADDR);
    }

    pt[PT_IDX(va)] = pa | flags;
}

static void wx_collect_sections(void)
{
    uint64_t nx = paging_nx_usable() ? PTE_NX : 0ULL;

    g_wx_sec_count = 0;

    /* .text: RX (P, без W, без NX) */
    g_wx_sec[g_wx_sec_count].start = (uint64_t)_text_start & PAGE_MASK;
    g_wx_sec[g_wx_sec_count].end   = PAGE_ALIGN_UP((uint64_t)_text_end);
    g_wx_sec[g_wx_sec_count].flags = PTE_P;
    g_wx_sec_count++;

    /* .rodata: R NX (P, без W, NX) */
    g_wx_sec[g_wx_sec_count].start = (uint64_t)_rodata_start & PAGE_MASK;
    g_wx_sec[g_wx_sec_count].end   = PAGE_ALIGN_UP((uint64_t)_rodata_end);
    g_wx_sec[g_wx_sec_count].flags = PTE_P | nx;
    g_wx_sec_count++;

    /* .data: RW NX (P|W|NX) — данные ядра пишутся в рантайме */
    if ((uint64_t)_data_end > (uint64_t)_data_start)
    {
        g_wx_sec[g_wx_sec_count].start = (uint64_t)_data_start & PAGE_MASK;
        g_wx_sec[g_wx_sec_count].end   = PAGE_ALIGN_UP((uint64_t)_data_end);
        g_wx_sec[g_wx_sec_count].flags = PTE_P | PTE_W | nx;
        g_wx_sec_count++;
    }

    /* .bss: RW NX — то же (нули, стек, статические структуры) */
    if ((uint64_t)_bss_end > (uint64_t)_bss_start)
    {
        g_wx_sec[g_wx_sec_count].start = (uint64_t)_bss_start & PAGE_MASK;
        g_wx_sec[g_wx_sec_count].end   = PAGE_ALIGN_UP((uint64_t)_bss_end);
        g_wx_sec[g_wx_sec_count].flags = PTE_P | PTE_W | nx;
        g_wx_sec_count++;
    }
}

void paging_wx_init(void)
{
    if (g_wx_done)
        return;

    if (!g_kernel_pml4)
    {
        return;
    }

    uint64_t e4 = g_kernel_pml4[PML4_KERNEL_IMAGE];
    if (!(e4 & PTE_P) || (e4 & PTE_PS))
    {
        return;
    }

    uint64_t *pdpt = (uint64_t *)phys_to_virt(e4 & PTE_ADDR);
    uint32_t i3 = PDPT_IDX(KERNEL_VMA);   /* 510 */

    if (pdpt[i3] & PTE_PS)
    {
        return;
    }

    wx_collect_sections();

    uint64_t *pd = wx_table();
    if (!pd)
    {
        return;
    }

    for (uint32_t s = 0; s < g_wx_sec_count; s++)
    {
        const wx_section_t *sec = &g_wx_sec[s];

        for (uint64_t va = sec->start; va < sec->end; va += PAGE_SIZE)
        {
            uint64_t pa = va - KERNEL_VMA;

            wx_set_leaf(pd, va, pa, sec->flags);
        }
    }

    /* Переключить PDPT[510] на новый PD (PA не меняются). */
    pdpt[i3] = virt_to_phys(pd) | PTE_P | PTE_W;   /* U/S = 0 */

    uint64_t cr3 = read_cr3();
    write_cr3(cr3);

    g_wx_done = 1;

}
