/* VFS: диск (fatfs) и устройства (devfs) за одним API */
#ifndef VFS_H
#define VFS_H

#include <stddef.h>
#include <stdint.h>
#include "kernel/syscall/syscall.h"

#define VFS_MAX_FDS 16

struct vfs_ops;
struct task;

/* Описание открытого файла: разделяется через fds[] (fork), refs; закрывается при последней ссылке. */
typedef struct vfs_file
{
    const struct vfs_ops *ops; /* NULL — слот свободен */
    int flags;
    int node; /* fatfs: id записи FAT */
    uint8_t is_dir;
    uint8_t bkl;     /* 1 — операции backend'а идут под BKL */
    uint32_t offset; /* позиция в файле или курсор readdir */
    uint32_t color;  /* console */
    uint32_t xy;     /* console: позиция следующего write(), если has_xy */
    uint8_t has_xy;
    uint32_t pcm_format; /* /dev/sound: формат PCM для write(), 0 — режим тонов */
    uint32_t pcm_epoch;  /* /dev/sound: метка потока из sound_pcm_open() */
    int refs; /* число ссылок из fds[] (атомарно) */
} vfs_file_t;

/* Операции backend'а, отсутствующая — NULL; path — путь внутри точки монтирования ("" — её корень).
 * close() вызывается при последней ссылке (в т.ч. под g_sched_lock), не спит; указатели — адреса ядра. */
typedef struct vfs_ops
{
    int (*open)(vfs_file_t *f, const char *path, int flags);
    void (*close)(vfs_file_t *f);
    long (*read)(vfs_file_t *f, void *buf, size_t size);
    long (*write)(vfs_file_t *f, const void *buf, size_t size);
    long (*lseek)(vfs_file_t *f, long offset, int whence);
    long (*ioctl)(vfs_file_t *f, uint32_t cmd, uintptr_t arg);
    int (*readdir)(vfs_file_t *f, vfs_dirent_t *out);
    int (*stat)(const char *path, vfs_stat_t *out);
    int (*mkdir)(const char *path);
    int (*unlink)(const char *path);
    int (*getattr)(const char *path, uint8_t *attr);
    int (*setattr)(const char *path, uint8_t attr, uint8_t mask);
    /* канонический путь внутри точки монтирования (для getcwd после chdir) */
    int (*realpath)(const char *path, char *out, size_t size);
    /* непустой файл целиком в буфер из malloc (+ '\0'); NULL — ошибка */
    void *(*load)(const char *path, size_t *size);
} vfs_ops_t;

extern const vfs_ops_t fatfs_ops; /* fs/vfs/fatfs.c */
extern const vfs_ops_t devfs_ops; /* fs/devfs/devfs.c */

/* Работают с cwd и дескрипторами текущей задачи; указатели — адреса ядра. */
int vfs_open(const char *path, int flags);
int vfs_close(int fd);
long vfs_read(int fd, void *buf, size_t size);
long vfs_write(int fd, const void *buf, size_t size);
long vfs_lseek(int fd, long offset, int whence);
long vfs_ioctl(int fd, uint32_t cmd, uintptr_t arg);
int vfs_readdir(int fd, vfs_dirent_t *out);
int vfs_stat(const char *path, vfs_stat_t *out);
int vfs_mkdir(const char *path);
int vfs_unlink(const char *path);
int vfs_getattr(const char *path, uint8_t *attr);
int vfs_setattr(const char *path, uint8_t attr, uint8_t mask);
int vfs_chdir(const char *path);
int vfs_getcwd(char *buf, size_t size);

/* Непустой файл целиком в буфер ядра (+ '\0'); NULL — ошибка */
void *vfs_load(const char *path, size_t *size);

/* base + path без ".", ".." и лишних "/"; разбор строковый, поэтому ".." работает через /dev */
int vfs_path_join(const char *base, const char *path, char out[VFS_PATH_MAX]);

/* Ссылки на описание (для fork/close/exit). */
void vfs_file_ref(vfs_file_t *f);
void vfs_file_put(vfs_file_t *f);

/* fd 0/1/2 -> /dev/console (vfs_stdio_alloc/install/init_stdio). */
int vfs_stdio_alloc(vfs_file_t *out[3]);
void vfs_stdio_install(struct task *t, vfs_file_t *out[3]);
int vfs_init_stdio(struct task *t);

/* Закрыть все fds задачи; не спит, безопасно под g_sched_lock. */
void vfs_close_all(struct task *t);

#endif