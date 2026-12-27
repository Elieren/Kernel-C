// fs.c
// Драйвер FAT16, совместимый со спецификацией Microsoft FAT (fatgen103) и драйверами vfat/msdos Linux; монтируется как обычный FAT16-диск.
// Layout тома: [BPB, 1 сектор][FAT #1][FAT #2][корневой каталог фикс. размера][область данных].
// Подкаталоги — обычные цепочки кластеров с 32-байтными записями, включая "." и "..".

#include "fs.h"
#include "lib/string/string.h"
#include "fs/fsd/fsd.h"
#include "kernel/time/clock/clock.h"
#include "kernel/panic/panic.h"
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

/* ===================== Параметры и константы формата ===================== */

#define BYTES_PER_SECTOR 512u

/* Классическое значение: даёт 32 сектора (16384 байта) корневого каталога. */
#define ROOT_ENTRY_COUNT 512u

#define RESERVED_SECTORS 1u
#define NUM_FATS 2u

/* Макс. размер одной копии FAT в памяти: 256 секторов = 65536 записей — хватает на максимальный FAT16-том (65524 кластера + 2 служебные). */
#define FAT_MAX_SECTORS 256u
#define FAT_MAX_ENTRIES (FAT_MAX_SECTORS * BYTES_PER_SECTOR / 2u)

#define MEDIA_DESCRIPTOR 0xF8u /* жёсткий диск */
#define BOOT_SIG_EXT 0x29u     /* расширенная сигнатура BPB */
#define BOOT_SECTOR_SIGNATURE 0xAA55u

/* Диапазон числа кластеров для FAT16 по спецификации (меньше — FAT12, больше — FAT32). */
#define FAT16_MIN_CLUSTERS 4085u
#define FAT16_MAX_CLUSTERS 65524u

/* Специальные значения записи FAT. */
#define FAT_RESERVED_MIN 0xFFF0u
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

/* Биты DIR_NTRes: регистр короткого имени для показа "file.txt" вместо "FILE.TXT" без LFN. */
#define NTRES_NAME_LOWER 0x08u
#define NTRES_EXT_LOWER 0x10u

#define DIRENT_FREE 0x00u
#define DIRENT_DELETED 0xE5u

/* Короткие буферы под 8.3-имя/расширение (без учёта длинных имён). */
#define SFN_NAME_CAP 9 /* 8 символов + '\0' */
#define SFN_EXT_CAP 4  /* 3 символа + '\0' */

/* Ограничение на глубину пути в __fs_build_path(защита стека). */
#define FS_MAX_PATH_DEPTH 128

/* ===================== On-disk структуры ===================== */

