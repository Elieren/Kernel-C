/* Backend VFS поверх fs/fat16. Дескриптор — это id записи и позиция.
 * Операция целиком (lookup и всё остальное) — один запрос к fsd, поэтому
 * она атомарна относительно других операций ФС. Указатели в struct fat_call — адреса ядра. */
#include "vfs.h"
#include "fs/fat16/fs.h"
#include "fs/fsd/fsd.h"
#include "lib/string/string.h"
#include "mm/malloc/malloc.h"
#include "mm/vmalloc/vmalloc.h"

static int to_vfs_error(long rc)
{
    switch (rc)
    {
    case FS_ERR_INVALID_ARG:
    case FS_ERR_BAD_NAME:
        return VFS_ERR_INVAL;
    case FS_ERR_ACCESS:
        return VFS_ERR_ACCES;
    case FS_ERR_NOT_DIR:
        return VFS_ERR_NOTDIR;
    case FS_ERR_EXISTS:
        return VFS_ERR_EXIST;
    case FS_ERR_NOT_FOUND:
        return VFS_ERR_NOENT;
    case FS_ERR_NO_SPACE:
    case FS_ERR_NO_FAT_SPACE:
        return VFS_ERR_NOSPC;
    case FS_ERR_BUSY:
        return VFS_ERR_BUSY;
    default:
        return VFS_ERR_IO;
    }
}

/* "a.tar.gz" -> "a.tar" + "gz"; точка в начале не отделяет. */
static void split_name(const char *full, char name[FS_NAME_MAX], char ext[FS_EXT_MAX])
{
    const char *dot = strrchr(full, '.');
    size_t dots = 0;
    while (full[dots] == '.')
        dots++;
    if (dot && (size_t)(dot - full) <= dots)
        dot = NULL;
    size_t len = dot ? (size_t)(dot - full) : strlen(full);

    if (len >= FS_NAME_MAX)
        len = FS_NAME_MAX - 1;
    memcpy(name, full, len);
    name[len] = '\0';

    strncpy(ext, dot ? dot + 1 : "", FS_EXT_MAX - 1);
    ext[FS_EXT_MAX - 1] = '\0';
}

static int find(int dir, const char *full, fs_entry_t *e)
{
    char name[FS_NAME_MAX], ext[FS_EXT_MAX];
    split_name(full, name, ext);

    int id = fs_find_in_dir(name, ext, dir, e);
    if (id < 0 && ext[0]) /* у каталогов расширения нет: точка — часть имени */
    {
        id = fs_find_in_dir(full, NULL, dir, e);
        if (id >= 0 && !e->is_dir)
            id = FS_ERR_NOT_FOUND;
    }
    return id;
}

/* Возвращает id записи или VFS_ERR_*. Если отсутствует только последний
 * компонент, то *parent и leaf позволяют его создать, иначе *parent < 0. */
static int lookup(const char *path, fs_entry_t *e, int *parent, char leaf[FS_NAME_MAX])
{
    int id = FS_ROOT_IDX;
    memset(e, 0, sizeof(*e));
    e->is_dir = 1;
    *parent = -1;

    while (*path)
    {
        if (!e->is_dir)
            return VFS_ERR_NOTDIR;

        size_t n = 0;
        while (path[n] && path[n] != '/')
            n++;
        if (n >= FS_NAME_MAX)
            return VFS_ERR_INVAL;
        memcpy(leaf, path, n);
        leaf[n] = '\0';
        path += n + (path[n] == '/');

        int dir = id;
        id = find(dir, leaf, e);
        if (id < 0)
        {
            if (!*path)
                *parent = dir;
            return to_vfs_error(id);
        }
    }
    return id;
}

