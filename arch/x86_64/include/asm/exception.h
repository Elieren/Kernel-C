#ifndef X86_64_EXCEPTION_H
#define X86_64_EXCEPTION_H

#include <stdint.h>

/* Коды завершения задачи, убитой исключением (-SIGxxx) */
#define EXIT_SIGILL (-4)   /* #UD */
#define EXIT_SIGTRAP (-5)  /* #DB, #BP */
#define EXIT_SIGBUS (-7)   /* #AC */
#define EXIT_SIGFPE (-8)   /* #DE, #MF, #XM, #NM */
#define EXIT_SIGSEGV (-11) /* остальные */

enum
{
    EXC_DE = 0,  /* Divide Error */
    EXC_DB = 1,  /* Debug */
    EXC_NMI = 2, /* Non-Maskable Interrupt */
    EXC_BP = 3,  /* Breakpoint */
    EXC_OF = 4,  /* Overflow */
    EXC_BR = 5,  /* BOUND Range Exceeded */
    EXC_UD = 6,  /* Invalid Opcode */
    EXC_NM = 7,  /* Device Not Available */
    EXC_DF = 8,  /* Double Fault */
    EXC_CSO = 9, /* Coprocessor Segment Overrun */
    EXC_TS = 10, /* Invalid TSS */
    EXC_NP = 11, /* Segment Not Present */
    EXC_SS = 12, /* Stack-Segment Fault */
    EXC_GP = 13, /* General Protection */
    EXC_PF = 14, /* Page Fault */
    EXC_MF = 16, /* x87 FPU Floating-Point Error */
    EXC_AC = 17, /* Alignment Check */
    EXC_MC = 18, /* Machine Check */
    EXC_XM = 19, /* SIMD Floating-Point Exception */
    EXC_VE = 20, /* Virtualization Exception */
    EXC_CP = 21, /* Control Protection Exception */
    EXC_HV = 28, /* Hypervisor Injection Exception */
    EXC_VC = 29, /* VMM Communication Exception */
    EXC_SX = 30, /* Security Exception */
};

/* Кадр isr_exception_common: порядок полей = порядку push в isr_stubs.asm */
typedef struct __attribute__((packed))
{
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rdi, rsi, rbp, rbx, rdx, rcx, rax;
    uint64_t vector;
    uint64_t error_code; /* 0, если CPU его не кладёт */
    uint64_t rip, cs, rflags, rsp, ss;
} exception_frame_t;

/* Кадр iretq, как его видит syscall_handler (не exception_frame_t). */
typedef struct
{
    uint64_t rip, cs, rflags, rsp, ss;
} syscall_iret_frame_t;

void exception_dispatch(exception_frame_t *frame);

/* RSP кадра возврата в ring 3 обязан быть каноническим user-адресом. */
static inline int user_rsp_ok(uint64_t rsp)
{
    return (rsp >> 47) == 0;
}

/* Аварийно завершить user-задачу при плохом кадре iretq (из asm, до swapgs). */
void user_bad_frame_exit(void);

#endif
