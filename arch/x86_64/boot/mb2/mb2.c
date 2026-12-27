#include "mb2.h"
#include "mm/layout.h"
#include <string.h>
#include <stdint.h>

/* Константы для работы с Multiboot2 */
#define MB2_TAG_HDR_SIZE 8 /* Размер заголовка тега Multiboot2 (type + size) */
#define MB2_TAG_ALIGN 8    /* Каждый тег выровнен по 8 байт */

#define MB2_TAG_TYPE_END 0           /* Тип тега "конец списка" */
#define MB2_TAG_TYPE_CMDLINE 1       /* Командная строка загрузчика */
#define MB2_TAG_TYPE_MODULE 3        /* Загруженный модуль */
#define MB2_TAG_TYPE_BASIC_MEMINFO 4 /* Basic Memory Information */
#define MB2_TAG_TYPE_MMAP 6          /* Карта памяти (Memory map) */
#define MB2_TAG_TYPE_FRAMEBUFFER 8   /* Тип тега "framebuffer" */
#define MB2_TAG_TYPE_ACPI_OLD 14     /* RSDP v1 (ACPI 1.0) */
#define MB2_TAG_TYPE_ACPI_NEW 15     /* RSDP v2 (ACPI 2.0+) */
#define MB2_TAG_TYPE_EFI_MMAP 17     /* EFI memory map */

/* Возможные минимальные размеры полезной нагрузки тега framebuffer */
#define MB2_FB_PAYLOAD_MINIMAL 8
#define MB2_FB_PAYLOAD_LEGACY 16
#define MB2_FB_PAYLOAD_MODERN 24

/* Минимальный размер RSDP v1 */
#define RSDP_V1_SIZE 20
/* Минимальный размер RSDP v2 */
#define RSDP_V2_SIZE 36

/* Константы для работы с RSDP */
#define RSDP_SIGNATURE "RSD PTR "
#define RSDP_REVISION_OFFSET 15
#define RSDP_LENGTH_OFFSET 20

/* Значения по умолчанию */
#define DEFAULT_FB_SIZE 0x200000 /* 2 MiB */

#define MB2_CMDLINE_MAX 256

/* предел числа записей mmap */
#define MB2_MMAP_MAX_SANE 100000

/* жёсткие границы MBI: структура должна быть в identity-окне 0..4 GiB,
   не пересекать загруженный образ ядра и иметь разумный размер */
#define MB2_MAX_TOTAL_SIZE (1u << 20)
#define MB2_MIN_TOTAL_SIZE 16u
#define MB2_IDENTITY_LIMIT (1ULL << 32)
#define MB2_MIN_ADDR 0x1000ULL

/* Символы образа ядра (link.ld/kernel.asm): нужны, чтобы отличить
   загруженные сегменты от разрешённого gap между .boot.data и .text. */
extern char _kernel_start[];
extern char _kernel_end[];
extern char _text_start[];
extern char boot_image_end[];

static bool ranges_overlap(uint64_t a, uint64_t alen, uint64_t b, uint64_t blen)
{
    if (alen == 0 || blen == 0 || a > UINT64_MAX - alen || b > UINT64_MAX - blen)
        return true;
    return a < b + blen && b < a + alen;
}

static bool mb2_overlaps_kernel(uint64_t addr, uint64_t size)
{
    uint64_t boot_start = virt_to_phys(_kernel_start);
    uint64_t boot_end = virt_to_phys(boot_image_end);
    uint64_t img_start = virt_to_phys(_text_start);
    uint64_t img_end = virt_to_phys(_kernel_end);

    if (boot_end > boot_start && ranges_overlap(addr, size, boot_start, boot_end - boot_start))
        return true;
    if (img_end > img_start && ranges_overlap(addr, size, img_start, img_end - img_start))
        return true;
    return false;
}

/* Глобальная структура с информацией о фреймбуфере */
static framebuffer_info_t fb_info;

/* Глобальная переменная для хранения физического адреса RSDP */
static uint64_t g_rsdp_phys_addr = 0;

/* Глобальная переменная для хранения размера памяти */
static uint64_t g_total_memory = 0;

static uint32_t g_mem_lower_kib = 0;
static uint32_t g_mem_upper_kib = 0;
static bool g_meminfo_present = false;

static mb2_mmap_t g_mmap;

static mb2_module_t g_modules[MB2_MAX_MODULES];
static uint32_t g_module_count = 0;

/* Тег 1: командная строка (копия) */
static char g_cmdline[MB2_CMDLINE_MAX];

/* адрес и размер структуры MB2 */
static uint64_t g_mb2_addr = 0;
static uint32_t g_mb2_total_size = 0;

