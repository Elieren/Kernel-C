#include "fsd.h"
#include "kernel/sched/multitask/multitask.h"
#include "kernel/panic/panic.h"
#include <asm/cpu.h>
#include <asm/smp.h>
#include <asm/tlb.h>
#include <stddef.h>

enum
{
    REQ_PENDING, /* в очереди или выполняется */
    REQ_WAKING,  /* результат готов, fsd будит автора */
    REQ_DONE     /* fsd больше не трогает req */
};

/* Лежит на стеке автора запроса */
typedef struct fs_req
{
    struct fs_req *next;
    fs_call_fn fn;
    void *arg;
    long ret;
    task_t *waiter;
    int pid;
    int state;
} fs_req_t;

/* Lock-free MPSC: push через CAS, потребитель забирает весь список одним
 * exchange, поэтому ABA нет */
static fs_req_t *g_queue;

static task_t *g_fsd;
static int g_client_pid;
static int g_running;  /* идёт fn(); нужен пути паники */
static int g_quiesced; /* система выключается */

static void queue_push(fs_req_t *r)
{
    fs_req_t *head = __atomic_load_n(&g_queue, __ATOMIC_RELAXED);
    do
        r->next = head;
    while (!__atomic_compare_exchange_n(&g_queue, &head, r, false,
                                        __ATOMIC_SEQ_CST, __ATOMIC_RELAXED));
}

/* Забрать всё накопленное в порядке поступления */
static fs_req_t *queue_take_all(void)
{
    fs_req_t *lifo = __atomic_exchange_n(&g_queue, NULL, __ATOMIC_SEQ_CST);
    fs_req_t *fifo = NULL;
    while (lifo)
    {
        fs_req_t *next = lifo->next;
        lifo->next = fifo;
        fifo = lifo;
        lifo = next;
    }
    return fifo;
}

static int queue_nonempty(void *unused)
{
    (void)unused;
    return __atomic_load_n(&g_queue, __ATOMIC_SEQ_CST) != NULL;
}

static int req_answered(void *arg)
{
    fs_req_t *r = arg;
    return __atomic_load_n(&r->state, __ATOMIC_SEQ_CST) != REQ_PENDING;
}

static long run(fs_call_fn fn, void *arg)
{
    int idle = 0;
    while (!__atomic_compare_exchange_n(&g_running, &idle, 1, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
    {
        idle = 0;
        arch_sched_yield(); /* fs_sync() из panic() */
    }
    long ret = fn(arg);
    __atomic_store_n(&g_running, 0, __ATOMIC_RELEASE);
    return ret;
}

static void fsd_main(void)
{
    for (;;)
    {
        fs_req_t *r = queue_take_all();
        if (!r)
        {
            task_sleep_unless(queue_nonempty, NULL);
            continue;
        }

        while (r)
        {
            fs_req_t *next = r->next; /* после REQ_DONE r уже чужой */

            while (__atomic_load_n(&g_quiesced, __ATOMIC_ACQUIRE))
                halt();

            g_client_pid = r->pid;
            r->ret = run(r->fn, r->arg);
            g_client_pid = 0;

            task_t *waiter = r->waiter;
            unsigned long flags = save_flags();
            local_irq_disable();
            __atomic_store_n(&r->state, REQ_WAKING, __ATOMIC_SEQ_CST);
            task_wake(waiter);
            __atomic_store_n(&r->state, REQ_DONE, __ATOMIC_SEQ_CST);
            restore_flags(flags);

            r = next;
        }
    }
}

void fsd_start(void)
{
    task_t *t = task_create(fsd_main, 0, "fsd");
    t->unkillable = 1;
    __atomic_store_n(&g_fsd, t, __ATOMIC_RELEASE);
}

int fsd_owns_fs(void)
{
    task_t *fsd = __atomic_load_n(&g_fsd, __ATOMIC_ACQUIRE);
    return !fsd || is_panic || get_current_task() == fsd;
}

int fsd_caller_pid(void)
{
    task_t *cur = get_current_task();
    return cur == __atomic_load_n(&g_fsd, __ATOMIC_ACQUIRE) ? g_client_pid : cur->pid;
}

long fs_call(fs_call_fn fn, void *arg)
{
    task_t *fsd = __atomic_load_n(&g_fsd, __ATOMIC_ACQUIRE);
    task_t *cur = get_current_task();
    if (!fsd || cur == fsd)
        return fn(arg);

    if (preempt_count() > 0)
        panic("FS_CALL_IN_ATOMIC_CONTEXT", true, false);

    fs_req_t req = {.fn = fn, .arg = arg, .waiter = cur, .pid = cur->pid, .state = REQ_PENDING};
    queue_push(&req);
    task_wake(fsd);

    for (;;)
    {
        int state = __atomic_load_n(&req.state, __ATOMIC_SEQ_CST);
        if (state == REQ_DONE)
            return req.ret;
        if (state == REQ_WAKING)
        {
            /* fsd ещё в окне пробуждения с IF=0 */
            tlb_service_pending();
            cpu_relax();
            continue;
        }
        task_sleep_unless(req_answered, &req);
    }
}

struct quiesce_job
{
    fs_call_fn fn;
    void *arg;
};

static long quiesce_job(void *p)
{
    struct quiesce_job *j = p;
    long ret = j->fn(j->arg);
    __atomic_store_n(&g_quiesced, 1, __ATOMIC_RELEASE);
    return ret;
}

long fsd_quiesce(fs_call_fn fn, void *arg)
{
    struct quiesce_job j = {fn, arg};
    return fs_call(quiesce_job, &j);
}

int fsd_quiesced(void)
{
    return __atomic_load_n(&g_quiesced, __ATOMIC_ACQUIRE);
}

long fsd_call_panic(fs_call_fn fn, void *arg, long busy)
{
    for (uint32_t spins = 0; spins < 10000000u; spins++)
    {
        int idle = 0;
        if (__atomic_compare_exchange_n(&g_running, &idle, 1, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        {
            long ret = fn(arg);
            __atomic_store_n(&g_running, 0, __ATOMIC_RELEASE);
            return ret;
        }
        tlb_service_pending();
        cpu_relax();
    }
    return busy;
}