/* BIOS Parameter Block / загрузочный сектор FAT12/16 (ровно 512 байт). */
typedef struct __attribute__((packed))
{
    uint8_t jmp_boot[3];         // 0xEB,0x3C,0x90 — короткий переход, кода загрузки нет
    char oem_name[8];            // название "производителя"
    uint16_t bytes_per_sector;   // 512
    uint8_t sectors_per_cluster; // степень двойки: 1,2,4,...,64
    uint16_t reserved_sector_count;
    uint8_t num_fats;          // 2
    uint16_t root_entry_count; // ROOT_ENTRY_COUNT
    uint16_t total_sectors_16; // используется, если том <65536 секторов, иначе 0
    uint8_t media;             // 0xF8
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

_Static_assert(sizeof(fat16_bpb_t) == 512, "fat16_bpb_t must be exactly 512 bytes");

/* Стандартная 32-байтная запись каталога FAT (короткое имя 8.3). */
typedef struct __attribute__((packed))
{
    uint8_t name[11]; // 8.3, дополнено пробелами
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

/* ===================== Внутрисеансовый кэш дескрипторов ===================== */
/* idx (fs.h) — лёгкий кэш-хэндл поверх диска: FAT16 не хранит inode-номеров, единственный устойчивый идентификатор записи — её положение (кластер каталога + слот); nodes[] лишь транслирует handle -> расположение. */
typedef struct
{
    uint8_t used;
    uint8_t is_dir;
    int16_t parent;              // idx родителя, -1 для корня
    uint16_t parent_dir_cluster; // 0 = запись лежит в корневом каталоге
    uint16_t dir_slot;           // номер 32-байтной записи внутри каталога родителя
    uint16_t start_cluster;      // первый кластер данных/содержимого; 0 = не выделен (для корня — всегда 0)
    uint32_t size;
    _Atomic uint64_t writer_token; // FS_NO_WRITER или токен writer-описания
} fs_node_t;

static fs_node_t nodes[FS_MAX_ENTRIES];

/* ===================== Глобальное состояние диска/тома ===================== */

static ide_disk_t *g_disk = NULL;
static int fs_initialized = 0;

static uint8_t g_sectors_per_cluster;
static uint16_t g_reserved_sectors;
static uint16_t g_root_entry_count;
static uint16_t g_fat_size_sectors;
static uint32_t g_total_sectors;

static uint32_t g_fat1_lba;
static uint32_t g_fat2_lba;
static uint32_t g_root_dir_lba;
static uint32_t g_root_dir_sectors;
static uint32_t g_data_lba;
static uint32_t g_count_of_clusters;
static uint32_t g_fat_entry_count; /* = g_count_of_clusters + 2 */
static uint32_t g_bytes_per_cluster;

static uint16_t fat_table[FAT_MAX_ENTRIES];
static uint16_t fat_on_disk[FAT_MAX_ENTRIES]; /* то, что уже на диске: save_fat() пишет только отличия */
static int fat_unknown;                       /* fat_on_disk недостоверна (сбой записи): писать FAT целиком */
static int fat_dirty = 0;

/* Смещение тома от физического начала диска, в секторах.
   0 — том занимает весь диск с LBA 0 (superfloppy, без таблицы разделов).
   >0 — том это раздел MBR, начинающийся с данного LBA. */
static uint32_t g_partition_lba = 0;
static uint32_t g_partition_sectors = 0; /* размер раздела в секторах; 0, если том занимает весь диск */

/* ===================== Низкоуровневый ввод-вывод ===================== */

/* кэш секторов: прямое отображение, сквозная запись */
#define SECTOR_CACHE_WAYS 64u /* степень двойки */

static struct sector_cache_entry
{
    uint64_t lba; /* физический LBA */
    uint8_t valid;
    uint8_t data[BYTES_PER_SECTOR];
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

static int disk_read_sectors(uint64_t lba, uint32_t count, void *buffer)
{
    if (!g_disk || !fs_initialized)
        return FS_ERR_NOT_INITIALIZED;

    uint64_t phys = lba + g_partition_lba;

    if (count == 1)
    {
        struct sector_cache_entry *e = sector_cache_slot(phys);
        if (e->valid && e->lba == phys)
        {
            memcpy(buffer, e->data, BYTES_PER_SECTOR);
            return FS_OK;
        }

        int rc = ide_read_sectors(g_disk, phys, 1, e->data);
        if (rc != IDE_OK)
        {
            e->valid = 0; /* буфер мог быть записан частично */
            return FS_ERR_DISK_IO;
        }
        e->lba = phys;
        e->valid = 1;
        memcpy(buffer, e->data, BYTES_PER_SECTOR);
        return FS_OK;
    }

    /* большие чтения мимо кэша */
    int rc = ide_read_sectors(g_disk, phys, count, buffer);
    if (rc != IDE_OK)
        return FS_ERR_DISK_IO;

    return FS_OK;
}

static int disk_write_sectors(uint64_t lba, uint32_t count, const void *buffer)
{
    if (!g_disk || !fs_initialized)
        return FS_ERR_NOT_INITIALIZED;

    uint64_t phys = lba + g_partition_lba;
    int rc = ide_write_sectors(g_disk, phys, count, buffer);

    /* обновляем кэш при успехе, иначе выбрасываем; длинная запись сектора в кэш не кладёт */
    const uint8_t *src = (const uint8_t *)buffer;
    for (uint32_t i = 0; i < count; ++i)
    {
        struct sector_cache_entry *e = sector_cache_slot(phys + i);
        if (count == 1 && rc == IDE_OK)
        {
            memcpy(e->data, src, BYTES_PER_SECTOR);
            e->lba = phys;
            e->valid = 1;
        }
        else if (e->valid && e->lba == phys + i)
        {
            if (rc == IDE_OK)
                memcpy(e->data, src + (size_t)i * BYTES_PER_SECTOR, BYTES_PER_SECTOR);
            else
                e->valid = 0;
        }
    }

    if (rc != IDE_OK)
        return FS_ERR_DISK_IO;

    return FS_OK;
}

/* ===================== Геометрия тома ===================== */

static void apply_layout(const fat16_bpb_t *bpb)
{
    g_sectors_per_cluster = bpb->sectors_per_cluster;
    g_reserved_sectors = bpb->reserved_sector_count;
    g_root_entry_count = bpb->root_entry_count;
    g_fat_size_sectors = bpb->fat_size_16;
    g_total_sectors = bpb->total_sectors_16 ? bpb->total_sectors_16 : bpb->total_sectors_32;

    g_fat1_lba = g_reserved_sectors;
    g_fat2_lba = g_fat1_lba + g_fat_size_sectors;
    g_root_dir_sectors = ((uint32_t)g_root_entry_count * 32u + BYTES_PER_SECTOR - 1u) / BYTES_PER_SECTOR;
    g_root_dir_lba = g_fat2_lba + g_fat_size_sectors;
    g_data_lba = g_root_dir_lba + g_root_dir_sectors;

    if (g_total_sectors > g_data_lba && g_sectors_per_cluster > 0)
    {
        uint32_t data_sectors = g_total_sectors - g_data_lba;
        g_count_of_clusters = data_sectors / g_sectors_per_cluster;
    }
    else
    {
        g_count_of_clusters = 0;
    }

    g_fat_entry_count = g_count_of_clusters + 2u;
    g_bytes_per_cluster = (uint32_t)g_sectors_per_cluster * BYTES_PER_SECTOR;
}

/* Подбирает sectors_per_cluster и fat_size_16 так, чтобы число кластеров попало в диапазон FAT16, а FAT влезла в статический буфер; при избытке места используется только часть диска. */
static int choose_layout(uint32_t total_sectors, uint8_t *out_spc, uint16_t *out_fatsz, uint32_t *out_total_used)
{
    static const uint8_t spc_table[] = {1, 2, 4, 8, 16, 32, 64};
    const uint32_t root_dir_sectors = (ROOT_ENTRY_COUNT * 32u + BYTES_PER_SECTOR - 1u) / BYTES_PER_SECTOR;

    for (size_t i = 0; i < sizeof(spc_table); ++i)
    {
        uint8_t spc = spc_table[i];
        uint32_t avail = total_sectors;

        if (avail <= RESERVED_SECTORS + root_dir_sectors)
            continue;

        uint32_t tmp1 = avail - (RESERVED_SECTORS + root_dir_sectors);
        uint32_t tmp2 = 256u * spc + NUM_FATS;
        uint32_t fatsz = (tmp1 + tmp2 - 1u) / tmp2; /* формула из спецификации Microsoft FAT */

        if (fatsz == 0 || fatsz > FAT_MAX_SECTORS)
            continue;

        uint32_t data_sectors = avail - (RESERVED_SECTORS + NUM_FATS * fatsz + root_dir_sectors);
        uint32_t clusters = data_sectors / spc;

        if (clusters < FAT16_MIN_CLUSTERS)
            continue;

        if (clusters > FAT16_MAX_CLUSTERS)
        {
            /* диск больше максимального FAT16-тома при этом размере кластера — обрезаем */
            clusters = FAT16_MAX_CLUSTERS;
            data_sectors = clusters * (uint32_t)spc;
            avail = RESERVED_SECTORS + NUM_FATS * fatsz + root_dir_sectors + data_sectors;

            tmp1 = avail - (RESERVED_SECTORS + root_dir_sectors);
            fatsz = (tmp1 + tmp2 - 1u) / tmp2;
            if (fatsz == 0 || fatsz > FAT_MAX_SECTORS)
                continue;

            data_sectors = avail - (RESERVED_SECTORS + NUM_FATS * fatsz + root_dir_sectors);
            clusters = data_sectors / spc;
            if (clusters < FAT16_MIN_CLUSTERS || clusters > FAT16_MAX_CLUSTERS)
                continue;

            avail = RESERVED_SECTORS + NUM_FATS * fatsz + root_dir_sectors + clusters * (uint32_t)spc;
        }

        *out_spc = spc;
        *out_fatsz = (uint16_t)fatsz;
        *out_total_used = avail;
        return FS_OK;
    }

    return FS_ERR_DISK_TOO_SMALL;
}

static uint64_t cluster_to_lba(uint16_t cluster)
{
    if (cluster < 2)
        return 0;
    return (uint64_t)g_data_lba + (uint64_t)(cluster - 2) * g_sectors_per_cluster;
}

/* ===================== Работа с таблицей FAT ===================== */

static uint16_t alloc_cluster(void)
{
    for (uint32_t i = 2; i < g_fat_entry_count; ++i)
    {
        if (fat_table[i] == FAT_FREE)
        {
            fat_table[i] = FAT_EOF;
            fat_dirty = 1;
            return (uint16_t)i;
        }
    }
    return FAT_NO_CLUSTER;
}

static void free_cluster_chain(uint16_t first)
{
    if (first < 2 || first >= g_fat_entry_count)
        return;

    uint16_t cur = first;
    while (cur >= 2 && cur < g_fat_entry_count)
    {
        uint16_t next = fat_table[cur];
        fat_table[cur] = FAT_FREE;
        fat_dirty = 1;

        if (next == FAT_FREE || next >= FAT_EOC_MIN)
            break;
        cur = next;
    }
}

/* n-й (от 0) кластер в цепочке от start; 0, если цепочка короче. */
static uint16_t walk_chain(uint16_t start, uint32_t n)
{
    uint16_t cur = start;
    if (cur < 2 || cur >= g_fat_entry_count)
        return 0;

    for (uint32_t i = 0; i < n; ++i)
    {
        uint16_t nxt = fat_table[cur];
        if (nxt == FAT_FREE || nxt >= FAT_EOC_MIN)
            return 0;
        cur = nxt;
        if (cur < 2 || cur >= g_fat_entry_count)
            return 0;
    }
    return cur;
}

static int fat_copy_valid(const uint16_t *tbl)
{
    if (tbl[0] != (uint16_t)(0xFF00u | MEDIA_DESCRIPTOR))
        return 0;
    if (tbl[1] < FAT_EOC_MIN)
        return 0;

    for (uint32_t i = 2; i < g_fat_entry_count; ++i)
    {
        uint16_t v = tbl[i];
        if (v == FAT_FREE)
            continue;
        if (v >= 2 && v < g_fat_entry_count)
            continue;
        if (v >= FAT_RESERVED_MIN) /* бэд-кластер/резерв/конец цепочки */
            continue;
        return 0;
    }
    return 1;
}

static int load_fat(void)
{
    int rc1 = disk_read_sectors(g_fat1_lba, g_fat_size_sectors, fat_table);
    int rc2 = disk_read_sectors(g_fat2_lba, g_fat_size_sectors, fat_on_disk);

    int v1 = (rc1 == FS_OK) && fat_copy_valid(fat_table);
    int v2 = (rc2 == FS_OK) && fat_copy_valid(fat_on_disk);
    fat_unknown = 0;

    if (v1 && v2)
    {
        if (memcmp(fat_table, fat_on_disk, (size_t)g_fat_entry_count * 2u) != 0)
            fat_unknown = disk_write_sectors(g_fat2_lba, g_fat_size_sectors, fat_table) != FS_OK; /* рассинхрон — чиним вторую копию */
        return FS_OK;
    }
    if (v1)
    {
        fat_unknown = disk_write_sectors(g_fat2_lba, g_fat_size_sectors, fat_table) != FS_OK;
        return FS_OK;
    }
    if (v2)
    {
        memcpy(fat_table, fat_on_disk, (size_t)g_fat_entry_count * 2u);
        fat_unknown = disk_write_sectors(g_fat1_lba, g_fat_size_sectors, fat_table) != FS_OK;
        return FS_OK;
    }
    return FS_ERR_DISK_IO;
}

/* Записать изменившиеся секторы: сначала в первую копию, затем во вторую */
static int save_fat(void)
{
    const uint8_t *mem = (const uint8_t *)fat_table;
    uint8_t *disk = (uint8_t *)fat_on_disk;
    const uint32_t copies[NUM_FATS] = {g_fat1_lba, g_fat2_lba};

    for (uint32_t i = 0; i < NUM_FATS; ++i)
    {
        for (uint32_t s = 0; s < g_fat_size_sectors; ++s)
        {
            size_t off = (size_t)s * BYTES_PER_SECTOR;
            if (!fat_unknown && !memcmp(mem + off, disk + off, BYTES_PER_SECTOR))
                continue;

            int rc = disk_write_sectors(copies[i] + s, 1, mem + off);
            if (rc != FS_OK)
            {
                fat_unknown = 1; /* следующий вызов перепишет всё */
                return rc;
            }
        }
    }

    fat_unknown = 0;
    memcpy(disk, mem, (size_t)g_fat_size_sectors * BYTES_PER_SECTOR);
    fat_dirty = 0;
    return FS_OK;
}

static int __fs_sync(void)
{
    if (!fs_initialized)
        return FS_ERR_NOT_INITIALIZED;
    if (fat_dirty)
        return save_fat();
    return FS_OK;
}

/* ===================== Даты/время каталожных записей ===================== */

static uint16_t fat_pack_date(int year, int month, int day)
{
    return (uint16_t)((((year - 1980) & 0x7F) << 9) | ((month & 0xF) << 5) | (day & 0x1F));
}

static uint16_t fat_pack_time(int hour, int min, int sec)
{
    return (uint16_t)(((hour & 0x1F) << 11) | ((min & 0x3F) << 5) | ((sec / 2) & 0x1F));
}

#define FS_DEFAULT_DATE fat_pack_date(system_date.year, system_date.month, system_date.day)
#define FS_DEFAULT_TIME fat_pack_time(system_clock.hh, system_clock.mm, system_clock.ss)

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

/* name/ext -> 11-байтное короткое имя FAT, строго верхний регистр (по спецификации FAT). NTRes всегда 0.
   Длинных имён нет: имя либо ложится в 8.3 как есть, либо FS_ERR_BAD_NAME. Обрезка склеивала разные
   файлы в один (verylongname1/2 -> VERYLONG). */
static int make_short_name(const char *name, const char *ext, uint8_t out11[11], uint8_t *nt_res_out)
{
    for (int i = 0; i < 11; ++i)
        out11[i] = ' ';

    size_t nlen = name ? strlen(name) : 0;
    size_t elen = ext ? strlen(ext) : 0;
    if (nlen == 0 || nlen > 8 || elen > 3)
        return FS_ERR_BAD_NAME;

    for (size_t i = 0; i < nlen; ++i)
    {
        unsigned char c = (unsigned char)name[i];
        if (c >= 'a' && c <= 'z')
            c = (unsigned char)(c - 'a' + 'A');
        if (!is_valid_sfn_char(c))
            return FS_ERR_BAD_NAME;
        out11[i] = c;
    }
    if (out11[0] == 0xE5) /* зарезервированное правило спецификации FAT */
        out11[0] = 0x05;

    for (size_t i = 0; i < elen; ++i)
    {
        unsigned char c = (unsigned char)ext[i];
        if (c >= 'a' && c <= 'z')
            c = (unsigned char)(c - 'a' + 'A');
        if (!is_valid_sfn_char(c))
            return FS_ERR_BAD_NAME;
        out11[8 + i] = c;
    }

    if (nt_res_out)
        *nt_res_out = 0;
    return FS_OK;
}

/* Обратное преобразование: короткое имя -> name/ext, пробелы справа обрезаются.
   Регистр не восстанавливается — короткое имя FAT всегда в верхнем регистре по спецификации. */
static void parse_short_name(const uint8_t in11[11], uint8_t nt_res, char *name_out, size_t name_cap, char *ext_out, size_t ext_cap)
{
    (void)nt_res;

    uint8_t buf[11];
    memcpy(buf, in11, 11);
    if (buf[0] == 0x05)
        buf[0] = 0xE5;

    int nlen = 8;
    while (nlen > 0 && buf[nlen - 1] == ' ')
        nlen--;
    int elen = 3;
    while (elen > 0 && buf[8 + elen - 1] == ' ')
        elen--;

    int copy_n = nlen;
    if (name_cap > 0 && (size_t)copy_n >= name_cap)
        copy_n = (int)name_cap - 1;
    if (copy_n < 0)
        copy_n = 0;
    for (int i = 0; i < copy_n; ++i)
        name_out[i] = (char)buf[i];
    if (name_cap > 0)
        name_out[copy_n] = '\0';

    int copy_e = elen;
    if (ext_cap > 0 && (size_t)copy_e >= ext_cap)
        copy_e = (int)ext_cap - 1;
    if (copy_e < 0)
        copy_e = 0;
    for (int i = 0; i < copy_e; ++i)
        ext_out[i] = (char)buf[8 + i];
    if (ext_cap > 0)
        ext_out[copy_e] = '\0';
}

static int is_dot1_entry(const fat_dirent_t *de) { return de->name[0] == '.' && de->name[1] == ' '; }
static int is_dot2_entry(const fat_dirent_t *de) { return de->name[0] == '.' && de->name[1] == '.' && de->name[2] == ' '; }

/* ===================== Доступ к 32-байтным записям каталога ===================== */
/* start_cluster == 0 — корневой каталог (фиксированная область после FAT); иначе — цепочка кластеров в области данных. */

static int dirent_read(uint16_t start_cluster, uint32_t slot, fat_dirent_t *out)
{
    uint32_t lba, off;

    if (start_cluster == 0)
    {
        if (slot >= g_root_entry_count)
            return FS_ERR_INVALID_ARG;
        uint32_t byte_off = slot * 32u;
        lba = g_root_dir_lba + byte_off / BYTES_PER_SECTOR;
        off = byte_off % BYTES_PER_SECTOR;
    }
    else
    {
        uint32_t entries_per_cluster = g_bytes_per_cluster / 32u;
        uint32_t cl_index = slot / entries_per_cluster;
        uint32_t off_in_cl = slot % entries_per_cluster;

        uint16_t cl = walk_chain(start_cluster, cl_index);
        if (cl == 0)
            return FS_ERR_INVALID_ARG;

        uint32_t byte_off = off_in_cl * 32u;
        lba = (uint32_t)cluster_to_lba(cl) + byte_off / BYTES_PER_SECTOR;
        off = byte_off % BYTES_PER_SECTOR;
    }

    uint8_t buf[BYTES_PER_SECTOR];
    int rc = disk_read_sectors(lba, 1, buf);
    if (rc != FS_OK)
        return rc;

    memcpy(out, buf + off, sizeof(fat_dirent_t));
    return FS_OK;
}

static int dirent_write(uint16_t start_cluster, uint32_t slot, const fat_dirent_t *in)
{
    uint32_t lba, off;

    if (start_cluster == 0)
    {
        if (slot >= g_root_entry_count)
            return FS_ERR_INVALID_ARG;
        uint32_t byte_off = slot * 32u;
        lba = g_root_dir_lba + byte_off / BYTES_PER_SECTOR;
        off = byte_off % BYTES_PER_SECTOR;
    }
    else
    {
        uint32_t entries_per_cluster = g_bytes_per_cluster / 32u;
        uint32_t cl_index = slot / entries_per_cluster;
        uint32_t off_in_cl = slot % entries_per_cluster;

        uint16_t cl = walk_chain(start_cluster, cl_index);
        if (cl == 0)
            return FS_ERR_INVALID_ARG;

        uint32_t byte_off = off_in_cl * 32u;
        lba = (uint32_t)cluster_to_lba(cl) + byte_off / BYTES_PER_SECTOR;
        off = byte_off % BYTES_PER_SECTOR;
    }

    uint8_t buf[BYTES_PER_SECTOR];
    int rc = disk_read_sectors(lba, 1, buf);
    if (rc != FS_OK)
        return rc;

    memcpy(buf + off, in, sizeof(fat_dirent_t));
    return disk_write_sectors(lba, 1, buf);
}

/* Шаг перебора каталога, пропуская удалённые/LFN/метку тома; 1 = запись найдена, 0 = конец каталога, -1 = ошибка диска. */
static int dir_scan_step(uint16_t start_cluster, uint32_t *slot, fat_dirent_t *out)
{
    for (;;)
    {
        uint32_t s = *slot;
        int rc = dirent_read(start_cluster, s, out);
        if (rc == FS_ERR_INVALID_ARG)
            return 0; /* вышли за пределы выделенной каталогу области */
        if (rc != FS_OK)
            return -1;

        if (out->name[0] == DIRENT_FREE)
            return 0; /* официальный признак конца каталога */

        *slot = s + 1;

        if (out->name[0] == DIRENT_DELETED)
            continue;
        if (out->attr == ATTR_LONG_NAME)
            continue;
        if ((out->attr & ATTR_VOLUME_ID) && !(out->attr & ATTR_DIRECTORY))
            continue;

        return 1;
    }
}

static int dir_is_empty(uint16_t start_cluster)
{
    uint32_t slot = 0;
    fat_dirent_t de;
    while (dir_scan_step(start_cluster, &slot, &de) == 1)
    {
        if (start_cluster != 0 && (is_dot1_entry(&de) || is_dot2_entry(&de)))
            continue;
        return 0;
    }
    return 1;
}

/* Находит свободный слот (0x00/0xE5); для не-корневых каталогов при нехватке места растит цепочку новым кластером. */
static int dir_find_free_slot(uint16_t start_cluster, uint32_t *out_slot)
{
    uint32_t slot = 0;
    fat_dirent_t de;

    for (;;)
    {
        int rc = dirent_read(start_cluster, slot, &de);
        if (rc == FS_ERR_INVALID_ARG)
            break;
        if (rc != FS_OK)
            return rc;

        if (de.name[0] == DIRENT_FREE || de.name[0] == DIRENT_DELETED)
        {
            *out_slot = slot;
            return FS_OK;
        }
        slot++;
    }

    if (start_cluster == 0)
        return FS_ERR_NO_SPACE; /* корневой каталог фиксированного размера заполнен */

    uint16_t cur = start_cluster;
    for (;;)
    {
        if (cur < 2 || cur >= g_fat_entry_count)
            return FS_ERR_DISK_IO;
        uint16_t nxt = fat_table[cur];
        if (nxt == FAT_FREE || nxt >= FAT_EOC_MIN)
            break;
        cur = nxt;
    }

    uint16_t nc = alloc_cluster();
    if (nc == FAT_NO_CLUSTER)
        return FS_ERR_NO_FAT_SPACE;

    uint8_t zero_sector[BYTES_PER_SECTOR];
    memset(zero_sector, 0, sizeof(zero_sector));
    uint64_t base_lba = cluster_to_lba(nc);
    for (uint32_t s = 0; s < g_sectors_per_cluster; ++s)
    {
        int rc = disk_write_sectors(base_lba + s, 1, zero_sector);
        if (rc != FS_OK)
        {
            fat_table[nc] = FAT_FREE;
            return rc;
        }
    }

    fat_table[cur] = nc;
    fat_table[nc] = FAT_EOF;
    fat_dirty = 1;

    *out_slot = slot; /* ровно первый индекс только что добавленного кластера */
    return FS_OK;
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
        node_gen[i] = (node_gen[i] + 1) & 0x7FFF;
        return i;
    }
    return -1;
}

static int find_or_alloc_node(int16_t parent, uint16_t parent_dir_cluster, uint16_t dir_slot,
                              uint8_t is_dir, uint16_t start_cluster, uint32_t size)
{
    for (int i = ENTRY_START_IDX; i < FS_MAX_ENTRIES; ++i)
    {
        if (nodes[i].used && nodes[i].parent == parent &&
            nodes[i].parent_dir_cluster == parent_dir_cluster && nodes[i].dir_slot == dir_slot)
        {
            nodes[i].is_dir = is_dir;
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
        node_gen[i] = (node_gen[i] + 1) & 0x7FFF;
        atomic_store_explicit(&nodes[i].writer_token, FS_NO_WRITER, memory_order_relaxed);
        nodes[i].used = 1;
        nodes[i].is_dir = is_dir;
        nodes[i].parent = parent;
        nodes[i].parent_dir_cluster = parent_dir_cluster;
        nodes[i].dir_slot = dir_slot;
        nodes[i].start_cluster = start_cluster;
        nodes[i].size = size;
        return i;
    }
    return FS_ERR_NO_SPACE;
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

/* ===================== MBR / таблица разделов ===================== */

#define MBR_SIGNATURE 0xAA55u
#define MBR_PART_TABLE_OFFSET 0x1BEu
#define MBR_PART_ENTRY_SIZE 16u
#define MBR_PART_COUNT 4u

#define PART_TYPE_EMPTY 0x00u
#define PART_TYPE_FAT16_SMALL 0x04u /* FAT16, том < 32 МБ */
#define PART_TYPE_FAT16 0x06u       /* FAT16 */
#define PART_TYPE_FAT16_LBA 0x0Eu   /* FAT16, LBA-адресация */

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
    return type == PART_TYPE_FAT16_SMALL || type == PART_TYPE_FAT16 || type == PART_TYPE_FAT16_LBA;
}

/* Ищет первый раздел FAT16 в MBR физического сектора 0. При успехе возвращает FS_OK
   и заполняет *out_lba *out_sectors (оба — в физических секторах от начала диска). */
static int mbr_find_fat16_partition(uint32_t *out_lba, uint32_t *out_sectors)
{
    uint8_t sector[BYTES_PER_SECTOR];

    uint32_t saved = g_partition_lba;
    g_partition_lba = 0; /* MBR всегда читаем с физического начала диска */
    int rc = disk_read_sectors(0, 1, sector);
    g_partition_lba = saved;
    if (rc != FS_OK)
        return rc;

    uint16_t sig;
    memcpy(&sig, sector + 510, sizeof(sig));
    if (sig != MBR_SIGNATURE)
        return FS_ERR_NOT_FOUND;

    for (uint32_t i = 0; i < MBR_PART_COUNT; ++i)
    {
        mbr_part_entry_t entry;
        memcpy(&entry, sector + MBR_PART_TABLE_OFFSET + i * MBR_PART_ENTRY_SIZE, sizeof(entry));

        if (entry.type == PART_TYPE_EMPTY || entry.num_sectors == 0)
            continue;

        if (is_fat16_partition_type(entry.type))
        {
            *out_lba = entry.lba_first;
            *out_sectors = entry.num_sectors;
            return FS_OK;
        }
    }

    return FS_ERR_NOT_FOUND;
}

/* Пишет минимальный MBR */
static int mbr_write(uint32_t part_start_lba, uint32_t part_sectors)
{
    uint8_t sector[BYTES_PER_SECTOR];
    memset(sector, 0, sizeof(sector));

    mbr_part_entry_t entry;
    memset(&entry, 0, sizeof(entry));
    entry.status = 0x80;
    entry.type = PART_TYPE_FAT16_LBA;
    entry.lba_first = part_start_lba;
    entry.num_sectors = part_sectors;

    memcpy(sector + MBR_PART_TABLE_OFFSET, &entry, sizeof(entry));

    uint16_t sig = MBR_SIGNATURE;
    memcpy(sector + 510, &sig, sizeof(sig));

    uint32_t saved = g_partition_lba;
    g_partition_lba = 0;
    int rc = disk_write_sectors(0, 1, sector);
    g_partition_lba = saved;
    return rc;
}

/* ===================== Форматирование и монтирование ===================== */

/* Общая часть __fs_format()/__fs_format_mbr(): создаёт FAT16-том, начинающийся с текущего g_partition_lba
   и занимающий volume_sectors физических секторов. Сам g_partition_lba должен быть уже выставлен
   вызывающей стороной (0 — для superfloppy, LBA раздела — для MBR-варианта). */
static int format_volume(uint32_t volume_sectors)
{
    uint8_t spc;
    uint16_t fatsz;
    uint32_t total_used;
    int rc = choose_layout(volume_sectors, &spc, &fatsz, &total_used);
    if (rc != FS_OK)
        return rc;

    fat16_bpb_t bpb;
    memset(&bpb, 0, sizeof(bpb));
    bpb.jmp_boot[0] = 0xEB;
    bpb.jmp_boot[1] = 0x3C;
    bpb.jmp_boot[2] = 0x90;
    memcpy(bpb.oem_name, "KERNELC ", 8);
    bpb.bytes_per_sector = BYTES_PER_SECTOR;
    bpb.sectors_per_cluster = spc;
    bpb.reserved_sector_count = RESERVED_SECTORS;
    bpb.num_fats = NUM_FATS;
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
    bpb.media = MEDIA_DESCRIPTOR;
    bpb.fat_size_16 = fatsz;
    bpb.sectors_per_track = 63;
    bpb.num_heads = 255;
    bpb.hidden_sectors = g_partition_lba;
    bpb.drive_number = 0x80;
    bpb.reserved1 = 0;
    bpb.boot_signature = BOOT_SIG_EXT;
    bpb.volume_id = 0x4B43313Au; /* произвольный, но фиксированный идентификатор тома */
    memset(bpb.volume_label, ' ', sizeof(bpb.volume_label));
    memcpy(bpb.volume_label, "KERNEL-C", 8);
    memcpy(bpb.fs_type, "FAT16   ", 8);
    bpb.signature = BOOT_SECTOR_SIGNATURE;

    rc = disk_write_sectors(0, 1, &bpb);
    if (rc != FS_OK)
        return rc;

    apply_layout(&bpb);

    /* --- таблица FAT --- */
    memset(fat_table, 0, sizeof(fat_table));
    fat_table[0] = (uint16_t)(0xFF00u | MEDIA_DESCRIPTOR);
    fat_table[1] = FAT_EOF;
    fat_unknown = 1; /* на диске ещё нет FAT */
    rc = save_fat();
    if (rc != FS_OK)
        return rc;

    /* --- корневой каталог: обнуляем всю область --- */
    uint8_t zero_sector[BYTES_PER_SECTOR];
    memset(zero_sector, 0, sizeof(zero_sector));
    for (uint32_t s = 0; s < g_root_dir_sectors; ++s)
    {
        rc = disk_write_sectors(g_root_dir_lba + s, 1, zero_sector);
        if (rc != FS_OK)
            return rc;
    }

    /* метка тома первой записью корня — необязательно, но помогает опознать диск (lsblk/blkid) */
    fat_dirent_t label;
    memset(&label, 0, sizeof(label));
    memset(label.name, ' ', sizeof(label.name));
    memcpy(label.name, "KERNEL-C", 8);
    label.attr = ATTR_VOLUME_ID;
    label.crt_date = label.wrt_date = FS_DEFAULT_DATE;
    label.crt_time = label.wrt_time = FS_DEFAULT_TIME;
    rc = dirent_write(0, 0, &label);
    if (rc != FS_OK)
        return rc;

    memset(nodes, 0, sizeof(nodes));
    nodes[FS_ROOT_IDX].used = 1;
    nodes[FS_ROOT_IDX].is_dir = 1;
    nodes[FS_ROOT_IDX].parent = -1;
    nodes[FS_ROOT_IDX].start_cluster = 0;

    fat_dirty = 0;
    return FS_OK;
}

static int __fs_format(ide_disk_t *disk)
{
    if (!disk)
        return FS_ERR_INVALID_ARG;

    g_disk = disk;
    sector_cache_reset();
    fs_initialized = 1;
    g_partition_lba = 0; /* superfloppy: том занимает весь диск с LBA 0 */
    g_partition_sectors = 0;

    uint32_t phys_sectors = (disk->total_sectors > 0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t)disk->total_sectors;

    int rc = format_volume(phys_sectors);
    if (rc != FS_OK)
    {
        fs_initialized = 0;
        g_partition_lba = 0;
        return rc;
    }

    return FS_OK;
}

static int __fs_format_mbr(ide_disk_t *disk, uint32_t partition_start_lba)
{
    if (!disk)
        return FS_ERR_INVALID_ARG;

    g_disk = disk;
    sector_cache_reset();
    fs_initialized = 1;

    uint32_t phys_sectors = (disk->total_sectors > 0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t)disk->total_sectors;

    if (partition_start_lba == 0 || partition_start_lba >= phys_sectors)
    {
        fs_initialized = 0;
        return FS_ERR_INVALID_ARG;
    }

    uint32_t partition_sectors = phys_sectors - partition_start_lba;

    /* 1. Пишем MBR с одной записью раздела — всегда на физическое начало диска. */
    g_partition_lba = 0;
    int rc = mbr_write(partition_start_lba, partition_sectors);
    if (rc != FS_OK)
    {
        fs_initialized = 0;
        return rc;
    }

    /* 2. Форматируем сам раздел как FAT16 — все дальнейшие обращения к диску
          прозрачно сдвигаются на partition_start_lba. */
    g_partition_lba = partition_start_lba;
    g_partition_sectors = partition_sectors;

    rc = format_volume(partition_sectors);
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

    g_disk = disk;
    sector_cache_reset();
    fs_initialized = 1;
    g_partition_lba = 0;
    g_partition_sectors = 0;

    fat16_bpb_t bpb;
    int rc = disk_read_sectors(0, 1, &bpb);
    if (rc != FS_OK)
    {
        fs_initialized = 0;
        return rc;
    }

    int bpb_valid = (bpb.signature == BOOT_SECTOR_SIGNATURE &&
                     bpb.bytes_per_sector == BYTES_PER_SECTOR &&
                     bpb.num_fats != 0 &&
                     bpb.sectors_per_cluster != 0 &&
                     memcmp(bpb.fs_type, "FAT16   ", 8) == 0);

    if (!bpb_valid)
    {
        /* Сектор 0 — не BPB. Возможно, это MBR с разделом FAT16: ищем такой раздел
           и, если найден, пробуем прочитать BPB уже с его смещения. */
        uint32_t part_lba, part_sectors;
        if (mbr_find_fat16_partition(&part_lba, &part_sectors) == FS_OK)
        {
            g_partition_lba = part_lba;
            g_partition_sectors = part_sectors;

            rc = disk_read_sectors(0, 1, &bpb); /* теперь читаем сектор 0 ТОМА, т.е. LBA part_lba физически */
            if (rc == FS_OK)
            {
                bpb_valid = (bpb.signature == BOOT_SECTOR_SIGNATURE &&
                             bpb.bytes_per_sector == BYTES_PER_SECTOR &&
                             bpb.num_fats != 0 &&
                             bpb.sectors_per_cluster != 0 &&
                             memcmp(bpb.fs_type, "FAT16   ", 8) == 0);
            }
        }
    }

    if (!bpb_valid)
    {
        fs_initialized = 0;
        g_partition_lba = 0;
        g_partition_sectors = 0;
        return FS_ERR_NOT_FOUND;
    }

    apply_layout(&bpb);

    if (g_fat_size_sectors == 0 || g_fat_size_sectors > FAT_MAX_SECTORS ||
        g_count_of_clusters < FAT16_MIN_CLUSTERS || g_count_of_clusters > FAT16_MAX_CLUSTERS)
    {
        fs_initialized = 0;
        g_partition_lba = 0;
        g_partition_sectors = 0;
        return FS_ERR_NOT_FOUND;
    }

    rc = load_fat();
    if (rc != FS_OK)
    {
        fs_initialized = 0;
        g_partition_lba = 0;
        g_partition_sectors = 0;
        return rc;
    }
    memcpy(fat_on_disk, fat_table, sizeof(fat_on_disk)); /* load_fat() выровнял копии */

    memset(nodes, 0, sizeof(nodes));
    nodes[FS_ROOT_IDX].used = 1;
    nodes[FS_ROOT_IDX].is_dir = 1;
    nodes[FS_ROOT_IDX].parent = -1;
    nodes[FS_ROOT_IDX].start_cluster = 0;

    fat_dirty = 0;
    return FS_OK;
}

/* ===================== Каталоги ===================== */

static int __fs_mkdir(const char *name, int parent)
{
    if (!fs_initialized)
        return FS_ERR_NOT_INITIALIZED;
    if (!name || !name[0] || parent < 0 || parent >= FS_MAX_ENTRIES)
        return FS_ERR_INVALID_ARG;
    if (!nodes[parent].used || !nodes[parent].is_dir)
        return FS_ERR_NOT_DIR;

    uint16_t pdc = nodes[parent].start_cluster;

    if (__fs_find_in_dir(name, "", parent, NULL) >= 0)
        return FS_ERR_EXISTS;

    uint8_t target[11];
    uint8_t nt_res;
    if (make_short_name(name, "", target, &nt_res) != FS_OK)
        return FS_ERR_BAD_NAME;

    uint32_t free_slot;
    int rc = dir_find_free_slot(pdc, &free_slot);
    if (rc != FS_OK)
        return rc;

    uint16_t nc = alloc_cluster();
    if (nc == FAT_NO_CLUSTER)
        return FS_ERR_NO_FAT_SPACE;

    uint8_t zero_sector[BYTES_PER_SECTOR];
    memset(zero_sector, 0, sizeof(zero_sector));
    uint64_t base_lba = cluster_to_lba(nc);
    for (uint32_t s = 0; s < g_sectors_per_cluster; ++s)
    {
        rc = disk_write_sectors(base_lba + s, 1, zero_sector);
        if (rc != FS_OK)
        {
            fat_table[nc] = FAT_FREE;
            return rc;
        }
    }
    fat_table[nc] = FAT_EOF;
    fat_dirty = 1;

    fat_dirent_t dot;
    memset(&dot, 0, sizeof(dot));
    memset(dot.name, ' ', sizeof(dot.name));
    dot.name[0] = '.';
    dot.attr = ATTR_DIRECTORY;
    dot.fst_clus_lo = nc;
    dot.crt_date = dot.wrt_date = FS_DEFAULT_DATE;
    dot.crt_time = dot.wrt_time = FS_DEFAULT_TIME;
    rc = dirent_write(nc, 0, &dot);
    if (rc != FS_OK)
        return rc;

    fat_dirent_t dotdot;
    memset(&dotdot, 0, sizeof(dotdot));
    memset(dotdot.name, ' ', sizeof(dotdot.name));
    dotdot.name[0] = '.';
    dotdot.name[1] = '.';
    dotdot.attr = ATTR_DIRECTORY;
    dotdot.fst_clus_lo = pdc; /* для родителя-корня так и остаётся 0 — требование спецификации */
    dotdot.crt_date = dotdot.wrt_date = FS_DEFAULT_DATE;
    dotdot.crt_time = dotdot.wrt_time = FS_DEFAULT_TIME;
    rc = dirent_write(nc, 1, &dotdot);
    if (rc != FS_OK)
        return rc;

    fat_dirent_t entry;
    memset(&entry, 0, sizeof(entry));
    memcpy(entry.name, target, 11);
    entry.attr = ATTR_DIRECTORY;
    entry.nt_res = nt_res;
    entry.fst_clus_lo = nc;
    entry.crt_date = entry.wrt_date = FS_DEFAULT_DATE;
    entry.crt_time = entry.wrt_time = FS_DEFAULT_TIME;
    rc = dirent_write(pdc, free_slot, &entry);
    if (rc != FS_OK)
        return rc;

    int idx = find_or_alloc_node((int16_t)parent, pdc, (uint16_t)free_slot, 1, nc, 0);
    if (idx < 0)
        return idx;

    __fs_sync();
    return idx;
}

static int __fs_rmdir(int dir_idx)
{
    if (!fs_initialized)
        return FS_ERR_NOT_INITIALIZED;
    if (dir_idx <= 0 || dir_idx >= FS_MAX_ENTRIES)
        return FS_ERR_INVALID_ARG;
    if (!nodes[dir_idx].used || !nodes[dir_idx].is_dir)
        return FS_ERR_NOT_DIR;

    uint16_t sc = nodes[dir_idx].start_cluster;
    if (!dir_is_empty(sc))
        return FS_ERR_EXISTS;

    fat_dirent_t de;
    int rc = dirent_read(nodes[dir_idx].parent_dir_cluster, nodes[dir_idx].dir_slot, &de);
    if (rc != FS_OK)
        return rc;

    de.name[0] = DIRENT_DELETED;
    rc = dirent_write(nodes[dir_idx].parent_dir_cluster, nodes[dir_idx].dir_slot, &de);
    if (rc != FS_OK)
        return rc;

    free_cluster_chain(sc);
    nodes[dir_idx].used = 0;

    __fs_sync();
    return FS_OK;
}

/* ===================== Файлы ===================== */

static int __fs_create_file(const char *name, const char *ext, int parent, uint16_t *out_cluster)
{
    if (!fs_initialized)
        return FS_ERR_NOT_INITIALIZED;
    if (!name || !name[0] || parent < 0 || parent >= FS_MAX_ENTRIES)
        return FS_ERR_INVALID_ARG;
    if (!nodes[parent].used || !nodes[parent].is_dir)
        return FS_ERR_NOT_DIR;

    const char *ext_cmp = ext ? ext : "";
    uint16_t pdc = nodes[parent].start_cluster;

    if (__fs_find_in_dir(name, ext_cmp, parent, NULL) >= 0)
        return FS_ERR_EXISTS;

    uint8_t target[11];
    uint8_t nt_res;
    if (make_short_name(name, ext_cmp, target, &nt_res) != FS_OK)
        return FS_ERR_BAD_NAME;

    uint32_t free_slot;
    int rc = dir_find_free_slot(pdc, &free_slot);
    if (rc != FS_OK)
        return rc;

    /* Пустой файл без цепочки (fst_clus_lo = 0) */
    fat_dirent_t entry;
    memset(&entry, 0, sizeof(entry));
    memcpy(entry.name, target, 11);
    entry.attr = ATTR_ARCHIVE;
    entry.nt_res = nt_res;
    entry.fst_clus_lo = 0;
    entry.file_size = 0;
    entry.crt_date = entry.wrt_date = FS_DEFAULT_DATE;
    entry.crt_time = entry.wrt_time = FS_DEFAULT_TIME;
    rc = dirent_write(pdc, free_slot, &entry);
    if (rc != FS_OK)
        return rc;

    int idx = find_or_alloc_node((int16_t)parent, pdc, (uint16_t)free_slot, 0, 0, 0);
    if (idx < 0)
        return idx;

    if (out_cluster)
        *out_cluster = 0;

    __fs_sync();
    return idx;
}

static int __fs_remove_entry(int idx)
{
    if (!fs_initialized)
        return FS_ERR_NOT_INITIALIZED;
    if (idx <= 0 || idx >= FS_MAX_ENTRIES)
        return FS_ERR_INVALID_ARG;
    if (!nodes[idx].used)
        return FS_ERR_NOT_DIR;
    if (node_busy(idx))
        return FS_ERR_BUSY;

    if (nodes[idx].is_dir && !dir_is_empty(nodes[idx].start_cluster))
        return FS_ERR_EXISTS;

    fat_dirent_t de;
    int rc = dirent_read(nodes[idx].parent_dir_cluster, nodes[idx].dir_slot, &de);
    if (rc != FS_OK)
        return rc;

    de.name[0] = DIRENT_DELETED;
    rc = dirent_write(nodes[idx].parent_dir_cluster, nodes[idx].dir_slot, &de);
    if (rc != FS_OK)
        return rc;

    free_cluster_chain(nodes[idx].start_cluster);
    nodes[idx].used = 0;

    __fs_sync();
    return FS_OK;
}

static int __fs_find_in_dir(const char *name, const char *ext, int parent, fs_entry_t *out)
{
    if (!fs_initialized)
        return FS_ERR_NOT_INITIALIZED;
    if (!name || parent < 0 || parent >= FS_MAX_ENTRIES)
        return FS_ERR_INVALID_ARG;
    if (!nodes[parent].used || !nodes[parent].is_dir)
        return FS_ERR_NOT_DIR;

    uint16_t pdc = nodes[parent].start_cluster;

    /* "." и ".." — обычные записи каталога (fs_mkdir кладёт их первыми двумя слотами), поэтому разрешаются здесь же, как любое другое имя. */
    int is_dot1 = name[0] == '.' && name[1] == '\0' && (!ext || !ext[0]);
    int is_dot2 = name[0] == '.' && name[1] == '.' && name[2] == '\0' && (!ext || !ext[0]);

    if (is_dot1 || is_dot2)
    {
        int idx;

        if (is_dot1)
        {
            /* "." — тот же каталог, в котором искали (FstClus записи "." всегда равен pdc) */
            idx = parent;
        }
        else if (pdc == 0)
        {
            /* у корневого каталога нет записи ".." — это фиксированная область, а не подкаталог; выше корня некуда */
            idx = FS_ROOT_IDX;
        }
        else
        {
            fat_dirent_t dotdot;
            if (dirent_read(pdc, 1, &dotdot) != FS_OK || !is_dot2_entry(&dotdot))
                return FS_ERR_NOT_FOUND; /* каталог повреждён */

            uint16_t target_cluster = dotdot.fst_clus_lo;
            int16_t cached_parent = nodes[parent].parent;

            if (target_cluster == 0)
            {
                idx = FS_ROOT_IDX;
            }
            else if (cached_parent >= 0 && nodes[cached_parent].used &&
                     nodes[cached_parent].start_cluster == target_cluster)
            {
                /* быстрый путь: кэш подтверждён содержимым записи ".." на диске */
                idx = cached_parent;
            }
            else
            {
                /* кэш разошёлся с диском — ищем среди известных узлов тот, что указывает на нужный кластер */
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

    uint8_t target[11];
    uint8_t nt_res;
    if (make_short_name(name, ext ? ext : "", target, &nt_res) != FS_OK)
        return FS_ERR_NOT_FOUND; /* в 8.3 не помещается: такой записи быть не может */

    uint32_t slot = 0;
    fat_dirent_t de;
    while (dir_scan_step(pdc, &slot, &de) == 1)
    {
        uint32_t this_slot = slot - 1;

        if (pdc != 0 && (is_dot1_entry(&de) || is_dot2_entry(&de)))
            continue;
        if (memcmp(de.name, target, 11) != 0)
            continue;

        int is_dir_entry = (de.attr & ATTR_DIRECTORY) != 0;
        uint16_t sc = de.fst_clus_lo;
        uint32_t sz = de.file_size;

        int idx = find_or_alloc_node((int16_t)parent, pdc, (uint16_t)this_slot, is_dir_entry, sc, sz);
        if (idx < 0)
            return idx;

        if (out)
        {
            memset(out, 0, sizeof(*out));
            parse_short_name(de.name, de.nt_res, out->name, FS_NAME_MAX, out->ext, FS_EXT_MAX);
            out->parent = (int16_t)parent;
            out->first_cluster = sc;
            out->size = sz;
            out->used = 1;
            out->is_dir = (uint8_t)is_dir_entry;
        }
        return idx;
    }

    return FS_ERR_NOT_FOUND;
}

static int __fs_get_all_in_dir(fs_entry_t *out_files, int max_files, int parent)
{
    if (!fs_initialized)
        return FS_ERR_NOT_INITIALIZED;
    if (parent < 0 || parent >= FS_MAX_ENTRIES)
        return FS_ERR_INVALID_ARG;
    if (!nodes[parent].used || !nodes[parent].is_dir)
        return FS_ERR_NOT_DIR;

    uint16_t pdc = nodes[parent].start_cluster;
    int count = 0;
    uint32_t slot = 0;
    fat_dirent_t de;

    while (count < max_files && dir_scan_step(pdc, &slot, &de) == 1)
    {
        uint32_t this_slot = slot - 1;

        if (pdc != 0 && (is_dot1_entry(&de) || is_dot2_entry(&de)))
            continue;

        int is_dir_entry = (de.attr & ATTR_DIRECTORY) != 0;
        uint16_t sc = de.fst_clus_lo;
        uint32_t sz = de.file_size;

        find_or_alloc_node((int16_t)parent, pdc, (uint16_t)this_slot, is_dir_entry, sc, sz);

        fs_entry_t *o = &out_files[count];
        memset(o, 0, sizeof(*o));

        char nbuf[FS_NAME_MAX];
        char ebuf[FS_EXT_MAX];
        parse_short_name(de.name, de.nt_res, nbuf, sizeof(nbuf), ebuf, sizeof(ebuf));

        size_t nlen = strlen(nbuf);
        if (is_dir_entry && nlen < FS_NAME_MAX - 2)
        {
            memcpy(o->name, nbuf, nlen);
            o->name[nlen] = '/';
            o->name[nlen + 1] = '\0';
        }
        else
        {
            strncpy(o->name, nbuf, FS_NAME_MAX - 1);
            o->name[FS_NAME_MAX - 1] = '\0';
        }
        strncpy(o->ext, ebuf, FS_EXT_MAX - 1);
        o->ext[FS_EXT_MAX - 1] = '\0';

        o->parent = (int16_t)parent;
        o->first_cluster = sc;
        o->size = sz;
        o->used = 1;
        o->is_dir = (uint8_t)is_dir_entry;

        count++;
    }

    return count;
}

/* ===================== Низкоуровневые чтение/запись данных файла ===================== */

static int __fs_read(uint16_t first_cluster, void *buf, size_t size)
{
    if (!fs_initialized)
        return FS_ERR_NOT_INITIALIZED;
    if (first_cluster < 2 || first_cluster >= g_fat_entry_count)
        return FS_ERR_INVALID_ARG;

    uint8_t *out = (uint8_t *)buf;
    uint16_t cur = first_cluster;
    size_t done = 0;
    uint8_t sector_buf[BYTES_PER_SECTOR];

    while (cur >= 2 && cur < g_fat_entry_count && done < size)
    {
        /* подряд идущие кластеры — одной командой */
        size_t want_clusters = (size - done + g_bytes_per_cluster - 1u) / g_bytes_per_cluster;
        uint16_t last = cur;
        size_t run_clusters = 1;
        while (run_clusters < want_clusters &&
               (uint32_t)last + 1u < g_fat_entry_count &&
               fat_table[last] == (uint16_t)(last + 1u))
        {
            last++;
            run_clusters++;
        }

        size_t chunk = size - done;
        if (chunk > run_clusters * g_bytes_per_cluster)
            chunk = run_clusters * g_bytes_per_cluster;

        uint64_t base_lba = cluster_to_lba(cur);
        uint32_t full = (uint32_t)(chunk / BYTES_PER_SECTOR);
        size_t tail = chunk % BYTES_PER_SECTOR;

        if (full)
        {
            int rc = disk_read_sectors(base_lba, full, out + done);
            if (rc != FS_OK)
                return rc;
            done += (size_t)full * BYTES_PER_SECTOR;
        }
        if (tail)
        {
            int rc = disk_read_sectors(base_lba + full, 1, sector_buf);
            if (rc != FS_OK)
                return rc;
            memcpy(out + done, sector_buf, tail);
            done += tail;
        }

        uint16_t nxt = fat_table[last];
        if (nxt == FAT_FREE || nxt >= FAT_EOC_MIN)
            break;
        cur = nxt;
    }

    return (int)done;
}

static int __fs_write(uint16_t first_cluster, const void *buf, size_t size)
{
    if (!fs_initialized)
        return FS_ERR_NOT_INITIALIZED;
    if (first_cluster < 2 || first_cluster >= g_fat_entry_count)
        return FS_ERR_INVALID_ARG;

    const uint8_t *data = (const uint8_t *)buf;
    uint16_t cur = first_cluster;
    size_t written = 0;
    uint8_t sector_buf[BYTES_PER_SECTOR];

    while (written < size)
    {
        uint64_t base_lba = cluster_to_lba(cur);

        /* целые сектора одной командой, хвост — отдельно */
        uint32_t full = (uint32_t)((size - written) / BYTES_PER_SECTOR);
        if (full > g_sectors_per_cluster)
            full = g_sectors_per_cluster;

        if (full)
        {
            int rc = disk_write_sectors(base_lba, full, data + written);
            if (rc != FS_OK)
                return rc;
            written += (size_t)full * BYTES_PER_SECTOR;
        }

        if (full < g_sectors_per_cluster && written < size)
        {
            size_t to_write = size - written;
            memcpy(sector_buf, data + written, to_write);
            memset(sector_buf + to_write, 0, BYTES_PER_SECTOR - to_write);

            int rc = disk_write_sectors(base_lba + full, 1, sector_buf);
            if (rc != FS_OK)
                return rc;
            written += to_write;
        }

        if (written < size)
        {
            uint16_t nxt = fat_table[cur];
            if (nxt == FAT_FREE || nxt >= FAT_EOC_MIN)
            {
                uint16_t nc = alloc_cluster();
                if (nc == FAT_NO_CLUSTER)
                {
                    fat_table[cur] = FAT_EOF;
                    fat_dirty = 1;
                    return (int)written;
                }
                fat_table[cur] = nc;
                fat_dirty = 1;
                cur = nc;
            }
            else
            {
                cur = nxt;
            }
        }
    }

    return (int)written;
}

/* ===================== Высокоуровневые операции с файлами ===================== */

static int __fs_write_file_in_dir(const char *name, const char *ext, int parent, const void *data, size_t size)
{
    if (!fs_initialized)
        return FS_ERR_NOT_INITIALIZED;
    if (!name)
        return FS_ERR_INVALID_ARG;
    if (parent < 0 || parent >= FS_MAX_ENTRIES)
        return FS_ERR_INVALID_ARG;
    if (!nodes[parent].used || !nodes[parent].is_dir)
        return FS_ERR_NOT_DIR;

    int idx = __fs_find_in_dir(name, ext, parent, NULL);
    uint16_t cluster = 0; /* 0 — пустой файл */

    if (idx < 0)
    {
        if (size > 0)
        {
            cluster = alloc_cluster();
            if (cluster == FAT_NO_CLUSTER)
                return FS_ERR_NO_FAT_SPACE;
        }

        int cidx = __fs_create_file(name, ext, parent, NULL);
        if (cidx < 0)
        {
            free_cluster_chain(cluster);
            return cidx;
        }
        idx = cidx;
        /* новый файл ещё никем не занят: разовая проверка без claim */
        if (node_busy(idx))
            return FS_ERR_BUSY;
        nodes[idx].start_cluster = cluster;
    }
    else
    {
        int busy = node_claim(idx, 0);
        if (busy != FS_OK)
            return busy; /* до любых изменений на диске */

        uint16_t old = nodes[idx].start_cluster;

        uint32_t room = 0; /* свободные кластеры + кластеры старой цепочки */
        for (uint32_t i = 2; i < g_fat_entry_count; ++i)
            room += fat_table[i] == FAT_FREE;
        for (uint16_t c = old; c >= 2 && c < g_fat_entry_count && room < g_fat_entry_count; c = fat_table[c])
            room++;
        if (size > (size_t)room * g_bytes_per_cluster)
            return FS_ERR_NO_FAT_SPACE; /* не поместится: старые данные не тронуты */

        if (size > 0)
        {
            cluster = alloc_cluster();
            if (cluster == FAT_NO_CLUSTER)
                return FS_ERR_NO_FAT_SPACE; /* места нет, старые данные не тронуты */
        }

        if (old)
            free_cluster_chain(old);

        nodes[idx].start_cluster = cluster;
    }

    int written = 0;
    if (size > 0)
    {
        written = __fs_write(cluster, data, size);
        if (written < 0)
            return written;
    }

    nodes[idx].size = (uint32_t)written;

    fat_dirent_t de;
    int rc = dirent_read(nodes[idx].parent_dir_cluster, nodes[idx].dir_slot, &de);
    if (rc != FS_OK)
        return rc;

    de.fst_clus_lo = cluster;
    de.file_size = (uint32_t)written;
    de.wrt_date = FS_DEFAULT_DATE;
    de.wrt_time = FS_DEFAULT_TIME;

    rc = dirent_write(nodes[idx].parent_dir_cluster, nodes[idx].dir_slot, &de);
    if (rc != FS_OK)
        return rc;

    int sync_rc = __fs_sync();
    if (sync_rc != FS_OK)
        return sync_rc;

    if ((size_t)written != size)
        return FS_ERR_PARTIAL_WRITE;

    return FS_OK;
}

static int __fs_read_file_in_dir(const char *name, const char *ext, int parent, void *buf, size_t bufsize, size_t *out_size)
{
    if (!fs_initialized)
        return FS_ERR_NOT_INITIALIZED;
    if (!name || !buf)
        return FS_ERR_INVALID_ARG;

    fs_entry_t f;
    int idx = __fs_find_in_dir(name, ext, parent, &f);
    if (idx < 0)
        return FS_ERR_NOT_FOUND;

    if (bufsize < f.size)
        return FS_ERR_NO_SPACE;

    if (f.size == 0)
    {
        if (out_size)
            *out_size = 0;
        return FS_OK;
    }

    int r = __fs_read(f.first_cluster, buf, f.size);
    if (r < 0)
        return r;

    if (out_size)
        *out_size = (size_t)r;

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

    /* Компоненты пути собираются от элемента к корню; имя каждого предка перечитывается из его записи каталога (кэш имён не хранит). */
    static char comp[FS_MAX_PATH_DEPTH][SFN_NAME_CAP + 1 + SFN_EXT_CAP];
    int depth = 0;
    int cur = idx;

    while (cur != FS_ROOT_IDX && cur >= 0 && cur < FS_MAX_ENTRIES && nodes[cur].used && depth < FS_MAX_PATH_DEPTH)
    {
        fat_dirent_t de;
        if (dirent_read(nodes[cur].parent_dir_cluster, nodes[cur].dir_slot, &de) != FS_OK)
            return 0;

        char nbuf[SFN_NAME_CAP];
        char ebuf[SFN_EXT_CAP];
        parse_short_name(de.name, de.nt_res, nbuf, sizeof(nbuf), ebuf, sizeof(ebuf));

        char *dst = comp[depth];
        size_t pos = 0;
        for (; nbuf[pos] && pos < sizeof(nbuf) - 1; ++pos)
            dst[pos] = nbuf[pos];
        if (!(de.attr & ATTR_DIRECTORY) && ebuf[0])
        {
            dst[pos++] = '.';
            for (size_t j = 0; ebuf[j] && j < sizeof(ebuf) - 1; ++j)
                dst[pos++] = ebuf[j];
        }
        dst[pos] = '\0';

        depth++;
        cur = nodes[cur].parent;
    }

    if (cur != FS_ROOT_IDX)
        return 0; /* повреждённая цепочка родителей либо путь слишком глубок */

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
/* Изменения сразу пишутся в каталог и FAT, поэтому close() и гибель задачи диск не трогают.
 * После удаления nodes[idx].used = 0, и старые дескрипторы получают ошибку. */

static int is_file(int idx)
{
    return fs_initialized && idx > 0 && nodes[idx].used && !nodes[idx].is_dir;
}

/* Привести цепочку к размеру bytes (для 0 цепочки нет); сокращение не падает */
static int chain_resize(int idx, uint32_t bytes)
{
    if (bytes == 0)
    {
        free_cluster_chain(nodes[idx].start_cluster);
        nodes[idx].start_cluster = 0;
        return FS_OK;
    }

    uint32_t need = (bytes - 1) / g_bytes_per_cluster + 1;
    uint16_t cur = nodes[idx].start_cluster;

    if (!cur) /* кластера ещё нет */
    {
        cur = alloc_cluster();
        if (!cur)
            return FS_ERR_NO_FAT_SPACE;
        nodes[idx].start_cluster = cur;
    }

    for (uint32_t i = 1; i < need; ++i)
    {
        uint16_t next = walk_chain(cur, 1);
        if (!next)
        {
            next = alloc_cluster();
            if (!next)
                return FS_ERR_NO_FAT_SPACE;
            fat_table[cur] = next;
            fat_dirty = 1;
        }
        cur = next;
    }

    uint16_t tail = walk_chain(cur, 1);
    if (tail)
    {
        free_cluster_chain(tail);
        fat_table[cur] = FAT_EOF;
        fat_dirty = 1;
    }
    return FS_OK;
}

/* Размер и первый кластер — в каталог, затем FAT */
static int node_commit(int idx)
{
    fat_dirent_t de;
    int rc = dirent_read(nodes[idx].parent_dir_cluster, nodes[idx].dir_slot, &de);
    if (rc != FS_OK)
        return rc;

    de.fst_clus_lo = nodes[idx].start_cluster;
    de.file_size = nodes[idx].size;
    de.wrt_date = FS_DEFAULT_DATE;
    de.wrt_time = FS_DEFAULT_TIME;

    rc = dirent_write(nodes[idx].parent_dir_cluster, nodes[idx].dir_slot, &de);
    return rc != FS_OK ? rc : __fs_sync();
}

/* Читать или писать n байт с позиции off; при записи buf == NULL — нули */
static int file_io(uint16_t first, uint32_t off, uint8_t *buf, size_t n, int write)
{
    uint16_t cl = walk_chain(first, off / g_bytes_per_cluster);
    uint8_t sector[BYTES_PER_SECTOR];

    while (n)
    {
        if (!cl)
            return FS_ERR_DISK_IO; /* цепочка короче файла */

        uint32_t in_cluster = off % g_bytes_per_cluster;
        uint32_t in_sector = off % BYTES_PER_SECTOR;
        uint64_t lba = cluster_to_lba(cl) + in_cluster / BYTES_PER_SECTOR;
        size_t chunk = BYTES_PER_SECTOR - in_sector;
        if (chunk > n)
            chunk = n;

        if (!write || chunk != BYTES_PER_SECTOR) /* неполный сектор: сохранить остальное */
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
        n -= chunk;
        off += (uint32_t)chunk;
        if (off % g_bytes_per_cluster == 0)
            cl = walk_chain(cl, 1);
    }
    return FS_OK;
}

static long __fs_size(int idx)
{
    return is_file(idx) ? (long)nodes[idx].size : FS_ERR_NOT_FOUND;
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

    int rc = file_io(nodes[idx].start_cluster, off, buf, n, 0);
    return rc != FS_OK ? rc : (long)n;
}

static long __fs_write_at(int idx, uint32_t off, const void *buf, size_t n, uint64_t token)
{
    if (!is_file(idx))
        return FS_ERR_NOT_FOUND;
    if (!buf)
        return FS_ERR_INVALID_ARG;
    if (!n)
        return 0;
    if (!node_write_allowed(idx, token))
        return FS_ERR_BUSY;

    uint64_t limit = (uint64_t)g_count_of_clusters * g_bytes_per_cluster;
    if (off > limit || n > limit - off || off + (uint64_t)n > UINT32_MAX)
        return FS_ERR_NO_FAT_SPACE;

    uint32_t size = nodes[idx].size;
    uint32_t end = off + (uint32_t)n;
    int rc = chain_resize(idx, end > size ? end : size);

    if (rc == FS_OK && off > size) /* дыра после lseek() за концом — нули */
        rc = file_io(nodes[idx].start_cluster, size, NULL, off - size, 1);
    if (rc == FS_OK)
        rc = file_io(nodes[idx].start_cluster, off, (uint8_t *)buf, n, 1);

    if (rc != FS_OK)
        chain_resize(idx, size); /* откат цепочки */
    else if (end > size)
        nodes[idx].size = end;

    int commit_rc = node_commit(idx);
    if (rc == FS_OK)
        rc = commit_rc;
    return rc != FS_OK ? rc : (long)n;
}

static int __fs_truncate(int idx, uint64_t token)
{
    if (!is_file(idx))
        return FS_ERR_NOT_FOUND;
    if (!node_write_allowed(idx, token))
        return FS_ERR_BUSY;

    nodes[idx].size = 0;
    int rc = chain_resize(idx, 0);
    return rc != FS_OK ? rc : node_commit(idx);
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

/* Следующая запись каталога с позиции *slot: 1 — есть, 0 — конец.
 * Слоты не сдвигаются при удалении, обход не сбивается. */
static int __fs_readdir(int dir, uint32_t *slot, fs_entry_t *out)
{
    if (!fs_initialized)
        return FS_ERR_NOT_INITIALIZED;
    if (dir < 0 || !nodes[dir].used || !nodes[dir].is_dir)
        return FS_ERR_NOT_DIR;

    uint16_t pdc = nodes[dir].start_cluster;
    fat_dirent_t de;
    int rc;

    while ((rc = dir_scan_step(pdc, slot, &de)) == 1)
    {
        if (pdc != 0 && (is_dot1_entry(&de) || is_dot2_entry(&de)))
            continue;

        memset(out, 0, sizeof(*out));
        parse_short_name(de.name, de.nt_res, out->name, FS_NAME_MAX, out->ext, FS_EXT_MAX);
        out->is_dir = (de.attr & ATTR_DIRECTORY) != 0;
        out->size = de.file_size;
        return 1;
    }
    return rc < 0 ? FS_ERR_DISK_IO : 0;
}

void fs_release_claim(uint64_t token)
{
    if (!token)
        return;
    /* CAS: слот могли переиспользовать; токен уникален для живого описания. */
    for (int i = ENTRY_START_IDX; i < FS_MAX_ENTRIES; ++i)
    {
        uint64_t owner = token;
        atomic_compare_exchange_strong_explicit(&nodes[i].writer_token, &owner, FS_NO_WRITER,
                                                memory_order_acq_rel, memory_order_relaxed);
    }
}

/* Публичные обёртки: проверка контекста, id <-> idx */
static long sync_job(void *unused)
{
    (void)unused;
    return __fs_sync();
}

int fs_sync(void)
{
    /* из panic() спать нельзя */
    if (is_panic)
        return (int)fsd_call_panic(sync_job, NULL, FS_ERR_BUSY);
    if (fsd_quiesced())
        return FS_OK; /* сброшено в fs_shutdown() */
    return (int)fs_call(sync_job, NULL);
}

int fs_shutdown(void)
{
    return (int)fsd_quiesce(sync_job, NULL);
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

int fs_readdir(int dir_id, uint32_t *slot, fs_entry_t *out)
{
    FS_ENTER();
    return __fs_readdir(to_idx(dir_id), slot, out);
}
