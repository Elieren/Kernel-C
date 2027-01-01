#include "vfs.h"
#include "kernel/sched/multitask/multitask.h"
#include "lib/string/string.h"
#include "lib/sync/spinlock/spinlock.h"
#include "mm/malloc/malloc.h"
#include "mm/layout.h"
#include "mm/uaccess/uaccess.h"
#include "kernel/panic/panic.h"

/* VFS локов не берёт: таблица монтирования неизменяема, дескрипторы и cwd
 * принадлежат задаче. fatfs синхронизируется через fsd, devfs идёт под BKL. */

/* указатель из user-диапазона в VFS — panic */
static void vfs_user_pointer_panic(const void *p, size_t len, const char *what)
{
    (void)p;
    (void)len;
    (void)what;
    panic("VFS_USER_POINTER", false, false);
}

static inline void vfs_kptr_check(const void *p, size_t len, const char *what)
{
    if (p && is_user_addr((uint64_t)(uintptr_t)p) && !ua_is_kernel_buf(p, len))
        vfs_user_pointer_panic(p, len, what);
}


/* Точки монтирования, от частной к общей; "" — корень */
static const struct
{
    const char *prefix;
    const vfs_ops_t *ops;
    uint8_t bkl;
} mounts[] = {
    {"/dev", &devfs_ops, 1},
    {"", &fatfs_ops, 0},
};

/* expr под BKL, если backend его требует */
#define BACKEND_CALL(bkl, expr)                            \
    ({                                                     \
        int bkl_ = (bkl);                                  \
        unsigned long fl_ = bkl_ ? bkl_lock_irqsave() : 0; \
        __typeof__(expr) res_ = (expr);                    \
        if (bkl_)                                          \
            bkl_unlock_irqrestore(fl_);                    \
        res_;                                              \
    })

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
static int resolve(const char *path, char abs[VFS_PATH_MAX], const vfs_ops_t **ops,
                   uint8_t *bkl, const char **rel)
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
        *bkl = mounts[i].bkl;
        *rel = abs + len + (abs[len] == '/');
        return VFS_OK;
    }
}

static vfs_file_t *get_file(int fd)
{
    if (fd < 0 || fd >= VFS_MAX_FDS)
        return NULL;
    vfs_file_t *f = get_current_task()->fds[fd];
    return (f && f->ops) ? f : NULL;
}

void vfs_file_ref(vfs_file_t *f)
{
    if (f)
        __atomic_add_fetch(&f->refs, 1, __ATOMIC_RELAXED);
}

/* Отпустить ссылку на описание; последняя освобождает backend и структуру (без сна). */
void vfs_file_put(vfs_file_t *f)
{
    if (!f)
        return;
    if (__atomic_sub_fetch(&f->refs, 1, __ATOMIC_ACQ_REL) != 0)
        return;

    if (f->ops && f->ops->close)
        f->ops->close(f);
    free(f);
}

int vfs_open(const char *path, int flags)
{
    char abs[VFS_PATH_MAX];
    const char *rel;

    vfs_kptr_check(path, 1, "open.path");

    if ((flags & O_ACCMODE) == O_ACCMODE)
        return VFS_ERR_INVAL;

    task_t *cur = get_current_task();
    int fd = 0;
    while (fd < VFS_MAX_FDS && cur->fds[fd])
        fd++;
    if (fd == VFS_MAX_FDS)
        return VFS_ERR_NOSPC;

    vfs_file_t *f = (vfs_file_t *)malloc(sizeof(*f));
    if (!f)
        return VFS_ERR_NOSPC;
    memset(f, 0, sizeof(*f));
    f->flags = flags;
    f->refs = 1;

    int rc = resolve(path, abs, &f->ops, &f->bkl, &rel);
    if (rc == VFS_OK)
        rc = BACKEND_CALL(f->bkl, f->ops->open(f, rel, flags));
    if (rc != VFS_OK)
    {
        free(f);
        return rc;
    }

    cur->fds[fd] = f;
    return fd;
}

int vfs_close(int fd)
{
    task_t *cur = get_current_task();
    if (fd < 0 || fd >= VFS_MAX_FDS)
        return VFS_ERR_BADF;
    vfs_file_t *f = cur->fds[fd];
    if (!f)
        return VFS_ERR_BADF;

    cur->fds[fd] = NULL;
    vfs_file_put(f);
    return VFS_OK;
}

