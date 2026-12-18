#ifndef X86_64_MULTITASK_H
#define X86_64_MULTITASK_H

#include <asm/idt.h>
#include <stdint.h>
#include <stddef.h>

#define USER_CS ((uint64_t)0x18 | 3) /* 0x1B */
#define USER_SS ((uint64_t)0x20 | 3) /* 0x23 */
#define KERNEL_CS 0x08
#define KERNEL_SS 0x10

uint64_t *prepare_initial_stack(void (*entry)(void),
                                void *kstack_top,
                                void *user_stack_top,
                                int argc,
                                uintptr_t argv_ptr,
                                int user_mode);

void update_kernel_stack(uint64_t kstack_top);

void init_task_switching(void);

/* Вход в планировщик из кода ядра */
static inline void arch_sched_yield(void)
{
    __asm__ volatile("int %0" ::"i"(SCHED_YIELD_VECTOR) : "memory");
}

#endif