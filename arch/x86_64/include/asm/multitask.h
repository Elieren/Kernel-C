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

/* Кадр iretq для нового user-процесса; в user-память не пишет. */
uint64_t *prepare_initial_user_stack(uint64_t entry, void *kstack_top,
                                     uint64_t user_rsp, int argc,
                                     uint64_t argv_va);

/* Кадр для ребёнка при fork: gprs родителя, rax = 0. */
uint64_t *prepare_initial_stack_from_frame(const uint64_t *gprs,
                                           const void *frame,
                                           void *kstack_top);

/* Переписать кадр iretq под новый образ при exec. */
void patch_frame_for_exec(void *frame, uint64_t entry, uint64_t user_rsp);

void update_kernel_stack(uint64_t kstack_top);

void init_task_switching(void);

/* Проверка кадра задачи (RIP/CS/RSP), определение user-кадра и
   инициализация TSS ядра. */
int arch_task_frame_ok(const uint64_t *regs);
int arch_task_frame_is_user(const uint64_t *regs);
void arch_sched_cpu_init(void);

/* Вход в планировщик из кода ядра */
static inline void arch_sched_yield(void)
{
    __asm__ volatile("int %0" ::"i"(SCHED_YIELD_VECTOR) : "memory");
}

#endif