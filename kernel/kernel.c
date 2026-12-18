/* kernel.c */
#include <stdint.h>
#include "drivers/input/keyboard/keyboard.h"
#include "drivers/input/mouse/mouse.h"
#include <asm/io.h>
#include <asm/idt.h>
#include "kernel/time/timer.h"
#include "kernel/time/clock/clock.h"
#include "kernel/syscall/syscall.h"
#include "mm/malloc/malloc.h"
#include "lib/string/string.h"
#include "kernel/power/power.h"
#include "kernel/sched/multitask/multitask.h"
#include "kernel/sched/tasks/tasks.h"
#include "fs/fat16/fs.h"
#include <boot/bootinfo.h>
#include "lib/graphics/formatting/formatting.h"
#include "drivers/video/video.h"
#include "lib/graphics/glyphs/english_glyph.h"
#include "drivers/block/ide/ide.h"
#include "drivers/bus/pci/pci.h"
#include "drivers/sound/sound.h"
#include "drivers/serial/serial.h"
#include "kernel/panic/panic.h"
#include <asm/cpu.h>
#include "mm/paging/paging.h"
#include <asm/acpi.h>
#include <asm/smp.h>
#include <asm/lapic.h>
#include <asm/ioapic.h>
#include <asm/mce.h>

/* символы из link.ld */
extern char _heap_start;
extern uint32_t boot_nx_support; /* kernel.asm: 1, если CPU умеет NX */
volatile bool graphics_mode = false;

// ============================================================================
// OPS
// ============================================================================

#if defined(__x86_64__) || defined(__i386__)
extern void ps2_keyboard_register(void);
extern void ps2_mouse_register(void);
extern void pcs_register(void);
extern void ac97_register(void);
extern void vga_register(void);
extern void gfx_register(void);
extern void uart16550_driver_init(void);
#endif

static void serial_banner(const char *s)
{
    serial_write_string(1, s);
}

