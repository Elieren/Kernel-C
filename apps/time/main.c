#include "../libsys/sys.h"

/* value в width цифр с ведущими нулями */
static void print_num(unsigned long value, int width)
{
    char buf[20];
    for (int i = width - 1; i >= 0; i--, value /= 10)
        buf[i] = '0' + value % 10;
    sys_write(1, buf, width);
}

static void print_triple(const char *label, unsigned long a, unsigned long b, unsigned long c,
                         const char *sep, int last_width)
{
    sys_print(label);
    print_num(a, 2);
    sys_print(sep);
    print_num(b, 2);
    sys_print(sep);
    print_num(c, last_width);
    sys_putchar('\n');
}

void _start(void)
{
    rtc_time_t now;
    int fd = sys_open("/dev/rtc", O_RDONLY);
    if (fd < 0 || sys_read(fd, &now, sizeof(now)) != sizeof(now))
        die("time: cannot read /dev/rtc", "", "");

    long up = sys_ioctl(fd, RTC_GET_UPTIME, 0);
    sys_close(fd);

    print_triple("Date:    ", now.day, now.month, now.year, ".", 4);
    print_triple("Time:    ", now.hh, now.mm, now.ss, ":", 2);
    print_triple("Time up: ", up / 3600, up / 60 % 60, up % 60, ":", 2);
    sys_exit(0);
}
