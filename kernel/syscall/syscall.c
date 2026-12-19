// syscall.c
#include "syscall.h"
#include "mm/malloc/malloc.h"
#include "kernel/sched/multitask/multitask.h"
#include "mm/paging/paging.h"
#include "kernel/time/timer.h"
#include "kernel/power/power.h"
#include "fs/vfs/vfs.h"
#include "fs/fat16/fs.h"
#include "lib/graphics/formatting/formatting.h"
#include "drivers/video/video.h"
#include "kernel/panic/panic.h"
#include "kernel/loader/elf_loader.h"
#include "mm/uaccess/uaccess.h"

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include <asm/cpu.h>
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

    /* Разобрать ELF; 2048 байт в хвосте образа — место под argv */
    elf_image_t image;
    int elf_rc = elf_load_image(file, file_size, 2048, &image);
    free(file);
    if (elf_rc != ELF_LOAD_OK)
        return 0;

    char *area = (char *)image.image_base + image.segments_end;
    size_t area_size = image.image_size - image.segments_end;
    size_t used = (argc + 1) * sizeof(char *);
    char **user_argv = (char **)area;

    for (int i = 0; i < argc; ++i)
    {
        size_t len = strlen(argv[i]) + 1;
        if (used + len > area_size)
        {
            free(image.image_base);
            return 0;
        }
        user_argv[i] = memcpy(area + used, argv[i], len);
        used += (len + 7) & ~(size_t)7;
    }
    user_argv[argc] = NULL;

    const char *slash = strrchr(argv[0], '/');
    uint64_t pid = utask_create((void (*)(void))(uintptr_t)image.entry, 0,
                                image.image_base, image.image_size,
                                argc, (uintptr_t)user_argv, slash ? slash + 1 : argv[0],
                                image.regions, image.nregions);
    if (pid == 0)
        free(image.image_base);
    return pid;
}

struct syscall_regs
{
    uint64_t rax;
    uint64_t rdi;
    uint64_t rsi;
    uint64_t rdx;
    uint64_t r10;
    uint64_t r8;
    uint64_t r9;
};

/* Все адреса из ring-3 проверяются до использования: диапазон целиком в
   user-страницах текущей задачи (user_range_ok), строки — с '\0' в пределах лимита. */
#define SYS_ERR ((uintptr_t)-1)
#define USER_PATH_MAX 4096

static int uptr_ok(const void *p, size_t n)
{
    return user_range_ok_current((uint64_t)(uintptr_t)p, n);
}

/* буфер, в который ядро пишет по указателю из ring-3 */
static int uptr_w_ok(const void *p, size_t n)
{
    return user_range_ok_current_write((uint64_t)(uintptr_t)p, n);
}

static int ustr_ok(const char *s, size_t cap)
{
    return user_str_len(s, cap) >= 0;
}

#define UPTR(reg) ((void *)(uintptr_t)(reg))

/* Путь из ring-3; NULL, если указатель плохой (VFS вернёт VFS_ERR_INVAL) */
static const char *upath(uint64_t reg)
{
    return ustr_ok(UPTR(reg), USER_PATH_MAX) ? UPTR(reg) : NULL;
}

static size_t user_block_pages(size_t bytes)
{
    if (bytes == 0 || bytes > SIZE_MAX - (HEAP_PAGE_SIZE - 1))
        return 0;
    return (bytes + (HEAP_PAGE_SIZE - 1)) / HEAP_PAGE_SIZE;
}

/* Размер блока, если ptr — живой блок кучи, целиком лежащий в user-страницах
   задачи и не являющийся её образом/стеком; иначе 0. */
static size_t user_heap_block_size(task_t *cur, void *ptr)
{
    if (!cur || !cur->page_table || ptr == cur->user_mem || ptr == cur->user_stack)
        return 0;

    size_t size = malloc_checked_size(ptr);
    if (size == 0 || !user_range_ok(cur->page_table, (uint64_t)(uintptr_t)ptr, size))
        return 0;
    return size;
}

/* Освободить блок, выданный задаче SYSCALL_MALLOC. Только блоки из таблицы задачи. */
static void user_free_block(task_t *cur, void *ptr)
{
    user_alloc_t *ua = user_alloc_find(cur, ptr);
    if (!ua)
        return; /* не наш блок — игнорируем */

    size_t size = ua->size;
    int sane = (user_heap_block_size(cur, ptr) == size);

    ua->ptr = NULL;
    ua->size = 0;
    user_pages_release(cur, ptr, size);

    if (sane)
        free(ptr);
}

static uintptr_t syscall_dispatch(const struct syscall_regs *regs);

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
        return 1;
    default:
        return 0;
    }
}

