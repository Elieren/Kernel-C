// syscall.c
#include "syscall.h"
#include "mm/paging/paging.h"
#include "kernel/time/timer.h"
#include "kernel/power/power.h"
#include "drivers/input/keyboard/keyboard.h"
#include "fs/fat16/fs.h"
#include "kernel/time/clock/clock.h"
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

extern volatile uint32_t seconds;

#define MAX_PATH_DIRS 16

static int resolve_dir_path(const char *path, uint32_t start_idx, int *out_idx)
{
    if (!path || path[0] == '\0')
        return FS_ERR_INVALID_ARG;

    uint32_t idx = start_idx;
    const char *p = path;

    if (p[0] == '/')
    {
        idx = FS_ROOT_IDX;
        while (*p == '/')
            p++;
    }

    while (*p)
    {
        char comp[FS_NAME_MAX + 1];
        size_t i = 0;
        while (p[i] && p[i] != '/')
        {
            if (i >= FS_NAME_MAX)
                return FS_ERR_INVALID_ARG;
            comp[i] = p[i];
            i++;
        }
        comp[i] = '\0';

        p += i;
        while (*p == '/')
            p++;

        fs_entry_t entry;
        int found = fs_find_in_dir(comp, NULL, (int)idx, &entry);
        if (found < 0)
            return found;
        if (!entry.is_dir)
            return FS_ERR_NOT_DIR;

        idx = (uint32_t)found;
    }

    *out_idx = (int)idx;
    return FS_OK;
}

static int get_path_dirs(int *out_dirs, int max_dirs)
{
    int n = 0;

    int boot_idx = fs_find_in_dir("boot_d", NULL, FS_ROOT_IDX, NULL);

    fs_entry_t entry;
    int path_idx = (boot_idx >= 0)
                       ? fs_find_in_dir("path", "rc", boot_idx, &entry)
                       : -1;

    if (path_idx < 0 || entry.size == 0)
    {
        // нет /boot_d/path.rc — поведение по умолчанию: только /bin
        int bin_idx = fs_find_in_dir("bin", NULL, FS_ROOT_IDX, NULL);
        if (bin_idx < 0)
            return 0;
        out_dirs[n++] = bin_idx;
        return n;
    }

    char *buf = (char *)malloc(entry.size + 1);
    if (!buf)
        return 0;

    if (fs_read_file_in_dir("path", "rc", boot_idx, buf, entry.size, NULL) != 0)
    {
        free(buf);
        return 0;
    }
    buf[entry.size] = '\0';

    char *saveptr = NULL;
    char *token = strtok_r(buf, ";", &saveptr);
    while (token && n < max_dirs)
    {
        while (*token == ' ' || *token == '\t' || *token == '\r' || *token == '\n')
            token++;

        size_t len = strlen(token);
        while (len > 0 && (token[len - 1] == ' ' || token[len - 1] == '\t' ||
                           token[len - 1] == '\r' || token[len - 1] == '\n'))
            token[--len] = '\0';

        if (*token != '\0' && *token != '#')
        {
            int dir_idx;
            if (resolve_dir_path(token, (uint32_t)FS_ROOT_IDX, &dir_idx) == FS_OK)
                out_dirs[n++] = dir_idx;
        }

        token = strtok_r(NULL, ";", &saveptr);
    }

    free(buf);

    if (n == 0)
    {
        // path.rc есть, но ни один каталог не разрешился — fallback на /bin
        int bin_idx = fs_find_in_dir("bin", NULL, FS_ROOT_IDX, NULL);
        if (bin_idx >= 0)
            out_dirs[n++] = bin_idx;
    }

    return n;
}

static int split_name_ext(const char *fullname,
                          char *name_out, size_t name_out_sz,
                          char *ext_out, size_t ext_out_sz)
{
    if (!fullname || !name_out || !ext_out || name_out_sz == 0 || ext_out_sz == 0)
        return FS_ERR_INVALID_ARG;

    // Ищем последнее вхождение символа '.'
    const char *dot = strrchr(fullname, '.');

    if (dot && dot > fullname)
    {
        // Вычисляем длину имени (разница указателей) и расширения
        size_t nlen = (size_t)(dot - fullname);
        size_t elen = strlen(dot + 1);

        if (nlen >= name_out_sz || elen >= ext_out_sz)
            return FS_ERR_INVALID_ARG;

        memcpy(name_out, fullname, nlen);
        name_out[nlen] = '\0';

        memcpy(ext_out, dot + 1, elen);
        ext_out[elen] = '\0';
    }
    else
    {
        size_t len = strlen(fullname);
        if (len >= name_out_sz)
            return FS_ERR_INVALID_ARG;

        memcpy(name_out, fullname, len);
        name_out[len] = '\0';
        ext_out[0] = '\0';
    }

    return FS_OK;
}

