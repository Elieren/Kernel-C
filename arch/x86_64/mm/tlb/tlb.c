/* tlb.c — TLB shootdown через IPI: tlb_flush_mm() по mm->cpumask, tlb_flush_range() по CR3/всем. */
#include <asm/tlb.h>
#include <asm/smp.h>
#include <asm/lapic.h>
#include <asm/cpu.h>
#include <stdbool.h>
#include "mm/layout.h"
#include "mm/mm_struct.h"
#include "lib/sync/spinlock/spinlock.h"
#include "kernel/panic/panic.h"


/* длиннее — дешевле сбросить целиком */
#define TLB_FLUSH_ALL_PAGES 32
/* предел ожидания ack */
#define TLB_ACK_SPINS (1ULL << 32)

static spinlock_t g_tlb_lock = SPINLOCK_INIT;

/* текущий запрос, под g_tlb_lock */
static struct
{
    uint64_t va;
    size_t size;
} g_req;

static uint8_t g_ready[SMP_MAX_CPUS];
static uint8_t g_pending[SMP_MAX_CPUS];
static uint64_t g_active_root[SMP_MAX_CPUS];

#define CR4_PGE (1ULL << 7)
#define CR4_PCIDE (1ULL << 17)

static inline uint64_t read_cr4(void)
{
    uint64_t v;
    __asm__ volatile("mov %%cr4, %0" : "=r"(v));
    return v;
}

/* CR3 не стирает global и чужие PCID; переключение CR4.PGE стирает всё (SDM). */
static void flush_all_local(uint64_t cr4)
{
    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0; mov %0, %%cr3" : "=r"(cr3)::"memory");
    if (cr4 & (CR4_PGE | CR4_PCIDE))
    {
        __asm__ volatile("mov %0, %%cr4" ::"r"(cr4 ^ CR4_PGE) : "memory");
        __asm__ volatile("mov %0, %%cr4" ::"r"(cr4) : "memory");
    }
}

static void flush_local(uint64_t va, size_t size)
{
    uint64_t start = va & ~(PAGE_SIZE - 1);
    uint64_t cr4 = read_cr4();

    /* с PCID invlpg не трогает чужие PCID */
    if (size == 0 || size > TLB_FLUSH_ALL_PAGES * PAGE_SIZE || (cr4 & CR4_PCIDE))
    {
        flush_all_local(cr4);
        return;
    }
    for (uint64_t page = start; page < va + size; page += PAGE_SIZE)
        __asm__ volatile("invlpg (%0)" ::"r"(page) : "memory");
}

void tlb_set_active_root(uint64_t root)
{
    /* seq_cst: инициатор либо увидит это ядро, либо оно загрузит CR3 после правки PTE */
    __atomic_store_n(&g_active_root[smp_cpu_index()], root, __ATOMIC_SEQ_CST);
}

void tlb_cpu_online(void)
{
    uint32_t cpu = smp_cpu_index();

    __atomic_store_n(&g_ready[cpu], 1, __ATOMIC_SEQ_CST);
    /* прошлые запросы нас не касались */
    flush_all_local(read_cr4());
}

void tlb_cpu_offline(void)
{
    __atomic_store_n(&g_ready[smp_cpu_index()], 0, __ATOMIC_SEQ_CST);
}

void tlb_service_pending(void)
{
    /* IF=0: ядро не меняется, IPI не повторит запрос */
    unsigned long flags = save_flags();
    local_irq_disable();

    uint32_t cpu = smp_cpu_index();
    if (__atomic_load_n(&g_pending[cpu], __ATOMIC_ACQUIRE))
    {
        flush_local(g_req.va, g_req.size);
        __atomic_store_n(&g_pending[cpu], 0, __ATOMIC_RELEASE);
    }

    restore_flags(flags);
}

void tlb_ipi_handler(void)
{
    /* запрос мог быть выполнен опросом */
    tlb_service_pending();
    lapic_eoi();
}

static bool is_target(uint32_t cpu, uint32_t self, uint64_t root)
{
    if (cpu == self || !__atomic_load_n(&g_ready[cpu], __ATOMIC_SEQ_CST))
        return false;
    return root == 0 || __atomic_load_n(&g_active_root[cpu], __ATOMIC_SEQ_CST) == root;
}

static uint8_t g_target[SMP_MAX_CPUS];

