// syscall.c
#include "syscall.h"
#include "mm/malloc/malloc.h"
#include "mm/pmm/pmm.h"
#include "kernel/sched/multitask/multitask.h"
#include "lib/graphics/formatting/formatting.h"
#include "mm/paging/paging.h"
#include "mm/vma.h"            /* VMA-блоки malloc/free/realloc */
#include "mm/mmap.h"           /* brk/mmap/munmap/mprotect/mm_get_info */
#include "mm/fault.h"          /* mm_prefault() */
#include "kernel/time/timer.h"
#include "kernel/power/power.h"
#include "fs/vfs/vfs.h"
#include "fs/fat16/fs.h"
#include "drivers/video/video.h"
#include "kernel/panic/panic.h"
#include "kernel/loader/elf_loader.h"
#include "mm/uaccess/uaccess.h"

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include <asm/cpu.h>
#include <asm/exception.h>
#include <asm/syscall_regs.h>
#include "lib/sync/spinlock/spinlock.h"

/* Команду без '/' ищем в каталогах из /boot_d/path.rc, без него — в /bin */
static void *load_program(const char *name, size_t *size)
{
    if (strchr(name, '/'))
        return vfs_load(name, size);

    char fallback[] = "/bin";
    char *list = vfs_load("/boot_d/path.rc", NULL);
    char *save = NULL;
    void *file = NULL;

    for (char *dir = strtok_r(list ? list : fallback, "; \t\r\n", &save);
         dir && !file; dir = strtok_r(NULL, "; \t\r\n", &save))
    {
        char root_dir[VFS_PATH_MAX], path[VFS_PATH_MAX];
        if (vfs_path_join("/", dir, root_dir) == VFS_OK &&
            vfs_path_join(root_dir, name, path) == VFS_OK)
            file = vfs_load(path, size);
    }

    free(list);
    return file;
}

#define MAX_ARGC 64

uint64_t load_and_run_program(const char *cmdline)
{
    char cmd[1024];
    strncpy(cmd, cmdline, sizeof(cmd) - 1);
    cmd[sizeof(cmd) - 1] = '\0';

    char *argv[MAX_ARGC];
    char *save = NULL;
    int argc = 0;
    for (char *arg = strtok_r(cmd, " ", &save); arg && argc < MAX_ARGC; arg = strtok_r(NULL, " ", &save))
        argv[argc++] = arg;
    if (argc == 0)
        return 0;

    size_t file_size;
    void *file = load_program(argv[0], &file_size);
    if (!file)
        return 0; /* нет такой программы */

    const char *slash = strrchr(argv[0], '/');
    uint64_t pid = task_exec_elf(file, file_size, argv, argc,
                                 slash ? slash + 1 : argv[0]);
    free(file);
    return pid;
}



#define SYS_ERR ((uintptr_t)-1)

/* Координаты и радиус из ring-3: без предела переполняется int32 в растеризации
   и циклы под BKL практически не кончаются. */
#define GFX_COORD_MAX 16384

static int32_t gfx_coord(uint64_t reg)
{
    int32_t v = (int32_t)reg;
    if (v > GFX_COORD_MAX)
        return GFX_COORD_MAX;
    return v < -GFX_COORD_MAX ? -GFX_COORD_MAX : v;
}


#define PATH_MAX_K VFS_PATH_MAX

/* Скопировать путь из ring-3 в kbuf; NULL — плохой указатель, нет '\0' в
   пределах cap или путь длиннее PATH_MAX_K-1. */
static const char *upath_copy(uint64_t reg, char *kbuf, size_t cap)
{
    return strncpy_from_user(kbuf, (const char *)(uintptr_t)reg, cap) < 0 ? NULL : kbuf;
}


#define UA_IO_CHUNK TASK_IO_BUF_SIZE /* 64 КиБ */


static int ua_prefault_current(uint64_t uaddr, size_t len, int write)
{
    task_t *cur = get_current_task();
    mm_t *mm = task_mm(cur);

    if (!mm || len == 0)
        return 0;
    if (uaddr >= USER_TOP || len > USER_TOP - uaddr)
        return 1;


    return mm_fault_in(mm, uaddr, len, write) != FAULT_RESOLVED;
}

