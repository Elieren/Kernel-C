/* exception.c — CPU-исключения x86_64 (векторы 0..31)
 * ring 3: задача завершается с -SIGxxx; ring 0: panic.
 * #DB/#BP/NMI в ядре — лог и продолжение, #MC — по mce_handle(), #DF — всегда panic. */
#include <asm/exception.h>
#include <asm/extable.h>
#include "kernel/sched/multitask/multitask.h"
#include "mm/fault.h"
#include "kernel/panic/panic.h"
#include "drivers/serial/serial.h"
#include "lib/graphics/formatting/formatting.h"
#include <asm/cpu.h>
#include <asm/io.h>
#include <asm/mce.h>
#include <asm/smp.h>
#include <stdint.h>
#include <stdbool.h>

#define RFLAGS_TF (1ULL << 8)
#define RFLAGS_RF (1ULL << 16)

#define DR6_B0_B3 0xFULL
#define DR6_BS (1ULL << 14)
#define DR6_RESET 0xFFFF0FF0ULL


/* Port B: причина NMI и сброс защёлок */
#define NMI_REASON_PORT 0x61
#define NMI_REASON_SERR 0x80
#define NMI_REASON_IOCHK 0x40
#define NMI_REASON_CLEAR_MASK 0x0F /* записываемые биты (0..1 — динамик) */
#define NMI_REASON_CLEAR_SERR 0x04
#define NMI_REASON_CLEAR_IOCHK 0x08

typedef struct
{
    const char *mnemonic;
    const char *stop_code;
} exception_info_t;

static const exception_info_t exception_info[32] = {
    [EXC_DE] = {"#DE", "KERNEL_DIVIDE_ERROR"},
    [EXC_DB] = {"#DB", "KERNEL_DEBUG_EXCEPTION"},
    [EXC_NMI] = {"NMI", "KERNEL_NON_MASKABLE_INTERRUPT"},
    [EXC_BP] = {"#BP", "KERNEL_BREAKPOINT"},
    [EXC_OF] = {"#OF", "KERNEL_OVERFLOW"},
    [EXC_BR] = {"#BR", "KERNEL_BOUND_RANGE_EXCEEDED"},
    [EXC_UD] = {"#UD", "KERNEL_INVALID_OPCODE"},
    [EXC_NM] = {"#NM", "KERNEL_DEVICE_NOT_AVAILABLE"},
    [EXC_DF] = {"#DF", "KERNEL_DOUBLE_FAULT"},
    [EXC_CSO] = {"#CSO", "KERNEL_COPROCESSOR_SEGMENT_OVERRUN"},
    [EXC_TS] = {"#TS", "KERNEL_INVALID_TSS"},
    [EXC_NP] = {"#NP", "KERNEL_SEGMENT_NOT_PRESENT"},
    [EXC_SS] = {"#SS", "KERNEL_STACK_SEGMENT_FAULT"},
    [EXC_GP] = {"#GP", "KERNEL_GENERAL_PROTECTION_FAULT"},
    [EXC_PF] = {"#PF", "KERNEL_PAGE_FAULT"},
    [15] = {"#15", "KERNEL_RESERVED_EXCEPTION_15"},
    [EXC_MF] = {"#MF", "KERNEL_X87_FLOATING_POINT_ERROR"},
    [EXC_AC] = {"#AC", "KERNEL_ALIGNMENT_CHECK"},
    [EXC_MC] = {"#MC", "KERNEL_MACHINE_CHECK"},
    [EXC_XM] = {"#XM", "KERNEL_SIMD_FLOATING_POINT_EXCEPTION"},
    [EXC_VE] = {"#VE", "KERNEL_VIRTUALIZATION_EXCEPTION"},
    [EXC_CP] = {"#CP", "KERNEL_CONTROL_PROTECTION_EXCEPTION"},
    [22] = {"#22", "KERNEL_RESERVED_EXCEPTION_22"},
    [23] = {"#23", "KERNEL_RESERVED_EXCEPTION_23"},
    [24] = {"#24", "KERNEL_RESERVED_EXCEPTION_24"},
    [25] = {"#25", "KERNEL_RESERVED_EXCEPTION_25"},
    [26] = {"#26", "KERNEL_RESERVED_EXCEPTION_26"},
    [27] = {"#27", "KERNEL_RESERVED_EXCEPTION_27"},
    [EXC_HV] = {"#HV", "KERNEL_HYPERVISOR_INJECTION_EXCEPTION"},
    [EXC_VC] = {"#VC", "KERNEL_VMM_COMMUNICATION_EXCEPTION"},
    [EXC_SX] = {"#SX", "KERNEL_SECURITY_EXCEPTION"},
    [31] = {"#31", "KERNEL_RESERVED_EXCEPTION_31"},
};

