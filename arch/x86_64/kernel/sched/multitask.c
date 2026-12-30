#include <asm/multitask.h>
#include <asm/tss.h>
#include <asm/exception.h>
#include <stdint.h>
#include "mm/layout.h"   /* PAGE_SIZE, USER_TOP */

uint64_t *prepare_initial_stack(void (*entry)(void),
                                void *kstack_top,
                                void *user_stack_top,
                                int argc,
                                uintptr_t argv_ptr,
                                int user_mode)
{
    const int FRAME_QWORDS = 22;
    uint64_t *sp = (uint64_t *)kstack_top;
    sp = (uint64_t *)(((uintptr_t)sp) & ~0xFULL); /* align down 16 */
    sp -= FRAME_QWORDS;

    sp[0] = 32;                  /* int_no (dummy) */
    sp[1] = 0;                   /* err_code */
    sp[2] = 0;                   /* r15 */
    sp[3] = 0;                   /* r14 */
    sp[4] = 0;                   /* r13 */
    sp[5] = 0;                   /* r12 */
    sp[6] = 0;                   /* r11 */
    sp[7] = 0;                   /* r10 */
    sp[8] = 0;                   /* r9  */
    sp[9] = 0;                   /* r8  */
    sp[10] = (uint64_t)argc;     /* rdi */
    sp[11] = (uint64_t)argv_ptr; /* rsi */
    sp[12] = 0;                  /* rbp */
    sp[13] = 0;                  /* rbx */
    sp[14] = 0;                  /* rdx */
    sp[15] = 0;                  /* rcx */
    sp[16] = 0;                  /* rax */
    sp[17] = (uint64_t)entry;    /* rip */
    sp[19] = 0x202;              /* rflags (IF=1) */

    /* По ABI на входе в функцию RSP + 8 кратен 16, иначе movaps даёт #GP */
    uintptr_t stack_top = (uintptr_t)(user_mode ? user_stack_top : kstack_top) & ~0xFULL;
    uint64_t entry_rsp = stack_top - 8;

    if (user_mode)
    {
        /* user-стек уже отображён в mm задачи; в него не пишем */
        sp[18] = USER_CS;
        sp[20] = entry_rsp;
        sp[21] = USER_SS;
    }
    else
    {
        sp[18] = 0x08;
        /* iretq в 64-битном режиме снимает RSP и SS и без смены кольца */
        sp[20] = entry_rsp;
        sp[21] = 0x10;
    }

    return sp;
}

/* Кадр iretq нового user-процесса; entry/user_rsp/argv_va — user VA. */
uint64_t *prepare_initial_user_stack(uint64_t entry, void *kstack_top,
                                     uint64_t user_rsp, int argc,
                                     uint64_t argv_va)
{
    const int FRAME_QWORDS = 22;
    uint64_t *sp = (uint64_t *)kstack_top;
    sp = (uint64_t *)(((uintptr_t)sp) & ~0xFULL); /* align down 16 */
    sp -= FRAME_QWORDS;

    sp[0] = 32;                  /* int_no (dummy) */
    sp[1] = 0;                   /* err_code */
    sp[2] = 0;                   /* r15 */
    sp[3] = 0;                   /* r14 */
    sp[4] = 0;                   /* r13 */
    sp[5] = 0;                   /* r12 */
    sp[6] = 0;                   /* r11 */
    sp[7] = 0;                   /* r10 */
    sp[8] = 0;                   /* r9  */
    sp[9] = 0;                   /* r8  */
    sp[10] = (uint64_t)argc;     /* rdi = argc (_start(int argc, char **argv)) */
    sp[11] = (uint64_t)argv_va;  /* rsi = argv (user VA массива argv[])     */
    sp[12] = 0;                  /* rbp */
    sp[13] = 0;                  /* rbx */
    sp[14] = 0;                  /* rdx */
    sp[15] = 0;                  /* rcx */
    sp[16] = 0;                  /* rax */
    sp[17] = (uint64_t)entry;    /* rip = e_entry (user VA, 0x400000+)      */
    sp[18] = USER_CS;
    sp[19] = 0x202;              /* rflags (IF=1) */
    sp[20] = (uint64_t)user_rsp; /* rsp (user VA, ABI: (sp&~0xF)-8)       */
    sp[21] = USER_SS;

    return sp;
}

