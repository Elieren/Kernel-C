#include <asm/tss.h>
#include <asm/smp.h>
#include <asm/idt.h>
#include "kernel/panic/panic.h"
#include "mm/malloc/malloc.h"
#include "mm/vmalloc/vmalloc.h"
#include "mm/layout.h"
#include <stdbool.h>

extern tss_t tss_buffer;
extern uint64_t gdt[];
extern uint64_t stack64_top;

/* По одному TSS на ядро: у каждого свой rsp0 */
static tss_t *tss_table[MAX_TSS];
static tss_t tss_storage[MAX_TSS];

/* IST-стеки: у BSP до vmalloc_init — статический блок, после — guarded;
   у AP — сразу guarded. g_ist_stack[cpu][n] — начало области. */
/* индекс — номер IST (слот 0 не используется, поэтому IST_COUNT + 1 строк) */
#define IST_SLOTS (IST_COUNT + 1u)
static uint8_t bsp_ist_stacks[IST_SLOTS][IST_STACK_SIZE] __attribute__((aligned(16)));
static uint8_t *g_ist_stack[MAX_TSS][IST_SLOTS];
static uint8_t g_ist_guarded[MAX_TSS][IST_SLOTS];

static uint64_t ist_top(uint32_t cpu, uint32_t n)
{
    uint8_t *b = g_ist_stack[cpu][n];

    if (!b)
        return 0;

    uint64_t top = (uint64_t)(uintptr_t)b + IST_STACK_SIZE +
                   (g_ist_guarded[cpu][n] ? PAGE_SIZE : 0);
    return top & ~(uint64_t)0xF;
}

/* вершины IST1..IST3; 0, если стеков ещё нет */
static void tss_set_ist(tss_t *t, uint32_t cpu)
{
    t->ist1 = ist_top(cpu, IST_DOUBLE_FAULT);
    t->ist2 = ist_top(cpu, IST_NMI);
    t->ist3 = ist_top(cpu, IST_MACHINE_CHECK);
}

static void tss_ist_static_bsp(void)
{
    for (uint32_t n = 1; n <= IST_MACHINE_CHECK; n++)
    {
        if (!g_ist_stack[0][n])
        {
            g_ist_stack[0][n] = &bsp_ist_stacks[n][0];
            g_ist_guarded[0][n] = 0;
        }
    }
}

static bool tss_ist_alloc_guarded(uint32_t cpu)
{
    if (cpu >= MAX_TSS)
        return false;

    for (uint32_t n = 1; n <= IST_MACHINE_CHECK; n++)
    {
        if (g_ist_guarded[cpu][n])
            continue;
        void *p = vmalloc_guarded(IST_STACK_SIZE);
        if (!p)
            return false;
        g_ist_stack[cpu][n] = (uint8_t *)p;
        g_ist_guarded[cpu][n] = 1;
    }
    return true;
}

bool tss_alloc_ist_stacks(uint32_t cpu)
{
    if (cpu >= MAX_TSS)
        return false;

    if (cpu == 0)
        tss_ist_static_bsp();

    if (vmalloc_ready() && !tss_ist_alloc_guarded(cpu))
        return false;

    if (tss_table[cpu])
        tss_set_ist(tss_table[cpu], cpu);
    return true;
}

void tss_ist_guarded_init(void)
{
    if (!vmalloc_ready())
        return;

    if (!tss_ist_alloc_guarded(0))
        return;

    if (tss_table[0])
        tss_set_ist(tss_table[0], 0);
}

static uint64_t *gdt_slot(uint32_t cpu)
{
    /* GDT: 5 записей, далее по 16 байт на TSS */
    return &gdt[5 + (uint64_t)cpu * 2];
}

void tss_init_cpu(uint32_t cpu)
{
    if (cpu >= MAX_TSS)
        panic("TSS_CPU_INDEX_OUT_OF_RANGE", true, false);

    tss_t *t = &tss_storage[cpu];
    tss_table[cpu] = t;

    /* Очищаем TSS */
    for (size_t i = 0; i < sizeof(tss_t); i++)
        ((uint8_t *)t)[i] = 0;

    /* временный rsp0, планировщик обновит его */
    t->rsp0 = (uint64_t)&stack64_top;
    t->iopb_offset = sizeof(tss_t);

    /* вызывается до кучи: стеки AP выделит smp_init(); у BSP — статический блок */
    if (cpu == 0)
        tss_ist_static_bsp();
    tss_set_ist(t, cpu);

    /* Формируем 64-bit TSS descriptor согласно Intel manual */
    uint64_t tss_addr = (uint64_t)(uintptr_t)t;
    uint16_t tss_limit = sizeof(tss_t) - 1;

    /* Lower 8 bytes: limit(16) | base_low(24) | access(8) | flags(4) | base_mid(16) */
    uint64_t lower = 0;
    lower |= ((uint64_t)tss_limit & 0xFFFF);    /* bits 0-15: limit */
    lower |= ((tss_addr & 0xFFFFFF) << 16);     /* bits 16-39: base_low */
    lower |= (0x89ULL << 40);                   /* bits 40-47: access */
    lower |= (((tss_addr >> 24) & 0xFF) << 56); /* bits 56-63: base_mid */

    /* Upper 8 bytes: base_high(32) | reserved(32) */
    uint64_t upper = (tss_addr >> 32) & 0xFFFFFFFF;

    uint64_t *slot = gdt_slot(cpu);
    slot[0] = lower;
    slot[1] = upper;
}

void tss_init(void)
{
    tss_init_cpu(0);
    tss_load_for_cpu(0);
}

void tss_load_for_cpu(uint32_t cpu)
{
    /* без IST-стеков #DF/NMI/#MC закончились бы triple fault */
    if (cpu >= MAX_TSS || !tss_table[cpu] || !tss_table[cpu]->ist1)
        panic("TSS_NO_IST_STACKS", true, false);

    uint16_t sel = TSS_SEL(cpu);
    __asm__ volatile("ltr %0" ::"r"(sel));

    /* IST в шлюзах — только после загрузки TSS BSP */
    if (cpu == 0)
        idt_enable_ist();
}

void tss_update_rsp0(uint64_t rsp0)
{
    uint32_t cpu = smp_cpu_index();
    if (cpu < MAX_TSS && tss_table[cpu])
        tss_table[cpu]->rsp0 = rsp0;
}

void tss_set_rsp0_for_cpu(uint32_t cpu, uint64_t rsp0)
{
    if (cpu < MAX_TSS && tss_table[cpu])
        tss_table[cpu]->rsp0 = rsp0;
}