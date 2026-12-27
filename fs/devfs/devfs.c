/* Символьные устройства в /dev. Каждое — просто свой набор vfs_ops.
 * /dev/sound/ и /dev/serial заполняются по найденным устройствам. */
#include "fs/vfs/vfs.h"
#include "drivers/input/keyboard/keyboard.h"
#include "drivers/input/mouse/mouse.h"
#include "drivers/serial/serial.h"
#include "drivers/sound/sound.h"
#include "kernel/sched/multitask/multitask.h"
#include <asm/cpu.h>
#include "drivers/video/video.h"
#include "kernel/time/clock/clock.h"
#include "lib/string/string.h"

#define CONSOLE_CHUNK 512
/* syscall идёт под BKL с выключенными прерываниями */
#define SERIAL_IO_MAX 256
#define SOUND_DIR "sound"

/* какой каталог открыт: vfs_file_t.node */
#define DIR_ROOT 0
#define DIR_SOUND 1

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

    mouse_report_t r;
    memset(&r, 0, sizeof(r)); /* байт выравнивания уходит в ring 3 */
    r.x = st.x;
    r.y = st.y;
    r.buttons = (st.left_button ? MOUSE_LEFT : 0) | (st.right_button ? MOUSE_RIGHT : 0) |
                (st.middle_button ? MOUSE_MIDDLE : 0);
    r.pressed = (st.left_pressed ? MOUSE_LEFT : 0) | (st.right_pressed ? MOUSE_RIGHT : 0) |
                (st.middle_pressed ? MOUSE_MIDDLE : 0);
    r.released = (st.left_released ? MOUSE_LEFT : 0) | (st.right_released ? MOUSE_RIGHT : 0) |
                 (st.middle_released ? MOUSE_MIDDLE : 0);
    return read_struct(buf, size, &r, sizeof(r));
}

/* /dev/serial: неблокирующее чтение, VFS_ERR_BUSY — байтов пока нет */
static long serial_read(vfs_file_t *f, void *buf, size_t size)
{
    char *out = buf;
    size_t n = 0;

    for (; n < size && n < SERIAL_IO_MAX; n++)
    {
        char c;
        if (!serial_try_read_char(serial_port(f->node), &c))
            break;
        out[n] = c;
    }
    return n || !size ? (long)n : VFS_ERR_BUSY;
}

/* /dev/serial: неблокирующая запись, VFS_ERR_BUSY — передатчик занят */
static long serial_write(vfs_file_t *f, const void *buf, size_t size)
{
    const char *in = buf;
    uint16_t port = serial_port(f->node);

    size_t n = 0;

    while (n < size && n < SERIAL_IO_MAX && serial_can_write(port))
        serial_write_char(port, in[n++]);
    return n || !size ? (long)n : VFS_ERR_BUSY;
}

static const vfs_ops_t serial_dev_ops = {
    .read = serial_read,
    .write = serial_write,
};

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

/* /dev/sound/<устройство>; номер устройства лежит в f->node */
static long sound_dev_read(vfs_file_t *f, void *buf, size_t size)
{
    sound_status_t st;
    sound_get_status(f->node, &st);
    return read_struct(buf, size, &st, sizeof(st));
}

static long sound_dev_write_pcm(vfs_file_t *f, const void *buf, size_t size)
{
    if (size % (SOUND_PCM_CHANNELS(f->pcm_format) * sizeof(int16_t)))
        return VFS_ERR_INVAL;
    if (!size)
        return 0;

    long n = sound_pcm_write(f->node, f->pcm_format, f->pcm_epoch,
                             get_current_task()->pid, buf, size);
    if (n == SOUND_ERR_STOPPED)
        return VFS_ERR_IO;
    if (n < 0)
        return VFS_ERR_INVAL;
    return n ? n : VFS_ERR_BUSY;
}

static long sound_dev_write(vfs_file_t *f, const void *buf, size_t size)
{
    if (f->pcm_format)
        return sound_dev_write_pcm(f, buf, size);

    if (size % sizeof(sound_tone_t))
        return VFS_ERR_INVAL;
    if (!size)
        return 0;

    long n = sound_write(f->node, buf, size / sizeof(sound_tone_t));
    if (n < 0)
        return VFS_ERR_INVAL;
    return n ? n * (long)sizeof(sound_tone_t) : VFS_ERR_BUSY;
}

