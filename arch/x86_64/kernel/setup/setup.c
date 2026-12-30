/* setup.c — архитектурно-зависимые шаги инициализации ядра x86_64. */

#include <asm/setup.h>
#include <asm/idt.h>
#include <asm/io.h>
#include <asm/mce.h>
#include <asm/paging.h>
#include <asm/tss.h>
#include <asm/acpi.h>
#include <asm/ioapic.h>
#include <asm/smp.h>
#include <asm/cpu.h>
#include "arch/x86_64/boot/mb2/mb2.h"
#include "kernel/panic/panic.h"
#include "kernel/time/timer.h"
#include "mm/layout.h"
#include "lib/graphics/formatting/formatting.h"
#include "drivers/serial/serial.h"

extern uint32_t boot_nx_support; /* kernel.asm: 1, если CPU умеет NX */

extern void uart16550_driver_init(void);
extern void ps2_keyboard_register(void);
extern void ps2_mouse_register(void);
extern void pcs_register(void);
extern void ac97_register(void);
extern void vga_register(void);
extern void gfx_register(void);

static void serial_banner(const char *s)
{
    serial_write_string(1, s);
}

void arch_setup_check_boot_rsp(void)
{
    /* Стек BSP обязан быть в higher-half или direct map. */
    uint64_t rsp;
    __asm__ volatile("mov %%rsp, %0" : "=r"(rsp));
    if (!is_kernel_image_addr(rsp) && !is_direct_map_addr(rsp))
        panic("KM0IN_LOW_RSP", true, false);
}

void arch_setup_early(void)
{
    /* Инициализация прерываний и таймера */
    idt_install();
    init_timer(1000);
    io_write8(0x21, 0xF8); // маска прерываний PIC1
    io_write8(0xA1, 0xEF); // маска прерываний PIC2
    uart16550_driver_init();
}

void arch_setup_check_kernel_entry(const void *entry)
{
    uint64_t rsp;
    __asm__ volatile("mov %%rsp, %0" : "=r"(rsp));

    if (!is_kernel_addr(rsp) || !is_kernel_addr((uint64_t)(uintptr_t)entry))
        panic("KMAIN_LOW_ADDR", true, false);
}

void arch_setup_check_bootinfo(const boot_info_t *info)
{
    if (!info || !info->loader_valid ||
        info->boot_magic != MULTIBOOT2_BOOTLOADER_MAGIC)
    {
        char b[160];

        if (info && info->boot_magic == MULTIBOOT1_BOOTLOADER_MAGIC)
            kformat(b, sizeof(b),
                    "[boot] FATAL: Multiboot1 (0x%X) is not supported; need Multiboot2 (0x%X)\n",
                    (unsigned)info->boot_magic, (unsigned)MULTIBOOT2_BOOTLOADER_MAGIC);
        else if (info && info->boot_magic == MULTIBOOT2_BOOTLOADER_MAGIC)
            kformat(b, sizeof(b),
                    "[boot] FATAL: invalid/malformed Multiboot2 info (rejected by validator)\n");
        else
            kformat(b, sizeof(b),
                    "[boot] FATAL: unsupported boot info magic=0x%X (need Multiboot2 0x%X)\n",
                    (unsigned)(info ? info->boot_magic : 0u),
                    (unsigned)MULTIBOOT2_BOOTLOADER_MAGIC);
        serial_banner(b);

        for (;;)
        {
            halt();
        }
    }
}

void arch_setup_mce_cpu(void)
{
    /* после serial: старые записи банков MCA сначала пишутся в лог */
    mce_init_cpu();
}

void arch_setup_report_nx(void)
{
    char buf[128];

    /* boot_nx_support — в .boot.data, только через direct map. */
    uint32_t nx_cpuid = *(volatile uint32_t *)phys_to_virt(virt_to_phys(&boot_nx_support));

    kformat(buf, sizeof(buf),
            "[paging] NX: cpuid=%u efer_nxe=%u usable=%u\n",
            (unsigned)(nx_cpuid ? 1u : 0u),
            (unsigned)(paging_nx_enabled() ? 1u : 0u),
            (unsigned)(paging_nx_usable() ? 1u : 0u));
    serial_banner(buf);

    if (!nx_cpuid || !paging_nx_supported())
        serial_banner("[paging] WARNING: CPU has no NX\n");
    else if (!paging_nx_enabled())
        serial_banner("[paging] WARNING: EFER.NXE is clear, NX not used\n");
}

void arch_setup_ist_guarded(void)
{
    tss_ist_guarded_init();
}

void arch_setup_video_register(bool linear_fb)
{
    if (linear_fb)
        gfx_register();
    else
        vga_register();
}

void arch_setup_sound_register(void)
{
    pcs_register();
    ac97_register();
}

void arch_setup_input_register(void)
{
    ps2_keyboard_register();
    ps2_mouse_register();
}

void arch_setup_smp(const boot_info_t *info)
{
    /* SMP: найти ядра (ACPI MADT) и поднять их. IDT уже загружена, куча работает,
     * прерывания ещё запрещены, чтобы тик не начал планировать до готовности AP. */
    acpi_init(info, info->rsdp_addr);
    acpi_dump_to_serial();

    /* I/O APIC — до первой user-задачи (MMIO в user-таблицы страниц) */
    if (ioapic_init())
    {
        char buf[64];
        kformat(buf, sizeof(buf), "[ioapic] ready (%u controller(s))\n",
                (unsigned)acpi_get_info()->ioapic_count);
        serial_banner(buf);
    }
    else
    {
        serial_banner("[ioapic] not available -> IRQ14 via 8259 (BSP only)\n");
    }

    uint32_t cpus = smp_init();
    {
        char buf[64];
        kformat(buf, sizeof(buf), "[smp] started: %u cpu(s)\n", (unsigned)cpus);
        serial_banner(buf);
        smp_dump_to_serial();
    }
}

unsigned arch_serial_irq_line(uint16_t port)
{
    return (port & 1) ? 4 : 3;
}
