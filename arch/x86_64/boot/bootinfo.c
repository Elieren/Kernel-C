#include <boot/bootinfo.h>
#include "mm/layout.h"
#include "arch/x86_64/boot/mb2/mb2.h"
#include "mm/memmap/memmap.h"
#include <string.h>

static boot_info_t g_boot_info;
static bool g_initialized = false;

#if defined(__x86_64__) || defined(__i386__)
#define RSDP_COPY_MAX 40
static uint8_t g_rsdp_copy[RSDP_COPY_MAX] __attribute__((aligned(16)));
#endif

/* копия RSDP из тега GRUB; возвращает физический адрес копии или 0 */
static uint64_t bootinfo_copy_rsdp(uint64_t src)
{
#if defined(__x86_64__) || defined(__i386__)
    if (src == 0)
        return 0;

    const uint8_t *p = phys_to_virt(src);

    memset(g_rsdp_copy, 0, sizeof(g_rsdp_copy));
    /* ревизия RSDP — байт 15 */
    memcpy(g_rsdp_copy, p, 20);

    if (g_rsdp_copy[15] >= 2)
    {
        uint32_t len = 0;
        memcpy(&len, p + 20, sizeof(len));
        if (len < 36 || len > RSDP_COPY_MAX)
            return 0; /* невалидный RSDP v2 не копируем */
        memcpy(g_rsdp_copy, p, len);
    }

    return virt_to_phys(g_rsdp_copy);
#else
    return src;
#endif
}

boot_info_t *arch_parse_boot_info(uint64_t mb2_addr, uint32_t boot_magic)
{
    if (g_initialized)
    {
        return &g_boot_info;
    }

    memset(&g_boot_info, 0, sizeof(g_boot_info));
    g_boot_info.boot_magic = boot_magic;

    /* Без Multiboot2 не читаем MBI вовсе: kmain напечатает отказ и halt. */
    if (boot_magic != MULTIBOOT2_BOOTLOADER_MAGIC)
    {
        g_initialized = true;
        return &g_boot_info;
    }

    /* Проверяет magic, границы, адрес (identity < 4 GiB), теги и конец списка. */
    if (!mb2_parse(mb2_addr, boot_magic))
    {
        g_initialized = true;
        return &g_boot_info;
    }
    g_boot_info.mb2_valid = true;

    // Копируем framebuffer info
    framebuffer_info_t *mb2_fb = get_framebuffer_info();
    g_boot_info.fb = *mb2_fb;

    // RSDP: копия в .bss
    uint64_t copy = bootinfo_copy_rsdp(get_rsdp_address());
#if defined(__x86_64__) || defined(__i386__)
    g_boot_info.rsdp_copy = copy;
#endif
    g_boot_info.rsdp_addr = copy;

    strncpy(g_boot_info.cmdline, get_cmdline_tag(), sizeof(g_boot_info.cmdline) - 1);
    g_boot_info.cmdline[sizeof(g_boot_info.cmdline) - 1] = '\0';

    const mb2_mmap_t *mm = get_mmap();
    memmap_build(&g_boot_info,
                 (mm && mm->present) ? mm->e : NULL,
                 (mm && mm->present) ? mm->count : 0u,
                 get_modules(), get_module_count(),
                 get_mb2_struct_addr(), get_mb2_total_size());

    g_initialized = true;
    return &g_boot_info;
}

boot_info_t *get_boot_info(void)
{
    return g_initialized ? &g_boot_info : NULL;
}