/* Кадр iretq ребёнка: как у родителя, rax = 0. */
uint64_t *prepare_initial_stack_from_frame(const uint64_t *gprs,
                                           const void *frame,
                                           void *kstack_top)
{
    const int FRAME_QWORDS = 22;
    const syscall_iret_frame_t *f = (const syscall_iret_frame_t *)frame;
    uint64_t *sp = (uint64_t *)kstack_top;
    sp = (uint64_t *)(((uintptr_t)sp) & ~0xFULL); /* align down 16 */
    sp -= FRAME_QWORDS;

    for (int i = 0; i < FRAME_QWORDS; i++)
        sp[i] = 0;

    sp[0] = 32;                    /* int_no (dummy)                        */
    sp[1] = 0;                     /* err_code                              */

    if (gprs)
    {
        /* индексы — как в struct syscall_regs */
        sp[2]  = gprs[14];         /* r15 */
        sp[3]  = gprs[13];         /* r14 */
        sp[4]  = gprs[12];         /* r13 */
        sp[5]  = gprs[11];         /* r12 */
        sp[6]  = gprs[10];         /* r11 */
        sp[7]  = gprs[4];          /* r10 */
        sp[8]  = gprs[6];          /* r9  */
        sp[9]  = gprs[5];          /* r8  */
        sp[10] = gprs[1];          /* rdi */
        sp[11] = gprs[2];          /* rsi */
        sp[12] = gprs[9];          /* rbp */
        sp[13] = gprs[8];          /* rbx */
        sp[14] = gprs[3];          /* rdx */
        sp[15] = gprs[7];          /* rcx */
    }

    sp[16] = 0;                    /* rax = 0: в ребёнке fork() «вернул 0»   */
    sp[17] = f ? f->rip : 0;       /* rip — как у родителя                   */
    sp[18] = f ? f->cs : 0;        /* cs (USER_CS = 0x1B)                    */
    sp[19] = (f && f->rflags) ? f->rflags : 0x202; /* rflags: IF=1, DF=0   */
    sp[20] = f ? f->rsp : 0;       /* rsp — user-стек родителя (общий CoW)   */
    sp[21] = f ? f->ss : 0;        /* ss (USER_SS = 0x23)                    */

    return sp;
}

/* Переписать кадр iretq для exec: entry/user_rsp, USER_CS/USER_SS, rflags=0x202. */
void patch_frame_for_exec(void *frame, uint64_t entry, uint64_t user_rsp)
{
    syscall_iret_frame_t *f = (syscall_iret_frame_t *)frame;

    if (!f)
        return;

    f->rip = entry;
    f->cs = USER_CS;
    f->rflags = 0x202;             /* IF=1, DF=0                              */
    f->rsp = user_rsp;
    f->ss = USER_SS;
}

void update_kernel_stack(uint64_t kstack_top)
{
    tss_update_rsp0(kstack_top);
}

void init_task_switching(void)
{
    tss_init();
}

int arch_task_frame_ok(const uint64_t *regs)
{
    if (!regs)
        return 0;

    uint64_t rip = regs[17];
    uint64_t cs = regs[18];
    uint64_t ursp = regs[20];

    /* ядро и user-образы лежат выше 1 MiB; RIP ниже — мусор (iretq уйдёт на 0x3) */
    if (rip < 0x100000ULL)
        return 0;
    if (cs != KERNEL_CS && cs != USER_CS)
        return 0;
    if ((cs & 3) == 3 && !user_rsp_ok(ursp))
        return 0;
    return 1;
}

int arch_task_frame_is_user(const uint64_t *regs)
{
    return regs && (regs[18] & 3) == 3;
}

void arch_sched_cpu_init(void)
{
    /* TSS для всех ядер, AP загрузят свои при старте */
    for (uint32_t i = 0; i < MAX_TSS; i++)
        tss_init_cpu(i);
    tss_load_for_cpu(0);
}
