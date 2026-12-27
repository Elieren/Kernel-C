// multitask.c
// Вытесняемая мультизадачность для long mode (x86_64) с поддержкой SMP.
//
// Все задачи лежат в одном кольце (task_ring), у каждого ядра свой указатель
// на текущую задачу. Задача, занятая другим ядром, имеет task->cpu >= 0 и
// пропускается. Переключение идёт из обработчика прерывания (isr32 на BSP,
// isr_lapic_timer на AP, у каждого AP свой таймер LAPIC), критические секции
// защищены g_sched_lock.
#include "multitask.h"
#include "mm/malloc/malloc.h"
#include "mm/vmalloc/vmalloc.h"
#include "lib/string/string.h"
#include "lib/sync/spinlock/spinlock.h"
#include "kernel/syscall/syscall.h"
#include "fs/fat16/fs.h"
#include <stdint.h>
#include <stddef.h>
#include <asm/tss.h>
#include <asm/smp.h>
#include <asm/exception.h>
#include "kernel/panic/panic.h"
#include <asm/cpu.h>
#include "mm/paging/paging.h"
#include "mm/mmap.h"          /* mm_vma_snapshot */
#include "drivers/serial/serial.h"
#include "kernel/loader/elf_loader.h"           /* task_exec_elf */

#include <asm/smp.h>
#define SMP_TASK_CPUS SMP_MAX_CPUS

static spinlock_t g_sched_lock = SPINLOCK_INIT;

static task_t *task_ring = NULL; /* tail (последний элемент) */
static int next_pid = 1;

/* Текущая задача каждого ядра */
static task_t *g_current_cpu[SMP_TASK_CPUS];

/* Отложенное освобождение. После переключения A -> B ядро ещё исполняется на
 * стеке A (внутри обработчика прерывания). Если сразу сбросить A->cpu, другое
 * ядро возьмёт A и испортит этот стек. Поэтому A освобождается при следующем
 * входе в планировщик. */
static task_t *g_release_pending[SMP_TASK_CPUS];

/* Задача, с которой ядро ушло в последнем переключении (любого состояния):
 * до следующего входа в планировщик ядро ещё на её kstack, освобождать её нельзя. */
static task_t *g_prev_task[SMP_TASK_CPUS];
static uint64_t *g_idle_regs[SMP_TASK_CPUS];

static volatile int g_foreground_pid = 0;

/* Статическая init-задача, чтобы в ISR не вызывать malloc.
 * Стек нужен для расчёта TSS.rsp0. */
static uint8_t init_task_stack[16 * 1024] __attribute__((aligned(16)));
static task_t init_task;

/* Список зомби для отложенной очистки */
static task_t *zombie_list = NULL;

/* Статусы выхода детей для wait(); запись живёт до wait()/exit родителя, все поля под g_sched_lock. */
struct task_wait_entry
{
    struct task_wait_entry *next; /* список wait_head родителя */
    int pid;
    int code;
    int done;
    int refs;
};
typedef struct task_wait_entry wait_entry_t;

static void wait_entry_put_locked(wait_entry_t *e)
{
    if (!e)
        return;
    if (--e->refs <= 0)
        free(e);
}

/* Создать запись ребёнка и привязать к родителю. 1 — успех. */
static int wait_entry_attach_locked(task_t *child, task_t *parent)
{
    if (!child || !parent || parent->pid <= 0)
        return 1; /* у init/ядровых нет пользовательского wait() */

    wait_entry_t *e = (wait_entry_t *)malloc(sizeof(*e));
    if (!e)
        return 0;

    e->next = parent->wait_head;
    e->pid = child->pid;
    e->code = 0;
    e->done = 0;
    e->refs = 2; /* список родителя + child->wait_self */
    parent->wait_head = e;
    child->wait_self = e;
    return 1;
}

static void wait_complete_locked(task_t *t)
{
    if (!t || !t->wait_self)
        return;
    if (!t->wait_self->done)
    {
        t->wait_self->code = t->exit_code;
        t->wait_self->done = 1;
    }
}

/* Освободить ссылки задачи на записи wait (под g_sched_lock, перед free). */
static void wait_cleanup_task_locked(task_t *t)
{
    if (!t)
        return;

    wait_entry_t *self = t->wait_self;
    t->wait_self = NULL;
    wait_entry_put_locked(self);

    wait_entry_t *e = t->wait_head;
    t->wait_head = NULL;
    while (e)
    {
        wait_entry_t *next = e->next;
        e->next = NULL;
        wait_entry_put_locked(e);
        e = next;
    }
}

/* Найти запись ребёнка pid в списке родителя (под g_sched_lock). */
static wait_entry_t *wait_find_locked(task_t *parent, int pid)
{
    for (wait_entry_t *e = parent ? parent->wait_head : NULL; e; e = e->next)
        if (e->pid == pid)
            return e;
    return NULL;
}

/* Забрать готовый код (одноразово), удалив запись из списка родителя; под g_sched_lock. */
static int wait_take_exit_locked(task_t *parent, int pid, int *code)
{
    wait_entry_t **pp = parent ? &parent->wait_head : NULL;
    while (pp && *pp)
    {
        wait_entry_t *e = *pp;
        if (e->pid == pid && e->done)
        {
            *pp = e->next;
            e->next = NULL;
            if (code)
                *code = e->code;
            wait_entry_put_locked(e); /* отпустить ссылку списка родителя */
            return 1;
        }
        pp = &e->next;
    }
    return 0;
}

char *strdup(const char *s)
{
    size_t len = strlen(s) + 1; // +1 для '\0'
    char *dup = (char *)malloc(len);

    if (!dup)
        return NULL;

    memcpy(dup, s, len);
    return dup;
}

static inline uint32_t cur_cpu(void)
{
    return smp_cpu_index();
}

static inline task_t *current_task_of_cpu(uint32_t cpu)
{
    return (cpu < SMP_TASK_CPUS) ? g_current_cpu[cpu] : NULL;
}