static int resolve_program_path(const char *path,
                                uint32_t cwd_idx,
                                int *out_dir_idx,
                                char *name_out, size_t name_out_sz,
                                char *ext_out, size_t ext_out_sz)
{
    if (!path || path[0] == '\0')
        return FS_ERR_INVALID_ARG;

    uint32_t idx = cwd_idx;
    const char *p = path;

    if (p[0] == '/')
    {
        idx = FS_ROOT_IDX;
        while (*p == '/')
            p++;
    }

    if (*p == '\0')
        return FS_ERR_INVALID_ARG; // путь указывает на каталог, а не на файл

    char comp[FS_NAME_MAX + 1];

    for (;;)
    {
        size_t i = 0;
        while (p[i] && p[i] != '/')
        {
            if (i >= FS_NAME_MAX)
                return FS_ERR_INVALID_ARG;
            comp[i] = p[i];
            i++;
        }
        comp[i] = '\0';

        const char *rest = p + i;
        while (*rest == '/')
            rest++;

        if (*rest == '\0')
        {
            int rc = split_name_ext(comp, name_out, name_out_sz, ext_out, ext_out_sz);
            if (rc != FS_OK)
                return rc;

            *out_dir_idx = (int)idx;
            return FS_OK;
        }

        fs_entry_t entry;
        int found = fs_find_in_dir(comp, NULL, (int)idx, &entry);
        if (found < 0)
            return found;
        if (!entry.is_dir)
            return FS_ERR_NOT_DIR;

        idx = (uint32_t)found;
        p = rest;
    }
}

