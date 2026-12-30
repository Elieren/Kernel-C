#include <boot/bootinfo.h>
#include "mm/layout.h"
#include "arch/x86_64/boot/mb2/mb2.h"
#include "mm/memmap/memmap.h"
#include <string.h>

static boot_info_t g_boot_info;
static bool g_initialized = false;

#define RSDP_COPY_MAX 40
static uint8_t g_rsdp_copy[RSDP_COPY_MAX] __attribute__((aligned(16)));

/* тип записи MB2 -> BOOT_MEM_* */
static uint32_t map_mb2_type(uint32_t raw)
{
    switch (raw)
    {
    case MB2_MMAP_TYPE_AVAILABLE:
        return BOOT_MEM_USABLE;
    case MB2_MMAP_TYPE_ACPI_RECLAIM:
        return BOOT_MEM_ACPI;
    case MB2_MMAP_TYPE_ACPI_NVS:
        return BOOT_MEM_ACPI_NVS;
    case MB2_MMAP_TYPE_BAD:
        return BOOT_MEM_BAD;
    default:
        return BOOT_MEM_RESERVED;
    }
}

/* копия RSDP из тега GRUB; возвращает физический адрес копии или 0 */
static uint64_t bootinfo_copy_rsdp(uint64_t src)
{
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
    g_boot_info.loader_valid = true;

    // Копируем framebuffer info
    framebuffer_info_t *mb2_fb = get_framebuffer_info();
    g_boot_info.fb = *mb2_fb;

    // RSDP: копия в .bss
    uint64_t copy = bootinfo_copy_rsdp(get_rsdp_address());
    g_boot_info.rsdp_copy = copy;
    g_boot_info.rsdp_addr = copy;

    strncpy(g_boot_info.cmdline, get_cmdline_tag(), sizeof(g_boot_info.cmdline) - 1);
    g_boot_info.cmdline[sizeof(g_boot_info.cmdline) - 1] = '\0';

    boot_mmap_rec_t recs[BOOT_MAX_REGIONS];
    uint32_t rec_count = 0;
    const mb2_mmap_t *mm = get_mmap();
    if (mm && mm->present)
    {
        uint32_t n = mm->count;
        if (n > BOOT_MAX_REGIONS)
            n = BOOT_MAX_REGIONS;
        for (uint32_t i = 0; i < n; i++)
        {
            recs[i].addr = mm->e[i].addr;
            recs[i].len = mm->e[i].len;
            recs[i].type = map_mb2_type(mm->e[i].type);
            recs[i].raw = mm->e[i].type;
        }
        rec_count = n;
    }

    boot_module_t mods[MB2_MAX_MODULES];
    uint32_t mod_count = get_module_count();
    if (mod_count > MB2_MAX_MODULES)
        mod_count = MB2_MAX_MODULES;
    const mb2_module_t *mb2_mods = get_modules();
    for (uint32_t i = 0; i < mod_count; i++)
    {
        mods[i].start = mb2_mods[i].start;
        mods[i].end = mb2_mods[i].end;
    }

    uint32_t mem_lower = 0, mem_upper = 0;
    bool meminfo_present = get_meminfo(&mem_lower, &mem_upper);

    memmap_build(&g_boot_info, recs, rec_count, mods, mod_count,
                 meminfo_present, mem_lower, mem_upper,
                 get_mb2_struct_addr(), get_mb2_total_size());

    g_initialized = true;
    return &g_boot_info;
}

boot_info_t *get_boot_info(void)
{
    return g_initialized ? &g_boot_info : NULL;
}