/* Задача исполняется на каком-либо ядре или это хвост её переключения. Под g_sched_lock. */
static int task_on_any_cpu(const task_t *t)
{
    for (uint32_t i = 0, nc = smp_cpu_count(); i < nc && i < SMP_TASK_CPUS; i++)
        if (g_current_cpu[i] == t || g_prev_task[i] == t)
            return 1;
    return 0;
}

/* ----------------Scheduler init / create / pick_next -------------------- */
void scheduler_init(void)
{
    memset(&init_task, 0, sizeof(init_task));
    fpu_state_reset(init_task.fpu_state);
    init_task.pid = 0;
    init_task.state = TASK_RUNNING;
    init_task.name = "INIT";
    init_task.regs = NULL;
    init_task.kstack = NULL;
    init_task.kstack_size = 0;
    init_task.next = &init_task;
    init_task.mm = NULL;   /* kernel-поток: таблицы ядра */
    init_task.cpu = 0;

    task_ring = &init_task;
    for (uint32_t i = 0; i < SMP_TASK_CPUS; i++)
    {
        g_current_cpu[i] = NULL;
        g_idle_regs[i] = NULL;
    }
    next_pid = 1;

    /* TSS для всех ядер, AP загрузят свои при старте */
    for (uint32_t i = 0; i < MAX_TSS; i++)
        tss_init_cpu(i);
    tss_load_for_cpu(0);
}

/* Вставка в кольцо (под g_sched_lock) */
static void ring_insert(task_t *t)
{
    t->in_ring = 1;
    if (!task_ring)
    {
        task_ring = t;
        t->next = t;
        return;
    }
    t->next = task_ring->next;
    task_ring->next = t;
    task_ring = t;
}

/* Создаёт kernel-thread; служебные флаги ставятся до публикации в кольце. */
task_t *task_create_ex(void (*entry)(void), size_t stack_size, const char *name,
                       uint8_t background, uint8_t unkillable)
{
    unsigned long flags = spin_lock_irqsave(&g_sched_lock);

    if (!entry)
    {
        spin_unlock_irqrestore(&g_sched_lock, flags);
        panic("TASK_CREATE_NULL_ENTRY", false, true);
    }

    if (stack_size == 0)
        stack_size = KSTACK_SIZE;

    task_t *t = (task_t *)malloc(sizeof(task_t));
    if (!t)
    {
        spin_unlock_irqrestore(&g_sched_lock, flags);
        panic("TASK_ALLOCATION_FAILED", false, false);
    }

    /* Стек ядра: vmalloc_guarded, kstack — начало области. */
    void *kstack = vmalloc_guarded(stack_size);
    if (!kstack)
    {
        free(t);
        spin_unlock_irqrestore(&g_sched_lock, flags);
        panic("TASK_STACK_ALLOCATION_FAILED", false, false);
    }

    memset(t, 0, sizeof(*t));
    fpu_state_reset(t->fpu_state);
    t->pid = next_pid++;
    t->state = TASK_READY;
    t->kstack = kstack;
    t->kstack_size = stack_size;
    t->kstack_guarded = 1;
    t->exit_code = 0;
    t->next = NULL;
    t->name = strdup(name);
    t->mm = NULL;          /* kernel-поток: живёт в таблицах ядра */
    t->cpu = -1;
    t->background = background;
    t->unkillable = unkillable;

    void *kstack_top = (char *)task_kstack_top(t);
    t->regs = prepare_initial_stack(entry,
                                    kstack_top,
                                    kstack_top, /* kernel uses kstack */
                                    0,
                                    0,
                                    0); /* kernel mode */

    ring_insert(t);
    spin_unlock_irqrestore(&g_sched_lock, flags);
    return t;
}

task_t *task_create(void (*entry)(void), size_t stack_size, const char *name)
{
    return task_create_ex(entry, stack_size, name, 0, 0);
}

/* background-задача получает каждый N-й выбор, пока есть другая работа */
#define BACKGROUND_PERIOD 8

/* есть ли готовая задача, кроме служебных */
static int other_task_ready(void)
{
    int busy = 0;
    unsigned long flags = spin_lock_irqsave(&g_sched_lock);
    task_t *it = task_ring;
    do
    {
        if (it->state == TASK_READY && it->pid != 0 && !it->background &&
            (it->cpu < 0 || it->cpu == (int)cur_cpu())) /* вытесненная только что ещё числится за нами */
        {
            busy = 1;
            break;
        }
        it = it->next;
    } while (it != task_ring);
    spin_unlock_irqrestore(&g_sched_lock, flags);
    return busy;
}

void task_background_wait(void)
{
    if (other_task_ready())
        arch_sched_yield();
    else
        halt();
}

/* уступить готовым задачам или halt до прерывания (sti;hlt без потери wakeup) */
void task_wait_irq(void)
{
    unsigned long flags = save_flags();
    local_irq_disable();

    if (other_task_ready())
        arch_sched_yield();
    else
        safe_halt();

    restore_flags(flags);
}

/* Выбор следующей READY задачи (round-robin), под g_sched_lock.
 * Idle-задачи в кольцо не входят; сначала ищем реальную задачу (pid != 0),
 * иначе остаёмся на текущем idle. */