long vfs_read(int fd, void *buf, size_t size)
{
    vfs_kptr_check(buf, size, "read.buf");
    vfs_file_t *f = get_file(fd);
    if (!f || (f->flags & O_ACCMODE) == O_WRONLY)
        return VFS_ERR_BADF;
    if (f->is_dir)
        return VFS_ERR_ISDIR;
    return f->ops->read ? BACKEND_CALL(f->bkl, f->ops->read(f, buf, size)) : VFS_ERR_NOSYS;
}

long vfs_write(int fd, const void *buf, size_t size)
{
    vfs_kptr_check(buf, size, "write.buf");
    vfs_file_t *f = get_file(fd);
    if (!f || (f->flags & O_ACCMODE) == O_RDONLY)
        return VFS_ERR_BADF;
    return f->ops->write ? BACKEND_CALL(f->bkl, f->ops->write(f, buf, size)) : VFS_ERR_NOSYS;
}

long vfs_lseek(int fd, long offset, int whence)
{
    vfs_file_t *f = get_file(fd);
    if (!f)
        return VFS_ERR_BADF;
    return f->ops->lseek ? BACKEND_CALL(f->bkl, f->ops->lseek(f, offset, whence)) : VFS_ERR_NOSYS;
}

long vfs_ioctl(int fd, uint32_t cmd, uintptr_t arg)
{
    vfs_file_t *f = get_file(fd);
    if (!f)
        return VFS_ERR_BADF;
    return f->ops->ioctl ? BACKEND_CALL(f->bkl, f->ops->ioctl(f, cmd, arg)) : VFS_ERR_NOSYS;
}

int vfs_readdir(int fd, vfs_dirent_t *out)
{
    vfs_kptr_check(out, sizeof(*out), "readdir.out");
    vfs_file_t *f = get_file(fd);
    if (!f)
        return VFS_ERR_BADF;
    if (!f->is_dir)
        return VFS_ERR_NOTDIR;
    memset(out, 0, sizeof(*out));
    return BACKEND_CALL(f->bkl, f->ops->readdir(f, out));
}

int vfs_stat(const char *path, vfs_stat_t *out)
{
    char abs[VFS_PATH_MAX];
    const vfs_ops_t *ops;
    const char *rel;
    uint8_t bkl;

    vfs_kptr_check(path, 1, "stat.path");
    vfs_kptr_check(out, sizeof(*out), "stat.out");

    int rc = resolve(path, abs, &ops, &bkl, &rel);
    return rc != VFS_OK ? rc : BACKEND_CALL(bkl, ops->stat(rel, out));
}

int vfs_mkdir(const char *path)
{
    char abs[VFS_PATH_MAX];
    const vfs_ops_t *ops;
    const char *rel;
    uint8_t bkl;

    vfs_kptr_check(path, 1, "mkdir.path");

    int rc = resolve(path, abs, &ops, &bkl, &rel);
    if (rc != VFS_OK)
        return rc;
    return ops->mkdir ? BACKEND_CALL(bkl, ops->mkdir(rel)) : VFS_ERR_NOSYS;
}

int vfs_unlink(const char *path)
{
    char abs[VFS_PATH_MAX];
    const vfs_ops_t *ops;
    const char *rel;
    uint8_t bkl;

    vfs_kptr_check(path, 1, "unlink.path");

    int rc = resolve(path, abs, &ops, &bkl, &rel);
    if (rc != VFS_OK)
        return rc;
    return ops->unlink ? BACKEND_CALL(bkl, ops->unlink(rel)) : VFS_ERR_NOSYS;
}

int vfs_getattr(const char *path, uint8_t *attr)
{
    if (!attr)
        return VFS_ERR_INVAL;
    char abs[VFS_PATH_MAX];
    const vfs_ops_t *ops;
    const char *rel;
    uint8_t bkl;

    vfs_kptr_check(path, 1, "getattr.path");
    vfs_kptr_check(attr, sizeof(*attr), "getattr.attr");

    int rc = resolve(path, abs, &ops, &bkl, &rel);
    if (rc != VFS_OK)
        return rc;
    return ops->getattr ? BACKEND_CALL(bkl, ops->getattr(rel, attr)) : VFS_ERR_NOSYS;
}

