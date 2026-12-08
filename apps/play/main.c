/* play — звук через устройства в /dev/sound:
 *   play [dev] <file.wav>             WAV (PCM 16 бит) на устройстве с PCM
 *   play [dev] <гц> <мс> [<гц> <мс>…] тоны, 0 Гц — пауза, 0 мс — без срока
 *   play [dev] scale                  тестовые ноты
 *   play [dev] volume <0..100>
 *   play [dev] stop | info            без dev — для всех устройств
 * dev — /dev/sound/<имя>. Без него тоны идут на pcs, WAV и громкость — на первое
 * подходящее устройство. */
#include "../libsys/sys.h"
#include "wav.h"

#define DIR "/dev/sound"
#define MAX_TONES 32
#define CHUNK 16384
#define USAGE "Usage: play [/dev/sound/NAME] <file.wav> | <hz> <ms> ... | scale | volume <n> | stop | info"

static const sound_tone_t scale[] = {
    {440, 250},
    {523, 250},
    {587, 500},
    {659, 250},
    {698, 250},
    {784, 500},
    {880, 250},
    {1047, 250},
};

static uint8_t g_buf[CHUNK];

static int parse(const char *s, uint32_t *out)
{
    uint32_t v = 0;
    if (!*s)
        return 0;
    for (; *s; s++)
    {
        if (*s < '0' || *s > '9' || v > 100000000)
            return 0;
        v = v * 10 + (uint32_t)(*s - '0');
    }
    *out = v;
    return 1;
}

static void print_num(uint32_t v)
{
    char buf[11];
    int i = sizeof(buf) - 1;
    buf[i] = '\0';
    do
        buf[--i] = (char)('0' + v % 10);
    while (v /= 10);
    sys_print(buf + i);
}

static void print_field(const char *name, uint32_t v)
{
    sys_print(name);
    print_num(v);
    sys_putchar('\n');
}

/* короткая пауза */
static void nap(void)
{
    for (int i = 0; i < 200000; i++)
        asm volatile("pause");
}

static int get_status(int fd, sound_status_t *st)
{
    return sys_read(fd, st, sizeof(*st)) == (long)sizeof(*st);
}

static int open_dev(const char *path)
{
    int fd = sys_open(path, O_RDWR);
    if (fd < 0)
        die("play: cannot open '", path, "'");
    return fd;
}

/* Обход /dev/sound: path получает полный путь следующего устройства */
static int next_dev(int dir, char *path, size_t size)
{
    vfs_dirent_t de;
    if (sys_readdir(dir, &de) != 1)
        return 0;
    sys_strlcpy(path, DIR "/", size);
    size_t n = sys_strlen(path);
    sys_strlcpy(path + n, de.name, size - n);
    return 1;
}

/* Первое устройство с нужной возможностью; 0 — такого нет */
static int find_dev(uint32_t cap, char *path, size_t size)
{
    int dir = sys_open(DIR, O_RDONLY | O_DIRECTORY);
    int found = 0;

    while (!found && dir >= 0 && next_dev(dir, path, size))
    {
        int fd = sys_open(path, O_RDONLY);
        sound_status_t st;
        found = fd >= 0 && get_status(fd, &st) && (st.caps & cap);
        if (fd >= 0)
            sys_close(fd);
    }
    if (dir >= 0)
        sys_close(dir);
    return found;
}

static void info(const char *path)
{
    int fd = open_dev(path);
    sound_status_t st;
    if (!get_status(fd, &st))
        die("play: read error", "", "");

    sys_print(path);
    sys_print(st.state == SOUND_PLAYING ? ": playing\n" : ": idle\n");
    print_field("  tone hz:  ", st.frequency);
    print_field("  queued:   ", st.queued);
    print_field("  range hz: ", st.min_frequency);
    print_field("         .. ", st.max_frequency);
    if (st.caps & SOUND_CAP_PCM)
    {
        print_field("  pcm left: ", st.pcm_pending);
        print_field("  underrun: ", st.pcm_underruns);
    }
    if (st.caps & SOUND_CAP_VOLUME)
        print_field("  volume:   ", st.volume);
    sys_close(fd);
}

static void stop(const char *path)
{
    int fd = open_dev(path);
    if (sys_ioctl(fd, SOUND_IOC_STOP, 0) != VFS_OK)
        die("play: stop failed", "", "");
    sys_close(fd);
}

static void for_all(void (*action)(const char *))
{
    int dir = sys_open(DIR, O_RDONLY | O_DIRECTORY);
    if (dir < 0)
        die("play: cannot open ", DIR, "");

    char path[VFS_PATH_MAX];
    while (next_dev(dir, path, sizeof(path)))
        action(path);
    sys_close(dir);
}

/* Дописать всё, дожидаясь места; 0 — готово, иначе код ошибки */
static long send(int fd, const void *data, size_t left)
{
    const char *p = data;
    while (left)
    {
        long n = sys_write(fd, p, left);
        if (n == VFS_ERR_BUSY)
        {
            nap();
            continue;
        }
        if (n <= 0)
            return n ? n : VFS_ERR_IO;
        p += n;
        left -= (size_t)n;
    }
    return 0;
}

