// fs.c
// Драйвер FAT16, совместимый со спецификацией Microsoft FAT (fatgen103) и драйверами vfat/msdos Linux.
// Layout тома: [BPB, зарезервированные сектора][FAT #1..N][корневой каталог фикс. размера][область данных].
// Подкаталоги — обычные цепочки кластеров с 32-байтными записями, включая "." и "..".
// Поддерживаются LFN, NTRes, DIR_Attr, сектора 512..4096 байт и несколько копий FAT.

#include "fs.h"
#include "fat_tables.h"
#include "lib/string/string.h"
#include "fs/fsd/fsd.h"
#include "kernel/time/clock/clock.h"
#include "kernel/panic/panic.h"
#include "mm/malloc/malloc.h"
#include <stdatomic.h>
#include <stdint.h>
#include <stddef.h>

/* Состояние драйвера глобальное (nodes[], кэш FAT, g_partition_lba) и принадлежит
 * fsd: локов нет, публичные fs_* зовутся только из fs_call() (или до старта fsd).
 * fs_sync() делегирует сам, fs_release_claim() атомарен. */
#define FS_ENTER()                                     \
    do                                                 \
    {                                                  \
        if (!fsd_owns_fs())                            \
            panic("FS_CALL_OUTSIDE_FSD", true, false); \
    } while (0)

/* Реализации */
static int __fs_sync(void);
static int sync_with_heal(void);
static int __fs_format(ide_disk_t *disk);
static int __fs_format_mbr(ide_disk_t *disk, uint32_t partition_start_lba);
static int __fs_init(ide_disk_t *disk);
static int __fs_mkdir(const char *name, int parent);
static int __fs_rmdir(int dir_idx);
static int __fs_create_file(const char *name, const char *ext, int parent, uint16_t *out_cluster);
static int __fs_remove_entry(int idx);
static int __fs_find_in_dir(const char *name, const char *ext, int parent, fs_entry_t *out);
static int __fs_get_all_in_dir(fs_entry_t *out_files, int max_files, int parent);
static int __fs_read(uint16_t first_cluster, void *buf, size_t size);
static int __fs_write(uint16_t first_cluster, const void *buf, size_t size);
static int __fs_write_file_in_dir(const char *name, const char *ext, int parent, const void *data, size_t size);
static int __fs_read_file_in_dir(const char *name, const char *ext, int parent, void *buf, size_t bufsize, size_t *out_size);
static int __fs_get_parent_idx(int idx);
static int __fs_build_path(int idx, char *buf, size_t size);
static int __fs_get_attr(int idx);
static int __fs_set_attr(int idx, uint8_t attr, uint8_t mask);

/* ===================== Параметры и константы формата ===================== */

#define FAT_SECTOR_MIN 512u
#define FAT_SECTOR_MAX 4096u
#define FAT_PHYS_SECTOR 512u

/* 512 записей по 32 Б = 16 КиБ. */
#define ROOT_ENTRY_COUNT 512u

#define RESERVED_SECTORS 1u
#define FORMAT_NUM_FATS 2u

/* 65524 кластера + 2 служебные записи. */
#define FAT_MAX_ENTRIES 65536u
#define FAT_MAX_BYTES (FAT_MAX_ENTRIES * 2u)

/* Не более 65536 записей (2 МиБ). */
#define FAT_DIR_MAX_ENTRIES 65536u
#define FAT_DIR_MAX_BYTES (FAT_DIR_MAX_ENTRIES * 32u)

#define FORMAT_MEDIA 0xF8u
#define BOOT_SIG_EXT 0x29u
#define BOOT_SECTOR_SIGNATURE 0xAA55u

/* Диапазон числа кластеров для FAT16 по спецификации (меньше — FAT12, больше — FAT32). */
#define FAT16_MIN_CLUSTERS 4085u
#define FAT16_MAX_CLUSTERS 65524u
/* Запас 16 кластеров от границ FAT12/FAT16/FAT32. */
#define FORMAT_MIN_CLUSTERS (4085u + 16u)
#define FORMAT_MAX_CLUSTERS (65525u - 17u)

#define FAT1_CLEAN_SHUTDOWN 0x8000u
#define FAT1_NO_HARD_ERROR 0x4000u
#define BPB_STATE_OFFSET 37u /* BS_Reserved1 */
#define BPB_STATE_DIRTY 0x01u

/* Максимум 259 символов UTF-16 + NUL. */
#define FAT_MAX_PATH_UNITS 259u

/* Специальные значения записи FAT. */
#define FAT_BAD_CLUSTER 0xFFF7u
#define FAT_EOC_MIN 0xFFF8u /* 0xFFF8..0xFFFF — конец цепочки кластеров */

/* Атрибуты 32-байтной записи каталога (DIR_Attr). */
#define ATTR_READ_ONLY 0x01u
#define ATTR_HIDDEN 0x02u
#define ATTR_SYSTEM 0x04u
#define ATTR_VOLUME_ID 0x08u
#define ATTR_DIRECTORY 0x10u
#define ATTR_ARCHIVE 0x20u
#define ATTR_LONG_NAME 0x0Fu
#define ATTR_LONG_NAME_MASK 0x3Fu
#define ATTR_RESERVED_MASK 0xC0u
#define ATTR_SETTABLE_MASK (ATTR_READ_ONLY | ATTR_HIDDEN | ATTR_SYSTEM | ATTR_ARCHIVE)

/* Биты DIR_NTRes: регистр короткого имени для показа "file.txt" вместо "FILE.TXT" без LFN. */
#define NTRES_NAME_LOWER 0x08u
#define NTRES_EXT_LOWER 0x10u

#define DIRENT_FREE 0x00u
#define DIRENT_DELETED 0xE5u

#define LFN_MAX_UNITS 255u
#define LFN_MAX_SLOTS 20u
#define LFN_CHARS_PER_SLOT 13u
#define LFN_STORAGE_UNITS (LFN_MAX_SLOTS * LFN_CHARS_PER_SLOT)
#define LFN_MAX_UTF8 (LFN_MAX_UNITS * 4u)
#define LFN_LAST_LONG_ENTRY 0x40u

/* Предел глубины пути в __fs_build_path (стек). */
#define FS_MAX_PATH_DEPTH 128

/* ===================== On-disk структуры ===================== */

/* BIOS Parameter Block (512 Б). */
typedef struct __attribute__((packed))
{
    uint8_t jmp_boot[3];         // 0xEB,0x3C,0x90 — короткий переход, кода загрузки нет
    char oem_name[8];            // название "производителя"
    uint16_t bytes_per_sector;   // 512/1024/2048/4096
    uint8_t sectors_per_cluster; // степень двойки: 1..128
    uint16_t reserved_sector_count;
    uint8_t num_fats;          // обычно 2, допустимо >= 1
    uint16_t root_entry_count; // ROOT_ENTRY_COUNT
    uint16_t total_sectors_16; // используется, если том <65536 секторов, иначе 0
    uint8_t media;             // 0xF0, 0xF8..0xFF
    uint16_t fat_size_16;      // секторов на одну копию FAT
    uint16_t sectors_per_track;
    uint16_t num_heads;
    uint32_t hidden_sectors;
    uint32_t total_sectors_32; // используется, если total_sectors_16 == 0
    uint8_t drive_number;      // 0x80
    uint8_t reserved1;
    uint8_t boot_signature; // 0x29
    uint32_t volume_id;
    char volume_label[11];
    char fs_type[8]; // "FAT16   "
    uint8_t boot_code[448];
    uint16_t signature; // 0xAA55
} fat16_bpb_t;

_Static_assert(sizeof(fat16_bpb_t) == FAT_SECTOR_MIN, "fat16_bpb_t must be exactly 512 bytes");

/* Стандартная 32-байтная запись каталога FAT (короткое имя 8.3). */
typedef struct __attribute__((packed))
{
    uint8_t name[11]; // 8.3, дополнено пробелами; у LFN — LDIR_Ord + LDIR_Name1
    uint8_t attr;
    uint8_t nt_res;
    uint8_t crt_time_tenth;
    uint16_t crt_time;
    uint16_t crt_date;
    uint16_t lst_acc_date;
    uint16_t fst_clus_hi; // старшее слово кластера — всегда 0 в FAT12/16
    uint16_t wrt_time;
    uint16_t wrt_date;
    uint16_t fst_clus_lo; // младшее (и единственное значимое) слово кластера
    uint32_t file_size;
} fat_dirent_t;

_Static_assert(sizeof(fat_dirent_t) == 32, "fat_dirent_t must be exactly 32 bytes");

typedef struct
{
    uint32_t bytes_per_sector;
    uint8_t sectors_per_cluster;
    uint16_t reserved_sectors;
    uint8_t num_fats;
    uint16_t root_entry_count;
    uint32_t fat_size_sectors;
    uint64_t total_sectors;
    uint8_t media;
    uint64_t fat1_lba;
    uint64_t root_dir_lba;
    uint32_t root_dir_sectors;
    uint64_t data_lba;
    uint32_t bytes_per_cluster;
    uint32_t count_of_clusters;
    uint32_t max_cluster;
    uint32_t fat_entry_count;
    uint32_t fat_used_sectors;
} fat16_geo_t;

/* ===================== Внутрисеансовый кэш дескрипторов ===================== */
/* idx (fs.h) — лёгкий кэш-хэндл поверх диска: FAT16 не хранит inode-номеров, единственный устойчивый идентификатор записи — её положение (кластер каталога + слот); nodes[] лишь транслирует handle -> расположение. */
typedef struct
{
    uint8_t used;
    uint8_t is_dir;
    uint8_t attr;
    uint8_t lfn_count;
    int16_t parent;              // idx родителя, -1 для корня
    uint16_t parent_dir_cluster; // 0 = запись лежит в корневом каталоге
    uint32_t dir_slot;           // номер 32-байтной short-записи внутри каталога родителя
    uint32_t entry_slot;         // начало LFN-цепочки (или == dir_slot, если LFN нет)
    uint16_t start_cluster;      // первый кластер данных/содержимого; 0 = не выделен (для корня — всегда 0)
    uint32_t size;
    uint16_t name_units;         // длина имени в символах UTF-16 (для предела длины пути)
    uint16_t acc_date;           // DIR_LstAccDate
    _Atomic uint64_t writer_token; // FS_NO_WRITER или токен writer-описания
} fs_node_t;

static fs_node_t nodes[FS_MAX_ENTRIES];

/* ===================== Глобальное состояние диска/тома ===================== */

static ide_disk_t *g_disk = NULL;
static int fs_initialized = 0;

static uint32_t g_bytes_per_sector = FAT_SECTOR_MIN;
static uint8_t g_sectors_per_cluster;
static uint16_t g_reserved_sectors;
static uint8_t g_num_fats;
static uint16_t g_root_entry_count;
static uint32_t g_fat_size_sectors;
static uint64_t g_total_sectors;
static uint8_t g_media;
static uint32_t g_fat_entry_count; /* = g_count_of_clusters + 2 */
static uint32_t g_max_cluster;     /* = g_count_of_clusters + 1 */
static uint32_t g_fat_used_sectors;
static uint32_t g_count_of_clusters;
static uint32_t g_bytes_per_cluster;

static uint64_t g_fat1_lba;
static uint64_t g_root_dir_lba;
static uint32_t g_root_dir_sectors;
static uint64_t g_data_lba;

static uint16_t fat_table[FAT_MAX_ENTRIES];
static uint16_t fat_on_disk[FAT_MAX_ENTRIES]; /* то, что уже на диске: save_fat() пишет только отличия */
static int fat_unknown;                       /* fat_on_disk недостоверна (сбой записи): писать FAT целиком */
static int fat_dirty = 0;

static int g_dirty_pending;
static int g_marked_dirty;
static int g_was_dirty;
static int g_io_error;
static int g_write_error;

/* Смещение тома от начала диска в 512B-секторах.
   0 — том занимает весь диск с LBA 0 (superfloppy, без таблицы разделов).
   >0 — том это раздел MBR, начинающийся с данного LBA. */
static uint64_t g_partition_lba = 0;
static uint64_t g_partition_sectors = 0;

static uint8_t g_zero_sector[FAT_SECTOR_MAX];

/* Метки посещения кластеров для поиска циклов. */
static uint32_t g_chain_stamp[FAT_MAX_ENTRIES];
static uint32_t g_chain_stamp_gen;

/* ===================== Низкоуровневый ввод-вывод ===================== */

/* Кэш физических секторов: прямое отображение, write-through. */
#define SECTOR_CACHE_WAYS 64u /* степень двойки */

static struct sector_cache_entry
{
    uint64_t lba;
    uint8_t valid;
    uint8_t data[FAT_PHYS_SECTOR];
} g_sector_cache[SECTOR_CACHE_WAYS];

static void sector_cache_reset(void)
{
    for (uint32_t i = 0; i < SECTOR_CACHE_WAYS; ++i)
        g_sector_cache[i].valid = 0;
}

static struct sector_cache_entry *sector_cache_slot(uint64_t lba)
{
    return &g_sector_cache[lba & (SECTOR_CACHE_WAYS - 1u)];
}

static void sector_cache_invalidate_range(uint64_t lba, uint32_t count)
{
    for (uint32_t i = 0; i < SECTOR_CACHE_WAYS; ++i)
    {
        struct sector_cache_entry *e = &g_sector_cache[i];
        if (e->valid && e->lba >= lba && e->lba - lba < count)
            e->valid = 0;
    }
}

static int phys_read_sectors(uint64_t phys, uint32_t count, void *buffer)
{
    if (!g_disk || !fs_initialized || count == 0)
        return FS_ERR_NOT_INITIALIZED;

    if (count == 1)
    {
        struct sector_cache_entry *e = sector_cache_slot(phys);
        if (e->valid && e->lba == phys)
        {
            memcpy(buffer, e->data, FAT_PHYS_SECTOR);
            return FS_OK;
        }

        int rc = ide_read_sectors(g_disk, phys, 1, e->data);
        if (rc != IDE_OK)
        {
            g_io_error = 1;
            e->valid = 0;
            return FS_ERR_DISK_IO;
        }
        e->lba = phys;
        e->valid = 1;
        memcpy(buffer, e->data, FAT_PHYS_SECTOR);
        return FS_OK;
    }

    int rc = ide_read_sectors(g_disk, phys, count, buffer);
    if (rc != IDE_OK)
    {
        g_io_error = 1;
        return FS_ERR_DISK_IO;
    }
    sector_cache_invalidate_range(phys, count);
    return FS_OK;
}

static int phys_write_sectors(uint64_t phys, uint32_t count, const void *buffer)
{
    if (!g_disk || !fs_initialized || count == 0)
        return FS_ERR_NOT_INITIALIZED;

    int rc = ide_write_sectors(g_disk, phys, count, buffer);
    if (rc != IDE_OK)
    {
        g_io_error = 1;
        g_write_error = 1;
        sector_cache_invalidate_range(phys, count);
        return FS_ERR_DISK_IO;
    }

    if (count == 1)
    {
        struct sector_cache_entry *e = sector_cache_slot(phys);
        memcpy(e->data, buffer, FAT_PHYS_SECTOR);
        e->lba = phys;
        e->valid = 1;
    }
    else
    {
        sector_cache_invalidate_range(phys, count);
    }
    return FS_OK;
}

static uint32_t sector_scale(void)
{
    return g_bytes_per_sector / FAT_PHYS_SECTOR;
}

static int disk_read_sectors(uint64_t lba, uint32_t count, void *buffer)
{
    if (!g_disk || !fs_initialized)
        return FS_ERR_NOT_INITIALIZED;
    if (count == 0)
        return FS_OK;
    if (lba > g_total_sectors || count > g_total_sectors - lba)
        return FS_ERR_DISK_IO;

    uint32_t scale = sector_scale();
    uint64_t phys = g_partition_lba + lba * scale;
    uint32_t phys_count = count * scale;
    return phys_read_sectors(phys, phys_count, buffer);
}

static int volume_mark_dirty(void);

static int disk_write_sectors(uint64_t lba, uint32_t count, const void *buffer)
{
    if (!g_disk || !fs_initialized)
        return FS_ERR_NOT_INITIALIZED;
    if (count == 0)
        return FS_OK;
    if (lba > g_total_sectors || count > g_total_sectors - lba)
        return FS_ERR_DISK_IO;

    /* Сначала пометить том грязным, потом писать изменения. */
    if (g_dirty_pending)
    {
        int rc = volume_mark_dirty();
        if (rc != FS_OK)
            return rc;
    }

    uint32_t scale = sector_scale();
    uint64_t phys = g_partition_lba + lba * scale;
    uint32_t phys_count = count * scale;
    return phys_write_sectors(phys, phys_count, buffer);
}

/* ===================== Геометрия тома ===================== */

static int is_power_of_two_u32(uint32_t v)
{
    return v != 0 && (v & (v - 1u)) == 0;
}

static int valid_media(uint8_t media)
{
    return media == 0xF0u || (media >= 0xF8u);
}

/* Проверяет BPB; тип FAT — только по числу кластеров. */
static int compute_geometry(const fat16_bpb_t *bpb, uint64_t volume_bytes, fat16_geo_t *geo)
{
    if (!bpb || !geo)
        return FS_ERR_INVALID_ARG;
    if (bpb->signature != BOOT_SECTOR_SIGNATURE)
        return FS_ERR_NOT_FOUND;

    uint32_t B = bpb->bytes_per_sector;
    if (B != 512u && B != 1024u && B != 2048u && B != 4096u)
        return FS_ERR_NOT_FOUND;

    uint32_t spc = bpb->sectors_per_cluster;
    if (!is_power_of_two_u32(spc) || spc > 128u)
        return FS_ERR_NOT_FOUND;
    uint64_t cluster_bytes64 = (uint64_t)B * spc;
    /* Спецификация: до 32 КиБ, но встречаются 64 КиБ. */
    if (cluster_bytes64 > 65536u)
        return FS_ERR_NOT_FOUND;

    if (bpb->reserved_sector_count == 0)
        return FS_ERR_NOT_FOUND;
    if (bpb->num_fats == 0)
        return FS_ERR_NOT_FOUND;
    if (bpb->root_entry_count == 0)
        return FS_ERR_NOT_FOUND;

    uint64_t root_bytes = (uint64_t)bpb->root_entry_count * 32u;
    if (root_bytes % B != 0)
        return FS_ERR_NOT_FOUND;

    if (!valid_media(bpb->media))
        return FS_ERR_NOT_FOUND;

    if (bpb->fat_size_16 == 0)
        return FS_ERR_NOT_FOUND;

    uint16_t tot16 = bpb->total_sectors_16;
    uint32_t tot32 = bpb->total_sectors_32;
    if (tot16 != 0 && tot32 != 0)
        return FS_ERR_NOT_FOUND;
    if (tot16 == 0 && tot32 == 0)
        return FS_ERR_NOT_FOUND;
    uint64_t tot = tot16 ? (uint64_t)tot16 : (uint64_t)tot32;

    uint32_t fat_sz = bpb->fat_size_16;
    uint64_t root_sec64 = root_bytes / B;
    uint64_t first_root = (uint64_t)bpb->reserved_sector_count + (uint64_t)bpb->num_fats * fat_sz;
    uint64_t first_data = first_root + root_sec64;
    if (tot < first_data)
        return FS_ERR_NOT_FOUND;

    uint64_t data_sec = tot - first_data;
    uint64_t count64 = data_sec / spc;
    if (count64 < FAT16_MIN_CLUSTERS || count64 > FAT16_MAX_CLUSTERS)
        return FS_ERR_NOT_FOUND;

    uint64_t fat_entries64 = count64 + 2u;
    uint64_t fat_need_bytes = fat_entries64 * 2u;
    if ((uint64_t)fat_sz * B < fat_need_bytes)
        return FS_ERR_NOT_FOUND;

    uint64_t used_sec64 = (fat_need_bytes + B - 1u) / B;
    if (used_sec64 == 0 || used_sec64 > fat_sz)
        return FS_ERR_NOT_FOUND;
    if (used_sec64 * B > FAT_MAX_BYTES)
        return FS_ERR_NOT_FOUND;

    if (volume_bytes != 0)
    {
        if ((uint64_t)tot * B > volume_bytes)
            return FS_ERR_NOT_FOUND;
    }

    geo->bytes_per_sector = B;
    geo->sectors_per_cluster = (uint8_t)spc;
    geo->reserved_sectors = bpb->reserved_sector_count;
    geo->num_fats = bpb->num_fats;
    geo->root_entry_count = bpb->root_entry_count;
    geo->fat_size_sectors = fat_sz;
    geo->total_sectors = tot;
    geo->media = bpb->media;
    geo->fat1_lba = bpb->reserved_sector_count;
    geo->root_dir_lba = first_root;
    geo->root_dir_sectors = (uint32_t)root_sec64;
    geo->data_lba = first_data;
    geo->bytes_per_cluster = (uint32_t)cluster_bytes64;
    geo->count_of_clusters = (uint32_t)count64;
    geo->max_cluster = (uint32_t)(count64 + 1u);
    geo->fat_entry_count = (uint32_t)fat_entries64;
    geo->fat_used_sectors = (uint32_t)used_sec64;
    return FS_OK;
}