int vfs_setattr(const char *path, uint8_t attr, uint8_t mask)
{
    char abs[VFS_PATH_MAX];
    const vfs_ops_t *ops;
    const char *rel;
    uint8_t bkl;

    vfs_kptr_check(path, 1, "setattr.path");

    int rc = resolve(path, abs, &ops, &bkl, &rel);
    if (rc != VFS_OK)
        return rc;
    return ops->setattr ? BACKEND_CALL(bkl, ops->setattr(rel, attr, mask)) : VFS_ERR_NOSYS;
}

int vfs_chdir(const char *path)
{
    char abs[VFS_PATH_MAX];
    const vfs_ops_t *ops;
    const char *rel;
    uint8_t bkl;
    vfs_stat_t st;

    vfs_kptr_check(path, 1, "chdir.path");

    int rc = resolve(path, abs, &ops, &bkl, &rel);
    if (rc != VFS_OK)
        return rc;
    rc = BACKEND_CALL(bkl, ops->stat(rel, &st));
    if (rc != VFS_OK)
        return rc;
    if (st.type != VFS_TYPE_DIR)
        return VFS_ERR_NOTDIR;

    char canon[VFS_PATH_MAX];
    if (ops->realpath &&
        BACKEND_CALL(bkl, ops->realpath(rel, canon, sizeof(canon))) == VFS_OK &&
        canon[0] == '/')
    {
        size_t mlen = (size_t)(rel - abs);
        if (mlen && abs[mlen - 1] == '/')
            mlen--;
        size_t clen = strlen(canon);
        if (mlen + clen < sizeof(abs))
        {
            if (clen == 1 && mlen)
                abs[mlen] = '\0';
            else
                memmove(abs + mlen, canon, clen + 1);
        }
    }

    task_t *cur = get_current_task();
    memcpy(cur->cwd, abs, sizeof(abs));
    return VFS_OK;
}

int vfs_getcwd(char *buf, size_t size)
{
    vfs_kptr_check(buf, size, "getcwd.buf");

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
    char abs[VFS_PATH_MAX];
    const vfs_ops_t *ops;
    const char *rel;
    uint8_t bkl;

    vfs_kptr_check(path, 1, "load.path");
    vfs_kptr_check(size, sizeof(*size), "load.size");

    if (resolve(path, abs, &ops, &bkl, &rel) != VFS_OK || !ops->load)
        return NULL;
    return BACKEND_CALL(bkl, ops->load(rel, size));
}

int vfs_stdio_alloc(vfs_file_t *out[3])
{
    for (int fd = 0; fd < 3; fd++)
        out[fd] = NULL;

    for (int fd = 0; fd < 3; fd++)
    {
        vfs_file_t *f = (vfs_file_t *)malloc(sizeof(*f));
        if (!f)
        {
            for (int i = 0; i < fd; i++)
                vfs_file_put(out[i]);
            return VFS_ERR_NOSPC;
        }
        memset(f, 0, sizeof(*f));
        f->refs = 1;
        f->ops = &devfs_ops;
        f->bkl = 1;
        f->flags = fd ? O_WRONLY : O_RDONLY;
        int rc = devfs_ops.open(f, "console", f->flags);
        if (rc != VFS_OK)
        {
            free(f);
            for (int i = 0; i < fd; i++)
                vfs_file_put(out[i]);
            return rc;
        }
        out[fd] = f;
    }
    return VFS_OK;
}

void vfs_stdio_install(task_t *t, vfs_file_t *out[3])
{
    for (int fd = 0; fd < 3; fd++)
    {
        t->fds[fd] = out[fd];
        out[fd] = NULL;
    }
}

int vfs_init_stdio(task_t *t)
{
    vfs_file_t *nf[3];
    int rc = vfs_stdio_alloc(nf);
    if (rc != VFS_OK)
        return rc; /* старые fds не тронуты */

    for (int fd = 0; fd < 3; fd++)
    {
        vfs_file_t *old = t->fds[fd];
        t->fds[fd] = nf[fd];
        nf[fd] = NULL;
        vfs_file_put(old);
    }
    return VFS_OK;
}

void vfs_close_all(task_t *t)
{
    if (!t)
        return;
    for (int fd = 0; fd < VFS_MAX_FDS; fd++)
    {
        vfs_file_t *f = __atomic_exchange_n(&t->fds[fd], (vfs_file_t *)NULL,
                                            __ATOMIC_ACQ_REL);
        if (f)
            vfs_file_put(f);
    }
}