uint64_t load_and_run_program(const char *str)
{
    if (!str || str[0] == '\0')
        return -1;

// Токенизация cmdline
#define MAX_ARGC 64
    char tmp_cmd[1024];
    size_t cmdlen = strlen(str);
    if (cmdlen >= sizeof(tmp_cmd))
        cmdlen = sizeof(tmp_cmd) - 1;
    memcpy(tmp_cmd, str, cmdlen);
    tmp_cmd[cmdlen] = '\0';

    char *argv_storage[MAX_ARGC];
    int argc = 0;
    char *p = tmp_cmd;
    while (*p && argc < MAX_ARGC)
    {
        while (*p == ' ')
            p++;
        if (*p == '\0')
            break;
        argv_storage[argc++] = p;
        while (*p && *p != ' ')
            p++;
        if (*p == '\0')
            break;
        *p = '\0';
        p++;
    }

    if (argc == 0)
        return -1;
    const char *progname = argv_storage[0];

    // 1. Разрешить путь программы в (каталог, имя, расширение)
    int dir_idx;
    char fname[FS_NAME_MAX];
    char fext[FS_EXT_MAX];

    if (!strchr(progname, '/'))
    {
        // Голое имя (без '/') — ищем по PATH из /boot_d/path.rc
        int path_dirs[MAX_PATH_DIRS];
        int npaths = get_path_dirs(path_dirs, MAX_PATH_DIRS);
        if (npaths == 0)
            return 0;

        // Разбиваем progname на имя и расширение (по последней точке)
        if (split_name_ext(progname, fname, sizeof(fname), fext, sizeof(fext)) != FS_OK)
            return 0; // имя команды не помещается в буфер FS_NAME_MAX/FS_EXT_MAX

        dir_idx = -1;
        for (int i = 0; i < npaths; ++i)
        {
            fs_entry_t probe;
            // Ищем с фактическими fname и fext (пустое расширение допустимо)
            if (fs_find_in_dir(fname, fext, path_dirs[i], &probe) >= 0 && !probe.is_dir)
            {
                dir_idx = path_dirs[i];
                break;
            }
        }
        if (dir_idx < 0)
            return 0; // команда не найдена ни в одном каталоге PATH
    }
    else
    {
        // Путь содержит '/': абсолютный ("/..."), относительный ("./...", "../...", "a/b...")
        task_t *cur = get_current_task();
        uint32_t cwd_idx = cur ? cur->cwd_idx : (uint32_t)FS_ROOT_IDX;

        int rc = resolve_program_path(progname, cwd_idx, &dir_idx,
                                      fname, sizeof(fname),
                                      fext, sizeof(fext));
        if (rc != FS_OK)
            return 0; // путь не найден или некорректен
    }

    // 2. Найти файл в разрешённом каталоге
    fs_entry_t entry;
    int file_idx = fs_find_in_dir(fname, fext, dir_idx, &entry);
    if (file_idx < 0)
        return 0; // файл не найден
    if (entry.is_dir)
        return 0; // это каталог, а не исполняемый файл
    if (entry.size == 0)
        return 0;

    // 3. Прочитать ELF-файл целиком во временный буфер
    void *file_buf = malloc(entry.size);
    if (!file_buf)
        return 0;

    if (fs_read_file_in_dir(fname, fext, dir_idx, file_buf, entry.size, NULL) != 0)
    {
        free(file_buf);
        return 0;
    }

    // 4. Разобрать ELF и загрузить его PT_LOAD-сегменты в новый буфер образа.
    elf_image_t image;
    int elf_rc = elf_load_image(file_buf, entry.size, 2048 /* место под argv/строки */, &image);
    free(file_buf);
    if (elf_rc != ELF_LOAD_OK)
        return 0; // битый/неподдерживаемый ELF — отказываемся запускать

    void *user_mem = image.image_base;
    size_t user_mem_size = image.image_size;

    // 5. Подготовить argv в свободном хвосте образа: разместим массив указателей и строки
    char *area = (char *)user_mem + image.segments_end;
    size_t area_size = user_mem_size - image.segments_end;
    size_t used = 0;

    size_t ptrs_size = (argc + 1) * sizeof(char *);
    if (used + ptrs_size > area_size)
    {
        free(user_mem);
        return 0;
    }
    char **argv_user = (char **)(area + used);
    used += ptrs_size;

    for (int i = 0; i < argc; ++i)
    {
        size_t len = strlen(argv_storage[i]) + 1;
        if (used + len > area_size)
        {
            free(user_mem);
            return 0;
        }
        char *dst = area + used;
        memcpy(dst, argv_storage[i], len);
        argv_user[i] = dst;
        used += len;
        /* Выравнивание на 8 байт */
        size_t pad = (8 - (used & 7)) & 7;
        if (pad && (used + pad <= area_size))
            used += pad;
    }
    argv_user[argc] = NULL;

    uintptr_t argv_user_ptr = (uintptr_t)argv_user;

    // 6. Создать задачу: точка входа — настоящий e_entry из ELF, а не начало буфера
    uint64_t pid = utask_create((void (*)(void))(uintptr_t)image.entry, 0, user_mem, user_mem_size, argc, argv_user_ptr, progname,
                                image.regions, image.nregions);
    if (pid == 0)
    {
        free(user_mem);
        return 0;
    }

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
#define USER_PRINT_MAX (1u << 20)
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

uintptr_t syscall_handler(const struct syscall_regs *regs)
{
    if (!regs)
    {
        panic("SYSCALL_NULL_REGS", false, true);
    }

    /* Syscall-путь не реентерабелен (VFS, консоль): вход в ядро сериализуется
     * BKL, вытеснение на время вызова запрещено. */
    /* task_exit() и task_stop(self) не возвращаются и навсегда оставили бы BKL
     * занятым. У них свой g_sched_lock — выполняем до захвата BKL. */
    switch ((uint32_t)regs->rax)
    {
    case SYSCALL_TASK_EXIT:
        task_exit((int)regs->rdi);
        return 0;
    case SYSCALL_TASK_STOP:
        return (uintptr_t)task_stop((int)regs->rdi);
    default:
        break;
    }

    uintptr_t result;
    unsigned long bkl_flags = bkl_lock_irqsave();
    result = syscall_dispatch(regs);
    bkl_unlock_irqrestore(bkl_flags);
    return result;
}

static uintptr_t syscall_dispatch(const struct syscall_regs *regs)
{
    switch ((uint32_t)regs->rax)
    {
    case SYSCALL_PRINT_CHAR_POSITION:
        video_print_char_position((char)regs->rdi, (uint32_t)regs->rsi,
                                  (uint32_t)regs->rdx, (uint32_t)regs->r10);
        return 0;

    case SYSCALL_PRINT_STRING_POSITION:
        if (!ustr_ok((const char *)(uintptr_t)regs->rdi, USER_PRINT_MAX))
            return SYS_ERR;
        video_print_string_position((const char *)(uintptr_t)regs->rdi,
                                    (uint32_t)regs->rsi, (uint32_t)regs->rdx,
                                    (uint32_t)regs->r10);
        return 0;

    case SYSCALL_PRINT_CHAR:
        video_print_char((char)regs->rdi, (uint32_t)regs->rsi);
        return 0;

    case SYSCALL_PRINT_STRING:
        if (!ustr_ok((const char *)(uintptr_t)regs->rdi, USER_PRINT_MAX))
            return SYS_ERR;
        video_print_string((const char *)(uintptr_t)regs->rdi, (uint32_t)regs->rsi);
        return 0;

    case SYSCALL_BACKSPACE:
        video_backspace();
        return 0;

    case SYSCALL_GET_TIME:
        if (regs->rdi && regs->rsi >= sizeof(ClockTime))
        {
            if (!uptr_w_ok((void *)(uintptr_t)regs->rdi, 3))
                return SYS_ERR;
            uint8_t *buf = (uint8_t *)(uintptr_t)regs->rdi;
            buf[0] = system_clock.hh;
            buf[1] = system_clock.mm;
            buf[2] = system_clock.ss;
        }
        return 0;

    case SYSCALL_GET_TIME_UP:
        return (uintptr_t)seconds;

    case SYSCALL_GET_DATE:
        if (regs->rdi && regs->rsi >= 4)
        {
            if (!uptr_w_ok((void *)(uintptr_t)regs->rdi, 4))
                return SYS_ERR;
            uint8_t *buf = (uint8_t *)(uintptr_t)regs->rdi;
            buf[0] = system_date.day;
            buf[1] = system_date.month;
            buf[2] = (uint8_t)(system_date.year & 0xFF);        // год, младший байт
            buf[3] = (uint8_t)((system_date.year >> 8) & 0xFF); // год, старший байт
        }
        return 0;

    case SYSCALL_CLEAN_SCREEN:
        video_clean_screen();
        return 0;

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

    case SYSCALL_GETCHAR:
    {
        int c = keyboard_getchar();
        return (uintptr_t)(c == -1 ? 0 : c);
    }

    case SYSCALL_SETPOSCURSOR:
        video_update_cursor((uint8_t)regs->rdi, (uint8_t)regs->rsi);
        return 0;

    case SYSCALL_POWER_OFF:
        power_off();
        return 0;

    case SYSCALL_REBOOT:
        reboot_system();
        return 0;

    case SYSCALL_TASK_CREATE:
        if (!ustr_ok((const char *)(uintptr_t)regs->rdi, USER_PATH_MAX))
            return SYS_ERR;
        return load_and_run_program((const char *)(uintptr_t)regs->rdi);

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
        if (!ustr_ok((const char *)(uintptr_t)regs->rdi, USER_PATH_MAX))
            return FS_ERR_INVALID_ARG;
        return (uintptr_t)sys_chdir((const char *)(uintptr_t)regs->rdi);

    case SYSCALL_GETCWD:
    {
        if (!regs->rdi || !uptr_w_ok((void *)(uintptr_t)regs->rdi, (size_t)regs->rsi))
            return SYS_ERR;
        int result = sys_getcwd((char *)(uintptr_t)regs->rdi, (size_t)regs->rsi);
        return (result == -1) ? (uintptr_t)-1 : (uintptr_t)result;
    }

    case SYSCALL_GET_CWD_IDX:
        if (!uptr_w_ok((void *)(uintptr_t)regs->rdi, sizeof(uint32_t)))
            return FS_ERR_INVALID_ARG;
        return (uintptr_t)sys_get_cwd_idx((uint32_t *)(uintptr_t)regs->rdi);

    case SYSCALL_FS_MKDIR:
        if (!ustr_ok((const char *)(uintptr_t)regs->rdi, FS_NAME_MAX))
            return FS_ERR_INVALID_ARG;
        return (uintptr_t)fs_mkdir((const char *)(uintptr_t)regs->rdi, (int)regs->rsi);

    case SYSCALL_FS_RMDIR:
        return (uintptr_t)fs_rmdir((int)regs->rdi);

    case SYSCALL_FS_CREATE_FILE:
        if (!ustr_ok((const char *)(uintptr_t)regs->rdi, FS_NAME_MAX) ||
            (regs->rsi && !ustr_ok((const char *)(uintptr_t)regs->rsi, FS_EXT_MAX)))
            return FS_ERR_INVALID_ARG;
        if (regs->r10 && !uptr_w_ok((void *)(uintptr_t)regs->r10, sizeof(uint16_t)))
            return FS_ERR_INVALID_ARG;
        return (uintptr_t)fs_create_file(
            (const char *)(uintptr_t)regs->rdi,
            (const char *)(uintptr_t)regs->rsi,
            (int)regs->rdx,
            (uint16_t *)(uintptr_t)regs->r10);

    case SYSCALL_FS_REMOVE_ENTRY:
        return (uintptr_t)fs_remove_entry((int)regs->rdi);

    case SYSCALL_FS_FIND_IN_DIR:
        if (!ustr_ok((const char *)(uintptr_t)regs->rdi, FS_NAME_MAX) ||
            (regs->rsi && !ustr_ok((const char *)(uintptr_t)regs->rsi, FS_EXT_MAX)))
            return FS_ERR_INVALID_ARG;
        if (regs->r10 && !uptr_w_ok((void *)(uintptr_t)regs->r10, sizeof(fs_entry_t)))
            return FS_ERR_INVALID_ARG;
        return (uintptr_t)fs_find_in_dir(
            (const char *)(uintptr_t)regs->rdi,
            (const char *)(uintptr_t)regs->rsi,
            (int)regs->rdx,
            (fs_entry_t *)(uintptr_t)regs->r10);

    case SYSCALL_FS_GET_ALL_IN_DIR:
    {
        int max = (int)regs->rsi;
        if (max > FS_MAX_ENTRIES)
            max = FS_MAX_ENTRIES;
        if (max > 0 && !uptr_w_ok((void *)(uintptr_t)regs->rdi, (size_t)max * sizeof(fs_entry_t)))
            return FS_ERR_INVALID_ARG;
        return (uintptr_t)fs_get_all_in_dir(
            (fs_entry_t *)(uintptr_t)regs->rdi,
            max,
            (int)regs->rdx);
    }

    case SYSCALL_FS_READ:
        if (!uptr_w_ok((void *)(uintptr_t)regs->rsi, (size_t)regs->rdx))
            return FS_ERR_INVALID_ARG;
        return (uintptr_t)fs_read(
            (uint16_t)regs->rdi,
            (void *)(uintptr_t)regs->rsi,
            (size_t)regs->rdx);

    case SYSCALL_FS_WRITE:
        if (!uptr_ok((const void *)(uintptr_t)regs->rsi, (size_t)regs->rdx))
            return FS_ERR_INVALID_ARG;
        return (uintptr_t)fs_write(
            (uint16_t)regs->rdi,
            (const void *)(uintptr_t)regs->rsi,
            (size_t)regs->rdx);

    case SYSCALL_FS_WRITE_FILE_IN_DIR:
        if (!ustr_ok((const char *)(uintptr_t)regs->rdi, FS_NAME_MAX) ||
            (regs->rsi && !ustr_ok((const char *)(uintptr_t)regs->rsi, FS_EXT_MAX)))
            return FS_ERR_INVALID_ARG;
        if (!uptr_ok((const void *)(uintptr_t)regs->r10, (size_t)regs->r8))
            return FS_ERR_INVALID_ARG;
        return (uintptr_t)fs_write_file_in_dir(
            (const char *)(uintptr_t)regs->rdi,
            (const char *)(uintptr_t)regs->rsi,
            (int)regs->rdx,
            (const void *)(uintptr_t)regs->r10,
            (size_t)regs->r8);

    case SYSCALL_FS_READ_FILE_IN_DIR:
        if (!ustr_ok((const char *)(uintptr_t)regs->rdi, FS_NAME_MAX) ||
            (regs->rsi && !ustr_ok((const char *)(uintptr_t)regs->rsi, FS_EXT_MAX)))
            return FS_ERR_INVALID_ARG;
        if (!uptr_w_ok((void *)(uintptr_t)regs->r10, (size_t)regs->r8) ||
            (regs->r9 && !uptr_w_ok((void *)(uintptr_t)regs->r9, sizeof(size_t))))
            return FS_ERR_INVALID_ARG;
        return (uintptr_t)fs_read_file_in_dir(
            (const char *)(uintptr_t)regs->rdi,
            (const char *)(uintptr_t)regs->rsi,
            (int)regs->rdx,
            (void *)(uintptr_t)regs->r10,
            (size_t)regs->r8,
            (size_t *)(uintptr_t)regs->r9);

    case SYSCALL_FS_UNCLAIM:
        return (uintptr_t)fs_unclaim((int)regs->rdi);

    default:
        panic("UNKNOWN_SYSCALL", false, true);
        return (uintptr_t)-1;
    }
}