static void apply_geometry(const fat16_geo_t *geo)
{
    g_bytes_per_sector = geo->bytes_per_sector;
    g_sectors_per_cluster = geo->sectors_per_cluster;
    g_reserved_sectors = geo->reserved_sectors;
    g_num_fats = geo->num_fats;
    g_root_entry_count = geo->root_entry_count;
    g_fat_size_sectors = geo->fat_size_sectors;
    g_total_sectors = geo->total_sectors;
    g_media = geo->media;
    g_fat1_lba = geo->fat1_lba;
    g_root_dir_lba = geo->root_dir_lba;
    g_root_dir_sectors = geo->root_dir_sectors;
    g_data_lba = geo->data_lba;
    g_bytes_per_cluster = geo->bytes_per_cluster;
    g_count_of_clusters = geo->count_of_clusters;
    g_max_cluster = geo->max_cluster;
    g_fat_entry_count = geo->fat_entry_count;
    g_fat_used_sectors = geo->fat_used_sectors;
}

static int valid_cluster(uint32_t cluster)
{
    return cluster >= 2u && cluster <= g_max_cluster;
}

static uint64_t cluster_to_lba(uint16_t cluster)
{
    if (cluster < 2u)
        return UINT64_MAX;
    return g_data_lba + (uint64_t)(uint16_t)(cluster - 2u) * g_sectors_per_cluster;
}

/* Подбирает геометрию под диапазон кластеров FAT16. */
static int choose_layout(uint32_t total_sectors, uint8_t *out_spc, uint16_t *out_fatsz, uint32_t *out_total_used)
{
    static const uint8_t spc_table[] = {1, 2, 4, 8, 16, 32, 64};
    const uint32_t root_dir_sectors = (ROOT_ENTRY_COUNT * 32u + FAT_SECTOR_MIN - 1u) / FAT_SECTOR_MIN;

    for (size_t i = 0; i < sizeof(spc_table); ++i)
    {
        uint8_t spc = spc_table[i];
        uint32_t avail = total_sectors;

        if (avail <= RESERVED_SECTORS + root_dir_sectors)
            continue;

        uint32_t tmp1 = avail - (RESERVED_SECTORS + root_dir_sectors);
        uint32_t tmp2 = 256u * spc + FORMAT_NUM_FATS;
        uint32_t fatsz = (tmp1 + tmp2 - 1u) / tmp2; /* формула из спецификации Microsoft FAT */

        if (fatsz == 0 || fatsz > FAT_MAX_ENTRIES / 256u)
            continue;

        uint32_t data_sectors = avail - (RESERVED_SECTORS + FORMAT_NUM_FATS * fatsz + root_dir_sectors);
        uint32_t clusters = data_sectors / spc;

        if (clusters < FORMAT_MIN_CLUSTERS)
            continue;

        if (clusters > FORMAT_MAX_CLUSTERS)
        {
            clusters = FORMAT_MAX_CLUSTERS;
            data_sectors = clusters * (uint32_t)spc;
            avail = RESERVED_SECTORS + FORMAT_NUM_FATS * fatsz + root_dir_sectors + data_sectors;

            tmp1 = avail - (RESERVED_SECTORS + root_dir_sectors);
            fatsz = (tmp1 + tmp2 - 1u) / tmp2;
            if (fatsz == 0 || fatsz > FAT_MAX_ENTRIES / 256u)
                continue;

            data_sectors = avail - (RESERVED_SECTORS + FORMAT_NUM_FATS * fatsz + root_dir_sectors);
            clusters = data_sectors / spc;
            if (clusters < FORMAT_MIN_CLUSTERS || clusters > FORMAT_MAX_CLUSTERS)
                continue;

            avail = RESERVED_SECTORS + FORMAT_NUM_FATS * fatsz + root_dir_sectors + clusters * (uint32_t)spc;
        }

        *out_spc = spc;
        *out_fatsz = (uint16_t)fatsz;
        *out_total_used = avail;
        return FS_OK;
    }

    return FS_ERR_DISK_TOO_SMALL;
}

/* ===================== Работа с таблицей FAT ===================== */

static uint64_t fat_copy_lba(uint32_t copy)
{
    return g_fat1_lba + (uint64_t)copy * g_fat_size_sectors;
}

static uint32_t chain_gen_start(void)
{
    g_chain_stamp_gen++;
    if (g_chain_stamp_gen == 0)
    {
        memset(g_chain_stamp, 0, sizeof(g_chain_stamp));
        g_chain_stamp_gen = 1;
    }
    return g_chain_stamp_gen;
}

static int chain_visit(uint32_t gen, uint16_t cluster)
{
    if (!valid_cluster(cluster))
        return 0;
    if (g_chain_stamp[cluster] == gen)
        return 0;
    g_chain_stamp[cluster] = gen;
    return 1;
}

/* Следующий кластер/EOC; free/bad в цепочке — ошибка. */
static int fat_next_cluster(uint16_t cluster, uint16_t *next, int *is_eoc)
{
    if (!valid_cluster(cluster))
        return FS_ERR_DISK_IO;
    uint16_t v = fat_table[cluster];
    if (v >= FAT_EOC_MIN)
    {
        *is_eoc = 1;
        return FS_OK;
    }
    if (v == FAT_FREE || v == FAT_BAD_CLUSTER || !valid_cluster(v))
        return FS_ERR_DISK_IO;
    *is_eoc = 0;
    if (next)
        *next = v;
    return FS_OK;
}

/* n-й кластер цепочки; короче n — FS_ERR_INVALID_ARG. */
static int chain_get_cluster(uint16_t start, uint32_t n, uint16_t *out)
{
    if (!valid_cluster(start) || !out)
        return FS_ERR_DISK_IO;
    if (n >= g_count_of_clusters)
        return FS_ERR_INVALID_ARG;

    uint32_t gen = chain_gen_start();
    uint16_t cur = start;
    for (uint32_t i = 0;; ++i)
    {
        if (!valid_cluster(cur) || !chain_visit(gen, cur))
            return FS_ERR_DISK_IO;
        if (i == n)
        {
            *out = cur;
            return FS_OK;
        }
        uint16_t next = 0;
        int eoc = 0;
        int rc = fat_next_cluster(cur, &next, &eoc);
        if (rc != FS_OK)
            return rc;
        if (eoc)
            return FS_ERR_INVALID_ARG;
        cur = next;
    }
}

static int chain_length(uint16_t start, uint32_t *out_len)
{
    if (!valid_cluster(start) || !out_len)
        return FS_ERR_DISK_IO;
    uint32_t gen = chain_gen_start();
    uint32_t n = 0;
    uint16_t cur = start;
    for (;;)
    {
        if (!valid_cluster(cur) || !chain_visit(gen, cur))
            return FS_ERR_DISK_IO;
        n++;
        if (n > g_count_of_clusters)
            return FS_ERR_DISK_IO;
        uint16_t next = 0;
        int eoc = 0;
        int rc = fat_next_cluster(cur, &next, &eoc);
        if (rc != FS_OK)
            return rc;
        if (eoc)
            break;
        cur = next;
    }
    *out_len = n;
    return FS_OK;
}

/* Нужно только каталогам: файл пишется до size явно. */
static int zero_cluster(uint16_t cluster)
{
    if (!valid_cluster(cluster))
        return FS_ERR_DISK_IO;

    uint64_t lba = cluster_to_lba(cluster);
    for (uint32_t i = 0; i < g_sectors_per_cluster; ++i)
    {
        int rc = disk_write_sectors(lba + i, 1, g_zero_sector);
        if (rc != FS_OK)
            return rc;
    }
    return FS_OK;
}

/* Выделяет кластер, ставит EOC; содержимое не трогает. */
static int alloc_cluster(uint16_t *out)
{
    for (uint32_t i = 2; i < g_fat_entry_count; ++i)
    {
        if (fat_table[i] != FAT_FREE)
            continue;
        fat_table[i] = FAT_EOF;
        fat_dirty = 1;
        *out = (uint16_t)i;
        return FS_OK;
    }
    return FS_ERR_NO_FAT_SPACE;
}

static int free_cluster_chain(uint16_t first)
{
    if (first == 0)
        return FS_OK;
    if (!valid_cluster(first))
        return FS_ERR_DISK_IO;

    uint32_t hops = 0;
    uint16_t cur = first;
    for (;;)
    {
        if (!valid_cluster(cur) || ++hops > g_count_of_clusters)
            return FS_ERR_DISK_IO;
        uint16_t next = fat_table[cur];
        fat_table[cur] = FAT_FREE;
        fat_dirty = 1;
        if (next >= FAT_EOC_MIN)
            return FS_OK;
        if (next == FAT_FREE || next == FAT_BAD_CLUSTER || !valid_cluster(next))
            return FS_ERR_DISK_IO;
        cur = next;
    }
}

static int fat_copy_valid(const uint16_t *tbl)
{
    if (!tbl)
        return 0;
    if (tbl[0] != (uint16_t)(0xFF00u | g_media))
        return 0;
    if ((tbl[1] & 0x3FFFu) != 0x3FFFu)
        return 0;

    for (uint32_t i = 2; i < g_fat_entry_count; ++i)
    {
        uint16_t v = tbl[i];
        if (v == FAT_FREE)
            continue;
        if (valid_cluster(v))
            continue;
        if (v == FAT_BAD_CLUSTER || v >= FAT_EOC_MIN)
            continue;
        return 0;
    }
    return 1;
}

/* Выбирает валидную копию FAT и синхронизирует остальные. */
static int load_fat(void)
{
    if (g_fat_used_sectors == 0 || g_fat_used_sectors > g_fat_size_sectors)
        return FS_ERR_DISK_IO;
    size_t used_bytes = (size_t)g_fat_used_sectors * g_bytes_per_sector;
    if (used_bytes > sizeof(fat_table))
        return FS_ERR_DISK_IO;

    memset(fat_table, 0, sizeof(fat_table));
    int have_source = 0;

    for (uint32_t copy = 0; copy < g_num_fats && !have_source; ++copy)
    {
        memset(fat_table, 0, sizeof(fat_table));
        if (disk_read_sectors(fat_copy_lba(copy), g_fat_used_sectors, fat_table) == FS_OK &&
            fat_copy_valid(fat_table))
            have_source = 1;
    }
    if (!have_source)
        return FS_ERR_DISK_IO;

    for (uint32_t copy = 0; copy < g_num_fats; ++copy)
    {
        memset(fat_on_disk, 0, sizeof(fat_on_disk));
        int rc = disk_read_sectors(fat_copy_lba(copy), g_fat_used_sectors, fat_on_disk);
        int same = (rc == FS_OK) && memcmp(fat_on_disk, fat_table, used_bytes) == 0;
        if (!same)
        {
            rc = disk_write_sectors(fat_copy_lba(copy), g_fat_used_sectors, fat_table);
            if (rc != FS_OK)
                return rc;
        }
    }

    memcpy(fat_on_disk, fat_table, used_bytes);
    if (used_bytes < sizeof(fat_on_disk))
        memset((uint8_t *)fat_on_disk + used_bytes, 0, sizeof(fat_on_disk) - used_bytes);
    fat_unknown = 0;
    fat_dirty = 0;
    return FS_OK;
}

/* Записать изменившиеся секторы во все копии FAT. */
static int save_fat(void)
{
    size_t used_bytes = (size_t)g_fat_used_sectors * g_bytes_per_sector;
    if (used_bytes == 0 || used_bytes > sizeof(fat_table))
        return FS_ERR_INVALID_ARG;

    const uint8_t *mem = (const uint8_t *)fat_table;
    uint8_t *disk = (uint8_t *)fat_on_disk;

    for (uint32_t s = 0; s < g_fat_used_sectors; ++s)
    {
        size_t off = (size_t)s * g_bytes_per_sector;
        if (!fat_unknown && memcmp(mem + off, disk + off, g_bytes_per_sector) == 0)
            continue;

        for (uint32_t copy = 0; copy < g_num_fats; ++copy)
        {
            int rc = disk_write_sectors(fat_copy_lba(copy) + s, 1, mem + off);
            if (rc != FS_OK)
            {
                fat_unknown = 1;
                return rc;
            }
        }
        memcpy(disk + off, mem + off, g_bytes_per_sector);
    }

    fat_unknown = 0;
    fat_dirty = 0;
    return FS_OK;
}

static int bpb_set_dirty(int dirty)
{
    uint8_t sector[FAT_PHYS_SECTOR];
    int rc = phys_read_sectors(g_partition_lba, 1, sector);
    if (rc != FS_OK)
        return rc;
    uint8_t state = dirty ? (uint8_t)(sector[BPB_STATE_OFFSET] | BPB_STATE_DIRTY)
                          : (uint8_t)(sector[BPB_STATE_OFFSET] & (uint8_t)~BPB_STATE_DIRTY);
    if (state == sector[BPB_STATE_OFFSET])
        return FS_OK;
    sector[BPB_STATE_OFFSET] = state;
    return phys_write_sectors(g_partition_lba, 1, sector);
}

/* Сбрасывает ClnShut на диске, не записывая изменения из памяти. */
static int volume_mark_dirty(void)
{
    g_dirty_pending = 0;

    int rc = bpb_set_dirty(1);
    if (rc == FS_OK)
    {
        fat_on_disk[1] &= (uint16_t)~FAT1_CLEAN_SHUTDOWN;
        fat_table[1] &= (uint16_t)~FAT1_CLEAN_SHUTDOWN;
        for (uint32_t copy = 0; copy < g_num_fats && rc == FS_OK; ++copy)
            rc = disk_write_sectors(fat_copy_lba(copy), 1, fat_on_disk);
    }

    if (rc != FS_OK)
    {
        g_dirty_pending = 1;
        return rc;
    }
    g_marked_dirty = 1;
    return FS_OK;
}

static void volume_state_reset(void)
{
    g_dirty_pending = 0;
    g_marked_dirty = 0;
    g_was_dirty = 0;
    g_io_error = 0;
    g_write_error = 0;
}

static int __fs_sync(void)
{
    if (!fs_initialized)
        return FS_ERR_NOT_INITIALIZED;
    if (g_io_error && (fat_table[1] & FAT1_NO_HARD_ERROR))
    {
        fat_table[1] &= (uint16_t)~FAT1_NO_HARD_ERROR;
        fat_dirty = 1;
    }
    if (fat_dirty || fat_unknown)
        return save_fat();
    return FS_OK;
}

/* Повторяет синхронизацию один раз; при сбое переписывает FAT целиком. */
static int sync_with_heal(void)
{
    int rc = __fs_sync();
    if (rc != FS_OK)
        (void)__fs_sync();
    return rc;
}

/* Дописывает FAT и снимает грязную метку, если её ставили мы. */
static int __fs_unmount(void)
{
    int rc = __fs_sync();
    if (rc != FS_OK || !g_marked_dirty || g_was_dirty || g_write_error)
        return rc;

    fat_table[1] |= FAT1_CLEAN_SHUTDOWN;
    fat_dirty = 1;
    rc = save_fat();
    if (rc == FS_OK)
        rc = bpb_set_dirty(0);
    if (rc == FS_OK)
        g_marked_dirty = 0;
    return rc;
}

/* ===================== Маленькие little-endian хелперы ===================== */

static uint16_t get_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

/* ===================== Даты/время каталожных записей ===================== */

typedef struct
{
    uint16_t date;
    uint16_t time;
    uint8_t tenth; /* DIR_CrtTimeTenth: 10 мс */
} fat_timestamp_t;

static uint16_t fat_pack_date(int year, int month, int day)
{
    if (year < 1980)
        year = 1980;
    if (year > 2107)
        year = 2107;
    if (month < 1)
        month = 1;
    if (month > 12)
        month = 12;
    if (day < 1)
        day = 1;
    if (day > 31)
        day = 31;
    return (uint16_t)((((year - 1980) & 0x7F) << 9) | ((month & 0xF) << 5) | (day & 0x1F));
}

static uint16_t fat_pack_time(int hour, int min, int sec)
{
    if (hour < 0)
        hour = 0;
    if (hour > 23)
        hour = 23;
    if (min < 0)
        min = 0;
    if (min > 59)
        min = 59;
    if (sec < 0)
        sec = 0;
    if (sec > 59)
        sec = 59;
    return (uint16_t)(((hour & 0x1F) << 11) | ((min & 0x3F) << 5) | ((sec / 2) & 0x1F));
}

static fat_timestamp_t fat_now(void)
{
    fat_timestamp_t ts;
    ts.date = fat_pack_date(system_date.year, system_date.month, system_date.day);
    int ss = system_clock.ss;
    ts.time = fat_pack_time(system_clock.hh, system_clock.mm, ss);
    ts.tenth = (uint8_t)((ss & 1) * 100); /* нечётная секунда: шаг 2 с */
    return ts;
}

/* ===================== Короткие имена (8.3) ===================== */

static int is_valid_sfn_char(unsigned char c)
{
    if (c < 0x20 && c != 0x05)
        return 0;
    switch (c)
    {
    case '"':
    case '*':
    case '+':
    case ',':
    case '.':
    case '/':
    case ':':
    case ';':
    case '<':
    case '=':
    case '>':
    case '?':
    case '[':
    case '\\':
    case ']':
    case '|':
    case ' ':
        return 0;
    default:
        return 1;
    }
}

static int is_dot1_entry(const fat_dirent_t *de)
{
    return de->name[0] == '.' && de->name[1] == ' ';
}

static int is_dot2_entry(const fat_dirent_t *de)
{
    return de->name[0] == '.' && de->name[1] == '.' && de->name[2] == ' ';
}

/* ===================== UTF-8 / UTF-16 и LFN ===================== */

static int utf8_decode_one(const uint8_t *s, size_t len, size_t *used, uint32_t *cp_out)
{
    if (len == 0)
        return 0;
    uint8_t c = s[0];
    if (c < 0x80)
    {
        *cp_out = c;
        *used = 1;
        return 1;
    }
    uint32_t cp;
    size_t n;
    if ((c & 0xE0) == 0xC0)
    {
        cp = c & 0x1F;
        n = 2;
    }
    else if ((c & 0xF0) == 0xE0)
    {
        cp = c & 0x0F;
        n = 3;
    }
    else if ((c & 0xF8) == 0xF0)
    {
        cp = c & 0x07;
        n = 4;
    }
    else
        return 0;
    if (len < n)
        return 0;
    for (size_t i = 1; i < n; ++i)
    {
        if ((s[i] & 0xC0) != 0x80)
            return 0;
        cp = (cp << 6) | (s[i] & 0x3F);
    }
    if (n == 2 && cp < 0x80)
        return 0;
    if (n == 3 && cp < 0x800)
        return 0;
    if (n == 4 && cp < 0x10000)
        return 0;
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
        return 0;
    *cp_out = cp;
    *used = n;
    return 1;
}