/* Рассылка shootdown по g_target под g_tlb_lock; true — кто-то не ответил. */
static bool tlb_shootdown_locked(uint64_t va, size_t size, uint32_t ncpus)
{
    bool stuck = false;

    flush_local(va, size);

    /* PTE должны стать видны до чтения g_target */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    g_req.va = va;
    g_req.size = size;

    for (uint32_t cpu = 0; cpu < ncpus; cpu++)
    {
        if (!g_target[cpu])
            continue;
        __atomic_store_n(&g_pending[cpu], 1, __ATOMIC_SEQ_CST);
        lapic_send_ipi(g_cpu_local[cpu].apic_id, LAPIC_IPI_TLB_SHOOTDOWN);
    }

    for (uint32_t cpu = 0; cpu < ncpus && !stuck; cpu++)
    {
        if (!g_target[cpu])
            continue;

        uint64_t spins = 0;
        while (__atomic_load_n(&g_pending[cpu], __ATOMIC_ACQUIRE))
        {
            /* остановленное ядро не ответит */
            if (!__atomic_load_n(&g_ready[cpu], __ATOMIC_SEQ_CST))
            {
                __atomic_store_n(&g_pending[cpu], 0, __ATOMIC_SEQ_CST);
                break;
            }
            if (++spins == TLB_ACK_SPINS)
            {
                stuck = true;
                break;
            }
            cpu_relax();
        }
    }

    for (uint32_t cpu = 0; cpu < ncpus; cpu++)
        g_target[cpu] = 0;

    spin_unlock(&g_tlb_lock);
    return stuck;
}

void tlb_flush_range(uint64_t root, uint64_t va, size_t size)
{
    /* IF=0 до конца; spin_lock() сам обслуживает чужие запросы */
    unsigned long flags = spin_lock_irqsave(&g_tlb_lock);
    uint32_t self = smp_cpu_index();
    uint32_t ncpus = smp_cpu_count();

    for (uint32_t cpu = 0; cpu < ncpus; cpu++)
        g_target[cpu] = is_target(cpu, self, root) ? 1 : 0;

    bool stuck = tlb_shootdown_locked(va, size, ncpus);
    restore_flags(flags);

    /* иначе страницу переиспользуют при живой записи в TLB */
    if (stuck)
        panic("TLB_SHOOTDOWN_TIMEOUT", true, false);
}

/* Сброс на ядрах по mm->cpumask; при необходимости — на всех. */
void tlb_flush_mm(mm_t *mm, uint64_t va, size_t size)
{
    unsigned long flags = spin_lock_irqsave(&g_tlb_lock);
    uint32_t self = smp_cpu_index();
    uint32_t ncpus = smp_cpu_count();
    uint64_t mask;
    int fallback = 0;

    if (!mm)
    {
        mask = ~0ULL;
    }
    else
    {
        mask = __atomic_load_n(&mm->cpumask, __ATOMIC_SEQ_CST);

        if (ncpus > 64)
        {
            fallback = 1;            /* ядра >= 64 не влезают в uint64_t */
            mask = ~0ULL;
        }
        else if (mask == 0)
        {
            /* биты не проставлены: при refcount > 1 — на все ядра,
               иначе только локально */
            if (__atomic_load_n(&mm->refcount, __ATOMIC_ACQUIRE) > 1)
            {
                fallback = 1;
                mask = ~0ULL;
            }
        }
    }

    /* цель: бит cpumask или активный корень mm (страховка).
       При fallback (все ядра, в т.ч. cpu >= 64) целимся в каждое готовое. */
    for (uint32_t cpu = 0; cpu < ncpus; cpu++)
    {
        if (cpu == self)
        {
            g_target[cpu] = 0;
            continue;
        }
        if (!__atomic_load_n(&g_ready[cpu], __ATOMIC_SEQ_CST))
        {
            g_target[cpu] = 0;
            continue;
        }

        if (fallback)
        {
            g_target[cpu] = 1;
            continue;
        }

        int by_bit = (cpu < 64) && ((mask & (1ULL << cpu)) != 0);
        int by_root = mm && __atomic_load_n(&g_active_root[cpu], __ATOMIC_SEQ_CST)
                                 == mm->pt_root_pa;

        g_target[cpu] = (by_bit || by_root) ? 1 : 0;
    }

    bool stuck = tlb_shootdown_locked(va, size, ncpus);
    restore_flags(flags);

    if (stuck)
        panic("TLB_SHOOTDOWN_TIMEOUT", true, false);
}
