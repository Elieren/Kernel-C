/* mmio.c — окно MMIO: PAT, атрибуты листьев и барьер (x86_64). */

#include "mm/mmio/mmio.h"
#include "mm/layout.h"
#include <asm/mmio.h>
#include <asm/cpu.h>
#include <asm/pgtable.h>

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

static bool       g_pat_supported;  /* CPUID.01H:EDX[16]                   */
static bool       g_pat_wc_ok;      /* запись PAT 4 = WC реально записана  */
static uint64_t   g_pat_msr;        /* прочитанное/записанное значение     */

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

uint64_t arch_mmio_prot(uint32_t flags)
{
    uint64_t attr;
    uint32_t f = flags & (MMIO_UC | MMIO_WT);

    if (flags & MMIO_NOCACHE)
        f |= MMIO_UC;

    /* WC — только если PAT настроен */
    if ((flags & MMIO_WC) && g_pat_wc_ok)
        attr = PTE_PAT;
    else if (flags & MMIO_WC)
        attr = PTE_PCD | PTE_PWT;       /* без PAT — UC */
    else if (f == (MMIO_UC | MMIO_WT))
        attr = 0;                       /* MMIO_WB */
    else if (f == MMIO_WT)
        attr = PTE_PWT;                 /* WT      */
    else
        attr = PTE_PCD | PTE_PWT;       /* UC (по умолчанию) */

    uint64_t nx = (cpu_has_nx() && cpu_efer_nxe_enabled()) ? PTE_NX : 0ULL;
    return PTE_P | PTE_W | attr | nx;
}

uint64_t arch_mmio_phys_max(void)
{
    return PTE_ADDR | (PAGE_SIZE - 1);
}

void mmio_barrier(void)
{
    /* mfence: после копии в framebuffer */
    __asm__ volatile("mfence" ::: "memory");
}
