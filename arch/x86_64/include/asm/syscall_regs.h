#ifndef X86_64_SYSCALL_REGS_H
#define X86_64_SYSCALL_REGS_H

#include <stdint.h>

/* Сохранённые регистры isr80 (первые 7 полей). */
struct syscall_regs
{
    uint64_t nr;   /* rax */
    uint64_t arg0; /* rdi */
    uint64_t arg1; /* rsi */
    uint64_t arg2; /* rdx */
    uint64_t arg3; /* r10 */
    uint64_t arg4; /* r8  */
    uint64_t arg5; /* r9  */
};

#endif /* X86_64_SYSCALL_REGS_H */
