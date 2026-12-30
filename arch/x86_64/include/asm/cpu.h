#ifndef X86_64_CPU_H
#define X86_64_CPU_H

#include <stdint.h>
#include <stdbool.h>

#define CPUID_LEAF_BASIC 0x00000000u
#define CPUID_LEAF_FEATURES 0x00000001u
#define CPUID_LEAF_STRUCT_EXT 0x00000007u   /* CPUID.07H:0 */
#define CPUID_LEAF_EXT_BASIC 0x80000000u
#define CPUID_LEAF_EXT_FEATURES 0x80000001u

/* SMEP/SMAP: CPUID.07H:0:EBX */
#define CPUID_STRUCT_EBX_SMEP (1u << 7)
#define CPUID_STRUCT_EBX_SMAP (1u << 20)
#define CPUID_EXT_FEATURE_NX (1u << 20)      /* CPUID.80000001h:EDX[20] */
#define CPUID_EXT_FEATURE_PDPE1GB (1u << 26) /* CPUID.80000001h:EDX[26] */

#define IA32_EFER 0xC0000080u
#define EFER_NXE (1u << 11)

static inline void cpuid(uint32_t leaf, uint32_t subleaf,
                         uint32_t *eax, uint32_t *ebx,
                         uint32_t *ecx, uint32_t *edx)
{
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid"
                     : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                     : "a"(leaf), "c"(subleaf)
                     : "memory");
    *eax = a;
    *ebx = b;
    *ecx = c;
    *edx = d;
}

/* Лист 0x80000001 проверяется только после проверки максимальных листьев */
static inline bool cpu_has_nx(void)
{
    uint32_t eax, ebx, ecx, edx;

    cpuid(CPUID_LEAF_BASIC, 0, &eax, &ebx, &ecx, &edx);
    if (eax < CPUID_LEAF_FEATURES)
        return false;

    cpuid(CPUID_LEAF_EXT_BASIC, 0, &eax, &ebx, &ecx, &edx);
    if (eax < CPUID_LEAF_EXT_FEATURES)
        return false;

    cpuid(CPUID_LEAF_EXT_FEATURES, 0, &eax, &ebx, &ecx, &edx);
    return (edx & CPUID_EXT_FEATURE_NX) != 0;
}

/* 1 ГиБ страницы: CPUID.80000001h:EDX[26] */
static inline bool cpu_has_pdpe1gb(void)
{
    uint32_t eax, ebx, ecx, edx;

    cpuid(CPUID_LEAF_BASIC, 0, &eax, &ebx, &ecx, &edx);
    if (eax < CPUID_LEAF_FEATURES)
        return false;

    cpuid(CPUID_LEAF_EXT_BASIC, 0, &eax, &ebx, &ecx, &edx);
    if (eax < CPUID_LEAF_EXT_FEATURES)
        return false;

    cpuid(CPUID_LEAF_EXT_FEATURES, 0, &eax, &ebx, &ecx, &edx);
    return (edx & CPUID_EXT_FEATURE_PDPE1GB) != 0;
}

/* CPUID.07H:0:EBX; 0 если лист не поддерживается */
static inline uint32_t cpu_leaf7_ebx(void)
{
    uint32_t eax, ebx, ecx, edx;

    cpuid(CPUID_LEAF_BASIC, 0, &eax, &ebx, &ecx, &edx);
    if (eax < CPUID_LEAF_STRUCT_EXT)
        return 0;

    cpuid(CPUID_LEAF_STRUCT_EXT, 0, &eax, &ebx, &ecx, &edx);
    return ebx;
}

static inline bool cpu_has_smep(void)
{
    return (cpu_leaf7_ebx() & CPUID_STRUCT_EBX_SMEP) != 0;
}

static inline bool cpu_has_smap(void)
{
    return (cpu_leaf7_ebx() & CPUID_STRUCT_EBX_SMAP) != 0;
}

/* SMEP = CR4[20], SMAP = CR4[21] */
#define CR4_SMEP (1ULL << 20)
#define CR4_SMAP (1ULL << 21)

static inline uint64_t rdmsr(uint32_t msr)
{
    uint32_t lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}

static inline void wrmsr(uint32_t msr, uint64_t value)
{
    __asm__ volatile("wrmsr" ::"c"(msr), "a"((uint32_t)value), "d"((uint32_t)(value >> 32)) : "memory");
}

static inline uint64_t cpu_read_cr4(void)
{
    uint64_t v;
    __asm__ volatile("mov %%cr4, %0" : "=r"(v));
    return v;
}

static inline void cpu_write_cr4(uint64_t v)
{
    __asm__ volatile("mov %0, %%cr4" ::"r"(v) : "memory");
}

/* разрешить/запретить доступ ring-0 к user-страницам (SMAP) */
static inline void stac(void)
{
    __asm__ volatile("stac" ::: "memory");
}

static inline void clac(void)
{
    __asm__ volatile("clac" ::: "memory");
}

static inline bool cpu_efer_nxe_enabled(void)
{
    return (rdmsr(IA32_EFER) & EFER_NXE) != 0;
}

static inline void local_irq_enable(void)
{
    __asm__ volatile("sti" ::: "memory");
}

static inline void local_irq_disable(void)
{
    __asm__ volatile("cli" ::: "memory");
}

static inline void cpu_relax(void)
{
    __asm__ volatile("pause" ::: "memory");
}

static inline void halt(void)
{
    __asm__ volatile("hlt");
}

/* sti; hlt одним блоком: IRQ не потеряется между проверкой и hlt */
static inline void safe_halt(void)
{
    __asm__ volatile("sti; hlt" ::: "memory");
}

/* открыть на одну инструкцию окно для отложенных прерываний (IF=0 на выходе).
 * sti действует после следующей инструкции, поэтому nop обязателен. */
static inline void local_irq_window(void)
{
    __asm__ volatile("sti; nop; cli" ::: "memory");
}

static inline unsigned long save_flags(void)
{
    unsigned long flags;
    __asm__ volatile("pushfq; pop %0" : "=r"(flags)::"memory");
    return flags;
}

static inline void restore_flags(unsigned long flags)
{
    __asm__ volatile("push %0; popfq" ::"r"(flags) : "memory", "cc");
}

/* Разрешены ли прерывания (RFLAGS.IF) на текущем ядре. */
static inline bool arch_irqs_enabled(void)
{
    return (save_flags() & (1UL << 9)) != 0;
}

#endif