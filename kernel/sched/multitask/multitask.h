#ifndef MULTITASK_H
#define MULTITASK_H

#include "mm/paging/paging.h"
#include <stdint.h>
#include <stddef.h>

#include <asm/multitask.h>
#include <asm/fpu.h>
#include "mm/uaccess/uaccess.h"
#include "fs/vfs/vfs.h"

#define KSTACK_SIZE (32 * 1024) /* дефолтный размер стека ядра задачи */
#define TASK_NAME_MAX 32

typedef enum
{
    TASK_RUNNING,
    TASK_READY,
    TASK_BLOCKED,
    TASK_ZOMBIE
} task_state_t;

typedef struct task
{
    int pid;
    volatile int state;
    uint64_t *regs;
    void *kstack;
    size_t kstack_size;
    int exit_code;
    struct task *next;      /* кольцевой список задач */
    struct task *znext;     /* список зомби (отдельный указатель!) */
    void *user_mem;         // указатель на .user память
    size_t user_mem_size;   // размер .user памяти
    void *user_stack;       // отдельный, замапленный буфер под user-mode стек
    size_t user_stack_size; // его размер
    char cwd[VFS_PATH_MAX]; /* абсолютный путь; "" — корень */
    char *name;
    uint64_t *page_table;
    vfs_file_t fds[VFS_MAX_FDS];
    user_alloc_t user_allocs[USER_ALLOC_MAX];                       /* блоки из SYSCALL_MALLOC */
    uint8_t fpu_state[FPU_STATE_SIZE] __attribute__((aligned(16))); /* FXSAVE */

    int cpu;     /* на каком ядре задача исполняется (-1 = нигде) */
    int in_ring; /* 1 — задача входит в общее кольцо готовых задач */

    uint32_t kctl;      /* TASK_KCTL_*, только атомарно */
    uint8_t unkillable; /* системная задача: task_stop() её не трогает */
    uint8_t background; /* служебная задача: уступает остальным */
    uint8_t bg_skips;   /* сколько раз background-задачу пропустили в pick_next */
    uint8_t woken;      /* только что разбужена: планировщик берёт её вне очереди */
} task_t;

/* task_t.kctl: kill против syscall'а, который может заснуть в ядре */
#define TASK_KCTL_BUSY 1u /* задача в таком syscall'е: kill откладывается */
#define TASK_KCTL_KILL 2u /* kill отложен до выхода из syscall'а */
#define TASK_KCTL_DEAD 4u /* kill начат: в такой syscall входить нельзя */

typedef struct task_info
{
    int pid;
    int state;                // TASK_RUNNING, TASK_READY и т. д.
    char name[TASK_NAME_MAX]; // '\0'-терминированная копия имени
} task_info_t;

void scheduler_init(void);
/* теперь вместо pid передаём stack_size (0 = дефолт) */
task_t *task_create(void (*entry)(void), size_t stack_size, const char *name);
int task_list(task_info_t *buf, size_t max);
int task_stop(int pid);
void reap_zombies(void);
void schedule_from_isr(uint64_t *regs, uint64_t **out_regs_ptr);

task_t *get_current_task(void);
void task_exit(int exit_code);

/* Усыпить текущую задачу, если cond(arg) ложно. Пробуждения не теряются, но
 * бывают ложные: звать в цикле. Не под спинлоком и не под BKL. */
void task_sleep_unless(int (*cond)(void *arg), void *arg);
/* Разбудить спящую задачу (1 - спала). Без локов, можно из прерывания */
int task_wake(task_t *t);
/* Ожидание служебной задачи: уступить готовым задачам, иначе halt() */
void task_background_wait(void);
/* Ожидание прерывания: уступить готовым задачам или halt, звать в цикле */
void task_wait_irq(void);

/* Границы syscall'а, который может заснуть: kill откладывается до _end() */
void task_kill_defer_begin(void);
void task_kill_defer_end(void);

/* regions — права сегментов user_mem (W^X); при 0 user_mem остаётся у вызывающего */
uint64_t utask_create(void (*entry)(void),
                      size_t stack_size,
                      void *user_mem,
                      size_t user_mem_size,
                      int argc,
                      uintptr_t argv_ptr,
                      const char *name,
                      const user_region_t *regions,
                      size_t nregions);

int task_is_alive(int pid);

void task_set_foreground(int pid);
void task_kill_foreground(void);

void kill_all_tasks(void);
void emergency_terminate_all(void);

/* Регистрирует idle-задачу ядра (AP, до разрешения прерываний) */
void sched_adopt_idle(uint32_t cpu, task_t *idle);
/* idle-задача ядра (создаётся лениво) */
task_t *smp_idle_task(uint32_t cpu);
#include <asm/smp.h>

#endif