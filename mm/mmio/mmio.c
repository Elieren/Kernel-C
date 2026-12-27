/* Окно MMIO в PML4 ядра (слоты 448..479), U/S = 0, NX; PAT[4] = WC. */

#include "mmio.h"
#include "mm/layout.h"
#include "mm/pmm/pmm.h"
#include "mm/paging/paging.h"
#include "lib/sync/spinlock/spinlock.h"
#include <asm/cpu.h>
#include <asm/tlb.h>
#include <string.h>

/* атрибуты в PTE */
#define PTE_PWT (1ULL << 3)  /* write-through                       */
#define PTE_PCD (1ULL << 4)  /* cache disable                       */
/* PAT для 4-КиБ листа — бит 7 */
#define PTE_PAT (1ULL << 7)

#define IA32_PAT_MSR 0x277u
#define PAT_WC       0x01u   /* WC   */
#define PAT_UC       0x00u   /* UC   */
#define PAT_WT       0x04u   /* WT   */
#define PAT_WB       0x06u   /* WB   */
#define PAT_UC_MINUS 0x07u   /* UC-  */

/* индекс записи PAT для WC: {PAT,PCD,PWT} = 4 */
#define MMIO_PAT_WC_IDX 4u

/* слоты PML4 окна */
#define MMIO_PML4_FIRST PML4_MMIO
#define MMIO_PML4_LAST  (PML4_MMIO + (uint32_t)(MMIO_SIZE >> 39)) /* 480 — не вкл. */

#define MMIO_MAX_MAPS 64

typedef struct
{
    uint64_t va;      /* начало диапазона в окне (выровнено на страницу) */
    uint64_t phys;    /* физический адрес начала                       */
    uint64_t bytes;   /* длина, выровненная на страницу                */
    uint32_t flags;   /* MMIO_* (нормализованные)                      */
    uint32_t refs;    /* сколько раз mmio_map() запросил этот диапазон */
} mmio_map_t;

static mmio_map_t g_maps[MMIO_MAX_MAPS];
static uint32_t   g_map_count;

/* bump-аллокатор VA в окне; слоты не переиспользуются */
static uint64_t   g_mmio_next = MMIO_BASE;
static uint64_t   g_mmio_pml4_pa;   /* физ. адрес PML4 ядра */


static bool       g_pat_supported;  /* CPUID.01H:EDX[16]                   */
static bool       g_pat_wc_ok;      /* запись PAT 4 = WC реально записана  */
static uint64_t   g_pat_msr;        /* прочитанное/записанное значение     */

static spinlock_t g_mmio_lock = SPINLOCK_INIT;


static inline uint64_t mmio_read_cr3(void)
{
    uint64_t v;
    __asm__ volatile("mov %%cr3, %0" : "=r"(v));
    return v;
}

/* есть ли у CPU PAT (CPUID.01H:EDX[16]) */
static bool mmio_cpu_has_pat(void)
{
    uint32_t eax, ebx, ecx, edx;

    cpuid(CPUID_LEAF_BASIC, 0, &eax, &ebx, &ecx, &edx);
    if (eax < CPUID_LEAF_FEATURES)
        return false;

    cpuid(CPUID_LEAF_FEATURES, 0, &eax, &ebx, &ecx, &edx);
    return (edx & (1u << 16)) != 0;
}

/* PAT */

void mmio_init_pat(void)
{
    g_pat_supported = mmio_cpu_has_pat();
    if (!g_pat_supported)
    {
        /* PAT нет — MMIO_WC деградирует до UC */
        g_pat_wc_ok = false;
        return;
    }

    uint64_t pat = rdmsr(IA32_PAT_MSR);

    /* PAT[4] <- WC */
    pat &= ~(0xFFULL << (8u * MMIO_PAT_WC_IDX));
    pat |=  ((uint64_t)PAT_WC << (8u * MMIO_PAT_WC_IDX));
    wrmsr(IA32_PAT_MSR, pat);

    g_pat_msr = rdmsr(IA32_PAT_MSR);
    g_pat_wc_ok = ((g_pat_msr >> (8u * MMIO_PAT_WC_IDX)) & 0xFFu) == PAT_WC;
}

bool mmio_pat_wc_ok(void)
{
    return g_pat_wc_ok;
}

/* атрибут PTE по флагам MMIO_* */