/*-------------------------------------------------------------
    Основная функция ядра
-------------------------------------------------------------*/
void kmain(uint64_t mb2_addr)
{
    /* Инициализация прерываний и таймера */
    init_system_clock();
#if defined(__x86_64__) || defined(__i386__)
    idt_install();
    init_timer(1000);
    io_write8(0x21, 0xF8); // маска прерываний PIC1
    io_write8(0xA1, 0xEF); // маска прерываний PIC2
#endif

    boot_info_t *info = arch_parse_boot_info(mb2_addr);

    uart16550_driver_init();
    if (serial_init(1, 115200))
        serial_write_string(1, "[serial] ready\n");
    for (uint16_t port = 2; port <= 4; port++)
        serial_init(port, 115200);

#if defined(__x86_64__) || defined(__i386__)
    /* после serial: старые записи банков MCA сначала пишутся в лог */
    mce_init_cpu();
#endif

    if (info->total_memory == 0)
    {
        serial_write_string(1, "\r\n*** EARLY BOOT FATAL: ");
        serial_write_string(1, "MULTIBOOT2_MEMORY_INFO_INVALID");
        serial_write_string(1, "\r\n");

        for (;;)
        {
            halt();
        }
    }

    paging_init(info->total_memory);

    /* Диагностика NX */
    {
        char buf[128];
        kformat(buf, sizeof(buf),
                "[paging] NX: cpuid=%u efer_nxe=%u usable=%u\n",
                (unsigned)(boot_nx_support ? 1u : 0u),
                (unsigned)(paging_nx_enabled() ? 1u : 0u),
                (unsigned)(paging_nx_usable() ? 1u : 0u));
        serial_banner(buf);

        if (!boot_nx_support || !paging_nx_supported())
            serial_banner("[paging] WARNING: CPU has no NX\n");
        else if (!paging_nx_enabled())
            serial_banner("[paging] WARNING: EFER.NXE is clear, NX not used\n");
    }

    scheduler_init();

    /* Устанавливаем конец кучи на конец ОЗУ (с небольшим запасом) */
    uint64_t reserved = 1024 * 1024; /* Резервируем 1 MiB для безопасности */
    uint64_t heap_end = info->total_memory - reserved;

    /* Вычисляем размер кучи по линкер-символам */
    size_t heap_size = (size_t)(heap_end - (uint64_t)(uintptr_t)&_heap_start);

    if (heap_size < (1024 * 1024)) // минимум 1MB для кучи
    {
        panic("INSUFFICIENT_HEAP_SIZE", true, false);
    }

    malloc_init(&_heap_start, heap_size);

    /* Регистрация видеодрайвера на основе наличия framebuffer */
    bool fb_ok = fb_is_linear(&info->fb);

    if (fb_ok)
    {
        /* Framebuffer доступен - используем графический драйвер */
        gfx_register();
        graphics_mode = true;

        char vbuf[48];
        kformat(vbuf, sizeof(vbuf), "[video] %ux%ux%u\n",
                (unsigned)info->fb.width, (unsigned)info->fb.height, (unsigned)info->fb.bpp);
        serial_banner(vbuf);
    }
    else
    {
        /* Framebuffer недоступен - используем текстовый режим VGA */
        vga_register();
    }

    /* Framebuffer — MMIO выше RAM: резервируем в user-таблицах */
    if (fb_ok)
        paging_reserve_kernel_mmio(info->fb.addr,
                                   (size_t)info->fb.pitch * info->fb.height);

    /* Инициализация видео */
    video_init();

    /* Очистим экран чёрный */
    video_clear(0x00000000);

    uint32_t g_screen_width = 0;
    uint32_t g_screen_height = 0;

    /* Настройка разрешения экрана для мыши (только для графического режима) */
    if (fb_ok)
    {
        g_screen_width = info->fb.width;
        g_screen_height = info->fb.height;
    }

    pci_init();

    pcs_register();
    ac97_register();
    sound_init(); /* после pci_init(): AC'97 ищется на PCI */

    ps2_keyboard_register();
    ps2_mouse_register();

    if (keyboard_init())
    {
        keyboard_enable();
    }

    /* Инициализация мыши только если есть framebuffer */
    if (fb_ok && mouse_init())
    {
        /* Устанавливаем границы мыши по размеру экрана */
        mouse_set_bounds(0, 0, g_screen_width - 1, g_screen_height - 1);

        /* Позиционируем курсор в центр экрана */
        mouse_set_position(g_screen_width / 2, g_screen_height / 2);

        mouse_enable();
    }

    ide_disk_t disk;
    ide_init(&disk, IDE_CHANNEL_PRIMARY, 0);

    if (fs_init(&disk) == FS_ERR_NOT_FOUND)
    {
        panic("FILESYSTEM_NOT_FOUND", true, false);
    }

    /* SMP: найти ядра (ACPI MADT) и поднять их. IDT уже загружена, куча работает,
     * прерывания ещё запрещены, чтобы тик не начал планировать до готовности AP. */
    acpi_init(info->rsdp_addr);
    acpi_dump_to_serial();

    /* I/O APIC — до первой user-задачи (MMIO в user-таблицы страниц) */
    if (ioapic_init())
    {
        char buf[64];
        kformat(buf, sizeof(buf), "[ioapic] ready (%u controller(s))\n", (unsigned)acpi_get_info()->ioapic_count);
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

    /* Диск на IRQ14 — до первых задач и до sti */
    if (ide_irq_enable(IDE_CHANNEL_PRIMARY) == IDE_OK)
    {
        char buf[80];
        kformat(buf, sizeof(buf), "[ide] IRQ14 mode enabled (%s)\n",
                ide_irq_route_name(IDE_CHANNEL_PRIMARY));
        serial_banner(buf);
    }
    else
    {
        serial_banner("[ide] IRQ14 mode failed -> polling\n");
    }

    /* COM-порты на IRQ3/IRQ4 — тоже до sti */
    for (uint16_t port = 1; port <= 4; port++)
    {
        if (!serial_is_ready(port))
            continue;

        unsigned irq = (port & 1) ? 4 : 3;
        const char *route = serial_irq_enable(port);
        char buf[64];
        if (route)
            kformat(buf, sizeof(buf), "[serial] COM%u: IRQ%u mode enabled (%s)\n", (unsigned)port, irq, route);
        else
            kformat(buf, sizeof(buf), "[serial] COM%u: polling\n", (unsigned)port);
        serial_banner(buf);
    }

    tasks_init();

    /* Разрешаем прерывания */
    local_irq_enable();

    /* Основной бесконечный цикл ядра */
    for (;;)
    {
        halt();
    }
}