/* SYSCALL_READ: читает в буфер ядра и копирует в user. Возвращает число
   прочитанных байт (частичное чтение — как в POSIX), либо VFS_ERR_*. */
static long user_read_chunks(int fd, uint64_t uaddr, size_t left)
{
    size_t done = 0;

    /* Предпроверка ДО vfs_read(): плохой буфер не должен сдвигать позицию
       файла (vfs_read уже прочитал бы байты, а copy_to_user упал бы). */
    if (!left)
        return 0;


    if (ua_prefault_current(uaddr, left, 1))
        return VFS_ERR_INVAL;
    if (!user_range_ok_current_write(uaddr, left))
        return VFS_ERR_INVAL;

    char *kbuf = task_io_buf();
    if (!kbuf)
        return VFS_ERR_NOSPC;

    while (done < left)
    {

        size_t chunk = left - done;
        if (chunk > UA_IO_CHUNK)
            chunk = UA_IO_CHUNK;

        long n = vfs_read(fd, kbuf, chunk);
        if (n < 0)
            return done ? (long)done : n; /* ошибка до первых байт */
        if (n == 0)
            break;

        if (copy_to_user((void *)(uintptr_t)(uaddr + done), kbuf, (size_t)n))
            return VFS_ERR_INVAL;

        done += (size_t)n;
        if ((size_t)n < chunk)
            break; /* короткое чтение: конец файла / устройство отдало меньше */
    }
    return (long)done;
}


static long user_write_chunks(int fd, uint64_t uaddr, size_t left)
{
    size_t done = 0;

    if (left && !user_range_ok_current(uaddr, left))
        return VFS_ERR_INVAL;
    if (!left)
        return 0;

    if (ua_prefault_current(uaddr, left, 0))
        return VFS_ERR_INVAL;

    char *kbuf = task_io_buf();
    if (!kbuf)
        return VFS_ERR_NOSPC;

    while (done < left)
    {
        size_t chunk = left - done;
        if (chunk > UA_IO_CHUNK)
            chunk = UA_IO_CHUNK;

        if (copy_from_user(kbuf, (const void *)(uintptr_t)(uaddr + done), chunk))
            return done ? (long)done : VFS_ERR_INVAL;

        long n = vfs_write(fd, kbuf, chunk);
        if (n < 0)
            return done ? (long)done : n;

        done += (size_t)n;
        if ((size_t)n < chunk)
            break; /* устройство приняло меньше (BUSY — на следующем вызове) */
    }
    return (long)done;
}



static uintptr_t sys_exec(const struct syscall_regs *regs,
                          syscall_iret_frame_t *f);

static uintptr_t syscall_dispatch(const struct syscall_regs *regs,
                                  syscall_iret_frame_t *f);

/* Syscall'ы в ФС идут без BKL и могут заснуть в ожидании fsd (BKL для устройств берёт VFS) */
static int syscall_is_fs(uint32_t nr)
{
    switch (nr)
    {
    case SYSCALL_TASK_CREATE:
    case SYSCALL_CHDIR:
    case SYSCALL_GETCWD:
    case SYSCALL_OPEN:
    case SYSCALL_CLOSE:
    case SYSCALL_READ:
    case SYSCALL_WRITE:
    case SYSCALL_LSEEK:
    case SYSCALL_IOCTL:
    case SYSCALL_READDIR:
    case SYSCALL_UNLINK:
    case SYSCALL_MKDIR:
    case SYSCALL_STAT:
    case SYSCALL_SET_ATTR:
    case SYSCALL_GET_ATTR:
        return 1;
    default:
        return 0;
    }
}