static uint64_t mmio_attr_of(uint32_t flags)
{
    uint32_t f = flags & (MMIO_UC | MMIO_WT);

    if (flags & MMIO_NOCACHE)
        f |= MMIO_UC;

    /* WC — только если PAT настроен */
    if ((flags & MMIO_WC) && g_pat_wc_ok)
        return PTE_PAT;

    /* без PAT — UC */
    if (flags & MMIO_WC)
        return PTE_PCD | PTE_PWT;

    if (f == (MMIO_UC | MMIO_WT))
        return 0;                       /* MMIO_WB */
    if (f == MMIO_WT)
        return PTE_PWT;                 /* WT      */
    return PTE_PCD | PTE_PWT;           /* UC (по умолчанию) */
}


/* страница таблицы из pmm */
static uint64_t mmio_alloc_table(void)
{
    uint64_t pa = pmm_alloc_pages_zeroed(0, PMM_ZONE_MASK_KERNEL_PHYS);

    if (!pa)
        return 0;
    return pa;
}

static uint64_t *mmio_next_table(uint64_t *entry)
{
    if (!(*entry & PTE_P))
    {
        uint64_t pa = mmio_alloc_table();
        if (!pa)
            return NULL;
        /* U/S = 0 на всех уровнях: окно только для ядра */
        *entry = pa | PTE_P | PTE_W;
    }
    if (*entry & PTE_PS)
        return NULL;   /* крупная страница на пути: окно так не строим */
    return (uint64_t *)phys_to_virt(*entry & PTE_ADDR);
}

/* PML4 ядра */
static uint64_t mmio_pml4_pa(void)
{
    if (!g_mmio_pml4_pa)
    {
        g_mmio_pml4_pa = paging_kernel_cr3();
        if (!g_mmio_pml4_pa)
            g_mmio_pml4_pa = mmio_read_cr3() & PTE_ADDR;
    }
    return g_mmio_pml4_pa;
}

/* записать PTE для одной страницы окна; 0 — ошибка */
static int mmio_pte_set(uint64_t va, uint64_t pa, uint64_t attr, uint64_t nx)
{
    uint64_t *pml4 = (uint64_t *)phys_to_virt(mmio_pml4_pa());
    uint32_t i4 = PML4_IDX(va);
    uint32_t i3 = PDPT_IDX(va);
    uint32_t i2 = PD_IDX(va);
    uint32_t i1 = PT_IDX(va);

    if (i4 < MMIO_PML4_FIRST || i4 >= MMIO_PML4_LAST)
        return 0;   /* не окно MMIO */

    uint64_t *pdpt = mmio_next_table(&pml4[i4]);
    if (!pdpt)
        return 0;
    uint64_t *pd = mmio_next_table(&pdpt[i3]);
    if (!pd)
        return 0;
    uint64_t *pt = mmio_next_table(&pd[i2]);
    if (!pt)
        return 0;

    /* PTE по физическому адресу */
    pt[i1] = (pa & PTE_ADDR) | PTE_P | PTE_W | attr | nx;
    return 1;
}

static void mmio_pte_clear(uint64_t va)
{
    uint64_t *pml4 = (uint64_t *)phys_to_virt(mmio_pml4_pa());
    uint32_t i4 = PML4_IDX(va);
    uint32_t i3 = PDPT_IDX(va);
    uint32_t i2 = PD_IDX(va);
    uint32_t i1 = PT_IDX(va);

    if (!(pml4[i4] & PTE_P) || (pml4[i4] & PTE_PS))
        return;
    uint64_t *pdpt = (uint64_t *)phys_to_virt(pml4[i4] & PTE_ADDR);
    if (!(pdpt[i3] & PTE_P) || (pdpt[i3] & PTE_PS))
        return;
    uint64_t *pd = (uint64_t *)phys_to_virt(pdpt[i3] & PTE_ADDR);
    if (!(pd[i2] & PTE_P) || (pd[i2] & PTE_PS))
        return;
    uint64_t *pt = (uint64_t *)phys_to_virt(pd[i2] & PTE_ADDR);
    pt[i1] = 0;
}

/* NX на листья, только если EFER.NXE включён */
static uint64_t mmio_nx_mask(void)
{
    return (cpu_has_nx() && cpu_efer_nxe_enabled()) ? PTE_NX : 0ULL;
}


