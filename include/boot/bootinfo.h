#ifndef BOOT_BOOTINFO_H
#define BOOT_BOOTINFO_H

#include <stdint.h>
#include <stdbool.h>
#define BOOT_MAX_REGIONS 128

/* Информация о фреймбуфере (общий формат загрузчика). */
typedef struct
{
    uint64_t addr;   /* физический адрес начала фреймбуфера */
    uint32_t pitch;  /* количество байт в одной строке (0, если неизвестно) */
    uint32_t width;  /* ширина экрана в пикселях */
    uint32_t height; /* высота экрана в пикселях */
    uint8_t bpp;     /* количество бит на пиксель (0, если неизвестно) */
    uint8_t fb_type; /* тип фреймбуфера (например, RGB = 1, текстовый = 2 и т.п.) */
} framebuffer_info_t;

/* Запись карты памяти загрузчика (тип уже переведён в BOOT_MEM_*). */
typedef struct
{
    uint64_t addr;
    uint64_t len;
    uint32_t type; /* BOOT_MEM_* */
    uint32_t raw;  /* исходный тип записи загрузчика */
} boot_mmap_rec_t;

/* Загруженный модуль загрузчика (физические адреса). */
typedef struct
{
    uint64_t start;
    uint64_t end;
} boot_module_t;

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
    uint32_t raw;  /* исходный тип записи загрузчика */
} boot_mem_region_t;

// Полная информация о загрузке
typedef struct
{
    framebuffer_info_t fb;  /* информация о фреймбуфере */
    uint64_t total_memory;  /* == usable_bytes */
    uint64_t usable_bytes;  /* сумма размеров usable-регионов */
    uint64_t max_phys_addr; /* 1 + максимальный физический адрес */
    uint64_t rsdp_addr;     /* физический адрес RSDP */
    uint64_t rsdp_copy;     /* адрес копии RSDP в .bss */
    char cmdline[256];                           /* командная строка загрузчика */
    boot_mem_region_t regions[BOOT_MAX_REGIONS]; /* отсортированы по base */
    uint32_t region_count;
    uint32_t usable_count;
    uint32_t boot_magic;     /* EAX от загрузчика (Multiboot magic) */
    bool memmap_from_loader; /* карта из тега карты памяти, а не fallback */
    bool loader_valid;       /* структура загрузочной информации прошла проверку */
} boot_info_t;

// Функция, которую реализует каждая архитектура
boot_info_t *arch_parse_boot_info(uint64_t boot_addr, uint32_t boot_magic);

// Глобальная функция для получения информации о загрузке
boot_info_t *get_boot_info(void);

#define FB_TYPE_RGB 1

/* Размер фреймбуфера в байтах (с округлением, для резерва памяти). */
uint64_t fb_calc_size(const framebuffer_info_t *fb);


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