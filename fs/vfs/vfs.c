#include "vfs.h"
#include "kernel/sched/multitask/multitask.h"
#include "lib/string/string.h"
#include "mm/malloc/malloc.h"

/* Точки монтирования, от частной к общей; "" — корень */
static const struct
{
    const char *prefix;
    const vfs_ops_t *ops;
} mounts[] = {
    {"/dev", &devfs_ops},
    {"", &fatfs_ops},
};

int vfs_path_join(const char *base, const char *path, char out[VFS_PATH_MAX])
{
    const char *parts[] = {path[0] == '/' ? "" : base, path};
    size_t len = 0;

    for (int i = 0; i < 2; i++)
    {
        for (const char *p = parts[i]; *p;)
        {
            size_t n = 0;
            while (p[n] && p[n] != '/')
                n++;

            if (n == 2 && p[0] == '.' && p[1] == '.')
            {
                while (len && out[--len] != '/')
                    ;
            }
            else if (n && !(n == 1 && p[0] == '.'))
            {
                if (len + n + 2 > VFS_PATH_MAX)
                    return VFS_ERR_INVAL;
                out[len++] = '/';
                memcpy(out + len, p, n);
                len += n;
            }

            p += n;
            while (*p == '/')
                p++;
        }
    }

    if (!len)
        out[len++] = '/';
    out[len] = '\0';
    return VFS_OK;
}

/* Путь пользователя -> backend и остаток пути; abs хранит этот остаток */
static int resolve(const char *path, char abs[VFS_PATH_MAX], const vfs_ops_t **ops, const char **rel)
{
    if (!path)
        return VFS_ERR_INVAL;
    if (!path[0])
        return VFS_ERR_NOENT;

    int rc = vfs_path_join(get_current_task()->cwd, path, abs);
    if (rc != VFS_OK)
        return rc;

    for (size_t i = 0;; i++)
    {
        size_t len = strlen(mounts[i].prefix);
        if (strncmp(abs, mounts[i].prefix, len) || (abs[len] != '/' && abs[len]))
            continue;

        *ops = mounts[i].ops;
        *rel = abs + len + (abs[len] == '/');
        return VFS_OK;
    }
}

static vfs_file_t *get_file(int fd)
{
    if (fd < 0 || fd >= VFS_MAX_FDS)
        return NULL;
    vfs_file_t *f = &get_current_task()->fds[fd];
    return f->ops ? f : NULL;
}

int vfs_open(const char *path, int flags)
{
    char abs[VFS_PATH_MAX];
    const char *rel;
    vfs_file_t f = {.flags = flags};

    if ((flags & O_ACCMODE) == O_ACCMODE)
        return VFS_ERR_INVAL;

    int fd = 0;
    while (fd < VFS_MAX_FDS && get_file(fd))
        fd++;
    if (fd == VFS_MAX_FDS)
        return VFS_ERR_NOSPC;

    int rc = resolve(path, abs, &f.ops, &rel);
    if (rc == VFS_OK)
        rc = f.ops->open(&f, rel, flags);
    if (rc != VFS_OK)
        return rc;

    get_current_task()->fds[fd] = f;
    return fd;
}

int vfs_close(int fd)
{
    vfs_file_t *f = get_file(fd);
    if (!f)
        return VFS_ERR_BADF;

    if (f->ops->close)
        f->ops->close(f);
    f->ops = NULL;
    return VFS_OK;
}

long vfs_read(int fd, void *buf, size_t size)
{
    vfs_file_t *f = get_file(fd);
    if (!f || (f->flags & O_ACCMODE) == O_WRONLY)
        return VFS_ERR_BADF;
    if (f->is_dir)
        return VFS_ERR_ISDIR;
    return f->ops->read ? f->ops->read(f, buf, size) : VFS_ERR_NOSYS;
}

long vfs_write(int fd, const void *buf, size_t size)
{
    vfs_file_t *f = get_file(fd);
    if (!f || (f->flags & O_ACCMODE) == O_RDONLY)
        return VFS_ERR_BADF;
    return f->ops->write ? f->ops->write(f, buf, size) : VFS_ERR_NOSYS;
}