/* Кадр iretq из isr80; нужен fork и exec. */
uintptr_t syscall_handler(const struct syscall_regs *regs,
                          syscall_iret_frame_t *f)
{
    if (!regs || !f)
    {
        panic("SYSCALL_NULL_REGS", false, true);
    }

    /* Возврат через iretq в ring 3 с неканоническим RSP может дать #GP в
       ring 0. Такой кадр не отдаём пользователю — завершаем задачу. */
    if (syscall_frame_bad(f))
        user_bad_frame_exit();

    /* Syscall-путь не реентерабелен (консоль): вход в ядро сериализуется BKL,
     * вытеснение на время вызова запрещено. Файловые syscall'ы идут мимо BKL. */
    /* task_exit() и task_stop(self) не возвращаются и навсегда оставили бы BKL
     * занятым. У них свой g_sched_lock — выполняем до захвата BKL. */
    switch ((uint32_t)regs->nr)
    {
    case SYSCALL_TASK_EXIT:
        task_exit((int)regs->arg0);
        return 0;
    case SYSCALL_TASK_STOP:
        return (uintptr_t)task_stop((int)regs->arg0);
    case SYSCALL_WAIT_IRQ:
        /* до BKL: со спящим BKL остальные ядра встанут на спинлоке */
        task_kill_defer_begin();
        task_wait_irq();
        task_kill_defer_end();
        return 0;
    case SYSCALL_FORK:
        /* fork до BKL: mm_dup и ring_insert берут свои локи. */
        return (uintptr_t)task_fork((const uint64_t *)regs, f);

    case SYSCALL_WAIT:
    {
        /* wait спит (task_wait_irq), поэтому до BKL. */
        task_kill_defer_begin();
        int st = 0;
        long rc = task_wait((int)regs->arg0, &st);
        if (rc > 0 && regs->arg1)
        {
            if (copy_to_user((void *)(uintptr_t)regs->arg1, &st, sizeof(st)))
                rc = (long)SYS_ERR;
        }
        task_kill_defer_end();
        return (uintptr_t)rc;
    }

    case SYSCALL_EXEC:
        /* exec грузит файл через vfs_load, поэтому до BKL. */
        task_kill_defer_begin();
        {
            uintptr_t r = sys_exec(regs, f);
            task_kill_defer_end();
            return r;
        }

    case SYSCALL_POWER_OFF:
    case SYSCALL_REBOOT:
        /* fsd ждём до захвата BKL */
        task_kill_defer_begin();
        fs_shutdown();
        break;
    default:
        break;
    }

    uintptr_t result;
    if (syscall_is_fs((uint32_t)regs->nr))
    {
        task_kill_defer_begin();
        result = syscall_dispatch(regs, f);
        task_kill_defer_end();
        return result;
    }

    unsigned long bkl_flags = bkl_lock_irqsave();
    result = syscall_dispatch(regs, f);
    bkl_unlock_irqrestore(bkl_flags);
    return result;
}


static uintptr_t sys_exec(const struct syscall_regs *regs,
                          syscall_iret_frame_t *f)
{
    char cmd[1024];

    if (!f || !regs->arg0)
        return SYS_ERR;

    if (strncpy_from_user(cmd, (const char *)(uintptr_t)regs->arg0,
                          sizeof(cmd)) < 0)
        return SYS_ERR;

    char *argv[MAX_ARGC];
    char *save = NULL;
    int argc = 0;
    for (char *arg = strtok_r(cmd, " ", &save); arg && argc < MAX_ARGC;
         arg = strtok_r(NULL, " ", &save))
        argv[argc++] = arg;
    if (argc == 0)
        return SYS_ERR;

    task_t *cur = get_current_task();
    if (!cur || !cur->mm)
        return SYS_ERR;

    size_t file_size = 0;
    void *file = load_program(argv[0], &file_size);
    if (!file || file_size == 0)
        return SYS_ERR;

    mm_t *mm_new = mm_create();
    if (!mm_new)
    {
        free(file);
        return SYS_ERR;
    }

    elf_mm_image_t img;
    int rc = elf_load_into_mm(mm_new, file, file_size, &img);
    if (rc != ELF_LOAD_OK)
    {
        mm_unref(mm_new);
        free(file);
        return SYS_ERR;
    }

    elf_stack_t stk;
    rc = elf_load_stack(mm_new, argv, argc, &stk);
    if (rc != ELF_LOAD_OK)
    {
        mm_unref(mm_new);
        free(file);
        return SYS_ERR;
    }

    mm_new->brk_start = img.brk_start;
    mm_new->brk_end = img.brk_start;
    mm_new->mmap_base = MMAP_BASE_DEFAULT;

    free(file);

    if (task_exec_replace(mm_new, img.entry, stk.initial_sp, argc, stk.argv_va,
                          (struct syscall_regs *)regs, f) != 0)
    {
        mm_unref(mm_new);
        return SYS_ERR;
    }

    return 0;
}