/* Проверяет LFN-имя и кодирует в UTF-16LE. */
static int validate_long_name_to_utf16(const char *full, uint16_t *units, size_t max_units, size_t *out_len)
{
    if (!full || !full[0] || !units || !out_len)
        return 0;
    size_t len = strlen(full);
    size_t pos = 0, n = 0;
    while (pos < len)
    {
        size_t used = 0;
        uint32_t cp = 0;
        if (!utf8_decode_one((const uint8_t *)full + pos, len - pos, &used, &cp))
            return 0;
        pos += used;
        if (cp < 0x20 || cp == 0x7F)
            return 0;
        if (cp == '<' || cp == '>' || cp == ':' || cp == '"' || cp == '/' || cp == '\\' || cp == '|' ||
            cp == '?' || cp == '*')
            return 0;
        if (cp <= 0xFFFF)
        {
            if (n + 1 > max_units)
                return 0;
            units[n++] = (uint16_t)cp;
        }
        else
        {
            if (n + 2 > max_units)
                return 0;
            cp -= 0x10000u;
            units[n++] = (uint16_t)(0xD800u | (cp >> 10));
            units[n++] = (uint16_t)(0xDC00u | (cp & 0x3FFu));
        }
    }
    if (n == 0 || n > LFN_MAX_UNITS)
        return 0;
    if (strcmp(full, ".") == 0 || strcmp(full, "..") == 0)
        return 0;
    *out_len = n;
    return 1;
}