uintptr_t syscall_handler(const struct syscall_regs *regs)
{
    if (!regs)
    {
        panic("SYSCALL_NULL_REGS", false, true);
    }

    /* Syscall-путь не реентерабелен (консоль): вход в ядро сериализуется BKL,
     * вытеснение на время вызова запрещено. Файловые syscall'ы идут мимо BKL. */
    /* task_exit() и task_stop(self) не возвращаются и навсегда оставили бы BKL
     * занятым. У них свой g_sched_lock — выполняем до захвата BKL. */
    switch ((uint32_t)regs->rax)
    {
    case SYSCALL_TASK_EXIT:
        task_exit((int)regs->rdi);
        return 0;
    case SYSCALL_TASK_STOP:
        return (uintptr_t)task_stop((int)regs->rdi);
    case SYSCALL_WAIT_IRQ:
        /* до BKL: со спящим BKL остальные ядра встанут на спинлоке */
        task_kill_defer_begin();
        task_wait_irq();
        task_kill_defer_end();
        return 0;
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
    if (syscall_is_fs((uint32_t)regs->rax))
    {
        task_kill_defer_begin();
        result = syscall_dispatch(regs);
        task_kill_defer_end();
        return result;
    }

    unsigned long bkl_flags = bkl_lock_irqsave();
    result = syscall_dispatch(regs);
    bkl_unlock_irqrestore(bkl_flags);
    return result;
}

static uintptr_t syscall_dispatch(const struct syscall_regs *regs)
{
    switch ((uint32_t)regs->rax)
    {
    case SYSCALL_MALLOC:
    {
        size_t sz = (size_t)regs->rdi;
        task_t *cur = get_current_task();
        if (!cur || !cur->page_table)
            return 0;

        size_t npages = user_block_pages(sz);
        if (npages == 0)
            return 0;

        /* слот резервируем до выделения */
        user_alloc_t *slot = user_alloc_slot(cur);
        if (!slot)
            return 0;

        void *ptr = malloc_pages(npages);
        if (!ptr)
            return 0;

        size_t actual = npages * HEAP_PAGE_SIZE;
        if (!paging_map_user_region_nx(cur->page_table, ptr, actual))
        {
            user_pages_release(cur, ptr, actual);
            free(ptr);
            return 0;
        }

        slot->ptr = ptr;
        slot->size = actual;
        return (uintptr_t)ptr;
    }

    case SYSCALL_FREE:
    {
        void *ptr = (void *)(uintptr_t)regs->rdi;
        if (ptr)
            user_free_block(get_current_task(), ptr);
        return 0;
    }

    case SYSCALL_REALLOC:
    {
        void *old_ptr = (void *)(uintptr_t)regs->rdi;
        size_t new_size = (size_t)regs->rsi;
        task_t *cur = get_current_task();

        if (!cur || !cur->page_table)
            return 0;

        if (new_size == 0)
        {
            if (old_ptr)
                user_free_block(cur, old_ptr);
            return 0;
        }

        size_t new_pages = user_block_pages(new_size);
        if (new_pages == 0)
            return 0;
        size_t new_actual = new_pages * HEAP_PAGE_SIZE;

        user_alloc_t *ua;
        size_t old_size = 0;

        if (old_ptr)
        {
            ua = user_alloc_find(cur, old_ptr);
            if (!ua)
                return 0; /* не наш блок */
            old_size = ua->size;
            if (user_heap_block_size(cur, old_ptr) != old_size)
                return 0;

            if (new_actual == old_size)
                return (uintptr_t)old_ptr;
        }
        else
        {
            ua = user_alloc_slot(cur);
            if (!ua)
                return 0;
        }

        /* пока новый блок не замаплен, старый остаётся валидным */
        void *new_ptr = malloc_pages(new_pages);
        if (!new_ptr)
            return 0;

        if (old_ptr)
            memcpy(new_ptr, old_ptr, old_size < new_actual ? old_size : new_actual);

        /* Сначала записываем новый блок */
        ua->ptr = new_ptr;
        ua->size = new_actual;

        if (!paging_map_user_region_nx(cur->page_table, new_ptr, new_actual))
        {
            ua->ptr = old_ptr;
            ua->size = old_size;
            user_pages_release(cur, new_ptr, new_actual);
            free(new_ptr);
            return 0;
        }

        if (old_ptr)
        {
            user_pages_release(cur, old_ptr, old_size);
            free(old_ptr);
        }

        return (uintptr_t)new_ptr;
    }

    case SYSCALL_KMALLOC_STATS:
        if (regs->rdi)
        {
            if (!uptr_w_ok((void *)(uintptr_t)regs->rdi, sizeof(kmalloc_stats_t)))
                return SYS_ERR;
            get_kmalloc_stats((void *)(uintptr_t)regs->rdi);
        }
        return 0;

    case SYSCALL_POWER_OFF:
        power_off();
        return 0;

    case SYSCALL_REBOOT:
        reboot_system();
        return 0;

    case SYSCALL_TASK_CREATE:
        if (!upath(regs->rdi))
            return SYS_ERR;
        return load_and_run_program(upath(regs->rdi));

    case SYSCALL_TASK_LIST:
    {
        size_t max = (size_t)regs->rsi;
        if (max > 256)
            max = 256;
        if (!regs->rdi || max == 0)
            return 0;
        if (!uptr_w_ok((void *)(uintptr_t)regs->rdi, max * sizeof(task_info_t)))
            return SYS_ERR;

        task_info_t *out = (task_info_t *)(uintptr_t)regs->rdi;

        return (uintptr_t)task_list(out, max);
    }

    case SYSCALL_TASK_STOP:
        return (uintptr_t)task_stop((int)regs->rdi);

    case SYSCALL_REAP_ZOMBIES:
        reap_zombies();
        return 0;

    case SYSCALL_TASK_EXIT:
        task_exit((int)regs->rdi);
        return 0;

    case SYSCALL_TASK_IS_ALIVE:
        return task_is_alive((int)regs->rdi);

    case SYSCALL_SET_FOREGROUND:
        task_set_foreground((int)regs->rdi);
        return 0;

    case THROW_AN_EXCEPTION:
        /* строка пользователя — данные, а не format string */
        if (!ustr_ok((const char *)(uintptr_t)regs->rsi, KPRINT_BUFFER_SIZE))
            return SYS_ERR;
        return kprint((uint8_t)regs->rdi, "%s", (const char *)(uintptr_t)regs->rsi);

    case SYSCALL_GFX_DRAW_POINT:
        video_draw_point((uint32_t)regs->rdi, (uint32_t)regs->rsi, (uint32_t)regs->rdx);
        return 0;

    case SYSCALL_GFX_DRAW_LINE:
        video_draw_line((uint32_t)regs->rdi, (uint32_t)regs->rsi, (uint32_t)regs->rdx,
                        (uint32_t)regs->r10, (uint32_t)regs->r8);
        return 0;

    case SYSCALL_GFX_DRAW_CIRCLE:
        video_draw_circle((uint32_t)regs->rdi, (uint32_t)regs->rsi,
                          (uint32_t)regs->rdx, (uint32_t)regs->r10);
        return 0;

    case SYSCALL_GFX_FILL_CIRCLE:
        video_fill_circle((uint32_t)regs->rdi, (uint32_t)regs->rsi,
                          (uint32_t)regs->rdx, (uint32_t)regs->r10);
        return 0;

    case SYSCALL_GFX_DRAW_RECT:
        video_draw_rect((uint32_t)regs->rdi, (uint32_t)regs->rsi, (uint32_t)regs->rdx,
                        (uint32_t)regs->r10, (uint32_t)regs->r8);
        return 0;

    case SYSCALL_GFX_FILL_RECT:
        video_fill_rect((uint32_t)regs->rdi, (uint32_t)regs->rsi, (uint32_t)regs->rdx,
                        (uint32_t)regs->r10, (uint32_t)regs->r8);
        return 0;

    case SYSCALL_GFX_CLEAR:
        video_clear((uint32_t)regs->rdi);
        return 0;

    case SYSCALL_CHDIR:
        return vfs_chdir(upath(regs->rdi));

    case SYSCALL_GETCWD:
        if (!uptr_w_ok(UPTR(regs->rdi), regs->rsi))
            return SYS_ERR;
        return vfs_getcwd(UPTR(regs->rdi), regs->rsi);

    case SYSCALL_OPEN:
        return vfs_open(upath(regs->rdi), (int)regs->rsi);

    case SYSCALL_CLOSE:
        return vfs_close((int)regs->rdi);

    case SYSCALL_READ:
        if (regs->rdx && !uptr_w_ok(UPTR(regs->rsi), regs->rdx))
            return VFS_ERR_INVAL;
        return vfs_read((int)regs->rdi, UPTR(regs->rsi), regs->rdx);

    case SYSCALL_WRITE:
        if (regs->rdx && !uptr_ok(UPTR(regs->rsi), regs->rdx))
            return VFS_ERR_INVAL;
        return vfs_write((int)regs->rdi, UPTR(regs->rsi), regs->rdx);

    case SYSCALL_LSEEK:
        return vfs_lseek((int)regs->rdi, (long)regs->rsi, (int)regs->rdx);

    case SYSCALL_IOCTL:
        return vfs_ioctl((int)regs->rdi, (uint32_t)regs->rsi, regs->rdx);

    case SYSCALL_READDIR:
        if (!uptr_w_ok(UPTR(regs->rsi), sizeof(vfs_dirent_t)))
            return VFS_ERR_INVAL;
        return vfs_readdir((int)regs->rdi, UPTR(regs->rsi));

    case SYSCALL_UNLINK:
        return vfs_unlink(upath(regs->rdi));

    case SYSCALL_MKDIR:
        return vfs_mkdir(upath(regs->rdi));

    case SYSCALL_STAT:
        if (!uptr_w_ok(UPTR(regs->rsi), sizeof(vfs_stat_t)))
            return VFS_ERR_INVAL;
        return vfs_stat(upath(regs->rdi), UPTR(regs->rsi));

    default:
        panic("UNKNOWN_SYSCALL", false, true);
        return (uintptr_t)-1;
    }
}