static long sound_dev_ioctl(vfs_file_t *f, uint32_t cmd, uintptr_t arg)
{
    sound_status_t st;
    sound_get_status(f->node, &st);

    switch (cmd)
    {
    case SOUND_IOC_STOP:
        sound_stop(f->node);
        return VFS_OK;

    case SOUND_IOC_SET_PCM:
        if (!arg)
        {
            f->pcm_format = 0;
            return VFS_OK;
        }
        if (!(st.caps & SOUND_CAP_PCM))
            return VFS_ERR_NOSYS;
        if (arg > UINT32_MAX || sound_pcm_open(f->node, (uint32_t)arg, &f->pcm_epoch) != 0)
            return VFS_ERR_INVAL;
        f->pcm_format = (uint32_t)arg;
        return VFS_OK;

    case SOUND_IOC_SET_VOLUME:
        if (!(st.caps & SOUND_CAP_VOLUME))
            return VFS_ERR_NOSYS;
        return (arg <= 100 && sound_set_volume(f->node, (uint32_t)arg)) ? VFS_OK : VFS_ERR_INVAL;

    default:
        return VFS_ERR_NOSYS;
    }
}

static const vfs_ops_t sound_dev_ops = {
    .read = sound_dev_read,
    .write = sound_dev_write,
    .ioctl = sound_dev_ioctl,
};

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

/* "sound/pcs" -> номер звукового устройства или -1 */
static int find_sound(const char *path)
{
    size_t len = sizeof(SOUND_DIR) - 1;
    if (strncmp(path, SOUND_DIR, len) || path[len] != '/')
        return -1;
    return sound_find(path + len + 1);
}

/* DIR_*, если path — один из каталогов devfs, иначе -1 */
static int find_dir(const char *path)
{
    if (!path[0])
        return DIR_ROOT;
    return strcmp(path, SOUND_DIR) ? -1 : DIR_SOUND;
}

/* Сам /dev. Открытие устройства подменяет f->ops на операции устройства. */
static int devfs_open(vfs_file_t *f, const char *path, int flags)
{
    int writing = (flags & O_ACCMODE) != O_RDONLY;

    int dir = find_dir(path);
    if (dir >= 0)
    {
        f->is_dir = 1;
        f->node = dir;
        return writing ? VFS_ERR_ISDIR : VFS_OK;
    }

    int snd = find_sound(path);
    int ser = snd < 0 ? serial_find(path) : -1;
    int i = snd < 0 && ser < 0 ? find_device(path) : -1;
    if (snd < 0 && ser < 0 && i < 0)
        return VFS_ERR_NOENT;
    if (flags & O_DIRECTORY)
        return VFS_ERR_NOTDIR;

    if (snd >= 0)
    {
        f->ops = &sound_dev_ops;
        f->node = snd;
        return VFS_OK;
    }

    if (ser >= 0)
    {
        f->ops = &serial_dev_ops;
        f->node = ser;
        return VFS_OK;
    }

    if (writing && !devices[i].ops.write)
        return VFS_ERR_ACCES;

    f->ops = &devices[i].ops;
    f->color = 0x00FFFFFF;
    return VFS_OK;
}

static int devfs_readdir(vfs_file_t *f, vfs_dirent_t *out)
{
    if (f->node == DIR_SOUND)
    {
        const char *name = sound_name(f->offset);
        if (!name)
            return 0;
        strncpy(out->name, name, sizeof(out->name) - 1);
        f->offset++;
        return 1;
    }

    /* корень: устройства из таблицы, порты serial, каталог sound */
    if (f->offset < DEVICE_COUNT)
    {
        out->is_dir = 0;
        strncpy(out->name, devices[f->offset].name, sizeof(out->name) - 1);
        f->offset++;
        return 1;
    }

    unsigned int idx = f->offset - DEVICE_COUNT;
    if (idx < (unsigned int)serial_count())
    {
        out->is_dir = 0;
        strncpy(out->name, serial_name((int)idx), sizeof(out->name) - 1);
        f->offset++;
        return 1;
    }

    if (idx == (unsigned int)serial_count())
    {
        out->is_dir = 1;
        strncpy(out->name, SOUND_DIR, sizeof(out->name) - 1);
        f->offset++;
        return 1;
    }

    return 0;
}

static int devfs_stat(const char *path, vfs_stat_t *out)
{
    int is_dir = find_dir(path) >= 0;
    if (!is_dir && find_sound(path) < 0 && serial_find(path) < 0 && find_device(path) < 0)
        return VFS_ERR_NOENT;
    out->size = 0;
    out->type = is_dir ? VFS_TYPE_DIR : VFS_TYPE_CHAR;
    return VFS_OK;
}

const vfs_ops_t devfs_ops = {
    .open = devfs_open,
    .readdir = devfs_readdir,
    .stat = devfs_stat,
};