static int do_open(vfs_file_t *f, const char *path, int flags)
{
    fs_entry_t e;
    char leaf[FS_NAME_MAX];
    int parent;
    int writing = (flags & O_ACCMODE) != O_RDONLY;
    int id = lookup(path, &e, &parent, leaf);

    if (id < 0)
    {
        if (parent < 0 || !(flags & O_CREAT) || (flags & O_DIRECTORY))
            return id;

        char name[FS_NAME_MAX], ext[FS_EXT_MAX];
        split_name(leaf, name, ext);
        id = fs_create_file(name, ext, parent, NULL);
        if (id < 0)
            return to_vfs_error(id);
        e.is_dir = 0;
    }

    if (e.is_dir)
    {
        if (writing || (flags & O_TRUNC))
            return VFS_ERR_ISDIR;
    }
    else if (flags & O_DIRECTORY)
    {
        return VFS_ERR_NOTDIR;
    }
    else if (writing)
    {
        uint64_t token = (uint64_t)(uintptr_t)f;
        int rc = fs_claim(id, token); /* один пишущий writer-fd на файл */
        if (rc == FS_OK && (flags & O_TRUNC))
        {
            rc = fs_truncate(id, token);
            if (rc != FS_OK)
                fs_unclaim(id, token);
        }
        if (rc != FS_OK)
            return to_vfs_error(rc);
    }

    f->node = id;
    f->is_dir = e.is_dir;
    return VFS_OK;
}

static long do_read(vfs_file_t *f, void *buf, size_t size)
{
    long n = fs_read_at(f->node, f->offset, buf, size);
    if (n < 0)
        return to_vfs_error(n);
    f->offset += (uint32_t)n;
    return n;
}

static long do_write(vfs_file_t *f, const void *buf, size_t size)
{
    if (f->flags & O_APPEND)
    {
        long end = fs_size(f->node);
        if (end < 0)
            return to_vfs_error(end);
        f->offset = (uint32_t)end;
    }

    long n = fs_write_at(f->node, f->offset, buf, size,
                         (uint64_t)(uintptr_t)f);
    if (n < 0)
        return to_vfs_error(n);
    f->offset += (uint32_t)n;
    return n;
}

static long do_lseek(vfs_file_t *f, long offset, int whence)
{
    long base = whence == SEEK_SET   ? 0
                : whence == SEEK_CUR ? (long)f->offset
                : whence == SEEK_END ? fs_size(f->node)
                                     : -1;
    if (f->is_dir || base < 0 || offset < -base || offset > (long)UINT32_MAX - base)
        return VFS_ERR_INVAL;

    f->offset = (uint32_t)(base + offset);
    return (long)f->offset;
}

static int do_readdir(vfs_file_t *f, vfs_dirent_t *out)
{
    fs_entry_t e;
    int rc = fs_readdir(f->node, &f->offset, &e);
    if (rc <= 0)
        return rc ? to_vfs_error(rc) : 0;

    strncpy(out->name, e.name, sizeof(out->name) - 1);
    if (e.ext[0])
    {
        strncat(out->name, ".", sizeof(out->name) - 1 - strlen(out->name));
        strncat(out->name, e.ext, sizeof(out->name) - 1 - strlen(out->name));
    }
    out->is_dir = e.is_dir;
    out->size = e.size;
    return 1;
}

static int do_stat(const char *path, vfs_stat_t *out)
{
    fs_entry_t e;
    char leaf[FS_NAME_MAX];
    int parent;
    int id = lookup(path, &e, &parent, leaf);
    if (id < 0)
        return id;

    out->size = e.size;
    out->type = e.is_dir ? VFS_TYPE_DIR : VFS_TYPE_FILE;
    return VFS_OK;
}

static int do_mkdir(const char *path)
{
    fs_entry_t e;
    char leaf[FS_NAME_MAX];
    int parent;
    int id = lookup(path, &e, &parent, leaf);

    if (id >= 0)
        return VFS_ERR_EXIST;
    if (parent < 0)
        return id;

    id = fs_mkdir(leaf, parent);
    return id < 0 ? to_vfs_error(id) : VFS_OK;
}

