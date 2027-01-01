// fs.h
#ifndef FS_H
#define FS_H

#include <stdint.h>
#include <stddef.h>
#include "drivers/block/ide/ide.h"

/* 255 символов UTF-16 -> до 765 байт UTF-8 + NUL. */
#define FS_NAME_MAX 766
#define FS_EXT_MAX 766

/* Атрибуты DIR_Attr; FS_ATTR_SETTABLE_MASK — изменяемые биты. */
#ifndef FS_ATTR_READ_ONLY
#define FS_ATTR_READ_ONLY 0x01u
#define FS_ATTR_HIDDEN 0x02u
#define FS_ATTR_SYSTEM 0x04u
#define FS_ATTR_VOLUME_ID 0x08u
#define FS_ATTR_DIRECTORY 0x10u
#define FS_ATTR_ARCHIVE 0x20u
#define FS_ATTR_SETTABLE_MASK (FS_ATTR_READ_ONLY | FS_ATTR_HIDDEN | FS_ATTR_SYSTEM | FS_ATTR_ARCHIVE)
#endif
#define FS_MAX_ENTRIES 2048 // файлы + каталоги

/* Индекс корневого каталога в таблице записей */
#define FS_ROOT_IDX 0
#define ENTRY_START_IDX 1

/* Общие константы FAT */
#define FAT_FREE 0x0000
#define FAT_EOF 0xFFFF
#define FAT_NO_CLUSTER 0

/* Коды ошибок для функций FS (отрицательные значения) */
#define FS_OK 0
#define FS_ERR_INVALID_ARG -1     // неверные параметры
#define FS_ERR_NOT_DIR -2         // родитель не существует или не каталог
#define FS_ERR_EXISTS -3          // запись с таким именем уже существует
#define FS_ERR_NO_SPACE -4        // нет места в таблице записей
#define FS_ERR_NO_FAT_SPACE -5    // нет места в FAT (нет свободных кластеров)
#define FS_ERR_PARTIAL_WRITE -6   // частично записано
#define FS_ERR_NOT_FOUND -7       // запись не найдена
#define FS_ERR_DISK_IO -8         // ошибка чтения/записи диска
#define FS_ERR_NOT_INITIALIZED -9 // файловая система не инициализирована
#define FS_ERR_DISK_TOO_SMALL -10 // диск не позволяет построить корректный том FAT16 (мало/слишком много кластеров)
#define FS_ERR_BUSY -11           // файл редактирует другая задача
#define FS_ERR_BAD_NAME -12       // недопустимое имя файла/каталога
#define FS_ERR_ACCESS -13         // запись/удаление запрещены (read-only)

#define FS_NO_WRITER 0ULL // файл никто не редактирует (claim-токен описания)

#define FS_HAS_CHILDREN 1
#define FS_NO_CHILDREN 0

typedef struct
{
    char name[FS_NAME_MAX]; // имя файла или папки (без точки)
    char ext[FS_EXT_MAX];   // расширение для файлов, пусто для директорий
    int16_t parent;         // номер слота родителя (не id: id даёт fs_get_parent_idx), -1 для корня
    uint16_t first_cluster; // для файлов: первый кластер, для папок — 0
    uint32_t size;          // размер файла в байтах (0 для директорий)
    uint8_t used;           // 1 — запись занята
    uint8_t is_dir;         // 1 — это директория
} fs_entry_t;

/* Начальный LBA раздела по умолчанию для fs_format_mbr() — 2048 секторов. */
#define FS_DEFAULT_PARTITION_LBA 2048u

/* Инициализация файловой системы на IDE диске.
   Автоматически распознаёт оба варианта разметки:
     - superfloppy: FAT16 занимает весь диск с LBA 0 (без таблицы разделов);
     - MBR: сектор 0 — таблица разделов, используется первый найденный раздел FAT16 (тип 0x04/0x06/0x0E). */
int fs_init(ide_disk_t *disk);

/* Форматирование диска без таблицы разделов (superfloppy) — FAT16 создаётся с LBA 0 на весь диск. */
int fs_format(ide_disk_t *disk);

/* Форматирование диска с таблицей разделов MBR: пишет MBR с одним разделом FAT16,
   начинающимся с partition_start_lba (в секторах от начала диска), и форматирует
   этот раздел как FAT16. */
int fs_format_mbr(ide_disk_t *disk, uint32_t partition_start_lba);

/* Синхронизация (запись кэшированных данных на диск). Остальные fs_* звать только из fs_call() */
int fs_sync(void);

/* Финальный sync: помечает том чистым, дальше запросов нет. */
int fs_shutdown(void);

/* 1 — том был грязным при монтировании (нужен fsck). */
int fs_volume_was_dirty(void);

/* Создать директорию с именем name в каталоге parent (индекс). Возвращает индекс новой записи или -1 при ошибке */
int fs_mkdir(const char *name, int parent);

/* Удалить директорию по индексу (директория должна быть пуста). Возвращает 0 — ок*/
int fs_rmdir(int dir_idx);

/* Создать файл в каталоге parent; при успехе возвращает индекс записи >=0 и (опционально) стартовый кластер в out_cluster.
 * Новый файл пуст: *out_cluster = 0, кластер выделит первая запись. */
int fs_create_file(const char *name, const char *ext, int parent, uint16_t *out_cluster);

/* Удалить запись (файл или пустую директорию) по индексу. Для файлов освободит кластера. */
int fs_remove_entry(int idx);

/* Найти запись (файл или директорию) по имени/ext в каталоге parent. Возвращает индекс или -1. Если out != NULL, копирует найденную запись туда. */
int fs_find_in_dir(const char *name, const char *ext, int parent, fs_entry_t *out);

/* Получить список всех записей в каталоге parent. Возвращает количество записей, помещённых в out_files (макс = max_files) */
int fs_get_all_in_dir(fs_entry_t *out_files, int max_files, int parent);

/* Прочитать/записать низкоуровневые данные (цепочка кластеров) */
int fs_read(uint16_t first_cluster, void *buf, size_t size);
int fs_write(uint16_t first_cluster, const void *buf, size_t size);

/* Высокоуровневые операции с файлами (по имени + каталогу) */
int fs_write_file_in_dir(const char *name, const char *ext, int parent, const void *data, size_t size);
int fs_read_file_in_dir(const char *name, const char *ext, int parent, void *buf, size_t bufsize, size_t *out_size);

int fs_get_parent_idx(int idx);
int fs_build_path(int idx, char *buf, size_t size);

/* ===== Работа с файлом по id ===== */

/* Занять файл на запись по токену описания и освободить его. */
int fs_claim(int id, uint64_t token);
void fs_unclaim(int id, uint64_t token);

/* get возвращает DIR_Attr; set применяет (attr & mask) к FS_ATTR_SETTABLE_MASK. */
int fs_get_attr(int id);
int fs_set_attr(int id, uint8_t attr, uint8_t mask);

long fs_size(int id);
long fs_read_at(int id, uint32_t off, void *buf, size_t n);
long fs_write_at(int id, uint32_t off, const void *buf, size_t n, uint64_t token);
int fs_truncate(int id, uint64_t token);

/* Обход каталога: *slot = 0 в начале; 1 — запись получена, 0 — конец */
int fs_readdir(int dir_id, uint32_t *slot, fs_entry_t *out);

/* Освободить claim по токену описания; атомарный CAS, безопасно под g_sched_lock. */
void fs_release_claim(uint64_t token);

#endif // FS_H