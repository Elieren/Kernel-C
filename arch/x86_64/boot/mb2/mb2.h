#ifndef MB2_H
#define MB2_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* Multiboot magic values, передаваемые загрузчиком в EAX. */
#define MULTIBOOT1_BOOTLOADER_MAGIC 0x2BADB002u
#define MULTIBOOT2_BOOTLOADER_MAGIC 0x36D76289u

typedef struct __attribute__((packed))
{
    uint32_t type; /* тип тега (например, 8 = framebuffer) */
    uint32_t size; /* общий размер тега в байтах (включая эти 8 байт) */
} mb2_tag_t;

typedef struct
{
    uint64_t addr;   /* физический адрес начала фреймбуфера */
    uint32_t pitch;  /* количество байт в одной строке (0, если неизвестно) */
    uint32_t width;  /* ширина экрана в пикселях */
    uint32_t height; /* высота экрана в пикселях */
    uint8_t bpp;     /* количество бит на пиксель (0, если неизвестно) */
    uint8_t fb_type; /* тип фреймбуфера (например, RGB = 1, текстовый = 2 и т.п.) */
} framebuffer_info_t;

#define MB2_MMAP_TYPE_AVAILABLE 1    /* 1 — доступна ОС */
#define MB2_MMAP_TYPE_RESERVED 2     /* 2 — зарезервировано */
#define MB2_MMAP_TYPE_ACPI_RECLAIM 3 /* 3 — ACPI reclaimable */
#define MB2_MMAP_TYPE_ACPI_NVS 4     /* 4 — ACPI NVS */
#define MB2_MMAP_TYPE_BAD 5          /* 5 — bad RAM */

typedef struct __attribute__((packed))
{
    uint64_t addr;
    uint64_t len;
    uint32_t type;
    uint32_t zero;
} mb2_mmap_entry_t;

typedef struct __attribute__((packed))
{
    uint32_t type;          /* 6 */
    uint32_t size;
    uint32_t entry_size;    /* >= 24 */
    uint32_t entry_version; /* в MB2 2.0 — 0 */
} mb2_tag_mmap_t;

#define MB2_MAX_MMAP_ENTRIES 128

typedef struct
{
    uint64_t addr;
    uint64_t len;
    uint32_t type;
} mb2_mmap_rec_t;

typedef struct
{
    mb2_mmap_rec_t e[MB2_MAX_MMAP_ENTRIES]; /* записи */
    uint32_t count;                         /* число записей */
    bool present;                           /* был тег */
} mb2_mmap_t;

/* физические адреса; по MB2 оба поля 32-битные */
typedef struct
{
    uint64_t start;
    uint64_t end;
} mb2_module_t;

#define MB2_MAX_MODULES 32

/* Разбирает Multiboot2 MBI; false — неверный magic или повреждённая структура. */
bool mb2_parse(uint64_t mb2_addr, uint32_t magic);
framebuffer_info_t *get_framebuffer_info(void);
uint64_t get_rsdp_address(void);
uint64_t get_total_memory(void);
uint64_t fb_calc_size(const framebuffer_info_t *fb);

/* заполняется mb2_parse() */
const mb2_mmap_t *get_mmap(void);
uint32_t get_module_count(void);
const mb2_module_t *get_modules(void);
const char *get_cmdline_tag(void);
uint32_t get_mb2_total_size(void);  /* размер структуры MB2 (для резерва) */
uint64_t get_mb2_struct_addr(void); /* адрес, который передали в mb2_parse() */
bool get_efi_mmap_present(void);    /* был ли тег 17 (EFI memory map) */
bool get_meminfo(uint32_t *lower_kib, uint32_t *upper_kib);


#endif /* MB2_H */