static void send_tones(const char *dev, const sound_tone_t *tones, size_t count)
{
    int fd = open_dev(dev ? dev : DIR "/pcs");
    if (send(fd, tones, count * sizeof(*tones)))
        die("play: write error (frequency out of range?)", "", "");
    sys_close(fd);
}

/* read() может вернуть меньше запрошенного — добираем */
static size_t read_full(int fd, uint8_t *buf, size_t n)
{
    size_t done = 0;
    while (done < n)
    {
        long r = sys_read(fd, buf + done, n - done);
        if (r <= 0)
            break;
        done += (size_t)r;
    }
    return done;
}

static void play_wav(const char *dev, const char *name)
{
    vfs_stat_t vs;
    int file = sys_open(name, O_RDONLY);
    if (file < 0 || sys_stat(name, &vs) != VFS_OK)
        die("play: cannot open '", name, "'");

    wav_info_t w;
    size_t got = read_full(file, g_buf, 4096);
    int rc = wav_parse(g_buf, got, (uint32_t)vs.size, &w);
    if (rc != WAV_OK)
        die("play: ", wav_strerror(rc), "");

    char found[VFS_PATH_MAX];
    if (!dev)
    {
        if (!find_dev(SOUND_CAP_PCM, found, sizeof(found)))
            die("play: no sound device with PCM support", "", "");
        dev = found;
    }

    int fd = open_dev(dev);
    long mode = sys_ioctl(fd, SOUND_IOC_SET_PCM, SOUND_PCM_FORMAT(w.rate, w.channels));
    if (mode == VFS_ERR_NOSYS)
        die("play: ", dev, " cannot play PCM");
    if (mode != VFS_OK)
        die("play: ", dev, " does not support this sample rate");

    uint32_t frame = (uint32_t)w.channels * 2u;
    sys_print(name);
    sys_print(" -> ");
    sys_print(dev);
    sys_print(": ");
    print_num(w.rate);
    sys_print(" Hz, ");
    print_num(w.channels);
    sys_print(" ch, ");
    print_num(w.data_size / frame / w.rate);
    sys_print(" s\n");

    sys_lseek(file, w.data_offset, SEEK_SET);
    long err = 0;
    for (uint32_t left = w.data_size; left && !err;)
    {
        size_t n = read_full(file, g_buf, left < CHUNK ? left : CHUNK);
        n -= n % frame;
        if (!n)
            break;
        err = send(fd, g_buf, n);
        left -= (uint32_t)n;
    }
    if (err == VFS_ERR_IO) /* кто-то сделал play stop */
        sys_exit(0);
    if (err)
        die("play: write error", "", "");

    /* вернуться в терминал, когда доиграет */
    sound_status_t st;
    while (get_status(fd, &st) && st.pcm_pending)
        nap();
    if (st.pcm_underruns)
        print_field("play: underruns: ", st.pcm_underruns);

    sys_close(fd);
    sys_close(file);
}

void _start(int argc, char **argv)
{
    const char *dev = NULL;
    int arg = 1;

    if (arg < argc)
    {
        const char *p = DIR "/", *s = argv[arg];
        while (*p && *p == *s)
            p++, s++;
        if (!*p)
            dev = argv[arg++];
    }
    if (arg >= argc)
        die(USAGE, "", "");

    const char *cmd = argv[arg];
    int rest = argc - arg;
    uint32_t value;

    if (!sys_strcmp(cmd, "stop") || !sys_strcmp(cmd, "info"))
    {
        void (*action)(const char *) = cmd[0] == 's' ? stop : info;
        if (dev)
            action(dev);
        else
            for_all(action);
    }
    else if (!sys_strcmp(cmd, "volume"))
    {
        if (rest != 2 || !parse(argv[arg + 1], &value) || value > 100)
            die("Usage: play [/dev/sound/NAME] volume <0..100>", "", "");

        char found[VFS_PATH_MAX];
        if (!dev && !find_dev(SOUND_CAP_VOLUME, found, sizeof(found)))
            die("play: no sound device with volume control", "", "");
        int fd = open_dev(dev ? dev : found);
        if (sys_ioctl(fd, SOUND_IOC_SET_VOLUME, value) != VFS_OK)
            die("play: this device has no volume control", "", "");
        sys_close(fd);
    }
    else if (!sys_strcmp(cmd, "scale"))
    {
        send_tones(dev, scale, sizeof(scale) / sizeof(scale[0]));
    }
    else if (parse(cmd, &value))
    {
        static sound_tone_t tones[MAX_TONES];
        size_t count = 0;

        if (rest % 2 || rest / 2 > MAX_TONES)
            die(USAGE, "", "");
        for (; arg < argc; arg += 2, count++)
            if (!parse(argv[arg], &tones[count].frequency) ||
                !parse(argv[arg + 1], &tones[count].duration_ms))
                die(USAGE, "", "");
        send_tones(dev, tones, count);
    }
    else
    {
        if (rest != 1)
            die(USAGE, "", "");
        play_wav(dev, cmd);
    }

    sys_exit(0);
}
