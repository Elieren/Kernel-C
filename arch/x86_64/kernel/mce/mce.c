/* mce.c — Machine Check Architecture */
#include <asm/mce.h>
#include <asm/cpu.h>
#include <asm/smp.h>
#include "drivers/serial/serial.h"
#include "lib/graphics/formatting/formatting.h"

#define CPUID_EDX_MCE (1u << 7)
#define CPUID_EDX_MCA (1u << 14)
#define CPUID_VENDOR_INTEL_EBX 0x756E6547u /* "Genu" */

#define CR4_MCE (1ULL << 6)

#define MSR_MCG_CAP 0x179
#define MSR_MCG_STATUS 0x17A
#define MSR_MCG_CTL 0x17B
#define MSR_MC_CTL(i) (0x400u + 4u * (i))
#define MSR_MC_STATUS(i) (0x401u + 4u * (i))
#define MSR_MC_ADDR(i) (0x402u + 4u * (i))
#define MSR_MC_MISC(i) (0x403u + 4u * (i))

#define MCG_CAP_COUNT 0xFFULL
#define MCG_CAP_CTL_P (1ULL << 8)

#define MCG_STATUS_RIPV (1ULL << 0) /* можно продолжить с RIP из кадра */
#define MCG_STATUS_EIPV (1ULL << 1)
#define MCG_STATUS_MCIP (1ULL << 2) /* второй #MC при MCIP = shutdown */

#define MCI_STATUS_VAL (1ULL << 63)
#define MCI_STATUS_OVER (1ULL << 62)
#define MCI_STATUS_UC (1ULL << 61)
#define MCI_STATUS_EN (1ULL << 60)
#define MCI_STATUS_MISCV (1ULL << 59)
#define MCI_STATUS_ADDRV (1ULL << 58)
#define MCI_STATUS_PCC (1ULL << 57)

/* банки MCi_*: MSR 0x400..0x47F */
#define MCE_MAX_BANKS 32u

static bool cpu_has_mca(bool *has_mce)
{
    uint32_t eax, ebx, ecx, edx;
    cpuid(CPUID_LEAF_FEATURES, 0, &eax, &ebx, &ecx, &edx);
    if (has_mce)
        *has_mce = (edx & CPUID_EDX_MCE) != 0;
    return (edx & CPUID_EDX_MCE) && (edx & CPUID_EDX_MCA);
}

static uint32_t mce_bank_count(void)
{
    uint32_t n = (uint32_t)(rdmsr(MSR_MCG_CAP) & MCG_CAP_COUNT);
    return n > MCE_MAX_BANKS ? MCE_MAX_BANKS : n;
}

/* Intel до Nehalem: MC0_CTL не трогаем */
static bool mce_skip_bank0_ctl(void)
{
    uint32_t eax, ebx, ecx, edx;
    cpuid(CPUID_LEAF_BASIC, 0, &eax, &ebx, &ecx, &edx);
    if (ebx != CPUID_VENDOR_INTEL_EBX)
        return false;

    cpuid(CPUID_LEAF_FEATURES, 0, &eax, &ebx, &ecx, &edx);
    uint32_t family = (eax >> 8) & 0xF;
    uint32_t model = (eax >> 4) & 0xF;
    if (family == 0x6 || family == 0xF)
        model |= ((eax >> 16) & 0xF) << 4;
    return family == 6 && model < 0x1A;
}

static void mce_log_bank(uint32_t cpu, uint32_t bank, uint64_t status, const char *prefix)
{
    char buf[224];
    uint64_t addr = (status & MCI_STATUS_ADDRV) ? rdmsr(MSR_MC_ADDR(bank)) : 0;
    uint64_t misc = (status & MCI_STATUS_MISCV) ? rdmsr(MSR_MC_MISC(bank)) : 0;

    kformat(buf, sizeof(buf),
            "[mce] %scpu%u bank%u status=0x%llx addr=0x%llx misc=0x%llx%s%s%s%s mca=0x%x model=0x%x\n",
            prefix, (unsigned)cpu, (unsigned)bank,
            (unsigned long long)status, (unsigned long long)addr, (unsigned long long)misc,
            (status & MCI_STATUS_UC) ? " UC" : " CE",
            (status & MCI_STATUS_PCC) ? " PCC" : "",
            (status & MCI_STATUS_OVER) ? " OVER" : "",
            (status & MCI_STATUS_EN) ? " EN" : "",
            (unsigned)(status & 0xFFFF), (unsigned)((status >> 16) & 0xFFFF));
    serial_write_string(1, buf);
}