long vfs_lseek(int fd, long offset, int whence)
{
    vfs_file_t *f = get_file(fd);
    if (!f)
        return VFS_ERR_BADF;
    return f->ops->lseek ? f->ops->lseek(f, offset, whence) : VFS_ERR_NOSYS;
}

long vfs_ioctl(int fd, uint32_t cmd, uintptr_t arg)
{
    vfs_file_t *f = get_file(fd);
    if (!f)
        return VFS_ERR_BADF;
    return f->ops->ioctl ? f->ops->ioctl(f, cmd, arg) : VFS_ERR_NOSYS;
}

int vfs_readdir(int fd, vfs_dirent_t *out)
{
    vfs_file_t *f = get_file(fd);
    if (!f)
        return VFS_ERR_BADF;
    if (!f->is_dir)
        return VFS_ERR_NOTDIR;
    memset(out, 0, sizeof(*out));
    return f->ops->readdir(f, out);
}

int vfs_stat(const char *path, vfs_stat_t *out)
{
    char abs[VFS_PATH_MAX];
    const vfs_ops_t *ops;
    const char *rel;

    int rc = resolve(path, abs, &ops, &rel);
    return rc != VFS_OK ? rc : ops->stat(rel, out);
}

int vfs_mkdir(const char *path)
{
    char abs[VFS_PATH_MAX];
    const vfs_ops_t *ops;
    const char *rel;

    int rc = resolve(path, abs, &ops, &rel);
    if (rc != VFS_OK)
        return rc;
    return ops->mkdir ? ops->mkdir(rel) : VFS_ERR_NOSYS;
}

int vfs_unlink(const char *path)
{
    char abs[VFS_PATH_MAX];
    const vfs_ops_t *ops;
    const char *rel;

    int rc = resolve(path, abs, &ops, &rel);
    if (rc != VFS_OK)
        return rc;
    return ops->unlink ? ops->unlink(rel) : VFS_ERR_NOSYS;
}

int vfs_chdir(const char *path)
{
    char abs[VFS_PATH_MAX];
    vfs_stat_t st;

    int rc = vfs_stat(path, &st);
    if (rc != VFS_OK)
        return rc;
    if (st.type != VFS_TYPE_DIR)
        return VFS_ERR_NOTDIR;

    task_t *cur = get_current_task();
    vfs_path_join(cur->cwd, path, abs); /* stat уже проверил длину */
    memcpy(cur->cwd, abs, sizeof(abs));
    return VFS_OK;
}

int vfs_getcwd(char *buf, size_t size)
{
    const char *cwd = get_current_task()->cwd;
    if (!cwd[0])
        cwd = "/"; /* задачи ядра: cwd не задавался */

    size_t len = strlen(cwd);
    if (len >= size)
        return VFS_ERR_INVAL;
    memcpy(buf, cwd, len + 1);
    return (int)len;
}

void *vfs_load(const char *path, size_t *size)
{
    vfs_stat_t st;
    if (vfs_stat(path, &st) != VFS_OK || st.type != VFS_TYPE_FILE || !st.size)
        return NULL;

    int fd = vfs_open(path, O_RDONLY);
    if (fd < 0)
        return NULL;

    char *buf = malloc((size_t)st.size + 1);
    if (buf && vfs_read(fd, buf, st.size) != (long)st.size)
    {
        free(buf);
        buf = NULL;
    }
    vfs_close(fd);

    if (buf)
    {
        buf[st.size] = '\0';
        if (size)
            *size = st.size;
    }
    return buf;
}

void vfs_init_stdio(task_t *t)
{
    for (int fd = 0; fd < 3; fd++)
    {
        vfs_file_t *f = &t->fds[fd];
        f->ops = &devfs_ops;
        f->flags = fd ? O_WRONLY : O_RDONLY;
        devfs_ops.open(f, "console", f->flags);
    }
}