static uintptr_t syscall_dispatch(const struct syscall_regs *regs,
                                  syscall_iret_frame_t *f)
{
    (void)f;
    switch ((uint32_t)regs->nr)
    {
    case SYSCALL_MALLOC:
    {

        task_t *cur = get_current_task();
        mm_t *mm = task_mm(cur);
        if (!mm || !task_pt_root(cur))
            return 0;
        return (uintptr_t)sys_malloc_vma(mm, (uint64_t)regs->arg0);
    }

    case SYSCALL_FREE:
    {
        task_t *cur = get_current_task();
        mm_t *mm = task_mm(cur);
        if (mm && (uint64_t)regs->arg0)
            (void)sys_free_vma(mm, (uint64_t)regs->arg0);
        return 0;
    }

    case SYSCALL_REALLOC:
    {
        task_t *cur = get_current_task();
        mm_t *mm = task_mm(cur);
        if (!mm || !task_pt_root(cur))
            return 0;
        return (uintptr_t)sys_realloc_vma(mm, (uint64_t)regs->arg0,
                                          (uint64_t)regs->arg1);
    }


    case SYSCALL_BRK:

        return (uintptr_t)sys_brk(task_mm(get_current_task()), (uint64_t)regs->arg0);

    case SYSCALL_MMAP:

        return (uintptr_t)sys_mmap(task_mm(get_current_task()),
                                   (uint64_t)regs->arg0, (uint64_t)regs->arg1,
                                   (uint64_t)regs->arg2);

    case SYSCALL_MUNMAP:

        return (uintptr_t)sys_munmap(task_mm(get_current_task()),
                                     (uint64_t)regs->arg0, (uint64_t)regs->arg1);

    case SYSCALL_MPROTECT:

        return (uintptr_t)sys_mprotect(task_mm(get_current_task()),
                                       (uint64_t)regs->arg0, (uint64_t)regs->arg1,
                                       (uint64_t)regs->arg2);

    case SYSCALL_MM_INFO:
    {
        if (regs->arg0)
        {
            mm_info_t st;
            memset(&st, 0, sizeof(st)); /* байты выравнивания уходят в ring 3 */
            if (mm_get_info(task_mm(get_current_task()), &st) != 0)
                return SYS_ERR;
            if (copy_to_user((void *)(uintptr_t)regs->arg0, &st, sizeof(st)))
                return SYS_ERR;
        }
        return 0;
    }


    case SYSCALL_KMALLOC_STATS:
        if (regs->arg0)
        {
            kmalloc_stats_t st;
            memset(&st, 0, sizeof(st));
            get_kmalloc_stats(&st);
            if (copy_to_user((void *)(uintptr_t)regs->arg0, &st, sizeof(st)))
                return SYS_ERR;
        }
        return 0;

    case SYSCALL_PMM_STATS:
        if (regs->arg0)
        {
            pmm_stats_t st;
            memset(&st, 0, sizeof(st));
            pmm_get_public_stats(&st);
            if (copy_to_user((void *)(uintptr_t)regs->arg0, &st, sizeof(st)))
                return SYS_ERR;
        }
        return 0;

    case SYSCALL_POWER_OFF:
        power_off();
        return 0;

    case SYSCALL_REBOOT:
        reboot_system();
        return 0;

    case SYSCALL_TASK_CREATE:
    {
        char path[PATH_MAX_K];
        if (!upath_copy(regs->arg0, path, sizeof(path)))
            return SYS_ERR;
        return load_and_run_program(path);
    }

    case SYSCALL_TASK_LIST:
    {
        size_t max = (size_t)regs->arg1;
        if (max > 256)
            max = 256;
        if (!regs->arg0 || max == 0)
            return 0;

        size_t bytes = max * sizeof(task_info_t);
        task_info_t *buf = malloc(bytes);
        if (!buf)
            return SYS_ERR;
        memset(buf, 0, bytes);

        int n = task_list(buf, max);
        int rc = copy_to_user((void *)(uintptr_t)regs->arg0, buf,
                              (size_t)n * sizeof(task_info_t))
                     ? SYS_ERR
                     : (uintptr_t)n;
        free(buf);
        return (uintptr_t)rc;
    }

    case SYSCALL_TASK_STOP:
        return (uintptr_t)task_stop((int)regs->arg0);


    case SYSCALL_PROC_LIST:
    {
        size_t max = (size_t)regs->arg1;
        if (max > 256)
            max = 256;
        if (!regs->arg0 || max == 0)
            return 0;

        proc_info_t *buf = malloc(max * sizeof(proc_info_t));
        if (!buf)
            return SYS_ERR;

        memset(buf, 0, max * sizeof(proc_info_t));

        int n = task_proc_list(buf, max);
        uintptr_t rc = copy_to_user((void *)(uintptr_t)regs->arg0, buf,
                                    (size_t)n * sizeof(proc_info_t))
                           ? SYS_ERR
                           : (uintptr_t)n;
        free(buf);
        return rc;
    }

    case SYSCALL_VMA_LIST:
    {

        int pid = (int)regs->arg0;
        size_t max = (size_t)regs->arg2;
        if (max > 256)
            max = 256;
        if (!regs->arg1 || max == 0)
            return 0;

        vma_info_t *buf = malloc(max * sizeof(vma_info_t));
        if (!buf)
            return SYS_ERR;

        memset(buf, 0, max * sizeof(vma_info_t));

        int n = task_vma_snapshot(pid, buf, max);
        if (n < 0)
        {
            free(buf);
            return SYS_ERR;
        }
        uintptr_t rc = copy_to_user((void *)(uintptr_t)regs->arg1, buf,
                                    (size_t)n * sizeof(vma_info_t))
                           ? SYS_ERR
                           : (uintptr_t)n;
        free(buf);
        return rc;
    }

    case SYSCALL_REAP_ZOMBIES:
        reap_zombies();
        return 0;

    case SYSCALL_TASK_EXIT:
        task_exit((int)regs->arg0);
        return 0;

    case SYSCALL_TASK_IS_ALIVE:
        return task_is_alive((int)regs->arg0);

    case SYSCALL_SET_FOREGROUND:
        task_set_foreground((int)regs->arg0);
        return 0;

    case THROW_AN_EXCEPTION:
    {
        char s[KPRINT_BUFFER_SIZE];
        if (strncpy_from_user(s, (const char *)(uintptr_t)regs->arg1, sizeof(s)) < 0)
            return SYS_ERR;
        return kprint((uint8_t)regs->arg0, "%s", s);
    }

    case SYSCALL_GFX_DRAW_POINT:
        video_draw_point((uint32_t)regs->arg0, (uint32_t)regs->arg1, (uint32_t)regs->arg2);
        return 0;

    case SYSCALL_GFX_DRAW_LINE:
        video_draw_line(gfx_coord(regs->arg0), gfx_coord(regs->arg1), gfx_coord(regs->arg2),
                        gfx_coord(regs->arg3), (uint32_t)regs->arg4);
        return 0;

    case SYSCALL_GFX_DRAW_CIRCLE:
        video_draw_circle(gfx_coord(regs->arg0), gfx_coord(regs->arg1),
                          gfx_coord(regs->arg2), (uint32_t)regs->arg3);
        return 0;

    case SYSCALL_GFX_FILL_CIRCLE:
        video_fill_circle(gfx_coord(regs->arg0), gfx_coord(regs->arg1),
                          gfx_coord(regs->arg2), (uint32_t)regs->arg3);
        return 0;

    case SYSCALL_GFX_DRAW_RECT:
        video_draw_rect(gfx_coord(regs->arg0), gfx_coord(regs->arg1), gfx_coord(regs->arg2),
                        gfx_coord(regs->arg3), (uint32_t)regs->arg4);
        return 0;

    case SYSCALL_GFX_FILL_RECT:
        video_fill_rect(gfx_coord(regs->arg0), gfx_coord(regs->arg1), gfx_coord(regs->arg2),
                        gfx_coord(regs->arg3), (uint32_t)regs->arg4);
        return 0;

    case SYSCALL_GFX_CLEAR:
        video_clear((uint32_t)regs->arg0);
        return 0;

    case SYSCALL_CHDIR:
    {
        char p[PATH_MAX_K];
        if (!upath_copy(regs->arg0, p, sizeof(p)))
            return VFS_ERR_INVAL;
        return vfs_chdir(p);
    }

    case SYSCALL_GETCWD:
    {
        /* vfs_getcwd() пишет в буфер ядра, затем copy_to_user. */
        char p[PATH_MAX_K];
        size_t size = (size_t)regs->arg1;
        if (size > sizeof(p))
            size = sizeof(p);
        if (size == 0)
            return VFS_ERR_INVAL;
        int n = vfs_getcwd(p, size);
        if (n < 0)
            return n;
        return copy_to_user((void *)(uintptr_t)regs->arg0, p, (size_t)n + 1)
                   ? VFS_ERR_INVAL
                   : n;
    }

    case SYSCALL_OPEN:
    {
        char p[PATH_MAX_K];
        if (!upath_copy(regs->arg0, p, sizeof(p)))
            return VFS_ERR_INVAL;
        return vfs_open(p, (int)regs->arg1);
    }

    case SYSCALL_CLOSE:
        return vfs_close((int)regs->arg0);

    case SYSCALL_READ:
        return user_read_chunks((int)regs->arg0, regs->arg1, (size_t)regs->arg2);

    case SYSCALL_WRITE:
        return user_write_chunks((int)regs->arg0, regs->arg1, (size_t)regs->arg2);

    case SYSCALL_LSEEK:
        return vfs_lseek((int)regs->arg0, (long)regs->arg1, (int)regs->arg2);

    case SYSCALL_IOCTL:
        return vfs_ioctl((int)regs->arg0, (uint32_t)regs->arg1, regs->arg2);

    case SYSCALL_READDIR:
    {
        /* vfs_readdir() пишет в структуру ядра, затем copy_to_user. */
        vfs_dirent_t d;
        int rc = vfs_readdir((int)regs->arg0, &d);
        if (rc <= 0)
            return rc;
        return copy_to_user((void *)(uintptr_t)regs->arg1, &d, sizeof(d))
                   ? VFS_ERR_INVAL
                   : rc;
    }

    case SYSCALL_UNLINK:
    {
        char p[PATH_MAX_K];
        if (!upath_copy(regs->arg0, p, sizeof(p)))
            return VFS_ERR_INVAL;
        return vfs_unlink(p);
    }

    case SYSCALL_MKDIR:
    {
        char p[PATH_MAX_K];
        if (!upath_copy(regs->arg0, p, sizeof(p)))
            return VFS_ERR_INVAL;
        return vfs_mkdir(p);
    }

    case SYSCALL_STAT:
    {
        /* vfs_stat() пишет в структуру ядра, затем copy_to_user. */
        char p[PATH_MAX_K];
        if (!upath_copy(regs->arg0, p, sizeof(p)))
            return VFS_ERR_INVAL;
        vfs_stat_t st;
        memset(&st, 0, sizeof(st));
        int rc = vfs_stat(p, &st);
        if (rc != VFS_OK)
            return rc;
        return copy_to_user((void *)(uintptr_t)regs->arg1, &st, sizeof(st))
                   ? VFS_ERR_INVAL
                   : VFS_OK;
    }

    case SYSCALL_SET_ATTR:
    {
        char p[PATH_MAX_K];
        if (!upath_copy(regs->arg0, p, sizeof(p)))
            return VFS_ERR_INVAL;
        uint32_t attr = (uint32_t)regs->arg1;
        uint32_t mask = (uint32_t)regs->arg2;
        if (attr > 0xFFu || mask > 0xFFu)
            return VFS_ERR_INVAL;
        return vfs_setattr(p, (uint8_t)attr, (uint8_t)mask);
    }

    case SYSCALL_GET_ATTR:
    {
        char p[PATH_MAX_K];
        if (!upath_copy(regs->arg0, p, sizeof(p)))
            return VFS_ERR_INVAL;
        if (!regs->arg1)
            return VFS_ERR_INVAL;
        uint8_t attr = 0;
        int rc = vfs_getattr(p, &attr);
        if (rc != VFS_OK)
            return rc;
        return copy_to_user((void *)(uintptr_t)regs->arg1, &attr, sizeof(attr))
                   ? VFS_ERR_INVAL
                   : VFS_OK;
    }

    case SYSCALL_GETPID:
        return (uintptr_t)get_current_task()->pid;

    default:
        /* номер приходит из ring-3: это ошибка программы, а не ядра */
        return SYS_ERR;
    }
}