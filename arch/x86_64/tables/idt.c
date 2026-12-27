// idt.c
#include <asm/idt.h>
#include <asm/io.h>
#include "arch/x86_64/interrupt/isr.h"
#include <asm/pic.h>
#include <asm/lapic.h>
#include <asm/tss.h>

// массив указателей на заглушки 0..31
static struct idt_entry idt[IDT_ENTRIES];
static struct idt_ptr idtp;

/* Обработчики из isr_spurious.asm, isr_ipi.asm и isr_lapic_timer.asm */
extern void isr_spurious(void);
extern void isr_lapic_timer(void);
extern void isr_yield(void);
extern void isr_ipi_halt(void);
extern void isr_ipi_tlb(void);
extern void isr_ide(void);
extern void isr_serial3(void);
extern void isr_serial4(void);

/* Установка записи IDT для 64-bit handler */
void idt_set_gate(uint16_t num, void (*handler)(), uint16_t sel, uint8_t flags)
{
    if (num >= IDT_ENTRIES)
        return;

    uint64_t base = (uint64_t)handler;
    idt[num].offset_low = (uint16_t)(base & 0xFFFF);
    idt[num].selector = sel;
    idt[num].ist = 0;
    idt[num].type_attr = flags;
    idt[num].offset_mid = (uint16_t)((base >> 16) & 0xFFFF);
    idt[num].offset_high = (uint32_t)((base >> 32) & 0xFFFFFFFF);
    idt[num].zero = 0;
}

/* ist: 1..7 — номер стека IST, 0 — без IST */
void idt_set_ist(uint16_t num, uint8_t ist)
{
    if (num >= IDT_ENTRIES)
        return;
    idt[num].ist = ist & 0x7;
}

void idt_enable_ist(void)
{
    idt_set_ist(8, IST_DOUBLE_FAULT);
    idt_set_ist(2, IST_NMI);
    idt_set_ist(18, IST_MACHINE_CHECK);
}

struct idt_ptr *idt_get_ptr(void)
{
    return &idtp;
}

void idt_install(void)
{
    /* Переназначаем PIC */
    pic_remap(0x20, 0x28);

    idtp.limit = (uint16_t)(sizeof(idt) - 1);
    idtp.base = (uint64_t)&idt; /* 64-bit адрес */

    /* Массив указателей на stubs - удобно для цикла */
    static void (*stubs[32])() = {
        isr_stub_0, isr_stub_1, isr_stub_2, isr_stub_3,
        isr_stub_4, isr_stub_5, isr_stub_6, isr_stub_7,
        isr_stub_8, isr_stub_9, isr_stub_10, isr_stub_11,
        isr_stub_12, isr_stub_13, isr_stub_14, isr_stub_15,
        isr_stub_16, isr_stub_17, isr_stub_18, isr_stub_19,
        isr_stub_20, isr_stub_21, isr_stub_22, isr_stub_23,
        isr_stub_24, isr_stub_25, isr_stub_26, isr_stub_27,
        isr_stub_28, isr_stub_29, isr_stub_30, isr_stub_31};

    /* CPU exceptions */
    for (int i = 0; i < 32; ++i)
    {
        idt_set_gate(i, stubs[i], KERNEL_CODE_SEL, IDT_GATE_INT);
    }

    /* int3 и into доступны из ring 3 */
    idt_set_gate(3, isr_stub_3, KERNEL_CODE_SEL, IDT_GATE_SYSCALL);
    idt_set_gate(4, isr_stub_4, KERNEL_CODE_SEL, IDT_GATE_SYSCALL);

    /* IST включается в tss_load_for_cpu(0), после загрузки TSS */

    /* IRQ handlers (timer, keyboard) и системный вызов (DPL=3 -> 0xEE) */
    idt_set_gate(TIMER, isr32, KERNEL_CODE_SEL, IDT_GATE_INT);
    idt_set_gate(KEYBOARD, isr33, KERNEL_CODE_SEL, IDT_GATE_INT);
    idt_set_gate(SERIAL_IRQ3, isr_serial3, KERNEL_CODE_SEL, IDT_GATE_INT);
    idt_set_gate(SERIAL_IRQ4, isr_serial4, KERNEL_CODE_SEL, IDT_GATE_INT);
    idt_set_gate(MOUSE, isr44, KERNEL_CODE_SEL, IDT_GATE_INT);
    idt_set_gate(IDE_PRIMARY, isr_ide, KERNEL_CODE_SEL, IDT_GATE_INT);
    idt_set_gate(INTERRUPT, isr80, KERNEL_CODE_SEL, IDT_GATE_SYSCALL);
    idt_set_gate(LAPIC_TIMER_VECTOR, isr_lapic_timer, KERNEL_CODE_SEL, IDT_GATE_INT);
    idt_set_gate(LAPIC_IPI_TLB_SHOOTDOWN, isr_ipi_tlb, KERNEL_CODE_SEL, IDT_GATE_INT);
    idt_set_gate(LAPIC_IPI_HALT, isr_ipi_halt, KERNEL_CODE_SEL, IDT_GATE_INT);
    idt_set_gate(SCHED_YIELD_VECTOR, isr_yield, KERNEL_CODE_SEL, IDT_GATE_INT);

    /* Spurious-вектор LAPIC (0xFF) приходит на любое ядро, включая AP, и без
     * шлюза даёт #GP.*/
    idt_set_gate(0xFF, isr_spurious, KERNEL_CODE_SEL, IDT_GATE_INT);
    /* Spurious IRQ7/IRQ15 после remap PIC (master 0x20..0x27, slave 0x28..0x2F). */
    idt_set_gate(0x27, isr_spurious, KERNEL_CODE_SEL, IDT_GATE_INT);
    idt_set_gate(0x2F, isr_spurious, KERNEL_CODE_SEL, IDT_GATE_INT);

    /* Загружаем IDT через 64-bit asm-обёртку */
    lidt_load(&idtp);
}