#ifndef X86_64_ACPI_H
#define X86_64_ACPI_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <boot/bootinfo.h>

#define ACPI_MAX_CPUS 1024
#define ACPI_MAX_IOAPICS 4
#define ACPI_MAX_ISO 16
#define ACPI_MAX_LAPIC_NMI 16
#define ACPI_NMI_ALL_CPUS 0xFFFFFFFFu

/* Логический процессор из MADT */
typedef struct
{
    uint32_t apic_id;  /* Local APIC ID; для x2APIC — полные 32 бита */
    uint32_t processor_id; /* ACPI Processor UID */
    bool enabled;      /* бит 0 поля flags: ядро разрешено к использованию */
    bool online;       /* выставлено после успешного INIT-SIPI-SIPI */
    bool is_bsp;       /* true для ядра, на котором мы стартовали */
} acpi_cpu_t;

/* I/O APIC из MADT */
typedef struct
{
    uint32_t id;       /* APIC ID */
    uint64_t addr;     /* физический адрес MMIO */
    uint32_t gsi_base; /* первый GSI */
} acpi_ioapic_t;

/* Interrupt Source Override из MADT */
typedef struct
{
    uint8_t bus;      /* 0 = ISA */
    uint8_t src_irq;  /* IRQ на шине */
    uint32_t gsi;     /* GSI */
    uint16_t flags;   /* полярность (1:0), триггер (3:2) */
} acpi_iso_t;

/* Local APIC NMI из MADT */
typedef struct
{
    uint32_t processor_uid;
    uint16_t flags; /* MPS INTI flags */
    uint8_t lint;
} acpi_lapic_nmi_t;

typedef struct
{
    uint64_t lapic_base;             /* физический адрес MMIO Local APIC */
    acpi_cpu_t cpus[ACPI_MAX_CPUS];
    uint32_t cpu_count;              /* всего записей type 0 */
    uint32_t enabled_count;          /* из них enabled */
    bool madt_found;
    uint64_t madt_addr;
    uint8_t madt_flags;              /* bit0 = PCAT_COMPAT (есть 8259) */

    acpi_ioapic_t ioapics[ACPI_MAX_IOAPICS];
    uint32_t ioapic_count;

    acpi_iso_t isos[ACPI_MAX_ISO];
    uint32_t iso_count;

    acpi_lapic_nmi_t lapic_nmis[ACPI_MAX_LAPIC_NMI];
    uint32_t lapic_nmi_count;
} acpi_info_t;

/* Разбирает ACPI (RSDP -> RSDT/XSDT -> MADT) с проверкой регионов boot_info.
   bi — карта памяти загрузки (границы/типы регионов, max_phys_addr).
   rsdp_phys — физический адрес RSDP из Multiboot2 (копия в .bss) или 0.
   Возвращает true, если MADT найден; при любой ошибке false (без panic). */
bool acpi_init(const boot_info_t *bi, uint64_t rsdp_phys);

const acpi_info_t *acpi_get_info(void);

/* Физический адрес таблицы по сигнатуре или 0 (валидируется в пределах boot_info). */
uint64_t acpi_find_table(const char *signature);

void acpi_dump_to_serial(void);

#endif /* X86_64_ACPI_H */