static int do_unlink(const char *path)
{
    fs_entry_t e;
    char leaf[FS_NAME_MAX];
    int parent;
    int id = lookup(path, &e, &parent, leaf);

    if (id < 0)
        return id;
    if (id == FS_ROOT_IDX)
        return VFS_ERR_INVAL;

    int rc = fs_remove_entry(id);
    if (rc == FS_ERR_EXISTS)
        return VFS_ERR_NOTEMPTY;
    return rc == FS_OK ? VFS_OK : to_vfs_error(rc);
}

static int do_getattr(const char *path, uint8_t *out_attr)
{
    fs_entry_t e;
    char leaf[FS_NAME_MAX];
    int parent;
    int id = lookup(path, &e, &parent, leaf);
    if (id < 0)
        return id;
    int attr = fs_get_attr(id);
    if (attr < 0)
        return to_vfs_error(attr);
    *out_attr = (uint8_t)attr;
    return VFS_OK;
}

static int do_setattr(const char *path, uint8_t attr, uint8_t mask)
{
    fs_entry_t e;
    char leaf[FS_NAME_MAX];
    int parent;
    int id = lookup(path, &e, &parent, leaf);
    if (id < 0)
        return id;
    int rc = fs_set_attr(id, attr, mask);
    return rc == FS_OK ? VFS_OK : to_vfs_error(rc);
}

static int do_realpath(const char *path, char *out, size_t size)
{
    fs_entry_t e;
    char leaf[FS_NAME_MAX];
    int parent;
    int id = lookup(path, &e, &parent, leaf);
    if (id < 0)
        return id;
    return fs_build_path(id, out, size) ? VFS_OK : VFS_ERR_INVAL;
}

static long do_ioctl(vfs_file_t *f, uint32_t cmd, uintptr_t arg)
{
    if (cmd == FAT_IOC_GET_ATTR)
    {
        int attr = fs_get_attr(f->node);
        if (attr < 0)
            return to_vfs_error(attr);
        return attr;
    }
    if (cmd == FAT_IOC_SET_ATTR)
    {
        if (arg > 0xFFFFu)
            return VFS_ERR_INVAL;
        uint8_t attr = (uint8_t)(arg & 0xFFu);
        uint8_t mask = (uint8_t)((arg >> 8) & 0xFFu);
        int rc = fs_set_attr(f->node, attr, mask);
        return rc == FS_OK ? VFS_OK : to_vfs_error(rc);
    }
    return VFS_ERR_NOSYS;
}

static void *do_load(const char *path, size_t *size)
{
    fs_entry_t e;
    char leaf[FS_NAME_MAX];
    int parent;
    int id = lookup(path, &e, &parent, leaf);
    if (id < 0 || e.is_dir || !e.size)
        return NULL;

    /* файл целиком может быть больше чанка кучи — vmalloc() */
    char *buf = vmalloc((size_t)e.size + 1);
    if (!buf)
        return NULL;
    if (fs_read_at(id, 0, buf, e.size) != (long)e.size)
    {
        vfree(buf);
        return NULL;
    }

    buf[e.size] = '\0';
    if (size)
        *size = e.size;
    return buf;
}

/* ===== Делегирование в fsd ===== */

/* Аргументы операции; лежат на стеке спящего вызывающего */
struct fat_call
{
    vfs_file_t *f;
    const char *path;
    void *buf;
    const void *data;
    void *out;
    size_t size;
    long offset;
    int arg;
    uint32_t ioctl_cmd;
    uintptr_t ioctl_arg;
    uint8_t attr;
    uint8_t mask;
};

/* name_job(): упаковка do_name() под fs_call_fn */
#define JOB(name, body)             \
    static long name##_job(void *p) \
    {                               \
        struct fat_call *c = p;     \
        body;                       \
    }