static bool g_efi_mmap_present = false;

/* Вспомогательная функция - выравнивает значение вверх до 8 байт */
static inline size_t align_up8(size_t x)
{
    return (x + (MB2_TAG_ALIGN - 1)) & ~(MB2_TAG_ALIGN - 1);
}

/* Безопасное чтение 32-битного значения из памяти
   (используется memcpy, чтобы избежать проблем с невыравненными адресами) */
static inline uint32_t read_u32(const void *p)
{
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

/* Безопасное чтение 64-битного значения */
static inline uint64_t read_u64(const void *p)
{
    uint64_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

/* Вычисление контрольной суммы */
static inline uint8_t calc_checksum(const uint8_t *data, size_t len)
{
    uint8_t sum = 0;
    for (size_t i = 0; i < len; i++)
        sum += data[i];
    return sum;
}

/* Проверка валидности RSDP по сигнатуре и контрольной сумме */
static int validate_rsdp(const uint8_t *rsdp_data, size_t size)
{
    /* Минимальный размер для RSDP v1 */
    if (size < RSDP_V1_SIZE)
        return 0;

    /* Проверяем сигнатуру "RSD PTR " */
    if (memcmp(rsdp_data, RSDP_SIGNATURE, 8) != 0)
        return 0;

    /* Проверяем контрольную сумму для первых 20 байт (RSDP v1) */
    if (calc_checksum(rsdp_data, RSDP_V1_SIZE) != 0)
        return 0;

    /* RSDP v2: расширенная контрольная сумма обязательна и должна
       помещаться в тег (иначе копирование выйдет за его границы). */
    uint8_t revision = rsdp_data[RSDP_REVISION_OFFSET];
    if (revision >= 2)
    {
        if (size < RSDP_V2_SIZE)
            return 0;


        uint32_t length = read_u32(rsdp_data + RSDP_LENGTH_OFFSET);

        if (length < RSDP_V2_SIZE || length > size || length > 4096)
            return 0;
        if (calc_checksum(rsdp_data, length) != 0)
            return 0;
    }

    return 1; /* RSDP валиден */
}

/* Обработка ACPI тегов */
static void process_acpi_tag(uint8_t *payload, size_t payload_len,
                             size_t min_size, int is_new_version)
{
    /* Используем только если RSDP v2 не был найден (для ACPI_OLD) */
    if ((!is_new_version && g_rsdp_phys_addr != 0) || payload_len < min_size)
        return;

    /* Валидируем RSDP */
    if (validate_rsdp(payload, payload_len))
    {
        g_rsdp_phys_addr = virt_to_phys(payload);
    }
}

static void process_framebuffer_tag(uint8_t *payload, size_t payload_len)
{
    /* Современный формат: 64-битный адрес + pitch + width + height + bpp + тип */
    if (payload_len >= MB2_FB_PAYLOAD_MODERN)
    {
        uint64_t addr64 = read_u64(payload + 0);
        uint32_t pitch = read_u32(payload + 8);
        uint32_t width = read_u32(payload + 12);
        uint32_t height = read_u32(payload + 16);

        uint8_t bpp = 0;
        uint8_t fbtype = 0;
        memcpy(&bpp, payload + 20, 1);
        memcpy(&fbtype, payload + 21, 1);

        fb_info.addr = addr64;
        fb_info.pitch = pitch;
        fb_info.width = width;
        fb_info.height = height;
        fb_info.bpp = bpp;
        fb_info.fb_type = fbtype;
    }
    /* Старый формат: 32-битный адрес + pitch + width + height */
    else if (payload_len >= MB2_FB_PAYLOAD_LEGACY)
    {
        uint32_t addr32 = read_u32(payload + 0);
        uint32_t pitch = read_u32(payload + 4);
        uint32_t width = read_u32(payload + 8);
        uint32_t height = read_u32(payload + 12);

        fb_info.addr = (uint64_t)addr32;
        fb_info.pitch = pitch;
        fb_info.width = width;
        fb_info.height = height;
        fb_info.bpp = 0;
        fb_info.fb_type = 0;
    }
    else if (payload_len >= MB2_FB_PAYLOAD_MINIMAL)
    {
        uint64_t addr64 = read_u64(payload + 0);
        fb_info.addr = addr64;
        fb_info.pitch = 0;
        fb_info.width = 0;
        fb_info.height = 0;
        fb_info.bpp = 0;
        fb_info.fb_type = 0;
    }
    /* Иначе данных недостаточно - игнорируем */
}

/* Функция вычисляет примерный размер фреймбуфера в байтах.
   Если высота неизвестна - возвращает минимум 2 МиБ. */
uint64_t fb_calc_size(const framebuffer_info_t *fb)
{
    if (!fb)
        return DEFAULT_FB_SIZE;

    /* Если неизвестен pitch (байт на строку) или высота - возвращаем 2 МиБ */
    if (fb->pitch == 0 || fb->height == 0)
        return DEFAULT_FB_SIZE;

    if (fb->height > UINT64_MAX / fb->pitch)
        return DEFAULT_FB_SIZE;

    /* Общий объём памяти, занимаемой изображением */
    uint64_t bytes = (uint64_t)fb->pitch * (uint64_t)fb->height;

    /* Округляем вверх до ближайшего кратного 2 МиБ */
    uint64_t rounded = (bytes + 0x1FFFFF) & ~((uint64_t)0x1FFFFF);
    if (rounded == 0)
        rounded = DEFAULT_FB_SIZE;

    return rounded;
}

/* Обработка тега информации о памяти */
static void process_meminfo_tag(uint8_t *payload, size_t payload_len)
{
    if (payload_len < 8) /* Нужно минимум 8 байт (mem_lower + mem_upper) */
        return;

    uint32_t mem_lower = read_u32(payload + 0); /* в KiB, обычно 640 */
    uint32_t mem_upper = read_u32(payload + 4); /* в KiB, остальная память */

    /* Общий размер в байтах: lower всегда малый, поэтому используем upper */
    g_mem_lower_kib = mem_lower;
    g_mem_upper_kib = mem_upper;
    g_meminfo_present = true;
    g_total_memory = (uint64_t)mem_upper * 1024 + (uint64_t)mem_lower * 1024;
}


static void process_cmdline_tag(const uint8_t *payload, size_t payload_len)
{
    if (payload_len == 0)
        return;

    size_t n = payload_len;
    size_t max_copy = sizeof(g_cmdline) - 1;
    if (n > max_copy)
        n = max_copy;

    memcpy(g_cmdline, payload, n);
    g_cmdline[n] = '\0';
}

static void process_module_tag(const uint8_t *payload, size_t payload_len)
{
    if (payload_len < 8)
        return;

    uint64_t start = (uint64_t)read_u32(payload + 0);
    uint64_t end = (uint64_t)read_u32(payload + 4);

    if (g_module_count < MB2_MAX_MODULES)
    {
        g_modules[g_module_count].start = start;
        g_modules[g_module_count].end = end;
        g_module_count++;
    }
}

static void process_mmap_tag(const uint8_t *payload, size_t payload_len)
{
    if (payload_len < 8)
        return;

    uint32_t entry_size = read_u32(payload + 0);
    if (entry_size < sizeof(mb2_mmap_entry_t)) /* 24 */
        return;

    uint64_t n = (uint64_t)(payload_len - 8) / (uint64_t)entry_size;
    if (n > MB2_MMAP_MAX_SANE) /* мусорный тег */
        return;

    const uint8_t *p = payload + 8;
    for (uint64_t i = 0; i < n; i++, p += entry_size)
    {
        uint64_t addr = read_u64(p + 0);
        uint64_t len = read_u64(p + 8);
        uint32_t type = read_u32(p + 16);

        if (len == 0)
            continue;

        if (g_mmap.count < MB2_MAX_MMAP_ENTRIES)
        {
            g_mmap.e[g_mmap.count].addr = addr;
            g_mmap.e[g_mmap.count].len = len;
            g_mmap.e[g_mmap.count].type = type;
            g_mmap.count++;
        }
    }

    g_mmap.present = true;
}

static void mb2_reset_state(void)
{
    memset(&fb_info, 0, sizeof(fb_info));
    g_rsdp_phys_addr = 0;
    memset(&g_mmap, 0, sizeof(g_mmap));
    memset(g_modules, 0, sizeof(g_modules));
    g_module_count = 0;
    memset(g_cmdline, 0, sizeof(g_cmdline));
    g_mem_lower_kib = 0;
    g_mem_upper_kib = 0;
    g_meminfo_present = false;
    g_total_memory = 0;
    g_efi_mmap_present = false;
    g_mb2_addr = 0;
    g_mb2_total_size = 0;
}


bool mb2_parse(uint64_t mb2_addr, uint32_t magic)
{
    mb2_reset_state();

    if (magic != MULTIBOOT2_BOOTLOADER_MAGIC)
    {
        return false;
    }
    if (mb2_addr < MB2_MIN_ADDR || mb2_addr >= MB2_IDENTITY_LIMIT ||
        (mb2_addr & (MB2_TAG_ALIGN - 1)) != 0 ||
        mb2_addr > MB2_IDENTITY_LIMIT - MB2_TAG_HDR_SIZE)
    {
        return false;
    }


    uint8_t *base = phys_to_virt(mb2_addr);
    uint32_t total_size = read_u32(base + 0);

    if (total_size < MB2_MIN_TOTAL_SIZE ||
        total_size > MB2_MAX_TOTAL_SIZE ||
        (total_size & (MB2_TAG_ALIGN - 1)) != 0 ||
        (uint64_t)total_size > MB2_IDENTITY_LIMIT - mb2_addr)
    {
        return false;
    }

    if (mb2_overlaps_kernel(mb2_addr, total_size))
    {
        return false;
    }

    g_mb2_addr = mb2_addr;
    g_mb2_total_size = total_size;

    const uint64_t end_off = total_size;
    uint64_t off = MB2_TAG_HDR_SIZE;
    bool saw_end = false;
    bool malformed = false;

    while (off < end_off)
    {
        if (end_off - off < MB2_TAG_HDR_SIZE)
        {
            malformed = true;
            break;
        }

        uint8_t *ptr = base + off;
        uint32_t tag_type = read_u32(ptr);
        uint32_t tag_size = read_u32(ptr + 4);


        if (tag_size < MB2_TAG_HDR_SIZE || tag_size > end_off - off)
        {
            malformed = true;
            break;
        }

        uint64_t aligned_size = align_up8((uint64_t)tag_size);
        if (aligned_size < (uint64_t)tag_size || aligned_size > end_off - off)
        {
            malformed = true;
            break;
        }

        uint8_t *payload = ptr + MB2_TAG_HDR_SIZE;
        size_t payload_len = (size_t)tag_size - MB2_TAG_HDR_SIZE;

        if (tag_type == MB2_TAG_TYPE_END)
        {
            if (tag_size != MB2_TAG_HDR_SIZE)
                malformed = true;
            else
                saw_end = true;
            break;
        }

        switch (tag_type)
        {
        case MB2_TAG_TYPE_CMDLINE:
            process_cmdline_tag(payload, payload_len);
            break;

        case MB2_TAG_TYPE_MODULE:
            process_module_tag(payload, payload_len);
            break;

        case MB2_TAG_TYPE_MMAP:
            process_mmap_tag(payload, payload_len);
            break;

        case MB2_TAG_TYPE_FRAMEBUFFER:
            process_framebuffer_tag(payload, payload_len);
            break;

        case MB2_TAG_TYPE_BASIC_MEMINFO:
            process_meminfo_tag(payload, payload_len);
            break;

        /* Тег ACPI v2.0+ (RSDP v2) - предпочтительный */
        case MB2_TAG_TYPE_ACPI_NEW:
            process_acpi_tag(payload, payload_len, RSDP_V2_SIZE, 1);
            break;

        /* Тег ACPI v1.0 (RSDP v1) - используется если v2 не найден */
        case MB2_TAG_TYPE_ACPI_OLD:
            process_acpi_tag(payload, payload_len, RSDP_V1_SIZE, 0);
            break;

        case MB2_TAG_TYPE_EFI_MMAP:
            g_efi_mmap_present = true;
            break;

        /* Все прочие теги игнорируем */
        default:
            break;
        }

        off += aligned_size;
    }

    if (malformed || !saw_end)
    {
        mb2_reset_state();
        return false;
    }

    return true;
}

/* Возвращает указатель на заполненную структуру framebuffer_info */
framebuffer_info_t *get_framebuffer_info(void)
{
    return &fb_info;
}

/* Возвращает физический адрес RSDP (0 если не найден) */
uint64_t get_rsdp_address(void)
{
    return g_rsdp_phys_addr;
}

/* Возвращает общий размер ОЗУ в байтах */
uint64_t get_total_memory(void)
{
    return g_total_memory;
}

const mb2_mmap_t *get_mmap(void)
{
    return &g_mmap;
}

uint32_t get_module_count(void)
{
    return g_module_count;
}

const mb2_module_t *get_modules(void)
{
    return g_modules;
}

const char *get_cmdline_tag(void)
{
    return g_cmdline;
}

uint32_t get_mb2_total_size(void)
{
    return g_mb2_total_size;
}

uint64_t get_mb2_struct_addr(void)
{
    return g_mb2_addr;
}

bool get_efi_mmap_present(void)
{
    return g_efi_mmap_present;
}

bool get_meminfo(uint32_t *lower_kib, uint32_t *upper_kib)
{
    if (lower_kib)
        *lower_kib = g_mem_lower_kib;
    if (upper_kib)
        *upper_kib = g_mem_upper_kib;
    return g_meminfo_present;
}
