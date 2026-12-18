#ifndef IDT_H
#define IDT_H
#include <stdint.h>

#define IDT_ENTRIES 256

#define TIMER 32
#define KEYBOARD 33
#define MOUSE 44
#define INTERRUPT 0x80
#define SCHED_YIELD_VECTOR 0x45 /* программное прерывание: отдать ядро планировщику */

/* COM-порты: IRQ3 — COM2/COM4, IRQ4 — COM1/COM3 */
#define SERIAL_IRQ3 0x23
#define SERIAL_IRQ4 0x24

/* IRQ14 (первичный IDE) */
#define IDE_PRIMARY 0x2E

/* Флаги селекторов и типов */
#define KERNEL_CODE_SEL 0x08
#define IDT_GATE_INT 0x8E     /* interrupt gate */
#define IDT_GATE_SYSCALL 0xEE /* syscall gate (DPL=3) */

/* 64-bit IDT entry */
struct __attribute__((packed)) idt_entry
{
    uint16_t offset_low;  /* bits 0..15 */
    uint16_t selector;    /* code segment selector */
    uint8_t ist;          /* IST (3 bits) + zero */
    uint8_t type_attr;    /* type and attributes */
    uint16_t offset_mid;  /* bits 16..31 */
    uint32_t offset_high; /* bits 32..63 */
    uint32_t zero;        /* reserved */
};

/* lidt pointer for 64-bit - 16-byte base */
struct __attribute__((packed)) idt_ptr
{
    uint16_t limit;
    uint64_t base;
};

void idt_set_gate(uint16_t num, void (*handler)(), uint16_t sel, uint8_t flags);
void idt_set_ist(uint16_t num, uint8_t ist);
/* #DF, NMI и #MC на IST-стеки (после загрузки TSS BSP) */
void idt_enable_ist(void);
void idt_install(void);

struct idt_ptr *idt_get_ptr(void);

/* 64-bit wrapper for lidt implemented in asm */
extern void lidt_load(struct idt_ptr *p);

#endif /* IDT_H */