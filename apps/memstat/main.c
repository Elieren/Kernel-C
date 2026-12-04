#include "../libsys/sys.h"

#define FIELDS 7

static const char labels[FIELDS][18] = {
    "total_managed:   ",
    "used_payload:    ",
    "free_payload:    ",
    "largest_free:    ",
    "num_blocks:      ",
    "num_used:        ",
    "num_free:        ",
};

/* Вывод копится в буфере */
static char out[512];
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

/* Десятичная запись v, прижатая к правому краю buf[width]; возвращает начало */
static char *format(size_t v, char *buf, int width)
{
    char *p = buf + width;
    do
        *--p = '0' + v % 10;
    while (v /= 10);
    return p;
}

void _start(void)
{
    size_t stats[FIELDS]; /* порядок полей kmalloc_stats_t */
    char buf[24];
    sys_kmalloc_stats(stats);

    /* total_managed — самое большое число, по нему выравниваем остальные */
    int width = buf + sizeof(buf) - format(stats[0], buf, sizeof(buf));

    for (int i = 0; i < FIELDS; i++)
    {
        for (int k = 0; k < width; k++)
            buf[k] = ' ';
        buf[width] = '\0'; /* put() ждёт строку с нулём на конце */
        format(stats[i], buf, width);

        put(labels[i]);
        put(buf);
        put("\n");
    }
    flush();
    sys_exit(0);
}