JOB(open, return do_open(c->f, c->path, c->arg))
JOB(read, return do_read(c->f, c->buf, c->size))
JOB(write, return do_write(c->f, c->data, c->size))
JOB(lseek, return do_lseek(c->f, c->offset, c->arg))
JOB(readdir, return do_readdir(c->f, c->out))
JOB(stat, return do_stat(c->path, c->out))
JOB(mkdir, return do_mkdir(c->path))
JOB(unlink, return do_unlink(c->path))
JOB(getattr, return do_getattr(c->path, (uint8_t *)c->out))
JOB(setattr, return do_setattr(c->path, c->attr, c->mask))
JOB(realpath, return do_realpath(c->path, (char *)c->buf, c->size))
JOB(ioctl, return do_ioctl(c->f, c->ioctl_cmd, c->ioctl_arg))
JOB(load, return (long)do_load(c->path, c->out))

static int fat_open(vfs_file_t *f, const char *path, int flags)
{
    struct fat_call c = {.f = f, .path = path, .arg = flags};
    return (int)fs_call(open_job, &c);
}

static void fat_close(vfs_file_t *f)
{
    if ((f->flags & O_ACCMODE) == O_RDONLY)
        return; /* занятости файла нет */
    fs_release_claim((uint64_t)(uintptr_t)f);
}

static long fat_read(vfs_file_t *f, void *buf, size_t size)
{
    struct fat_call c = {.f = f, .buf = buf, .size = size};
    return fs_call(read_job, &c);
}

static long fat_write(vfs_file_t *f, const void *buf, size_t size)
{
    struct fat_call c = {.f = f, .data = buf, .size = size};
    return fs_call(write_job, &c);
}

static long fat_lseek(vfs_file_t *f, long offset, int whence)
{
    /* Через fsd: offset разделяемого описания меняется атомарно. */
    struct fat_call c = {.f = f, .offset = offset, .arg = whence};
    return fs_call(lseek_job, &c);
}

static int fat_readdir(vfs_file_t *f, vfs_dirent_t *out)
{
    struct fat_call c = {.f = f, .out = out};
    return (int)fs_call(readdir_job, &c);
}

static int fat_stat(const char *path, vfs_stat_t *out)
{
    struct fat_call c = {.path = path, .out = out};
    return (int)fs_call(stat_job, &c);
}

static int fat_mkdir(const char *path)
{
    struct fat_call c = {.path = path};
    return (int)fs_call(mkdir_job, &c);
}

static int fat_unlink(const char *path)
{
    struct fat_call c = {.path = path};
    return (int)fs_call(unlink_job, &c);
}

static int fat_getattr(const char *path, uint8_t *attr)
{
    struct fat_call c = {.path = path, .out = attr};
    return (int)fs_call(getattr_job, &c);
}

static int fat_setattr(const char *path, uint8_t attr, uint8_t mask)
{
    struct fat_call c = {.path = path, .attr = attr, .mask = mask};
    return (int)fs_call(setattr_job, &c);
}

static int fat_realpath(const char *path, char *out, size_t size)
{
    struct fat_call c = {.path = path, .buf = out, .size = size};
    return (int)fs_call(realpath_job, &c);
}

static long fat_ioctl(vfs_file_t *f, uint32_t cmd, uintptr_t arg)
{
    struct fat_call c = {.f = f, .ioctl_cmd = cmd, .ioctl_arg = arg};
    return fs_call(ioctl_job, &c);
}

static void *fat_load(const char *path, size_t *size)
{
    struct fat_call c = {.path = path, .out = size};
    return (void *)fs_call(load_job, &c);
}

const vfs_ops_t fatfs_ops = {
    .open = fat_open,
    .close = fat_close,
    .read = fat_read,
    .write = fat_write,
    .lseek = fat_lseek,
    .readdir = fat_readdir,
    .stat = fat_stat,
    .mkdir = fat_mkdir,
    .unlink = fat_unlink,
    .getattr = fat_getattr,
    .setattr = fat_setattr,
    .realpath = fat_realpath,
    .ioctl = fat_ioctl,
    .load = fat_load,
};
