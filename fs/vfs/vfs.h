/* VFS: диск (fatfs) и устройства (devfs) за одним API */
#ifndef VFS_H
#define VFS_H

#include <stddef.h>
#include <stdint.h>
#include "kernel/syscall/syscall.h"

#define VFS_MAX_FDS 16

struct vfs_ops;
struct task;

/* Открытый дескриптор; в куче ничего не держит, освобождается вместе с fds[] задачи */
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
} vfs_file_t;

/* Операции backend'а, отсутствующая — NULL; path — путь внутри точки монтирования ("" — её корень).
 * close() зовёт только vfs_close(), при гибели задачи он не вызывается (занятия снимает fs_release()),
 * поэтому дескриптор не должен владеть ничем, что надо освобождать или сбрасывать на диск. */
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
    /* непустой файл целиком в буфер из malloc (+ '\0'); NULL — ошибка */
    void *(*load)(const char *path, size_t *size);
} vfs_ops_t;

extern const vfs_ops_t fatfs_ops; /* fs/vfs/fatfs.c */
extern const vfs_ops_t devfs_ops; /* fs/devfs/devfs.c */

/* Работают с cwd и дескрипторами текущей задачи */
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
int vfs_chdir(const char *path);
int vfs_getcwd(char *buf, size_t size);

/* Непустой файл целиком в буфер ядра (+ '\0'); NULL — ошибка */
void *vfs_load(const char *path, size_t *size);

/* base + path без ".", ".." и лишних "/"; разбор строковый, поэтому ".." работает через /dev */
int vfs_path_join(const char *base, const char *path, char out[VFS_PATH_MAX]);

/* fd 0/1/2 новой задачи -> /dev/console */
void vfs_init_stdio(struct task *t);

#endif