void mce_init_cpu(void)
{
    bool has_mce = false;
    bool has_mca = cpu_has_mca(&has_mce);
    uint32_t cpu = smp_cpu_index();

    if (!has_mce)
        return;

    if (has_mca)
    {
        uint64_t cap = rdmsr(MSR_MCG_CAP);
        uint32_t banks = mce_bank_count();
        bool skip0 = mce_skip_bank0_ctl();

        if (cap & MCG_CAP_CTL_P)
            wrmsr(MSR_MCG_CTL, ~0ULL);

        for (uint32_t i = 0; i < banks; i++)
        {
            /* ошибки с прошлой загрузки */
            uint64_t st = rdmsr(MSR_MC_STATUS(i));
            if (st & MCI_STATUS_VAL)
                mce_log_bank(cpu, i, st, "previous boot: ");

            if (!(i == 0 && skip0))
                wrmsr(MSR_MC_CTL(i), ~0ULL);
            wrmsr(MSR_MC_STATUS(i), 0);
        }
        wrmsr(MSR_MCG_STATUS, 0);
    }

    cpu_write_cr4(cpu_read_cr4() | CR4_MCE);

    if (cpu == 0)
    {
        char buf[96];
        kformat(buf, sizeof(buf), "[mce] enabled: MCA %s, %u bank(s)\n",
                has_mca ? "yes" : "no", (unsigned)(has_mca ? mce_bank_count() : 0));
        serial_write_string(1, buf);
    }
}

bool mce_handle(char *summary, size_t size)
{
    uint32_t cpu = smp_cpu_index();
    char buf[128];

    if (!cpu_has_mca(NULL))
    {
        serial_write_string(1, "[mce] #MC without MCA banks: no error information\n");
        kformat(summary, size, "no MCA banks");
        return false;
    }

    uint64_t mcg = rdmsr(MSR_MCG_STATUS);
    kformat(buf, sizeof(buf), "[mce] cpu%u MCG_STATUS=0x%llx (RIPV=%u EIPV=%u MCIP=%u)\n",
            (unsigned)cpu, (unsigned long long)mcg,
            (unsigned)!!(mcg & MCG_STATUS_RIPV), (unsigned)!!(mcg & MCG_STATUS_EIPV),
            (unsigned)!!(mcg & MCG_STATUS_MCIP));
    serial_write_string(1, buf);

    /* без RIPV вернуться в прерванный код нельзя */
    bool fatal = !(mcg & MCG_STATUS_RIPV);
    bool have_summary = false;
    uint32_t valid = 0;
    uint32_t banks = mce_bank_count();

    for (uint32_t i = 0; i < banks; i++)
    {
        uint64_t st = rdmsr(MSR_MC_STATUS(i));
        if (!(st & MCI_STATUS_VAL))
            continue;
        valid++;
        mce_log_bank(cpu, i, st, "");

        /* PCC или UC+EN: ошибка неисправима (восстановления страниц нет) */
        bool bank_fatal = (st & MCI_STATUS_PCC) || ((st & MCI_STATUS_UC) && (st & MCI_STATUS_EN));
        if (bank_fatal)
            fatal = true;

        if (!have_summary || bank_fatal)
        {
            kformat(summary, size, "bank%u status=0x%llx MCG_STATUS=0x%llx",
                    (unsigned)i, (unsigned long long)st, (unsigned long long)mcg);
            have_summary = true;
        }
    }

    if (valid == 0)
    {
        /* Intel шлёт #MC всем ядрам: без своих записей ядро — свидетель */
        kformat(summary, size, "no valid MCA bank, MCG_STATUS=0x%llx", (unsigned long long)mcg);
        if (fatal)
            return false;
        wrmsr(MSR_MCG_STATUS, 0);
        return true;
    }

    if (fatal)
        return false; /* статусы остаются для следующей загрузки */

    for (uint32_t i = 0; i < banks; i++)
        if (rdmsr(MSR_MC_STATUS(i)) & MCI_STATUS_VAL)
            wrmsr(MSR_MC_STATUS(i), 0);
    wrmsr(MSR_MCG_STATUS, 0); /* снять MCIP */
    return true;
}