static task_t *pick_next(uint32_t cpu)
{
    if (!task_ring)
        return NULL;

    task_t *cur = current_task_of_cpu(cpu);
    /* Если текущая задача — idle (не в кольце), начинаем со смещения по номеру
     * ядра, иначе BSP всегда забирал бы первую задачу, а остальные простаивали. */
    task_t *start;
    if (cur && cur->in_ring)
    {
        start = cur->next;
    }
    else
    {
        start = task_ring->next;
        for (uint32_t k = 0; k < cpu && start->next != task_ring->next; k++)
            start = start->next;
    }
    task_t *it;

    /* проход 0: разбуженные, вне очереди (один раз за пробуждение) */
    it = start;
    do
    {
        if (it->state == TASK_READY && it->pid != 0 && (it->cpu < 0 || it->cpu == (int)cpu) &&
            __atomic_exchange_n(&it->woken, 0, __ATOMIC_ACQ_REL))
            return it;
        it = it->next;
    } while (it != start);

    /* проход 1: реальные задачи; background реже остальных */
    task_t *bg = NULL;
    it = start;
    do
    {
        int runnable = (it->state == TASK_READY || it->state == TASK_RUNNING);
        if (runnable && it->pid != 0)
        {
            /* пропускаем задачи, занятые другим ядром */
            if (it == cur || it->cpu < 0 || it->cpu == (int)cpu)
            {
                if (!it->background || ++it->bg_skips >= BACKGROUND_PERIOD)
                {
                    it->bg_skips = 0;
                    return it;
                }
                if (!bg)
                    bg = it;
            }
        }
        it = it->next;
    } while (it != start);

    if (bg)
    {
        bg->bg_skips = 0;
        return bg;
    }

    /* проход 2: остаёмся на idle */
    if (cur && (cur->state == TASK_RUNNING || cur->state == TASK_READY))
        return cur;

    /* Текущая задача убита, а готовых нет: уходим на idle этого ядра. Иначе она
     * продолжит исполняться, не будет удалена и не освободит свои файлы. */
    task_t *idle = smp_idle_task(cpu);
    return idle ? idle : &init_task;
}

static void add_to_zombie_list(task_t *t);

void schedule_from_isr(uint64_t *regs, uint64_t **out_regs_ptr)
{
    if (!regs)
    {
        panic("SCHEDULER_NULL_REGS", true, false);
    }

    uint32_t cpu = cur_cpu();
    if (cpu >= SMP_TASK_CPUS)
        cpu = 0;

    /* держатель BKL вытеснять нельзя: остальные ядра зависнут */
    if (preempt_count() > 0 && g_current_cpu[cpu])
    {
        *out_regs_ptr = regs;
        return;
    }

    unsigned long flags = spin_lock_irqsave(&g_sched_lock);

    /* мы уже на другом стеке: прежнюю задачу можно отдавать другим ядрам
     * (спящую тоже, иначе после task_wake() она осталась бы за этим ядром) */
    if (g_release_pending[cpu])
    {
        if (g_release_pending[cpu]->state != TASK_ZOMBIE)
            g_release_pending[cpu]->cpu = -1;
        g_release_pending[cpu] = NULL;
    }
    g_prev_task[cpu] = NULL; /* мы уже не на её стеке */

    task_t *cur = g_current_cpu[cpu];

    if (!cur)
    {
        /* первое прерывание на ядре: текущий контекст становится idle-задачей */
        init_task.kstack = init_task_stack;
        init_task.kstack_size = sizeof(init_task_stack);
        init_task.regs = regs;
        init_task.state = TASK_RUNNING;
        {
            extern task_t *smp_idle_task(uint32_t cpu);
            task_t *idle = smp_idle_task(cpu);
            if (idle)
            {
                idle->regs = regs;
                idle->state = TASK_RUNNING;
                idle->cpu = (int)cpu;
                g_current_cpu[cpu] = idle;
            }
            else
            {
                g_current_cpu[cpu] = &init_task;
            }
        }
        cur = g_current_cpu[cpu];
    }
    else
    {
        cur->regs = regs;
        if (cur->state == TASK_RUNNING)
            cur->state = TASK_READY;
    }

    task_t *next = pick_next(cpu);

    if (!next)
    {
        /* нет готовых задач — остаёмся на idle */
        if (cur->state == TASK_RUNNING || cur->state == TASK_READY)
            cur->state = TASK_RUNNING;
        *out_regs_ptr = cur->regs;
        update_kernel_stack(task_kstack_top(cur));
        spin_unlock_irqrestore(&g_sched_lock, flags);
        return;
    }

    if (next == cur)
    {
        *out_regs_ptr = cur->regs;
        cur->state = TASK_RUNNING;
        cur->cpu = (int)cpu;
        update_kernel_stack(task_kstack_top(cur));
        mm_switch(cur->mm);
        spin_unlock_irqrestore(&g_sched_lock, flags);
        return;
    }

    /* Нельзя возвращаться в user-режим без page table: проверяем до изменения
     * состояния. Такую задачу не выбираем, ядро остаётся на текущем контексте. */
    {
        uint64_t cs = next->regs ? next->regs[18] : 0;
        uint64_t rip = next->regs ? next->regs[17] : 0;
        uint64_t ursp = next->regs ? next->regs[20] : 0;
        /* ядро и user-образы лежат выше 1 MiB; RIP ниже — мусор (iretq уйдёт на 0x3) */
        int bad_rip = (rip < 0x100000ULL);
        int bad_user_rsp = ((cs & 3) == 3) && !user_rsp_ok(ursp);
        int bad_frame = (!next->regs) || (cs != 0x08 && cs != 0x1B) || bad_rip ||
                        bad_user_rsp;
        int user_no_pt = ((cs & 3) == 3) && !task_pml4(next);
        if (bad_frame || user_no_pt)
        {
            /* задачу с битым кадром нельзя запускать: помечаем зомби, её освободит
             * reap_zombies() (так же делает Ctrl+C). exit_code -3 = битый кадр. */
            char nm[TASK_NAME_MAX];
            strncpy(nm, next->name ? next->name : "(noname)", sizeof(nm) - 1);
            nm[sizeof(nm) - 1] = '\0';

            next->exit_code = -3;
            next->state = TASK_ZOMBIE;
            add_to_zombie_list(next);

            if (cur && cur->state == TASK_READY)
                cur->state = TASK_RUNNING;
            *out_regs_ptr = cur ? cur->regs : regs;
            spin_unlock_irqrestore(&g_sched_lock, flags);

            serial_write_string(1, "[sched] bad task frame, killing: ");
            serial_write_string(1, nm);
            serial_write_string(1, "\n");
            return;
        }
    }

    fpu_save(cur->fpu_state);

    /* idle-задачи в кольцо не входят, поэтому им cpu не сбрасываем:
     * иначе другое ядро выберет чужой idle */
    /* освобождение отложено, см. g_release_pending */
    int cur_state = cur->state; /* task_wake() может сменить BLOCKED на READY */
    if (cur != &init_task && cur->pid != 0 &&
        (cur_state == TASK_READY || cur_state == TASK_BLOCKED))
        g_release_pending[cpu] = cur;
    if (cur != &init_task && cur->pid != 0)
        g_prev_task[cpu] = cur;

    g_current_cpu[cpu] = next;
    next->state = TASK_RUNNING;
    next->cpu = (int)cpu;
    *out_regs_ptr = next->regs;
    update_kernel_stack(task_kstack_top(next));

    /* deactivate -> switch -> activate под g_sched_lock. */
    int mm_changed = (cur->mm != next->mm);

    if (mm_changed)
        mm_deactivate(cur->mm);

    mm_switch(next->mm);

    if (mm_changed)
        mm_activate(next->mm);
    fpu_restore(next->fpu_state);

    spin_unlock_irqrestore(&g_sched_lock, flags);
}

