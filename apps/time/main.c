#include "../libsys/sys.h"

/* Вывод копится в буфере */
static char out[256];
static size_t used;

static void flush(void)
{
    sys_write(1, out, used);
    used = 0;
}

static void put(const char *s)
{
    for (; *s; s++)
    {
        if (used == sizeof(out))
            flush();
        out[used++] = *s;
    }
}

/* value в width цифр с ведущими нулями */
static void put_num(unsigned long value, int width)
{
    char buf[21];
    buf[width] = '\0';
    for (int i = width - 1; i >= 0; i--, value /= 10)
        buf[i] = '0' + value % 10;
    put(buf);
}

static void put_triple(const char *label, unsigned long a, unsigned long b, unsigned long c,
                       const char *sep, int last_width)
{
    put(label);
    put_num(a, 2);
    put(sep);
    put_num(b, 2);
    put(sep);
    put_num(c, last_width);
    put("\n");
}

void _start(void)
{
    rtc_time_t now;
    int fd = sys_open("/dev/rtc", O_RDONLY);
    if (fd < 0 || sys_read(fd, &now, sizeof(now)) != sizeof(now))
        die("time: cannot read /dev/rtc", "", "");

    long up = sys_ioctl(fd, RTC_GET_UPTIME, 0);
    sys_close(fd);

    put_triple("Date:    ", now.day, now.month, now.year, ".", 4);
    put_triple("Time:    ", now.hh, now.mm, now.ss, ":", 2);
    put_triple("Time up: ", up / 3600, up / 60 % 60, up % 60, ":", 2);
    flush();
    sys_exit(0);
}
