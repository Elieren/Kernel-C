#ifndef MULTITASK_H
#define MULTITASK_H

#include "mm/paging/paging.h"
#include "mm/layout.h"   /* PAGE_SIZE */
#include "mm/mm_struct.h"
#include <stdint.h>
#include <stddef.h>

#include <asm/multitask.h>
#include <asm/fpu.h>
#include "mm/uaccess/uaccess.h"
#include "fs/vfs/vfs.h"

#define KSTACK_SIZE (32 * 1024) /* дефолтный размер стека ядра задачи */
#define TASK_NAME_MAX 32

/* bounce-буфер файлового I/O, 64 КиБ на задачу; выделяется лениво */
#define TASK_IO_BUF_SIZE (64u * 1024u)

typedef enum
{
    TASK_RUNNING,
    TASK_READY,
    TASK_BLOCKED,
    TASK_ZOMBIE
} task_state_t;

struct task_wait_entry;

typedef struct task
{
    int pid;
    volatile int state;
    uint64_t *regs;
    void *kstack;
    size_t kstack_size;
    uint8_t kstack_guarded; /* 1 — стек из vmalloc_guarded (guard снизу)     */
    void *io_buf; /* bounce-буфер файлового I/O, лениво */
    int exit_code;
    int ppid;               /* кто создал задачу (для wait) */
    struct task *next;      /* кольцевой список задач */
    struct task *znext;     /* список зомби (отдельный указатель!) */
    /* адресное пространство задачи; у kernel-потоков NULL */
    mm_t *mm;
    char cwd[VFS_PATH_MAX]; /* абсолютный путь; "" — корень */
    char *name;
    /* Открытые файлы: разделяемые open file descriptions, refs в vfs_file_t; под g_sched_lock. */
    vfs_file_t *fds[VFS_MAX_FDS];
    /* Статусы вышедших детей (wait), защищены g_sched_lock. */
    struct task_wait_entry *wait_head;
    /* Запись о собственном выходе для родителя (protected g_sched_lock). */
    struct task_wait_entry *wait_self;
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

/* Верх стека ядра задачи (для guarded-стека — после guard-страницы). */
static inline uintptr_t task_kstack_top(const task_t *t)
{
    if (!t || !t->kstack)
        return 0;
    return (uintptr_t)t->kstack + (t->kstack_guarded ? PAGE_SIZE : 0) +
           t->kstack_size;
}


static inline mm_t *task_mm(const task_t *t)
{
    return t ? t->mm : NULL;
}

static inline uint64_t *task_pt_root(const task_t *t)
{
    return (t && t->mm) ? t->mm->pt_root : NULL;
}

typedef struct task_info
{
    int pid;
    int state;                // TASK_RUNNING, TASK_READY и т. д.
    char name[TASK_NAME_MAX]; // '\0'-терминированная копия имени
} task_info_t;

void scheduler_init(void);
/* теперь вместо pid передаём stack_size (0 = дефолт) */
task_t *task_create(void (*entry)(void), size_t stack_size, const char *name);
/* То же, но служебные флаги выставляются ДО вставки в кольцо (без гонки). */
task_t *task_create_ex(void (*entry)(void), size_t stack_size, const char *name,
                       uint8_t background, uint8_t unkillable);
int task_list(task_info_t *buf, size_t max);

/* Список процессов с VSZ/RSS/VMA. Возврат: число записей. */
int task_proc_list(proc_info_t *buf, size_t max);

/* Снимок VMA процесса pid (0 — текущего). Возврат: n или -1. */
int task_vma_snapshot(int pid, vma_info_t *buf, size_t max);
int task_stop(int pid);
void reap_zombies(void);
void schedule_from_isr(uint64_t *regs, uint64_t **out_regs_ptr);

task_t *get_current_task(void);
void task_exit(int exit_code);

/* bounce-буфер файлового I/O текущей задачи (лениво, 64 КиБ). */
void *task_io_buf(void);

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

/* Создать user-процесс из ELF. Возврат: pid или 0. */
uint64_t task_exec_elf(const void *file_data, size_t file_size,
                       char *const *argv, int argc, const char *name);

/* fork/exec/wait */

/* fork: клон текущей задачи; pid ребёнка или -1. */
long task_fork(const uint64_t *gprs, const void *frame);

/* exec: заменить mm и кадр iretq; 0 — mm_new передан задаче, -1 — отказ. */
struct syscall_regs;
int task_exec_replace(mm_t *mm_new, uint64_t entry, uint64_t user_rsp,
                      int argc, uint64_t argv_va,
                      struct syscall_regs *regs, void *frame);

/* wait: дождаться ребёнка, *code — его код выхода. */
long task_wait(int pid, int *code);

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