static const exception_info_t *exc_info(uint64_t vector)
{
    static const exception_info_t unknown = {"#??", "KERNEL_UNKNOWN_EXCEPTION"};
    return vector < 32 ? &exception_info[vector] : &unknown;
}

static inline bool exc_from_user(const exception_frame_t *f)
{
    return (f->cs & 3) == 3;
}

static inline const char *exc_mode(const exception_frame_t *f)
{
    return exc_from_user(f) ? "user" : "kernel";
}

static inline uint64_t read_cr2(void)
{
    uint64_t v;
    __asm__ volatile("mov %%cr2, %0" : "=r"(v));
    return v;
}

/* Лог в serial под одним владельцем. Вложенный вход на том же ядре (NMI/#MC)
 * лок не берёт, зависший чужой владелец пропускается по таймауту. */
#define EXC_LOG_NO_OWNER 0xFFFFFFFFu
#define EXC_LOG_SPIN_LIMIT 50000000u

static volatile uint32_t g_exc_log_owner = EXC_LOG_NO_OWNER;

static bool exc_log_lock(void)
{
    uint32_t me = smp_cpu_index();
    if (__atomic_load_n(&g_exc_log_owner, __ATOMIC_ACQUIRE) == me)
        return false;

    for (uint32_t spins = 0; spins < EXC_LOG_SPIN_LIMIT; spins++)
    {
        uint32_t expected = EXC_LOG_NO_OWNER;
        if (__atomic_compare_exchange_n(&g_exc_log_owner, &expected, me, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            return true;
        cpu_relax();
    }
    return false;
}

static void exc_log_unlock(bool locked)
{
    if (locked)
        __atomic_store_n(&g_exc_log_owner, EXC_LOG_NO_OWNER, __ATOMIC_RELEASE);
}

static void exc_puts(const char *s)
{
    serial_write_string(1, s);
}

static void exc_log_selector(const exception_frame_t *f)
{
    static const char *const tables[4] = {"GDT", "IDT", "LDT", "IDT"};
    char buf[96];

    kformat(buf, sizeof(buf), "[exception]   selector: ext=%u table=%s index=0x%X\n",
            (unsigned)(f->error_code & 1), tables[(f->error_code >> 1) & 3],
            (unsigned)((f->error_code >> 3) & 0x1FFF));
    exc_puts(buf);
}

static void exc_log_page_fault(const exception_frame_t *f, uint64_t cr2)
{
    char buf[192];
    uint64_t e = f->error_code;

    kformat(buf, sizeof(buf), "[exception]   #PF: cr2=0x%llX %s, %s, %s%s%s%s%s%s\n",
            (unsigned long long)cr2,
            (e & PF_ERR_P) ? "protection violation" : "page not present",
            (e & PF_ERR_I) ? "instruction fetch" : (e & PF_ERR_W) ? "write" : "read",
            (e & PF_ERR_U) ? "user access" : "kernel access",
            (e & PF_ERR_RSVD) ? ", reserved bit set" : "",
            (e & PF_ERR_PK) ? ", protection key" : "",
            (e & PF_ERR_SS) ? ", shadow stack" : "",
            (e & PF_ERR_SGX) ? ", SGX" : "",
            "");
    exc_puts(buf);
}

static void exc_log_frame(const exception_frame_t *f, const char *what)
{
    char buf[160];
    const exception_info_t *ei = exc_info(f->vector);

    kformat(buf, sizeof(buf), "[exception] %s (vector %u) in %s mode on cpu%u%s%s\n",
            ei->mnemonic, (unsigned)f->vector, exc_mode(f), (unsigned)smp_cpu_index(),
            what ? ": " : "", what ? what : "");
    exc_puts(buf);

    kformat(buf, sizeof(buf), "[exception]   rip=0x%llX cs=0x%llX rflags=0x%llX err=0x%llX\n",
            (unsigned long long)f->rip, (unsigned long long)f->cs,
            (unsigned long long)f->rflags, (unsigned long long)f->error_code);
    exc_puts(buf);
    kformat(buf, sizeof(buf), "[exception]   rsp=0x%llX ss=0x%llX rbp=0x%llX\n",
            (unsigned long long)f->rsp, (unsigned long long)f->ss, (unsigned long long)f->rbp);
    exc_puts(buf);
    kformat(buf, sizeof(buf), "[exception]   rax=0x%llX rbx=0x%llX rcx=0x%llX rdx=0x%llX\n",
            (unsigned long long)f->rax, (unsigned long long)f->rbx,
            (unsigned long long)f->rcx, (unsigned long long)f->rdx);
    exc_puts(buf);
    kformat(buf, sizeof(buf), "[exception]   rsi=0x%llX rdi=0x%llX r8=0x%llX r9=0x%llX\n",
            (unsigned long long)f->rsi, (unsigned long long)f->rdi,
            (unsigned long long)f->r8, (unsigned long long)f->r9);
    exc_puts(buf);
    kformat(buf, sizeof(buf), "[exception]   r10=0x%llX r11=0x%llX r12=0x%llX r13=0x%llX\n",
            (unsigned long long)f->r10, (unsigned long long)f->r11,
            (unsigned long long)f->r12, (unsigned long long)f->r13);
    exc_puts(buf);
    kformat(buf, sizeof(buf), "[exception]   r14=0x%llX r15=0x%llX\n",
            (unsigned long long)f->r14, (unsigned long long)f->r15);
    exc_puts(buf);

    switch (f->vector)
    {
    case EXC_TS:
    case EXC_NP:
    case EXC_SS:
    case EXC_GP:
        if (f->error_code)
            exc_log_selector(f);
        break;
    case EXC_PF:
        exc_log_page_fault(f, read_cr2());
        break;
    default:
        break;
    }
}

static void exc_log(const exception_frame_t *f, const char *what)
{
    bool locked = exc_log_lock();
    exc_log_frame(f, what);
    exc_log_unlock(locked);
}

/* Неисправимая ошибка: panic с кадром исключения */
static void exc_fatal(const exception_frame_t *f, const char *detail)
{
    char stop[320];
    const exception_info_t *ei = exc_info(f->vector);

    exc_log(f, "fatal");

    kformat(stop, sizeof(stop),
            "%s (%s, %s mode, cpu%u)\n"
            "   RIP=0x%llX CS=0x%llX RFLAGS=0x%llX\n"
            "   RSP=0x%llX SS=0x%llX ERR=0x%llX%s%s",
            ei->stop_code, ei->mnemonic, exc_mode(f), (unsigned)smp_cpu_index(),
            (unsigned long long)f->rip, (unsigned long long)f->cs,
            (unsigned long long)f->rflags, (unsigned long long)f->rsp,
            (unsigned long long)f->ss, (unsigned long long)f->error_code,
            detail ? "\n   " : "", detail ? detail : "");
    panic(stop, true, false);

    for (;;)
    {
        local_irq_disable();
        halt();
    }
}

static void exc_kill_user(const exception_frame_t *f, int exit_code, const char *detail)
{
    char buf[160];
    task_t *cur = get_current_task();

    bool locked = exc_log_lock();
    exc_log_frame(f, detail);
    kformat(buf, sizeof(buf), "[exception]   killing task pid=%d (%s), exit code %d\n",
            cur ? cur->pid : -1,
            (cur && cur->name && cur->name[0]) ? cur->name : "?",
            exit_code);
    exc_puts(buf);
    exc_log_unlock(locked);

    task_exit(exit_code);

    /* нет текущей задачи или это init_task */
    exc_fatal(f, "user-mode fault without a user task");
}

/* Вызывается из asm (до финального swapgs) при неканоническом RSP кадра iretq. */
void user_bad_frame_exit(void)
{
    task_exit(EXIT_SIGSEGV);
    for (;;)
    {
        local_irq_disable();
        halt();
    }
}

static void exc_fault(const exception_frame_t *f, int user_exit_code, const char *detail)
{
    if (exc_from_user(f))
        exc_kill_user(f, user_exit_code, detail);
    else
        exc_fatal(f, detail);
}

static void handle_debug(exception_frame_t *f)
{
    uint64_t dr6;
    char detail[64];

    __asm__ volatile("mov %%dr6, %0" : "=r"(dr6));
    /* DR6 «липкий»: CPU не сбрасывает его сам */
    __asm__ volatile("mov %0, %%dr6" ::"r"((uint64_t)DR6_RESET));

    kformat(detail, sizeof(detail), "dr6=0x%llX%s%s", (unsigned long long)dr6,
            (dr6 & DR6_BS) ? " single-step" : "",
            (dr6 & DR6_B0_B3) ? " breakpoint" : "");

    if (exc_from_user(f))
    {
        exc_kill_user(f, EXIT_SIGTRAP, detail);
        return;
    }

    /* отладчика нет: гасим TF, иначе #DB на каждой инструкции; RF — без повтора breakpoint */
    exc_log(f, detail);
    f->rflags &= ~RFLAGS_TF;
    f->rflags |= RFLAGS_RF;
}

static void handle_breakpoint(const exception_frame_t *f)
{
    if (exc_from_user(f))
        exc_kill_user(f, EXIT_SIGTRAP, "int3");
    else
        exc_log(f, "int3, continuing");
}

/* NMI на IST2: до iretq новых NMI нет, поэтому внутри никаких исключений —
 * только порт 0x61 и serial */
static void handle_nmi(const exception_frame_t *f)
{
    char detail[128];

    /* внешний NMI подключён только к BSP (lapic_setup_nmi) */
    if (smp_cpu_index() != 0)
    {
        exc_log(f, "IPI/local NMI, continuing");
        return;
    }

    /* сбрасываем защёлки SERR#/IOCHK#, иначе новые NMI не придут */
    uint8_t reason = io_read8(NMI_REASON_PORT);
    uint8_t ctl = reason & NMI_REASON_CLEAR_MASK;

    if (reason & NMI_REASON_SERR)
    {
        io_write8(NMI_REASON_PORT, ctl | NMI_REASON_CLEAR_SERR);
        io_write8(NMI_REASON_PORT, ctl & ~NMI_REASON_CLEAR_SERR);
    }
    if (reason & NMI_REASON_IOCHK)
    {
        io_write8(NMI_REASON_PORT, ctl | NMI_REASON_CLEAR_IOCHK);
        io_write8(NMI_REASON_PORT, ctl & ~NMI_REASON_CLEAR_IOCHK);
    }

    kformat(detail, sizeof(detail), "port 0x61=0x%X%s%s, continuing",
            (unsigned)reason,
            (reason & NMI_REASON_SERR) ? " [SERR: memory/PCI system error]" : "",
            (reason & NMI_REASON_IOCHK) ? " [IOCHK: I/O channel error]" : "");
    exc_log(f, detail);
}

static void handle_machine_check(const exception_frame_t *f)
{
    char summary[96];
    bool locked = exc_log_lock();
    bool recovered = mce_handle(summary, sizeof(summary));
    exc_log_unlock(locked);

    if (recovered)
    {
        exc_log(f, "no fatal error on this CPU, continuing");
        return;
    }
    exc_fatal(f, summary);
}

static void handle_x87_error(const exception_frame_t *f)
{
    uint16_t fsw;
    char detail[48];

    __asm__ volatile("fnstsw %0" : "=m"(fsw));
    kformat(detail, sizeof(detail), "fsw=0x%X", (unsigned)fsw);

    if (exc_from_user(f))
        __asm__ volatile("fnclex");
    exc_fault(f, EXIT_SIGFPE, detail);
}

static void handle_simd_error(const exception_frame_t *f)
{
    uint32_t mxcsr;
    char detail[48];

    __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
    kformat(detail, sizeof(detail), "mxcsr=0x%X", (unsigned)mxcsr);

    if (exc_from_user(f))
    {
        uint32_t clean = mxcsr & ~0x3Fu; /* сброс флагов IE..PE */
        __asm__ volatile("ldmxcsr %0" ::"m"(clean));
    }
    exc_fault(f, EXIT_SIGFPE, detail);
}

static void handle_page_fault(exception_frame_t *f)
{
    /* CR2 читаем сразу: следующий #PF его перезапишет */
    uint64_t cr2 = read_cr2();
    char detail[48];

    kformat(detail, sizeof(detail), "CR2=0x%llX", (unsigned long long)cr2);

    /* #PF в ядре: сначала fixup из __ex_table */
    if (!exc_from_user(f))
    {
        /* &f->rip брать нельзя: кадр packed, адрес может быть невыровненным */
        uint64_t rip = f->rip;
        if (fixup_exception(&rip))
        {
            f->rip = rip;
            return;
        }
        exc_fatal(f, detail);
        return;
    }

    /* #PF из ring-3: demand paging, рост стека, CoW */
    {
        task_t *cur = get_current_task();
        mm_t *mm = cur ? task_mm(cur) : NULL;

        if (mm)
        {
            uint64_t flags = 0;
            if (f->error_code & PF_ERR_P)
                flags |= FAULT_F_PRESENT;
            if (f->error_code & PF_ERR_W)
                flags |= FAULT_F_WRITE;
            if (f->error_code & PF_ERR_U)
                flags |= FAULT_F_USER;
            if (f->error_code & PF_ERR_I)
                flags |= FAULT_F_EXEC;
            int rc = mm_handle_fault(mm, cr2, flags);
            if (rc == FAULT_RESOLVED)
                return;               /* iretq повторит инструкцию */
            exc_fault(f, rc, detail);  /* SEGV или BUS */
            return;
        }
    }

    exc_fatal(f, detail);
}

void exception_dispatch(exception_frame_t *f)
{
    /* Кадр возврата в ring 3 с неканоническим/ядерным RSP: iretq может дать
       #GP уже в ring 0 и повесить ядро. Убиваем задачу здесь, пока GS ядра. */
    if (exception_frame_bad(f))
    {
        exc_kill_user(f, EXIT_SIGSEGV, "non-canonical/kernel user RSP");
        return;
    }

    switch (f->vector)
    {
    case EXC_DE:
    case EXC_CSO:
    case EXC_NM:
        exc_fault(f, EXIT_SIGFPE, NULL);
        return;
    case EXC_MF:
        handle_x87_error(f);
        return;
    case EXC_XM:
        handle_simd_error(f);
        return;

    case EXC_DB:
        handle_debug(f);
        return;
    case EXC_BP:
        handle_breakpoint(f);
        return;

    case EXC_NMI:
        handle_nmi(f);
        return;
    case EXC_MC:
        handle_machine_check(f);
        return;

    case EXC_UD:
        exc_fault(f, EXIT_SIGILL, NULL);
        return;
    case EXC_AC:
        exc_fault(f, EXIT_SIGBUS, NULL);
        return;
    case EXC_PF:
        handle_page_fault(f);
        return;

    case EXC_OF:
    case EXC_BR:
    case EXC_TS:
    case EXC_NP:
    case EXC_SS:
    case EXC_GP:
    case EXC_CP:
    case EXC_VE:
    case EXC_HV:
    case EXC_VC:
    case EXC_SX:
        exc_fault(f, EXIT_SIGSEGV, NULL);
        return;

    /* #DF и резерв: panic в любом кольце */
    case EXC_DF:
    default:
        exc_fatal(f, NULL);
        return;
    }
}