static int put_utf8_cp(uint32_t cp, char *out, size_t cap, size_t *pos)
{
    if (cp <= 0x7F)
    {
        if (*pos + 1 >= cap)
            return 0;
        out[(*pos)++] = (char)cp;
    }
    else if (cp <= 0x7FF)
    {
        if (*pos + 2 >= cap)
            return 0;
        out[(*pos)++] = (char)(0xC0 | (cp >> 6));
        out[(*pos)++] = (char)(0x80 | (cp & 0x3F));
    }
    else if (cp <= 0xFFFF)
    {
        if (*pos + 3 >= cap)
            return 0;
        out[(*pos)++] = (char)(0xE0 | (cp >> 12));
        out[(*pos)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[(*pos)++] = (char)(0x80 | (cp & 0x3F));
    }
    else
    {
        if (*pos + 4 >= cap)
            return 0;
        out[(*pos)++] = (char)(0xF0 | (cp >> 18));
        out[(*pos)++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[(*pos)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[(*pos)++] = (char)(0x80 | (cp & 0x3F));
    }
    return 1;
}

static uint32_t fat_upcase(uint32_t c);

/* OEM-байт <-> Unicode для коротких имён. */
static uint32_t oem_to_unicode(uint8_t c)
{
    return c < 0x80 ? c : fat_oem_high[c - 0x80u];
}

static int unicode_to_oem(uint32_t cp)
{
    if (cp < 0x80)
        return (int)cp;
    for (int i = 0; i < 128; ++i)
        if (fat_oem_high[i] == cp)
            return 0x80 + i;
    return -1;
}

/* Строчная буква для флагов DIR_NTRes. */
static uint32_t oem_lower(uint32_t cp)
{
    if (cp >= 'A' && cp <= 'Z')
        return cp + 0x20u;
    if (cp >= 0x80)
        for (int i = 0; i < 128; ++i)
            if (fat_oem_high[i] != cp && fat_upcase(fat_oem_high[i]) == cp)
                return fat_oem_high[i];
    return cp;
}

static void parse_short_part(const uint8_t *in, int n, int lower, char *out, size_t cap)
{
    size_t pos = 0;
    while (n > 0 && in[n - 1] == ' ')
        n--;
    for (int i = 0; i < n; ++i)
    {
        uint32_t cp = oem_to_unicode(in[i]);
        if (lower)
            cp = oem_lower(cp);
        if (!put_utf8_cp(cp, out, cap, &pos))
            break;
    }
    if (cap > 0)
        out[pos] = '\0';
}

/* 8.3 -> name/ext в UTF-8; NTRes задаёт регистр. */
static void parse_short_name(const uint8_t in11[11], uint8_t nt_res, char *name_out, size_t name_cap, char *ext_out, size_t ext_cap)
{
    uint8_t buf[11];
    memcpy(buf, in11, 11);
    if (buf[0] == 0x05)
        buf[0] = 0xE5;

    parse_short_part(buf, 8, nt_res & NTRES_NAME_LOWER, name_out, name_cap);
    parse_short_part(buf + 8, 3, nt_res & NTRES_EXT_LOWER, ext_out, ext_cap);
}

static int lfn_units_to_utf8(const uint16_t *units, uint32_t max_units, char *out, size_t cap)
{
    if (!out || cap == 0)
        return 0;
    size_t out_pos = 0;
    uint32_t i = 0;
    while (i < max_units)
    {
        uint16_t u = units[i];
        if (u == 0x0000 || u == 0xFFFF)
            break;
        uint32_t cp;
        if (u >= 0xD800 && u <= 0xDBFF)
        {
            if (i + 1 >= max_units)
                return 0;
            uint16_t lo = units[i + 1];
            if (lo < 0xDC00 || lo > 0xDFFF)
                return 0;
            cp = 0x10000u + (((uint32_t)u - 0xD800u) << 10) + ((uint32_t)lo - 0xDC00u);
            i += 2;
        }
        else if (u >= 0xDC00 && u <= 0xDFFF)
            return 0;
        else
        {
            cp = u;
            i++;
        }
        if (!put_utf8_cp(cp, out, cap, &out_pos))
            return 0;
    }
    if (out_pos == 0)
        return 0;
    out[out_pos] = '\0';
    return 1;
}

static uint8_t lfn_checksum(const uint8_t short_name[11])
{
    uint8_t sum = 0;
    for (int i = 0; i < 11; ++i)
        sum = (uint8_t)(((sum & 1u) ? 0x80u : 0u) + (sum >> 1) + short_name[i]);
    return sum;
}

static const uint8_t lfn_char_offsets[LFN_CHARS_PER_SLOT] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};

static void lfn_store_units(uint8_t raw[32], const uint16_t *units, size_t units_len)
{
    memset(raw, 0, 32);
    raw[11] = ATTR_LONG_NAME;
    raw[12] = 0;
    raw[26] = 0;
    raw[27] = 0;
    for (size_t i = 0; i < LFN_CHARS_PER_SLOT; ++i)
    {
        uint16_t v = units[i];
        put_le16(raw + lfn_char_offsets[i], v);
    }
    (void)units_len;
}

static void lfn_load_units(const uint8_t raw[32], uint16_t *units)
{
    for (size_t i = 0; i < LFN_CHARS_PER_SLOT; ++i)
        units[i] = get_le16(raw + lfn_char_offsets[i]);
}

/* LFN-записи в порядке 0x40|N ... 0x01. */
static uint32_t lfn_build_entries(const uint16_t *units, size_t units_len, uint8_t checksum,
                                  uint8_t entries[LFN_MAX_SLOTS][32])
{
    size_t slots = (units_len + LFN_CHARS_PER_SLOT - 1u) / LFN_CHARS_PER_SLOT;
    if (slots == 0)
        slots = 1;
    if (slots > LFN_MAX_SLOTS)
        return 0;

    for (size_t phys = 0; phys < slots; ++phys)
    {
        uint8_t ord_num = (uint8_t)(slots - phys);
        size_t chunk = (size_t)ord_num - 1u;
        uint16_t chunk_units[LFN_CHARS_PER_SLOT];
        for (size_t k = 0; k < LFN_CHARS_PER_SLOT; ++k)
        {
            size_t idx = chunk * LFN_CHARS_PER_SLOT + k;
            if (idx < units_len)
                chunk_units[k] = units[idx];
            else if (idx == units_len && units_len < slots * LFN_CHARS_PER_SLOT)
                chunk_units[k] = 0x0000;
            else
                chunk_units[k] = 0xFFFF;
        }
        uint8_t raw[32];
        lfn_store_units(raw, chunk_units, LFN_CHARS_PER_SLOT);
        raw[0] = (uint8_t)(ord_num | (phys == 0 ? LFN_LAST_LONG_ENTRY : 0));
        raw[13] = checksum;
        memcpy(entries[phys], raw, 32);
    }
    return (uint32_t)slots;
}

/* Верхний регистр по таблице BMP; вне BMP не меняется. */
static uint32_t fat_upcase(uint32_t c)
{
    if (c < 0x80)
        return (c >= 'a' && c <= 'z') ? c - 0x20u : c;

    size_t lo = 0, hi = sizeof(fat_upcase_ranges) / sizeof(fat_upcase_ranges[0]);
    while (lo < hi)
    {
        size_t mid = (lo + hi) / 2u;
        if (c < fat_upcase_ranges[mid].first)
            hi = mid;
        else if (c > fat_upcase_ranges[mid].last)
            lo = mid + 1u;
        else if ((c - fat_upcase_ranges[mid].first) % fat_upcase_ranges[mid].step == 0)
            return (uint32_t)((int32_t)c + fat_upcase_ranges[mid].delta);
        else
            break;
    }
    return c;
}

/* Следующий символ имени; не-UTF-8 байты не совпадают с Unicode. */
static uint32_t fat_next_char(const uint8_t **p, size_t *left)
{
    uint32_t cp = 0;
    size_t used = 0;
    if (!utf8_decode_one(*p, *left, &used, &cp))
    {
        cp = 0x110000u + **p;
        used = 1;
    }
    *p += used;
    *left -= used;
    return cp;
}

/* Сравнение без учёта регистра; b задано длиной lb. */
static int fat_name_eq_ci(const char *a, const char *b, size_t lb)
{
    const uint8_t *pa = (const uint8_t *)a, *pb = (const uint8_t *)b;
    size_t la = strlen(a);

    while (la && lb)
        if (fat_upcase(fat_next_char(&pa, &la)) != fat_upcase(fat_next_char(&pb, &lb)))
            return 0;
    return la == 0 && lb == 0;
}

/* Пробелы в начале и конце и точки в конце длинного имени не значимы. */
static const char *fat_trim_name(const char *full, size_t *len)
{
    while (*full == ' ')
        full++;
    size_t n = strlen(full);
    while (n && (full[n - 1] == ' ' || full[n - 1] == '.'))
        n--;
    *len = n;
    return full;
}

/* Копия без незначащих символов; 0 — пусто или не влезает. */
static int fat_normalize_name(const char *full, char *out, size_t cap)
{
    size_t n = 0;
    const char *p = fat_trim_name(full, &n);
    if (n == 0 || n >= cap)
        return 0;
    memmove(out, p, n);
    out[n] = '\0';
    return 1;
}

static uint32_t utf16_units(const char *s)
{
    const uint8_t *p = (const uint8_t *)s;
    size_t left = strlen(s);
    uint32_t n = 0;
    while (left)
        n += fat_next_char(&p, &left) > 0xFFFFu ? 2u : 1u;
    return n;
}

static int build_full_name(const char *name, const char *ext, char *out, size_t cap)
{
    size_t nlen = name ? strlen(name) : 0;
    size_t elen = (ext && ext[0]) ? strlen(ext) : 0;
    if (nlen == 0 || cap == 0)
        return 0;
    if (nlen + (elen ? 1u + elen : 0u) >= cap)
        return 0;
    memcpy(out, name, nlen);
    size_t pos = nlen;
    if (elen)
    {
        out[pos++] = '.';
        memcpy(out + pos, ext, elen);
        pos += elen;
    }
    out[pos] = '\0';
    return 1;
}

/* Делит имя по последней точке на name/ext. */
static void split_display_name(const char *full, char *name, size_t name_cap, char *ext, size_t ext_cap)
{
    size_t len = strlen(full);
    int dot = -1;
    for (size_t i = 1; i < len; ++i)
        if (full[i] == '.')
            dot = (int)i;
    size_t blen = (dot > 0 && (size_t)dot + 1u < len) ? (size_t)dot : len;
    size_t elen = (dot > 0 && (size_t)dot + 1u < len) ? len - (size_t)dot - 1u : 0;

    if (name_cap > 0)
    {
        size_t copy = blen < name_cap - 1u ? blen : name_cap - 1u;
        memcpy(name, full, copy);
        name[copy] = '\0';
    }
    if (ext_cap > 0)
    {
        size_t copy = elen < ext_cap - 1u ? elen : ext_cap - 1u;
        if (elen && dot > 0)
            memcpy(ext, full + dot + 1, copy);
        ext[copy] = '\0';
    }
}

/* ===================== Доступ к 32-байтным записям каталога ===================== */
/* start_cluster == 0 — корневой каталог (фиксированная область после FAT); иначе — цепочка кластеров в области данных. */

static int dirent_read(uint16_t start_cluster, uint32_t slot, fat_dirent_t *out)
{
    if (!out)
        return FS_ERR_INVALID_ARG;
    uint64_t lba;
    uint32_t off;

    if (start_cluster == 0)
    {
        if (slot >= g_root_entry_count)
            return FS_ERR_INVALID_ARG;
        uint64_t byte_off = (uint64_t)slot * 32u;
        lba = g_root_dir_lba + byte_off / g_bytes_per_sector;
        off = (uint32_t)(byte_off % g_bytes_per_sector);
    }
    else
    {
        if (slot >= FAT_DIR_MAX_ENTRIES)
            return FS_ERR_INVALID_ARG;
        uint32_t entries_per_cluster = g_bytes_per_cluster / 32u;
        if (entries_per_cluster == 0)
            return FS_ERR_DISK_IO;
        uint32_t cl_index = slot / entries_per_cluster;
        uint32_t off_in_cl = slot % entries_per_cluster;

        uint16_t cl = 0;
        int rc = chain_get_cluster(start_cluster, cl_index, &cl);
        if (rc == FS_ERR_INVALID_ARG)
            return FS_ERR_INVALID_ARG;
        if (rc != FS_OK)
            return rc;

        uint32_t byte_off = off_in_cl * 32u;
        uint64_t cl_lba = cluster_to_lba(cl);
        if (cl_lba == UINT64_MAX)
            return FS_ERR_DISK_IO;
        lba = cl_lba + byte_off / g_bytes_per_sector;
        off = byte_off % g_bytes_per_sector;
    }

    uint8_t buf[FAT_SECTOR_MAX];
    int rc = disk_read_sectors(lba, 1, buf);
    if (rc != FS_OK)
        return rc;

    memcpy(out, buf + off, sizeof(fat_dirent_t));
    return FS_OK;
}

static int dirent_write(uint16_t start_cluster, uint32_t slot, const fat_dirent_t *in)
{
    if (!in)
        return FS_ERR_INVALID_ARG;
    uint64_t lba;
    uint32_t off;

    if (start_cluster == 0)
    {
        if (slot >= g_root_entry_count)
            return FS_ERR_INVALID_ARG;
        uint64_t byte_off = (uint64_t)slot * 32u;
        lba = g_root_dir_lba + byte_off / g_bytes_per_sector;
        off = (uint32_t)(byte_off % g_bytes_per_sector);
    }
    else
    {
        if (slot >= FAT_DIR_MAX_ENTRIES)
            return FS_ERR_INVALID_ARG;
        uint32_t entries_per_cluster = g_bytes_per_cluster / 32u;
        if (entries_per_cluster == 0)
            return FS_ERR_DISK_IO;
        uint32_t cl_index = slot / entries_per_cluster;
        uint32_t off_in_cl = slot % entries_per_cluster;

        uint16_t cl = 0;
        int rc = chain_get_cluster(start_cluster, cl_index, &cl);
        if (rc == FS_ERR_INVALID_ARG)
            return FS_ERR_INVALID_ARG;
        if (rc != FS_OK)
            return rc;

        uint32_t byte_off = off_in_cl * 32u;
        uint64_t cl_lba = cluster_to_lba(cl);
        if (cl_lba == UINT64_MAX)
            return FS_ERR_DISK_IO;
        lba = cl_lba + byte_off / g_bytes_per_sector;
        off = byte_off % g_bytes_per_sector;
    }

    uint8_t buf[FAT_SECTOR_MAX];
    int rc = disk_read_sectors(lba, 1, buf);
    if (rc != FS_OK)
        return rc;

    memcpy(buf + off, in, sizeof(fat_dirent_t));
    return disk_write_sectors(lba, 1, buf);
}

/* Разобранная запись каталога (с LFN). */
typedef struct
{
    fat_dirent_t de;
    uint32_t short_slot;
    uint32_t entry_slot;
    uint8_t lfn_count;
    uint8_t has_lfn;
    char long_name[LFN_MAX_UTF8 + 1u];
} fat_dir_info_t;

/* Следующая запись (с LFN): 1 — найдена, 0 — конец, <0 — ошибка. */
static int dir_scan_entry(uint16_t start_cluster, uint32_t *slot, fat_dir_info_t *out)
{
    if (!slot || !out)
        return FS_ERR_INVALID_ARG;

    int pending = 0;
    uint32_t lfn_start = 0;
    uint32_t lfn_total = 0;
    uint32_t lfn_expected = 0;
    uint8_t lfn_cksum = 0;
    uint16_t lfn_units[LFN_STORAGE_UNITS];

    for (;;)
    {
        uint32_t s = *slot;
        fat_dirent_t de;
        int rc = dirent_read(start_cluster, s, &de);
        if (rc == FS_ERR_INVALID_ARG)
            return 0;
        if (rc != FS_OK)
            return -1;

        if (de.name[0] == DIRENT_FREE)
            return 0;

        *slot = s + 1u;

        if (de.name[0] == DIRENT_DELETED)
        {
            pending = 0;
            continue;
        }

        uint8_t attr = de.attr;
        if ((attr & ATTR_LONG_NAME_MASK) == ATTR_LONG_NAME)
        {
            const uint8_t *raw = (const uint8_t *)&de;
            uint8_t ord = raw[0];
            uint8_t type = raw[12];
            uint8_t cksum = raw[13];
            uint8_t seq_num = (uint8_t)(ord & 0x3Fu);

            if (type != 0 || seq_num == 0 || seq_num > LFN_MAX_SLOTS)
            {
                pending = 0;
                continue;
            }

            if (ord & LFN_LAST_LONG_ENTRY)
            {
                pending = 1;
                lfn_start = s;
                lfn_total = seq_num;
                lfn_expected = seq_num;
                lfn_cksum = cksum;
                for (uint32_t i = 0; i < LFN_STORAGE_UNITS; ++i)
                    lfn_units[i] = 0xFFFF;

                uint16_t chunk[LFN_CHARS_PER_SLOT];
                lfn_load_units(raw, chunk);
                size_t base = ((size_t)seq_num - 1u) * LFN_CHARS_PER_SLOT;
                if (base + LFN_CHARS_PER_SLOT > LFN_STORAGE_UNITS)
                {
                    pending = 0;
                    continue;
                }
                memcpy(&lfn_units[base], chunk, sizeof(chunk));
                lfn_expected--;
            }
            else
            {
                if (!pending || lfn_expected == 0 || seq_num != lfn_expected || cksum != lfn_cksum)
                {
                    pending = 0;
                    continue;
                }
                uint16_t chunk[LFN_CHARS_PER_SLOT];
                lfn_load_units(raw, chunk);
                size_t base = ((size_t)seq_num - 1u) * LFN_CHARS_PER_SLOT;
                if (base + LFN_CHARS_PER_SLOT > LFN_STORAGE_UNITS)
                {
                    pending = 0;
                    continue;
                }
                memcpy(&lfn_units[base], chunk, sizeof(chunk));
                lfn_expected--;
            }
            continue;
        }

        uint8_t attr18 = attr & (ATTR_DIRECTORY | ATTR_VOLUME_ID);
        if (attr18 == ATTR_VOLUME_ID)
        {
            pending = 0;
            continue;
        }
        if (attr18 == (ATTR_DIRECTORY | ATTR_VOLUME_ID))
        {
            pending = 0;
            continue;
        }

        memset(out, 0, sizeof(*out));
        out->de = de;
        out->short_slot = s;
        out->entry_slot = s;
        out->lfn_count = 0;
        out->has_lfn = 0;

        if (pending && lfn_expected == 0 && lfn_total > 0 && lfn_start + lfn_total == s &&
            lfn_checksum(de.name) == lfn_cksum)
        {
            uint32_t avail_units = lfn_total * LFN_CHARS_PER_SLOT;
            if (avail_units > LFN_STORAGE_UNITS)
                avail_units = LFN_STORAGE_UNITS;
            if (lfn_units_to_utf8(lfn_units, avail_units, out->long_name, sizeof(out->long_name)))
            {
                out->has_lfn = 1;
                out->entry_slot = lfn_start;
                out->lfn_count = (uint8_t)lfn_total;
            }
        }
        pending = 0;
        return 1;
    }
}

/* Имя записи: LFN или SFN с учётом NTRes. */
static void dir_info_full_name(const fat_dir_info_t *info, char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
    if (info->has_lfn)
    {
        size_t n = strlen(info->long_name);
        if (n >= cap)
            n = cap - 1u;
        memcpy(out, info->long_name, n);
        out[n] = '\0';
        return;
    }
    char nb[FS_NAME_MAX];
    char eb[FS_EXT_MAX];
    parse_short_name(info->de.name, info->de.nt_res, nb, sizeof(nb), eb, sizeof(eb));
    if (eb[0])
    {
        size_t nlen = strlen(nb);
        size_t elen = strlen(eb);
        size_t total = nlen + 1u + elen;
        if (total >= cap)
            total = cap - 1u;
        size_t pos = 0;
        for (size_t i = 0; i < nlen && pos < total; ++i)
            out[pos++] = nb[i];
        if (pos < total)
            out[pos++] = '.';
        for (size_t i = 0; i < elen && pos < total; ++i)
            out[pos++] = eb[i];
        out[pos] = '\0';
    }
    else
    {
        size_t n = strlen(nb);
        if (n >= cap)
            n = cap - 1u;
        memcpy(out, nb, n);
        out[n] = '\0';
    }
}

static void dir_info_to_name_ext(const fat_dir_info_t *info, char *name, size_t name_cap, char *ext, size_t ext_cap)
{
    if (info->has_lfn)
    {
        split_display_name(info->long_name, name, name_cap, ext, ext_cap);
        return;
    }
    parse_short_name(info->de.name, info->de.nt_res, name, name_cap, ext, ext_cap);
}

/* ===================== Слоты каталогов, LFN-алиасы ===================== */

static int dir_capacity(uint16_t start_cluster, uint32_t *out_cap)
{
    if (!out_cap)
        return FS_ERR_INVALID_ARG;
    if (start_cluster == 0)
    {
        *out_cap = g_root_entry_count;
        return FS_OK;
    }
    uint32_t clusters = 0;
    int rc = chain_length(start_cluster, &clusters);
    if (rc != FS_OK)
        return rc;
    uint32_t entries_per_cluster = g_bytes_per_cluster / 32u;
    if (entries_per_cluster == 0 || clusters > FAT_DIR_MAX_ENTRIES / entries_per_cluster)
        return FS_ERR_DISK_IO;
    *out_cap = clusters * entries_per_cluster;
    return FS_OK;
}

static int is_dot_short_name(const uint8_t name[11])
{
    if (name[0] == '.' && name[1] == ' ')
        return 1;
    if (name[0] == '.' && name[1] == '.' && name[2] == ' ')
        return 1;
    return 0;
}

/* 1 — пуст, 0 — не пуст, <0 — ошибка. */
static int dir_is_empty(uint16_t start_cluster)
{
    uint32_t cap = 0;
    int rc = dir_capacity(start_cluster, &cap);
    if (rc != FS_OK)
        return rc;
    for (uint32_t s = 0; s < cap; ++s)
    {
        fat_dirent_t de;
        rc = dirent_read(start_cluster, s, &de);
        if (rc == FS_ERR_INVALID_ARG)
            break;
        if (rc != FS_OK)
            return rc;
        if (de.name[0] == DIRENT_FREE)
            break;
        if (de.name[0] == DIRENT_DELETED)
            continue;
        if (is_dot_short_name(de.name))
            continue;
        /* LFN без short-записи и метка тома — не файлы. */
        if ((de.attr & ATTR_LONG_NAME_MASK) == ATTR_LONG_NAME)
            continue;
        if ((de.attr & (ATTR_DIRECTORY | ATTR_VOLUME_ID)) == ATTR_VOLUME_ID)
            continue;
        return 0;
    }
    return 1;
}

static int dir_mark_deleted_range(uint16_t start_cluster, uint32_t start_slot, uint32_t count, int delete_all)
{
    for (uint32_t i = 0; i < count; ++i)
    {
        fat_dirent_t de;
        int rc = dirent_read(start_cluster, start_slot + i, &de);
        if (rc == FS_ERR_INVALID_ARG)
            return FS_ERR_DISK_IO;
        if (rc != FS_OK)
            return rc;
        if (!delete_all && (de.attr & ATTR_LONG_NAME_MASK) != ATTR_LONG_NAME)
            continue;
        if (de.name[0] == DIRENT_DELETED || de.name[0] == DIRENT_FREE)
            continue;
        de.name[0] = DIRENT_DELETED;
        rc = dirent_write(start_cluster, start_slot + i, &de);
        if (rc != FS_OK)
            return rc;
    }
    return FS_OK;
}

/* Удаляет LFN-цепочки без валидной short-записи. */
static int dir_cleanup_orphans(uint16_t start_cluster)
{
    uint32_t cap = 0;
    int rc = dir_capacity(start_cluster, &cap);
    if (rc != FS_OK)
        return rc;

    uint32_t s = 0;
    while (s < cap)
    {
        fat_dirent_t de;
        rc = dirent_read(start_cluster, s, &de);
        if (rc == FS_ERR_INVALID_ARG)
            break;
        if (rc != FS_OK)
            return rc;
        if (de.name[0] == DIRENT_FREE)
            break;
        if (de.name[0] == DIRENT_DELETED)
        {
            s++;
            continue;
        }
        if ((de.attr & ATTR_LONG_NAME_MASK) != ATTR_LONG_NAME)
        {
            s++;
            continue;
        }

        uint32_t run_start = s;
        uint32_t count = 0;
        int valid = 1;
        uint32_t expect = 0;
        uint8_t cksum = 0;

        while (s < cap)
        {
            rc = dirent_read(start_cluster, s, &de);
            if (rc == FS_ERR_INVALID_ARG)
                break;
            if (rc != FS_OK)
                return rc;
            if (de.name[0] == DIRENT_FREE || de.name[0] == DIRENT_DELETED ||
                (de.attr & ATTR_LONG_NAME_MASK) != ATTR_LONG_NAME)
                break;
            const uint8_t *raw = (const uint8_t *)&de;
            uint8_t ord = raw[0];
            uint32_t seq = ord & 0x3Fu;
            uint8_t type = raw[12];
            uint8_t ck = raw[13];
            if (count == 0)
            {
                if (!(ord & LFN_LAST_LONG_ENTRY) || seq == 0 || seq > LFN_MAX_SLOTS || type != 0)
                    valid = 0;
                expect = seq;
                cksum = ck;
            }
            else
            {
                if ((ord & LFN_LAST_LONG_ENTRY) || seq == 0 || seq != expect || type != 0 || ck != cksum)
                    valid = 0;
            }
            if (seq != expect || seq == 0)
                valid = 0;
            else
                expect--;
            count++;
            s++;
        }

        if (!valid || count == 0 || expect != 0 || s >= cap)
        {
            valid = 0;
        }
        else
        {
            fat_dirent_t next;
            rc = dirent_read(start_cluster, s, &next);
            if (rc == FS_ERR_INVALID_ARG)
            {
                valid = 0;
            }
            else if (rc != FS_OK)
            {
                return rc;
            }
            else
            {
                uint8_t attr18 = next.attr & (ATTR_DIRECTORY | ATTR_VOLUME_ID);
                if (next.name[0] == DIRENT_FREE || next.name[0] == DIRENT_DELETED ||
                    (next.attr & ATTR_LONG_NAME_MASK) == ATTR_LONG_NAME ||
                    attr18 == ATTR_VOLUME_ID || attr18 == (ATTR_DIRECTORY | ATTR_VOLUME_ID) ||
                    lfn_checksum(next.name) != cksum)
                    valid = 0;
            }
        }

        if (!valid)
        {
            rc = dir_mark_deleted_range(start_cluster, run_start, count, 1);
            if (rc != FS_OK)
                return rc;
        }
        if (count == 0)
            s++;
    }
    return FS_OK;
}

/* Ищет count свободных слотов (0x00/0xE5), растит каталог.
   out_zero_slot — новый конец каталога или UINT32_MAX. */
static int dir_alloc_slots(uint16_t start_cluster, uint32_t count, uint32_t *out_slot, uint32_t *out_zero_slot)
{
    if (!out_slot || !out_zero_slot || count == 0 || count > LFN_MAX_SLOTS + 1u)
        return FS_ERR_INVALID_ARG;
    *out_zero_slot = UINT32_MAX;

    int rc = dir_cleanup_orphans(start_cluster);
    if (rc != FS_OK)
        return rc;

    uint32_t epc = g_bytes_per_cluster / 32u;
    if (epc == 0)
        return FS_ERR_DISK_IO;

    uint32_t cap = 0;
    uint32_t clusters = 0;
    if (start_cluster == 0)
    {
        cap = g_root_entry_count;
    }
    else
    {
        rc = chain_length(start_cluster, &clusters);
        if (rc != FS_OK)
            return rc;
        if (clusters > FAT_DIR_MAX_ENTRIES / epc)
            return FS_ERR_DISK_IO;
        cap = clusters * epc;
    }

    uint32_t run_start = 0;
    uint32_t run_len = 0;
    uint32_t old_end = UINT32_MAX;
    int found = 0;

    for (uint32_t s = 0; s < cap;)
    {
        fat_dirent_t de;
        rc = dirent_read(start_cluster, s, &de);
        if (rc == FS_ERR_INVALID_ARG)
            break;
        if (rc != FS_OK)
            return rc;

        if (de.name[0] == DIRENT_FREE)
        {
            old_end = s;
            if (run_len == 0)
                run_start = s;
            run_len += cap - s;
            if (run_len >= count)
                found = 1;
            break;
        }
        if (de.name[0] == DIRENT_DELETED)
        {
            if (run_len == 0)
                run_start = s;
            run_len++;
            if (run_len >= count)
            {
                found = 1;
                break;
            }
            s++;
            continue;
        }
        run_len = 0;
        s++;
    }

    if (found)
    {
        *out_slot = run_start;
        uint32_t end = run_start + count;
        if (old_end != UINT32_MAX && end > old_end && end < cap)
            *out_zero_slot = end;
        return FS_OK;
    }

    if (start_cluster == 0)
        return FS_ERR_NO_SPACE;

    uint32_t tail_free_len = run_len;
    uint32_t tail_start = tail_free_len > 0 ? cap - tail_free_len : cap;
    uint32_t old_cap = cap;
    uint32_t need = count > tail_free_len ? count - tail_free_len : 0;
    uint32_t new_clusters = (need + epc - 1u) / epc;
    if (new_clusters == 0)
        new_clusters = 1;
    if (clusters + new_clusters > FAT_DIR_MAX_ENTRIES / epc)
        return FS_ERR_NO_SPACE;
    if ((uint64_t)(clusters + new_clusters) * g_bytes_per_cluster > FAT_DIR_MAX_BYTES)
        return FS_ERR_NO_SPACE;

    uint32_t gen = chain_gen_start();
    uint16_t tail = start_cluster;
    for (;;)
    {
        if (!valid_cluster(tail) || !chain_visit(gen, tail))
            return FS_ERR_DISK_IO;
        uint16_t next = 0;
        int eoc = 0;
        rc = fat_next_cluster(tail, &next, &eoc);
        if (rc != FS_OK)
            return rc;
        if (eoc)
            break;
        tail = next;
    }

    uint16_t first_new = 0;
    uint16_t last_new = 0;
    for (uint32_t i = 0; i < new_clusters; ++i)
    {
        uint16_t nc = 0;
        rc = alloc_cluster(&nc);
        if (rc == FS_OK)
        {
            rc = zero_cluster(nc);
            if (rc != FS_OK)
                (void)free_cluster_chain(nc);
        }
        if (rc != FS_OK)
        {
            if (first_new)
            {
                fat_table[tail] = FAT_EOF;
                fat_dirty = 1;
                free_cluster_chain(first_new);
            }
            return rc;
        }
        if (!first_new)
            first_new = nc;
        if (last_new)
        {
            fat_table[last_new] = nc;
            fat_dirty = 1;
        }
        else
        {
            fat_table[tail] = nc;
            fat_dirty = 1;
        }
        last_new = nc;
    }

    /* FAT раньше каталога: при сбое останутся лишь потерянные кластеры. */
    rc = sync_with_heal();
    if (rc != FS_OK)
    {
        fat_table[tail] = FAT_EOF;
        fat_dirty = 1;
        (void)free_cluster_chain(first_new);
        (void)sync_with_heal();
        return rc;
    }

    cap = old_cap + new_clusters * epc;
    *out_slot = tail_free_len > 0 ? tail_start : old_cap;
    uint32_t end = *out_slot + count;
    if (old_end != UINT32_MAX && end > old_end && end < cap)
        *out_zero_slot = end;
    return FS_OK;
}

static int dir_write_entry_slots(uint16_t start_cluster, uint32_t slot,
                                 const uint8_t lfn_entries[LFN_MAX_SLOTS][32], uint32_t lfn_count,
                                 const fat_dirent_t *short_de, uint32_t zero_slot)
{
    for (uint32_t i = 0; i < lfn_count; ++i)
    {
        fat_dirent_t tmp;
        memcpy(&tmp, lfn_entries[i], 32);
        int rc = dirent_write(start_cluster, slot + i, &tmp);
        if (rc != FS_OK)
        {
            dir_mark_deleted_range(start_cluster, slot, i + 1u, 1);
            return rc;
        }
    }
    int rc = dirent_write(start_cluster, slot + lfn_count, short_de);
    if (rc != FS_OK)
    {
        dir_mark_deleted_range(start_cluster, slot, lfn_count, 1);
        return rc;
    }
    if (zero_slot != UINT32_MAX)
    {
        fat_dirent_t z;
        memset(&z, 0, sizeof(z));
        rc = dirent_write(start_cluster, zero_slot, &z);
        if (rc != FS_OK)
        {
            dir_mark_deleted_range(start_cluster, slot, lfn_count + 1u, 1);
            return rc;
        }
    }
    return FS_OK;
}

/* Строит 8.3 в OEM-кодировке; 0 — непредставимо. */
static int sfn_from_name(const char *full, size_t len, uint8_t out11[11])
{
    size_t dot = 0;
    for (size_t i = 1; i < len; ++i)
        if (full[i] == '.')
            dot = i;

    memset(out11, ' ', 11);
    const uint8_t *p = (const uint8_t *)full;
    size_t left = len, off = 0, pos = 0, cap = 8;
    while (left)
    {
        if (dot && (size_t)((const char *)p - full) == dot)
        {
            if (pos == 0 || left == 1)
                return 0;
            p++;
            left--;
            off = 8;
            pos = 0;
            cap = 3;
            dot = 0;
            continue;
        }
        int c = unicode_to_oem(fat_upcase(fat_next_char(&p, &left)));
        if (c < 0 || pos >= cap || !is_valid_sfn_char((unsigned char)c))
            return 0;
        out11[off + pos++] = (uint8_t)c;
    }
    if (pos == 0)
        return 0;
    if (out11[0] == 0xE5)
        out11[0] = 0x05;
    return 1;
}

/* 1 — имя уже 8.3 прописным ASCII. */
static int sfn_exact(const char *full, uint8_t out11[11])
{
    for (const uint8_t *p = (const uint8_t *)full; *p; ++p)
        if (*p >= 0x80 || (*p >= 'a' && *p <= 'z'))
            return 0;
    return sfn_from_name(full, strlen(full), out11);
}

/* Основа short-алиаса: без пробелов/точек, недопустимое -> '_'. */
static size_t sfn_basis_part(const char *s, size_t len, char *out, size_t cap)
{
    const uint8_t *p = (const uint8_t *)s;
    size_t n = 0;
    while (len && n < cap)
    {
        uint32_t cp = fat_next_char(&p, &len);
        if (cp == ' ' || cp == '.')
            continue;
        int c = unicode_to_oem(fat_upcase(cp));
        if (c < 0 || !is_valid_sfn_char((unsigned char)c))
            c = '_';
        out[n++] = (char)c;
    }
    return n;
}

static void sfn_basis_from_full(const char *full, char out_base[8], size_t *base_len, char out_ext[3], size_t *ext_len)
{
    while (*full == '.' || *full == ' ')
        full++;
    size_t len = strlen(full), dot = 0;
    for (size_t i = 1; i < len; ++i)
        if (full[i] == '.')
            dot = i;

    *base_len = sfn_basis_part(full, dot ? dot : len, out_base, 8);
    *ext_len = dot ? sfn_basis_part(full + dot + 1, len - dot - 1u, out_ext, 3) : 0;
    if (*base_len == 0)
    {
        memcpy(out_base, "FILE", 4);
        *base_len = 4;
    }
}

/* Битовая карта занятых ~N; доступ только из fsd. */
#define ALIAS_MAX_N (FAT_DIR_MAX_ENTRIES + 1u)
static uint8_t g_alias_used[ALIAS_MAX_N / 8u + 1u];

static void alias_build(const char *base, size_t blen, const char *ext, size_t elen,
                        uint32_t n, uint8_t out11[11])
{
    char rev[8];
    size_t digits = 0;
    do
    {
        rev[digits++] = (char)('0' + (n % 10u));
        n /= 10u;
    } while (n && digits < 6);

    size_t prefix = 8u - (digits + 1u);
    size_t copy = blen < prefix ? blen : prefix;

    memset(out11, ' ', 11);
    memcpy(out11, base, copy);
    out11[copy++] = '~';
    while (digits > 0)
        out11[copy++] = (uint8_t)rev[--digits];
    memcpy(out11 + 8, ext, elen < 3 ? elen : 3);
    if (out11[0] == 0xE5)
        out11[0] = 0x05;
}

/* Номер ~N в имени; 0 — нет. */
static uint32_t alias_number(const uint8_t name[11])
{
    int tilde = -1;
    for (int i = 0; i < 8; ++i)
        if (name[i] == '~')
            tilde = i;
    if (tilde < 0)
        return 0;

    uint32_t n = 0;
    for (int i = tilde + 1; i < 8 && name[i] != ' '; ++i)
    {
        if (name[i] < '0' || name[i] > '9')
            return 0;
        n = n * 10u + (uint32_t)(name[i] - '0');
    }
    return n;
}

/* Отмечает занятый ~N и совпадение с голой основой. */
static void alias_mark(const uint8_t name11[11], const char *base, size_t blen,
                       const char *ext, size_t elen, const uint8_t *bare, int *bare_taken)
{
    if (bare && memcmp(name11, bare, 11) == 0)
        *bare_taken = 1;

    uint32_t n = alias_number(name11);
    if (n == 0 || n > ALIAS_MAX_N)
        return;
    uint8_t cand[11];
    alias_build(base, blen, ext, elen, n, cand);
    if (memcmp(name11, cand, 11) == 0)
        g_alias_used[n / 8u] |= (uint8_t)(1u << (n % 8u));
}

/* Short-имя для LFN; ~N — только при потере или занятости. */
static int make_unique_alias(uint16_t start_cluster, const char *full, uint8_t out11[11])
{
    char basis_base[8];
    char basis_ext[3];
    size_t blen = 0, elen = 0;
    sfn_basis_from_full(full, basis_base, &blen, basis_ext, &elen);

    uint8_t bare[11];
    int fits = sfn_from_name(full, strlen(full), bare);
    int bare_taken = 0;

    memset(g_alias_used, 0, sizeof(g_alias_used));
    uint32_t slot = 0;
    for (;;)
    {
        fat_dir_info_t info;
        int rc = dir_scan_entry(start_cluster, &slot, &info);
        if (rc == 0)
            break;
        if (rc < 0)
            return FS_ERR_DISK_IO;

        const uint8_t *b = fits ? bare : NULL;
        alias_mark(info.de.name, basis_base, blen, basis_ext, elen, b, &bare_taken);
        /* длинные и короткие имена — общее пространство имён */
        uint8_t as_short[11];
        if (info.has_lfn && sfn_from_name(info.long_name, strlen(info.long_name), as_short))
            alias_mark(as_short, basis_base, blen, basis_ext, elen, b, &bare_taken);
    }

    if (fits && !bare_taken)
    {
        memcpy(out11, bare, 11);
        return FS_OK;
    }
    for (uint32_t n = 1; n <= ALIAS_MAX_N; ++n)
    {
        if (g_alias_used[n / 8u] & (1u << (n % 8u)))
            continue;
        alias_build(basis_base, blen, basis_ext, elen, n, out11);
        return FS_OK;
    }
    return FS_ERR_NO_SPACE;
}

/* ===================== Поиск записи в каталоге ===================== */

/* Поиск по длинному/короткому имени; затем без крайних пробелов и точек. */
static int lookup_in_dir(uint16_t start_cluster, const char *full_name, fat_dir_info_t *out, int *found)
{
    if (!out || !found || !full_name || !full_name[0])
        return FS_ERR_INVALID_ARG;
    *found = 0;

    size_t raw_len = strlen(full_name), len = 0;
    const char *trimmed = fat_trim_name(full_name, &len);
    if (len == 0)
    {
        trimmed = full_name;
        len = raw_len;
    }

    uint8_t req_sfn[11];
    int have_req_sfn = sfn_from_name(trimmed, len, req_sfn);

    uint32_t slot = 0;
    for (;;)
    {
        fat_dir_info_t info;
        int rc = dir_scan_entry(start_cluster, &slot, &info);
        if (rc == 0)
            return FS_OK;
        if (rc < 0)
            return FS_ERR_DISK_IO;

        char display[LFN_MAX_UTF8 + 1u];
        dir_info_full_name(&info, display, sizeof(display));

        int exact = fat_name_eq_ci(display, full_name, raw_len);
        int match = exact || fat_name_eq_ci(display, trimmed, len) ||
                    (have_req_sfn && memcmp(info.de.name, req_sfn, 11) == 0);
        if (match && (exact || !*found))
        {
            *out = info;
            *found = 1;
        }
        if (exact || (match && len == raw_len))
            return FS_OK;
    }
}

static int dir_touch_entry(int parent_idx, fat_timestamp_t ts)
{
    if (parent_idx <= 0 || parent_idx >= FS_MAX_ENTRIES)
        return FS_OK; /* у корня нет записи */
    if (!nodes[parent_idx].used || !nodes[parent_idx].is_dir)
        return FS_ERR_INVALID_ARG;
    fat_dirent_t de;
    int rc = dirent_read(nodes[parent_idx].parent_dir_cluster, nodes[parent_idx].dir_slot, &de);
    if (rc != FS_OK)
        return rc;
    de.wrt_date = ts.date;
    de.wrt_time = ts.time;
    de.lst_acc_date = ts.date;
    return dirent_write(nodes[parent_idx].parent_dir_cluster, nodes[parent_idx].dir_slot, &de);
}

/* ===================== Кэш дескрипторов (idx) ===================== */

/* Наружу вместо индекса уходит id = (поколение слота << 16) | индекс.
 * Новая запись в слоте получает новое поколение, и старый id перестаёт работать. */
static uint16_t node_gen[FS_MAX_ENTRIES];

static int to_id(int idx)
{
    return idx < 0 ? idx : (node_gen[idx] << 16) | idx;
}

static int to_idx(int id)
{
    int idx = id & 0xFFFF;
    return (id >= 0 && idx < FS_MAX_ENTRIES && node_gen[idx] == id >> 16) ? idx : -1;
}

/* Вытеснение из кэша nodes[] (алгоритм «часы»): не трогаем файл с писателем,
 * каталог с потомками и keep. Id вытесненной записи становится недействительным. */
static int node_evict(int16_t keep)
{
    static uint8_t has_child[FS_MAX_ENTRIES];
    static int hand = ENTRY_START_IDX;

    memset(has_child, 0, sizeof(has_child));
    for (int i = ENTRY_START_IDX; i < FS_MAX_ENTRIES; ++i)
        if (nodes[i].used && nodes[i].parent >= 0)
            has_child[nodes[i].parent] = 1;

    for (int n = 0; n < FS_MAX_ENTRIES; ++n)
    {
        int i = hand;
        hand = hand + 1 < FS_MAX_ENTRIES ? hand + 1 : ENTRY_START_IDX;
        if (i < ENTRY_START_IDX || !nodes[i].used || i == keep || has_child[i] ||
            atomic_load_explicit(&nodes[i].writer_token, memory_order_relaxed) != FS_NO_WRITER)
            continue;
        nodes[i].used = 0;
        node_gen[i] = (uint16_t)((node_gen[i] + 1u) & 0x7FFFu);
        return i;
    }
    return -1;
}

static int find_or_alloc_node(int16_t parent, uint16_t parent_dir_cluster, uint32_t dir_slot,
                              uint32_t entry_slot, uint8_t lfn_count, uint8_t attr,
                              uint8_t is_dir, uint16_t start_cluster, uint32_t size)
{
    for (int i = ENTRY_START_IDX; i < FS_MAX_ENTRIES; ++i)
    {
        if (nodes[i].used && nodes[i].parent == parent &&
            nodes[i].parent_dir_cluster == parent_dir_cluster && nodes[i].dir_slot == dir_slot)
        {
            nodes[i].is_dir = is_dir;
            nodes[i].attr = attr;
            nodes[i].entry_slot = entry_slot;
            nodes[i].lfn_count = lfn_count;
            nodes[i].start_cluster = start_cluster;
            nodes[i].size = size;
            return i;
        }
    }
    int i = ENTRY_START_IDX;
    while (i < FS_MAX_ENTRIES && nodes[i].used)
        ++i;
    if (i >= FS_MAX_ENTRIES)
        i = node_evict(parent);
    if (i >= 0)
    {
        node_gen[i] = (uint16_t)((node_gen[i] + 1u) & 0x7FFFu);
        atomic_store_explicit(&nodes[i].writer_token, FS_NO_WRITER, memory_order_relaxed);
        nodes[i].used = 1;
        nodes[i].is_dir = is_dir;
        nodes[i].attr = attr;
        nodes[i].lfn_count = lfn_count;
        nodes[i].parent = parent;
        nodes[i].parent_dir_cluster = parent_dir_cluster;
        nodes[i].dir_slot = dir_slot;
        nodes[i].entry_slot = entry_slot;
        nodes[i].start_cluster = start_cluster;
        nodes[i].size = size;
        return i;
    }
    return FS_ERR_NO_SPACE;
}

static void init_root_node(void)
{
    memset(nodes, 0, sizeof(nodes));
    memset(node_gen, 0, sizeof(node_gen));
    nodes[FS_ROOT_IDX].used = 1;
    nodes[FS_ROOT_IDX].is_dir = 1;
    nodes[FS_ROOT_IDX].attr = ATTR_DIRECTORY;
    nodes[FS_ROOT_IDX].parent = -1;
    nodes[FS_ROOT_IDX].parent_dir_cluster = 0;
    nodes[FS_ROOT_IDX].dir_slot = 0;
    nodes[FS_ROOT_IDX].entry_slot = 0;
    nodes[FS_ROOT_IDX].start_cluster = 0;
}

static void node_set_meta(int idx, const char *name, uint16_t acc_date);

static int node_from_info(int parent_idx, uint16_t pdc, const fat_dir_info_t *info, int *out_idx)
{
    uint8_t is_dir = (info->de.attr & ATTR_DIRECTORY) ? 1u : 0u;
    uint32_t size = is_dir ? 0u : info->de.file_size;
    uint32_t entry_slot = info->has_lfn ? info->entry_slot : info->short_slot;
    uint8_t lfn_count = info->has_lfn ? info->lfn_count : 0u;
    int idx = find_or_alloc_node((int16_t)parent_idx, pdc, info->short_slot, entry_slot, lfn_count,
                                 info->de.attr, is_dir, info->de.fst_clus_lo, size);
    if (idx >= 0)
    {
        char display[LFN_MAX_UTF8 + 1u];
        dir_info_full_name(info, display, sizeof(display));
        node_set_meta(idx, display, info->de.lst_acc_date);
    }
    if (idx >= 0 && out_idx)
        *out_idx = idx;
    return idx;
}

/* ===================== Кто редактирует файл ===================== */

static uint64_t node_writer(int idx)
{
    return atomic_load_explicit(&nodes[idx].writer_token, memory_order_acquire);
}

static int node_busy(int idx)
{
    return node_writer(idx) != FS_NO_WRITER;
}

/* Запись разрешена владельцу claim (token); token == 0 — внутренний вызов ФС без проверки claim. */
static int node_write_allowed(int idx, uint64_t token)
{
    if (!token)
        return 1;
    return node_writer(idx) == token;
}

/* Занять файл за writer-описанием (token); token == 0 — разовая проверка. */
static int node_claim(int idx, uint64_t token)
{
    if (nodes[idx].is_dir)
        return FS_ERR_INVALID_ARG;

    if (!token)
        return node_busy(idx) ? FS_ERR_BUSY : FS_OK;

    uint64_t expected = FS_NO_WRITER;
    if (!atomic_compare_exchange_strong_explicit(&nodes[idx].writer_token, &expected, token,
                                                 memory_order_acq_rel, memory_order_relaxed))
        return FS_ERR_BUSY;
    return FS_OK;
}

/* Низкоуровневая запись — только с первого кластера известного файла */
static int claim_by_cluster(uint16_t first_cluster)
{
    if (first_cluster < 2) /* 0 — пустой файл */
        return FS_ERR_INVALID_ARG;
    for (int i = ENTRY_START_IDX; i < FS_MAX_ENTRIES; ++i)
        if (nodes[i].used && !nodes[i].is_dir && nodes[i].start_cluster == first_cluster)
            return node_claim(i, 0); /* разовая проверка, без постоянного claim */
    return FS_ERR_INVALID_ARG;
}

static int node_check_readonly(int idx)
{
    if (idx < 0 || idx >= FS_MAX_ENTRIES || !nodes[idx].used)
        return FS_ERR_NOT_FOUND;
    if (nodes[idx].attr & ATTR_READ_ONLY)
        return FS_ERR_ACCESS;
    return FS_OK;
}

/* ===================== MBR / таблица разделов ===================== */

#define MBR_SIGNATURE 0xAA55u
#define MBR_PART_TABLE_OFFSET 0x1BEu
#define MBR_PART_ENTRY_SIZE 16u
#define MBR_PART_COUNT 4u

#define PART_TYPE_EMPTY 0x00u
#define PART_TYPE_FAT16_SMALL 0x04u /* FAT16, том < 32 МБ */
#define PART_TYPE_FAT16 0x06u       /* FAT16 */
#define PART_TYPE_FAT16_LBA 0x0Eu   /* FAT16, LBA-адресация */
#define PART_TYPE_FAT16_HIDDEN_SMALL 0x14u
#define PART_TYPE_FAT16_HIDDEN 0x16u
#define PART_TYPE_FAT16_HIDDEN_LBA 0x1Eu

/* Стандартная 16-байтная запись таблицы разделов MBR. */
typedef struct __attribute__((packed))
{
    uint8_t status; // 0x80 = активный (загрузочный), 0x00 = нет
    uint8_t chs_first[3];
    uint8_t type;
    uint8_t chs_last[3];
    uint32_t lba_first;   // первый сектор раздела (абсолютный LBA от начала диска)
    uint32_t num_sectors; // размер раздела в секторах
} mbr_part_entry_t;

_Static_assert(sizeof(mbr_part_entry_t) == 16, "mbr_part_entry_t must be exactly 16 bytes");

static int is_fat16_partition_type(uint8_t type)
{
    return type == PART_TYPE_FAT16_SMALL || type == PART_TYPE_FAT16 || type == PART_TYPE_FAT16_LBA ||
           type == PART_TYPE_FAT16_HIDDEN_SMALL || type == PART_TYPE_FAT16_HIDDEN ||
           type == PART_TYPE_FAT16_HIDDEN_LBA;
}

static void lba_to_chs(uint64_t lba, uint8_t out[3])
{
    const uint64_t spt = 63u;
    const uint64_t heads = 255u;
    if (lba >= 1024u * heads * spt)
    {
        out[0] = 0xFE;
        out[1] = 0xFF;
        out[2] = 0xFF;
        return;
    }
    uint64_t c = lba / (heads * spt);
    uint64_t rem = lba % (heads * spt);
    uint64_t h = rem / spt;
    uint64_t s = rem % spt + 1u;
    out[0] = (uint8_t)h;
    out[1] = (uint8_t)((s & 0x3Fu) | ((c >> 2) & 0xC0u));
    out[2] = (uint8_t)(c & 0xFFu);
}

/* Ищет первый FAT16-раздел MBR; LBA и размер — в 512B-секторах. */
static int mbr_find_fat16_partition(uint64_t *out_lba, uint64_t *out_sectors)
{
    if (!out_lba || !out_sectors || !g_disk || g_disk->sector_size != FAT_PHYS_SECTOR)
        return FS_ERR_INVALID_ARG;

    uint8_t sector[FAT_PHYS_SECTOR];
    int rc = phys_read_sectors(0, 1, sector);
    if (rc != FS_OK)
        return rc;

    if (get_le16(sector + 510) != MBR_SIGNATURE)
        return FS_ERR_NOT_FOUND;

    uint64_t total = g_disk->total_sectors;
    for (uint32_t i = 0; i < MBR_PART_COUNT; ++i)
    {
        const uint8_t *e = sector + MBR_PART_TABLE_OFFSET + i * MBR_PART_ENTRY_SIZE;
        uint8_t type = e[4];
        uint64_t lba_first = get_le32(e + 8);
        uint64_t num_sectors = get_le32(e + 12);

        if (type == PART_TYPE_EMPTY || num_sectors == 0)
            continue;
        if (!is_fat16_partition_type(type))
            continue;
        if (lba_first == 0 || lba_first >= total || num_sectors > total - lba_first)
            continue;

        *out_lba = lba_first;
        *out_sectors = num_sectors;
        return FS_OK;
    }

    return FS_ERR_NOT_FOUND;
}

/* Пишет минимальный MBR с одним разделом FAT16 LBA. */
static int mbr_write(uint32_t part_start_lba, uint32_t part_sectors)
{
    uint8_t sector[FAT_PHYS_SECTOR];
    memset(sector, 0, sizeof(sector));

    uint8_t *e = sector + MBR_PART_TABLE_OFFSET;
    e[0] = 0x80; /* активный */
    lba_to_chs(part_start_lba, e + 1);
    e[4] = PART_TYPE_FAT16_LBA;
    uint64_t last = (uint64_t)part_start_lba + part_sectors - 1u;
    lba_to_chs(last, e + 5);
    put_le32(e + 8, part_start_lba);
    put_le32(e + 12, part_sectors);
    put_le16(sector + 510, MBR_SIGNATURE);

    return phys_write_sectors(0, 1, sector);
}

/* ===================== Форматирование и монтирование ===================== */

/* Форматирует FAT16-том в текущем разделе (volume_sectors 512B-секторов). */
static int format_volume(uint32_t volume_sectors)
{
    uint8_t spc = 0;
    uint16_t fatsz = 0;
    uint32_t total_used = 0;
    int rc = choose_layout(volume_sectors, &spc, &fatsz, &total_used);
    if (rc != FS_OK)
        return rc;

    fat16_bpb_t bpb;
    memset(&bpb, 0, sizeof(bpb));
    bpb.jmp_boot[0] = 0xEB;
    bpb.jmp_boot[1] = 0x3C;
    bpb.jmp_boot[2] = 0x90;
    memcpy(bpb.oem_name, "KERNELC ", 8);
    bpb.bytes_per_sector = FAT_SECTOR_MIN;
    bpb.sectors_per_cluster = spc;
    bpb.reserved_sector_count = RESERVED_SECTORS;
    bpb.num_fats = FORMAT_NUM_FATS;
    bpb.root_entry_count = ROOT_ENTRY_COUNT;
    if (total_used < 0x10000u)
    {
        bpb.total_sectors_16 = (uint16_t)total_used;
        bpb.total_sectors_32 = 0;
    }
    else
    {
        bpb.total_sectors_16 = 0;
        bpb.total_sectors_32 = total_used;
    }
    bpb.media = FORMAT_MEDIA;
    bpb.fat_size_16 = fatsz;
    bpb.sectors_per_track = 63;
    bpb.num_heads = 255;
    bpb.hidden_sectors = (g_partition_lba > 0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t)g_partition_lba;
    bpb.drive_number = 0x80;
    bpb.reserved1 = 0;
    bpb.boot_signature = BOOT_SIG_EXT;
    fat_timestamp_t now = fat_now();
    bpb.volume_id = ((uint32_t)now.date << 16) | now.time; /* серийный номер из даты/времени */
    memset(bpb.volume_label, ' ', sizeof(bpb.volume_label));
    memcpy(bpb.volume_label, "KERNEL-C", 8);
    memcpy(bpb.fs_type, "FAT16   ", 8);
    bpb.signature = BOOT_SECTOR_SIGNATURE;

    fat16_geo_t geo;
    rc = compute_geometry(&bpb, (uint64_t)volume_sectors * FAT_PHYS_SECTOR, &geo);
    if (rc != FS_OK)
        return rc;
    apply_geometry(&geo);

    rc = disk_write_sectors(0, 1, &bpb);
    if (rc != FS_OK)
        return rc;

    memset(fat_table, 0, sizeof(fat_table));
    fat_table[0] = (uint16_t)(0xFF00u | g_media);
    fat_table[1] = FAT_EOF;
    uint32_t used_bytes = g_fat_used_sectors * g_bytes_per_sector;
    if (used_bytes == 0 || used_bytes > sizeof(fat_table))
        return FS_ERR_INVALID_ARG;

    for (uint32_t copy = 0; copy < g_num_fats; ++copy)
    {
        for (uint32_t s = 0; s < g_fat_size_sectors; ++s)
        {
            const void *src = (s < g_fat_used_sectors)
                                  ? (const void *)((const uint8_t *)fat_table + (size_t)s * g_bytes_per_sector)
                                  : (const void *)g_zero_sector;
            rc = disk_write_sectors(fat_copy_lba(copy) + s, 1, src);
            if (rc != FS_OK)
                return rc;
        }
    }
    memset(fat_on_disk, 0, sizeof(fat_on_disk));
    memcpy(fat_on_disk, fat_table, used_bytes);
    fat_unknown = 0;
    fat_dirty = 0;

    for (uint32_t s = 0; s < g_root_dir_sectors; ++s)
    {
        rc = disk_write_sectors(g_root_dir_lba + s, 1, g_zero_sector);
        if (rc != FS_OK)
            return rc;
    }

    fat_timestamp_t ts = fat_now();
    fat_dirent_t label;
    memset(&label, 0, sizeof(label));
    memset(label.name, ' ', sizeof(label.name));
    memcpy(label.name, "KERNEL-C", 8);
    label.attr = ATTR_VOLUME_ID;
    label.crt_date = label.wrt_date = label.lst_acc_date = ts.date;
    label.crt_time = label.wrt_time = ts.time;
    label.crt_time_tenth = ts.tenth;
    rc = dirent_write(0, 0, &label);
    if (rc != FS_OK)
        return rc;

    init_root_node();
    fat_dirty = 0;
    g_dirty_pending = 1;
    return FS_OK;
}

static int __fs_format(ide_disk_t *disk)
{
    if (!disk)
        return FS_ERR_INVALID_ARG;
    if (disk->sector_size != FAT_PHYS_SECTOR)
        return FS_ERR_INVALID_ARG;

    g_disk = disk;
    sector_cache_reset();
    volume_state_reset();
    fs_initialized = 1;
    g_partition_lba = 0;
    g_partition_sectors = 0;
    g_bytes_per_sector = FAT_SECTOR_MIN;

    uint64_t phys64 = disk->total_sectors;
    if (phys64 > 0xFFFFFFFFull)
        phys64 = 0xFFFFFFFFull;
    if (phys64 == 0)
    {
        fs_initialized = 0;
        return FS_ERR_DISK_TOO_SMALL;
    }
    g_partition_sectors = phys64;

    int rc = format_volume((uint32_t)phys64);
    if (rc != FS_OK)
    {
        fs_initialized = 0;
        g_partition_lba = 0;
        g_partition_sectors = 0;
        return rc;
    }
    return FS_OK;
}

static int __fs_format_mbr(ide_disk_t *disk, uint32_t partition_start_lba)
{
    if (!disk)
        return FS_ERR_INVALID_ARG;
    if (disk->sector_size != FAT_PHYS_SECTOR)
        return FS_ERR_INVALID_ARG;

    g_disk = disk;
    sector_cache_reset();
    volume_state_reset();
    fs_initialized = 1;
    g_bytes_per_sector = FAT_SECTOR_MIN;

    uint64_t phys64 = disk->total_sectors;
    if (phys64 > 0xFFFFFFFFull)
        phys64 = 0xFFFFFFFFull;
    if (partition_start_lba == 0 || partition_start_lba >= phys64)
    {
        fs_initialized = 0;
        return FS_ERR_INVALID_ARG;
    }
    uint32_t partition_sectors = (uint32_t)(phys64 - partition_start_lba);

    g_partition_lba = partition_start_lba;
    g_partition_sectors = partition_sectors;

    /* MBR пишем после format_volume, чтобы ошибка не меняла сектор 0. */
    int rc = format_volume(partition_sectors);
    if (rc != FS_OK)
    {
        fs_initialized = 0;
        g_partition_lba = 0;
        g_partition_sectors = 0;
        return rc;
    }

    rc = mbr_write(partition_start_lba, partition_sectors);
    if (rc != FS_OK)
    {
        fs_initialized = 0;
        g_partition_lba = 0;
        g_partition_sectors = 0;
        return rc;
    }
    return FS_OK;
}

static int __fs_init(ide_disk_t *disk)
{
    if (!disk)
        return FS_ERR_INVALID_ARG;
    if (disk->sector_size != FAT_PHYS_SECTOR)
        return FS_ERR_NOT_FOUND;

    g_disk = disk;
    sector_cache_reset();
    volume_state_reset();
    fs_initialized = 1;
    g_partition_lba = 0;
    g_partition_sectors = 0;
    g_bytes_per_sector = FAT_SECTOR_MIN;

    fat16_bpb_t bpb;
    fat16_geo_t geo;
    int mounted = 0;

    uint64_t disk_sectors = disk->total_sectors;
    if (disk_sectors == 0)
    {
        fs_initialized = 0;
        return FS_ERR_NOT_FOUND;
    }

    /* superfloppy: BPB в секторе 0. */
    if (phys_read_sectors(0, 1, &bpb) == FS_OK &&
        compute_geometry(&bpb, disk_sectors * FAT_PHYS_SECTOR, &geo) == FS_OK)
    {
        g_partition_lba = 0;
        g_partition_sectors = disk_sectors;
        apply_geometry(&geo);
        mounted = 1;
    }
    else
    {
        /* MBR: ищем раздел FAT16. */
        uint64_t part_lba = 0, part_sectors = 0;
        if (mbr_find_fat16_partition(&part_lba, &part_sectors) == FS_OK)
        {
            g_partition_lba = part_lba;
            g_partition_sectors = part_sectors;
            if (phys_read_sectors(part_lba, 1, &bpb) == FS_OK &&
                compute_geometry(&bpb, part_sectors * FAT_PHYS_SECTOR, &geo) == FS_OK)
            {
                apply_geometry(&geo);
                mounted = 1;
            }
        }
    }

    if (!mounted)
    {
        fs_initialized = 0;
        g_partition_lba = 0;
        g_partition_sectors = 0;
        return FS_ERR_NOT_FOUND;
    }

    int rc = load_fat();
    if (rc != FS_OK)
    {
        fs_initialized = 0;
        g_partition_lba = 0;
        g_partition_sectors = 0;
        return rc;
    }

    init_root_node();
    fat_dirty = 0;
    fat_unknown = 0;
    g_was_dirty = !(fat_table[1] & FAT1_CLEAN_SHUTDOWN) || (bpb.reserved1 & BPB_STATE_DIRTY) ||
                  !(fat_table[1] & FAT1_NO_HARD_ERROR);
    g_dirty_pending = 1;
    return FS_OK;
}

/* ===================== Данные файлов: цепочки и секторный I/O ===================== */

static int update_node_dirent(int idx, fat_timestamp_t ts, int set_archive)
{
    if (idx < 0 || idx >= FS_MAX_ENTRIES || !nodes[idx].used)
        return FS_ERR_NOT_FOUND;
    fat_dirent_t de;
    int rc = dirent_read(nodes[idx].parent_dir_cluster, nodes[idx].dir_slot, &de);
    if (rc != FS_OK)
        return rc;
    de.fst_clus_hi = 0;
    de.fst_clus_lo = nodes[idx].start_cluster;
    de.file_size = nodes[idx].size;
    de.wrt_date = ts.date;
    de.wrt_time = ts.time;
    de.lst_acc_date = ts.date;
    nodes[idx].acc_date = ts.date;
    if (set_archive && !nodes[idx].is_dir)
    {
        de.attr |= ATTR_ARCHIVE;
        nodes[idx].attr = de.attr;
    }
    return dirent_write(nodes[idx].parent_dir_cluster, nodes[idx].dir_slot, &de);
}

static int node_commit(int idx)
{
    fat_timestamp_t ts = fat_now();
    int rc = update_node_dirent(idx, ts, 1);
    if (rc != FS_OK)
        return rc;
    return sync_with_heal();
}

/* Подгоняет цепочку под bytes; лишние кластеры освобождает. */
static int chain_resize(int idx, uint32_t bytes)
{
    if (idx < 0 || idx >= FS_MAX_ENTRIES || !nodes[idx].used)
        return FS_ERR_NOT_FOUND;

    uint32_t old_start = nodes[idx].start_cluster;
    if (bytes == 0)
    {
        if (old_start)
        {
            int rc = free_cluster_chain(old_start);
            if (rc != FS_OK)
                return rc;
        }
        nodes[idx].start_cluster = 0;
        return FS_OK;
    }

    uint64_t need64 = ((uint64_t)bytes + g_bytes_per_cluster - 1u) / g_bytes_per_cluster;
    if (need64 == 0 || need64 > g_count_of_clusters)
        return FS_ERR_NO_FAT_SPACE;
    uint32_t need = (uint32_t)need64;

    uint32_t gen = chain_gen_start();
    uint16_t first_new = 0;
    uint16_t old_tail = 0;
    uint16_t cur = old_start;
    uint32_t count = 0;
    int rc;

    if (cur == 0)
    {
        rc = alloc_cluster(&cur);
        if (rc != FS_OK)
            return rc;
        nodes[idx].start_cluster = cur;
        first_new = cur;
        count = 1;
        if (!valid_cluster(cur) || !chain_visit(gen, cur))
        {
            rc = FS_ERR_DISK_IO;
            goto fail;
        }
    }
    else
    {
        if (!valid_cluster(cur) || !chain_visit(gen, cur))
            return FS_ERR_DISK_IO;
        count = 1;
    }

    while (count < need)
    {
        if (!valid_cluster(cur))
        {
            rc = FS_ERR_DISK_IO;
            goto fail;
        }
        uint16_t next = 0;
        int eoc = 0;
        rc = fat_next_cluster(cur, &next, &eoc);
        if (rc != FS_OK)
            goto fail;
        if (eoc)
        {
            uint16_t nc = 0;
            rc = alloc_cluster(&nc);
            if (rc != FS_OK)
                goto fail;
            if (!first_new)
            {
                first_new = nc;
                old_tail = cur;
            }
            fat_table[cur] = nc;
            fat_dirty = 1;
            cur = nc;
        }
        else
        {
            cur = next;
        }
        if (!valid_cluster(cur) || !chain_visit(gen, cur))
        {
            rc = FS_ERR_DISK_IO;
            goto fail;
        }
        count++;
    }

    uint16_t next = 0;
    int eoc = 0;
    rc = fat_next_cluster(cur, &next, &eoc);
    if (rc != FS_OK)
        goto fail;
    if (!eoc)
    {
        rc = free_cluster_chain(next);
        if (rc != FS_OK)
            goto fail;
        fat_table[cur] = FAT_EOF;
        fat_dirty = 1;
    }

    return FS_OK;

fail:
    if (first_new)
    {
        if (old_tail)
        {
            fat_table[old_tail] = FAT_EOF;
            fat_dirty = 1;
        }
        else
        {
            nodes[idx].start_cluster = 0;
        }
        free_cluster_chain(first_new);
        fat_dirty = 1;
    }
    return rc;
}

/* I/O в цепочке; write с buf == NULL пишет нули. Цепочка уже нужной длины. */
static int file_io(uint16_t first, uint32_t off, uint8_t *buf, size_t n, int write)
{
    if (n == 0)
        return FS_OK;
    if (!valid_cluster(first))
        return FS_ERR_DISK_IO;

    uint64_t cl_index64 = (uint64_t)off / g_bytes_per_cluster;
    if (cl_index64 >= g_count_of_clusters)
        return FS_ERR_DISK_IO;
    uint32_t cl_index = (uint32_t)cl_index64;

    uint32_t gen = chain_gen_start();
    uint16_t cur = first;
    for (uint32_t i = 0; i < cl_index; ++i)
    {
        if (!valid_cluster(cur) || !chain_visit(gen, cur))
            return FS_ERR_DISK_IO;
        uint16_t next = 0;
        int eoc = 0;
        int rc = fat_next_cluster(cur, &next, &eoc);
        if (rc != FS_OK)
            return rc;
        if (eoc)
            return FS_ERR_DISK_IO;
        cur = next;
    }

    while (n > 0)
    {
        if (!valid_cluster(cur) || !chain_visit(gen, cur))
            return FS_ERR_DISK_IO;
        uint32_t off_in_cluster = off % g_bytes_per_cluster;
        size_t cluster_rem = (size_t)g_bytes_per_cluster - off_in_cluster;
        size_t chunk_cluster = n < cluster_rem ? n : cluster_rem;
        uint64_t base = cluster_to_lba(cur);
        if (base == UINT64_MAX)
            return FS_ERR_DISK_IO;

        size_t rem = chunk_cluster;
        uint8_t sector[FAT_SECTOR_MAX];
        while (rem > 0)
        {
            uint32_t in_sector = off_in_cluster % g_bytes_per_sector;
            uint64_t lba = base + off_in_cluster / g_bytes_per_sector;
            size_t chunk = g_bytes_per_sector - in_sector;
            if (chunk > rem)
                chunk = rem;

            if (!write || chunk != g_bytes_per_sector)
            {
                int rc = disk_read_sectors(lba, 1, sector);
                if (rc != FS_OK)
                    return rc;
            }

            if (!write)
            {
                memcpy(buf, sector + in_sector, chunk);
            }
            else
            {
                if (buf)
                    memcpy(sector + in_sector, buf, chunk);
                else
                    memset(sector + in_sector, 0, chunk);
                int rc = disk_write_sectors(lba, 1, sector);
                if (rc != FS_OK)
                    return rc;
            }

            if (buf)
                buf += chunk;
            off += (uint32_t)chunk;
            off_in_cluster += (uint32_t)chunk;
            rem -= chunk;
            n -= chunk;
        }

        if (n == 0)
            return FS_OK;

        uint16_t next = 0;
        int eoc = 0;
        int rc = fat_next_cluster(cur, &next, &eoc);
        if (rc != FS_OK)
            return rc;
        if (eoc)
            return FS_ERR_DISK_IO;
        cur = next;
    }
    return FS_OK;
}

static int __fs_read(uint16_t first_cluster, void *buf, size_t size)
{
    if (!fs_initialized)
        return FS_ERR_NOT_INITIALIZED;
    if (size == 0)
        return 0;
    if (!buf)
        return FS_ERR_INVALID_ARG;
    if (size > 0x7FFFFFFFu)
        return FS_ERR_INVALID_ARG;
    if (!valid_cluster(first_cluster))
        return FS_ERR_INVALID_ARG;
    int rc = file_io(first_cluster, 0, (uint8_t *)buf, size, 0);
    return rc != FS_OK ? rc : (int)size;
}

static int __fs_write(uint16_t first_cluster, const void *buf, size_t size)
{
    if (!fs_initialized)
        return FS_ERR_NOT_INITIALIZED;
    if (size == 0)
        return 0;
    if (!buf)
        return FS_ERR_INVALID_ARG;
    if (size > 0x7FFFFFFFu)
        return FS_ERR_INVALID_ARG;
    if (!valid_cluster(first_cluster))
        return FS_ERR_INVALID_ARG;

    const uint8_t *data = (const uint8_t *)buf;
    size_t done = 0;
    uint16_t cur = first_cluster;
    uint32_t gen = chain_gen_start();
    uint8_t sector[FAT_SECTOR_MAX];

    while (done < size)
    {
        if (!valid_cluster(cur) || !chain_visit(gen, cur))
            return FS_ERR_DISK_IO;
        uint64_t base = cluster_to_lba(cur);
        if (base == UINT64_MAX)
            return FS_ERR_DISK_IO;

        size_t chunk = size - done;
        if (chunk > g_bytes_per_cluster)
            chunk = g_bytes_per_cluster;

        uint32_t full_sectors = (uint32_t)(chunk / g_bytes_per_sector);
        if (full_sectors)
        {
            int rc = disk_write_sectors(base, full_sectors, data + done);
            if (rc != FS_OK)
                return rc;
            done += (size_t)full_sectors * g_bytes_per_sector;
        }
        size_t tail = chunk % g_bytes_per_sector;
        if (tail)
        {
            memset(sector, 0, g_bytes_per_sector);
            memcpy(sector, data + done, tail);
            int rc = disk_write_sectors(base + full_sectors, 1, sector);
            if (rc != FS_OK)
                return rc;
            done += tail;
        }

        if (done >= size)
            break;

        uint16_t next = 0;
        int eoc = 0;
        int rc = fat_next_cluster(cur, &next, &eoc);
        if (rc != FS_OK)
            return rc;
        if (eoc)
        {
            uint16_t nc = 0;
            rc = alloc_cluster(&nc);
            if (rc != FS_OK)
                return rc;
            fat_table[cur] = nc;
            fat_dirty = 1;
            cur = nc;
        }
        else
        {
            cur = next;
        }
    }
    return (int)done;
}

/* ===================== Каталоги и файлы: создание/удаление/поиск ===================== */

static int prepare_new_name(uint16_t start_cluster, const char *full_name,
                            uint8_t short11[11],
                            uint8_t lfn_entries[LFN_MAX_SLOTS][32], uint32_t *lfn_slots_out)
{
    uint16_t units[LFN_MAX_UNITS];
    size_t units_len = 0;
    if (!validate_long_name_to_utf16(full_name, units, LFN_MAX_UNITS, &units_len))
        return FS_ERR_BAD_NAME;

    uint32_t lfn_slots = 0;
    if (!sfn_exact(full_name, short11))
    {
        int rc = make_unique_alias(start_cluster, full_name, short11);
        if (rc != FS_OK)
            return rc;
        uint8_t cksum = lfn_checksum(short11);
        lfn_slots = lfn_build_entries(units, units_len, cksum, lfn_entries);
        if (lfn_slots == 0)
            return FS_ERR_BAD_NAME;
    }

    *lfn_slots_out = lfn_slots;
    return FS_OK;
}

/* Длина пути каталога в UTF-16-символах. */
static uint32_t node_path_units(int idx)
{
    uint32_t n = 0;
    for (int depth = 0; idx > FS_ROOT_IDX && idx < FS_MAX_ENTRIES && depth < FS_MAX_ENTRIES; ++depth)
    {
        n += 1u + nodes[idx].name_units;
        idx = nodes[idx].parent;
    }
    return n;
}

static void node_set_meta(int idx, const char *name, uint16_t acc_date)
{
    nodes[idx].name_units = (uint16_t)utf16_units(name);
    nodes[idx].acc_date = acc_date;
}

static int __fs_mkdir(const char *name, int parent)
{
    if (!fs_initialized)
        return FS_ERR_NOT_INITIALIZED;
    if (!name || !name[0] || parent < 0 || parent >= FS_MAX_ENTRIES)
        return FS_ERR_INVALID_ARG;
    if (!nodes[parent].used || !nodes[parent].is_dir)
        return FS_ERR_NOT_DIR;

    char norm[FS_NAME_MAX];
    if (!fat_normalize_name(name, norm, sizeof(norm)))
        return FS_ERR_BAD_NAME;
    name = norm;
    if (node_path_units(parent) + 1u + utf16_units(name) > FAT_MAX_PATH_UNITS)
        return FS_ERR_BAD_NAME;

    uint16_t pdc = nodes[parent].start_cluster;
    fat_dir_info_t existing;
    int found = 0;
    int rc = lookup_in_dir(pdc, name, &existing, &found);
    if (rc != FS_OK)
        return rc;
    if (found)
        return FS_ERR_EXISTS;

    uint8_t short11[11];
    uint32_t lfn_slots = 0;
    uint8_t lfn_entries[LFN_MAX_SLOTS][32];
    rc = prepare_new_name(pdc, name, short11, lfn_entries, &lfn_slots);
    if (rc != FS_OK)
        return rc;

    fat_timestamp_t ts = fat_now();
    uint16_t nc = 0;
    rc = alloc_cluster(&nc);
    if (rc != FS_OK)
        return rc;
    rc = zero_cluster(nc);
    if (rc != FS_OK)
    {
        free_cluster_chain(nc);
        return rc;
    }

    fat_dirent_t dot;
    memset(&dot, 0, sizeof(dot));
    memset(dot.name, ' ', sizeof(dot.name));
    dot.name[0] = '.';
    dot.attr = ATTR_DIRECTORY;
    dot.crt_date = dot.wrt_date = dot.lst_acc_date = ts.date;
    dot.crt_time = dot.wrt_time = ts.time;
    dot.crt_time_tenth = ts.tenth;
    dot.fst_clus_lo = nc;
    rc = dirent_write(nc, 0, &dot);
    if (rc != FS_OK)
    {
        free_cluster_chain(nc);
        return rc;
    }

    fat_dirent_t dotdot;
    memset(&dotdot, 0, sizeof(dotdot));
    memset(dotdot.name, ' ', sizeof(dotdot.name));
    dotdot.name[0] = '.';
    dotdot.name[1] = '.';
    dotdot.attr = ATTR_DIRECTORY;
    dotdot.crt_date = dotdot.wrt_date = dotdot.lst_acc_date = ts.date;
    dotdot.crt_time = dotdot.wrt_time = ts.time;
    dotdot.crt_time_tenth = ts.tenth;
    dotdot.fst_clus_lo = pdc; /* для родителя-корня = 0 */
    rc = dirent_write(nc, 1, &dotdot);
    if (rc != FS_OK)
    {
        free_cluster_chain(nc);
        return rc;
    }

    uint32_t slot = 0, zero_slot = UINT32_MAX;
    rc = dir_alloc_slots(pdc, lfn_slots + 1u, &slot, &zero_slot);
    if (rc != FS_OK)
    {
        free_cluster_chain(nc);
        return rc;
    }

    fat_dirent_t de;
    memset(&de, 0, sizeof(de));
    memcpy(de.name, short11, 11);
    de.attr = ATTR_DIRECTORY;
    de.crt_date = de.wrt_date = de.lst_acc_date = ts.date;
    de.crt_time = de.wrt_time = ts.time;
    de.crt_time_tenth = ts.tenth;
    de.fst_clus_hi = 0;
    de.fst_clus_lo = nc;
    de.file_size = 0;

    /* Кластер каталога занимаем в FAT до ссылки на него. */
    rc = sync_with_heal();
    if (rc != FS_OK)
    {
        free_cluster_chain(nc);
        (void)sync_with_heal();
        return rc;
    }

    rc = dir_write_entry_slots(pdc, slot, lfn_entries, lfn_slots, &de, zero_slot);
    if (rc != FS_OK)
    {
        free_cluster_chain(nc);
        (void)sync_with_heal();
        return rc;
    }

    rc = dir_touch_entry(parent, ts);
    if (rc != FS_OK)
        return rc;

    int idx = find_or_alloc_node((int16_t)parent, pdc, slot + lfn_slots, slot, (uint8_t)lfn_slots,
                                 de.attr, 1, nc, 0);
    if (idx >= 0)
        node_set_meta(idx, name, ts.date);
    return idx;
}

static int __fs_create_file(const char *name, const char *ext, int parent, uint16_t *out_cluster)
{
    if (!fs_initialized)
        return FS_ERR_NOT_INITIALIZED;
    if (!name || !name[0] || parent < 0 || parent >= FS_MAX_ENTRIES)
        return FS_ERR_INVALID_ARG;
    if (!nodes[parent].used || !nodes[parent].is_dir)
        return FS_ERR_NOT_DIR;

    char full[FS_NAME_MAX + FS_EXT_MAX + 2];
    if (!build_full_name(name, ext ? ext : "", full, sizeof(full)) ||
        !fat_normalize_name(full, full, sizeof(full)))
        return FS_ERR_BAD_NAME;
    if (node_path_units(parent) + 1u + utf16_units(full) > FAT_MAX_PATH_UNITS)
        return FS_ERR_BAD_NAME;

    uint16_t pdc = nodes[parent].start_cluster;
    fat_dir_info_t existing;
    int found = 0;
    int rc = lookup_in_dir(pdc, full, &existing, &found);
    if (rc != FS_OK)
        return rc;
    if (found)
        return FS_ERR_EXISTS;

    uint8_t short11[11];
    uint32_t lfn_slots = 0;
    uint8_t lfn_entries[LFN_MAX_SLOTS][32];
    rc = prepare_new_name(pdc, full, short11, lfn_entries, &lfn_slots);
    if (rc != FS_OK)
        return rc;

    fat_timestamp_t ts = fat_now();
    fat_dirent_t de;
    memset(&de, 0, sizeof(de));
    memcpy(de.name, short11, 11);
    de.attr = ATTR_ARCHIVE;
    de.crt_date = de.wrt_date = de.lst_acc_date = ts.date;
    de.crt_time = de.wrt_time = ts.time;
    de.crt_time_tenth = ts.tenth;
    de.fst_clus_hi = 0;
    de.fst_clus_lo = 0;
    de.file_size = 0;

    uint32_t slot = 0, zero_slot = UINT32_MAX;
    rc = dir_alloc_slots(pdc, lfn_slots + 1u, &slot, &zero_slot);
    if (rc != FS_OK)
        return rc;

    rc = dir_write_entry_slots(pdc, slot, lfn_entries, lfn_slots, &de, zero_slot);
    if (rc != FS_OK)
        return rc;

    rc = dir_touch_entry(parent, ts);
    if (rc != FS_OK)
        return rc;
    int sync_rc = sync_with_heal();
    if (sync_rc != FS_OK)
    {
        (void)dir_mark_deleted_range(pdc, slot, lfn_slots + 1u, 1);
        (void)dir_touch_entry(parent, fat_now());
        (void)__fs_sync();
        return sync_rc;
    }

    int idx = find_or_alloc_node((int16_t)parent, pdc, slot + lfn_slots, slot, (uint8_t)lfn_slots,
                                 de.attr, 0, 0, 0);
    if (idx < 0)
        return idx;
    node_set_meta(idx, full, ts.date);
    if (out_cluster)
        *out_cluster = 0;
    return idx;
}

/* Удаляет файл или пустой каталог. */
static int remove_node_impl(int idx, int require_dir)
{
    if (!fs_initialized)
        return FS_ERR_NOT_INITIALIZED;
    if (idx <= 0 || idx >= FS_MAX_ENTRIES)
        return FS_ERR_INVALID_ARG;
    if (!nodes[idx].used)
        return FS_ERR_NOT_FOUND;
    if (require_dir && !nodes[idx].is_dir)
        return FS_ERR_NOT_DIR;
    if (node_busy(idx))
        return FS_ERR_BUSY;

    fat_dirent_t de;
    int rc = dirent_read(nodes[idx].parent_dir_cluster, nodes[idx].dir_slot, &de);
    if (rc != FS_OK)
        return rc;
    if (de.name[0] == DIRENT_FREE || de.name[0] == DIRENT_DELETED)
        return FS_ERR_NOT_FOUND;
    /* у каталогов бит read-only игнорируется */
    if (!nodes[idx].is_dir && (de.attr & ATTR_READ_ONLY))
        return FS_ERR_ACCESS;

    if (nodes[idx].is_dir)
    {
        int empty = dir_is_empty(nodes[idx].start_cluster);
        if (empty < 0)
            return empty;
        if (!empty)
            return FS_ERR_EXISTS;
    }

    uint16_t start_cluster = de.fst_clus_lo;
    if (start_cluster != 0)
    {
        uint32_t len = 0;
        rc = chain_length(start_cluster, &len);
        if (rc != FS_OK)
            return rc;
    }

    uint16_t parent = nodes[idx].parent_dir_cluster;
    int parent_idx = nodes[idx].parent;
    uint32_t entry_slot = nodes[idx].entry_slot;
    uint32_t lfn_count = nodes[idx].lfn_count;
    if (entry_slot + lfn_count != nodes[idx].dir_slot)
    {
        entry_slot = nodes[idx].dir_slot;
        lfn_count = 0;
    }

    /* Чистим осиротевшие LFN-цепочки после удаления. */
    rc = dir_cleanup_orphans(parent);
    if (rc != FS_OK)
        return rc;

    uint32_t total_slots = lfn_count + 1u;
    if (total_slots > LFN_MAX_SLOTS + 1u)
        return FS_ERR_DISK_IO;
    fat_dirent_t saved[LFN_MAX_SLOTS + 1u];
    for (uint32_t i = 0; i < total_slots; ++i)
    {
        rc = dirent_read(parent, entry_slot + i, &saved[i]);
        if (rc != FS_OK)
            return rc;
    }

    for (uint32_t i = 0; i < total_slots; ++i)
    {
        fat_dirent_t mod = saved[i];
        mod.name[0] = DIRENT_DELETED;
        rc = dirent_write(parent, entry_slot + i, &mod);
        if (rc != FS_OK)
        {
            for (uint32_t j = 0; j <= i && j < total_slots; ++j)
                (void)dirent_write(parent, entry_slot + j, &saved[j]);
            return rc;
        }
    }

    if (start_cluster != 0)
    {
        rc = free_cluster_chain(start_cluster);
        if (rc != FS_OK)
            return rc;
    }

    fat_timestamp_t ts = fat_now();
    rc = dir_touch_entry(parent_idx, ts);
    if (rc != FS_OK)
    {
        (void)sync_with_heal();
        return rc;
    }

    nodes[idx].used = 0;
    return sync_with_heal();
}

static int __fs_rmdir(int dir_idx)
{
    return remove_node_impl(dir_idx, 1);
}

static int __fs_remove_entry(int idx)
{
    return remove_node_impl(idx, 0);
}

static int __fs_find_in_dir(const char *name, const char *ext, int parent, fs_entry_t *out)
{
    if (!fs_initialized)
        return FS_ERR_NOT_INITIALIZED;
    if (!name || !name[0] || parent < 0 || parent >= FS_MAX_ENTRIES)
        return FS_ERR_INVALID_ARG;
    if (!nodes[parent].used || !nodes[parent].is_dir)
        return FS_ERR_NOT_DIR;

    uint16_t pdc = nodes[parent].start_cluster;
    int is_dot1 = name[0] == '.' && name[1] == '\0' && (!ext || !ext[0]);
    int is_dot2 = name[0] == '.' && name[1] == '.' && name[2] == '\0' && (!ext || !ext[0]);

    if (is_dot1 || is_dot2)
    {
        int idx;
        if (is_dot1)
        {
            idx = parent;
        }
        else if (pdc == 0)
        {
            idx = FS_ROOT_IDX;
        }
        else
        {
            fat_dirent_t dotdot;
            if (dirent_read(pdc, 1, &dotdot) != FS_OK || !is_dot2_entry(&dotdot))
                return FS_ERR_NOT_FOUND;
            uint16_t target_cluster = dotdot.fst_clus_lo;
            int16_t cached_parent = nodes[parent].parent;
            if (target_cluster == 0)
            {
                idx = FS_ROOT_IDX;
            }
            else if (cached_parent >= 0 && cached_parent < FS_MAX_ENTRIES && nodes[cached_parent].used &&
                     nodes[cached_parent].start_cluster == target_cluster)
            {
                idx = cached_parent;
            }
            else
            {
                idx = -1;
                for (int i = FS_ROOT_IDX; i < FS_MAX_ENTRIES; ++i)
                {
                    if (nodes[i].used && nodes[i].is_dir && nodes[i].start_cluster == target_cluster)
                    {
                        idx = i;
                        break;
                    }
                }
                if (idx < 0)
                    return FS_ERR_NOT_FOUND;
            }
        }

        if (out)
        {
            memset(out, 0, sizeof(*out));
            out->name[0] = '.';
            if (is_dot2)
                out->name[1] = '.';
            out->parent = (int16_t)parent;
            out->first_cluster = nodes[idx].start_cluster;
            out->size = 0;
            out->used = 1;
            out->is_dir = 1;
        }
        return idx;
    }

    char full[FS_NAME_MAX + FS_EXT_MAX + 2];
    if (!build_full_name(name, ext ? ext : "", full, sizeof(full)))
        return FS_ERR_NOT_FOUND;

    fat_dir_info_t info;
    int found = 0;
    int rc = lookup_in_dir(pdc, full, &info, &found);
    if (rc != FS_OK)
        return rc;
    if (!found)
        return FS_ERR_NOT_FOUND;

    int idx = node_from_info(parent, pdc, &info, NULL);
    if (idx < 0)
        return idx;

    if (out)
    {
        memset(out, 0, sizeof(*out));
        dir_info_to_name_ext(&info, out->name, FS_NAME_MAX, out->ext, FS_EXT_MAX);
        out->parent = (int16_t)parent;
        out->first_cluster = info.de.fst_clus_lo;
        out->size = (info.de.attr & ATTR_DIRECTORY) ? 0u : info.de.file_size;
        out->used = 1;
        out->is_dir = (info.de.attr & ATTR_DIRECTORY) ? 1u : 0u;
    }
    return idx;
}

static int __fs_get_all_in_dir(fs_entry_t *out_files, int max_files, int parent)
{
    if (!fs_initialized)
        return FS_ERR_NOT_INITIALIZED;
    if (parent < 0 || parent >= FS_MAX_ENTRIES || max_files < 0)
        return FS_ERR_INVALID_ARG;
    if (!nodes[parent].used || !nodes[parent].is_dir)
        return FS_ERR_NOT_DIR;

    uint16_t pdc = nodes[parent].start_cluster;
    int count = 0;
    uint32_t slot = 0;

    while (count < max_files)
    {
        fat_dir_info_t info;
        int rc = dir_scan_entry(pdc, &slot, &info);
        if (rc == 0)
            break;
        if (rc < 0)
            return FS_ERR_DISK_IO;

        if (pdc != 0 && (is_dot1_entry(&info.de) || is_dot2_entry(&info.de)))
            continue;

        node_from_info(parent, pdc, &info, NULL);

        fs_entry_t *o = &out_files[count];
        memset(o, 0, sizeof(*o));
        char nb[FS_NAME_MAX];
        char eb[FS_EXT_MAX];
        dir_info_to_name_ext(&info, nb, sizeof(nb), eb, sizeof(eb));
        uint8_t is_dir = (info.de.attr & ATTR_DIRECTORY) ? 1u : 0u;
        size_t nlen = strlen(nb);
        if (is_dir && nlen < FS_NAME_MAX - 2u)
        {
            memcpy(o->name, nb, nlen);
            o->name[nlen] = '/';
            o->name[nlen + 1] = '\0';
        }
        else
        {
            strncpy(o->name, nb, FS_NAME_MAX - 1u);
            o->name[FS_NAME_MAX - 1u] = '\0';
        }
        strncpy(o->ext, eb, FS_EXT_MAX - 1u);
        o->ext[FS_EXT_MAX - 1u] = '\0';
        o->parent = (int16_t)parent;
        o->first_cluster = info.de.fst_clus_lo;
        o->size = is_dir ? 0u : info.de.file_size;
        o->used = 1;
        o->is_dir = is_dir;
        count++;
    }
    return count;
}

static uint32_t count_free_clusters(void)
{
    uint32_t n = 0;
    for (uint32_t i = 2; i < g_fat_entry_count; ++i)
        if (fat_table[i] == FAT_FREE)
            n++;
    return n;
}

static int alloc_chain(uint32_t clusters, uint16_t *out_first)
{
    if (!out_first)
        return FS_ERR_INVALID_ARG;
    *out_first = 0;
    if (clusters == 0)
        return FS_OK;

    uint16_t first = 0, last = 0;
    for (uint32_t i = 0; i < clusters; ++i)
    {
        uint16_t nc = 0;
        int rc = alloc_cluster(&nc);
        if (rc != FS_OK)
        {
            if (first)
                free_cluster_chain(first);
            return rc;
        }
        if (!first)
            first = nc;
        else
        {
            fat_table[last] = nc;
            fat_dirty = 1;
        }
        last = nc;
    }
    *out_first = first;
    return FS_OK;
}

static void rollback_new_file(int idx)
{
    if (idx < 0 || idx >= FS_MAX_ENTRIES || !nodes[idx].used)
        return;
    uint16_t parent = nodes[idx].parent_dir_cluster;
    uint32_t slot = nodes[idx].entry_slot;
    uint32_t lfn = nodes[idx].lfn_count;
    if (slot + lfn != nodes[idx].dir_slot)
    {
        slot = nodes[idx].dir_slot;
        lfn = 0;
    }
    if (nodes[idx].start_cluster)
        free_cluster_chain(nodes[idx].start_cluster);
    nodes[idx].start_cluster = 0;
    nodes[idx].size = 0;
    (void)dir_mark_deleted_range(parent, slot, lfn + 1u, 1);
    int parent_idx = nodes[idx].parent;
    nodes[idx].used = 0;
    (void)dir_touch_entry(parent_idx, fat_now());
    (void)__fs_sync();
}

/* Откат in-place перезаписи старого файла. */
static void restore_existing_file(int idx, uint16_t old_start, uint32_t old_size,
                                  const uint8_t *backup, fat_timestamp_t ts)
{
    nodes[idx].start_cluster = old_start;
    nodes[idx].size = old_size;
    (void)chain_resize(idx, old_size);
    if (backup && old_size > 0 && valid_cluster(nodes[idx].start_cluster))
        (void)file_io(nodes[idx].start_cluster, 0, (uint8_t *)backup, old_size, 1);
    (void)update_node_dirent(idx, ts, 0);
    (void)sync_with_heal();
}

static int __fs_write_file_in_dir(const char *name, const char *ext, int parent, const void *data, size_t size)
{
    if (!fs_initialized)
        return FS_ERR_NOT_INITIALIZED;
    if (!name || !name[0])
        return FS_ERR_INVALID_ARG;
    if (parent < 0 || parent >= FS_MAX_ENTRIES)
        return FS_ERR_INVALID_ARG;
    if (!nodes[parent].used || !nodes[parent].is_dir)
        return FS_ERR_NOT_DIR;
    if (size > 0xFFFFFFFFu)
        return FS_ERR_NO_FAT_SPACE;
    if (size > 0 && !data)
        return FS_ERR_INVALID_ARG;

    char full[FS_NAME_MAX + FS_EXT_MAX + 2];
    if (!build_full_name(name, ext ? ext : "", full, sizeof(full)))
        return FS_ERR_BAD_NAME;

    uint16_t pdc = nodes[parent].start_cluster;
    fat_dir_info_t info;
    int found = 0;
    int rc = lookup_in_dir(pdc, full, &info, &found);
    if (rc != FS_OK)
        return rc;

    if (found)
    {
        if (info.de.attr & ATTR_DIRECTORY)
            return FS_ERR_INVALID_ARG;
        int idx = node_from_info(parent, pdc, &info, NULL);
        if (idx < 0)
            return idx;
        rc = node_check_readonly(idx);
        if (rc != FS_OK)
            return rc;
        rc = node_claim(idx, 0);
        if (rc != FS_OK)
            return rc;

        uint16_t old_start = nodes[idx].start_cluster;
        uint32_t old_size = nodes[idx].size;
        fat_timestamp_t ts = fat_now();

        uint64_t need64 = size ? ((uint64_t)size + g_bytes_per_cluster - 1u) / g_bytes_per_cluster : 0;
        if (need64 > g_count_of_clusters)
            return FS_ERR_NO_FAT_SPACE;
        uint32_t need = (uint32_t)need64;
        uint32_t freec = count_free_clusters();

        if (need <= freec)
        {
            /* COW: сначала новая цепочка, старая запись не тронута. */
            if (old_start != 0)
            {
                uint32_t old_len = 0;
                rc = chain_length(old_start, &old_len);
                if (rc != FS_OK)
                    return rc;
            }

            uint16_t new_start = 0;
            if (size > 0)
            {
                rc = alloc_chain(need, &new_start);
                if (rc != FS_OK)
                    return rc;
                rc = file_io(new_start, 0, (uint8_t *)data, size, 1);
                if (rc != FS_OK)
                {
                    free_cluster_chain(new_start);
                    return rc;
                }
            }

            nodes[idx].start_cluster = new_start;
            nodes[idx].size = (uint32_t)size;
            rc = sync_with_heal();
            if (rc == FS_OK)
                rc = update_node_dirent(idx, ts, 1);
            if (rc != FS_OK)
            {
                nodes[idx].start_cluster = old_start;
                nodes[idx].size = old_size;
                /* Новая цепочка может быть уже в FAT — освободить. */
                if (new_start)
                {
                    free_cluster_chain(new_start);
                    (void)sync_with_heal();
                }
                return rc;
            }

            if (old_start)
            {
                rc = free_cluster_chain(old_start);
                if (rc != FS_OK)
                    return rc;
            }
            return sync_with_heal();
        }

        /* Нет места под новую цепочку — перезаписываем старую. */
        if (size == 0)
        {
            nodes[idx].start_cluster = 0;
            nodes[idx].size = 0;
            rc = update_node_dirent(idx, ts, 1);
            if (rc != FS_OK)
            {
                nodes[idx].start_cluster = old_start;
                nodes[idx].size = old_size;
                return rc;
            }
            if (old_start)
            {
                rc = free_cluster_chain(old_start);
                if (rc != FS_OK)
                    return rc;
            }
            return sync_with_heal();
        }

        uint32_t old_clusters = 0;
        if (old_start)
        {
            rc = chain_length(old_start, &old_clusters);
            if (rc != FS_OK)
                return rc;
        }

        uint8_t *backup = NULL;
        if (old_start && old_size > 0)
        {
            backup = (uint8_t *)malloc(old_size);
            if (backup)
            {
                rc = file_io(old_start, 0, backup, old_size, 0);
                if (rc != FS_OK)
                {
                    free(backup);
                    return rc;
                }
            }
        }

        if (need > old_clusters)
        {
            rc = chain_resize(idx, (uint32_t)size);
            if (rc != FS_OK)
            {
                free(backup);
                return rc;
            }
        }
        rc = file_io(nodes[idx].start_cluster, 0, (uint8_t *)data, size, 1);
        if (rc != FS_OK)
        {
            restore_existing_file(idx, old_start, old_size, backup, ts);
            free(backup);
            return rc;
        }
        rc = chain_resize(idx, (uint32_t)size);
        if (rc != FS_OK)
        {
            restore_existing_file(idx, old_start, old_size, backup, ts);
            free(backup);
            return rc;
        }
        nodes[idx].size = (uint32_t)size;
        rc = update_node_dirent(idx, ts, 1);
        if (rc != FS_OK)
        {
            restore_existing_file(idx, old_start, old_size, backup, ts);
            free(backup);
            return rc;
        }
        rc = sync_with_heal();
        if (rc != FS_OK)
            restore_existing_file(idx, old_start, old_size, backup, ts);
        free(backup);
        return rc;
    }

    if (size == 0)
    {
        int cidx = __fs_create_file(name, ext, parent, NULL);
        return cidx < 0 ? cidx : FS_OK;
    }

    int cidx = __fs_create_file(name, ext, parent, NULL);
    if (cidx < 0)
        return cidx;
    int idx = cidx;

    rc = chain_resize(idx, (uint32_t)size);
    if (rc != FS_OK)
    {
        rollback_new_file(idx);
        return rc;
    }
    rc = file_io(nodes[idx].start_cluster, 0, (uint8_t *)data, size, 1);
    if (rc != FS_OK)
    {
        rollback_new_file(idx);
        return rc;
    }
    nodes[idx].size = (uint32_t)size;
    fat_timestamp_t ts = fat_now();
    rc = sync_with_heal();
    if (rc == FS_OK)
        rc = update_node_dirent(idx, ts, 1);
    if (rc != FS_OK)
    {
        rollback_new_file(idx);
        return rc;
    }
    rc = sync_with_heal();
    if (rc != FS_OK)
    {
        rollback_new_file(idx);
        return rc;
    }
    return FS_OK;
}

static int __fs_read_file_in_dir(const char *name, const char *ext, int parent, void *buf, size_t bufsize, size_t *out_size)
{
    if (!fs_initialized)
        return FS_ERR_NOT_INITIALIZED;
    if (!name || !name[0])
        return FS_ERR_INVALID_ARG;
    if (parent < 0 || parent >= FS_MAX_ENTRIES)
        return FS_ERR_INVALID_ARG;
    if (!nodes[parent].used || !nodes[parent].is_dir)
        return FS_ERR_NOT_DIR;

    char full[FS_NAME_MAX + FS_EXT_MAX + 2];
    if (!build_full_name(name, ext ? ext : "", full, sizeof(full)))
        return FS_ERR_NOT_FOUND;

    uint16_t pdc = nodes[parent].start_cluster;
    fat_dir_info_t info;
    int found = 0;
    int rc = lookup_in_dir(pdc, full, &info, &found);
    if (rc != FS_OK)
        return rc;
    if (!found)
        return FS_ERR_NOT_FOUND;
    if (info.de.attr & ATTR_DIRECTORY)
        return FS_ERR_INVALID_ARG;

    uint32_t fsize = info.de.file_size;
    if (bufsize < fsize)
        return FS_ERR_NO_SPACE;
    if (fsize == 0)
    {
        if (out_size)
            *out_size = 0;
        return FS_OK;
    }
    if (!buf)
        return FS_ERR_INVALID_ARG;

    int r = __fs_read(info.de.fst_clus_lo, buf, fsize);
    if (r < 0)
        return r;
    if ((size_t)r != fsize)
        return FS_ERR_DISK_IO;
    if (out_size)
        *out_size = fsize;
    return FS_OK;
}

/* ===================== Путь и родитель ===================== */

static int __fs_get_parent_idx(int idx)
{
    if (!fs_initialized)
        return FS_ERR_NOT_INITIALIZED;
    if (idx < 0 || idx >= FS_MAX_ENTRIES)
        return FS_ERR_INVALID_ARG;
    if (!nodes[idx].used)
        return FS_ERR_INVALID_ARG;
    return nodes[idx].parent;
}

static int __fs_build_path(int idx, char *buf, size_t size)
{
    if (!fs_initialized)
        return 0;
    if (!buf || size == 0)
        return 0;
    if (idx < 0 || idx >= FS_MAX_ENTRIES)
        return 0;
    if (!nodes[idx].used)
        return 0;
    if (idx == FS_ROOT_IDX)
    {
        if (size < 2)
            return 0;
        buf[0] = '/';
        buf[1] = '\0';
        return 1;
    }

    static char comp[FS_MAX_PATH_DEPTH][FS_NAME_MAX];
    int depth = 0;
    int cur = idx;
    while (cur != FS_ROOT_IDX && cur >= 0 && cur < FS_MAX_ENTRIES && nodes[cur].used &&
           depth < FS_MAX_PATH_DEPTH)
    {
        fat_dir_info_t info;
        uint32_t s = nodes[cur].entry_slot;
        int rc = dir_scan_entry(nodes[cur].parent_dir_cluster, &s, &info);
        if (rc != 1 || info.short_slot != nodes[cur].dir_slot)
            return 0;
        dir_info_full_name(&info, comp[depth], FS_NAME_MAX);
        depth++;
        cur = nodes[cur].parent;
    }
    if (cur != FS_ROOT_IDX)
        return 0;

    size_t total = 1;
    for (int i = 0; i < depth; ++i)
        total += 1 + strlen(comp[i]);
    if (total > size)
        return 0;

    size_t pos = 0;
    for (int i = depth - 1; i >= 0; --i)
    {
        buf[pos++] = '/';
        size_t l = strlen(comp[i]);
        memcpy(buf + pos, comp[i], l);
        pos += l;
    }
    buf[pos] = '\0';
    return 1;
}

/* ===================== Открытые файлы ===================== */

static int is_file(int idx)
{
    return fs_initialized && idx > 0 && nodes[idx].used && !nodes[idx].is_dir;
}

static long __fs_size(int idx)
{
    return is_file(idx) ? (long)nodes[idx].size : FS_ERR_NOT_FOUND;
}

/* DIR_LstAccDate не чаще раза в день; ошибка записи игнорируется. */
static void node_touch_access(int idx)
{
    uint16_t today = fat_now().date;
    if (nodes[idx].acc_date == today)
        return;
    nodes[idx].acc_date = today;

    fat_dirent_t de;
    if (dirent_read(nodes[idx].parent_dir_cluster, nodes[idx].dir_slot, &de) != FS_OK ||
        de.lst_acc_date == today)
        return;
    de.lst_acc_date = today;

    int pending = g_dirty_pending;
    g_dirty_pending = 0;
    (void)dirent_write(nodes[idx].parent_dir_cluster, nodes[idx].dir_slot, &de);
    g_dirty_pending = pending;
}

static long __fs_read_at(int idx, uint32_t off, void *buf, size_t n)
{
    if (!is_file(idx))
        return FS_ERR_NOT_FOUND;
    if (!buf)
        return FS_ERR_INVALID_ARG;
    if (off >= nodes[idx].size)
        return 0;
    if (n > nodes[idx].size - off)
        n = nodes[idx].size - off;
    if (n == 0)
        return 0;
    int rc = file_io(nodes[idx].start_cluster, off, (uint8_t *)buf, n, 0);
    if (rc != FS_OK)
    {
        (void)__fs_sync(); /* записать HrdErr */
        return rc;
    }
    node_touch_access(idx);
    return (long)n;
}

static long __fs_write_at(int idx, uint32_t off, const void *buf, size_t n, uint64_t token)
{
    if (!is_file(idx))
        return FS_ERR_NOT_FOUND;
    if (!buf)
        return FS_ERR_INVALID_ARG;
    if (!node_write_allowed(idx, token))
        return FS_ERR_BUSY;
    if (nodes[idx].attr & ATTR_READ_ONLY)
        return FS_ERR_ACCESS;
    if (n == 0)
        return 0;

    uint64_t limit = (uint64_t)g_count_of_clusters * g_bytes_per_cluster;
    if (off > limit || n > limit - off || (uint64_t)off + n > 0xFFFFFFFFull)
        return FS_ERR_NO_FAT_SPACE;

    uint32_t old_size = nodes[idx].size;
    uint32_t end = (uint32_t)((uint64_t)off + n);
    uint32_t new_size = end > old_size ? end : old_size;

    /* Бэкап перезаписываемого диапазона для отката при ошибке. */
    size_t backup_len = 0;
    if (off < old_size)
    {
        uint64_t avail = (uint64_t)old_size - off;
        backup_len = (uint64_t)n < avail ? n : (size_t)avail;
    }
    uint8_t *backup = NULL;
    if (backup_len > 0)
    {
        backup = (uint8_t *)malloc(backup_len);
        if (backup)
        {
            int brc = file_io(nodes[idx].start_cluster, off, backup, backup_len, 0);
            if (brc != FS_OK)
            {
                free(backup);
                return brc;
            }
        }
    }

    int rc = chain_resize(idx, new_size);
    if (rc != FS_OK)
    {
        if (backup)
            free(backup);
        return rc;
    }

    if (off > old_size)
    {
        rc = file_io(nodes[idx].start_cluster, old_size, NULL, (size_t)(off - old_size), 1);
        if (rc == FS_OK)
            rc = file_io(nodes[idx].start_cluster, off, (uint8_t *)buf, n, 1);
    }
    else
    {
        rc = file_io(nodes[idx].start_cluster, off, (uint8_t *)buf, n, 1);
    }

    if (rc != FS_OK)
    {
        (void)chain_resize(idx, old_size);
        if (backup)
        {
            (void)file_io(nodes[idx].start_cluster, off, backup, backup_len, 1);
            free(backup);
        }
        return rc;
    }

    nodes[idx].size = new_size;
    rc = sync_with_heal(); /* ничего не делает, если цепочка не менялась */
    if (rc == FS_OK)
        rc = node_commit(idx);
    if (rc != FS_OK)
    {
        (void)chain_resize(idx, old_size);
        nodes[idx].size = old_size;
        if (backup)
        {
            (void)file_io(nodes[idx].start_cluster, off, backup, backup_len, 1);
            free(backup);
        }
        (void)update_node_dirent(idx, fat_now(), 0);
        (void)__fs_sync();
        return rc;
    }
    if (backup)
        free(backup);
    return (long)n;
}

static int __fs_truncate(int idx, uint64_t token)
{
    if (!is_file(idx))
        return FS_ERR_NOT_FOUND;
    if (!node_write_allowed(idx, token))
        return FS_ERR_BUSY;
    if (nodes[idx].attr & ATTR_READ_ONLY)
        return FS_ERR_ACCESS;

    /* Сначала запись каталога, потом освобождение кластеров. */
    uint16_t old_start = nodes[idx].start_cluster;
    uint32_t old_size = nodes[idx].size;
    nodes[idx].start_cluster = 0;
    nodes[idx].size = 0;

    int rc = update_node_dirent(idx, fat_now(), 1);
    if (rc != FS_OK)
    {
        nodes[idx].start_cluster = old_start;
        nodes[idx].size = old_size;
        return rc;
    }

    rc = old_start ? free_cluster_chain(old_start) : FS_OK;
    int sync_rc = sync_with_heal();
    return rc != FS_OK ? rc : sync_rc;
}

static int __fs_get_attr(int idx)
{
    if (!fs_initialized)
        return FS_ERR_NOT_INITIALIZED;
    if (idx < 0 || idx >= FS_MAX_ENTRIES)
        return FS_ERR_INVALID_ARG;
    if (!nodes[idx].used)
        return FS_ERR_NOT_FOUND;
    return (int)nodes[idx].attr;
}

static int __fs_set_attr(int idx, uint8_t attr, uint8_t mask)
{
    if (!fs_initialized)
        return FS_ERR_NOT_INITIALIZED;
    if (idx <= 0 || idx >= FS_MAX_ENTRIES)
        return FS_ERR_INVALID_ARG; /* у корня нет записи каталога */
    if (!nodes[idx].used)
        return FS_ERR_NOT_FOUND;
    if (mask & (uint8_t)~ATTR_SETTABLE_MASK)
        return FS_ERR_INVALID_ARG;

    fat_dirent_t de;
    int rc = dirent_read(nodes[idx].parent_dir_cluster, nodes[idx].dir_slot, &de);
    if (rc != FS_OK)
        return rc;
    if (de.name[0] == DIRENT_FREE || de.name[0] == DIRENT_DELETED)
        return FS_ERR_NOT_FOUND;
    if ((de.attr & ATTR_LONG_NAME_MASK) == ATTR_LONG_NAME)
        return FS_ERR_DISK_IO;

    uint8_t change = (uint8_t)(mask & ATTR_SETTABLE_MASK);
    uint8_t new_attr = (uint8_t)((de.attr & ~change) | (attr & change));
    if (new_attr != de.attr)
    {
        de.attr = new_attr;
        rc = dirent_write(nodes[idx].parent_dir_cluster, nodes[idx].dir_slot, &de);
        if (rc != FS_OK)
            return rc;
        nodes[idx].attr = new_attr;
    }
    return FS_OK;
}

static int __fs_claim(int idx, uint64_t token)
{
    if (!is_file(idx))
        return FS_ERR_NOT_FOUND;
    if (!token)
        return FS_ERR_INVALID_ARG;
    return node_claim(idx, token);
}

static void __fs_unclaim(int idx, uint64_t token)
{
    if (!is_file(idx) || !token)
        return;
    uint64_t expected = token;
    atomic_compare_exchange_strong_explicit(&nodes[idx].writer_token, &expected, FS_NO_WRITER,
                                            memory_order_acq_rel, memory_order_relaxed);
}

/* Следующая запись с позиции *slot: 1 — есть, 0 — конец. */
static int __fs_readdir(int dir, uint32_t *slot, fs_entry_t *out)
{
    if (!fs_initialized)
        return FS_ERR_NOT_INITIALIZED;
    if (dir < 0 || dir >= FS_MAX_ENTRIES || !nodes[dir].used || !nodes[dir].is_dir)
        return FS_ERR_NOT_DIR;
    if (!slot || !out)
        return FS_ERR_INVALID_ARG;

    uint16_t pdc = nodes[dir].start_cluster;
    for (;;)
    {
        fat_dir_info_t info;
        int rc = dir_scan_entry(pdc, slot, &info);
        if (rc == 0)
            return 0;
        if (rc < 0)
            return FS_ERR_DISK_IO;
        if (pdc != 0 && (is_dot1_entry(&info.de) || is_dot2_entry(&info.de)))
            continue;

        memset(out, 0, sizeof(*out));
        dir_info_to_name_ext(&info, out->name, FS_NAME_MAX, out->ext, FS_EXT_MAX);
        out->parent = (int16_t)dir;
        out->first_cluster = info.de.fst_clus_lo;
        out->is_dir = (info.de.attr & ATTR_DIRECTORY) ? 1u : 0u;
        out->size = (info.de.attr & ATTR_DIRECTORY) ? 0u : info.de.file_size;
        out->used = 1;
        return 1;
    }
}

void fs_release_claim(uint64_t token)
{
    if (!token)
        return;
    for (int i = ENTRY_START_IDX; i < FS_MAX_ENTRIES; ++i)
    {
        uint64_t owner = token;
        atomic_compare_exchange_strong_explicit(&nodes[i].writer_token, &owner, FS_NO_WRITER,
                                                memory_order_acq_rel, memory_order_relaxed);
    }
}

/* ===================== Публичные обёртки ===================== */

static long sync_job(void *unused)
{
    (void)unused;
    return __fs_sync();
}

static long shutdown_job(void *unused)
{
    (void)unused;
    return __fs_unmount();
}

int fs_volume_was_dirty(void)
{
    return g_was_dirty;
}

int fs_sync(void)
{
    if (is_panic)
        return (int)fsd_call_panic(sync_job, NULL, FS_ERR_BUSY);
    if (fsd_quiesced())
        return FS_OK;
    return (int)fs_call(sync_job, NULL);
}

int fs_shutdown(void)
{
    return (int)fsd_quiesce(shutdown_job, NULL);
}

int fs_format(ide_disk_t *disk)
{
    FS_ENTER();
    return __fs_format(disk);
}

int fs_format_mbr(ide_disk_t *disk, uint32_t partition_start_lba)
{
    FS_ENTER();
    return __fs_format_mbr(disk, partition_start_lba);
}

int fs_init(ide_disk_t *disk)
{
    FS_ENTER();
    return __fs_init(disk);
}

int fs_mkdir(const char *name, int parent)
{
    FS_ENTER();
    return to_id(__fs_mkdir(name, to_idx(parent)));
}

int fs_rmdir(int dir_idx)
{
    FS_ENTER();
    return __fs_rmdir(to_idx(dir_idx));
}

int fs_create_file(const char *name, const char *ext, int parent, uint16_t *out_cluster)
{
    FS_ENTER();
    return to_id(__fs_create_file(name, ext, to_idx(parent), out_cluster));
}

int fs_remove_entry(int idx)
{
    FS_ENTER();
    return __fs_remove_entry(to_idx(idx));
}

int fs_find_in_dir(const char *name, const char *ext, int parent, fs_entry_t *out)
{
    FS_ENTER();
    return to_id(__fs_find_in_dir(name, ext, to_idx(parent), out));
}

int fs_get_all_in_dir(fs_entry_t *out_files, int max_files, int parent)
{
    FS_ENTER();
    return __fs_get_all_in_dir(out_files, max_files, to_idx(parent));
}

int fs_read(uint16_t first_cluster, void *buf, size_t size)
{
    FS_ENTER();
    return __fs_read(first_cluster, buf, size);
}

int fs_write(uint16_t first_cluster, const void *buf, size_t size)
{
    FS_ENTER();
    int rc = claim_by_cluster(first_cluster);
    return rc == FS_OK ? __fs_write(first_cluster, buf, size) : rc;
}

int fs_write_file_in_dir(const char *name, const char *ext, int parent, const void *data, size_t size)
{
    FS_ENTER();
    return __fs_write_file_in_dir(name, ext, to_idx(parent), data, size);
}

int fs_read_file_in_dir(const char *name, const char *ext, int parent, void *buf, size_t bufsize, size_t *out_size)
{
    FS_ENTER();
    return __fs_read_file_in_dir(name, ext, to_idx(parent), buf, bufsize, out_size);
}

int fs_get_parent_idx(int idx)
{
    FS_ENTER();
    return to_id(__fs_get_parent_idx(to_idx(idx)));
}

int fs_build_path(int idx, char *buf, size_t size)
{
    FS_ENTER();
    return __fs_build_path(to_idx(idx), buf, size);
}

long fs_size(int id)
{
    FS_ENTER();
    return __fs_size(to_idx(id));
}

long fs_read_at(int id, uint32_t off, void *buf, size_t n)
{
    FS_ENTER();
    return __fs_read_at(to_idx(id), off, buf, n);
}

long fs_write_at(int id, uint32_t off, const void *buf, size_t n, uint64_t token)
{
    FS_ENTER();
    return __fs_write_at(to_idx(id), off, buf, n, token);
}

int fs_truncate(int id, uint64_t token)
{
    FS_ENTER();
    return __fs_truncate(to_idx(id), token);
}

int fs_claim(int id, uint64_t token)
{
    FS_ENTER();
    return __fs_claim(to_idx(id), token);
}

void fs_unclaim(int id, uint64_t token)
{
    FS_ENTER();
    __fs_unclaim(to_idx(id), token);
}

int fs_get_attr(int id)
{
    FS_ENTER();
    return __fs_get_attr(to_idx(id));
}

int fs_set_attr(int id, uint8_t attr, uint8_t mask)
{
    FS_ENTER();
    return __fs_set_attr(to_idx(id), attr, mask);
}

int fs_readdir(int dir_id, uint32_t *slot, fs_entry_t *out)
{
    FS_ENTER();
    return __fs_readdir(to_idx(dir_id), slot, out);
}