task_t *get_current_task(void)
{
    /* IF=0: задача не должна мигрировать между cur_cpu() и g_current_cpu[] */
    unsigned long flags = save_flags();
    local_irq_disable();
    uint32_t cpu = cur_cpu();
    task_t *t = (cpu < SMP_TASK_CPUS && g_current_cpu[cpu]) ? g_current_cpu[cpu] : &init_task;
    restore_flags(flags);
    return t;
}

/* ---------------- Сон/пробуждение -------------------- */

static int state_cas(task_t *t, int from, int to)
{
    return __atomic_compare_exchange_n(&t->state, &from, to, false,
                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

void task_sleep_unless(int (*cond)(void *arg), void *arg)
{
    unsigned long flags = save_flags();
    local_irq_disable();

    task_t *cur = get_current_task();
    state_cas(cur, TASK_RUNNING, TASK_BLOCKED);
    if (!cond(arg))
        arch_sched_yield();

    /* не уснули или разбужены ещё до переключения */
    if (!state_cas(cur, TASK_BLOCKED, TASK_RUNNING))
        state_cas(cur, TASK_READY, TASK_RUNNING);

    restore_flags(flags);
}

int task_wake(task_t *t)
{
    if (!state_cas(t, TASK_BLOCKED, TASK_READY))
        return 0;
    __atomic_store_n(&t->woken, 1, __ATOMIC_RELEASE);
    return 1;
}

/* ---------------- Отложенный kill -------------------- */

/* 1 - можно убивать сейчас; 0 - задача в спящем syscall'е, kill отложен */
static int task_claim_kill(task_t *t)
{
    uint32_t v = __atomic_load_n(&t->kctl, __ATOMIC_SEQ_CST);
    for (;;)
    {
        uint32_t next = v | ((v & TASK_KCTL_BUSY) ? TASK_KCTL_KILL : TASK_KCTL_DEAD);
        if (__atomic_compare_exchange_n(&t->kctl, &v, next, false,
                                        __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            return !(next & TASK_KCTL_BUSY);
    }
}

void task_kill_defer_begin(void)
{
    uint32_t idle = 0;
    if (__atomic_compare_exchange_n(&get_current_task()->kctl, &idle, TASK_KCTL_BUSY, false,
                                    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
        return;

    /* уже убивают с другого ядра: в ФС не входим */
    for (;;)
    {
        local_irq_enable();
        halt();
    }
}

void task_kill_defer_end(void)
{
    uint32_t v = __atomic_exchange_n(&get_current_task()->kctl, 0, __ATOMIC_SEQ_CST);
    if (v & TASK_KCTL_KILL)
        task_exit(-2);
}

static void add_to_zombie_list(task_t *t)
{
    if (!t)
        return;

    /* Не добавляем дважды: иначе список замкнётся в цикл и задача будет
       освобождена повторно (например, Ctrl+C и task_exit почти одновременно). */
    for (task_t *z = zombie_list; z; z = z->znext)
    {
        if (z == t)
            return;
    }

    t->znext = zombie_list;
    zombie_list = t;

    /* Код выхода — в запись wait() в единственной точке. */
    wait_complete_locked(t);
}

static int unlink_from_ring(task_t *t)
{
    if (!task_ring || !t)
        return -1;

    if (task_ring->next == task_ring)
    {
        if (task_ring == t)
        {
            if (&init_task == t)
                return -1;
            task_ring = &init_task;
            init_task.next = &init_task;
            return 0;
        }
        return -1;
    }

    task_t *prev = task_ring;
    task_t *it = task_ring->next;
    do
    {
        if (it == t)
        {
            prev->next = it->next;
            if (task_ring == it)
                task_ring = prev;
            it->in_ring = 0;
            return 0;
        }
        prev = it;
        it = it->next;
    } while (it != task_ring->next);

    return -1;
}

static void free_task_resources(task_t *t)
{
    if (!t || t == &init_task)
        return;

    wait_cleanup_task_locked(t);


    vfs_close_all(t);

    if (t->kstack)
        free(t->kstack);

    if (t->io_buf)
    {
        free(t->io_buf);
        t->io_buf = NULL;
    }

    if (t->name)
    { // Освобождаем память, выделенную для имени
        free(t->name);
        t->name = NULL;
    }

    /* mm_unref может взять mm_lock/pmm/tlb под g_sched_lock. */
    if (t->mm)
    {
        mm_unref(t->mm);
        t->mm = NULL;
    }

    free(t);
}

void reap_zombies(void)
{
    unsigned long flags = spin_lock_irqsave(&g_sched_lock);

    task_t *z = zombie_list;
    zombie_list = NULL;
    task_t *deferred = NULL;

    while (z)
    {
        task_t *next_z = z->znext;

        /* задача может исполняться на любом ядре — освободим позже */
        int busy = task_on_any_cpu(z);

        if (busy)
        {
            z->znext = deferred;
            deferred = z;
        }
        else
        {
            unlink_from_ring(z);
            free_task_resources(z);
        }
        z = next_z;
    }
    zombie_list = deferred;

    spin_unlock_irqrestore(&g_sched_lock, flags);
}

/* bounce-буфер файлового I/O задачи (лениво, 64 КиБ). */
void *task_io_buf(void)
{
    task_t *cur = get_current_task();
    if (!cur)
        return NULL;
    if (!cur->io_buf)
        cur->io_buf = vmalloc(TASK_IO_BUF_SIZE); /* 64 КиБ из vmalloc */
    return cur->io_buf;
}

int task_list(task_info_t *buf, size_t max)
{
    unsigned long flags = spin_lock_irqsave(&g_sched_lock);
    if (!task_ring)
    {
        spin_unlock_irqrestore(&g_sched_lock, flags);
        return 0;
    }

    int count = 0;
    task_t *it = task_ring->next;
    do
    {
        if (count >= (int)max)
            break;
        buf[count].pid = it->pid;
        buf[count].state = it->state;

        /* Копируем имя в массив внутри структуры: без malloc,
           без указателей на кучу ядра и без последующего free(). */
        if (it->name)
            strncpy(buf[count].name, it->name, TASK_NAME_MAX - 1);
        else
            buf[count].name[0] = '\0';
        buf[count].name[TASK_NAME_MAX - 1] = '\0';

        count++;
        it = it->next;
    } while (it != task_ring->next);

    spin_unlock_irqrestore(&g_sched_lock, flags);
    return count;
}

int task_proc_list(proc_info_t *buf, size_t max)
{
    unsigned long flags = spin_lock_irqsave(&g_sched_lock);
    if (!task_ring)
    {
        spin_unlock_irqrestore(&g_sched_lock, flags);
        return 0;
    }

    int count = 0;
    task_t *it = task_ring->next;
    do
    {
        if (count >= (int)max)
            break;

        buf[count].pid = (uint32_t)it->pid;
        buf[count].vsz = 0;
        buf[count].rss = 0;
        buf[count].vma_count = 0;
        buf[count].pad = 0;

        if (it->name)
            strncpy(buf[count].name, it->name, 15);
        else
            buf[count].name[0] = '\0';
        buf[count].name[15] = '\0';

        mm_t *mm = it->mm;
        if (mm)
        {
            mm_lock();
            buf[count].vsz = mm->vsz_bytes;
            buf[count].rss = mm->rss_pages << 12;
            buf[count].vma_count = mm->nr_vma;
            mm_unlock();
        }

        count++;
        it = it->next;
    } while (it != task_ring->next);

    spin_unlock_irqrestore(&g_sched_lock, flags);
    return count;
}

static int current_task_may_control(const task_t *target);

/* Снимок VMA процесса pid (0 — текущего). Возврат: n или -1. */
int task_vma_snapshot(int pid, vma_info_t *buf, size_t max)
{
    if (!buf || max == 0)
        return -1;

    if (pid == 0)
        return mm_vma_snapshot(task_mm(get_current_task()), buf, max);

    unsigned long flags = spin_lock_irqsave(&g_sched_lock);
    if (!task_ring)
    {
        spin_unlock_irqrestore(&g_sched_lock, flags);
        return -1;
    }

    mm_t *mm = NULL;
    task_t *it = task_ring->next;
    do
    {
        if (it->pid == pid)
        {
            if (current_task_may_control(it))
                mm = it->mm;
            break;
        }
        it = it->next;
    } while (it != task_ring->next);

    int rc = mm ? mm_vma_snapshot(mm, buf, max) : -1;
    spin_unlock_irqrestore(&g_sched_lock, flags);
    return rc;
}

/* Текущая задача вправе управлять только собой и своими детьми. */
static int current_task_may_control(const task_t *target)
{
    task_t *cur = get_current_task();
    if (!cur || !target)
        return 0;
    if (target == cur)
        return 1;
    if (target->ppid != cur->pid)
        return 0;
    if (target->mm == NULL)
        return 0;                  /* kernel-потоки не пользовательские */
    return 1;
}

int task_stop(int pid)
{
    if (pid == 0)
        return -1;

    reap_zombies();

    unsigned long flags = spin_lock_irqsave(&g_sched_lock);
    if (!task_ring)
    {
        spin_unlock_irqrestore(&g_sched_lock, flags);
        return -1;
    }

    task_t *it = task_ring->next;
    task_t *found = NULL;
    do
    {
        if (it->pid == pid)
        {
            found = it;
            break;
        }
        it = it->next;
    } while (it != task_ring->next);

    if (!found)
    {
        spin_unlock_irqrestore(&g_sched_lock, flags);
        return -1;
    }

    if (found->unkillable)
    {
        spin_unlock_irqrestore(&g_sched_lock, flags);
        return -1;
    }

    if (found == get_current_task())
    {
        found->state = TASK_ZOMBIE;
        found->exit_code = -2;
        add_to_zombie_list(found);
        vfs_close_all(found);
        unlink_from_ring(found);
        spin_unlock_irqrestore(&g_sched_lock, flags);
        for (;;)
        {
            local_irq_enable();
            halt();
        }
    }

    /* Чужие задачи и kernel-потоки не останавливаем: только свои дети
       (и init pid 0 — для своих). */
    if (!current_task_may_control(found))
    {
        spin_unlock_irqrestore(&g_sched_lock, flags);
        return -1;
    }

    /* Зомби уже стоит в zombie_list — его освободит reap_zombies().
       Освободить здесь значило бы освободить дважды. */
    if (found->state == TASK_ZOMBIE)
    {
        spin_unlock_irqrestore(&g_sched_lock, flags);
        return 0;
    }

    /* ждёт ответа ФС: стек и буферы нужны fsd, задача завершится сама */
    if (!task_claim_kill(found))
    {
        spin_unlock_irqrestore(&g_sched_lock, flags);
        return 0;
    }

    /* Задача исполняется на другом ядре: её page_table и kstack активны.
     * Освободит reap_zombies(), когда она уйдёт со всех ядер. */
    int busy = task_on_any_cpu(found);

    if (busy)
    {
        found->state = TASK_ZOMBIE;
        found->exit_code = -2;
        add_to_zombie_list(found);
        unlink_from_ring(found);
        spin_unlock_irqrestore(&g_sched_lock, flags);
        return 0;
    }

    unlink_from_ring(found);
    found->exit_code = -2;
    wait_complete_locked(found); /* мимо zombie_list: отмечаем сами */
    free_task_resources(found);
    spin_unlock_irqrestore(&g_sched_lock, flags);
    return 0;
}

void task_exit(int exit_code)
{
    reap_zombies();

    unsigned long flags = spin_lock_irqsave(&g_sched_lock);
    task_t *cur = get_current_task();
    if (!cur || cur == &init_task)
    {
        spin_unlock_irqrestore(&g_sched_lock, flags);
        return;
    }

    vfs_close_all(cur); /* закрыть fds сразу; последняя ссылка снимет claim */
    cur->exit_code = exit_code;
    cur->state = TASK_ZOMBIE;
    add_to_zombie_list(cur);
    unlink_from_ring(cur);
    spin_unlock_irqrestore(&g_sched_lock, flags);

    for (;;)
    {
        local_irq_enable();
        halt();
    }
}

/* Создать user-процесс из ELF. Возврат: pid или 0. */
uint64_t task_exec_elf(const void *file_data, size_t file_size,
                       char *const *argv, int argc, const char *name)
{
    if (!file_data || file_size == 0)
        return 0;

    unsigned long flags = spin_lock_irqsave(&g_sched_lock);

    mm_t *mm = mm_create();
    if (!mm)
    {
        spin_unlock_irqrestore(&g_sched_lock, flags);
        return 0;
    }

    elf_mm_image_t img;
    int rc = elf_load_into_mm(mm, file_data, file_size, &img);
    if (rc != ELF_LOAD_OK)
    {
        mm_unref(mm);
        spin_unlock_irqrestore(&g_sched_lock, flags);
        return 0;
    }

    elf_stack_t stk;
    rc = elf_load_stack(mm, argv, argc, &stk);
    if (rc != ELF_LOAD_OK)
    {
        mm_unref(mm);
        spin_unlock_irqrestore(&g_sched_lock, flags);
        return 0;
    }

    task_t *t = (task_t *)malloc(sizeof(task_t));
    if (!t)
    {
        mm_unref(mm);
        spin_unlock_irqrestore(&g_sched_lock, flags);
        return 0;
    }

    void *kstack = vmalloc_guarded(KSTACK_SIZE);   /* guard снизу */
    if (!kstack)
    {
        free(t);
        mm_unref(mm);
        spin_unlock_irqrestore(&g_sched_lock, flags);
        return 0;
    }

    memset(t, 0, sizeof(*t));
    fpu_state_reset(t->fpu_state);
    t->pid = next_pid++;
    t->state = TASK_READY;
    t->kstack = kstack;
    t->kstack_size = KSTACK_SIZE;
    t->kstack_guarded = 1;
    t->name = strdup(name ? name : "?");
    if (!t->name)
    {
        free(kstack);
        free(t);
        mm_unref(mm);
        spin_unlock_irqrestore(&g_sched_lock, flags);
        return 0;
    }
    t->cpu = -1;
    t->mm = mm;

    mm->brk_start = img.brk_start;
    mm->brk_end = img.brk_start;
    mm->mmap_base = MMAP_BASE_DEFAULT;


    t->regs = prepare_initial_user_stack(img.entry, (void *)task_kstack_top(t),
                                         stk.rsp, argc, stk.argv_va);
    t->exit_code = 0;


    task_t *parent = get_current_task();
    memcpy(t->cwd, parent->cwd, sizeof(t->cwd));
    t->ppid = parent->pid;
    if (vfs_init_stdio(t) != VFS_OK)
    {
        free(t->name);
        free(kstack);
        free(t);
        mm_unref(mm);
        spin_unlock_irqrestore(&g_sched_lock, flags);
        return 0;
    }
    if (!wait_entry_attach_locked(t, parent))
    {
        vfs_close_all(t);
        free(t->name);
        free(kstack);
        free(t);
        mm_unref(mm);
        spin_unlock_irqrestore(&g_sched_lock, flags);
        return 0;
    }

    ring_insert(t);

    int pid = t->pid;
    spin_unlock_irqrestore(&g_sched_lock, flags);

    return (uint64_t)pid;
}



long task_fork(const uint64_t *gprs, const void *frame)
{
    task_t *parent = get_current_task();
    if (!parent || !parent->mm)
        return -1;                         /* kernel-поток не форкается */

    mm_lock();
    mm_t *child_mm = mm_dup(parent->mm);
    mm_unlock();
    if (!child_mm)
        return -1;

    task_t *c = (task_t *)malloc(sizeof(task_t));
    if (!c)
    {
        mm_unref(child_mm);
        return -1;
    }

    void *kstack = vmalloc_guarded(KSTACK_SIZE);   /* guard снизу */
    if (!kstack)
    {
        free(c);
        mm_unref(child_mm);
        return -1;
    }

    memset(c, 0, sizeof(*c));

    fpu_save(c->fpu_state);
    c->state = TASK_READY;
    c->kstack = kstack;
    c->kstack_size = KSTACK_SIZE;
    c->kstack_guarded = 1;
    c->mm = child_mm;
    c->cpu = -1;
    c->name = strdup(parent->name ? parent->name : "fork");
    if (!c->name)
    {
        free(kstack);
        free(c);
        mm_unref(child_mm);
        return -1;
    }

    memcpy(c->cwd, parent->cwd, sizeof(c->cwd));

    c->regs = prepare_initial_stack_from_frame(gprs, frame,
                                               (void *)task_kstack_top(c));


    unsigned long flags = spin_lock_irqsave(&g_sched_lock);
    c->pid = next_pid++;
    c->ppid = parent->pid;
    for (int fd = 0; fd < VFS_MAX_FDS; fd++)
    {
        vfs_file_t *f = parent->fds[fd];
        if (f)
        {
            vfs_file_ref(f);
            c->fds[fd] = f;
        }
    }
    if (!wait_entry_attach_locked(c, parent))
    {
        spin_unlock_irqrestore(&g_sched_lock, flags);
        vfs_close_all(c); /* ссылки родителя ещё держат описания */
        free(c->name);
        free(kstack);
        free(c);
        mm_unref(child_mm);
        return -1;
    }
    int pid = c->pid;
    ring_insert(c);
    spin_unlock_irqrestore(&g_sched_lock, flags);

    return (long)pid;
}

/* Жива ли задача pid, созданная не ppid. Вышедшей в кольце уже нет — тогда 0:
   чужой код выхода не лежит в wait_head() текущей задачи. Один захват лока,
   поэтому выход своего ребёнка между проверками не теряет статус. */
static int task_is_foreign(int pid, int ppid)
{
    int foreign = 0;
    unsigned long flags = spin_lock_irqsave(&g_sched_lock);

    if (task_ring)
    {
        task_t *it = task_ring->next;
        do
        {
            if (it->pid == pid)
            {
                foreign = it->ppid != ppid;
                break;
            }
            it = it->next;
        } while (it != task_ring->next);
    }

    spin_unlock_irqrestore(&g_sched_lock, flags);
    return foreign;
}


long task_wait(int pid, int *code)
{
    if (pid <= 0)
        return -1;

    task_t *cur = get_current_task();
    if (!cur)
        return -1;
    if (task_is_foreign(pid, cur->pid))
        return -1;                       /* чужую задачу не ждём */

    for (;;)
    {
        reap_zombies();                  /* освободить зомби (и его mm) */

        unsigned long flags = spin_lock_irqsave(&g_sched_lock);
        wait_entry_t *e = wait_find_locked(cur, pid);
        if (!e)
        {
            spin_unlock_irqrestore(&g_sched_lock, flags);
            return -1;                   /* не наш ребёнок / уже забрали */
        }
        if (e->done)
        {
            int c = 0;
            int got = wait_take_exit_locked(cur, pid, &c);
            spin_unlock_irqrestore(&g_sched_lock, flags);
            if (!got)
            {
                return -1;
            }
            if (code)
                *code = c;
            return (long)pid;
        }
        spin_unlock_irqrestore(&g_sched_lock, flags);

        /* нас убивают (task_stop/Ctrl+C отложен до выхода из syscall'а):
           не ждать ребёнка, иначе задачу нельзя убить, пока он жив */
        if (__atomic_load_n(&cur->kctl, __ATOMIC_SEQ_CST) & TASK_KCTL_KILL)
            return -1;                   /* task_kill_defer_end() завершит */
        task_wait_irq();                 /* уступить CPU до прерывания */
    }
}


int task_exec_replace(mm_t *mm_new, uint64_t entry, uint64_t user_rsp,
                      int argc, uint64_t argv_va,
                      struct syscall_regs *regs, void *frame)
{
    task_t *cur = get_current_task();
    if (!cur || !mm_new)
        return -1;


    vfs_file_t *new_stdio[3];
    if (vfs_stdio_alloc(new_stdio) != VFS_OK)
        return -1;

    mm_t *old = cur->mm;



    unsigned long flags = spin_lock_irqsave(&g_sched_lock);
    cur->mm = mm_new;
    spin_unlock_irqrestore(&g_sched_lock, flags);
    if (old && old != mm_new)
        mm_deactivate(old);
    mm_switch(mm_new);
    mm_activate(mm_new);


    patch_frame_for_exec(frame, entry, user_rsp);
    if (regs)
    {
        regs->rdi = (uint64_t)argc;
        regs->rsi = argv_va;
    }

    if (old && old != mm_new)
        mm_unref(old);

    /* Закрыть файлы старого образа (все слоты, включая 3..15) и открыть
       stdio заново; последняя ссылка снимает claim атомарно внутри put. */
    vfs_close_all(cur);
    vfs_stdio_install(cur, new_stdio); /* cwd сохраняется: exec не меняет cwd */
    return 0;
}

int task_is_alive(int pid)
{
    if (pid < 0)
        return 0;

    if (pid == 0)
        return 1;

    reap_zombies();

    unsigned long flags = spin_lock_irqsave(&g_sched_lock);
    if (!task_ring)
    {
        spin_unlock_irqrestore(&g_sched_lock, flags);
        return 0;
    }

    task_t *it = task_ring->next;
    do
    {
        if (it->pid == pid)
        {
            int alive = (it->state != TASK_ZOMBIE);
            spin_unlock_irqrestore(&g_sched_lock, flags);
            return alive;
        }
        it = it->next;
    } while (it != task_ring->next);

    spin_unlock_irqrestore(&g_sched_lock, flags);
    return 0;
}

void task_set_foreground(int pid)
{
    if (pid <= 0)
    {
        g_foreground_pid = 0;
        return;
    }

    unsigned long flags = spin_lock_irqsave(&g_sched_lock);
    if (task_ring)
    {
        task_t *it = task_ring->next;
        do
        {
            if (it->pid == pid)
            {
                /* Только своя user-задача: нельзя назначить Ctrl+C чужому
                   процессу или системному kernel-потоку. */
                if (current_task_may_control(it))
                    g_foreground_pid = pid;
                break;
            }
            it = it->next;
        } while (it != task_ring->next);
    }
    spin_unlock_irqrestore(&g_sched_lock, flags);
}

void task_kill_foreground(void)
{
    int fpid = g_foreground_pid;
    if (fpid <= 0)
        return; /* нет foreground-процесса — ничего не делаем */

    unsigned long flags = spin_lock_irqsave(&g_sched_lock);

    if (task_ring)
    {
        task_t *it = task_ring->next;
        do
        {
            if (it->pid == fpid && it->state != TASK_ZOMBIE &&
                !it->unkillable && it->mm != NULL)
            {
                if (!task_claim_kill(it))
                    break; /* завершится на выходе из syscall'а */
                it->exit_code = -2; /* SIGINT */
                it->state = TASK_ZOMBIE;
                add_to_zombie_list(it);
                break;
            }
            it = it->next;
        } while (it != task_ring->next);
    }

    g_foreground_pid = 0;
    spin_unlock_irqrestore(&g_sched_lock, flags);
}

void kill_all_tasks(void)
{
    /* из panic(), в том числе из исключения посреди кода с g_sched_lock: ждём ограниченно */
    unsigned long flags;
    int locked = 0;
    for (uint32_t spins = 0; spins < 10000000u; spins++)
    {
        if (spin_trylock_irqsave(&g_sched_lock, &flags))
        {
            locked = 1;
            break;
        }
        cpu_relax();
    }
    if (!locked)
        return;

    if (!task_ring)
    {
        spin_unlock_irqrestore(&g_sched_lock, flags);
        return;
    }

    task_t *start = task_ring->next;
    task_t *it = start;

    do
    {
        // Пропускаем init-задачу (PID 0) и fsd (нужен для fs_sync() при перезагрузке)
        if (it->pid != 0 && it != &init_task && !it->unkillable)
        {
            // Помечаем как зомби
            it->state = TASK_ZOMBIE;
            it->exit_code = -1; // Код завершения при ошибке

            // Добавляем в список зомби для очистки
            add_to_zombie_list(it);
        }
        it = it->next;
    } while (it != start);

    spin_unlock_irqrestore(&g_sched_lock, flags);

    /* reap_zombies() не зовём: берёт g_heap_lock и шлёт TLB shootdown, а panic()
     * мог прийти из malloc/free; задачи приберёт halt_system() */
}

/* Завершает все задачи с освобождением ресурсов. Вызывается только из паники.
 * Сначала останавливаются остальные ядра (smp_halt_others). Если остановились
 * все, локи сбрасываются и освобождается всё; иначе — только задачи, не
 * исполняющиеся ни на одном ядре (утечка при панике лучше порчи стека). */
void emergency_terminate_all(void)
{
    static volatile int in_progress;
    if (__atomic_exchange_n(&in_progress, 1, __ATOMIC_SEQ_CST))
        return; /* повторная паника изнутри освобождения: не рекурсируем */

    int all_halted = smp_halt_others(200) ? 1 : 0;

    /* locked == 1 только если g_sched_lock взят нами */
    int locked = 0;
    unsigned long flags;
    if (all_halted)
    {
        /* остальные ядра остановлены — берём лок принудительно */
        atomic_store(&g_sched_lock.flag, false);
        malloc_panic_reset_lock();
        flags = spin_lock_irqsave(&g_sched_lock);
        locked = 1;
    }
    else
    {
        flags = save_flags();
        local_irq_disable();
        for (uint32_t spin = 0; spin < 20000000u; spin++)
        {
            if (spin_trylock(&g_sched_lock))
            {
                locked = 1;
                break;
            }
            cpu_relax();
        }
    }

    if (!locked)
    {
        /* лок держит живое ядро: ничего не освобождаем */
        restore_flags(flags);
        return;
    }

    task_t *chain = NULL;

    /* зомби, снятые с кольца, но ещё лежащие в zombie_list */
    for (task_t *z = zombie_list, *nz; z; z = nz)
    {
        nz = z->znext;
        if (!z->in_ring && z->pid != 0 && z != &init_task)
        {
            z->znext = chain;
            chain = z;
        }
    }
    zombie_list = NULL;

    /* всё кольцо, кроме init/idle */
    if (task_ring)
    {
        task_t *start = task_ring->next;
        task_t *it = start;
        uint32_t guard = 0;
        do
        {
            task_t *nx = it->next;
            if (it->pid != 0 && it != &init_task)
            {
                it->in_ring = 0;
                it->znext = chain;
                chain = it;
            }
            it = nx;
        } while (it && it != start && ++guard < 1000000u);
    }

    task_ring = &init_task;
    init_task.next = &init_task;
    init_task.in_ring = 1;
    init_task.state = TASK_RUNNING;

    /* free() берёт g_heap_lock; порядок sched -> heap как в reap_zombies() */
    uint32_t me = smp_cpu_index();
    task_t *mine = (me < SMP_TASK_CPUS) ? g_current_cpu[me] : NULL;
    for (task_t *t = chain, *nt; t; t = nt)
    {
        nt = t->znext;
        /* задачу, на чьём стеке идёт паника, не освобождаем */
        if (t == mine)
            continue;
        /* не все ядра остановились: ещё исполняющиеся задачи не трогаем */
        if (all_halted || !task_on_any_cpu(t))
            free_task_resources(t);
    }

    /* остановленные ядра больше не планируются */
    if (all_halted)
    {
        for (uint32_t i = 0; i < SMP_TASK_CPUS; i++)
        {
            g_prev_task[i] = NULL;
            g_release_pending[i] = NULL;
            if (i != me)
                g_current_cpu[i] = &init_task;
        }
    }

    spin_unlock_irqrestore(&g_sched_lock, flags);
}

/* Регистрирует idle-задачу AP до разрешения прерываний */
void sched_adopt_idle(uint32_t cpu, task_t *idle)
{
    if (cpu >= SMP_TASK_CPUS || !idle)
        return;
    unsigned long flags = spin_lock_irqsave(&g_sched_lock);
    if (!g_current_cpu[cpu])
        g_current_cpu[cpu] = idle;
    idle->cpu = (int)cpu;
    idle->state = TASK_RUNNING;
    spin_unlock_irqrestore(&g_sched_lock, flags);
}