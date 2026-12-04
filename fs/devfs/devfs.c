/* Символьные устройства в /dev. Каждое — просто свой набор vfs_ops. */
#include "fs/vfs/vfs.h"
#include "drivers/input/keyboard/keyboard.h"
#include "drivers/input/mouse/mouse.h"
#include <asm/cpu.h>
#include "drivers/video/video.h"
#include "kernel/time/clock/clock.h"
#include "lib/string/string.h"

#define CONSOLE_CHUNK 512

extern volatile uint32_t seconds;

/* read() устройств-структур: отдаёт начало структуры, если буфер меньше неё */
static long read_struct(void *buf, size_t size, const void *src, size_t len)
{
    if (size > len)
        size = len;
    memcpy(buf, src, size);
    return (long)size;
}

/* /dev/console, read(): размер текстовой сетки терминала */
static long console_read(vfs_file_t *f, void *buf, size_t size)
{
    (void)f;
    console_size_t grid;
    video_get_grid(&grid.cols, &grid.rows);
    return read_struct(buf, size, &grid, sizeof(grid));
}

/* /dev/keyboard: неблокирующее чтение, 0 — ввода пока нет */
static long keyboard_read(vfs_file_t *f, void *buf, size_t size)
{
    (void)f;
    char *out = buf;
    size_t n = 0;

    for (; n < size; n++)
    {
        char c = keyboard_getchar();
        if (c == (char)-1)
            break;
        out[n] = c;
    }
    return (long)n;
}

/* /dev/mouse: позиция, кнопки и события нажатия/отпускания с прошлого read() */
static long mouse_read(vfs_file_t *f, void *buf, size_t size)
{
    (void)f;
    mouse_state_t st;

    unsigned long flags = save_flags();
    local_irq_disable();
    mouse_get_state(&st);
    mouse_clear_events();
    restore_flags(flags);

    mouse_report_t r = {
        .x = st.x,
        .y = st.y,
        .buttons = (st.left_button ? MOUSE_LEFT : 0) | (st.right_button ? MOUSE_RIGHT : 0) |
                   (st.middle_button ? MOUSE_MIDDLE : 0),
        .pressed = (st.left_pressed ? MOUSE_LEFT : 0) | (st.right_pressed ? MOUSE_RIGHT : 0) |
                   (st.middle_pressed ? MOUSE_MIDDLE : 0),
        .released = (st.left_released ? MOUSE_LEFT : 0) | (st.right_released ? MOUSE_RIGHT : 0) |
                    (st.middle_released ? MOUSE_MIDDLE : 0),
    };
    return read_struct(buf, size, &r, sizeof(r));
}

/* Драйвер видео печатает строки с '\0' и перерисовывает экран на каждый
 * вызов, поэтому вывод идёт порциями. Позиционный write — одна порция. */
static long console_write(vfs_file_t *f, const void *buf, size_t size)
{
    const char *in = buf;
    char chunk[CONSOLE_CHUNK + 1];
    size_t done = 0;

    while (done < size)
    {
        size_t n = size - done < CONSOLE_CHUNK ? size - done : CONSOLE_CHUNK;
        for (size_t i = 0; i < n; i++)
            chunk[i] = in[done + i] ? in[done + i] : '.';
        chunk[n] = '\0';
        done += n;

        if (f->has_xy)
        {
            video_print_string_position(chunk, f->xy >> 16, f->xy & 0xFFFF, f->color);
            f->has_xy = 0;
            break;
        }
        video_print_string(chunk, f->color);
    }
    return (long)done;
}

static long console_ioctl(vfs_file_t *f, uint32_t cmd, uintptr_t arg)
{
    switch (cmd)
    {
    case TIOCSETCOLOR:
        f->color = (uint32_t)arg;
        break;
    case TIOCSETPOS:
        f->xy = (uint32_t)arg;
        f->has_xy = 1;
        break;
    case TIOCCLEAR:
        video_clean_screen();
        break;
    case TIOCBACKSPACE:
        video_backspace((uint32_t)arg);
        break;
    case TIOCSETCURSOR:
        video_update_cursor((arg >> 16) & 0xFF, arg & 0xFF);
        break;
    default:
        return VFS_ERR_NOSYS;
    }
    return VFS_OK;
}

/* /dev/null и /dev/zero */
static long null_read(vfs_file_t *f, void *buf, size_t size)
{
    (void)f, (void)buf, (void)size;
    return 0;
}

static long zero_read(vfs_file_t *f, void *buf, size_t size)
{
    (void)f;
    memset(buf, 0, size);
    return (long)size;
}

static long sink_write(vfs_file_t *f, const void *buf, size_t size)
{
    (void)f, (void)buf;
    return (long)size;
}

/* /dev/rtc */
static long rtc_read(vfs_file_t *f, void *buf, size_t size)
{
    (void)f;
    rtc_time_t now;
    memset(&now, 0, sizeof(now));
    now.hh = system_clock.hh;
    now.mm = system_clock.mm;
    now.ss = system_clock.ss;
    now.day = system_date.day;
    now.month = system_date.month;
    now.year = system_date.year;

    return read_struct(buf, size, &now, sizeof(now));
}

static long rtc_ioctl(vfs_file_t *f, uint32_t cmd, uintptr_t arg)
{
    (void)f, (void)arg;
    return cmd == RTC_GET_UPTIME ? (long)seconds : VFS_ERR_NOSYS;
}

static const struct
{
    const char *name;
    vfs_ops_t ops;
} devices[] = {
    {"console", {.read = console_read, .write = console_write, .ioctl = console_ioctl}},
    {"keyboard", {.read = keyboard_read}},
    {"mouse", {.read = mouse_read}},
    {"null", {.read = null_read, .write = sink_write}},
    {"zero", {.read = zero_read, .write = sink_write}},
    {"rtc", {.read = rtc_read, .ioctl = rtc_ioctl}},
};

#define DEVICE_COUNT (sizeof(devices) / sizeof(devices[0]))

static int find_device(const char *name)
{
    for (size_t i = 0; i < DEVICE_COUNT; i++)
        if (!strcmp(devices[i].name, name))
            return (int)i;
    return VFS_ERR_NOENT;
}

/* Сам /dev. Открытие устройства подменяет f->ops на операции устройства. */
static int devfs_open(vfs_file_t *f, const char *path, int flags)
{
    int writing = (flags & O_ACCMODE) != O_RDONLY;

    if (!path[0])
    {
        f->is_dir = 1;
        return writing ? VFS_ERR_ISDIR : VFS_OK;
    }

    int i = find_device(path);
    if (i < 0)
        return i;
    if (flags & O_DIRECTORY)
        return VFS_ERR_NOTDIR;
    if (writing && !devices[i].ops.write)
        return VFS_ERR_ACCES;

    f->ops = &devices[i].ops;
    f->color = 0x00FFFFFF;
    return VFS_OK;
}

static int devfs_readdir(vfs_file_t *f, vfs_dirent_t *out)
{
    if (f->offset >= DEVICE_COUNT)
        return 0;
    strncpy(out->name, devices[f->offset++].name, sizeof(out->name) - 1);
    return 1;
}

static int devfs_stat(const char *path, vfs_stat_t *out)
{
    if (path[0] && find_device(path) < 0)
        return VFS_ERR_NOENT;
    out->size = 0;
    out->type = path[0] ? VFS_TYPE_CHAR : VFS_TYPE_DIR;
    return VFS_OK;
}

const vfs_ops_t devfs_ops = {
    .open = devfs_open,
    .readdir = devfs_readdir,
    .stat = devfs_stat,
};
