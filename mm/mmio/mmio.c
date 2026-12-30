/* Окно MMIO ядра: только supervisor, NX.
   PAT, атрибуты листьев и барьер — в arch/x86_64/mm/mmio.c. */

#include "mmio.h"
#include "mm/layout.h"
#include "mm/kmap.h"
#include "lib/sync/spinlock/spinlock.h"
#include <asm/mmio.h>
#include <asm/tlb.h>
#include <string.h>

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

static spinlock_t g_mmio_lock = SPINLOCK_INIT;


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
        p0 + len - 1 > arch_mmio_phys_max())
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
    uint64_t prot = arch_mmio_prot(flags);
    uint32_t ok_pages = 0;

    for (uint64_t o = 0; o < len; o += PAGE_SIZE)
    {
        if (!arch_kmap_page(va + o, p0 + o, prot))
            break;
        ok_pages++;
    }

    if (ok_pages * PAGE_SIZE != len)
    {
        /* не хватило страниц — откат */
        for (uint64_t o = 0; o < (uint64_t)ok_pages * PAGE_SIZE; o += PAGE_SIZE)
            (void)arch_kunmap_page(va + o);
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
            (void)arch_kunmap_page(m->va + o);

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