void *mmio_map(uint64_t phys, size_t size, uint32_t flags)
{
    if (size == 0)
        return NULL;

    uint64_t off = phys & (PAGE_SIZE - 1);
    uint64_t p0 = phys & PAGE_MASK;

    if (off + size < off)              /* переполнение size_t/uint64 */
        return NULL;

    uint64_t len = PAGE_ALIGN_UP(off + size);

    if (len == 0 || len > MMIO_SIZE || p0 > UINT64_MAX - len ||
        p0 + len - 1 > (PTE_ADDR | (PAGE_SIZE - 1)))
        return NULL;

    unsigned long irq = spin_lock_irqsave(&g_mmio_lock);

    /* тот же физический диапазон уже в окне — прежний VA */
    for (uint32_t i = 0; i < g_map_count; i++)
    {
        if (g_maps[i].refs && g_maps[i].phys == p0 && g_maps[i].bytes == len &&
            g_maps[i].flags == flags)
        {
            g_maps[i].refs++;
            uint64_t va = g_maps[i].va + off;
            spin_unlock_irqrestore(&g_mmio_lock, irq);
            return (void *)(uintptr_t)va;
        }
    }

    if (g_map_count >= MMIO_MAX_MAPS)
    {
        spin_unlock_irqrestore(&g_mmio_lock, irq);
        return NULL;
    }

    uint64_t va = g_mmio_next;
    if (va < MMIO_BASE || va + len > MMIO_END || va + len < va)
    {
        spin_unlock_irqrestore(&g_mmio_lock, irq);
        return NULL;
    }
    g_mmio_next = va + len;

    /* PTE на каждую страницу */
    uint64_t attr = mmio_attr_of(flags);
    uint64_t nx = mmio_nx_mask();
    uint32_t ok_pages = 0;

    for (uint64_t o = 0; o < len; o += PAGE_SIZE)
    {
        if (!mmio_pte_set(va + o, p0 + o, attr, nx))
            break;
        ok_pages++;
    }

    if (ok_pages * PAGE_SIZE != len)
    {
        /* не хватило страниц — откат */
        for (uint64_t o = 0; o < (uint64_t)ok_pages * PAGE_SIZE; o += PAGE_SIZE)
            mmio_pte_clear(va + o);
        tlb_flush_range(0, va, (uint64_t)ok_pages * PAGE_SIZE);
        g_mmio_next = va;   /* VA не потерян */
        spin_unlock_irqrestore(&g_mmio_lock, irq);
        return NULL;
    }

    /* сбросить TLB на всех ядрах */
    tlb_flush_range(0, va, len);

    g_maps[g_map_count].va = va;
    g_maps[g_map_count].phys = p0;
    g_maps[g_map_count].bytes = len;
    g_maps[g_map_count].flags = flags;
    g_maps[g_map_count].refs = 1;
    g_map_count++;


    spin_unlock_irqrestore(&g_mmio_lock, irq);

    return (void *)(uintptr_t)(va + off);
}

void mmio_unmap(void *va_p, size_t size)
{
    if (!va_p || size == 0)
        return;

    uint64_t va = (uint64_t)(uintptr_t)va_p;
    if (!is_mmio_addr(va))
        return;

    unsigned long irq = spin_lock_irqsave(&g_mmio_lock);

    for (uint32_t i = 0; i < g_map_count; i++)
    {
        mmio_map_t *m = &g_maps[i];

        if (m->refs == 0 || va < m->va || va >= m->va + m->bytes)
            continue;

        if (--m->refs)
            break;                  /* ещё есть пользователи */

        for (uint64_t o = 0; o < m->bytes; o += PAGE_SIZE)
            mmio_pte_clear(m->va + o);

        tlb_flush_range(0, m->va, m->bytes);

        m->refs = 0;
        m->va = 0;
        m->phys = 0;
        m->bytes = 0;
        break;
    }

    spin_unlock_irqrestore(&g_mmio_lock, irq);
}

uint64_t mmio_to_phys(const void *va_p)
{
    uint64_t va = (uint64_t)(uintptr_t)va_p;

    if (!is_mmio_addr(va))
        return 0;

    for (uint32_t i = 0; i < g_map_count; i++)
    {
        const mmio_map_t *m = &g_maps[i];

        if (m->refs && va >= m->va && va < m->va + m->bytes)
            return m->phys + (va - m->va);
    }
    return 0;
}

void mmio_barrier(void)
{
    /* mfence: после копии в framebuffer */
    __asm__ volatile("mfence" ::: "memory");
}
