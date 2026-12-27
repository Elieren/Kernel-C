#ifndef BOOT_BOOTINFO_H
#define BOOT_BOOTINFO_H

#include <stdint.h>
#include <stdbool.h>
#include "arch/x86_64/boot/mb2/mb2.h"

#define BOOT_MAX_REGIONS MB2_MAX_MMAP_ENTRIES

#define BOOT_MEM_USABLE 0   /* отдаём pmm */
#define BOOT_MEM_RESERVED 1 /* нельзя трогать */
#define BOOT_MEM_ACPI 2     /* ACPI reclaimable */
#define BOOT_MEM_ACPI_NVS 3 /* ACPI NVS */
#define BOOT_MEM_BAD 4      /* bad RAM */

/* регион памяти; regions отсортированы, не пересекаются, выровнены на 4 КиБ */
typedef struct
{
    uint64_t base; /* физический адрес */
    uint64_t size; /* размер */
    uint32_t type; /* BOOT_MEM_* */
    uint32_t raw;  /* исходный тип MB2 */
} boot_mem_region_t;

// Полная информация о загрузке
typedef struct
{
    framebuffer_info_t fb;  /* информация о фреймбуфере */
    uint64_t total_memory;  /* == usable_bytes */
    uint64_t usable_bytes;  /* сумма размеров usable-регионов */
    uint64_t max_phys_addr; /* 1 + максимальный физический адрес */
    uint64_t rsdp_addr;     /* физический адрес RSDP */
#if defined(__x86_64__) || defined(__i386__)
    uint64_t rsdp_copy; /* адрес копии RSDP в .bss */
#endif
    char cmdline[256];                           /* командная строка загрузчика */
    boot_mem_region_t regions[BOOT_MAX_REGIONS]; /* отсортированы по base */
    uint32_t region_count;
    uint32_t usable_count;
    uint32_t boot_magic;  /* EAX от загрузчика (Multiboot magic) */
    bool memmap_from_mb2; /* карта из тега 6, а не fallback */
    bool mb2_valid;       /* magic == MB2 и структура MBI прошла проверку */
} boot_info_t;

// Функция, которую реализует каждая архитектура
boot_info_t *arch_parse_boot_info(uint64_t boot_addr, uint32_t boot_magic);

// Глобальная функция для получения информации о загрузке
boot_info_t *get_boot_info(void);

#define FB_TYPE_RGB 1

/* Настоящий линейный фреймбуфер: не EGA-текст 0xB8000, глубина — как умеет драйвер */
static inline bool fb_is_linear(const framebuffer_info_t *fb)
{
    if (!fb)
        return false;
    if (fb->fb_type != FB_TYPE_RGB || !fb->addr || !fb->pitch ||
        fb->width < 320 || fb->height < 200 ||
        (fb->bpp != 24 && fb->bpp != 32))
        return false;
    if (fb->width > 8192 || fb->height > 8192)
        return false;
    uint64_t min_pitch = (uint64_t)fb->width * (fb->bpp / 8);
    if (fb->pitch < min_pitch || fb->pitch > 65536)
        return false;
    if ((uint64_t)fb->pitch * (uint64_t)fb->height > (256ULL << 20))
        return false;
    return true;
}

#endif /* BOOT_BOOTINFO_H */