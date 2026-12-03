/* Backend VFS поверх fs/fat16. Дескриптор — это id записи и позиция. */
#include "vfs.h"
#include "fs/fat16/fs.h"
#include "lib/string/string.h"

static int to_vfs_error(long rc)
{
    switch (rc)
    {
    case FS_ERR_INVALID_ARG:
        return VFS_ERR_INVAL;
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

/* "a.tar.gz" -> "a.tar" + "gz"; точка в начале имени расширения не отделяет */
static void split_name(const char *full, char name[FS_NAME_MAX], char ext[FS_EXT_MAX])
{
    const char *dot = strrchr(full, '.');
    size_t len = (dot && dot > full) ? (size_t)(dot - full) : strlen(full);

    if (len >= FS_NAME_MAX)
        len = FS_NAME_MAX - 1;
    memcpy(name, full, len);
    name[len] = '\0';

    strncpy(ext, (dot && dot > full) ? dot + 1 : "", FS_EXT_MAX - 1);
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

static int fat_open(vfs_file_t *f, const char *path, int flags)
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
        int rc = fs_claim(id); /* один пишущий процесс на файл */
        if (rc == FS_OK && (flags & O_TRUNC))
        {
            rc = fs_truncate(id);
            if (rc != FS_OK)
                fs_unclaim(id);
        }
        if (rc != FS_OK)
            return to_vfs_error(rc);
    }

    f->node = id;
    f->is_dir = e.is_dir;
    return VFS_OK;
}

static void fat_close(vfs_file_t *f)
{
    if ((f->flags & O_ACCMODE) != O_RDONLY)
        fs_unclaim(f->node);
}

static long fat_read(vfs_file_t *f, void *buf, size_t size)
{
    long n = fs_read_at(f->node, f->offset, buf, size);
    if (n < 0)
        return to_vfs_error(n);
    f->offset += (uint32_t)n;
    return n;
}

static long fat_write(vfs_file_t *f, const void *buf, size_t size)
{
    if (f->flags & O_APPEND)
    {
        long end = fs_size(f->node);
        if (end < 0)
            return to_vfs_error(end);
        f->offset = (uint32_t)end;
    }

    long n = fs_write_at(f->node, f->offset, buf, size);
    if (n < 0)
        return to_vfs_error(n);
    f->offset += (uint32_t)n;
    return n;
}

static long fat_lseek(vfs_file_t *f, long offset, int whence)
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

static int fat_readdir(vfs_file_t *f, vfs_dirent_t *out)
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

static int fat_stat(const char *path, vfs_stat_t *out)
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

static int fat_mkdir(const char *path)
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

static int fat_unlink(const char *path)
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
};
