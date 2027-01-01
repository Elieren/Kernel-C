/* kernel.c */
#include <stdint.h>
#include <stdbool.h>
#include <asm/setup.h>
#include <asm/cpu.h>
#include "kernel/time/clock/clock.h"
#include "mm/malloc/malloc.h"
#include "mm/memblock/memblock.h"
#include "mm/layout.h"
#include "mm/pmm/pmm.h"
#include "mm/dmap/dmap.h"
#include "mm/mmio/mmio.h"
#include "mm/vmalloc/vmalloc.h"
#include "lib/graphics/formatting/formatting.h"
#include "kernel/sched/multitask/multitask.h"
#include "kernel/sched/tasks/tasks.h"
#include "fs/fat16/fs.h"
#include <boot/bootinfo.h>
#include "drivers/block/ide/ide.h"
#include "drivers/bus/pci/pci.h"
#include "drivers/serial/serial.h"
#include "drivers/video/video.h"
#include "drivers/sound/sound.h"
#include "drivers/input/keyboard/keyboard.h"
#include "drivers/input/mouse/mouse.h"
#include "kernel/panic/panic.h"
#include "mm/paging/paging.h"

volatile bool graphics_mode = false;

/* Первый чанк кучи: 2 МиБ из pmm, дальше куча растёт чанками. */
#define HEAP_INITIAL_ORDER 9u /* 2 МиБ */
#define HEAP_INITIAL_BYTES (1u << (HEAP_INITIAL_ORDER + 12))

// ============================================================================
// OPS
// ============================================================================

static void serial_banner(const char *s)
{
    serial_write_string(1, s);
}

/*-------------------------------------------------------------
    Основная функция ядра
-------------------------------------------------------------*/
void kmain(uint64_t boot_addr, uint32_t boot_magic)
{
    arch_setup_check_boot_rsp();

    /* Инициализация прерываний и таймера */
    init_system_clock();
    arch_setup_early();

    if (serial_init(1, 115200))
        serial_write_string(1, "[serial] ready\n");
    for (uint16_t port = 2; port <= 4; port++)
        serial_init(port, 115200);

    boot_info_t *info = arch_parse_boot_info(boot_addr, boot_magic);

    arch_setup_check_kernel_entry((const void *)kmain);

    arch_setup_check_bootinfo(info);

    arch_setup_mce_cpu();

    if (info->usable_count == 0 || info->usable_bytes == 0)
    {
        serial_write_string(1, "\r\n*** EARLY BOOT FATAL: ");
        serial_write_string(1, "NO_USABLE_MEMORY_REGIONS");
        serial_write_string(1, "\r\n");

        for (;;)
        {
            halt();
        }
    }

    /* Ранний bump-аллокатор до dmap/pmm и sti. */
    memblock_init(info);

    scheduler_init();

    /* Direct map всей RAM и переключение CR3 до pmm: таблицы — из memblock,
       чтобы pmm мог выделять metadata-чанки по всей RAM (в т.ч. выше 4 GiB). */
    dmap_init(info);

    /* Инициализация pmm; metadata-чанки и остаток memblock. */
    pmm_init();

    mmio_init_pat();

    paging_init(info->max_phys_addr);

    /* W^X образа ядра: 4-КиБ листы по секциям link.ld. */
    paging_wx_init();

    arch_setup_report_nx();

    {
        uint64_t heap0 = pmm_alloc_pages(HEAP_INITIAL_ORDER, PMM_ZONE_MASK_KERNEL_PHYS);

        if (!heap0)
            panic("HEAP_INITIAL_CHUNK_FAILED", true, false);

        malloc_init(pmm_phys_to_virt(heap0), HEAP_INITIAL_BYTES);
    }

    vmalloc_init();

    arch_setup_ist_guarded();

    /* Регистрация видеодрайвера на основе наличия framebuffer */
    bool fb_ok = fb_is_linear(&info->fb);

    if (fb_ok)
    {
        /* Framebuffer доступен - используем графический драйвер */
        arch_setup_video_register(true);
        graphics_mode = true;

        char vbuf[48];
        kformat(vbuf, sizeof(vbuf), "[video] %ux%ux%u\n",
                (unsigned)info->fb.width, (unsigned)info->fb.height, (unsigned)info->fb.bpp);
        serial_banner(vbuf);
    }
    else
    {
        /* Framebuffer недоступен - используем текстовый режим VGA */
        arch_setup_video_register(false);
    }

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

    arch_setup_sound_register();
    sound_init(); /* после pci_init(): AC'97 ищется на PCI */

    arch_setup_input_register();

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
    if (fs_volume_was_dirty())
        serial_banner("[fat16] volume was not cleanly unmounted: run fsck/chkdsk\n");

    arch_setup_smp(info);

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

        unsigned irq = arch_serial_irq_line(port);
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